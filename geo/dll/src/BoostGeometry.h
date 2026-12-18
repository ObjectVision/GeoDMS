// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(MG_GEO_BOOST_GEOMETRY_H)
#define MG_GEO_BOOST_GEOMETRY_H

#include "RtcTypeLists.h"
#include "RtcVersionNumbers.h" // DMS_VERSION_MAJOR and DMS_DEPRECATION_ERROR_MAJOR, for the switch in CheckGeometryArgComposition
#include "VersionComponent.h"
#include "ser/SequenceArrayStream.h"

#include "dbg/Diagnostics.h"
#include "dbg/Timer.h"
#include "geom/RingIterator.h"
#include "mci/ValueClass.h"
#include "mci/ValueWrap.h"
#include "utl/TypeListOper.h"
#include "xct/DmsException.h"

#include "ParallelTiles.h"
#include "Unit.h"
#include "UnitClass.h"

#include "OperAttrBin.h"
#include "geom/RemoveAdjacentsAndSpikes.h"

#include <boost/geometry.hpp>
#include <boost/geometry/algorithms/within.hpp>
#include <boost/geometry/geometries/multi_linestring.hpp>


//============================  boost geometry ============================


using bg_multi_point_t = boost::geometry::model::multi_point<DPoint>;
using bg_linestring_t = boost::geometry::model::linestring<DPoint>;
using bg_multi_linestring_t = boost::geometry::model::multi_linestring<bg_linestring_t>;
using bg_ring_t = boost::geometry::model::ring<DPoint>;
using bg_polygon_t = boost::geometry::model::polygon<DPoint>;
using bg_multi_polygon_t = boost::geometry::model::multi_polygon<bg_polygon_t>;

namespace boost::geometry::traits
{
	// define Point<T> as model for concept boost::geometry::point
	template <typename T> struct tag<Point<T>> { using type = point_tag; };
	template <typename T> struct dimension<Point<T>> : ::dimension_of < Point<T>> {};
	template <typename T> struct coordinate_type<Point<T>> { using type = T; };
	template <typename T> struct coordinate_system<Point<T>> { using type = boost::geometry::cs::cartesian; };

	template <typename T, std::size_t Index>
	struct access<Point<T>, Index> {
		static_assert(Index < 2, "Out of range");
		using CoordinateType = T;
		static inline CoordinateType get(Point<T> const& p) { if constexpr (Index == 0) return p.X(); else return p.Y(); }
		static inline void set(Point<T>& p, CoordinateType const& value) { if constexpr (Index == 0) p.X() = value; else p.Y() = value; }
	};

} //  namespace boost::geometry::traits

template <typename P>
struct bg_union_poly_traits
{
	using coordinate_type = Float64;
	using point_type = Point<coordinate_type>;
	using ring_type = sequence_traits<point_type>::container_type;

	using polygon_with_holes_type = boost::geometry::model::polygon<point_type>;

	using multi_polygon_type  = boost::geometry::model::multi_polygon<polygon_with_holes_type>;
	using polygon_result_type = multi_polygon_type; //  std::vector<polygon_with_holes_type>;
};


// TODO: return_lower_bound obv concepts overloaden

template<typename P>
void MakeLowerBound(P& lb, const boost::geometry::model::ring<P>& mp)
{
	for (const auto& p : mp)
		MakeLowerBound(lb, p);
}

template<typename P>
void MakeLowerBound(P& lb, const boost::geometry::model::linestring<P>& ls)
{
	for (const auto& p : ls)
		MakeLowerBound(lb, p);
}

template<typename P>
void MakeLowerBound(P& lb, const boost::geometry::model::multi_linestring<boost::geometry::model::linestring<P>>& mls)
{
	for (const auto& ls : mls)
		MakeLowerBound(lb, ls);
}

template<typename P>
void MakeLowerBound(P& lb, const boost::geometry::model::multi_point<P>& mp)
{
	for (const auto& p : mp)
		MakeLowerBound(lb, p);
}

