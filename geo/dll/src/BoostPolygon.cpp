// Copyright (C) 1998-2026 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "DMS_Traits.h" // the dms_ sweep: the fifth geometry_library, and the fold it is folded with
#include "DmsConvexPartition.h" // dms_split_convex_polygon (#1300)

#include <boost/config/helper_macros.hpp> // BOOST_STRINGIZE (needed by MSVC and GCC; boost/format no longer provides it transitively)

#include <array>
#include <mutex>
#include <numbers>
#include <unordered_map>

#include "dbg/SeverityType.h"
#include "dbg/Timer.h"
#include "vt/AssocTower.h"
#include "geom/BoostPolygon.h"
#include "geom/SpatialIndex.h"
#include "mci/ValueWrap.h"
#include "ptr/Resource.h"
#include "ptr/ResourceArray.h"
#include "set/BitmaskEnum.h"
#include "utl/Environment.h"
#include "utl/Registry.h"
#include "utl/StrFormat.h"

#include "IndexAssigner.h"
#include "ParallelTiles.h"
#include "LispTreeType.h"
#include "LockLevels.h"
#include "TileChannel.h"
#include "TreeItemClass.h"
#include "Unit.h"
#include "UnitClass.h"

//#pragma warning (disable: 4146 4267)
//#define MG_DEBUG_POLYGON

#include <ipolygon/polygon.hpp>

#include "BoostGeometry.h"
#include "CGAL_Traits.h"
#include "GEOS_Traits.h"
#include "minkowski.h"

const Int32 MAX_COORD = (1 << 26);

#include "VersionComponent.h"
#include <geos/version.h>
#include <CGAL/version.h>

// Present the boost sub-libraries as children of the "boost" container, so that the
// container version is shown first and the sub-libraries it provides are nested under it.
// This is a single component so that grouping and ordering are independent of the order
// in which DLLs (and their static VersionComponents) happen to be loaded.
// Note: property_tree::detail::rapidxml and numeric::ublas are used in the clc DLL, but
// listed here so all boost sub-libraries appear together under the same boost version.
struct BoostVersionComponent : AbstrVersionComponent
{
	void Visit(ClientHandle clientHandle, VersionComponentCallbackFunc callBack, UInt32 componentLevel) const override
	{
		callBack(clientHandle, componentLevel,     "boost " BOOST_LIB_VERSION);
		callBack(clientHandle, componentLevel + 1, "polygon " BOOST_STRINGIZE(BOOST_POLYGON_VERSION));
		callBack(clientHandle, componentLevel + 1, "geometry " BOOST_LIB_VERSION);
		callBack(clientHandle, componentLevel + 1, "property_tree::detail::rapidxml");
		callBack(clientHandle, componentLevel + 1, "numeric::ublas");
	}
};

// geos and CGAL are independent libraries (not part of boost), listed at top level.
static BoostVersionComponent s_Boost;
static VersionComponent      s_GEOS("geos " GEOS_VERSION);
static VersionComponent      s_CGAL("CGAL " BOOST_STRINGIZE(CGAL_VERSION));

template <typename T>
static bool coords_using_more_than_25_bits(T coord)
	requires ( is_numeric_v<T> && (sizeof(T) < 4) )
{
	return false;
}

static bool coords_using_more_than_25_bits(Int32 v)
{
	return v <= -MAX_COORD || v >= MAX_COORD;
}

[[maybe_unused]] static bool coords_using_more_than_25_bits(UInt32 v)
{
	return v >= MAX_COORD;
}

template <gtl_point Point>
static bool coords_using_more_than_25_bits(Point p)
{
	return coords_using_more_than_25_bits(boost::polygon::x(p)) || coords_using_more_than_25_bits(boost::polygon::y(p));
}

template <gtl_rect Rect>
static bool coords_using_more_than_25_bits(const Rect& rect)
{
	return coords_using_more_than_25_bits(boost::polygon::ll(rect)) || coords_using_more_than_25_bits(boost::polygon::ur(rect));
}

oper_policy GetGeosNonDPointDeprecationFlag()
{
	if (DMS_GetMajorVersionNumber() > 20)
		throwDmsErrD("Remove the instantiation of non-DPoint versions of geos-code");
	if (DMS_GetMajorVersionNumber() >= 20)
		return oper_policy::obsolete;
	return oper_policy::deprecated;
}

// *****************************************************************************
//	boost::polygon serialization
// *****************************************************************************

template <class C>
FormattedOutStream& operator << (FormattedOutStream& os, const boost::polygon::point_data<C>& p)
{
	using namespace boost::polygon;

	os << "(" << x(p) << ", " << y(p) << ")";

	return os;
}

template <class C>
FormattedOutStream& operator << (FormattedOutStream& os, const boost::polygon::rectangle_data<C>& r)
{
	using namespace boost::polygon;

	os << "[" << ll(r) << ", " << ur(r) << "]";

	return os;
}

// *****************************************************************************
//	scratch state of one operation
// *****************************************************************************

// What one polygon operation keeps from its first element to its last: an operator that needs
// scratch state (the dms_ family's overlay engine) derives from this and hands it out through
// CreateContext, so that its buffers are allocated once per operation instead of once per element.
// An operation holds a thread_scratch of contexts, one per thread, that lives as long as the
// operation, so a thread keeps its context, buffers included, over all the tiles and the blocks of
// elements it works on (#1306).
struct PolygonOperContext
{
	virtual ~PolygonOperContext() = default;
};
using PolygonOperContexts = thread_scratch<PolygonOperContext>;

template <typename P>
struct DmsEngineContext : PolygonOperContext
{
	DmsEngineContext(dms_overlay::BoolOp op, CharPtr operName) : engine(op, operName) {}
	dms_overlay::DmsOverlayEngine<P> engine;

	// dms_split_convex_polygon: the partitioner and its scratch
	dms_overlay::ConvexPartitioner partitioner;
	std::vector<const std::vector<dms_overlay::GPoint>*> ringRefs;
	dms_overlay::ConvexPartitioner::Rings parts;

	static dms_overlay::DmsOverlayEngine<P>& EngineOf(PolygonOperContext* ctx)
	{
		MG_CHECK(ctx);
		return debug_cast<DmsEngineContext*>(ctx)->engine;
	}
	static DmsEngineContext& Of(PolygonOperContext* ctx)
	{
		MG_CHECK(ctx);
		return *debug_cast<DmsEngineContext*>(ctx);
	}
};

// dms_split_convex_polygon (#1300): the element read as dms_split_polygon reads it, on the same
// lattice, then all its rings split into strictly convex parts, which go into the accumulator as
// closed rings back to back: clockwise, each from its lexicographically first vertex, and the parts
// in the order of those vertices, so that the result depends neither on the order of the input's
// vertices nor on its rings'. StoreImpl takes them apart (dms_rings_apart_assign).
// minimal: dms_split_convex_polygon_keilsnoeyink (#1305), the minimum number of parts for a ring
// without holes; otherwise Hertel and Mehlhorn for every ring.
template <typename P, typename R>
void dms_split_convex_into(DmsEngineContext<P>& ctx, dms_overlay::DmsPolySet<P>& lhs, const R& poly, Float64 cell, bool minimal)
{
	using namespace dms_overlay;
	ctx.partitioner.m_UseMinimum = minimal;
	auto& engine = ctx.engine;
	engine.SetFixedCell(cell);
	lhs.m_Cell = cell;
	lhs.m_Poly.clear();

	const auto& rings = engine.SingleRingToRings(poly) ? engine.CurrRings() : engine.CleanToRings(poly);
	if (rings.empty())
		return;
	ctx.ringRefs.clear();
	for (const auto& ring : rings)
		ctx.ringRefs.push_back(&ring.pts);
	ctx.parts.clear();
	ctx.partitioner.Run(ctx.ringRefs, ctx.parts);

	for (auto& part : ctx.parts)
	{
		std::reverse(part.begin(), part.end());
		std::rotate(part.begin(), std::min_element(part.begin(), part.end(), LexLessFn()), part.end());
	}
	std::sort(ctx.parts.begin(), ctx.parts.end(), [](const auto& a, const auto& b)
		{
			return LexLess(a[0], b[0]) || (a[0] == b[0] && LexLess(a[1], b[1]));
		});
	for (const auto& part : ctx.parts)
		engine.WriteRing(lhs.m_Poly, part);
}

// *****************************************************************************
//	PolygonOverlay
// *****************************************************************************


static TokenID
	s_tGM = token::geometry,
	s_tFR = token::first_rel,
	s_tSR = token::second_rel;

// The forms of the overlay and connectivity operators: one set (each pair once, forward), two sets, and
// each of those with a group per polygon (#1305): (polygons, groups) and (polyA, polyB, groupsA, groupsB).
enum class OverlayForm : UInt8 { One, Two, OneGrouped, TwoGrouped };

// #1305: the groups of the grouped forms. Two polygons of the same group are never a pair, and of the
// pairs between one pair of groups only the first in the order of (first_rel, second_rel) is kept: a
// candidate is not computed at all once an earlier pair of its pair of groups is known, and what more than
// one thread found is reduced to the first when the result is stored, so the result does not depend on
// the order in which the threads find them. In the one-set form the pair of groups has no direction.
// Undefined groups are never equal, and their pairs are all kept.
struct OverlayGroupPairs
{
	std::vector<UInt32> a, b;
	bool symmetric = false;

	bool Defined(const Point<SizeT>& r) const { return IsDefined(a[r.first]) && IsDefined(b[r.second]); }
	UInt64 Key(const Point<SizeT>& r) const
	{
		UInt32 x = a[r.first], y = b[r.second];
		if (symmetric && y < x)
			std::swap(x, y);
		return (UInt64(x) << 32) | y;
	}

	// whether the pair need not be computed: the same group, or an earlier pair of its groups is known
	bool Skip(const Point<SizeT>& r)
	{
		if (!Defined(r))
			return false;
		if (a[r.first] == b[r.second])
			return true;
		UInt64 key = Key(r);
		Stripe& s = StripeOf(key);
		std::lock_guard lock(s.m);
		auto it = s.first.find(key);
		return it != s.first.end() && it->second < r;
	}
	void Found(const Point<SizeT>& r)
	{
		if (!Defined(r))
			return;
		UInt64 key = Key(r);
		Stripe& s = StripeOf(key);
		std::lock_guard lock(s.m);
		auto [it, isNew] = s.first.try_emplace(key, r);
		if (!isNew && r < it->second)
			it->second = r;
	}
	// after all threads are done: whether a found pair is the first of its groups
	bool IsFirst(const Point<SizeT>& r) const
	{
		if (!Defined(r))
			return true;
		UInt64 key = Key(r);
		const Stripe& s = stripes[StripeNr(key)];
		auto it = s.first.find(key);
		return it != s.first.end() && it->second == r;
	}

private:
	static constexpr UInt32 NrStripeBits = 6;
	struct Stripe { std::mutex m; std::unordered_map<UInt64, Point<SizeT>> first; };
	std::array<Stripe, 1 << NrStripeBits> stripes;

	static SizeT StripeNr(UInt64 key) { return SizeT((key * 0x9E3779B97F4A7C15ull) >> (64 - NrStripeBits)); }
	Stripe& StripeOf(UInt64 key) { return stripes[StripeNr(key)]; }
};

// #1305: convex_polygon_connectivity. Two convex polygons overlap with a positive area exactly when no
// edge of either one has all of the other on its outer side or on it (the separating axis theorem for
// polygons). Exact: on integer coordinates by 128-bit products, on floating point ones by the filtered
// predicates of CGAL. The premise is the caller's: a polygon that is not one convex ring gives an answer
// for its convex hull at best.
template <typename P>
int ConvexOrientation(const P& a, const P& b, const P& c)
{
	if constexpr (std::is_integral_v<scalar_of_t<P>>)
		return dms_overlay::CrossSign(Int64(b.X()) - Int64(a.X()), Int64(b.Y()) - Int64(a.Y()), Int64(c.X()) - Int64(a.X()), Int64(c.Y()) - Int64(a.Y()));
	else
	{
		using K = CGAL::Exact_predicates_inexact_constructions_kernel;
		auto o = CGAL::orientation(K::Point_2(a.X(), a.Y()), K::Point_2(b.X(), b.Y()), K::Point_2(c.X(), c.Y()));
		return o == CGAL::LEFT_TURN ? 1 : o == CGAL::RIGHT_TURN ? -1 : 0;
	}
}

// the points of a ring, without the closing repetition of the first
template <typename Iter>
SizeT ConvexRingSize(Iter b, Iter e)
{
	SizeT n = e - b;
	if (n >= 2 && b[0] == b[n - 1])
		--n;
	return n;
}

// +1 counter-clockwise, -1 clockwise, 0 without area
template <typename Iter>
int ConvexSense(Iter r, SizeT n)
{
	for (SizeT k = 1; k + 1 < n; ++k)
		if (int o = ConvexOrientation(r[0], r[k], r[k + 1]))
			return o;
	return 0;
}

// whether an edge of A has all of B on its outer side or on it
template <typename IterA, typename IterB>
bool ConvexSeparatedByEdgeOf(IterA A, SizeT na, int sa, IterB B, SizeT nb)
{
	for (SizeT k = 0; k != na; ++k)
	{
		const auto& p = A[k];
		const auto& q = A[k + 1 == na ? 0 : k + 1];
		if (p == q)
			continue;
		SizeT v = 0;
		while (v != nb && sa * ConvexOrientation(p, q, B[v]) <= 0)
			++v;
		if (v == nb)
			return true;
	}
	return false;
}

template <typename RA, typename RB>
bool ConvexOverlap(const RA& A, const RB& B)
{
	SizeT na = ConvexRingSize(A.begin(), A.end()), nb = ConvexRingSize(B.begin(), B.end());
	if (na < 3 || nb < 3)
		return false;
	int sa = ConvexSense(A.begin(), na), sb = ConvexSense(B.begin(), nb);
	if (!sa || !sb)
		return false;
	return !ConvexSeparatedByEdgeOf(A.begin(), na, sa, B.begin(), nb) && !ConvexSeparatedByEdgeOf(B.begin(), nb, sb, A.begin(), na);
}

class AbstrPolygonOverlayOperator : public VariadicOperator
{
protected:
	using ResultingDomainType = UInt32;

	static arg_index NrArgs(OverlayForm form)
	{
		switch (form)
		{
		case OverlayForm::One:        return 1;
		case OverlayForm::OneGrouped: return 2;
		case OverlayForm::Two:        return 2;
		default:                      return 4;
		}
	}
	static bool IsOneSet (OverlayForm form) { return form == OverlayForm::One || form == OverlayForm::OneGrouped; }
	static bool IsGrouped(OverlayForm form) { return form == OverlayForm::OneGrouped || form == OverlayForm::TwoGrouped; }

	AbstrPolygonOverlayOperator(AbstrOperGroup& gr, const DataItemClass* polyAttrClass, bool mustCreateGeometries, OverlayForm form)
		: VariadicOperator(&gr, Unit<ResultingDomainType>::GetStaticClass(), NrArgs(form))
		,	m_MustCreateGeometries(mustCreateGeometries)
		,	m_OnlyForwardMatches(IsOneSet(form))
		,	m_Form(form)
	{
		switch (form)
		{
		case OverlayForm::One:
			m_ArgClasses[0] = polyAttrClass;
			break;
		case OverlayForm::OneGrouped:
			m_ArgClasses[0] = polyAttrClass;
			m_ArgClasses[1] = DataArray<UInt32>::GetStaticClass();
			break;
		case OverlayForm::Two:
			m_ArgClasses[0] = polyAttrClass;
			m_ArgClasses[1] = polyAttrClass;
			break;
		case OverlayForm::TwoGrouped:
			m_ArgClasses[0] = polyAttrClass;
			m_ArgClasses[1] = polyAttrClass;
			m_ArgClasses[2] = DataArray<UInt32>::GetStaticClass();
			m_ArgClasses[3] = DataArray<UInt32>::GetStaticClass();
			break;
		}
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == NrArgs(m_Form));
		bool oneSet = IsOneSet(m_Form), grouped = IsGrouped(m_Form);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = oneSet ? arg1A : AsDataItem(args[1]);
		assert(arg1A);
		assert(arg2A);

		const AbstrUnit* domain1Unit = arg1A->GetAbstrDomainUnit(); bool e1IsVoid = domain1Unit->GetValueType() == ValueWrap<Void>::GetStaticClass();
		const AbstrUnit* values1Unit = arg1A->GetAbstrValuesUnit();

		const AbstrUnit* domain2Unit = arg2A->GetAbstrDomainUnit(); bool e2IsVoid = domain2Unit->GetValueType() == ValueWrap<Void>::GetStaticClass();
		const AbstrUnit* values2Unit = arg2A->GetAbstrValuesUnit();

		values1Unit->UnifyValues(values2Unit, "v1", "v2", UM_Throw);

		// the groups: one per polygon of each argument, both of the same values unit
		const AbstrDataItem* group1A = !grouped ? nullptr : AsDataItem(args[oneSet ? 1 : 2]);
		const AbstrDataItem* group2A = !grouped ? nullptr : oneSet ? group1A : AsDataItem(args[3]);
		if (grouped)
		{
			domain1Unit->UnifyDomain(group1A->GetAbstrDomainUnit(), "the domain of the first polygons", "the domain of the first groups", UM_Throw);
			if (!oneSet)
			{
				domain2Unit->UnifyDomain(group2A->GetAbstrDomainUnit(), "the domain of the second polygons", "the domain of the second groups", UM_Throw);
				group1A->GetAbstrValuesUnit()->UnifyValues(group2A->GetAbstrValuesUnit(), "the values of the first groups", "the values of the second groups", UM_Throw);
			}
		}