template<typename P>
void MakeLowerBound(P& lb, const boost::geometry::model::polygon<P>& mp)
{
	// asume all inner rings are inside the envelope of the outer ring
	MakeLowerBound(lb, mp.outer());
}

template<typename P, typename Polygon>
void MakeLowerBound(P& lb, const boost::geometry::model::multi_polygon<Polygon>& mp)
{
	for (const auto& p : mp)
		MakeLowerBound(lb, p);
}

inline bool clean(bg_ring_t& ring)
{
	// Accepts an open as well as a closed ring: this function closes the ring itself (emplace_back
	// below). A closed one loses its duplicate end point to remove_adjacents_and_spikes, an open one
	// has nothing to lose, and both end up closed. The callers in assign_multi_polygon drop that
	// duplicate up front, so the ring is copied once instead of copied and then trimmed. See #1219.
	remove_adjacents_and_spikes(ring);
	if (ring.size() < 3)
	{
		ring.clear();
		return false;
	}
	assert(ring.front() != ring.back());
	ring.emplace_back(ring.front());
	return true;
}

inline void move(bg_ring_t& ring, DPoint displacement)
{
	assert(ring.empty() || ring.front() == ring.back());
	for (auto& p : ring)
		boost::geometry::add_point(p, displacement);
	clean(ring);
}

inline void move(bg_linestring_t& ls, DPoint displacement)
{
	for (auto& p : ls)
		boost::geometry::add_point(p, displacement);
	if (ls.size() < 2)
		return;
	remove_adjacents(ls);
	assert(!ls.empty());
}

inline void move(bg_multi_point_t& ms, DPoint displacement)
{
	for (auto& p : ms)
		boost::geometry::add_point(p, displacement);
}

inline void move(bg_multi_linestring_t& mls, DPoint displacement)
{
	for (auto& ls : mls)
		move(ls, displacement);
}

inline void move(bg_polygon_t& polygon, DPoint displacement)
{
	move(polygon.outer(), displacement);
	if (polygon.outer().empty())
	{
		polygon.inners().clear();
		return;
	}
	for (auto& ir : polygon.inners())
		move(ir, displacement);
}

template<typename P, typename Polygon>
void move(boost::geometry::model::multi_polygon<Polygon>& mp, P displacement)
{
	for (auto& polygon : mp)
		move(polygon, displacement);
}

template <typename P>
bool empty(boost::geometry::model::ring<P>& ring)
{
	if (ring.size() > 3)
		return false;
	if (ring.size() < 3)
		return true;

	dms_assert(ring.size() == 3);
	return ring[0] == ring[2];
}

template <typename P>
void write_linestring(SA_Reference<P> resDataRef, const bg_linestring_t& ls)
{
	for (const auto& p : ls)
		resDataRef.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("write_linestring")p);
}

template <typename P>
void bg_store_multi_linestring(SA_Reference<P> resDataRef, const bg_multi_linestring_t& mls)
{
	SizeT nrPoints = 0;
	if (!mls.empty())
	{
		for (const auto& ls : mls)
			nrPoints += ls.size();
		nrPoints += mls.size() - 1; // add space for the separators
	}

	resDataRef.clear();
	if (nrPoints == 0)
		return;

	resDataRef.reserve(nrPoints MG_DEBUG_ALLOCATOR_SRC("bg_store_multi_linestring"));

	assert(!mls.empty());
	write_linestring(resDataRef, mls.front());

	SizeT nrWrittenLineStrings = 1, nrLineStrings = mls.size();
	while (nrWrittenLineStrings != nrLineStrings)
	{
		resDataRef.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("bg_store_multi_linestring") Undefined()); // write a separator
		write_linestring(resDataRef, mls[nrWrittenLineStrings++]);
	}
}

template <typename DmsPointType>
void bg_store_ring(SA_Reference<DmsPointType> resDataElem, const auto& ring)
{
	assert(ring.begin()[0] == ring.end()[-1]); // closed ?
	resDataElem.append_range(ring MG_DEBUG_ALLOCATOR_SRC("bg_store_ring"));
}

template <typename DmsPointType>
void bg_store_ring(std::vector<DmsPointType>& resDataElem, const auto& ring)
{
	assert(ring.begin()[0] == ring.end()[-1]); // closed ?
	resDataElem.append_range(ring);
}

template <typename DmsPointType, typename Ring>
void bg_store_ring(locked_sequence<DmsPointType>& resDataElem, Ring&& ring)
{
	assert(ring.begin()[0] == ring.end()[-1]); // closed ?
	resDataElem.append_range(std::forward<Ring>(ring) MG_DEBUG_ALLOCATOR_SRC("bg_store_ring"));
}

template <typename DmsPointType, typename Ring>
void bg_store_ring(my_vector<DmsPointType>& resDataElem, Ring&& ring)
{
	assert(ring.begin()[0] == ring.end()[-1]); // closed ?
	resDataElem.append_range(std::forward<Ring>(ring) MG_DEBUG_ALLOCATOR_SRC("bg_store_ring"));
}

template <dms_sequence E>
void bg_store_polygon(E&& ref, const bg_polygon_t& resPoly)
{
	bg_store_ring(ref, resPoly.outer());

	for (const auto& resHole : resPoly.inners())
		bg_store_ring(ref, resHole);
	auto nh = resPoly.inners().size();
	if (!nh)
		return;
	--nh;
	while (nh)
	{
		--nh;
		ref.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("bg_store_polygon") resPoly.inners()[nh].end()[-1] );
	}
	ref.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("bg_store_polygon") resPoly.outer().end()[-1]);
}

template <dms_sequence E>
void bg_store_multi_polygon(E&& ref, const bg_multi_polygon_t& resMP)
{
	ref.clear();

	auto np = resMP.size();
	if (!np)
		return;

	SizeT count = np - 1;

	for (const auto& resPoly : resMP)
	{
		assert(resPoly.outer().size());
		count += resPoly.outer().size();
		for (auto hi = resPoly.inners().begin(), he = resPoly.inners().end(); hi != he; ++hi)
			count += hi->size() + 1;
	}

	ref.reserve(count MG_DEBUG_ALLOCATOR_SRC("bg_store_multi_polygon"));

	for (const auto& resPoly : resMP)
		bg_store_polygon(ref, resPoly);

	--np;
	while (np)
	{
		--np;
		ref.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("bg_store_multi_polygon") resMP[np].outer().end()[-1]);
	}
	assert(ref.size() == count);
}

template <dms_sequence E, typename BG_MP>
void bg_assign(E&& ref, BG_MP&& resMP)
{
	bg_store_multi_polygon(std::forward<E>(ref), std::forward<BG_MP>(resMP));
}

template <typename RI, typename BG_MP>
auto bg_split_assign(RI resIter, const BG_MP& mp) -> RI
{
	using value_type = scalar_of_t<typename RI::value_type>;

	for (auto i = mp.begin(), e = mp.end(); i != e; ++resIter, ++i)
	{
		auto& outerRing = i->outer();
		SizeT count = outerRing.size();
		assert(count);
		for (auto hi = i->inners().begin(), he = i->inners().end(); hi != he; ++hi)
			count += hi->size() + 1;

		resIter->clear();
		resIter->reserve(count MG_DEBUG_ALLOCATOR_SRC("bg_split_assign"));

		assert(outerRing.begin() != outerRing.end());
		assert(outerRing.begin()[0] == outerRing.end()[-1]);

		bg_store_polygon(*resIter, *i);
		assert(resIter->size() == count);
	}
	return resIter;
}

// *****************************************************************************
//	assign from GeoDSM sequences to boost::geometry objects
// *****************************************************************************