		auto res_owner = Unit<ResultingDomainType>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew()); auto res = res_owner.get();
		resultHolder = res;

		AbstrDataItem* resG = (!m_MustCreateGeometries) ? nullptr : CreateDataItem(res, s_tGM, res, values1Unit, ValueComposition::Polygon).get(); // owned by res
		AbstrDataItem* res1 = e1IsVoid                  ? nullptr : CreateDataItem(res, s_tFR, res, domain1Unit).get(); // owned by res
		AbstrDataItem* res2 = e2IsVoid                  ? nullptr : CreateDataItem(res, s_tSR, res, domain2Unit).get(); // owned by res

		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			auto itemRef = resultHolder.GetProgressPrefix(); // #795: names the config item, also for an intermediate result

			// the groups, by the index of a polygon in its domain, over all tiles
			std::unique_ptr<OverlayGroupPairs> groups;
			if (grouped)
			{
				auto readGroups = [](const AbstrDataItem* groupA, std::vector<UInt32>& values)
					{
						DataReadLock groupLock(groupA);
						auto groupData = const_array_cast<UInt32>(groupA);
						const AbstrUnit* domain = groupA->GetAbstrDomainUnit();
						values.resize(domain->GetCount());
						for (tile_id t = 0, te = domain->GetNrTiles(); t != te; ++t)
						{
							ReadableTileLock tileLock(groupA->GetCurrRefObj().get(), t);
							auto tile = groupData->GetTile(t);
							std::copy(tile.begin(), tile.end(), values.begin() + domain->GetTileFirstIndex(t));
						}
					};
				groups = std::make_unique<OverlayGroupPairs>();
				groups->symmetric = oneSet;
				readGroups(group1A, groups->a);
				if (oneSet)
					groups->b = groups->a;
				else
					readGroups(group2A, groups->b);
			}
			OverlayGroupPairs* groupsPtr = groups.get();

			ResourceHandle resData;
			ResourceHandle pointBoxDataHandle;

			for (tile_id t=0, te = domain1Unit->GetNrTiles(); t != te; ++t)
			{
				ReadableTileLock readPointLock (arg1A->GetCurrRefObj().get(), t);
				CreatePointHandle(arg1A, t, pointBoxDataHandle);
			}

			std::atomic<tile_id> intersectCount = 0;
			PolygonOperContexts contexts([this] { return CreateContext(); }); // one per thread, for every block of elements it works on

			for (tile_id u=0, ue = domain2Unit->GetNrTiles(); u != ue; ++u)
			{
				ReadableTileLock readPolyLock (arg2A->GetCurrRefObj().get(), u);
				ResourceHandle polyInfoHandle;
				CreatePolyHandle(arg2A, u, polyInfoHandle);

				leveled_critical_section resInsertSection(item_level_type(0), ord_level_type::SpecificOperatorGroup, "PolygonOverlay.InsertSection");

				parallel_tileloop(domain1Unit->GetNrTiles(), [this, &resInsertSection, arg1A, arg2A, u, &pointBoxDataHandle, &polyInfoHandle, &resData, &intersectCount, &contexts, groupsPtr](tile_id t)->void
					{
						if (this->IsIntersecting(t, u, pointBoxDataHandle, polyInfoHandle))
						{
							ReadableTileLock readPoly1Lock (arg1A->GetCurrRefObj().get(), t);

							Calculate(resData, resInsertSection, arg1A, arg2A, t, u, polyInfoHandle, contexts, groupsPtr);

							++intersectCount;
						}
					}
				);
				reportF(SeverityTypeID::ST_MajorTrace, "{}{} with {} tiles of first argument and after matching {} / {} tiles of second argument, {} intersecting tiles were processed."
					, itemRef.c_str()
					, GetGroup()->GetNameStr()
					, AsString(domain1Unit->GetNrTiles())
					, AsString(u+1), AsString(ue)
					, AsString(intersectCount.load())
				);
			}

			StoreRes(res, resG, res1, res2, resData, groupsPtr);
		}
		return true;
	}
	virtual void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, ResourceHandle& polyInfoHandle) const =0;
	virtual void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const =0;
	virtual bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const=0;
	// groups: those of the grouped forms; nullptr otherwise
	virtual void Calculate(ResourceHandle& resData, leveled_critical_section& resInsertSection, const AbstrDataItem* poly1DataA, const AbstrDataItem* poly2DataA, tile_id t, tile_id u, const ResourceHandle& polyInfoHandle, PolygonOperContexts& contexts
		, OverlayGroupPairs* groups) const=0;
	virtual std::unique_ptr<PolygonOperContext> CreateContext() const { return std::make_unique<PolygonOperContext>(); }
	virtual void StoreRes(AbstrUnit* res, AbstrDataItem* resG, AbstrDataItem* res1, AbstrDataItem* res2, ResourceHandle& resData, const OverlayGroupPairs* groups) const=0;

	bool m_MustCreateGeometries = true, m_OnlyForwardMatches = false;
	OverlayForm m_Form = OverlayForm::Two;
};

// ConvexPremise (with the dms_ library, without geometries): dms_convex_polygon_connectivity, whose pairs are
// decided by ConvexOverlap instead of the sweep (#1305)
template <typename P, geometry_library GL, bool MustProduceGeometries, bool ConvexPremise = false>
class PolygonOverlayOperator : public AbstrPolygonOverlayOperator
{
	static_assert(!ConvexPremise || (GL == geometry_library::dms && !MustProduceGeometries));
	using PointType = P;
	using PolygonType = sequence_traits<PointType>::container_type;
	typedef Unit<PointType>         PointUnitType;
	typedef Range<PointType>        BoxType;
	typedef std::vector<BoxType>    BoxArrayType;

	using ArgType = DataArray<PolygonType>;

	struct EmptyBase {};
	struct GeoBase 
	{
		PolygonType m_Geometry;
	};

	using ResGeometryType = std::conditional_t<MustProduceGeometries, GeoBase, EmptyBase>;
	struct ResDataElemType : ResGeometryType
	{
		ResDataElemType(const Point<SizeT>& orgRels)
			: m_OrgRel(orgRels) {}

		Point<SizeT> m_OrgRel = {SizeT(-1), SizeT(-1)};

		bool operator < (const ResDataElemType& oth) { return m_OrgRel < oth.m_OrgRel;  }
	};

	using ResTileDataType = std::vector<ResDataElemType>;
	using ResDataType     = std::map<Point<tile_id>, ResTileDataType>;

	using ScalarType = scalar_of_t<PointType>;
	using SpatialIndexType = SpatialIndex<ScalarType, typename ArgType::const_iterator>;
	using SpatialIndexArrayType = std::vector<SpatialIndexType>;

	// A polygon of the second argument as the library of this operator takes it; bp_ and dms_ take the
	// point sequence itself.
	using ConvertedPolygonType = std::conditional_t<GL == geometry_library::boost_geometry, bg_multi_polygon_t
		, std::conditional_t<GL == geometry_library::cgal, CGAL_Traits::Polygon_set
		, std::conditional_t<GL == geometry_library::geos, std::unique_ptr<geos::geom::Geometry>
		, bool>>>;

public:
	PolygonOverlayOperator(AbstrOperGroup& gr, bool unaryOperation)
		:	PolygonOverlayOperator(gr, unaryOperation ? OverlayForm::One : OverlayForm::Two)
	{}
	PolygonOverlayOperator(AbstrOperGroup& gr, OverlayForm form)
		:	AbstrPolygonOverlayOperator(gr, ArgType::GetStaticClass(), MustProduceGeometries, form)
	{
		if constexpr (GL == geometry_library::geos && (!std::is_floating_point_v<ScalarType> || sizeof(ScalarType) < 8))
		{
			GetGeosNonDPointDeprecationFlag(); // throw when version > 20
		}
	}

	// Override Operator
	void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, ResourceHandle& polyInfoHandle) const override
	{
		auto polyData  = const_array_cast<PolygonType>(polyDataA);
		assert(polyData); 

		auto polyArray = polyData->GetTile(u);
		polyInfoHandle = makeResource<SpatialIndexType>(polyArray.begin(), polyArray.end(), 0);
	}

	void CreatePointHandle(const AbstrDataItem* polyDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const override
	{
		if (!pointBoxDataHandle)
			pointBoxDataHandle = makeResource<BoxArrayType>(polyDataA->GetAbstrDomainUnit()->GetNrTiles());
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);

		auto polyData = const_array_cast<PolygonType>(polyDataA);
		assert(polyData); 

		auto polyArray = polyData->GetTile(t);
		assert(t < boxArray.size());
		boxArray[t] = RangeFromSequence(polyArray.begin(), polyArray.end());
	}

	bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const override
	{
		BoxArrayType&     boxArray   = GetAs<BoxArrayType>(pointBoxDataHandle);
		SpatialIndexType* spIndexPtr = GetOptional<SpatialIndexType>(polyInfoHandle);

		return ::IsIntersecting(spIndexPtr->GetBoundingBox(), boxArray[t]);
	}

	std::unique_ptr<PolygonOperContext> CreateContext() const override
	{
		if constexpr (GL == geometry_library::dms)
			return std::make_unique<DmsEngineContext<P>>(dms_overlay::BoolOp::Intersection, "dms_overlay_polygon");
		else
			return AbstrPolygonOverlayOperator::CreateContext();
	}

	void Calculate(ResourceHandle& resDataHandle, leveled_critical_section& resInsertSection, const AbstrDataItem* poly1DataA, const AbstrDataItem* poly2DataA, tile_id t, tile_id u, const ResourceHandle& polyInfoHandle, PolygonOperContexts& contexts
		, OverlayGroupPairs* groups) const override
	{
		if constexpr (GL == geometry_library::geos && (!std::is_floating_point_v<scalar_of_t<P> > || sizeof(scalar_of_t<P>) < 8))
		{
			if (GetGeosNonDPointDeprecationFlag() == oper_policy::obsolete)
				throwErrorF("PolygonOverlayOperator", "GEOS-based polygon operation {} are no longer supported for non-double-precision point types", this->GetGroup()->GetNameStr());
			reportF(SeverityTypeID::ST_Warning, "GEOS-based polygon operation {} are no longer supported for non-double-precision point types", this->GetGroup()->GetNameStr());
		}
		auto poly1Data = const_array_cast<PolygonType>(poly1DataA);
		auto poly2Data = const_array_cast<PolygonType>(poly2DataA);

		assert(poly1Data); 
		assert(poly2Data);

		auto poly1Array = poly1Data->GetTile(t);
		auto poly2Array = poly2Data->GetTile(u);

		SizeT p1Offset = poly1DataA->GetAbstrDomainUnit()->GetTileFirstIndex(t);
		SizeT p2Offset = poly2DataA->GetAbstrDomainUnit()->GetTileFirstIndex(u);

		const SpatialIndexType* spIndexPtr = GetOptional<SpatialIndexType>(polyInfoHandle);

		using box_iter_type =typename SpatialIndexType::template iterator<BoxType>;
		using coordinate_type = scalar_of_t<P>;
		using polygon_with_holes_type = bp::polygon_with_holes_data<coordinate_type>;
		using polygon_set_type = bp::polygon_set_data< coordinate_type >;

		using res_data_elem_type = ResDataElemType;

		ResTileDataType* resTileData = nullptr;
		if (!resTileData)
		{
			leveled_critical_section::scoped_lock resLock(resInsertSection); // free this lock after *resTileData has been created.

			if (!resDataHandle)
				resDataHandle = makeResource<ResDataType>();
			ResDataType& resData = GetAs<ResDataType>(resDataHandle);
			resTileData = &(resData[Point<tile_id>(t, u)]);
		}
		assert(resTileData);

		leveled_critical_section resLocalAdditionSection(item_level_type(0), ord_level_type::SpecificOperator, "Polygon.LocalAdditionSection");

		// The elements of tile t run in blocks, in parallel; a first argument of one tile ran on one thread.
		// A block converts a polygon of the second argument once, when one of its elements first meets it,
		// and bg_ and geos_ check it, and clean it if need be, at that moment only; each element is converted
		// and checked once for all its candidates. Both were done for every candidate pair (GEO-A37).
		// StoreRes sorts the results of a tile pair, so the order in which the blocks finish does not show.
		using ConvertedPolygons = std::unordered_map<SizeT, ConvertedPolygonType>; // by the index of the polygon in the tile of the second argument
		bool onlyForwardMatches = this->m_OnlyForwardMatches;
		// a pair is skipped before any geometry is touched: in a one-set form when it does not run forward,
		// and in a grouped form when both have the same group or an earlier pair of their groups is known
		// (#1305); a pair that is found is told to the groups, so that the later ones of its groups are skipped
		auto skipPair = [onlyForwardMatches, groups](const Point<SizeT>& r) -> bool
			{
				if (onlyForwardMatches && r.first >= r.second)
					return true;
				return groups && groups->Skip(r);
			};
		auto foundPair = [groups](const Point<SizeT>& r)
			{
				if (groups)
					groups->Found(r);
			};
		auto processElement = [p1Offset, p2Offset, &poly1Array, &poly2Array, spIndexPtr, resTileData, &resLocalAdditionSection, &skipPair, &foundPair](SizeT i, PolygonOperContext* ctx, ConvertedPolygons& converted)->void
		{
			Point<SizeT> orgRels;
			PolygonType lastResGeometry;
			try {
				auto polyPtr = poly1Array.begin() + i;
				SizeT p1_rel = p1Offset + i;
				BoxType bbox = RangeFromSequence(polyPtr->begin(), polyPtr->end());
				if (!::IsIntersecting(spIndexPtr->GetBoundingBox(), bbox))
					return;

				if constexpr (GL == geometry_library::boost_polygon)
				{
					typename polygon_set_type::clean_resources psdCleanResources;
					polygon_set_type geometry;
					for (box_iter_type iter = spIndexPtr->begin(bbox); iter; ++iter)
					{
						orgRels.first = p1_rel;
						orgRels.second = p2Offset + (((*iter)->get_ptr()) - poly2Array.begin());
						if (skipPair(orgRels))
							continue;
						using namespace bp::operators;
						bp::assign(geometry, *((*iter)->get_ptr()) & *polyPtr, psdCleanResources); // intersection

						if (!geometry.size(psdCleanResources))
							continue;

						if constexpr (MustProduceGeometries)
							bp_assign(lastResGeometry, geometry, psdCleanResources);

						foundPair(orgRels);
						leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
						resTileData->emplace_back(orgRels);
						if constexpr (MustProduceGeometries)
							resTileData->back().m_Geometry = std::move(lastResGeometry);
					}
				}
				else if constexpr (GL == geometry_library::boost_geometry)
				{
					box_iter_type iter = spIndexPtr->begin(bbox); if (!iter) return;

					bg_ring_t helperRing;
					bg_polygon_t helperPolygon;
					bg_multi_polygon_t currMP1, resMP;

					auto checkAndClean = [](bg_multi_polygon_t& mp)
						{
							checkWindingOrders(mp);
							if (!boost::geometry::is_valid(mp))
								mp = clean_bg_geometry(std::move(mp));
						};

					assign_multi_polygon(currMP1, *polyPtr, true, helperPolygon, helperRing);
					if (currMP1.empty())
						return;
					checkAndClean(currMP1);

					bg_intersection intersectionFunctor;
					for (; iter; ++iter)
					{
						SizeT j = ((*iter)->get_ptr()) - poly2Array.begin();
						orgRels.first = p1_rel;
						orgRels.second = p2Offset + j;
						if (skipPair(orgRels))
							continue;

						auto [pos, isNew] = converted.try_emplace(j);
						if (isNew)
						{
							assign_multi_polygon(pos->second, *((*iter)->get_ptr()), true, helperPolygon, helperRing);
							checkAndClean(pos->second);
						}

						resMP.clear();
						intersectionFunctor(currMP1, pos->second, resMP, true, true);
						if (resMP.empty())
							continue;

						if constexpr (MustProduceGeometries)
							bg_store_multi_polygon(lastResGeometry, resMP);

						foundPair(orgRels);
						leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
						resTileData->emplace_back(orgRels);
						if constexpr (MustProduceGeometries)
							resTileData->back().m_Geometry = std::move(lastResGeometry);
					};

				}
				else if constexpr (GL == geometry_library::cgal)
				{
					CGAL_Traits::Polygon_set poly1;
					CGAL_Traits::Polygon_with_holes helperPoly;
					CGAL_Traits::Ring helperRing;

					assign_multi_polygon(poly1, *polyPtr, true, helperPoly, helperRing);

					for (box_iter_type iter = spIndexPtr->begin(bbox); iter; ++iter)
					{
						orgRels.first = p1_rel;
						orgRels.second = p2Offset + (((*iter)->get_ptr()) - poly2Array.begin());
						if (skipPair(orgRels))
							continue;

						SizeT j = ((*iter)->get_ptr()) - poly2Array.begin();
						auto [pos, isNew] = converted.try_emplace(j);
						if (isNew)
							assign_multi_polygon(pos->second, *((*iter)->get_ptr()), true, helperPoly, helperRing);

						CGAL_Traits::Polygon_set res;

						res.intersection(poly1, pos->second);

						if (res.is_empty())
							continue;

						if constexpr (MustProduceGeometries)
							cgal_assign_polygon_set(lastResGeometry, res);

						foundPair(orgRels);
						leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
						resTileData->push_back(orgRels);
						if constexpr (MustProduceGeometries)
							resTileData->back().m_Geometry = std::move(lastResGeometry);
					}
				}
				else if constexpr (GL == geometry_library::geos)
				{
					auto checkAndClean = [](std::unique_ptr<geos::geom::Geometry>& mp)
						{
							if (mp && !mp->isValid())
								mp = clean_geos_geometry(mp.get());
						};

					auto mp1 = geos_create_polygons(*polyPtr);
					checkAndClean(mp1);
					geos_intersection intersectionFunctor;

					for (box_iter_type iter = spIndexPtr->begin(bbox); iter; ++iter)
					{
						SizeT j = ((*iter)->get_ptr()) - poly2Array.begin();
						orgRels.first = p1_rel;
						orgRels.second = p2Offset + j;
						if (skipPair(orgRels))
							continue;

						auto [pos, isNew] = converted.try_emplace(j);
						if (isNew)
						{
							pos->second = geos_create_polygons(*((*iter)->get_ptr()));
							checkAndClean(pos->second);
						}

						auto res = intersectionFunctor(mp1.get(), pos->second.get(), true, true);

						if (!res || res->isEmpty())
							continue;

						if constexpr (MustProduceGeometries)
							geos_assign_geometry(lastResGeometry, res.get());

						foundPair(orgRels);
						leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
						resTileData->push_back(orgRels);
						if constexpr (MustProduceGeometries)
							resTileData->back().m_Geometry = std::move(lastResGeometry);
					}
				}
				else if constexpr (GL == geometry_library::dms)
				{
					// The engine of this block's context, reused over every candidate pair of every
					// element of the block, and by the blocks that take the context after it: its
					// scratch is what the sweep allocates. Each pair is an independent binary
					// intersection, so it derives its own frame, exactly as dms_intersect does.
					dms_overlay::DmsOverlayEngine<P>& engine = DmsEngineContext<P>::EngineOf(ctx);

					for (box_iter_type iter = spIndexPtr->begin(bbox); iter; ++iter)
					{
						orgRels.first = p1_rel;
						orgRels.second = p2Offset + (((*iter)->get_ptr()) - poly2Array.begin());
						if (skipPair(orgRels))
							continue;

						// Compute keeps the rings and says whether they enclose anything, so the
						// connectivity variant never pays for a geometry it would throw away.
						if constexpr (ConvexPremise)
						{
							if (!ConvexOverlap(*polyPtr, *((*iter)->get_ptr())))
								continue;
						}
						else if (!engine.Compute(dms_overlay::BoolOp::Intersection, *polyPtr, *((*iter)->get_ptr())))
							continue;

						if constexpr (MustProduceGeometries)
							engine.Store(lastResGeometry);

						foundPair(orgRels);
						leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
						resTileData->push_back(orgRels);
						if constexpr (MustProduceGeometries)
							resTileData->back().m_Geometry = std::move(lastResGeometry);
					}
				}
			}
			catch (...)
			{
				auto errMsg = catchException(true);
				errMsg->TellExtraF("while processing intersection of row {} with row {}", orgRels.first, orgRels.second);
				throw DmsException(errMsg);
			}
		};

		SizeT nrElems = poly1Array.size();
		const SizeT blockSize = element_block_size(nrElems, 256); // fewer elements per block when the tile has few (#1205)
		parallel_for<SizeT>((nrElems + blockSize - 1) / blockSize, [&processElement, &contexts, nrElems, blockSize](SizeT blockNr)->void
			{
				auto ctx = contexts.local();
				ConvertedPolygons converted;
				for (SizeT i = blockNr * blockSize, ie = std::min(nrElems, i + blockSize); i != ie; ++i)
					processElement(i, ctx.get(), converted);
			}
		);
	}

	void StoreRes(AbstrUnit* res, AbstrDataItem* resG, AbstrDataItem* res1, AbstrDataItem* res2, ResourceHandle& resDataHandle, const OverlayGroupPairs* groups) const override
	{
		ResDataType* resData = GetOptional<ResDataType>(resDataHandle);

		// the grouped forms keep one pair per pair of groups: the first, whichever thread found it (#1305)
		if (resData && groups)
			for (auto& resTiles : *resData)
				std::erase_if(resTiles.second, [groups](const ResDataElemType& e) { return !groups->IsFirst(e.m_OrgRel); });

		SizeT count = 0;
		if (resData)
			for (auto& resTiles : *resData) // ordered by (t, u)
				count += resTiles.second.size();
		res->SetCount(ThrowingConvert<ResultingDomainType>(count));

		locked_tile_write_channel<PolygonType> resGWriter(resG);

		// first_rel and second_rel are row numbers of the arguments' domains; the index assigners turn them
		// into values of those domains, whatever their value type and wherever their range starts, as
		// polygon_connectivity does. They were written through a UInt32 channel, whose checked cast failed
		// for any other domain type (twelve provinces in a unit<uint8>), and which wrote the row number
		// instead of the value on a uint32 domain that does not start at 0.
		std::optional<DataWriteLock> res1Lock, res2Lock;
		std::optional<IndexAssignerSizeT> res1Indices, res2Indices;
		if (res1) { res1Lock.emplace(res1); res1Indices.emplace(res1, res1Lock->get(), no_tile, 0, count); }
		if (res2) { res2Lock.emplace(res2); res2Indices.emplace(res2, res2Lock->get(), no_tile, 0, count); }

		SizeT i = 0;
		if (resData)
		{
			for (auto& resTiles : *resData) // ordered by (t, u)
			{
				ResTileDataType& resTileData = resTiles.second;
				std::sort(resTileData.begin(), resTileData.end()); // sort on (m_OrgRel)

				for (auto& resElemData: resTileData)
				{
					if constexpr (MustProduceGeometries)
						if (resG) resGWriter.Write(std::move(resElemData.m_Geometry));
					if (res1Indices) res1Indices->m_Indices[i] = resElemData.m_OrgRel.first;
					if (res2Indices) res2Indices->m_Indices[i] = resElemData.m_OrgRel.second;
					++i;
				}
			}
		}
		MG_CHECK(i == count);

		if constexpr (MustProduceGeometries)
			if (resG) { MG_CHECK(resGWriter.IsEndOfChannel()); resGWriter.Commit(); }
		if (res1Indices) { res1Indices->Store(); res1Lock->Commit(); }
		if (res2Indices) { res2Indices->Store(); res2Lock->Commit(); }
	}
};

// *****************************************************************************
//	UnionPolygon func
// *****************************************************************************

#include "IndexGetterCreator.h"

enum class PolygonFlags {
	none = 0,
	F_DoSplit = 1,
	F_DoUnion = 2,
	F_HasPartition = 4,
	F_DoPartUnion = 6,
	F_Convex = 8, // with F_DoSplit: dms_split_convex_polygon, strictly convex parts (#1300)
	F_ConvexMin = 0x1000, // with F_Convex: dms_split_convex_polygon_keilsnoeyink, the minimum for rings without holes (#1305)

	F_Inflate1 = 0x0010,
	F_Deflate1 = 0x0020,
	F_Filter1 = 0x0030,
	F_I4HV1 = 0x0040,
	F_I4D1 = 0x0050,
	F_I8D1 = 0x0060,
	F_I16D1 = 0x0070,
	F_IXHV1 = 0x0080,
	F_IXD1 = 0x0090,
	F_D4HV1 = 0x00A0,
	F_D4D1 = 0x00B0,
	F_D8D1 = 0x00C0,
	F_D16D1 = 0x00D0,
	F_DXHV1 = 0x00E0,
	F_DXD1 = 0x00F0,
	F_Mask1 = 0x00F0,

	F_Inflate2 = 0x0100,
	F_Deflate2 = 0x0200,
	F_Filter2 = 0x0300,
	F_I4HV2 = 0x0400,
	F_I4D2 = 0x0500,
	F_I8D2 = 0x0600,
	F_I16D2 = 0x0700,
	F_IXHV2 = 0x0800,
	F_IXD2 = 0x0900,
	F_D4HV2 = 0x0A00,
	F_D4D2 = 0x0B00,
	F_D8D2 = 0x0C00,
	F_D16D2 = 0x0D00,
	F_DXHV2 = 0x0E00,
	F_DXD2 = 0x0F00,
	F_Mask2 = 0x0F00,
};

template <> inline constexpr bool is_bitmask_enum<PolygonFlags> = true;

template <typename C>
boost::polygon::rectangle_data<C> get_enclosing_rectangle(const boost::polygon::rectangle_data<C>& a, const boost::polygon::rectangle_data<C>& b) {
	using namespace boost::polygon;
	C min_x = std::min(a.get(HORIZONTAL).get(LOW ), b.get(HORIZONTAL).get(LOW ));
	C min_y = std::min(a.get(VERTICAL  ).get(LOW ), b.get(VERTICAL  ).get(LOW ));
	C max_x = std::max(a.get(HORIZONTAL).get(HIGH), b.get(HORIZONTAL).get(HIGH));
	C max_y = std::max(a.get(VERTICAL  ).get(HIGH), b.get(VERTICAL  ).get(HIGH));

	return { boost::polygon::interval_data<C>(min_x, max_x), boost::polygon::interval_data<C>(min_y, max_y) };
}

template <typename C, typename GT2>
void dms_insert(bp::polygon_set_data<C>& lvalue, const GT2& rvalue)
{
	using traits_t = bp_union_poly_traits<C>;
	if (rvalue.size() == 0)
		return;


	auto rRange = Range<Point<C>>(rvalue.begin(), rvalue.end(), false, false);
	auto bpRect = boost::polygon::rectangle_data<C>(
		boost::polygon::interval_data<C>(rRange.first.X(), rRange.second.X())
		, boost::polygon::interval_data<C>(rRange.first.Y(), rRange.second.Y())
	);

	typename traits_t::rect_type bpLeftRect = {};
	if (lvalue.extents(bpLeftRect))
		bpRect = get_enclosing_rectangle(bpRect, bpLeftRect);

	bool mustTranslate = coords_using_more_than_25_bits(bpRect);
	if (mustTranslate)
	{
		typename traits_t::point_type p;
		// translate to zero to avoid numerical round-off errors
		bp::center(p, bpRect);
		typename traits_t::point_type mp(-x(p), -y(p));
		bp::convolve(bpRect, mp);
		if (coords_using_more_than_25_bits(bpRect))
			throwErrorF("boost::polygon::insert", "extent of objects is {} after moving it with {}, which requires more than 25 bits for coordinates"
				, AsString(bpRect)
				, AsString(mp)
			);
		lvalue.move(mp);

		using point_vector = std::vector < Point<C> >;
		point_vector rvalueCopy(rvalue.begin(), rvalue.end());
		for (auto& rvcp : rvalueCopy)
			boost::polygon::convolve(rvcp, mp);

		using vector_traits = bp::polygon_set_traits<point_vector>;
		lvalue.insert(vector_traits::begin(rvalueCopy), vector_traits::end(rvalueCopy));

		lvalue.move(p);
		return;
	}

	using GT2_traits = bp::polygon_set_traits<GT2>;
	lvalue.insert(GT2_traits::begin(rvalue), GT2_traits::end(rvalue));
}

template <typename C, typename GT2>
void dms_assign(bp::polygon_set_data<C>& lvalue, const GT2& rvalue)
{
	lvalue.clear();
	dms_insert(lvalue, rvalue);
}

template <typename P, typename SequenceType, typename MPT>
void UnionPolygon(ResourceArrayHandle& r, SizeT n, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* permDataA, tile_id t, const AbstrOperGroup* whosCalling, Timer& processTimer, CharPtr itemRef = "")
{
	auto polyData = const_array_cast<SequenceType>(polyDataA);
	assert(polyData);
	assert(whosCalling);

	std::unique_ptr<IndexGetter> vg;

	if (permDataA)
		vg.reset( IndexGetterCreator::Create(permDataA, t) );

	auto polyArray = polyData->GetTile(t);

	if (!r)
		r.reset( ResourceArray<MPT>::create(n) );
	auto geometryTowerResourcePtr = debug_cast<ResourceArray<MPT>*>(r.get());
	assert(geometryTowerResourcePtr->size() == n);

	PolygonFlags unionPermState =
		(permDataA) ? PolygonFlags::F_DoPartUnion :
		(n==1)      ? PolygonFlags::F_DoUnion     : PolygonFlags::none;
	
//	typename polygon_set_data_type::clean_resources cleanResources;

	// insert each multi-polygon in polyArray in geometryPtr[part_rel] 
	for (auto pb=polyArray.begin(), pi=pb, pe=polyArray.end(); pi!=pe; ++pi)
	{
		auto geometryTowerPtr = geometryTowerResourcePtr->begin();
		if (unionPermState != PolygonFlags::F_DoUnion)
		{
			SizeT i = pi-pb;
			if (unionPermState != PolygonFlags::none)
			{
				assert(unionPermState == PolygonFlags::F_DoPartUnion);
				SizeT ri = vg->Get(i);	
				if (ri >= n)
				{
					if (!IsDefined(ri))
						continue;
					throwErrorF("Polygon", "Unexpected partion index {} at row {}", ri, i);
				}
				i = ri;
			}
			else
				i += tileOffset; // #1283: an unpartitioned element keeps its own place in the domain
			assert( i < n);
			geometryTowerPtr += i;
		}
		typename MPT::semi_group geometry = {};
		dms_assign(geometry, *pi);
		geometryTowerPtr->add(std::move(geometry));

		if (processTimer.PassedSecs())
		{
			reportF(SeverityTypeID::ST_MajorTrace, "{}{}: processed {} / {} sequences of tile {} / {}"
				, itemRef
				, whosCalling->GetNameStr()
				, AsString(pi - pb), AsString(pe - pb)
				, AsString(t), AsString(polyDataA->GetAbstrDomainUnit()->GetNrTiles())
			);
		}
	}
}

namespace std {
	static inline UInt32 abs(UInt32 _X)
    {
        return _X;
    }

}

struct AbstrPolygonOperator : public VariadicOperator
{
/* Variants, each line represents 2*3 operator-groups:

	[split_][[partitioned_]union_]polygon                  (geometry[, partitioning]);
	[split_][[partitioned_]union_]polygon_filtered         (geometry[, partitioning], minArea);
	[split_][[partitioned_]union_]polygon_inflated         (geometry[, partitioning], increment);
	[split_][[partitioned_]union_]polygon_deflated         (geometry[, partitioning], decrement);
	[split_][[partitioned_]union_]polygon_filtered_inflated(geometry[, partitioning], minArea,   increment);
	[split_][[partitioned_]union_]polygon_deflated_filtered(geometry[, partitioning], decrement, minArea  );
	[split_][[partitioned_]union_]polygon_deflated_inflated(geometry[, partitioning], decrement, increment);
	[split_][[partitioned_]union_]polygon_inflated_deflated(geometry[, partitioning], increment, decrement);

*/
	static arg_index CalcNrArgs(PolygonFlags f)
	{
		dms_assert(flags(f & PolygonFlags::F_DoUnion) || !flags(f & PolygonFlags::F_HasPartition));

		dms_assert(flags(f & PolygonFlags::F_Mask1)  || !flags(f & PolygonFlags::F_Mask2));

		arg_index nrArgs = 1;

		if (flags(f & PolygonFlags::F_HasPartition)) ++nrArgs;

		if (flags(f & PolygonFlags::F_Mask1)) ++nrArgs;
		if (flags(f & PolygonFlags::F_Mask2)) ++nrArgs;

		return nrArgs;
	}
	static const Class* ResultCls(const DataItemClass* polyAttrClass, PolygonFlags f)
	{
		if (flags(f & PolygonFlags::F_DoSplit))
			return Unit<UInt32>::GetStaticClass();
		return polyAttrClass;
	}
protected:
	PolygonFlags m_Flags;

	AbstrPolygonOperator(AbstrOperGroup* og, const DataItemClass* polyAttrClass, const DataItemClass* numericAttrClass, PolygonFlags f)
		:	VariadicOperator(og, ResultCls(polyAttrClass, f), CalcNrArgs(f) )
		,	m_Flags(f)
	{
		ClassCPtr* argClsIter = m_ArgClasses.get();
		*argClsIter++ = polyAttrClass;
		if (flags(f & PolygonFlags::F_HasPartition)) *argClsIter++ = AbstrDataItem::GetStaticClass(); // partition attribute

		if (flags(f & PolygonFlags::F_Mask1)) *argClsIter++ = numericAttrClass;
		if (flags(f & PolygonFlags::F_Mask2)) *argClsIter++ = numericAttrClass;

		dms_assert(m_ArgClassesEnd == argClsIter);
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
#if defined(MG_DEBUG_POLYGON)
		DBG_START("AbstrPolygon", "CreateResult", true);
		for (arg_index i = 0; i != args.size(); ++i)
		{
			DBG_TRACE(("arg {}: {}", i, args[i]->GetName().c_str()));
		}
#endif
		MG_CHECK(args.size() == CalcNrArgs(m_Flags));

		arg_index argCount = 0;
		const AbstrDataItem* argPoly = AsDataItem(args[argCount++]);
		CheckGeometryArgComposition(GetGroup(), argPoly, ValueComposition::Polygon);
		const AbstrDataItem* argPart = flags(m_Flags & PolygonFlags::F_HasPartition) ? AsDataItem(args[argCount++]) : nullptr;
		const AbstrDataItem* argNum1 = flags(m_Flags & PolygonFlags::F_Mask1       ) ? AsDataItem(args[argCount++]) : nullptr;
		const AbstrDataItem* argNum2 = flags(m_Flags & PolygonFlags::F_Mask2       ) ? AsDataItem(args[argCount++]) : nullptr;

		assert(args.size() == argCount);

		assert(argPoly); 

		const AbstrUnit* domain1Unit = argPoly->GetAbstrDomainUnit();
		const AbstrUnit* values1Unit = argPoly->GetAbstrValuesUnit();

		const AbstrUnit* resDomain = (argPart) ? argPart->GetAbstrValuesUnit() : flags(m_Flags & PolygonFlags::F_DoUnion) ? Unit<Void>::GetStaticClass()->CreateDefault() : domain1Unit;

		if (argPart)
			domain1Unit->UnifyDomain(argPart->GetAbstrDomainUnit(), "Domain of polygon attribute", "Domain of partitioning attribute", UM_Throw);
		if (argNum1)
			resDomain  ->UnifyDomain(argNum1->GetAbstrDomainUnit(), "Domain of result", "Domain of Num1", UnifyMode(UM_Throw | UM_AllowVoidRight));
		if (argNum2)
			resDomain  ->UnifyDomain(argNum2->GetAbstrDomainUnit(), "Domain of result", "Domain of Num2", UnifyMode(UM_Throw|UM_AllowVoidRight));

		AbstrDataItem* resGeometry;
		AbstrDataItem* resNrOrgEntity = nullptr;
		AbstrUnit*     resUnit;

		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			auto resUnit_owner = Unit<UInt32>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew()); resUnit = resUnit_owner.get();
			resUnit->SetTSF(TSF_Categorical);