template <typename DmsPointType>
void assign_polygon(bg_polygon_t& resPoly, SA_ConstReference<DmsPointType> polyRef, bool mustInsertInnerRings
	, bg_ring_t& helperRing)
{
	resPoly.clear(); dms_assert(resPoly.outer().empty() and resPoly.inners().empty());

	SA_ConstRingIterator<DmsPointType> rb(polyRef, 0), re(polyRef, -1);
	auto ri = rb;
	if (ri == re)
		return;

	bool outerOrientation = true;
	for (; ri != re; ++ri)
	{
		auto currRing = *ri;
		auto ringBegin = currRing.begin(), ringEnd = currRing.end();
		dms_assert(ringBegin != ringEnd);
		if (ringEnd[-1] == ringBegin[0])
			--ringEnd; // skip last point if it is the same as the first point, as clean() closes the ring below anyway

		helperRing.assign(ringBegin, ringEnd);
		if (!clean(helperRing))
		{
			if (ri == rb)
				break;
			else
				continue;
		}

		dms_assert(helperRing.begin() != helperRing.end());
		dms_assert(helperRing.begin()[0] == helperRing.end()[-1]); // closed ?

		bool currOrientation = (boost::geometry::area(helperRing) > 0);
		if (ri == rb)
		{
			resPoly.outer() = helperRing;
			outerOrientation = currOrientation;
		}
		else
		{
			if (outerOrientation == currOrientation)
				// don't start on 2nd polygon
				throwErrorD("assign_polygon", "second ring with same orientation detected as first ring; "
					"consider using an operation that supports multi_polygons (bg_buffer_multi_polygon or outer_multi_polygon)"
				);

			if (mustInsertInnerRings)
				resPoly.inners().emplace_back(helperRing);
		}
	}
}

template <typename DmsPointType>
void assign_multi_polygon(bg_multi_polygon_t& resMP, SA_ConstReference<DmsPointType> polyRef, bool mustInsertInnerRings
	, bg_polygon_t& helperPolygon
	, bg_ring_t& helperRing
)
{
	resMP.clear();

	SA_ConstRingIterator<DmsPointType>
		rb(polyRef, 0),
		re(polyRef, -1);
	if (rb == re)
		return;

	auto assignCleanRing = [&helperRing](SA_ConstRingIterator<DmsPointType> ri) -> bool
	{
		auto currRing = *ri;
		auto ringBegin = currRing.begin(), ringEnd = currRing.end();
		assert(ringBegin != ringEnd);
		if (ringEnd[-1] == ringBegin[0])
			--ringEnd; // skip last point if it is the same as the first point, as clean() closes the ring below anyway

		helperRing.assign(ringBegin, ringEnd);
		return clean(helperRing);
	};

	// The ring with the largest area decides what "outer" means for this feature, as in
	// geos_create_polygons, which explains why (issues #1212 and #1390): a ring wound like it opens a
	// polygon, a ring wound the other way is a hole of the polygon before it, or of the first polygon
	// when it comes before every outer ring. The rings are cleaned twice, once to find that ring and
	// once to assign them, so that no copy of each ring has to be kept.
	bool outerOrientation = true;
	double largestArea = -1.0;
	for (auto ri = rb; ri != re; ++ri)
	{
		if (!assignCleanRing(ri))
			continue;
		double ringArea = boost::geometry::area(helperRing);
		if (std::abs(ringArea) > largestArea)
		{
			largestArea = std::abs(ringArea);
			outerOrientation = (ringArea > 0);
		}
	}
	if (largestArea < 0.0)
		return; // no ring survived cleaning

	helperPolygon.clear();
	for (auto ri = rb; ri != re; ++ri)
	{
		if (!assignCleanRing(ri))
			continue;

		assert(helperRing.begin() != helperRing.end());
		assert(helperRing.begin()[0] == helperRing.end()[-1]); // closed ?
		bool currOrientation = (boost::geometry::area(helperRing) > 0);
		if (currOrientation == outerOrientation)
		{
			if (!helperPolygon.outer().empty())
			{
				resMP.emplace_back(std::move(helperPolygon));
				helperPolygon.clear();
			}
			assert(helperPolygon.outer().empty()); // the holes that came before the first outer ring stay

			helperPolygon.outer().swap(helperRing);	// swap is faster than assign

			// skip outer rings that intersect with a previous outer ring if innerRings are skipped
			if (!mustInsertInnerRings)
			{
				SizeT polygonIndex = 0;
				while (polygonIndex < resMP.size())
				{
					auto currPolygon = resMP.begin() + polygonIndex;
					if (boost::geometry::intersects(currPolygon->outer(), helperPolygon.outer()))
					{
						if (boost::geometry::within(currPolygon->outer(), helperPolygon.outer()))
						{
							resMP.erase(currPolygon);
							continue;
						}
						if (boost::geometry::within(helperPolygon.outer(), currPolygon->outer()))
						{
							helperPolygon.clear();
							assert(helperPolygon.outer().empty() && helperPolygon.inners().empty());
							break;
						}

						if (boost::geometry::overlaps(currPolygon->outer(), helperPolygon.outer()))
							throwDmsErrF("OuterPolygon: unexpected overlap of two outer rings in {}", AsString(polyRef).c_str());

						// a combination of touching outer rings such as in an 8 shape is 
					}
					polygonIndex++;
				}
			}
		}
		else if (mustInsertInnerRings)
		{
			helperPolygon.inners().emplace_back(helperRing);
		}
	}
	if (!helperPolygon.outer().empty())
		resMP.emplace_back(helperPolygon);
}