			resultHolder = resUnit;
			resGeometry = CreateDataItem(resUnit, token::geometry, resUnit, values1Unit, ValueComposition::Polygon).get(); // owned by resUnit
			if (!resDomain->IsKindOf(Unit<Void>::GetStaticClass()))
			{
				resNrOrgEntity = CreateDataItem(resUnit, argPart ? token::part_rel : token::polygon_rel, resUnit, resDomain, ValueComposition::Single).get(); // owned by resUnit
				resNrOrgEntity->SetTSF(TSF_Categorical);
			}
		}
		else
		{
			resUnit = nullptr;
			if (!resultHolder)
				resultHolder = CreateCacheDataItem(resDomain, values1Unit, ValueComposition::Polygon);
			resGeometry = AsDataItem(resultHolder.GetNew());
		}

		if (mustCalc)
		{
			DataReadLock arg1Lock(argPoly);
			DataReadLock arg2Lock(argPart);
			DataReadLock arg3Lock(argNum1);
			DataReadLock arg4Lock(argNum2);

			Timer processTimer;
			auto itemRef = resultHolder.GetProgressPrefix(); // #795: names the config item, also for an intermediate result

			// One context per thread for the whole operation (#1306): a thread takes its context, with an
			// engine whose buffers have grown, for every block of elements and every tile it works on.
			// Calculate takes a context only for the stretch it works in, so that its parallel blocks find
			// the context of their thread free; a context still held there would make thread_scratch build
			// a fresh one for every block.
			PolygonOperContexts contexts([this] { return CreateContext(); });
			if (DoDelayStore())
			{
				SizeT domainCount = resDomain->GetCount();
				ResourceArrayHandle r;
				auto calculateTile = [this, &r, &contexts, domainCount, domain1Unit, argPoly, argPart, &processTimer, itemRefPtr = itemRef.c_str()](tile_id t)
				{
					ReadableTileLock readArg1Lock (argPoly->GetCurrRefObj().get(), t);
					ReadableTileLock readArg2Lock (argPart ? argPart->GetCurrRefObj().get() : nullptr, t);

					// #1283: r spans the whole domain here, so an unpartitioned element's slot is its tile's first index plus its index within the tile
					Calculate(r, domainCount, domain1Unit->GetTileFirstIndex(t), argPoly, argPart, t, contexts, processTimer, itemRefPtr);
				};
				tile_id te = domain1Unit->GetNrTiles();
				bool perElement = !flags(m_Flags & PolygonFlags::F_DoUnion) && !argPart;
				if (perElement && CalculatesElementsInParallel())
				{
					// A split without a union is delayed only because the count of its result must be known
					// before it is stored. Each element has a slot of its own there, and an operator that
					// computes the elements of a tile in parallel blocks gets the tiles one after another:
					// a domain of one tile then uses every thread too (#1306).
					for (tile_id t = 0; t != te; ++t)
						calculateTile(t);
				}
				else if (perElement && te > 1)
				{
					// the other backends compute an element per tile in turn: the tiles run in parallel, once
					// the first has made r (GEO-A38)
					calculateTile(0);
					parallel_tileloop(te - 1, [&calculateTile](tile_id t) { calculateTile(t + 1); });
				}
				else
				{
					// a union folds the elements of several tiles into one slot: the tiles run one after the other
					for (tile_id t = 0; t != te; ++t)
						calculateTile(t);
				}
				DataWriteLock resGeometryHandle; // will be assigned after establishing the count of resUnit
				auto ctx = contexts.local();
				Store(resUnit, resGeometry, resGeometryHandle, resNrOrgEntity, no_tile, 1, r, argNum1, argNum2, ctx.get(), processTimer, itemRef.c_str());
				resGeometryHandle.Commit();
			}
			else
			{
				DataWriteLock resGeometryHandle(resGeometry);
				auto tn = domain1Unit->GetNrTiles();
				// the tiles run concurrently here, each with a store of its own
				parallel_tileloop(tn, [this, &resultHolder, resUnit, resDomain, &resGeometryHandle, resNrOrgEntity, argPoly, argPart, argNum1, argNum2, tn, &processTimer, &contexts, itemRefPtr = itemRef.c_str()](tile_id t)
				{
					if (resultHolder.WasFailed(FailType::Data))
						resultHolder.ThrowFail();
					ResourceArrayHandle r;
					ReadableTileLock readArg1Lock (argPoly->GetCurrRefObj().get(), t);
					ReadableTileLock readArg2Lock (argPart ? argPart->GetCurrRefObj().get() : nullptr, t);

					Calculate(r, resDomain->GetTileSize(t), 0, argPoly, argPart, t, contexts, processTimer, itemRefPtr); // r is this tile only
					auto ctx = contexts.local();
					Store(resUnit, nullptr, resGeometryHandle, resNrOrgEntity, t, tn, r, argNum1, argNum2, ctx.get(), processTimer, itemRefPtr);
				});
				resGeometryHandle.Commit();
			}
		}
		return true;
	}
	bool DoDelayStore() const 
	{
		return flags(m_Flags & (PolygonFlags::F_DoSplit | PolygonFlags::F_DoUnion));
	}
	void ProcessNumOper( ResourceArrayHandle& r, const AbstrDataItem* argNum, tile_id t, tile_id tn, PolygonFlags f, Timer& processTimer, CharPtr itemRef = "") const
	{
		if (f == PolygonFlags::none)
			return;

		assert(r);
		assert(argNum);

		// On the delayed path of a split or union the tiles have been joined and t is no_tile: there
		// is no single tile of an attribute to lock, and ProcessNumOperImpl reads it whole.
		bool numIsParam = argNum->HasVoidDomainGuarantee();
		ReadableTileLock readNum1Lock (numIsParam || t != no_tile ? argNum->GetCurrRefObj().get() : nullptr, numIsParam ? 0 : t);

		switch (f) {
			case PolygonFlags::F_Inflate1:
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}.Inflate tile {}", itemRef, GetGroup()->GetNameStr(), t);
				break;
			case PolygonFlags::F_Deflate1:
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}.Deflate tile {}", itemRef, GetGroup()->GetNameStr(), t);
				break;
			case PolygonFlags::F_Filter1:
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}.Filter tile {}", itemRef, GetGroup()->GetNameStr(), t);
				break;
			default:
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}.Operation {} tile {}", itemRef, GetGroup()->GetNameStr(), int(f) / int(PolygonFlags::F_Inflate1), t); // DEBUG
				break;
		}

		ProcessNumOperImpl(r, argNum, t, tn, f, processTimer, itemRef);
	}
	void Store (AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryHandle, AbstrDataItem* resNrOrgEntity, tile_id t, tile_id tn, ResourceArrayHandle& r, const AbstrDataItem* argNum1, const AbstrDataItem* argNum2, PolygonOperContext* ctx, Timer& processTimer, CharPtr itemRef = "") const
	{
		if (r)
		{
			constexpr int mask_ratio = int(PolygonFlags::F_Mask2) / int(PolygonFlags::F_Mask1);
			ProcessNumOper(r, argNum1, t, tn, m_Flags & PolygonFlags::F_Mask1, processTimer, itemRef);
			ProcessNumOper(r, argNum2, t, tn, PolygonFlags((int(m_Flags) & int(PolygonFlags::F_Mask2)) / mask_ratio), processTimer, itemRef);
		}
#if defined(MG_DEBUG_POLYGON)
		reportF(ST_MajorTrace, "UnionPolygon.Store {}", t);
#endif //defined(MG_DEBUG_POLYGON)
		StoreImpl(resUnit, resGeometry, resGeometryHandle, resNrOrgEntity, t, r, ctx);
	}
	virtual std::unique_ptr<PolygonOperContext> CreateContext() const { return std::make_unique<PolygonOperContext>(); }
	// whether Calculate computes the elements of a tile in parallel blocks, where each element has a slot of its own (#1306)
	virtual bool CalculatesElementsInParallel() const { return false; }
	// contexts: one per thread for the whole operation; Calculate takes this thread's for as long as it works with it
	virtual void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const=0;
	virtual void StoreImpl(AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const=0;
	virtual void ProcessNumOperImpl(ResourceArrayHandle& r, const AbstrDataItem* argNum, tile_id numT, tile_id tn, PolygonFlags f, Timer& processTimer, CharPtr itemRef = "") const {}
};

template <typename C>
void SetKernel(typename bp_union_poly_traits<C>::ring_type& kernel, Float64 value, PolygonFlags f)
{
	using traits_t = bp_union_poly_traits<C>;

	if (f <= PolygonFlags::F_Filter1)
		return;

	// The twelve _i*/_d* suffixes pair up two by two: the ring is identical, only the convolution
	// direction differs (the `substract` argument that ProcessNumOperImpl derives from
	// flag >= F_D4HV1). Issue #917 split shape from direction so that the xx_minkowski_sum /
	// xx_minkowski_difference operators can take the shape as an argument; this function is now a
	// thin adapter over that shared definition, which is what makes "the named variant reproduces
	// the deprecated suffixed operator" true by construction rather than by coincidence.
	MinkowskiKernelShape shape;
	switch (f) {
	case PolygonFlags::F_I4HV1: case PolygonFlags::F_D4HV1: shape = MinkowskiKernelShape::k4HV; break;
	case PolygonFlags::F_I4D1:  case PolygonFlags::F_D4D1:  shape = MinkowskiKernelShape::k4D;  break;
	case PolygonFlags::F_I8D1:  case PolygonFlags::F_D8D1:  shape = MinkowskiKernelShape::k8D;  break;
	case PolygonFlags::F_I16D1: case PolygonFlags::F_D16D1: shape = MinkowskiKernelShape::k16D; break;
	case PolygonFlags::F_IXHV1: case PolygonFlags::F_DXHV1: shape = MinkowskiKernelShape::kXHV; break;
	case PolygonFlags::F_IXD1:  case PolygonFlags::F_DXD1:  shape = MinkowskiKernelShape::kXD;  break;
	default: return; // F_Inflate1 / F_Deflate1 / F_Filter1 resize or keep; they have no kernel ring
	}

	auto ring = MakeMinkowskiKernel(shape, value);

	kernel.clear();
	kernel.reserve(ring.size());
	for (auto p : ring)
		kernel.push_back(typename traits_t::point_type(p.X(), p.Y()));
}

template<typename C>
struct union_bp_polygonsets
{
	using traits_t = bp_union_poly_traits<C>;
	using polygon_set_data = typename traits_t::polygon_set_data_type;
	void operator()(polygon_set_data& lvalue, polygon_set_data&& rvalue) const
	{
		typename traits_t::rect_type bpRightRect;
		if (!rvalue.extents(bpRightRect))
			return; // nothing to merge

		typename traits_t::rect_type bpRect;
		if (lvalue.extents(bpRect))
		{
			bpRect = get_enclosing_rectangle(bpRect, bpRightRect);

			bool mustTranslate = coords_using_more_than_25_bits(bpRect);
			if (mustTranslate)
			{
				typename traits_t::point_type p = {};
				// translate to zero to avoid numerical round-off errors
				bp::center(p, bpRect);
				typename traits_t::point_type mp(-x(p), -y(p));
				bp::convolve(bpRect, mp);
				if (coords_using_more_than_25_bits(bpRect))
					throwErrorF("union_bp_polygonsets", "extent of objects is {} after moving it with {}, which requires more than 25 bits for coordinates"
						, AsString(bpRect)
						, AsString(mp)
					);
				lvalue.move(mp);
				rvalue.move(mp);

				lvalue.insert(std::move(rvalue));

				lvalue.move(p);
				return;
			}


		}
		lvalue.insert(std::move(rvalue));
	}
};

template <typename P>
class BpPolygonOperator : public AbstrPolygonOperator
{
	using SequenceType = typename sequence_traits<P>::container_type;
	using traits_t = bp_union_poly_traits<scalar_of_t<P>>;

	using ScalarType = typename traits_t::coordinate_type;
	using PointType = typename traits_t::point_type;
	using RingType = typename traits_t::ring_type;
	using MultiPolygonType = typename traits_t::multi_polygon_type;
	using PolygonSetDataType = typename traits_t::polygon_set_data_type;
	using PolygonSetTower = assoc_tower<PolygonSetDataType, union_bp_polygonsets<ScalarType> >;
	using NumType = Float64;

	typedef DataArray<SequenceType> ArgPolyType;
	typedef DataArray<NumType>  ArgNumType;

public:
	BpPolygonOperator(AbstrOperGroup* aog, PolygonFlags flags)
		:	AbstrPolygonOperator(aog, ArgPolyType::GetStaticClass(), ArgNumType::GetStaticClass(), flags)
	{}

	void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const override
	{
		UnionPolygon<P, SequenceType, PolygonSetTower>(r, domainCount, tileOffset, polyDataA, partitionDataA, t, GetGroup(), processTimer, itemRef);
	}

	void ProcessNumOperImpl(ResourceArrayHandle& r, const AbstrDataItem* argNum, tile_id t, tile_id tn, PolygonFlags flag, Timer& processTimer, CharPtr itemRef = "") const override
	{
		assert(r);
		assert(argNum);
		assert(flag != PolygonFlags::none);

		auto geometryDataTowerResourcePtr = debug_cast<ResourceArray<PolygonSetTower>*>(r.get());
		auto geometryDataTowerPtr = geometryDataTowerResourcePtr->begin();

		// GetDataRead, not GetTile: on the delayed path t is no_tile and r spans the whole domain, so an
		// attribute is read whole, as a shadow tile; GetTile(no_tile) indexed the tile array out of bounds
		auto argNumData = const_array_cast<NumType>(argNum)->GetDataRead(argNum->HasVoidDomainGuarantee() ? 0 : t);

		bool isParam = argNumData.size() == 1;
		SizeT domainCount = r->size();
		assert(isParam || argNumData.size() == domainCount);

		typename traits_t::ring_type               kernel;
		typename traits_t::multi_polygon_type      geometry;
		typename traits_t::polygon_with_holes_type polygon;

		NumType value{};
		if (isParam)
		{
			value = argNumData[0];
			SetKernel<scalar_of_t<P>>(kernel, value, flag);
		}

		typename traits_t::polygon_set_data_type::convolve_resources convolveResources;
		typename traits_t::polygon_set_data_type::clean_resources& cleanResources = convolveResources.cleanResources;

		for (SizeT i = 0; i!=domainCount; ++i, ++geometryDataTowerPtr)
		{
			typename traits_t::polygon_set_data_type geometryData = geometryDataTowerPtr->get_result();

			if (empty(geometryData, cleanResources))
				continue;

			if (!isParam)
			{
				value = argNumData[i];
				SetKernel<scalar_of_t<P>>(kernel, value, flag);
			}

			typename traits_t::rect_type rectangle;
			typename traits_t::point_type p;
			geometryData.extents(rectangle); // , cleanResources);

			bool mustTranslate = coords_using_more_than_25_bits(rectangle);
			if (mustTranslate)
			{
				/* translate to zero to avoid numerical round-off errors */
				bp::center(p, rectangle);
				typename traits_t::point_type mp(-x(p), -y(p));
				bp::convolve(rectangle, mp);
				if (coords_using_more_than_25_bits(rectangle))
					throwErrorF("boost::polygon::ProcessSuffix", "extent of object is {} after moving it with {}, which requires more than 25 bits for coordinates"
						, AsString(rectangle)
						, AsString(mp)
					);

				geometryData.move(mp);
			}
			geometryData.clean(cleanResources);

			switch (flag) {
				case PolygonFlags::F_Inflate1:
					resize(geometryData, value, true, 8, convolveResources); //geometryData += value;
					break;
				case PolygonFlags::F_Deflate1:
					resize(geometryData, -value, true, 8, convolveResources); //geometryData -= value;
					break;
				case PolygonFlags::F_Filter1:
					bp::keep(geometryData, 
							value, MAX_VALUE(typename traits_t::area_type), 
							0, MAX_VALUE(typename traits_t::unsigned_area_type), 
							0, MAX_VALUE(typename traits_t::unsigned_area_type)
					, cleanResources
					);
					break;
				default:
					dms_assert(flag > PolygonFlags::F_Filter1 && flag <= PolygonFlags::F_DXD1);
					geometry.clear();
					geometryData.get(geometry, cleanResources);

					bp::detail::minkowski_offset<ScalarType>::convolve_kernel_with_polygon_set(geometryData, geometry, kernel.begin(), kernel.end(), (flag >= PolygonFlags::F_D4HV1));
			}
			/* translate result back to where it came from */
			geometryData.clean(cleanResources); // remove internal edges
			if (mustTranslate)
				geometryData.move(p);

			if (processTimer.PassedSecs())
			{
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}: processed {} / {} sequences of tile {} / {}"
					, itemRef
					, GetGroup()->GetNameID()
					, AsString(i), AsString(domainCount)
					, AsString(t), AsString(tn)
				);
			}
			geometryDataTowerPtr->add(std::move(geometryData));
		}
	}

	void StoreImpl (AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const override
	{
		SizeT domainCount = 0;
		OwningPtrSizedArray<typename traits_t::multi_polygon_type> geometryPtr;
		if (r)
		{
			auto geometryDataTowerResourcePtr = debug_cast<ResourceArray<PolygonSetTower>*>(r.get());
			domainCount = geometryDataTowerResourcePtr->size();
			auto geometryDataTowerPtr = geometryDataTowerResourcePtr->begin();

			assert(geometryDataTowerPtr);

			geometryPtr = OwningPtrSizedArray<typename traits_t::multi_polygon_type>(domainCount, value_construct MG_DEBUG_ALLOCATOR_SRC("BoostPolygon: geometryPtr"));

			// Getting a slot cleans it, the costly part of a bp_ store, and each slot is got on its own: the
			// slots run in blocks, in parallel, with clean resources per block; one by one when there are
			// few, as the partitions of a dissolve (GEO-A38).
			SizeT blockSize = domainCount < 1024 ? 1 : 16;
			auto resultPtr = geometryPtr.begin();
			parallel_for<SizeT>((domainCount + blockSize - 1) / blockSize, [geometryDataTowerPtr, resultPtr, domainCount, blockSize](SizeT blockNr)
				{
					typename traits_t::polygon_set_data_type::clean_resources cleanResources;
					for (SizeT i = blockNr * blockSize, ie = std::min(domainCount, i + blockSize); i != ie; ++i)
					{
						typename traits_t::polygon_set_data_type geometryData = geometryDataTowerPtr[i].get_result();
						geometryData.get(resultPtr[i], cleanResources);
					}
				}
			);
			r.reset();
		}
		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			dms_assert(resUnit);
			SizeT splitCount = 0;
			for (SizeT i = 0; i != domainCount; ++i)
				splitCount += geometryPtr[i].size();
			resUnit->SetCount(splitCount); // we must be in delayed store now

			if (resNrOrgEntity)
			{
				DataWriteLock resRelLock(resNrOrgEntity);
				SizeT splitCount2 = 0;
				for (SizeT i = 0; i != domainCount; ++i)
				{
					SizeT nrSplits = geometryPtr[i].size();
					SizeT nextCount = splitCount2 + nrSplits;
					while (splitCount2 != nextCount)
						resRelLock->SetValueAsSizeT(splitCount2++, i);
				}
				resRelLock.Commit();
			}
		}
		if (DoDelayStore())
		{
			assert(resGeometry);
			resGeometryLock = DataWriteHandle(resGeometry, dms_rw_mode::write_only_all);
		}
		assert(resGeometryLock);

		auto resArray = mutable_array_cast<SequenceType>(resGeometryLock)->GetLockedDataWrite(t, dms_rw_mode::write_only_all); // t may be no_tile
		auto resIter = resArray.begin();

		for (SizeT i = 0; i!=domainCount; ++i)
		{
			if (flags(m_Flags & PolygonFlags::F_DoSplit))
			{
				resIter = bp_split_assign(resIter, geometryPtr[i]);
			}
			else
			{
				bp_assign_mp(*resIter, geometryPtr[i]);
				++resIter;
			}
			geometryPtr[i].clear();
		}
		assert(resIter == resArray.end() || domainCount == 0);
	}
};

// *****************************************************************************
//	Boost Geometry PolygonOverlay
// *****************************************************************************

struct union_bg_multi_polygon
{
	void operator()(bg_multi_polygon_t& lvalue, bg_multi_polygon_t&& rvalue) const
	{
		bool mustTrace = IsInDebugMode();

		bg_multi_polygon_t result;
		bg_union union_operator;
		union_operator(lvalue, rvalue, result);

		if (mustTrace)
		{
			static std::atomic<UInt32> callCounter = 0;
			auto area1 = boost::geometry::area(lvalue);
			auto area2 = boost::geometry::area(rvalue);
			auto arear = boost::geometry::area(result);
			if (arear > area1 + area2)
			{
				auto tooMuch = arear - (area1 + area2);
				if (tooMuch > 0.1)
					reportF(SeverityTypeID::ST_MinorTrace, "{} union_bg_multi_polygon({:f}, {:f}) -> {:f}: resulting area {:f} too big "
						, callCounter++
						, area1, area2, arear
						, tooMuch
					);
			}
			else if (arear < max(area1, area2))
			{
				auto missing = max(area1, area2) - arear;
				if (missing > 0.1)
					reportF(SeverityTypeID::ST_MinorTrace, "{} union_bg_multi_polygon({:f}, {:f}) -> {:f}: resulting area {:f} too small "
						, callCounter++
						, area1, area2, arear
						, missing
					);
			}
		}
		result.swap(lvalue);
	}
};

template <typename P>
class BgPolygonOperator : public AbstrPolygonOperator
{
	using SequenceType = sequence_traits<P>::container_type;

	using traits_t = bg_union_poly_traits<P>;

	using ScalarType  = traits_t::coordinate_type;
	using PointType   = traits_t::point_type;
	using RingType    = traits_t::ring_type;
	using PolygonType = traits_t::polygon_with_holes_type;
	using MultiPolygonType = traits_t::multi_polygon_type;
	using MultiPolygonTower = assoc_tower<MultiPolygonType, union_bg_multi_polygon>;
	using NumType     = Float64;

	typedef DataArray<SequenceType>   ArgPolyType;
	typedef DataArray<NumType>        ArgNumType;

public:
	BgPolygonOperator(AbstrOperGroup* aog, PolygonFlags flags)
		: AbstrPolygonOperator(aog, ArgPolyType::GetStaticClass(), ArgNumType::GetStaticClass(), flags)
	{}

	void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const override
	{
		UnionPolygon<P, SequenceType, MultiPolygonTower>(r, domainCount, tileOffset, polyDataA, partitionDataA, t, GetGroup(), processTimer, itemRef);
	}

	void StoreImpl(AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const override
	{
		SizeT domainCount = 0;
		auto geometryTowerResourcePtr = debug_cast<ResourceArray<MultiPolygonTower>*>(r.get());
		MultiPolygonTower* geometryTowerPtr = nullptr;
		if (geometryTowerResourcePtr)
		{
			domainCount = geometryTowerResourcePtr->size();
			geometryTowerPtr = geometryTowerResourcePtr->begin();
		}

		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			assert(resUnit);
			SizeT splitCount = 0;
			auto geometryTowerIter = geometryTowerPtr;
			for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerIter)
			{
				if (!geometryTowerIter->empty())
				{
					splitCount += geometryTowerIter->front().size(); // geometryPtr 
				}
			}
			resUnit->SetCount(splitCount); // we must be in delayed store now
			if (resNrOrgEntity)
			{
				DataWriteLock resRelLock(resNrOrgEntity);
				SizeT splitCount2 = 0;
				geometryTowerIter = geometryTowerPtr;
				for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerIter)
				{
					if (!geometryTowerIter->empty())
					{
						SizeT nrSplits = geometryTowerIter->front().size();
						SizeT nextCount = splitCount2 + nrSplits;
						while (splitCount2 != nextCount)
							resRelLock->SetValueAsSizeT(splitCount2++, i);
					}
				}
				resRelLock.Commit();
			}
		}
		if (DoDelayStore())
		{
			assert(resGeometry);
			resGeometryLock = DataWriteHandle(resGeometry, dms_rw_mode::write_only_all);
		}
		assert(resGeometryLock);

		auto resArray = mutable_array_cast<SequenceType>(resGeometryLock)->GetLockedDataWrite(t, dms_rw_mode::write_only_all); // t may be no_tile
		auto resIter = resArray.begin();

		for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerPtr)
		{
			if (flags(m_Flags & PolygonFlags::F_DoSplit))
			{
				resIter = bg_split_assign(resIter, geometryTowerPtr->get_result());
			}
			else
			{
				bg_assign(*resIter, geometryTowerPtr->get_result());
				++resIter;
			}
		}
		assert(resIter == resArray.end() || domainCount == 0);
	}
};

// *****************************************************************************
//	CGAL PolygonOverlay
// *****************************************************************************

struct union_cgal_multi_polygon
{
	void operator()(CGAL_Traits::Polygon_set& lvalue, const CGAL_Traits::Polygon_set& rvalue) const
	{
		lvalue.join(rvalue);
	}
};


template <typename P>
class CGAL_PolygonOperator : public AbstrPolygonOperator
{
	using SequenceType = sequence_traits<P>::container_type;
	
	using traits_t = CGAL_Traits;

//	using ScalarType = traits_t::coordinate_type;
	using PointType = traits_t::Point;
	using RingType = traits_t::Ring;
	using PolygonType = traits_t::Polygon_with_holes;
	using MultiPolygonType = traits_t::Polygon_set;
	using MultiPolygonTower = assoc_tower<MultiPolygonType, union_cgal_multi_polygon>;
	using NumType = Float64;

	using ArgPolyType = DataArray<SequenceType>;
	using ArgNumType = DataArray<NumType>;

public:
	CGAL_PolygonOperator(AbstrOperGroup* aog, PolygonFlags flags)
		: AbstrPolygonOperator(aog, ArgPolyType::GetStaticClass(), ArgNumType::GetStaticClass(), flags)
	{}

	void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const override
	{
		UnionPolygon<P, SequenceType, MultiPolygonTower>(r, domainCount, tileOffset, polyDataA, partitionDataA, t, GetGroup(), processTimer, itemRef);
	}

	void StoreImpl(AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const override
	{
		SizeT domainCount = 0;
		auto geometryTowerResourcePtr = debug_cast<ResourceArray<MultiPolygonTower>*>(r.get());
		MultiPolygonTower* geometryTowerPtr = nullptr;
		if (geometryTowerResourcePtr)
		{
			domainCount = geometryTowerResourcePtr->size();
			geometryTowerPtr = geometryTowerResourcePtr->begin();
		}

		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			assert(resUnit);
			// The parts of each slot, counted once for both the count and the relation, without building
			// them: that walk of the arrangement was done twice, and built every part each time (GEO-A38).
			std::vector<SizeT> nrSplitsOf(domainCount, 0);
			SizeT splitCount = 0;
			for (SizeT i = 0; i != domainCount; ++i)
				if (!geometryTowerPtr[i].empty())
					splitCount += (nrSplitsOf[i] = geometryTowerPtr[i].front().number_of_polygons_with_holes());
			resUnit->SetCount(splitCount); // we must be in delayed store now
			if (resNrOrgEntity)
			{
				DataWriteLock resRelLock(resNrOrgEntity);
				SizeT splitCount2 = 0;
				for (SizeT i = 0; i != domainCount; ++i)
				{
					SizeT nextCount = splitCount2 + nrSplitsOf[i];
					while (splitCount2 != nextCount)
						resRelLock->SetValueAsSizeT(splitCount2++, i);
				}
				resRelLock.Commit();
			}
		}
		if (DoDelayStore())
		{
			assert(resGeometry);
			resGeometryLock = DataWriteHandle(resGeometry, dms_rw_mode::write_only_all);
		}
		assert(resGeometryLock);

		auto resArray = mutable_array_cast<SequenceType>(resGeometryLock)->GetLockedDataWrite(t, dms_rw_mode::write_only_all); // t may be no_tile
		auto resIter = resArray.begin();

		for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerPtr)
		{
			if (flags(m_Flags & PolygonFlags::F_DoSplit))
			{
				resIter = cgal_split_assign_polygon_set(resIter, geometryTowerPtr->get_result());
			}
			else
			{
				cgal_assign_polygon_set(*resIter, geometryTowerPtr->get_result());
				++resIter;
			}
		}
		assert(resIter == resArray.end() || domainCount == 0);
	}
};

// *****************************************************************************
//	GEOS PolygonOverlay
// *****************************************************************************

template <typename P>
class GEOS_PolygonOperator : public AbstrPolygonOperator
{
	using SequenceType = sequence_traits<P>::container_type;

	using traits_t = geos_union_poly_traits<P>;

	using ScalarType = traits_t::coordinate_type;
	using PointType = traits_t::point_type;
	using RingType = traits_t::ring_type;
	using PolygonType = traits_t::polygon_with_holes_type;
	using MultiPolygonType = traits_t::multi_polygon_type;
	using MultiPolygonTower = assoc_tower<geos_fold_operand, union_geos_multi_polygon>;
	using NumType = Float64;

	typedef DataArray<SequenceType>   ArgPolyType;
	typedef DataArray<NumType>        ArgNumType;

public:
	GEOS_PolygonOperator(AbstrOperGroup* aog, PolygonFlags flags)
		: AbstrPolygonOperator(aog, ArgPolyType::GetStaticClass(), ArgNumType::GetStaticClass(), flags)
	{
		if constexpr (!std::is_floating_point_v<scalar_of_t<P> > || sizeof( scalar_of_t<P> ) < 8)
		{
			GetGeosNonDPointDeprecationFlag(); // throw when version > 20
		}
	}

	void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const override
	{
		if constexpr (!std::is_floating_point_v<scalar_of_t<P> > || sizeof(scalar_of_t<P>) < 8)
		{
			if (GetGeosNonDPointDeprecationFlag() == oper_policy::obsolete)
				throwErrorF("GEOS_PolygonOperator", "GEOS-based polygon operation {} is no longer supported for non-double-precision point types", this->GetGroup()->GetNameStr());
			reportF(SeverityTypeID::ST_Warning, "GEOS-based polygon operation {} is no longer supported for non-double-precision point types", this->GetGroup()->GetNameStr());
		}
		UnionPolygon<P, SequenceType, MultiPolygonTower>(r, domainCount, tileOffset, polyDataA, partitionDataA, t, GetGroup(), processTimer, itemRef);
	}

	void StoreImpl(AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const override
	{
		SizeT domainCount = 0;
		auto geometryTowerResourcePtr = debug_cast<ResourceArray<MultiPolygonTower>*>(r.get());
		MultiPolygonTower* geometryTowerPtr = nullptr;
		if (geometryTowerResourcePtr)
		{
			domainCount = geometryTowerResourcePtr->size();
			geometryTowerPtr = geometryTowerResourcePtr->begin();
		}

		// A row with one polygon has met no other one, so no union has checked it yet: geos_polygon, and
		// geos_union_polygon of one polygon or of a group of one (#1406). This comes before the split
		// count, as a repair can change the number of parts.
		for (SizeT i = 0; i != domainCount; ++i)
			if (!geometryTowerPtr[i].empty())
				validate_geos_fold_result(geometryTowerPtr[i].front());

		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			assert(resUnit);
			SizeT splitCount = 0;
			auto geometryTowerIter = geometryTowerPtr;
			for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerIter)
			{
				if (!geometryTowerIter->empty())
				{
					splitCount += geos_split_count_geometry(geometryTowerIter->front().geometry.get());
				}
			}
			resUnit->SetCount(splitCount); // we must be in delayed store now
			if (resNrOrgEntity)
			{
				DataWriteLock resRelLock(resNrOrgEntity);
				SizeT splitCount2 = 0;
				geometryTowerIter = geometryTowerPtr;
				for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerIter)
				{
					if (!geometryTowerIter->empty())
					{
						SizeT nrSplits = geos_split_count_geometry(geometryTowerIter->front().geometry.get());
						SizeT nextCount = splitCount2 + nrSplits;
						while (splitCount2 != nextCount)
							resRelLock->SetValueAsSizeT(splitCount2++, i);
					}
				}
				resRelLock.Commit();
			}
		}
		if (DoDelayStore())
		{
			assert(resGeometry);
			resGeometryLock = DataWriteHandle(resGeometry, dms_rw_mode::write_only_all);
		}
		assert(resGeometryLock);

		auto resArray = mutable_array_cast<SequenceType>(resGeometryLock)->GetLockedDataWrite(t, dms_rw_mode::write_only_all); // t may be no_tile
		auto resIter = resArray.begin();

		for (SizeT i = 0; i != domainCount; ++i, ++geometryTowerPtr)
		{
			if (flags(m_Flags & PolygonFlags::F_DoSplit))
			{
				resIter = geos_split_assign_geometry(resIter, geometryTowerPtr->get_result().geometry.get());
			}
			else
			{
				geos_assign_geometry(*resIter, geometryTowerPtr->get_result().geometry.get());
				++resIter;
			}
		}
		MG_CHECK(resIter == resArray.end() || domainCount == 0);
	}
};

// *****************************************************************************
//	dms_polygon, dms_union_polygon and their split_ variants
// *****************************************************************************