template<typename DmsPointType>
void dms_assign(bg_multi_polygon_t& lvalue, SA_ConstReference<DmsPointType> rvalue)
{
	bg_polygon_t helperPolygon;
	bg_ring_t helperRing;

	assign_multi_polygon(lvalue, rvalue, true, helperPolygon, helperRing);
}


struct bg_intersection_direct {
	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r) const
	{
		boost::geometry::intersection(std::forward<A>(a), std::forward<B>(b), r);
	}
};

struct bg_union_direct {
	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r) const
	{
		boost::geometry::union_(std::forward<A>(a), std::forward<B>(b), r);
	}
};

struct bg_difference_direct {
	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r) const
	{
		boost::geometry::difference(std::forward<A>(a), std::forward<B>(b), r);
	}
};

struct bg_sym_difference_direct {

	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r) const
	{
		boost::geometry::sym_difference(std::forward<A>(a), std::forward<B>(b), r);
	}
};


auto fix_bg_polygons_with_CGAL(bg_multi_polygon_t&& input) -> bg_multi_polygon_t;
auto fix_bg_polygons_with_GEOS(bg_multi_polygon_t&& input) -> bg_multi_polygon_t;

template<typename Geometry>
bg_multi_polygon_t clean_bg_geometry(Geometry&& input)
{
	namespace bg = boost::geometry;

	std::string reason;
	if (boost::geometry::is_valid(input, reason))
		return input;

	reportF(SeverityTypeID::ST_Warning, "clean bg geometry with GEOS because \"{}\".", reason);

	auto output = fix_bg_polygons_with_GEOS(std::move(input));

	std::string reason2;
	if (boost::geometry::is_valid(output, reason2))
		return output;

	// A second round: dropping degenerate rings in the first pass can expose geometry that
	// the GEOS repair (clean_geos_geometry) is able to settle now.
	reportF(SeverityTypeID::ST_Warning, "fix_bg_polygons_with_GEOS did not settle because \"{}\"; retrying.", reason2);

	output = fix_bg_polygons_with_GEOS(std::move(output));

	std::string reason3;
	if (boost::geometry::is_valid(output, reason3))
		return output;

	// Never hand invalid geometry to boost::geometry: its algorithms document invalid input as
	// undefined behaviour, and that killed the process without any [E] line, leaving the log cut
	// off mid-line (issue #1176). Failing the item here turns that silent kill into a reportable
	// error that names the geometry problem.
	throwDmsErrF("clean_bg_geometry: GEOS could not repair this geometry: \"{}\"", reason3);
}

// Both functions compare the size of the outer ring with the sizes of its holes, whatever their
// winding: the net area is |outer| - sum |inner|. They used to subtract the signed inner areas from
// the signed outer area, so correctly wound holes (negative) enlarged the outer ring, and an outer
// ring that fixWindingOrders had just reversed kept its negative area, which then always removed the
// polygon it had repaired, with a warning about its holes.
inline void checkWindingOrders(const bg_multi_polygon_t& mp)
{
	for (const auto& polygon : mp)
	{
		auto outerArea = boost::geometry::area(polygon.outer());
		if (outerArea < 0)
			reportF(SeverityTypeID::ST_Warning, "checkWindingOrders: outer ring has negative area {:f}", outerArea);
		auto netArea = std::abs(outerArea);
		for (const auto& inner : polygon.inners())
		{
			auto innerArea = boost::geometry::area(inner);
			if (innerArea > 0)
				reportF(SeverityTypeID::ST_Warning, "checkWindingOrders: inner ring has positive area {:f}", innerArea);
			netArea -= std::abs(innerArea);
		}
		if (netArea < 0)
			reportF(SeverityTypeID::ST_Warning, "checkWindingOrders: inner rings sum up to more than the outer ring with {:f}", netArea);
	}
}

inline void fixWindingOrders(bg_multi_polygon_t& mp)
{
	bool mustRemovePolygons = false;
	for (auto& polygon : mp)
	{
		auto outerArea = boost::geometry::area(polygon.outer());
		if (outerArea < 0)
		{
			reportF(SeverityTypeID::ST_Warning, "fixWindingOrders: outer ring had negative area {:f}", outerArea);
			std::reverse(polygon.outer().begin(), polygon.outer().end());
		}
		auto netArea = std::abs(outerArea);
		for (auto& inner : polygon.inners())
		{
			auto innerArea = boost::geometry::area(inner);
			if (innerArea > 0)
			{
				reportF(SeverityTypeID::ST_Warning, "fixWindingOrders: inner ring had positive area {:f}", innerArea);
				std::reverse(inner.begin(), inner.end());
			}
			netArea -= std::abs(innerArea);
		}
		if (netArea < 0)
		{
			reportF(SeverityTypeID::ST_Warning, "fixWindingOrders: inner rings sum up to more than the outer ring with {:f}", netArea);
			mustRemovePolygons = true;
			polygon = {};
		}
	}
	if (mustRemovePolygons)
		mp.erase(std::remove_if(mp.begin(), mp.end(), [](const bg_polygon_t& polygon) { return polygon.outer().empty(); }), mp.end());
}

template <typename BG_OPER>
struct bg_checked_operation {
	BG_OPER m_op;

	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r) const
	{
		(*this)(std::forward<A>(a), std::forward<B>(b), r, false, false);
	}

	// aIsValid or bIsValid: the caller has checked that operand, and cleaned it if need be, once for many elements;
	// a parameter operand was checked, and repaired and warned about, for every element of the other (GEO-A36)
	template <typename A, typename B>
	void operator ()(A&& a, B&& b, auto& r, bool aIsValid, bool bIsValid) const
	{
		if (!aIsValid)
			checkWindingOrders(a);
		if (!bIsValid)
			checkWindingOrders(b);

		if (aIsValid || boost::geometry::is_valid(a))
			if (bIsValid || boost::geometry::is_valid(b))
				m_op(std::forward<A>(a), std::forward<B>(b), r);
			else
			{
				auto bb = clean_bg_geometry(b);
				m_op(std::forward<A>(a), std::move(bb), r);
			}
		else
			if (bIsValid || boost::geometry::is_valid(b))
			{
				auto aa = clean_bg_geometry(a);
				m_op(std::move(aa), std::forward<B>(b), r);

			}
			else
			{
				auto aa = clean_bg_geometry(a);
				auto bb = clean_bg_geometry(b);
				m_op(std::move(aa), std::move(bb), r);
		}
		fixWindingOrders(r);
		if (!boost::geometry::is_valid(r))
		{
			r = clean_bg_geometry(r);
			fixWindingOrders(r);
		}
	}
};