// The sweep of DMS_Traits.h as the fifth backend. Two things differ from the four library ones.
//
// It has a Calculate of its own instead of calling the shared UnionPolygon: the sweep derives its
// grid cell from the operands it is handed, which is right for a binary operation and wrong for a
// fold, where a cell that coarsens as the accumulated result grows would make the answer depend on
// the order the operands were folded in. The cell is derived once, over the whole tile, and
// travels with the operands inside DmsPolySet; UnionPolygon has nowhere to put that.
//
// And reading an element cleans it: dms_clean_into runs the sweep over the operand alone, which is
// the even-odd reading of whatever the source contains. That is what dms_polygon is, and it is
// what lets the fold, the split and the store downstream assume canonical geometry, exactly as
// geos_create_polygons followed by normalize() does on the GEOS side.
template <typename P>
class DMS_PolygonOperator : public AbstrPolygonOperator
{
	using SequenceType = typename sequence_traits<P>::container_type;
	using PolySet = dms_overlay::DmsPolySet<P>;
	using PolygonTower = assoc_tower<PolySet, dms_overlay::union_dms_polygons<P>>;
	using Bag = dms_overlay::DmsSegmentBag;
	using Engine = dms_overlay::DmsOverlayEngine<P>;
	using NumType = Float64;

	typedef DataArray<SequenceType> ArgPolyType;
	typedef DataArray<NumType>      ArgNumType;

public:
	DMS_PolygonOperator(AbstrOperGroup* aog, PolygonFlags flags)
		: AbstrPolygonOperator(aog, ArgPolyType::GetStaticClass(), ArgNumType::GetStaticClass(), flags)
	{}

	// The one engine of an operation (of a running tile, where tiles run in parallel): every
	// element and, in a dissolve, every bag goes through it, so its buffers grow to the largest
	// case once and are reused from then on.
	std::unique_ptr<PolygonOperContext> CreateContext() const override
	{
		return std::make_unique<DmsEngineContext<P>>(dms_overlay::BoolOp::Union, GetGroup()->GetNameStr());
	}
	static Engine& EngineOf(PolygonOperContext* ctx) { return DmsEngineContext<P>::EngineOf(ctx); }

	// A dissolve, plain or partitioned, goes through a segment bag per result element and is noded
	// once at store time (doc/development/dms-dissolve-single-noding.md). The per-element forms,
	// dms_polygon, dms_split_polygon and dms_split_convex_polygon, keep the tower: one element per
	// slot, cleaned once and stored. They compute the elements of a tile in parallel blocks (#1306);
	// dms_polygon also runs its tiles in parallel, with a store per tile, which the bag path does not need.
	bool UsesBags() const { return flags(m_Flags & PolygonFlags::F_DoUnion); }
	bool CalculatesElementsInParallel() const override { return !UsesBags(); }

	// The frame of one dissolve: from the values unit's declared range when it has one, which is
	// deterministic and needs no pass over the data; otherwise from the extent of all the tiles,
	// read once before the first element is cleaned. Either way every element and every
	// intermediate lands on one lattice, so the answer does not depend on the tiling.
	dms_overlay::DmsFrame DeriveFrame(const AbstrDataItem* polyDataA, CharPtr operName) const
	{
		auto valuesUnit = debug_cast<const Unit<P>*>(polyDataA->GetAbstrValuesUnit());
		assert(valuesUnit);
		auto range = valuesUnit->GetRange();
		dms_overlay::DmsFrame frame;

		// A range counts as declared only when it could have been written in a configuration: not
		// empty, finite in every corner, and of an extent a coordinate system can have. The value
		// type's own unit reports its whole domain as a range, which is none of those things for
		// dpoint (its extent overflows to infinity) and, for the integer types, would be a lattice
		// of 2^32 cells anyway; both go to the data instead.
		Float64 loX = Float64(range.first.X()),  loY = Float64(range.first.Y());
		Float64 hiX = Float64(range.second.X()), hiY = Float64(range.second.Y());
		constexpr Float64 maxDeclaredExtent = 1e12; // a planet in millimetres is 1e11
		bool declared = !range.empty()
			&& std::isfinite(loX) && std::isfinite(loY) && std::isfinite(hiX) && std::isfinite(hiY)
			&& std::isfinite(hiX - loX) && std::isfinite(hiY - loY)
			&& hiX - loX <= maxDeclaredExtent && hiY - loY <= maxDeclaredExtent;
		if (declared)
			frame = dms_overlay::DmsFrameFor<P>(loX, loY, hiX, hiY);
		if (!frame.defined())
		{
			typename Engine::CoordStats stats;
			auto polyData = const_array_cast<SequenceType>(polyDataA);
			// per element, joining only the elements whose points are all defined and finite: one null
			// point used to end the whole count, so that a dissolve without a declared range found no
			// lattice at all; such an element is left to the operation itself
			for (tile_id u = 0, ue = polyDataA->GetAbstrDomainUnit()->GetNrTiles(); u != ue; ++u)
			{
				auto tileData = polyData->GetTile(u);
				for (auto pi = tileData.begin(), pe = tileData.end(); pi != pe; ++pi)
				{
					typename Engine::CoordStats elemStats;
					elemStats.Add(*pi);
					stats.Merge(elemStats);
				}
			}
			if (stats.any)
				frame = dms_overlay::DmsFrameFor<P>(stats.minX, stats.minY, stats.maxX, stats.maxY);
			else // nothing to frame: an empty domain, or only empty polygons, whose result is empty on any lattice
				frame = dms_overlay::DmsFrameFor<P>(0, 0, 0, 0);
		}
		if (!frame.defined())
			throwErrorF(operName, "no lattice can be derived for this dissolve: the values unit declares no range and the data has no defined finite coordinates");
		return frame;
	}

	// How many elements each slot of a dissolve gets, 0, 1 or 2 for more, counted over all the
	// tiles before phase A reads the first: only a slot that gets exactly one element may take it
	// as it is (DmsOverlayEngine::SingleRingToRings), and phase A must know that when it reads it.
	static void CountExpected(Bag* bags, SizeT domainCount, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA)
	{
		if (!partitionDataA)
		{
			assert(domainCount == 1); // a plain dissolve: one slot for all
			bags[0].nrExpected = UInt32(Min<SizeT>(polyDataA->GetAbstrDomainUnit()->GetCount(), 2));
			return;
		}
		const AbstrUnit* partDomain = partitionDataA->GetAbstrDomainUnit();
		for (tile_id u = 0, ue = partDomain->GetNrTiles(); u != ue; ++u)
		{
			ReadableTileLock readPartLock(partitionDataA->GetCurrRefObj().get(), u);
			std::unique_ptr<IndexGetter> vg(IndexGetterCreator::Create(partitionDataA, u));
			for (SizeT i = 0, n = partDomain->GetTileSize(u); i != n; ++i)
			{
				SizeT ri = vg->Get(i);
				if (ri < domainCount && bags[ri].nrExpected < 2) // undefined and out-of-range indices are skipped, as phase A does
					++bags[ri].nrExpected;
			}
		}
	}

	void Calculate(ResourceArrayHandle& r, SizeT domainCount, SizeT tileOffset, const AbstrDataItem* polyDataA, const AbstrDataItem* partitionDataA, tile_id t, PolygonOperContexts& contexts, Timer& processTimer, CharPtr itemRef = "") const override
	{
		auto polyData = const_array_cast<SequenceType>(polyDataA);
		assert(polyData);

		std::unique_ptr<IndexGetter> vg;
		if (partitionDataA)
			vg.reset(IndexGetterCreator::Create(partitionDataA, t));

		auto polyArray = polyData->GetTile(t);
		CharPtr operName = GetGroup()->GetNameStr();

		PolygonFlags unionPermState =
			(partitionDataA)   ? PolygonFlags::F_DoPartUnion :
			(domainCount == 1) ? PolygonFlags::F_DoUnion     : PolygonFlags::none;

		// the slot of an element: the one slot of a plain dissolve, its partition's slot, or its own
		auto slotOf = [&](SizeT i, bool& skip) -> SizeT
		{
			skip = false;
			if (unionPermState == PolygonFlags::F_DoUnion)
				return 0;
			if (unionPermState == PolygonFlags::F_DoPartUnion)
			{
				SizeT ri = vg->Get(i);
				if (ri >= domainCount)
				{
					if (!IsDefined(ri))
					{
						skip = true;
						return 0;
					}
					throwErrorF(operName, "Unexpected partition index {} at row {}", ri, i);
				}
				return ri;
			}
			i += tileOffset;
			assert(i < domainCount);
			return i;
		};

		if (UsesBags())
		{
			// phase A: every element cleaned alone on the one frame, its rings into its slot's bag
			if (!r)
			{
				auto frame = DeriveFrame(polyDataA, operName);
				r.reset(ResourceArray<Bag>::create(domainCount));
				auto bags = debug_cast<ResourceArray<Bag>*>(r.get());
				for (Bag* b = bags->begin(), *be = bags->end(); b != be; ++b)
					b->frame = frame;
				CountExpected(bags->begin(), domainCount, polyDataA, partitionDataA);
			}
			auto bagResourcePtr = debug_cast<ResourceArray<Bag>*>(r.get());
			assert(bagResourcePtr->size() == domainCount);
			// an empty partition unit has no bag to take the frame from; its elements are skipped or refused below
			const auto frame = domainCount ? bagResourcePtr->begin()->frame : dms_overlay::DmsFrameFor<P>(0, 0, 0, 0);

			// the elements of a tile go into shared bags one after another, on this thread's engine
			auto ctx = contexts.local();
			Engine& engine = EngineOf(ctx.get());
			engine.SetFixedFrame(frame.cell, frame.originX, frame.originY);

			for (auto pb = polyArray.begin(), pi = pb, pe = polyArray.end(); pi != pe; ++pi)
			{
				bool skip;
				SizeT slot = slotOf(pi - pb, skip);
				if (skip)
					continue;
				Bag& bag = bagResourcePtr->begin()[slot];

				// the only element of its slot, and a single ring: taken as it is, and in phase B again
				if (bag.nrExpected == 1 && engine.SingleRingToRings(*pi))
				{
					dms_overlay::dms_append_rings(bag, engine.CurrRings());
					bag.singleRing = true;
				}
				else
					dms_overlay::dms_append_rings(bag, engine.CleanToRings(*pi));

				if (processTimer.PassedSecs())
				{
					reportF(SeverityTypeID::ST_MajorTrace, "{}{}: read {} / {} sequences of tile {} / {}"
						, itemRef
						, operName
						, AsString(pi - pb), AsString(pe - pb)
						, AsString(t), AsString(polyDataA->GetAbstrDomainUnit()->GetNrTiles())
					);
				}
			}
			return;
		}

		if (!r)
			r.reset(ResourceArray<PolygonTower>::create(domainCount));
		auto towerResourcePtr = debug_cast<ResourceArray<PolygonTower>*>(r.get());
		assert(towerResourcePtr->size() == domainCount);

		// one lattice for every reduction of this tile; zero for integer coordinates, where the
		// lattice is the integer grid whatever the extent
		Float64 cell = dms_overlay::DeriveFoldCell<P>(polyArray);

		// The per-element forms: every element is its slot's only one, so a single ring is taken as it
		// is, and the elements of the tile run in parallel blocks (#1306), each block on the context of
		// its thread, whose engine and partitioner keep their buffers from block to block and from tile
		// to tile. What an element gives does not depend on the engine it ran on: each element sets the
		// cell and the partitioner's mode itself, and its result goes to its own slot.
		SizeT n = polyArray.size();
		std::atomic<SizeT> nrDone = 0;
		const SizeT blockSize = element_block_size(n, 64); // fewer elements per block when the tile has few (#1205)
		parallel_for<SizeT>((n + blockSize - 1) / blockSize, [&](SizeT blockNr)
			{
				auto ctx = contexts.local();
				SizeT i = blockNr * blockSize, ie = std::min(n, i + blockSize);
				SizeT nrInBlock = ie - i;
				for (; i != ie; ++i)
				{
					bool skip;
					SizeT slot = slotOf(i, skip);
					if (skip)
						continue;
					auto towerPtr = towerResourcePtr->begin() + slot;

					PolySet geometry;
					if (flags(m_Flags & PolygonFlags::F_Convex))
						dms_split_convex_into(DmsEngineContext<P>::Of(ctx.get()), geometry, polyArray[i], cell, flags(m_Flags & PolygonFlags::F_ConvexMin));
					else
						dms_overlay::dms_clean_single_into(EngineOf(ctx.get()), geometry, polyArray[i], cell);
					towerPtr->add(std::move(geometry));
				}
				SizeT done = nrDone += nrInBlock;
				if (processTimer.PassedSecs())
				{
					reportF(SeverityTypeID::ST_MajorTrace, "{}{}: processed {} / {} sequences of tile {} / {}"
						, itemRef
						, operName
						, AsString(done), AsString(n)
						, AsString(t), AsString(polyDataA->GetAbstrDomainUnit()->GetNrTiles())
					);
				}
			}
		);
	}

	void StoreImpl(AbstrUnit* resUnit, AbstrDataItem* resGeometry, DataWriteHandle& resGeometryLock, AbstrDataItem* resNrOrgEntity, tile_id t, ResourceArrayHandle& r, PolygonOperContext* ctx) const override
	{
		// The value of every result element first, from whichever accumulator this operator uses:
		// a bag noded once here (phase B, the dissolve), or a tower reduced to its front (the
		// per-element forms). What follows, the split count and the writing, sees only values.
		SizeT domainCount = r ? r->size() : 0;
		std::vector<SequenceType> results(domainCount);
		if (UsesBags())
		{
			// Phase B per bag, in parallel: a bag is noded on its own frame, so the bags are independent, and each
			// result goes to the slot of its bag, which keeps the order. One engine per thread. The loop over one
			// engine was serial: 244 s for the 25 municipalities of NL31 (#1283, continuations A8).
			auto bagResourcePtr = debug_cast<ResourceArray<Bag>*>(r.get());
			Bag* bags = bagResourcePtr ? bagResourcePtr->begin() : nullptr;
			PolygonOperContexts contexts([this] { return CreateContext(); });
			parallel_for<SizeT>(domainCount, [bags, &results, &contexts](SizeT i)
				{
					Bag& bag = bags[i];
					if (bag.empty())
						return;
					auto bagCtx = contexts.local();
					Engine& engine = EngineOf(bagCtx.get());
					engine.SetFixedFrame(bag.frame.cell, bag.frame.originX, bag.frame.originY);
					if (bag.singleRing && bag.nrElements == 1)
						engine.RingFromBag(bag.segs); // phase A took it as it is; so does phase B
					else
						engine.UnionBag(bag.segs);
					engine.Store(results[i]);
				}
			);
		}
		else
		{
			auto towerResourcePtr = debug_cast<ResourceArray<PolygonTower>*>(r.get());
			PolygonTower* towerPtr = towerResourcePtr ? towerResourcePtr->begin() : nullptr;
			for (SizeT i = 0; i != domainCount; ++i, ++towerPtr)
				if (!towerPtr->empty())
					results[i] = std::move(towerPtr->get_result().m_Poly);
		}

		// a convex split keeps its parts as closed rings back to back (dms_split_convex_into)
		bool apart = flags(m_Flags & PolygonFlags::F_Convex);
		auto nrParts = [apart](const SequenceType& value)
		{
			return apart ? dms_overlay::dms_rings_apart_count(value) : dms_overlay::dms_split_count<P>(value);
		};
		if (flags(m_Flags & PolygonFlags::F_DoSplit))
		{
			assert(resUnit);
			SizeT splitCount = 0;
			for (SizeT i = 0; i != domainCount; ++i)
				if (!results[i].empty())
					splitCount += nrParts(results[i]);

			resUnit->SetCount(splitCount); // we must be in delayed store now
			if (resNrOrgEntity)
			{
				DataWriteLock resRelLock(resNrOrgEntity);
				SizeT splitCount2 = 0;
				for (SizeT i = 0; i != domainCount; ++i)
				{
					if (!results[i].empty())
					{
						SizeT nrSplits = nrParts(results[i]);
						SizeT nextCount = splitCount2 + nrSplits;
						while (splitCount2 != nextCount)
							resRelLock->SetValueAsSizeT(splitCount2++, i);
					}
				}
				resRelLock.Commit();
			}
		}
		if (DoDelayStore())
		{
			assert(resGeometry);
			resGeometryLock = DataWriteHandle(resGeometry, dms_rw_mode::write_only_all);
		}
		assert(resGeometryLock);

		auto resArray = mutable_array_cast<SequenceType>(resGeometryLock)->GetLockedDataWrite(t, dms_rw_mode::write_only_all); // t may be no_tile
		auto resIter = resArray.begin();

		for (SizeT i = 0; i != domainCount; ++i)
		{
			if (apart)
				resIter = dms_overlay::dms_rings_apart_assign<P>(resIter, results[i]);
			else if (flags(m_Flags & PolygonFlags::F_DoSplit))
				resIter = dms_overlay::dms_split_assign<P>(resIter, results[i]);
			else
			{
				dms_overlay::dms_store_polygon(*resIter, results[i]);
				++resIter;
			}
		}
		MG_CHECK(resIter == resArray.end() || domainCount == 0);
	}
};

// *****************************************************************************
//	PolygonOverlay
// *****************************************************************************

#include "IndexAssigner.h"

CommonOperGroup cogPC("polygon_connectivity", oper_policy::better_not_in_meta_scripting);

static StaticLateTokenID tF1("F1"), tF2("F2");

class AbstrPolygonConnectivityOperator : public UnaryOperator
{
protected:
	using ResultingDomainType = UInt32;

	AbstrPolygonConnectivityOperator(AbstrOperGroup* aog, const DataItemClass* polyAttrClass)
		:	UnaryOperator(aog, Unit<ResultingDomainType>::GetStaticClass(),	polyAttrClass)
	{}