using bg_intersection   = bg_checked_operation<bg_intersection_direct>;
using bg_union          = bg_checked_operation<bg_union_direct>;
using bg_difference     = bg_checked_operation<bg_difference_direct>;
using bg_sym_difference = bg_checked_operation<bg_sym_difference_direct>;

template<typename DmsPointType>
void dms_insert(bg_multi_polygon_t& lvalue, SA_ConstReference<DmsPointType> rvalue)
{
	bg_multi_polygon_t tmpMP, resMP;

	dms_assign(tmpMP, rvalue);
	bg_union operator_;
	operator_(lvalue, std::move(tmpMP), resMP);

	lvalue.swap(resMP);
}

// *****************************************************************************
//	geometry composition deprecation check
// *****************************************************************************

// Arc, polygon and multipoint attributes all share one DataItemClass (their value type is the common
// sequence-class), so feeding a geometry operator the wrong composition - e.g. geos_buffer_multi_polygon
// on arc geometry - is not caught by argument-type dispatch and instead fails deep inside the geometry
// code (issue #1038). Warn so users configure the matching composition explicitly (points2sequence for
// arc, points2polygon for poly, points2multi_point for multipoint - multipoint is an expected input of
// the buffer operators, see BoostGeometryImpl.h); an error from the major version
// DMS_DEPRECATION_ERROR_MAJOR (RtcVersionNumbers.h) on, see the version switch.
inline void CheckGeometryArgComposition(const AbstrOperGroup* gr, const AbstrDataItem* argA, ValueComposition expectedVC)
{
	ValueComposition givenVC = argA->GetValueComposition();
	if (givenVC == expectedVC)
		return;
	if (!IsAcceptableValuesComposition(givenVC) || !IsAcceptableValuesComposition(expectedVC))
		return; // only nudge between arc/poly/multipoint, never Single

	auto argName = argA->GetFullName();
#if DMS_VERSION_MAJOR >= DMS_DEPRECATION_ERROR_MAJOR
	throwDmsErrF(
		  "{}: the geometry argument{}{} has ValueComposition '{}' but {} is meant for '{}' geometry."
		  " Configure the argument with the matching composition:"
		  " points2sequence for arc, points2polygon for poly, points2multi_point for multipoint."
		, gr->GetNameStr()
		, argName.empty() ? "" : " "
		, argName.c_str()
		, GetValueCompositionID(givenVC)
		, gr->GetNameStr()
		, GetValueCompositionID(expectedVC)
	);
#else
	reportF(SeverityTypeID::ST_Warning
		, "{}: Deprecated: the geometry argument{}{} has ValueComposition '{}' but {} is meant for '{}' geometry.\n"
		  "Configure the argument with the matching composition "
		  "(points2sequence for arc, points2polygon for poly and points2multi_point for multipoint). "
		  "This will become an error in GeoDms {}."
		, gr->GetNameStr()
		, argName.empty() ? "" : " "
		, argName.c_str()
		, GetValueCompositionID(givenVC)
		, gr->GetNameStr()
		, GetValueCompositionID(expectedVC)
		, DMS_DEPRECATION_ERROR_MAJOR
	);
#endif
}


#endif //!defined(MG_GEO_BOOST_GEOMETRY_H)