	// Without this override the base estimator calls this a FREE operation: the result is a unit, so
	// Operator::EstimatePerformance returns early with regime 'meta', zero bytes and -- worse --
	// confidence 'derived', i.e. high confidence in the number 0. Measured on t301 (§8.1.34) this is
	// the hungriest operator in the config, and none of what it holds passes through the DMS
	// allocator, so neither the free-store bookkeeping nor the ledger's retained side sees it
	// either: PeakLiveLarge 4.4 GB against a 20.2 GB process peak, and a 20 GB admission budget
	// produced zero refusals.
	//
	// Calculate() is UNTILED (GetDataRead over the whole domain, no_tile) and holds concurrently:
	//   * bp::connectivity_extraction  -- every inserted polygon's edges, for the whole extraction
	//   * bp::polygon_set_data         -- one element's working copy, reused across elements
	//   * std::vector<std::set<int>>   -- a red-black node per adjacency, counted from both ends
	//   * std::vector<SizeT> domain_rel-- one entry per accepted polygon
	// all of them std::allocator, i.e. malloc.
	//
	// The polygon count and its byte volume are DERIVED (the argument is materialized by the time an
	// OC becomes runnable, which is where RefreshEstimateForAdmission re-takes this). Only the shape
	// factors below are modelled -- exactly as OperAccUni models an accumulator as one slot per
	// concurrent thread -- so the confidence follows the input count rather than being downgraded;
	// an 'assumed' estimate would never be installed (RefreshEstimateForAdmission only accepts
	// <= declared) and the gate would stay blind, which is the defect being fixed.
	auto EstimatePerformance(TreeItemDualRef& resultHolder, const ArgRefs& args) const -> PerformanceEstimationData override
	{
		auto result = UnaryOperator::EstimatePerformance(resultHolder, args);

		if (args.empty())
			return result;
		auto argItem = GetItem(args[0]);
		if (!argItem || !IsDataItem(argItem))
			return result;
		auto argAdi = AsDataItem(argItem);

		AbstrUnit::CountEstimate argCount;
		try { argCount = argAdi->GetAbstrDomainUnit()->EstimateCount(); }
		catch (...) { return result; } // an unresolvable domain just keeps the base's figures
		auto inputBytes = EstimateDataBytes(argAdi, argCount.expected);

		// Order-of-magnitude modelling constants, not measurements of a particular run.
		// PC_SWEEP_BYTES_PER_INPUT_BYTE covers connectivity_extraction's sweep records plus the
		// per-element polygon_set_data copy, both of which hold the geometry in a node-per-edge form
		// rather than the packed DMS point sequence.
		static constexpr SizeT PC_SWEEP_BYTES_PER_INPUT_BYTE = 4;
		static constexpr SizeT PC_GRAPH_NODE_BYTES = 48;  // an MSVC std::set<int> _Tree node
		static constexpr SizeT PC_AVG_ADJACENCY = 8;      // neighbours per polygon, both ends counted

		auto nrPolygons = argCount.expected;
		result.inputSize = inputBytes;
		result.inputSizePerChore = inputBytes; // untiled: the whole domain is read at once
		result.nrChores = 1;
		result.extraTasks = 1;
		result.workingMemorySize =
			  inputBytes * PC_SWEEP_BYTES_PER_INPUT_BYTE
			+ nrPolygons * (sizeof(std::set<int>) + PC_AVG_ADJACENCY * PC_GRAPH_NODE_BYTES)
			+ nrPolygons * sizeof(SizeT);
		result.workingMemorySizePerChore = result.workingMemorySize;

		// The result unit itself carries no data, but its F1/F2 subitems do, and they are written
		// eagerly under a DataWriteLock before Calculate returns. The regime stays 'meta' because
		// that is what the RESULT is; resultingMemory is what the charge policy actually reads.
		auto nrEdges = (nrPolygons * PC_AVG_ADJACENCY) / 2;
		result.resultingNrElements = nrEdges;
		result.resultingMemory = nrEdges * 2 * sizeof(ResultingDomainType);
		result.residentMemory = result.resultingMemory;
		result.choreMemory = result.resultingMemory;
		result.expectedCalcTime = calc_time_t(nrPolygons) * GetGroup()->GetCalcFactor();
		result.confidence = argCount.confidence;
		return result;
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 1);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		dms_assert(arg1A); 

		const AbstrUnit* domain1Unit = arg1A->GetAbstrDomainUnit();

		auto res = Unit<ResultingDomainType>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew());
		res->SetTSF(TSF_Categorical);


		AbstrDataItem* resF1 = CreateDataItem(res.get(), tF1, res.get(), domain1Unit).get(); // owned by res
		AbstrDataItem* resF2 = CreateDataItem(res.get(), tF2, res.get(), domain1Unit).get(); // owned by res

		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			auto itemRef = resultHolder.GetProgressPrefix(); // #795: names the config item, also for an intermediate result

			Calculate(res.get(), resF1, resF2, arg1A, itemRef.c_str());
		}
		resultHolder = res; // DualRef adopts the owning shared_tree_ptr
		return true;
	}
	virtual void Calculate(AbstrUnit* res, AbstrDataItem* resF1, AbstrDataItem* resF2, const AbstrDataItem*arg1A, CharPtr itemRef = "") const=0;
};

template <typename P>
class PolygonConnectivityOperator : public AbstrPolygonConnectivityOperator
{
	using PointType = P;
	using PolygonType = sequence_traits<PointType>::container_type;

	using Arg1Type = DataArray<PolygonType>;
	using ScalarType = scalar_of_t<PointType>;

public:
	PolygonConnectivityOperator()
		:	AbstrPolygonConnectivityOperator(&cogPC, Arg1Type::GetStaticClass())
	{}
	void Calculate(AbstrUnit* res, AbstrDataItem* resF1, AbstrDataItem* resF2, const AbstrDataItem* arg1A, CharPtr itemRef = "") const override
	{
		Timer processTimer;

		auto polyData = const_array_cast<PolygonType>(arg1A)->GetDataRead();
		SizeT nrVertices = polyData.size();
		SizeT nrEdges = 0;
		std::vector<std::set<int> > graph;
		std::vector<SizeT> domain_rel; domain_rel.reserve(nrVertices);

		if (nrVertices)
		{
			bp::connectivity_extraction<ScalarType> ce;
			typename bp::connectivity_extraction<ScalarType>::insert_resources ceInsertResources;

			bp::polygon_set_data<ScalarType> polygon;
			typename bp::polygon_set_data<ScalarType>::clean_resources psdCleanResources;
			for (SizeT i=0; i!=nrVertices; ++i)
			{
				if (polyData[i].size() > 2)
				{
					bp::assign(polygon, polyData[i], psdCleanResources);
					int result = ce.insert(polygon, ceInsertResources);
					assert(result == domain_rel.size());
					domain_rel.emplace_back(i);
				}
				if (processTimer.PassedSecs())
					reportF(SeverityTypeID::ST_MajorTrace, "{}{}: inserted {} / {} sequences"
						, itemRef
						, GetGroup()->GetNameStr()
						, AsString(i), AsString(nrVertices)
					);
			}

			if (domain_rel.size())
			{
				typename bp::connectivity_extraction<ScalarType>::extract_resources ceExtractResources;
				graph.resize(domain_rel.size());
				ce.extract(graph, ceExtractResources);

				for (auto gi = graph.begin(), ge = graph.end(); gi != ge; ++gi)
					nrEdges += gi->size();

				assert(nrEdges % 2 == 0);
				nrEdges /= 2;
			}
		}
		res->SetCount(ThrowingConvert< ResultingDomainType>(nrEdges));
		DataWriteLock resF1Lock(resF1);
		DataWriteLock resF2Lock(resF2);

		IndexAssigner32 indexAssigner1(resF1, resF1Lock.get(), no_tile, 0, nrEdges);
		IndexAssigner32 indexAssigner2(resF2, resF2Lock.get(), no_tile, 0, nrEdges);

		SizeT i=0, e=0;
		for (auto gi=graph.begin(), ge=graph.end(); gi!=ge; ++i, ++gi)
		{
			for (auto vsi = gi->begin(), vse=gi->end(); vsi!=vse; ++vsi)
				if (i < SizeT(*vsi))
				{
					assert(e < nrEdges);
					assert(*vsi < domain_rel.size());
					indexAssigner1.m_Indices[e] = domain_rel[i];
					indexAssigner2.m_Indices[e] = domain_rel[ * vsi ];
					++e;
				}
			if (processTimer.PassedSecs())
				reportF(SeverityTypeID::ST_MajorTrace, "{}{}: extracted {} / {} sequences"
					, itemRef
					, GetGroup()->GetNameStr()
					, AsString(gi - graph.begin()), AsString(graph.size())
				);
		}
		indexAssigner1.Store();
		indexAssigner2.Store();

		MG_CHECK(e == nrEdges);
		resF2Lock.Commit();
		resF1Lock.Commit();
	}
};

CommonOperGroup cogBC("box_connectivity", oper_policy::better_not_in_meta_scripting);

class AbstrBoxConnectivityOperator : public BinaryOperator
{
protected:
	using ResultingDomainType = UInt32;

	AbstrBoxConnectivityOperator(const DataItemClass* polyAttrClass)
		: BinaryOperator(&cogBC, Unit<ResultingDomainType>::GetStaticClass()
			, polyAttrClass, polyAttrClass
		)
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 2);

		const AbstrDataItem* arg1A = AsDataItem(args[0]); assert(arg1A);
		const AbstrDataItem* arg2A = AsDataItem(args[1]); assert(arg1A);

		const AbstrUnit* e = arg1A->GetAbstrDomainUnit();
		if (!mustCalc)
			e->UnifyDomain(arg2A->GetAbstrDomainUnit(), "e1", "e2", UM_Throw);


		auto res = Unit<ResultingDomainType>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew());
		res->SetTSF(TSF_Categorical);


		AbstrDataItem* resF1 = CreateDataItem(res.get(), tF1, res.get(), e).get(); // owned by res
		AbstrDataItem* resF2 = CreateDataItem(res.get(), tF2, res.get(), e).get(); // owned by res

		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);

			Calculate(res.get(), resF1, resF2, arg1A, arg2A);
		}
		resultHolder = res; // DualRef adopts the owning shared_tree_ptr
		return true;
	}
	virtual void Calculate(AbstrUnit* res, AbstrDataItem* resF1, AbstrDataItem* resF2, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A) const = 0;
};

template <typename P>
class BoxConnectivityOperator : public AbstrBoxConnectivityOperator
{
	using PointType = P;
	using ScalarType = scalar_of_t<P>;
	using RectType = Range<PointType>;
	using RectTypeCPtr = const RectType*;
	using Arg1Type = DataArray<PointType>;
	using SpatialIndexType = SpatialIndex<ScalarType, RectTypeCPtr>;

public:
	BoxConnectivityOperator()
		: AbstrBoxConnectivityOperator(Arg1Type::GetStaticClass())
	{}
	void Calculate(AbstrUnit* res, AbstrDataItem* resF1, AbstrDataItem* resF2, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A) const override
	{
		auto lowerBoundData = const_array_cast<PointType>(arg1A)->GetDataRead();
		auto upperBoundData = const_array_cast<PointType>(arg2A)->GetDataRead();

		std::vector<RectType> rects; rects.reserve(lowerBoundData.size());
		for (SizeT i = 0, n= lowerBoundData.size(); i !=n; ++i)
			rects.emplace_back(lowerBoundData[i], upperBoundData[i]);
		lowerBoundData = {};
		upperBoundData = {};

		auto rects_begin = begin_ptr(rects);
		auto rects_beyond = end_ptr(rects);
		auto spatialIndex = SpatialIndexType(rects_begin, rects_beyond);
		
		// counting. A touching query: float boxes that share only an edge or a corner are connected too, and so are integer
		// boxes, which are half-open, that are adjacent. The default query of the index yields a box only when it has an
		// interior in common with the query box, so such pairs were never reported, and a grid of unit squares had no pairs.
		SizeT nrEdges = 0;
		for (const auto& rect : rects)
		{
			SizeT index = &rect - begin_ptr(rects);
			for (auto iter = spatialIndex.begin_touching(rect); iter; ++iter)
			{
				SizeT index2 = (*iter)->get_ptr() - rects_begin;
				if (index < index2)
					++nrEdges;
			}
		}
		res->SetCount(ThrowingConvert<ResultingDomainType>(nrEdges));
		DataWriteLock resF1Lock(resF1);
		DataWriteLock resF2Lock(resF2);

		IndexAssigner32 indexAssigner1(resF1, resF1Lock.get(), no_tile, 0, nrEdges);
		IndexAssigner32 indexAssigner2(resF2, resF2Lock.get(), no_tile, 0, nrEdges);
		
		// The edges of one box in the order of index2: the spatial index yields the boxes that touch it in an order that
		// follows from how the index was built (#1289), which must not become the order of the result.
		SizeT e = 0;
		std::vector<SizeT> neighbours;
		for (const auto& rect : rects)
		{
			SizeT index = &rect - begin_ptr(rects);
			neighbours.clear();
			for (auto iter = spatialIndex.begin_touching(rect); iter; ++iter)
			{
				SizeT index2 = (*iter)->get_ptr() - rects_begin;
				if (index < index2)
					neighbours.emplace_back(index2);
			}
			std::sort(neighbours.begin(), neighbours.end());
			for (SizeT index2 : neighbours)
			{
				assert(e < nrEdges);
				indexAssigner1.m_Indices[e] = index;
				indexAssigner2.m_Indices[e] = index2;
				++e;
			}
		}
		indexAssigner1.Store();
		indexAssigner2.Store();

		MG_CHECK(e == nrEdges);
		resF2Lock.Commit();
		resF1Lock.Commit();
	}
};

// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************
#include "RtcInterface.h"

namespace 
{
	// issue #917: the twelve kernel suffixes (_i4HV .. _dXD) became an argument to
	// bp_minkowski_sum / bp_minkowski_difference. The suffixed operators keep working, but say
	// once per use what to write instead. The suffix carries both halves of the answer: its first
	// letter picks the operator, the rest is the variant literal.
	auto BpKernelSuffixObsMsg(CharPtr suffix) -> SharedStr
	{
		assert(suffix[0] == '_');
		CharPtr shape = suffix + 2; // past the '_' and the i/d
		CharPtr minkowskiOper = (suffix[1] == 'd' || suffix[1] == 'D') ? "bp_minkowski_difference" : "bp_minkowski_sum";

		return mySSPrintF(
			"the kernel shape is an argument now, so apply {} to the result of the same operator "
			"WITHOUT the suffix. bp_polygon{}(g, size) becomes {}(bp_polygon(g), size, '{}'), and "
			"bp_split_union_polygon{}(g, part, size) becomes "
			"bp_split_polygon({}(bp_union_polygon(g, part), size, '{}')). "
			"That materialises one intermediate polygon attribute which the fused operator did not. "
			"See the minkowski_sum wiki page"
			, minkowskiOper
			, suffix, minkowskiOper, shape
			, suffix, minkowskiOper, shape
		);
	}

	struct BpPolyOperatorGroup : CommonOperGroup
	{
		BpPolyOperatorGroup(CharPtr name, PolygonFlags flags, SharedStr obsMsg = SharedStr())
			: CommonOperGroup(name)
			, m_ObsMsg(obsMsg)
			, m_Instances(this, flags)
		{
			SetBetterNotInMetaScripting();
			if (!m_ObsMsg.empty())
				m_Policy |= oper_policy::deprecated;
		}

		CharPtr GetObsoleteMsg() const override { return m_ObsMsg.c_str(); }

		SharedStr m_ObsMsg;
		tl_oper::inst_tuple_templ<typelists::sint_points, BpPolygonOperator>
			m_Instances;
	};

	struct BpPartionedAlternatives
	{
		BpPartionedAlternatives(AbstrOperGroup* cog, PolygonFlags flags)
			: m_Instances(cog, flags)
		{}

		tl_oper::inst_tuple_templ<typelists::sint_points, BpPolygonOperator>
			m_Instances;
	};

	struct BgPolyOperatorGroup : CommonOperGroup
	{
		BgPolyOperatorGroup(CharPtr name, PolygonFlags flags)
			: CommonOperGroup(name)
			, m_Instances(this, flags)
		{
			SetBetterNotInMetaScripting();
		}

		tl_oper::inst_tuple_templ<typelists::seq_points, BgPolygonOperator>
			m_Instances;
	};

	struct BgPartitionedAlternatives
	{
		BgPartitionedAlternatives(AbstrOperGroup* cog, PolygonFlags flags)
			: m_Instances(cog, flags)
		{}

		tl_oper::inst_tuple_templ<typelists::seq_points, BgPolygonOperator>
			m_Instances;
	};

	struct CGAL_PolyOperatorGroup : CommonOperGroup
	{
		CGAL_PolyOperatorGroup(CharPtr name, PolygonFlags flags)
			: CommonOperGroup(name)
			, m_Instances(this, flags)
		{
			SetBetterNotInMetaScripting();
		}

		tl_oper::inst_tuple_templ<typelists::seq_points, CGAL_PolygonOperator>
			m_Instances;
	};

	struct CGAL_PartitionedAlternatives
	{
		CGAL_PartitionedAlternatives(AbstrOperGroup* cog, PolygonFlags flags)
			: m_Instances(cog, flags)
		{}

		tl_oper::inst_tuple_templ<typelists::seq_points, CGAL_PolygonOperator>
			m_Instances;
	};

	struct GEOS_PolyOperatorGroup : CommonOperGroup
	{
		GEOS_PolyOperatorGroup(CharPtr name, PolygonFlags flags)
			: CommonOperGroup(name)
			, m_Instances(this, flags)
		{
			SetBetterNotInMetaScripting();
		}

		tl_oper::inst_tuple_templ<tl::type_list<DPoint>, GEOS_PolygonOperator> // GEOS is restricted to DPoint; the non-DPoint geos code has been removed
			m_Instances;
	};

	struct GEOS_PartitionedAlternatives
	{
		GEOS_PartitionedAlternatives(AbstrOperGroup* cog, PolygonFlags flags)
			: m_Instances(cog, flags)
		{}

		tl_oper::inst_tuple_templ<tl::type_list<DPoint>, GEOS_PolygonOperator> // GEOS is restricted to DPoint; the non-DPoint geos code has been removed
			m_Instances;
	};

	struct DMS_PolyOperatorGroup : CommonOperGroup
	{
		DMS_PolyOperatorGroup(CharPtr name, PolygonFlags flags)
			: CommonOperGroup(name)
			, m_Instances(this, flags)
		{
			SetBetterNotInMetaScripting();
		}

		tl_oper::inst_tuple_templ<typelists::seq_points, DMS_PolygonOperator> // the sweep has no coordinate restriction
			m_Instances;
	};

	struct DMS_PartitionedAlternatives
	{
		DMS_PartitionedAlternatives(AbstrOperGroup* cog, PolygonFlags flags)
			: m_Instances(cog, flags)
		{}

		tl_oper::inst_tuple_templ<typelists::seq_points, DMS_PolygonOperator>
			m_Instances;
	};

	struct BpPolyOperatorGroups
	{
		BpPolyOperatorGroup simplePO, unionPO;
		BpPartionedAlternatives partitionedPO;

		BpPolyOperatorGroups(WeakStr nameTempl, PolygonFlags flags, SharedStr obsMsg = SharedStr())
			: simplePO(mySSPrintF(nameTempl.c_str(), "").c_str(), flags, obsMsg)
			, unionPO(mySSPrintF(nameTempl.c_str(), "union_").c_str(), PolygonFlags(flags | PolygonFlags::F_DoUnion), obsMsg)
			, partitionedPO(&unionPO, PolygonFlags(flags | PolygonFlags::F_DoPartUnion))
		{}
	};
	struct BgPolyOperatorGroups
	{
		BgPolyOperatorGroup simplePO, unionPO;
		BgPartitionedAlternatives partitionedPO;

		BgPolyOperatorGroups(WeakStr nameTempl, PolygonFlags flags)
			: simplePO(mySSPrintF(nameTempl.c_str(), "").c_str(), flags)
			, unionPO(mySSPrintF(nameTempl.c_str(), "union_").c_str(), PolygonFlags(flags | PolygonFlags::F_DoUnion))
			, partitionedPO(&unionPO, PolygonFlags(flags | PolygonFlags::F_DoPartUnion))
		{}
	};
	struct CGAL_PolyOperatorGroups
	{
		CGAL_PolyOperatorGroup simplePO, unionPO;
		CGAL_PartitionedAlternatives partitionedPO;

		CGAL_PolyOperatorGroups(WeakStr nameTempl, PolygonFlags flags)
			: simplePO(mySSPrintF(nameTempl.c_str(), "").c_str(), flags)
			, unionPO(mySSPrintF(nameTempl.c_str(), "union_").c_str(), PolygonFlags(flags | PolygonFlags::F_DoUnion))
			, partitionedPO(&unionPO, PolygonFlags(flags | PolygonFlags::F_DoPartUnion))
		{}
	};
	struct GEOS_PolyOperatorGroups
	{
		GEOS_PolyOperatorGroup simplePO, unionPO;
		GEOS_PartitionedAlternatives partitionedPO;

		GEOS_PolyOperatorGroups(WeakStr nameTempl, PolygonFlags flags)
			: simplePO(mySSPrintF(nameTempl.c_str(), "").c_str(), flags)
			, unionPO(mySSPrintF(nameTempl.c_str(), "union_").c_str(), PolygonFlags(flags | PolygonFlags::F_DoUnion))
			, partitionedPO(&unionPO, PolygonFlags(flags | PolygonFlags::F_DoPartUnion))
		{}
	};
	struct DMS_PolyOperatorGroups
	{
		DMS_PolyOperatorGroup simplePO, unionPO;
		DMS_PartitionedAlternatives partitionedPO;

		DMS_PolyOperatorGroups(WeakStr nameTempl, PolygonFlags flags)
			: simplePO(mySSPrintF(nameTempl.c_str(), "").c_str(), flags)
			, unionPO(mySSPrintF(nameTempl.c_str(), "union_").c_str(), PolygonFlags(flags | PolygonFlags::F_DoUnion))
			, partitionedPO(&unionPO, PolygonFlags(flags | PolygonFlags::F_DoPartUnion))
		{}
	};
	struct BpPolyOperatorGroupss
	{
		SharedStr m_ObsMsg; // declared first: simple and split are initialised from it
		BpPolyOperatorGroups simple, split;

		BpPolyOperatorGroupss(CharPtr suffix, PolygonFlags flags, bool isDeprecatedKernelSuffix = false)
			: m_ObsMsg(isDeprecatedKernelSuffix ? BpKernelSuffixObsMsg(suffix) : SharedStr())
			, simple( BpPolyOperatorGroups(SharedStr("bp_{}polygon")+ suffix, flags, m_ObsMsg) )
			, split( BpPolyOperatorGroups(SharedStr("bp_split_{}polygon") + suffix, flags | PolygonFlags::F_DoSplit, m_ObsMsg) )
		{}
	};
	struct BgPolyOperatorGroupss
	{
		BgPolyOperatorGroups
			simple = BgPolyOperatorGroups(SharedStr("bg_{}polygon"), PolygonFlags())
		,	split = BgPolyOperatorGroups(SharedStr("bg_split_{}polygon"), PolygonFlags::F_DoSplit)
		;
	};
	struct CGAL_PolyOperatorGroupss
	{
		CGAL_PolyOperatorGroups
			simple = CGAL_PolyOperatorGroups(SharedStr("cgal_{}polygon"), PolygonFlags())
			, split = CGAL_PolyOperatorGroups(SharedStr("cgal_split_{}polygon"), PolygonFlags::F_DoSplit)
			;
	};
	struct GEOS_PolyOperatorGroupss
	{
		GEOS_PolyOperatorGroups
			simple = GEOS_PolyOperatorGroups(SharedStr("geos_{}polygon"), PolygonFlags())
			, split = GEOS_PolyOperatorGroups(SharedStr("geos_split_{}polygon"), PolygonFlags::F_DoSplit)
			;
	};
	struct DMS_PolyOperatorGroupss
	{
		DMS_PolyOperatorGroups
			simple = DMS_PolyOperatorGroups(SharedStr("dms_{}polygon"), PolygonFlags())
			, split = DMS_PolyOperatorGroups(SharedStr("dms_split_{}polygon"), PolygonFlags::F_DoSplit)
			;
	};

	//static CommonOperGroup grOverlayPolygon("overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grBgOverlayPolygon("bg_overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grBpOverlayPolygon("bp_overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grCGALOverlayPolygon("cgal_overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grGEOSOverlayPolygon("geos_overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grBgPolygonConnectivity  ("bg_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grBpPolygonConnectivity  ("bp_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grCGALPolygonConnectivity("cgal_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grGEOSPolygonConnectivity("geos_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grDMSOverlayPolygon("dms_overlay_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	static CommonOperGroup grDMSPolygonConnectivity("dms_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);


	template <typename P> using BoostPolygonOverlayOperator  = PolygonOverlayOperator<P, geometry_library::boost_polygon, true>;
	template <typename P> using BoostGeometryOverlayOperator = PolygonOverlayOperator<P, geometry_library::boost_geometry, true>;
	template <typename P> using CGAL_OverlayOperator = PolygonOverlayOperator<P, geometry_library::cgal, true>;
	template <typename P> using GEOS_OverlayOperator = PolygonOverlayOperator<P, geometry_library::geos, true>;
	template <typename P> using BoostPolygonConnectivityOperator = PolygonOverlayOperator<P, geometry_library::boost_polygon, false>;
	template <typename P> using BoostGeometryConnectivityOperator = PolygonOverlayOperator<P, geometry_library::boost_geometry, false>;
	template <typename P> using CGAL_ConnectivityOperator = PolygonOverlayOperator<P, geometry_library::cgal, false>;
	template <typename P> using GEOS_ConnectivityOperator = PolygonOverlayOperator<P, geometry_library::geos, false>;
	template <typename P> using DMS_OverlayOperator = PolygonOverlayOperator<P, geometry_library::dms, true>;
	template <typename P> using DMS_ConnectivityOperator = PolygonOverlayOperator<P, geometry_library::dms, false>;

//	tl_oper::inst_tuple_templ<typelists::sint_points , BoostPolygonOverlayOperator > boostPolygonOverlayOperators   (grOverlayPolygon, false);
	tl_oper::inst_tuple_templ<typelists::sint_points , BoostPolygonOverlayOperator > boostPolygonBpOverlayOperators (grBpOverlayPolygon, false);
//	tl_oper::inst_tuple_templ<typelists::float_points, BoostGeometryOverlayOperator> boostGeometryOverlayOperators  (grOverlayPolygon, false);
	tl_oper::inst_tuple_templ<typelists::points      , BoostGeometryOverlayOperator> boostGeometryBgOverlayOperators(grBgOverlayPolygon, false);
	tl_oper::inst_tuple_templ<typelists::points,       CGAL_OverlayOperator> cgalOverlayOperators(grCGALOverlayPolygon, false);
	tl_oper::inst_tuple_templ<tl::type_list<DPoint>, GEOS_OverlayOperator> geosOverlayOperators(grGEOSOverlayPolygon, false); // GEOS is DPoint-only

	tl_oper::inst_tuple_templ<typelists::sint_points, PolygonConnectivityOperator>	polygonConnectivityOperators;
	tl_oper::inst_tuple_templ<typelists::points,      BoxConnectivityOperator>	    boxConnectivityOperators;

	tl_oper::inst_tuple_templ<typelists::sint_points, BoostPolygonConnectivityOperator> boostPolygonConnectivityOperators(grBpPolygonConnectivity, false);
	tl_oper::inst_tuple_templ<typelists::points, BoostGeometryConnectivityOperator> boostGeometryConnectivityOperators(grBgPolygonConnectivity, false);
	tl_oper::inst_tuple_templ<typelists::points, CGAL_ConnectivityOperator> cgalConnectivityOperators(grCGALPolygonConnectivity, false);
	tl_oper::inst_tuple_templ<typelists::points, GEOS_ConnectivityOperator> geosConnectivityOperators(grGEOSPolygonConnectivity, false);
	tl_oper::inst_tuple_templ<typelists::points, DMS_OverlayOperator> dmsOverlayOperators(grDMSOverlayPolygon, false);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConnectivityOperator> dmsConnectivityOperators(grDMSPolygonConnectivity, false);

	tl_oper::inst_tuple_templ<typelists::sint_points, BoostPolygonOverlayOperator> boostPolygonBpOverlay1Operators(grBpOverlayPolygon, true);
	tl_oper::inst_tuple_templ<typelists::points, BoostGeometryOverlayOperator> boostGeometryBgOverlay1Operators(grBgOverlayPolygon, true);
	tl_oper::inst_tuple_templ<typelists::points, CGAL_OverlayOperator> cgalOverlay1Operators(grCGALOverlayPolygon, true);
	tl_oper::inst_tuple_templ<tl::type_list<DPoint>, GEOS_OverlayOperator> geosOverlay1Operators(grGEOSOverlayPolygon, true); // GEOS is DPoint-only
	tl_oper::inst_tuple_templ<typelists::sint_points, BoostPolygonConnectivityOperator> boostPolygonConnectivity1Operators(grBpPolygonConnectivity, true);
	tl_oper::inst_tuple_templ<typelists::points, BoostGeometryConnectivityOperator> boostGeometryConnectivity1Operators(grBgPolygonConnectivity, true);
	tl_oper::inst_tuple_templ<typelists::points, CGAL_ConnectivityOperator> cgalConnectivity1Operators(grCGALPolygonConnectivity, true);
	tl_oper::inst_tuple_templ<typelists::points, GEOS_ConnectivityOperator> geosConnectivity1Operators(grGEOSPolygonConnectivity, true);
	tl_oper::inst_tuple_templ<typelists::points, DMS_OverlayOperator> dmsOverlay1Operators(grDMSOverlayPolygon, true);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConnectivityOperator> dmsConnectivity1Operators(grDMSPolygonConnectivity, true);
	// the grouped forms (#1305): dms_polygon_connectivity(poly, groups), each pair once, and
	// dms_polygon_connectivity(polyA, polyB, groupsA, groupsB): no pair within one group, and one pair per pair of groups
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConnectivityOperator> dmsConnectivityG1Operators(grDMSPolygonConnectivity, OverlayForm::OneGrouped);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConnectivityOperator> dmsConnectivityG2Operators(grDMSPolygonConnectivity, OverlayForm::TwoGrouped);

	// dms_convex_polygon_connectivity: the same four forms, with every polygon a convex ring as premise (#1305)
	static CommonOperGroup grDMSConvexPolygonConnectivity("dms_convex_polygon_connectivity", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);
	template <typename P> using DMS_ConvexConnectivityOperator = PolygonOverlayOperator<P, geometry_library::dms, false, true>;
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConvexConnectivityOperator> dmsConvexConnectivity1Operators (grDMSConvexPolygonConnectivity, OverlayForm::One);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConvexConnectivityOperator> dmsConvexConnectivity2Operators (grDMSConvexPolygonConnectivity, OverlayForm::Two);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConvexConnectivityOperator> dmsConvexConnectivityG1Operators(grDMSConvexPolygonConnectivity, OverlayForm::OneGrouped);
	tl_oper::inst_tuple_templ<typelists::points, DMS_ConvexConnectivityOperator> dmsConvexConnectivityG2Operators(grDMSConvexPolygonConnectivity, OverlayForm::TwoGrouped);


	// The obsolete UNPREFIXED boost::polygon operators (was: PolyOperatorGroupss simple) have been
	// removed; they were deprecated in v20. Use the bp_/bg_/cgal_/geos_ prefixed variants below.

	BpPolyOperatorGroupss bp_simple("", PolygonFlags());
	BpPolyOperatorGroupss bp_f1("_filtered", PolygonFlags::F_Filter1);
	BpPolyOperatorGroupss bp_f2("_inflated", PolygonFlags::F_Inflate1);
	BpPolyOperatorGroupss bp_f3("_deflated", PolygonFlags::F_Deflate1);
	// The twelve kernel-suffix families, all DEPRECIATED since issue #917 (the trailing `true`):
	// 48 registered names -- 12 suffixes x {plain, union, split, split_union} -- that exist only to
	// pick one of the twelve rings. bp_minkowski_sum / bp_minkowski_difference take the shape as an
	// argument instead. _filtered / _inflated / _deflated above are NOT part of this: they use
	// bp::keep and polygon_set_data::resize, not a Minkowski kernel.
	BpPolyOperatorGroupss bp_f4("_i4HV", PolygonFlags::F_I4HV1, true);
	BpPolyOperatorGroupss bp_f5("_i4D", PolygonFlags::F_I4D1, true);
	BpPolyOperatorGroupss bp_f6("_i8D", PolygonFlags::F_I8D1, true);
	BpPolyOperatorGroupss bp_f7("_i16D", PolygonFlags::F_I16D1, true);
	BpPolyOperatorGroupss bp_f8("_iXHV", PolygonFlags::F_IXHV1, true);
	BpPolyOperatorGroupss bp_f9("_iXD", PolygonFlags::F_IXD1, true);
	BpPolyOperatorGroupss bp_fa("_d4HV", PolygonFlags::F_D4HV1, true);
	BpPolyOperatorGroupss bp_fb("_d4D", PolygonFlags::F_D4D1, true);
	BpPolyOperatorGroupss bp_fc("_d8D", PolygonFlags::F_D8D1, true);
	BpPolyOperatorGroupss bp_fd("_d16D", PolygonFlags::F_D16D1, true);
	BpPolyOperatorGroupss bp_fe("_dXHV", PolygonFlags::F_DXHV1, true);
	BpPolyOperatorGroupss bp_ff("_dXD", PolygonFlags::F_DXD1, true);

	BgPolyOperatorGroupss bg_simple;
	CGAL_PolyOperatorGroupss cgal_simple;
	GEOS_PolyOperatorGroupss geos_simple;
	// dms_polygon, dms_union_polygon (with and without a partitioning), dms_split_polygon and
	// dms_split_union_polygon: the sweep of DMS_Traits.h, which does not require valid operands.
	DMS_PolyOperatorGroupss dms_simple;
	// dms_split_convex_polygon: dms_split_polygon's reading and result, with strictly convex parts (#1300)
	DMS_PolyOperatorGroup dms_split_convex("dms_split_convex_polygon", PolygonFlags::F_DoSplit | PolygonFlags::F_Convex);
	// dms_split_convex_polygon_keilsnoeyink: the same, with the minimum number of parts for every ring without holes
	// that stays within the caps of MinConvexPartition (#1305); slower, by a factor 4 on building outlines
	DMS_PolyOperatorGroup dms_split_convex_min("dms_split_convex_polygon_keilsnoeyink", PolygonFlags::F_DoSplit | PolygonFlags::F_Convex | PolygonFlags::F_ConvexMin);

	// The obsolete UNPREFIXED filtered/inflated/deflated boost::polygon operators (PolyOperatorGroupsss
	// f2..f2f) have been removed; they were deprecated in v20. Use the bp_*/bg_*/cgal_*/geos_* variants above.
}

/******************************************************************************/
