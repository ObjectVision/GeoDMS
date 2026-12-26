// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "geom/DynamicPoint.h"
#include "vt/CheckedCalc.h"
#include "vt/Conversions.h"
#include "mci/CompositeCast.h"
#include "ptr/OwningPtrSizedArray.h"
#include "ptr/Resource.h"
#include "set/rangefuncs.h"
#include "LockLevels.h"

#include "DataArray.h"
#include "DataItemClass.h"
#include "LispTreeType.h"
#include "TiledRangeData.h"
#include "TileChannel.h"
#include "TreeItemClass.h"
#include "Unit.h"
#include "UnitClass.h"
#include "ValueFiller.h"

#include "CastedUnaryAttrOper.h"
#include "OperAttrUni.h"
#include "Prototypes.h"
#include "UnitCreators.h"

#include "Metric.h"
#include "Projection.h"
#include "dbg/SeverityType.h"

#include <cmath>
#include <numeric>

// *****************************************************************************
//								Sequence2Point Functors
// *****************************************************************************

template <typename P>
struct Sequence2PointFunc: unary_func<P, typename sequence_traits<P>::container_type>
{
	static ConstUnitRef unit_creator(const AbstrOperGroup* gr, const ArgSeqType& args) { return arg1_values_unit(args); }
};

template <typename P>
struct LowerBoundFunc : Sequence2PointFunc<P>
{
	P operator ()(typename LowerBoundFunc::arg1_cref t) const
	{ 
		return LowerBoundFromSequence(begin_ptr(t), end_ptr(t) );
	}
};

template <typename P>
struct UpperBoundFunc : Sequence2PointFunc<P>
{
	P operator ()(typename UpperBoundFunc::arg1_cref t) const
	{ 
		return UpperBoundFromSequence(begin_ptr(t), end_ptr(t) );
	}
};

template <class P>
struct CenterBoundFunc : Sequence2PointFunc<P>
{
	typename CenterBoundFunc::res_type operator() (typename CenterBoundFunc::arg1_cref arg1) const
	{
		return Convert<typename CenterBoundFunc::res_type>( Center(RangeFromSequence(begin_ptr(arg1), end_ptr(arg1) ) ) );
	}
};

template <typename P>
struct FirstFunc : Sequence2PointFunc<P>
{
	P operator ()(typename FirstFunc::arg1_cref t) const
	{ 
		return t.size()
			? t.front()
			: UNDEFINED_VALUE(P);
	}
};
template <typename P>
struct LastFunc : Sequence2PointFunc<P>
{
	P operator ()(typename LastFunc::arg1_cref t) const
	{ 
		return t.size()
			? t.back()
			: UNDEFINED_VALUE(P);
	}
};

#include "CentroidOrMid.h"

template <class P>
struct CentroidFunc : Sequence2PointFunc<P>
{
	using typename Sequence2PointFunc<P>::res_type;
	res_type operator() (typename CentroidFunc::arg1_cref arg1) const
	{
		if (arg1.size() <= 2)
			return UNDEFINED_VALUE(res_type);
		return Convert<res_type>( Centroid<Float64>(arg1) );
	}
};

template <class P>
struct CentroidOrMidFunc : Sequence2PointFunc<P>
{
	mutable ScanPointCalcResource<Float64> m_CalcResource;
	typename CentroidOrMidFunc::res_type operator() (typename CentroidOrMidFunc::arg1_cref arg1) const
	{
		if (arg1.size() <= 2)
			return UNDEFINED_VALUE(typename CentroidOrMidFunc::res_type);
		return Convert<typename CentroidOrMidFunc::res_type>( CentroidOrMid<Float64, P>(arg1, m_CalcResource) );
	}
};

template <class P>
struct MidFunc : Sequence2PointFunc<P>
{
	mutable ScanPointCalcResource<Float64> m_CalcResource;
	typename MidFunc::res_type operator() (typename MidFunc::arg1_cref arg1) const
	{
		if (arg1.size() <= 2)
			return UNDEFINED_VALUE(typename MidFunc::res_type);
		return Convert<typename MidFunc::res_type>( Mid<Float64>(begin_ptr(arg1), end_ptr(arg1), m_CalcResource) );
	}
};

// *****************************************************************************
//								Sequence2Scalar Functors
// *****************************************************************************

template <class P>
struct Sequence2ScalarFunc:	unary_func<scalar_of_t<P>, typename sequence_traits<P>::container_type>
{};

// *****************************************************************************
//									ArcLength Operator
// *****************************************************************************

template <class P>
struct ArcLengthFunc : Sequence2ScalarFunc<P>
{
	static constexpr UInt32 c_NrDims = 1; // length is one-dimensional

	Float64 m_Factor = 1.0; // unit-conversion factor, see issue #1119
	ArcLengthFunc() = default;
	explicit ArcLengthFunc(Float64 factor) : m_Factor(factor) {}

	auto operator() (typename ArcLengthFunc::arg1_cref arg1) const -> typename ArcLengthFunc::res_type
	{
		Float64 v = ArcLength<Float64>(arg1);
		return Convert<typename ArcLengthFunc::res_type>( IsDefined(v) ? v * m_Factor : v );
	}
};

template <class P>
struct MlsLengthFunc : Sequence2ScalarFunc<P>
{
	static constexpr UInt32 c_NrDims = 1; // length is one-dimensional

	Float64 m_Factor = 1.0; // unit-conversion factor, see issue #1119
	MlsLengthFunc() = default;
	explicit MlsLengthFunc(Float64 factor) : m_Factor(factor) {}

	auto operator() (typename MlsLengthFunc::arg1_cref arg1) const -> typename MlsLengthFunc::res_type
	{
		Float64 v = MlsLength<Float64>(arg1);
		return Convert<typename MlsLengthFunc::res_type>( IsDefined(v) ? v * m_Factor : v );
	}
};

// *****************************************************************************
//									ElementCount Operator
// *****************************************************************************

template <class T>
struct ElementCountFunc : unary_func<UInt32, typename sequence_traits<T>::container_type>
{
	static ConstUnitRef unit_creator(const AbstrOperGroup* gr, const ArgSeqType& args) { return default_unit_creator<UInt32>(); }

	auto operator() (typename ElementCountFunc::arg1_cref arg1) const -> typename ElementCountFunc::res_type
	{
		return typename ElementCountFunc::res_type(arg1.size());
	}
};

// *****************************************************************************
//									Area Operator
// *****************************************************************************

#include "geom/Area.h"

template <class P>
struct AreaFunc : Sequence2ScalarFunc<P>
{
	static constexpr UInt32 c_NrDims = 2; // area is two-dimensional

	Float64 m_Factor = 1.0; // unit-conversion factor, see issue #1119
	AreaFunc() = default;
	explicit AreaFunc(Float64 factor) : m_Factor(factor) {}

	typename AreaFunc::res_type operator() (typename AreaFunc::arg1_cref arg1) const
	{
		Float64 v = Area<Float64>(arg1);
		return Convert<typename AreaFunc::res_type>( IsDefined(v) ? v * m_Factor : v );
	}
};

// *****************************************************************************
//   area / arc_length / mls_length unit conversion (issue #1119)
//
// Historically the second argument of area()/arc_length() only relabeled the
// result; it did not convert. These helpers + operator derive the source unit
// from the geometry's coordinate (values) unit and convert the computed measure
// to the requested target unit, validating dimensional compatibility.
// *****************************************************************************

// Derives, for a measure of dimensionality nrDims (1 = length, 2 = area):
//   outL = the linear SI metric of the coordinate unit (may be null/empty)
//   outJ = the projection Jacobian (1 for metric-based units; |fx*fy| for area /
//          |fx| for length when the coordinate unit carries an affine projection)
// Returns false when the coordinate unit is dimensionless (no metric, no projection),
// in which case there is no information to convert and callers keep legacy behavior.
inline bool GeoMeasure_GetCoordMetric(const AbstrOperGroup* gr, const AbstrUnit* coordUnit, UInt32 nrDims,
	const UnitMetric*& outL, Float64& outJ)
{
	outJ = 1.0;
	outL = nullptr;

	// Use the Curr* accessors: GetMetric()/GetProjection() read GetReferredItem(), which is
	// null until metainfo is resolved for expression-defined units (e.g. BaseUnit('m', dpoint)).
	const UnitMetric* m = coordUnit->GetCurrMetric();
	if (!IsEmpty(m))
	{
		// A coordinate unit's metric is now always a real dimension, so it can be used
		// directly. This is where issue #1119's special case used to live: a CRS-tagged unit
		// encoded its spatial reference IN the metric, as a single base unit whose symbol
		// joined the CRS and the background layer with a 0xFF byte, and squaring that
		// identity tag produced the "(EPSG:28992<0xFF>wmts_layer)^2 is not compatible with
		// m2" failure that took t060 down. The sniff that skipped such metrics is deleted
		// with the packing: a projected CRS now carries {m:1} and area(geom, m2) simply
		// matches at factor 1. See doc/development/crs-metric-decoupling.md.
		outL = m;
		return true;
	}

	const UnitProjection* p = coordUnit->GetCurrProjection();
	if (p)
	{
		auto tr = UnitProjection::GetCompositeTransform(p);
		DPoint f = tr.Factor();
		if (nrDims == 2)
			outJ = std::abs(f.X() * f.Y());
		else
		{
			if (f.X() != f.Y())
				gr->throwOperErrorF("the coordinate unit has an anisotropic projection (X-scale {:g} != Y-scale {:g}); arc_length cannot be expressed as a single scalar unit"
					, f.X(), f.Y());
			outJ = std::abs(f.X());
		}
		const AbstrUnit* base = p->GetCompositeBase();
		if (base)
			outL = base->GetCurrMetric();
		return true;
	}
	return false;
}

// CALC-SAFE: the pure numeric factor by which the raw (coordinate-space) measure must be
// multiplied to express it in targetUnit. Reads only unit *metrics* (no TreeItem stored
// properties such as names/labels), so it is legal off the meta thread, unlike
// GeoMeasure_ValidateAndWarn below. Compatibility is validated at meta time.
inline Float64 GeoMeasure_PureFactor(const AbstrOperGroup* gr,
	const AbstrUnit* coordUnit, const AbstrUnit* targetUnit, UInt32 nrDims)
{
	const UnitMetric* L = nullptr;
	Float64 J = 1.0;
	if (!GeoMeasure_GetCoordMetric(gr, coordUnit, nrDims, L, J))
		return 1.0; // dimensionless coordinates: nothing to convert (legacy behavior)

	const UnitMetric* tgt = targetUnit->GetCurrMetric();
	if (IsEmpty(tgt))
		return 1.0; // dimensionless target, e.g. area(geom, float32): a plain-type cast, not a conversion

	Float64 naturalFactor = L ? std::pow(L->m_Factor, double(nrDims)) : 1.0;
	return J * naturalFactor / tgt->m_Factor;
}

// META-PHASE ONLY: validates dimensional compatibility (throws on mismatch) and emits the
// warn-then-convert message (issue #1119). Must run on the meta thread because it reads
// stored properties (GetMetricStr / GetName), which assert IsMetaThread() otherwise.
inline void GeoMeasure_ValidateAndWarn(const AbstrOperGroup* gr,
	const AbstrUnit* coordUnit, const AbstrUnit* targetUnit, UInt32 nrDims)
{
	const UnitMetric* L = nullptr;
	Float64 J = 1.0;
	if (!GeoMeasure_GetCoordMetric(gr, coordUnit, nrDims, L, J))
		return; // dimensionless coordinates: keep legacy behavior, nothing to validate

	const UnitMetric* tgt = targetUnit->GetCurrMetric();
	if (IsEmpty(tgt))
		return; // dimensionless target (plain-type cast, e.g. float32): no conversion to validate or warn about

	// Natural measure: base-units = each coordinate base-unit power * nrDims, factor = L.factor^nrDims.
	// Work on a plain base-unit map, NOT a UnitMetric object: UnitMetric is a SharedBase with
	// intrusive refcounting (freed via its own Release()), so owning one via unique_ptr/stack
	// corrupts the heap.
	UnitMetric::BaseUnitsMapType natBaseUnits;
	Float64 natFactor = 1.0;
	if (L)
	{
		natFactor = std::pow(L->m_Factor, double(nrDims));
		natBaseUnits = L->m_BaseUnits;
		for (auto& bu : natBaseUnits)
			bu.second = Int32(bu.second * nrDims);
	}

	// Validate dimensional compatibility: base-unit maps must match.
	//
	// #1119's original failure -- a coordinate unit whose "metric" was really a CRS identity
	// tag, so that squaring it produced "(EPSG:28992<0xFF>wmts_layer)^2 is not compatible
	// with m2" -- no longer exists: a PROJECTED coordinate reference system now carries a
	// real {m:1} metric, so natBaseUnits is {m:2} and matches m2 at factor 1, with no
	// diagnostic at all. That is the correct semantics and it is value-neutral for
	// metre-based systems.
	//
	// What remains is the genuinely undetermined case: a coordinate unit with NO linear
	// metric. In practice that is a GEOGRAPHIC crs (EPSG:4326 and friends), whose units are
	// degrees -- an area in m2 is simply not derivable from degrees without a geodesic
	// computation. Rather than hard-failing configurations that have always relied on the
	// pre-#1119 label-only behaviour (2BURP, 2UP, tst/Unit/CRS), keep accepting the second
	// argument as a label and warn, naming the real problem.
	// See doc/development/crs-metric-decoupling.md.
	if (!(natBaseUnits == tgt->m_BaseUnits))
	{
		// L is null/empty exactly when the coordinate unit -- or, for a projection-bearing
		// one, its composite base -- carries no linear metric.
		bool hasLinearMetric = (L && !IsEmpty(L));
		if (!hasLinearMetric)
			reportF(SeverityTypeID::ST_Warning
				, "{}: the coordinate unit has no linear metric, so a result in {} cannot be derived from it "
				  "(a geographic coordinate reference system measures in degrees; reproject to a projected "
				  "system, or compute a geodesic measure). The second argument is accepted as a label only."
				, gr->GetNameID()
				, targetUnit->GetCurrMetricStr(FormattingFlags::ThousandSeparator).c_str());
		else
			reportF(SeverityTypeID::ST_Warning
				, "{}: the requested result unit {} is not compatible with the coordinate metric ({})^{}; "
				  "the second argument is accepted as a label only (deprecated, issue #1119)."
				, gr->GetNameID()
				, targetUnit->GetCurrMetricStr(FormattingFlags::ThousandSeparator).c_str()
				, L->AsString(FormattingFlags::ThousandSeparator).c_str()
				, nrDims);
		return; // label-only: no conversion factor applied
	}

	Float64 factor = J * natFactor / tgt->m_Factor;
	if (factor != 1.0)
		reportF(SeverityTypeID::ST_Warning
			, "{}: the result is now converted to {} (factor {:g}); the second argument previously acted as a label only (issue #1119)"
			, gr->GetNameID()
			, targetUnit->GetMetricStr(FormattingFlags::ThousandSeparator).c_str()
			, factor);
}

// CALC-SAFE: the value-scaling factor for the auto-derived (single-argument) form. For a
// metric-based coordinate unit this is 1 (the raw measure is already in the derived unit's
// terms); for a projected coordinate unit it is the projection Jacobian.
inline Float64 GeoMeasure_AutoFactor(const AbstrOperGroup* gr, const AbstrUnit* coordUnit, UInt32 nrDims)
{
	const UnitMetric* L = nullptr;
	Float64 J = 1.0;
	GeoMeasure_GetCoordMetric(gr, coordUnit, nrDims, L, J);
	return J;
}

// META-PHASE: builds the result values unit for the auto-derived form: a scalar Unit<...> whose
// metric is the coordinate unit's linear metric raised to nrDims (e.g. m -> m^2 for area).
// Falls back to the default (dimensionless) unit when the coordinate unit has no metric.
inline ConstUnitRef GeoMeasure_DeriveResultUnit(const UnitClass* resUnitClass,
	const AbstrOperGroup* gr, const AbstrUnit* coordUnit, UInt32 nrDims)
{
	const UnitMetric* L = nullptr;
	Float64 J = 1.0;
	if (!GeoMeasure_GetCoordMetric(gr, coordUnit, nrDims, L, J) || IsEmpty(L))
		return make_shared_tree(resUnitClass->CreateDefault(), existing_obj{});

	// D = L^nrDims (mirror UnitSqrtOperator's make_unique idiom; UnitMetric is not copy-assignable).
	auto metric = std::make_unique<UnitMetric>(*L);
	metric->m_Factor = std::pow(L->m_Factor, double(nrDims));
	for (auto& bu : metric->m_BaseUnits)
		bu.second = Int32(bu.second * nrDims);

	auto tmp = resUnitClass->CreateTmpUnit(nullptr);
	tmp->SetMetric(metric.release());
	return tmp;
}

// Shared calc-phase tile loop: writes factor * raw-measure(geometry) into the result.
template <typename TUniOper>
void GeoMeasure_ComputeTiles(AbstrDataItem* res, const AbstrDataItem* argDataA, Float64 factor)
{
	using Arg1Values      = typename TUniOper::arg1_type;
	using Arg1Type        = DataArray<Arg1Values>;
	using ResultValueType = typename TUniOper::res_type;
	using ResultType      = DataArray<ResultValueType>;

	DataReadLock  arg1Lock(argDataA);
	DataWriteLock resLock(res, dms_rw_mode::write_only_all);

	const Arg1Type* arg1   = const_array_cast<Arg1Values>(argDataA);
	ResultType*     result = mutable_array_cast<ResultValueType>(resLock.get());

	tile_id nrTiles = argDataA->GetAbstrDomainUnit()->GetNrTiles();
	parallel_tileloop(nrTiles, [arg1, result, factor, res](tile_id t)->void
		{
			try {
				auto arg1Data = arg1->GetTile(t);
				auto resData  = result->GetWritableTile(t);
				TUniOper oper(factor);
				std::transform(arg1Data.begin(), arg1Data.end(), resData.begin(), oper);
			}
			catch (const DmsException& x)
			{
				res->Fail(x.GetAsText(), FailType::Data);
			}
		}
	);
	resLock.Commit();
}

// Binary form: area(geometry, targetUnit) -- converts to the requested unit, validating it.
template <typename TUniOper>
class MeasureConvertOperator : public BinaryOperator
{
	using Arg1Values      = typename TUniOper::arg1_type;
	using Arg1Type        = DataArray<Arg1Values>;
	using ResultValueType = typename TUniOper::res_type;
	using ResultType      = DataArray<ResultValueType>;
	using ValuesUnitType  = Unit<field_of_t<ResultValueType>>;

public:
	MeasureConvertOperator(AbstrOperGroup* gr)
		:	BinaryOperator(gr
			,	ResultType::GetStaticClass()
			,	Arg1Type::GetStaticClass()
			,	ValuesUnitType::GetStaticClass()
			)
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 2);

		const AbstrDataItem* argDataA = AsDataItem(args[0]); assert(argDataA);
		const AbstrUnit*     argUnitA = AsUnit(args[1]);      assert(argUnitA);

		if (!resultHolder)
		{
			// Meta phase (meta thread): validate dimensional compatibility and warn-then-convert.
			GeoMeasure_ValidateAndWarn(GetGroup(), argDataA->GetAbstrValuesUnit(), argUnitA, TUniOper::c_NrDims);
			resultHolder = CreateCacheDataItem(argDataA->GetAbstrDomainUnit(), argUnitA, composition_of<ResultValueType>::value);
		}

		if (mustCalc)
		{
			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			MG_PRECONDITION(res);

			// Calc phase (may be a worker thread): pure numeric factor only, no stored-property reads.
			Float64 factor = GeoMeasure_PureFactor(GetGroup(), argDataA->GetAbstrValuesUnit(), argUnitA, TUniOper::c_NrDims);
			GeoMeasure_ComputeTiles<TUniOper>(res, argDataA, factor);
		}
		return true;
	}
};

// Unary form: area(geometry) -- auto-derives the result unit from the coordinate system (issue #1119).
template <typename TUniOper>
class MeasureAutoOperator : public UnaryOperator
{
	using Arg1Values      = typename TUniOper::arg1_type;
	using Arg1Type        = DataArray<Arg1Values>;
	using ResultValueType = typename TUniOper::res_type;
	using ResultType      = DataArray<ResultValueType>;
	using ValuesUnitType  = Unit<field_of_t<ResultValueType>>;

public:
	MeasureAutoOperator(AbstrOperGroup* gr)
		:	UnaryOperator(gr, ResultType::GetStaticClass(), Arg1Type::GetStaticClass())
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 1);

		const AbstrDataItem* argDataA  = AsDataItem(args[0]); assert(argDataA);
		const AbstrUnit*     coordUnit = argDataA->GetAbstrValuesUnit();

		if (!resultHolder)
		{
			// Meta phase: derive the result values unit (coordinate metric ^ nrDims).
			ConstUnitRef resUnit = GeoMeasure_DeriveResultUnit(ValuesUnitType::GetStaticClass(), GetGroup(), coordUnit, TUniOper::c_NrDims);
			resultHolder = CreateCacheDataItem(argDataA->GetAbstrDomainUnit(), resUnit.get(), composition_of<ResultValueType>::value);
			// The derived unit is a parentless tmp unit and a data item stores its values unit only
			// weakly (AbstrDataItem::m_ValuesUnit), so the kind-1 result must own it -- as every other
			// unit-creating operator does. Without this it died with resUnit at the end of this scope
			// and GetAbstrValuesUnit() started handing out nullptr: issue #1237, a crash on any
			// coordinate unit that HAS a metric (the no-metric branch returns the unit class's
			// statically owned default and was never affected).
			resultHolder.KeepAlive(resUnit);
		}

		if (mustCalc)
		{
			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			MG_PRECONDITION(res);

			Float64 factor = GeoMeasure_AutoFactor(GetGroup(), coordUnit, TUniOper::c_NrDims);
			GeoMeasure_ComputeTiles<TUniOper>(res, argDataA, factor);
		}
		return true;
	}
};

// *****************************************************************************
//									Points2SequenceOperator
// *****************************************************************************

template<typename PolygonIndex>
class AbstrPoints2SequenceOperator : public VariadicOperator
{
public:
	using OrdinalType = UInt32;

	typedef DataArray<PolygonIndex> Arg2Type;
	typedef DataArray<OrdinalType>  Arg3Type;

	static const bool hasSeqDomainArg   = !std::is_same_v<PolygonIndex, Void>;
	bool              m_HasSeqOrd       : 1;
	ValueComposition  m_VC              : ValueComposition_BitCount;


	AbstrPoints2SequenceOperator(AbstrOperGroup* gr, const Class* resultType, const Class* arg1Type, bool hasSeqOrd, ValueComposition vc)
		:	VariadicOperator(gr, resultType, 1 + (hasSeqDomainArg ? 1 : 0) + (hasSeqOrd ? 1 : 0) )
		,	m_HasSeqOrd(hasSeqOrd)
		,	m_VC(vc)
	{
		ClassCPtr* argClasses = m_ArgClasses.get();
		*argClasses++ = arg1Type;
		if constexpr (hasSeqDomainArg)
			*argClasses++ = Arg2Type::GetStaticClass();
		if (hasSeqOrd)
			*argClasses++ = Arg3Type::GetStaticClass();
		dms_assert(argClasses == m_ArgClassesEnd);
	}

	// points2sequence DISTRIBUTES its point rows over sequences: every row of argument 1 becomes
	// exactly one point of exactly one output sequence, so the element array is precisely
	//     nrPointRows x sizeof(point)
	// and the index array is one IndexRange<SizeT> per output sequence. Both are exact, where the
	// generic estimate has to guess a length -- EstimateDataBytes charges ASSUMED_SEQ_LENGTH = 32
	// points per sequence for any sequence-valued result.
	//
	// That guess is what poisoned a whole chain on t405 (§8.1.16): GTFS link geometries are built as
	//     GenLines := union_unit(Links, Links)          // exactly 2 rows per link
	//     geometry (arc) := points2sequence(GenLines/Points, GenLines/Seq, GenLines/Ord)
	// i.e. exactly TWO points per arc, so 32 over-states the leaf 16x, and two levels of union_data
	// carried that up to a 7.15 G prediction for a result of roughly 1 G.
	//
	// Conditions this relies on, and why they hold here: each point row is placed in one sequence
	// (the seq argument is a relation into the result domain), and rows are neither duplicated nor
	// dropped. Where a seq value is null the row is dropped, so this is an UPPER bound rather than
	// an identity -- which is the right side to err on for an admission charge.
	auto EstimatePerformance(TreeItemDualRef& resultHolder, const ArgRefs& args) const -> PerformanceEstimationData override
	{
		auto result = VariadicOperator::EstimatePerformance(resultHolder, args);

		if (!args.empty())
			if (auto pointsItem = GetItem(args[0]); pointsItem && IsDataItem(pointsItem))
			{
				auto pointsAdi = AsDataItem(pointsItem);
				if (auto pointsDomain = pointsAdi->GetAbstrDomainUnit())
					try {
						auto nrPointRows = pointsDomain->EstimateCount().expected;
						// One point per input row, at the point type's own width; plus the per-sequence
						// index entry, which is what a sequence_array carries beside its element array.
						auto elemBytes = EstimateDataBytes(pointsAdi, nrPointRows);
						auto indexBytes = result.resultingNrElements * sizeof(IndexRange<SizeT>);

						result.resultingMemory = elemBytes + indexBytes;
						if (result.regime == materialization::eager || result.regime == materialization::deferred)
							result.residentMemory = result.resultingMemory;
						if (result.nrChores)
							result.choreMemory = result.resultingMemory / result.nrChores;

						// Publish the width, so every consumer of this geometry inherits it. This is the
						// root of the chain: without it, the union_data levels above re-guess
						// ASSUMED_SEQ_LENGTH for each argument and the 8.25x over-charge comes back.
						if (result.resultingNrElements)
							if (auto resultItem = resultHolder.GetCurrUlt(); resultItem && IsDataItem(resultItem))
								AsDataItem(resultItem)->SetEstimatedBytesPerElement(
									result.resultingMemory / result.resultingNrElements);
					}
					catch (...) {} // uncountable points domain: keep the generic estimate
			}
		return result;
	}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == SizeT(m_ArgClassesEnd - m_ArgClassesBegin));

		const AbstrDataItem* arg1A = AsDataItem(args[0]); UInt32 argCount = 0;
		dms_assert(arg1A);

		const AbstrDataItem* arg2A = nullptr; if (hasSeqDomainArg) arg2A = AsDataItem(args[++argCount]);
		const AbstrDataItem* arg3A = nullptr; if (m_HasSeqOrd    ) arg3A = AsDataItem(args[++argCount]);

		const AbstrUnit* pointEntity = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* valuesUnit  = arg1A->GetAbstrValuesUnit();
		const AbstrUnit* polyEntity  = arg2A ? arg2A->GetAbstrValuesUnit() : Unit<Void>::GetStaticClass()->CreateDefault();

		if (!resultHolder)
		{
			dms_assert(!mustCalc);
			if (arg2A) pointEntity->UnifyDomain(arg2A->GetAbstrDomainUnit(), "e1", "e2", UM_Throw);
			if (arg3A) pointEntity->UnifyDomain(arg3A->GetAbstrDomainUnit(), "e1", "e3", UM_Throw);
			resultHolder = CreateCacheDataItem(polyEntity, valuesUnit, m_VC);
		}
		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			DataReadLock arg3Lock(arg3A);

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res);

			this->Calculate(resLock.get(), arg1A, arg2A, arg3A);
			resLock.Commit();
		}
		return true;
	}

	virtual void Calculate(AbstrDataObject* res, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A, const AbstrDataItem* arg3A) const =0;
};

template <typename ArgType>
struct get_locked_cseq_t { using type = typename ArgType::locked_cseq_t; };

template <class T, typename PolygonIndex>
class Points2SequenceOperator : public AbstrPoints2SequenceOperator<PolygonIndex>
{
	using PointType = T;
	using PolygonType = sequence_traits<PointType>::container_type;
	typedef Unit<PointType>            PointUnitType;
	typedef DataArray<PolygonType>     ResultType;	
	typedef DataArray<PointType>       Arg1Type;

	using typename AbstrPoints2SequenceOperator<PolygonIndex>::Arg2Type;
	using typename AbstrPoints2SequenceOperator<PolygonIndex>::Arg3Type;
	using typename AbstrPoints2SequenceOperator<PolygonIndex>::OrdinalType;

	using AbstrPoints2SequenceOperator<PolygonIndex>::hasSeqDomainArg;
public:
	Points2SequenceOperator(AbstrOperGroup* gr, bool hasSeqOrd, ValueComposition vc)
		: AbstrPoints2SequenceOperator<PolygonIndex>(gr, ResultType::GetStaticClass(), Arg1Type::GetStaticClass(), hasSeqOrd, vc)
	{}

	void Calculate(AbstrDataObject* res, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A, const AbstrDataItem* arg3A) const override
	{
		const Arg1Type* arg1 = const_array_cast<PointType>(arg1A); // point array
		const Arg2Type* arg2 = nullptr; if constexpr (hasSeqDomainArg) arg2 = const_array_cast<PolygonIndex>(arg2A); // polygon ordinal; nullptr indicates sequence set has void domain (thus, one sequence)
		const Arg3Type* arg3 = nullptr; if (arg3A) arg3 = const_array_cast<OrdinalType> (arg3A); // ordinal within polygon; nullptr indicates ascending order
		assert(arg1); 

		ResultType *result = mutable_array_cast<PolygonType>(res);
		assert(result);

		auto resData = result->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);

		using PolygonIndexOrUInt32 = std::conditional_t< hasSeqDomainArg, PolygonIndex, UInt32>;

		auto polyIndexRange = Range<PolygonIndexOrUInt32>(0, 1);
		if constexpr (hasSeqDomainArg)
			polyIndexRange = arg2->GetValueRangeData()->GetRange();

		PolygonIndexOrUInt32 nrPolys = Cardinality(polyIndexRange);
		tile_id tn = arg1A->GetAbstrDomainUnit()->GetNrTiles();
		std::vector<bool> hasPoly(tn);

		typename std::conditional_t < hasSeqDomainArg, get_locked_cseq_t<Arg2Type>, std::type_identity<Void>>::type arg2Data;
		std::vector<OrdinalType> nrPointsPerSeq (nrPolys, 0);

		// === first count the nrPointsPerSeq
		for (tile_id ta=0; ta!=tn; ++ta)
		{
			bool thisTileHasPoly = false;
			if constexpr (hasSeqDomainArg)
			{
				arg2Data = arg2->GetLockedDataRead(ta);

				auto i2 = arg2Data.begin(), e2 = arg2Data.end();
				for(; i2 != e2; ++i2)
				{
					SizeT polyNr = *i2;
					polyNr -= polyIndexRange.first;
					if (polyNr < nrPolys)
					{
						++nrPointsPerSeq[polyNr];
						thisTileHasPoly = true;
					}
				}
			}
			else
			{
				thisTileHasPoly = true;
				nrPointsPerSeq[0] += arg1A->GetAbstrDomainUnit()->GetTileSize(ta);
			}

			hasPoly[ta] = thisTileHasPoly; // flag each input-tile on incidence with the current sequence range.
		}
		MG_DEBUGCODE( size_t cumulSize = 0; )
		dbg_assert(cumulSize == resData.get_sa().actual_data_size());

		SizeT nrPoints = std::accumulate(nrPointsPerSeq.begin(), nrPointsPerSeq.end(), SizeT(0));
		resData.get_sa().data_reserve(nrPoints MG_DEBUG_ALLOCATOR_SRC("Points2SequenceOperator"));

		// ==== then resize each resulting polygon according to the nr of seen points.
		for (PolygonIndexOrUInt32 i=0; i!=nrPolys; ++i)
		{
			SizeT polySize = nrPointsPerSeq[i];
			resData[i].resize_uninitialized(polySize MG_DEBUG_ALLOCATOR_SRC("Points2SequenceOperator.resData"));
			dbg_assert((cumulSize += polySize) == resData.get_sa().actual_data_size());
		}
		dbg_assert(cumulSize == nrPoints);


		assert(resData.get_sa().actual_data_size() == nrPoints); // follows from previous asserts
		auto br = resData.begin();

		// ==== then proces all input-tiles again and collect to the resulting polygon tile
		OwningPtrSizedArray<SizeT> currOrdinals;
		if (!arg3)
			currOrdinals = OwningPtrSizedArray<SizeT>(nrPolys, value_construct MG_DEBUG_ALLOCATOR_SRC("Points2SequenceOperator.Ordinals"));

		// With given ordinals, a sequence of n points must receive each of 0..n-1 once. A duplicate
		// left another slot unwritten, and the sequences were sized with resize_uninitialized, so the
		// result silently held an uninitialised point. With n points and no duplicate among n slots,
		// no slot can stay empty either.
		std::vector<SizeT> seqOffsets;
		std::vector<bool>  isWritten;
		if (arg3)
		{
			seqOffsets.resize(nrPolys);
			std::exclusive_scan(nrPointsPerSeq.begin(), nrPointsPerSeq.end(), seqOffsets.begin(), SizeT(0));
			isWritten.resize(nrPoints);
		}

		for (tile_id ta=0; ta!=tn; ++ta) if (hasPoly[ta])
		{
			auto arg1Data = arg1->GetLockedDataRead(ta);
			typename Arg3Type::locked_cseq_t arg3Data;
			if constexpr (hasSeqDomainArg)
				arg2Data = arg2->GetLockedDataRead(ta); // continuity of tile lock if tn = 1
			if (arg3) 
				arg3Data = arg3->GetLockedDataRead(ta);

			auto b1 = arg1Data.begin();
			auto b3 = arg3Data.begin();
			SizeT polyNr = 0;
			for (SizeT i=0, n = arg1Data.size(); i!=n; ++i)
			{
				if constexpr (hasSeqDomainArg)
				{
					// relative to the first value of the sequence unit, as in the count above: with
					// range(uint32, 1, 11), say, the points were counted under v-1 but written to v
					polyNr = arg2Data[i];
					polyNr -= polyIndexRange.first;
				}
				if (polyNr < nrPolys)
				{
					UInt32 orderNr = (arg3) ? b3[i] : currOrdinals[polyNr]++;

					if (orderNr >= nrPointsPerSeq[polyNr])
						this->GetGroup()->throwOperErrorF("unexpected orderNr {} for sequence {} which has {} elements", orderNr, polyNr, nrPointsPerSeq[polyNr]);
					if (arg3)
					{
						auto slot = isWritten[seqOffsets[polyNr] + orderNr];
						if (slot)
							this->GetGroup()->throwOperErrorF("orderNr {} occurs more than once in sequence {}", orderNr, polyNr);
						slot = true;
					}
					typename ResultType::reference polygon = *(br + polyNr);
					polygon[orderNr] = b1[i];
				}
			}
		}
	}
};

// *****************************************************************************
//									Arcs2SegmentsOperator
// *****************************************************************************

static TokenID s_Point = token::point;
static StaticLateTokenID s_NextPoint("NextPoint");

namespace {
	enum TableCreateFlags
	{
		DoCloseLast           = 0x0001
	,	DoCreateNextPoint     = 0x0002
	,	DoCreateNrOrgEntity   = 0x0004
	,	DoCreateOrdinal       = 0x0008
	,	DoCreateDistFromStart = 0x0010
	,	DoIncludeEndPoints    = 0x0020
	,   CreateUInt64Domain    = 0x0040
	};

	const UnitClass* ResultDomainClass(TableCreateFlags tcf)
	{
		auto resultUnitClass = Unit<UInt32>::GetStaticClass();
		if (tcf & CreateUInt64Domain)
			resultUnitClass = Unit<UInt64>::GetStaticClass();
		return resultUnitClass;
	}

	SharedMutableUnit CreateResultDomain(TreeItem* resultHolder, TableCreateFlags tcf)
	{
		auto resultUnitClass = ResultDomainClass(tcf);

		auto resDomain = resultUnitClass->CreateResultUnit(resultHolder);
		assert(resDomain);
		resDomain->SetTSF(TSF_Categorical);
		return resDomain;
	}
}	//	end of anonimous namespace

struct AbstrArcs2SegmentsOperator : public UnaryOperator
{
//	typedef Unit<UInt32> ResultUnitType;
	AbstrArcs2SegmentsOperator(AbstrOperGroup* gr, TableCreateFlags createFlags, const Class* arg1Class)
		:	UnaryOperator(gr, ResultDomainClass(createFlags), arg1Class)
		,	m_CreateFlags(createFlags)
	{
		dms_assert(createFlags & (DoCloseLast | DoCreateNextPoint));
		dms_assert(!(createFlags & DoCreateDistFromStart)); // NYI
	}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 1);

		auto arg1A = AsDataItem(args[0]);
		assert(arg1A);

		const AbstrUnit* polyEntity      = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* pointValuesUnit = arg1A->GetAbstrValuesUnit();

		auto resDomain_owner = CreateResultDomain(resultHolder.GetNew(), m_CreateFlags); AbstrUnit* resDomain = resDomain_owner.get();
		resultHolder = resDomain;

		AbstrDataItem 
			*resSub1 = CreateDataItem(resDomain, s_Point, resDomain, pointValuesUnit).get(), // owned by resDomain
			*resSub2 = nullptr,
			*resSub3 = nullptr,
			*resSub4 = nullptr;

		MG_PRECONDITION(resSub1);

		if (m_CreateFlags & DoCreateNextPoint)
		{
			resSub2 = CreateDataItem(resDomain, s_NextPoint, resDomain, pointValuesUnit).get(); // owned by resDomain
			MG_PRECONDITION(resSub2);
		}

		if (m_CreateFlags & DoCreateNrOrgEntity && polyEntity->GetUnitClass() != Unit<Void>::GetStaticClass() )
		{
			resSub3 = CreateDataItem(resDomain, token::sequence_rel, resDomain, polyEntity).get(); // owned by resDomain
			MG_PRECONDITION(resSub3);
			resSub3->SetTSF(TSF_Categorical);
		}

		if (m_CreateFlags & DoCreateOrdinal)
		{
			resSub4 = CreateDataItem(resDomain, token::ordinal, resDomain, Unit<UInt32>::GetStaticClass()->CreateDefault() ).get(); // owned by resDomain
			MG_PRECONDITION(resSub4);
		}
		
		if (mustCalc)
		{
			dms_assert(resultHolder->GetInterestCount()); // DEBUG

			DataReadLock arg1Lock(arg1A);

			Calculate(resDomain, arg1A, resSub1, resSub2, resSub3, resSub4);
		}
		return true;
	}

	virtual void Calculate(AbstrUnit* resDomain
	,	const AbstrDataItem* arg1A
	,	AbstrDataItem* resSub1
	,	AbstrDataItem* resSub2 
	,	AbstrDataItem* resSub3
	,	AbstrDataItem* resSub4
	)	const = 0;

	TableCreateFlags m_CreateFlags;
};

template <typename T>
class Arcs2SegmentsOperator : public AbstrArcs2SegmentsOperator
{
	using PointType = T;
	using PolygonType = sequence_traits<PointType>::container_type;
	typedef Unit<PointType>           PointUnitType;

	typedef DataArray<PolygonType>    Arg1Type;
	typedef DataArray<PointType>      ResultSub1Type; // Point
	typedef DataArray<PointType>      ResultSub2Type; // NextPoint
	typedef AbstrDataItem             ResultSub3Type; // nrOrgEntity
	typedef DataArray<UInt32>         ResultSub4Type; // Position in Sequence

public:
	Arcs2SegmentsOperator(AbstrOperGroup* gr, int createFlags)
		:	AbstrArcs2SegmentsOperator(gr, TableCreateFlags(createFlags), Arg1Type::GetStaticClass() )
	{}

	void Calculate(AbstrUnit* resDomain
	,	const AbstrDataItem* arg1A
	,	AbstrDataItem* resSub1
	,	AbstrDataItem* resSub2 
	,	AbstrDataItem* resSub3
	,	AbstrDataItem* resSub4
	)	const override
	{
		const Arg1Type* arg1 = const_array_cast<PolygonType>(arg1A);
		dms_assert(arg1);

		SizeT nrPoints = 0;
		bool   bDoCloseLast = (m_CreateFlags & DoCloseLast);
		tile_id tn = arg1A->GetAbstrDomainUnit()->GetNrTiles();
		for (tile_id t=0; t!=tn; ++t)
		{
			auto arg1Data = arg1->GetLockedDataRead(t);

			// first, calc cardinality for resDomain
			for (auto i=arg1Data.begin(), e=arg1Data.end(); i !=e; ++i)
			{
				auto sz = i->size();
				if (sz && !bDoCloseLast)
					--sz;
				nrPoints += sz;
			}
		}

		resDomain->SetCount(nrPoints);
		tile_id trn = resDomain->GetNrTiles();

		SizeT nrSkippedPoints = bDoCloseLast ? 0 : 1;
		dms_assert(resSub1);
		{
			locked_tile_write_channel<PointType> resWriter(resSub1);
			for (tile_id t=0; t!=tn; ++t)
			{
				auto arg1Data = arg1->GetLockedDataRead(t);
				for (auto i=arg1Data.begin(), e=arg1Data.end(); i !=e; ++i)
				{
					SizeT iSize = i->size();
					if (iSize)
						resWriter.Write(i->begin(), iSize - nrSkippedPoints);
				}
			}
			dms_assert(resWriter.IsEndOfChannel());
			resWriter.Commit();
		}

		if (resSub2)
		{
			locked_tile_write_channel<PointType> resWriter(resSub2);
			for (tile_id t=0; t!=tn; ++t)
			{
				auto arg1Data = arg1->GetLockedDataRead(t);
				for (auto i=arg1Data.begin(), e=arg1Data.end(); i !=e; ++i)
				{
					SizeT iSize = i->size();
					if (iSize)
					{
						resWriter.Write(i->begin()+1, i->size()-1);
						if (bDoCloseLast)
							resWriter.Write(*(i->begin())); // close ring
					}
				}
			}
			dms_assert(resWriter.IsEndOfChannel());
			resWriter.Commit();
		}

		if (resSub3)
		{
			DataWriteLock resLock(resSub3);
			if (resLock->GetTiledRangeData()->GetNrTiles())
			{
				AbstrDataObject* resDataObj = resLock.get();

				tile_id tr = 0;
				auto resTileLock = resLock->GetWritableTileLock(tr, dms_rw_mode::write_only_all);
				SizeT ri = 0, re = resLock->GetTiledRangeData()->GetTileSize(tr);
				SizeT c = 0;

				for (tile_id t = 0; t != tn; ++t)
				{
					auto arg1Data = arg1->GetTile(t);
					for (auto i = arg1Data.begin(), e = arg1Data.end(); i != e; ++c, ++i)
					{
						SizeT iSize = i->size();
						if (iSize)
						{
							iSize -= nrSkippedPoints;
							while (iSize)
							{
								SizeT mSize = Min<SizeT>(iSize, re - ri);
								if (mSize)
									resLock->FillWithInt32Values(tile_loc(tr, ri), mSize, c);
								iSize -= mSize;
								if (iSize)
								{
									resTileLock = resLock->GetWritableTileLock(++tr, dms_rw_mode::write_only_all);
									ri = 0; re = resLock->GetTiledRangeData()->GetTileSize(tr);
								}
								else
									ri += mSize;
							}
						}
					}
				}
				dms_assert(tr + 1 == trn);
				dms_assert(resLock->GetTiledRangeData()->GetTileSize(tr) == ri);
			}
			resLock.Commit();
		}
		if (resSub4)
		{
			locked_tile_write_channel<UInt32> resWriter(resSub4);
			for (tile_id t=0; t!=tn; ++t)
			{
				auto arg1Data = arg1->GetTile(t);
				for (auto i=arg1Data.begin(), e=arg1Data.end(); i !=e; ++i)
				{
					SizeT iSize = i->size();
					if (iSize)
						resWriter.WriteCounter(iSize - nrSkippedPoints);
				}
			}
			dms_assert(resWriter.IsEndOfChannel());
			resWriter.Commit();
		}
	}
};

// *****************************************************************************
//									DynaPointOperator
// *****************************************************************************

struct AbstrDynaPointOperator : public TernaryOperator
{
	AbstrDynaPointOperator(AbstrOperGroup* gr, TableCreateFlags createFlags, const Class* pointDataClass, const Class* distDataClass)
		:	TernaryOperator(
				gr
			,	ResultDomainClass(createFlags)
			,	pointDataClass
			,	pointDataClass
			,	distDataClass
			)
		,	m_CreateFlags(createFlags)

	{
		dms_assert(!(createFlags & DoCreateDistFromStart)); // NYI
	}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 3);

		const AbstrDataItem* arg1A = debug_cast<const AbstrDataItem*>(args[0]);
		const AbstrDataItem* arg2A = debug_cast<const AbstrDataItem*>(args[1]);
		const AbstrDataItem* arg3A = debug_cast<const AbstrDataItem*>(args[2]);
		dms_assert(arg1A);
		dms_assert(arg2A);
		dms_assert(arg3A);

		const AbstrUnit* pointEntity     = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* pointValuesUnit = arg1A->GetAbstrValuesUnit();

		pointEntity->UnifyDomain(arg2A->GetAbstrDomainUnit(), "e1", "e2", UM_Throw);
		Unit<Void>::GetStaticClass()->CreateDefault()->UnifyDomain(arg3A->GetAbstrDomainUnit(), "Unit<Void>", "e3", UM_Throw);

		auto resDomain_owner = CreateResultDomain(resultHolder.GetNew(), m_CreateFlags); AbstrUnit* resDomain = resDomain_owner.get();
		resultHolder = resDomain;

		AbstrDataItem 
			*resSub1 = CreateDataItem(resDomain, s_Point, resDomain, pointValuesUnit).get(), // owned by resDomain
			*resSub2 = nullptr,
			*resSub3 = nullptr,
			*resSub4 = nullptr;

		MG_PRECONDITION(resSub1);

		if (m_CreateFlags & DoCreateNextPoint)
		{
			resSub2 = CreateDataItem(resDomain, s_NextPoint, resDomain, pointValuesUnit).get(); // owned by resDomain
			MG_PRECONDITION(resSub2);
		}

		if (m_CreateFlags & DoCreateNrOrgEntity && pointEntity->GetUnitClass() != Unit<Void>::GetStaticClass() )
		{
			resSub3 = CreateDataItem(resDomain, token::sequence_rel, resDomain, pointEntity).get(); // owned by resDomain
			resSub3->SetTSF(TSF_Categorical);
			MG_PRECONDITION(resSub3);
		}

		if (m_CreateFlags & DoCreateOrdinal)
		{
			resSub4 = CreateDataItem(resDomain, token::ordinal, resDomain, Unit<UInt32>::GetStaticClass()->CreateDefault() ).get(); // owned by resDomain
			resSub4->SetTSF(TSF_Categorical);
			MG_PRECONDITION(resSub4);

		}
		
		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			DataReadLock arg3Lock(arg3A);

			Calculate(resDomain
			,	arg1A, arg2A, arg3A
			,	resSub1, resSub2, resSub3, resSub4
			);
		}
		return true;
	}

	virtual void Calculate(AbstrUnit* resDomain
	,	const AbstrDataItem* arg1A
	,	const AbstrDataItem* arg2A
	,	const AbstrDataItem* arg3A
	,	AbstrDataItem* resSub1
	,	AbstrDataItem* resSub2 
	,	AbstrDataItem* resSub3
	,	AbstrDataItem* resSub4
	)	const = 0;

	TableCreateFlags m_CreateFlags;
};

template <class T>
class DynaPointOperator : public AbstrDynaPointOperator
{
	typedef T                                   PointType;
	typedef scalar_of_t<PointType>              DistType;
	typedef Unit<PointType>                     PointUnitType;
	typedef Unit<DistType>                      DistUnitType;

	typedef DataArray<PointType>       Arg1Type;
	typedef DataArray<PointType>       Arg2Type;
	typedef DataArray<DistType>        Arg3Type;
	typedef DataArray<PointType>       ResultSub1Type; // Point
	typedef DataArray<PointType>       ResultSub2Type; // NextPoint
	typedef AbstrDataItem              ResultSub3Type; // sequence_rel
	typedef DataArray<UInt32>          ResultSub4Type; // Ordinal

public:
	DynaPointOperator(AbstrOperGroup* gr, int createFlags)
		:	AbstrDynaPointOperator(gr, TableCreateFlags(createFlags), Arg1Type::GetStaticClass(), Arg3Type::GetStaticClass() )
	{}

	void Calculate(AbstrUnit* resDomain
		, const AbstrDataItem* arg1A
		, const AbstrDataItem* arg2A
		, const AbstrDataItem* arg3A
		, AbstrDataItem* resSub1
		, AbstrDataItem* resSub2
		, AbstrDataItem* resSub3
		, AbstrDataItem* resSub4
	)	const override
	{
		auto arg1Data = const_array_cast<PointType>(arg1A)->GetDataRead();
		auto arg2Data = const_array_cast<PointType>(arg2A)->GetDataRead();

		dms_assert(arg1Data.size() == arg2Data.size());

		typename Arg1Type::const_iterator
			b1 = arg1Data.begin()
			, e1 = arg1Data.end()
			, i1 = b1
			, b2 = arg2Data.begin()
			, i2 = b2
			, last_i2 = {};

		Float64 dist = const_array_cast<DistType>(arg3A)->GetDataRead()[0];
		// dist divides every segment length into a point count below; zero, negative or null
		// would turn that count into inf, a negative value or NaN, none of which converts to SizeT.
		if (!IsDefined(dist) || !(dist > 0.0))
			this->GetGroup()->throwOperErrorF("the distance argument must be a defined positive value, not {}", dist);

		// first, calc cardinality for resDomain
		bool withEnds = (this->m_CreateFlags & TableCreateFlags::DoIncludeEndPoints);

		SizeT nrPoints = 0;
		Float64 carry = 0;
		bool isFirstPoint = true;
		for (; i1 != e1; ++i2, ++i1)
		{
			if (!IsDefined(*i1))
				continue;
			if (!IsDefined(*i2))
				continue;

			if (!isFirstPoint)
				if (*last_i2 != *i1)
					isFirstPoint = true;
			DPoint segment = Diff<Float64>(*i2, *i1); // not in the type of the coordinates, where an unsigned difference wraps (#1456)
			Float64 segmLength = sqrt(Norm<Float64>(segment));
			if (isFirstPoint)
			{
				if (!resSub2)
					nrPoints++;
			}
			SizeT nrPointsHere = (segmLength+carry) / dist;
			carry += (segmLength - dist * nrPointsHere);
			if (carry < 0) // the division can round up, which leaves a carry of minus a rounding error (GEO-A17); the write pass clamps alike
				carry = 0;

			if (withEnds && carry)
			{
				++nrPointsHere;
				carry = 0;
			}
			nrPoints += nrPointsHere;
			isFirstPoint = false;
			last_i2 = i2;
		}
		resDomain->SetCount(nrPoints);

		// ==== calc point locations and segmentsId
		dms_assert(resSub1);
		locked_tile_write_channel<PointType> ri1(resSub1);
		locked_tile_write_channel<PointType> ri2(resSub2);
		locked_abstr_tile_write_channel      ri3(resSub3);
		locked_tile_write_channel<UInt32>    ri4(resSub4);

//		PointType* ri1 = resData1.begin();
		SizeT nrOrgEntity = 0, currPointIndex = 0;

		// Note: carry is not reset when isFirstPoint starts a new polyline, so without withEnds the
		// sampling phase continues across polylines; the counting pass above does the same, so the
		// two passes agree.
		carry = 0;
		isFirstPoint = true;
		DPoint prevLoc;
		for (i1 = b1, i2 = b2; i1 != e1; ++nrOrgEntity, ++i2, ++i1)
		{
			if (!IsDefined(*i1))
				continue;
			if (!IsDefined(*i2))
				continue;

			UInt32 ordinalID = 0;
			if (!isFirstPoint)
				if (*last_i2 != *i1)
					isFirstPoint = true;
			DPoint segment = Diff<Float64>(*i2, *i1);
			Float64 segmLengthOrg = sqrt(Norm<Float64>(segment));
			Float64 segmLength = segmLengthOrg;
			if (isFirstPoint)
			{
				if (resSub2)
					prevLoc = *i1;
				else
				{
					ri1.Write(*i1);
					if (resSub3)
						ri3.WriteUInt32(nrOrgEntity);
					if (resSub4)
						ri4.Write(ordinalID++);
					currPointIndex++;
				}
			}
			SizeT nrPointsHere = (segmLength +carry) / dist; // may round up by a rounding error; the carry is clamped below, as in the count pass (GEO-A17)

			if (nrPointsHere)
			{
				segment /= segmLengthOrg; // norm
				DPoint currLoc = *i1;
				dbg_assert(carry <= dist);
				currLoc += segment * (dist - carry);
				ri1.Write(currLoc);
				if (resSub2)
				{
					ri2.Write(prevLoc);
					prevLoc = currLoc;
				}
				if (resSub3)
					ri3.FillWithUInt32Values(nrPointsHere, nrOrgEntity);
				if (resSub4)
					ri4.Write(ordinalID++);

				if (nrPointsHere > 1)
				{
					segment *= dist;
					SizeT nrRemainingPoints = nrPointsHere; // not UInt32: a count pass in SizeT that a narrowed write pass cannot match
					while (--nrRemainingPoints)
					{
						currLoc += segment;
						ri1.Write(currLoc);
						if (resSub2)
						{
							ri2.Write(prevLoc);
							prevLoc = currLoc;
						}
						if (resSub4)
							ri4.Write(ordinalID++);
					}
				}
			}

			carry += (segmLength - dist * nrPointsHere);
			if (carry < 0) // as in the count pass; a dms_assert here was __assume in Release (GEO-A17)
				carry = 0;

			if (withEnds)
			{
				if (carry)
				{
					ri1.Write(*i2);
					if (resSub2)
					{
						ri2.Write(prevLoc);
						prevLoc = *i2; // the next chord of a connected segment starts at this end point, not at the last sample before it (GEO-A17)
					}
					if (resSub3) // absent for a void point domain, as at every other write above
						ri3.WriteUInt32(nrOrgEntity);
					if (resSub4)
						ri4.Write(ordinalID++);
					++nrPointsHere;
					carry = 0;
				}
			}
			currPointIndex += nrPointsHere;
			isFirstPoint = false;
			last_i2 = i2;
		}
		dms_assert(currPointIndex == nrPoints);
		if (resSub1) { dms_assert(ri1.IsEndOfChannel());  ri1.Commit(); }
		if (resSub2) { dms_assert(ri2.IsEndOfChannel());  ri2.Commit(); }
		if (resSub3) { dms_assert(ri3.IsEndOfChannel());  ri3.Commit(); }
		if (resSub4) { dms_assert(ri4.IsEndOfChannel());  ri4.Commit(); }
	}
};

// *****************************************************************************
//									PointInPolygon
// *****************************************************************************

#include "geom/IsInside.h"

#include "UnitProcessor.h"
#include "geom/SpatialIndex.h"
#include "geom/PolygonEdgeIndex.h"

// The two indices over the polygons of a point-in-polygon operator: the spatial index, which yields the polygons whose
// bounding box holds a point, and the edge index of those among them with many vertices, which tests such a polygon with the
// edges that can meet the point's row (#1320). Built once, then only read by the threads that query them.
template <typename SpatialIndexType, typename PointType>
struct PolygonIndex
{
	template <typename PolyIter>
	PolygonIndex(PolyIter first, PolyIter last, const Range<PointType>& pointBox, SizeT nrPoints)
		: m_SpatialIndex(first, last, 0)
		, m_EdgeIndex(m_SpatialIndex, first, last, pointBox, nrPoints)
	{}

	SpatialIndexType            m_SpatialIndex;
	PolygonEdgeIndex<PointType> m_EdgeIndex;
};

// The bounding box of all points, from the boxes per point tile that CreatePointHandle keeps; none without point tiles
template <typename PointType>
Range<PointType> UnionOfPointTileBoxes(const ResourceHandle& pointBoxDataHandle)
{
	Range<PointType> result;
	if (pointBoxDataHandle)
		for (const auto& box : GetAs<std::vector<Range<PointType>>>(pointBoxDataHandle))
			result |= box;
	return result;
}

template <typename E, typename ResSequence, typename PointArray, typename PolyArray, typename SpatialIndexType, typename EdgeIndexType>
void point_in_polygon(
		      ResSequence resData,
		const PointArray& pointData,
		const PolyArray&  polyData,
		const Range<E>&   polyDomain,
		SpatialIndexType* spIndexPtr,
		const EdgeIndexType& edgeIndex,
		bool  isFirstPolyTile)
{
	typename PolyArray::const_iterator
		firstPolygon = polyData.begin(),
		lastPolygon  = polyData.end();

	typedef typename PointArray::value_type  PointType;
	typedef scalar_of_t<PointType>  ScalarType;
	typedef typename ResSequence::value_type ResValueType;

	SizeT count = resData.size();
	dms_assert(count == pointData.size());
	dms_assert(polyData.size() == Cardinality(polyDomain));

	auto rb = resData.begin();
	auto pb = pointData.begin();
	auto polyb = polyData.begin();

	using spatial_iterator_type = typename SpatialIndexType::template iterator<PointType>;
	spatial_iterator_type iter;

	// The first polygon found that contains the point. For a point in one polygon that is the polygon; of several that
	// overlap, which one is unspecified: the spatial index yields them in an order that follows from how it was built,
	// which changed with its split threshold (#1289). point_in_ranked_polygon chooses among them by a rule. Taking the
	// lowest index instead would end no query at its first hit, and a query that runs to its end also scans the objects
	// that straddle the centre lines of every node above the point: 7 times the time for non-overlapping polygons.
	for (SizeT i = 0; i != count; ++i)
	{
		auto pi = pb + i;
		auto ri = rb + i;
		if (IsDefined(*pi) && IsIntersecting(spIndexPtr->GetBoundingBox(), *pi))
		{
			for (iter = spIndexPtr->begin(*pi); iter; ++iter)
			{
				SizeT c = (*iter)->get_ptr() - polyb;
				if (edgeIndex.IsInside(c, *((*iter)->get_ptr()), *pi))
				{
					dms_assert(c < Cardinality(polyDomain));
					*ri = Range_GetValue_naked(polyDomain, c);
					goto nextI;
				}
			}
		}
		if (isFirstPolyTile) // don't overwrite earlier found polygon-ids
			*ri = UNDEFINED_OR_ZERO(ResValueType);
	nextI:
		;
	}
}

CommonOperGroup cogPP("point_in_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);

// The quadtree spatial index over the polygon argument is linear in the number of features: one
// PolyLeaf per polygon (bounding box + object pointer + intrusive next-link) plus quadrant Nodes
// allocated in groups of four, all in flat arrays (SpatialIndex.h). Measured on t641_1: 1 270 M
// held for 9 M BAG pand polygons ~= 141 B/feature, against an 8-11 M prediction (113-160x under,
// SS8.1.19) -- sizeof(PolyLeaf<DPoint,..>) = 48 plus ~1.4 nodes/leaf of 64 B. 144 rounds that.
const SizeT SPATIAL_INDEX_BYTES_PER_FEATURE = 144;

// Shared by the plain and ranked point-in-polygon operators: charge the index over args[1].
static void AddSpatialIndexTerm(PerformanceEstimationData& result, const ArgRefs& args)
{
	if (args.size() < 2)
		return;
	if (auto polyItem = GetItem(args[1]); polyItem && IsDataItem(polyItem))
		if (auto polyDomain = AsDataItem(polyItem)->GetAbstrDomainUnit())
			try {
				result.workingMemorySize += polyDomain->EstimateCount().expected * SPATIAL_INDEX_BYTES_PER_FEATURE;
			}
			catch (...) {} // uncountable polygon domain: keep the family default
}

class AbstrPointInPolygonOperator : public BinaryOperator
{
protected:
	AbstrPointInPolygonOperator(const DataItemClass* pointAttrClass, const DataItemClass* polyAttrClass)
		:	BinaryOperator(&cogPP, AbstrDataItem::GetStaticClass()
			,	pointAttrClass
			,	polyAttrClass
			)
	{}

	auto EstimatePerformance(TreeItemDualRef& resultHolder, const ArgRefs& args) const -> PerformanceEstimationData override
	{
		auto result = BinaryOperator::EstimatePerformance(resultHolder, args);
		AddSpatialIndexTerm(result, args);
		return result;
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 2);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = AsDataItem(args[1]);
		dms_assert(arg1A);
		dms_assert(arg2A);

		const AbstrUnit* domainUnit = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* valuesUnit = arg2A->GetAbstrDomainUnit();
		arg1A->GetAbstrValuesUnit()->UnifyValues(arg2A->GetAbstrValuesUnit(), "v1", "v2", UM_Throw);

		bool isOnePolygon = arg2A->HasVoidDomainGuarantee();
		if (isOnePolygon)
			valuesUnit = Unit<Bool>::GetStaticClass()->CreateDefault();

		if (!resultHolder)
		{
			resultHolder = CreateCacheDataItem(domainUnit, valuesUnit);
			resultHolder->SetTSF(TSF_Categorical);
		}
		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res);

			ResourceHandle pointBoxDataHandle;

			tile_id te = domainUnit->GetNrTiles();
			for (tile_id t=0; t != te; ++t)
			{
				ReadableTileLock readPointLock (arg1A->GetCurrRefObj().get(), t);
				CreatePointHandle(arg1A, t, pointBoxDataHandle);
			}

			OwningPtrSizedArray<UInt32> polyTileCounters(te, value_construct MG_DEBUG_ALLOCATOR_SRC("OperPolygon: polyTileCounters"));

				auto u = no_tile;
				ResourceHandle spIndexHandle, polyTileHandle;
				CreatePolyHandle(arg2A, u, pointBoxDataHandle, domainUnit->GetCount(), spIndexHandle, polyTileHandle);

				// each point tile
				parallel_tileloop(te, [this, resObj = resLock.get(), res, arg1A, arg2A, u, &pointBoxDataHandle, &polyTileCounters, &spIndexHandle, &polyTileHandle](tile_id t)->void
					{
						if (this->IsIntersecting(t, u, pointBoxDataHandle, spIndexHandle))
						{
							Calculate(resObj, res->GetAbstrValuesUnit(), arg1A, arg2A, t, u, !polyTileCounters[t]++, pointBoxDataHandle, spIndexHandle, polyTileHandle);
						}
					}
				);
			for (tile_id t=0; t != te; ++t)
			{
				if (!polyTileCounters[t])
				{
					FastUndefiner(res->GetAbstrValuesUnit(), resLock.get(), t);
				}
			}
			resLock.Commit();
		}
		return true;
	}
	virtual void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& spIndexHandle, ResourceHandle& polyTileHandle) const =0;
	virtual void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const =0;
	virtual bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const=0;
	virtual void Calculate(AbstrDataObject* res, const AbstrUnit* resVU, const AbstrDataItem* pointDataA, const AbstrDataItem* polyDataA, tile_id t, tile_id u, 
		bool mustInitPointTile, const ResourceHandle& pointBoxDataHandle, const ResourceHandle& spIndexHandle, const ResourceHandle& polyTileHandle) const=0;
};

template <typename P>
class PointInPolygonOperator : public AbstrPointInPolygonOperator
{
	using PointType = P;
	using PolygonType = sequence_traits<PointType>::container_type;
	using PointUnitType = Unit<PointType>;
	using BoxType = Range<PointType>;

	using Arg1Type = DataArray<PointType>;
	using Arg2Type = DataArray<PolygonType>;
	using BoxArrayType = std::vector<BoxType>;

	typedef scalar_of_t<PointType>  ScalarType;
	using SpatialIndexType = SpatialIndex<ScalarType, typename Arg2Type::const_iterator>;
	using PolygonIndexType = PolygonIndex<SpatialIndexType, PointType>;

	struct DispatcherData
	{
		DispatcherData(
			AbstrDataObject* resObj,
			const Arg1Type* pointData,
			const Arg2Type* polyData,
			tile_id t, tile_id u, bool isFirstPolyTile,
			const PolygonIndexType* polyIndexPtr,
			const typename Arg2Type::locked_cseq_t& polyTileData
		)	:	m_ResObj(resObj)
			,	m_PointData(pointData->GetDataRead(t))
			,	m_PolyData(polyTileData)
			,	m_PointTileID(t)
			,	m_PolyTileID(u)
			,	m_SpIndexPtr(&polyIndexPtr->m_SpatialIndex)
			,	m_EdgeIndexPtr(&polyIndexPtr->m_EdgeIndex)
			,	m_IsFirstPolyTile(isFirstPolyTile)
		{}
		AbstrDataObject*          m_ResObj;
		typename Arg1Type::locked_cseq_t m_PointData;
		typename Arg2Type::locked_cseq_t m_PolyData;
		tile_id                   m_PointTileID, m_PolyTileID;
		bool                      m_IsFirstPolyTile;
		const SpatialIndexType*   m_SpIndexPtr;
		const PolygonEdgeIndex<PointType>* m_EdgeIndexPtr;
	};


	struct DispatcherBase : UnitProcessor
	{
		template <typename E>
		void VisitImpl(const Unit<E>* inviter) const
		{
			assert(m_Data);
			if constexpr (std::is_same_v<E, Bool>)
			{
				Range<UInt32> resValueRange = inviter->GetTileRange(m_Data->m_PolyTileID);

				 // result has boolean values
				dms_assert(resValueRange.first == 0);
				dms_assert(resValueRange.second == 2);
				dms_assert(m_Data->m_PolyTileID == 0); // boolean and void units are never tiled.
				dms_assert(m_Data->m_IsFirstPolyTile); // boolean and void units are never tiled.

				UInt32 polyDataSize = m_Data->m_PolyData.size();
				dms_assert(polyDataSize <= 2); // domain of polyDataSize is either bool or void.
				if (polyDataSize < Cardinality(resValueRange))
				{
					dms_assert(polyDataSize == 1); // domain of polyDataSize was void.
					resValueRange.first =resValueRange.second - polyDataSize; // set resValue to 'true' when inside the one polygon (for points outside the polygon, the value will remain the initial UNDEFINED_OR_ZERO(Bool), which is 'false'.
				}

				point_in_polygon(
					mutable_array_cast<Bool>(m_Data->m_ResObj)->GetDataWrite(m_Data->m_PointTileID, dms_rw_mode::write_only_all),
					m_Data->m_PointData,
					m_Data->m_PolyData,
					resValueRange,
					m_Data->m_SpIndexPtr,
					*m_Data->m_EdgeIndexPtr,
					true
				);
			}
			else
			{
				point_in_polygon(
					mutable_array_cast<E>(m_Data->m_ResObj)->GetDataWrite(m_Data->m_PointTileID, dms_rw_mode::read_write),
					m_Data->m_PointData,
					m_Data->m_PolyData,
					(m_Data->m_PolyTileID == no_tile) ? inviter->GetRange() : inviter->GetTileRange(m_Data->m_PolyTileID),
					m_Data->m_SpIndexPtr,
					*m_Data->m_EdgeIndexPtr,
					m_Data->m_IsFirstPolyTile
				);
			}
		}
		DispatcherData* m_Data = nullptr;
	};

	struct Dispatcher : tl::fold_t<typelists::partition_elements, DispatcherBase, UnitVisitorImpl>
	{};

public:
	PointInPolygonOperator()
		:	AbstrPointInPolygonOperator(Arg1Type::GetStaticClass(), Arg2Type::GetStaticClass())
	{}

	// Override Operator
	void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& spIndexHandle, ResourceHandle& polyTileHandle) const override
	{
		const Arg2Type* polyData  = const_array_cast<PolygonType>(polyDataA);
		dms_assert(polyData);

		auto polyTile = polyData->GetDataRead(u);

		spIndexHandle  = makeResource<PolygonIndexType>(polyTile.begin(), polyTile.end(), UnionOfPointTileBoxes<PointType>(pointBoxDataHandle), nrPoints);
		polyTileHandle = makeResource<typename Arg2Type::locked_cseq_t>(std::move(polyTile));
	}

	void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const override
	{
		if (!pointBoxDataHandle)
			pointBoxDataHandle = makeResource<BoxArrayType>(pointDataA->GetAbstrDomainUnit()->GetNrTiles());
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);

		const Arg1Type* pointData = const_array_cast<PointType>(pointDataA);
		dms_assert(pointData); 

		auto pointArray = pointData->GetDataRead(t);
		dms_assert(t < boxArray.size());
		boxArray[t] = RangeFromSequence(pointArray.begin(), pointArray.end());
	}

	bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& spIndexHandle) const override
	{
		BoxArrayType&     boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);
		const SpatialIndexType& spIndex = GetAs<PolygonIndexType>(spIndexHandle).m_SpatialIndex;

		return ::IsIntersecting(spIndex.GetBoundingBox(), boxArray[t]);
	}

	void Calculate(AbstrDataObject* res, const AbstrUnit* resVU, const AbstrDataItem* pointDataA, const AbstrDataItem* polyDataA, tile_id t, tile_id u,
		bool mustInitPointTile, const ResourceHandle& pointBoxDataHandle, const ResourceHandle& spIndexHandle, const ResourceHandle& polyTileHandle) const override
	{
		const Arg1Type* pointData = const_array_cast<PointType  >(pointDataA);
		const Arg2Type* polyData  = const_array_cast<PolygonType>(polyDataA);
		dms_assert(pointData);
		dms_assert(polyData);

		const PolygonIndexType& polyIndex = GetAs<PolygonIndexType>(spIndexHandle);

		DispatcherData data(res, pointData, polyData, t, u, mustInitPointTile, &polyIndex, GetAs<typename Arg2Type::locked_cseq_t>(polyTileHandle));
		
		Dispatcher disp; disp.m_Data = &data;
		resVU->InviteUnitProcessor(disp);
	}
};


// *****************************************************************************
//	point_in_ranked_polygon
// *****************************************************************************

template <typename E, typename ResSequence, typename PointArray, typename PolyArray, typename RankArray, typename SpatialIndexType, typename EdgeIndexType>
void point_in_ranked_polygon(
	ResSequence resData,
	const PointArray& pointData,
	const PolyArray& polyData,
	const Range<E>& polyDomain,
	SpatialIndexType* spIndexPtr,
	const EdgeIndexType& edgeIndex,
	const RankArray& rankData,
	bool  isFirstPolyTile

)
{
	typename PolyArray::const_iterator
		firstPolygon = polyData.begin(),
		lastPolygon = polyData.end();

	typedef typename PointArray::value_type      PointType;
	typedef scalar_of_t<PointType>  ScalarType;
	typedef typename ResSequence::value_type     ResValueType;

	SizeT count = resData.size();
	assert(count == pointData.size());
	assert(polyData.size() == Cardinality(polyDomain));

	auto rb = resData.begin();
	auto pb = pointData.begin();
	auto polyb = polyData.begin();

	using spatial_iterator_type = typename SpatialIndexType::template iterator<PointType>;
	spatial_iterator_type iter;

	using RankType = typename RankArray::value_type;

	const SizeT notFound = polyData.size();
	for (SizeT i = 0; i != count; ++i)
	{
		auto pi = pb + i;
		auto ri = rb + i;

		// Of the polygons that contain the point, the one with the highest rank, and of equal ranks the one with the lowest
		// index; a polygon whose rank is null does not count. Ties went to the first polygon the spatial index visits, an
		// order that follows from how the index was built and changed with its split threshold (#1289). A candidate that
		// cannot beat the one found needs no IsInside test.
		SizeT found = notFound;
		RankType foundRank = UNDEFINED_VALUE(RankType);
		if (IsDefined(*pi) && IsIntersecting(spIndexPtr->GetBoundingBox(), *pi))
		{
			for (iter = spIndexPtr->begin(*pi); iter; ++iter)
			{
				SizeT c = (*iter)->get_ptr() - polyb;
				assert(c < Cardinality(polyDomain));
				RankType thisRank = rankData[c];
				if (!IsDefined(thisRank))
					continue;
				if (found != notFound && !(thisRank > foundRank || (thisRank == foundRank && c < found)))
					continue;
				if (edgeIndex.IsInside(c, *((*iter)->get_ptr()), *pi))
				{
					found = c;
					foundRank = thisRank;
				}
			}
		}
		if (found != notFound)
			*ri = Range_GetValue_naked(polyDomain, found);
		else if (isFirstPolyTile) // don't overwrite earlier found polygon-ids
			*ri = UNDEFINED_OR_ZERO(ResValueType);
	}
}

CommonOperGroup cogPRP("point_in_ranked_polygon", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);

class AbstrPointInRankedPolygonOperator : public TernaryOperator
{
protected:
	AbstrPointInRankedPolygonOperator(const DataItemClass* pointAttrClass, const DataItemClass* polyAttrClass, const DataItemClass* rankAttrClass)
		: TernaryOperator(&cogPRP, AbstrDataItem::GetStaticClass()
			, pointAttrClass
			, polyAttrClass
			, rankAttrClass
		)
	{}

	auto EstimatePerformance(TreeItemDualRef& resultHolder, const ArgRefs& args) const -> PerformanceEstimationData override
	{
		auto result = TernaryOperator::EstimatePerformance(resultHolder, args);
		AddSpatialIndexTerm(result, args); // same index, over the same args[1] polygon attribute
		return result;
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 3);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = AsDataItem(args[1]);
		const AbstrDataItem* arg3A = AsDataItem(args[2]);
		dms_assert(arg1A);
		dms_assert(arg2A);
		dms_assert(arg3A);

		const AbstrUnit* domainUnit = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* valuesUnit = arg2A->GetAbstrDomainUnit();
		arg1A->GetAbstrValuesUnit()->UnifyValues(arg2A->GetAbstrValuesUnit(), "v1", "v2", UM_Throw);
		arg2A->GetAbstrDomainUnit()->UnifyDomain(arg3A->GetAbstrDomainUnit(), "e2", "e3", UM_Throw);

		bool isOnePolygon = arg2A->HasVoidDomainGuarantee();
		MG_CHECK(!isOnePolygon);

		if (!resultHolder)
		{
			resultHolder = CreateCacheDataItem(domainUnit, valuesUnit);
			resultHolder->SetTSF(TSF_Categorical);
		}
		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			DataReadLock arg3Lock(arg3A);

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res);

			ResourceHandle pointBoxDataHandle;

			tile_id te = domainUnit->GetNrTiles();
			for (tile_id t = 0; t != te; ++t)
			{
				ReadableTileLock readPointLock(arg1A->GetCurrRefObj().get(), t);
				CreatePointHandle(arg1A, t, pointBoxDataHandle);
			}

			OwningPtrSizedArray<UInt32> polyTileCounters(te, value_construct MG_DEBUG_ALLOCATOR_SRC("OperPolygon: polyTileCounters"));

			auto u = no_tile;
			ResourceHandle spIndexHandle, polyTileHandle;
			CreatePolyHandle(arg2A, u, pointBoxDataHandle, domainUnit->GetCount(), spIndexHandle, polyTileHandle);

			// each point tile
			parallel_tileloop(te, [this, resObj = resLock.get(), res, arg1A, arg2A, arg3A, u, &pointBoxDataHandle, &polyTileCounters, &spIndexHandle, &polyTileHandle](tile_id t)->void
				{
					if (this->IsIntersecting(t, u, pointBoxDataHandle, spIndexHandle))
					{
						Calculate(resObj, res->GetAbstrValuesUnit(), arg1A, arg2A, arg3A, t, u, !polyTileCounters[t]++, pointBoxDataHandle, spIndexHandle, polyTileHandle);
					}
				}
			);
			for (tile_id t = 0; t != te; ++t)
			{
				if (!polyTileCounters[t])
				{
					FastUndefiner(res->GetAbstrValuesUnit(), resLock.get(), t);
				}
			}
			resLock.Commit();
		}
		return true;
	}
	virtual void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& spIndexHandle, ResourceHandle& polyTileHandle) const = 0;
	virtual void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const = 0;
	virtual bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const = 0;
	virtual void Calculate(AbstrDataObject* res, const AbstrUnit* resVU, const AbstrDataItem* pointDataA, const AbstrDataItem* polyDataA, const AbstrDataItem* rankDataA, tile_id t, tile_id u,
		bool mustInitPointTile, const ResourceHandle& pointBoxDataHandle, const ResourceHandle& spIndexHandle, const ResourceHandle& polyTileHandle) const = 0;
};

template <typename P, typename RankingType>
class PointInRankedPolygonOperator : public AbstrPointInRankedPolygonOperator
{
	using PointType = P;
	using PolygonType = sequence_traits<PointType>::container_type;
	typedef Unit<PointType>        PointUnitType;
	typedef Range<PointType>       BoxType;

	using Arg1Type = DataArray<PointType>;
	using Arg2Type = DataArray<PolygonType>;
	using Arg3Type = DataArray<RankingType>;

	using BoxArrayType = std::vector<BoxType>;

	typedef scalar_of_t<PointType>  ScalarType;
	typedef SpatialIndex<ScalarType, typename Arg2Type::const_iterator> SpatialIndexType;
	using PolygonIndexType = PolygonIndex<SpatialIndexType, PointType>;

	struct DispatcherData
	{
		DispatcherData(
			AbstrDataObject* resObj,
			const Arg1Type* pointData,
			const Arg2Type* polyData,
			tile_id t, tile_id u, bool isFirstPolyTile,
			const PolygonIndexType* polyIndexPtr,
			const typename Arg2Type::locked_cseq_t& polyTileData,
			const typename Arg3Type::locked_cseq_t& rankTileData
		) : m_ResObj(resObj)
			, m_PointData(pointData->GetDataRead(t))
			, m_PolyTileData(polyTileData)
			, m_RankTileData(rankTileData)
			, m_PointTileID(t)
			, m_PolyTileID(u)
			, m_SpIndexPtr(&polyIndexPtr->m_SpatialIndex)
			, m_EdgeIndexPtr(&polyIndexPtr->m_EdgeIndex)
			, m_IsFirstPolyTile(isFirstPolyTile)
		{}
		AbstrDataObject* m_ResObj;
		typename Arg1Type::locked_cseq_t m_PointData;
		typename Arg2Type::locked_cseq_t m_PolyTileData;
		typename Arg3Type::locked_cseq_t m_RankTileData;
		tile_id                   m_PointTileID, m_PolyTileID;
		bool                      m_IsFirstPolyTile;
		const SpatialIndexType* m_SpIndexPtr;
		const PolygonEdgeIndex<PointType>* m_EdgeIndexPtr;
	};


	struct DispatcherBase : UnitProcessor
	{
		template <typename E>
		void VisitImpl(const Unit<E>* inviter) const
		{
			assert(m_Data);
			point_in_ranked_polygon(
				mutable_array_cast<E>(m_Data->m_ResObj)->GetDataWrite(m_Data->m_PointTileID, dms_rw_mode::read_write),
				m_Data->m_PointData,
				m_Data->m_PolyTileData,
				(m_Data->m_PolyTileID == no_tile) ? inviter->GetRange() : inviter->GetTileRange(m_Data->m_PolyTileID),
				m_Data->m_SpIndexPtr,
				*m_Data->m_EdgeIndexPtr,
				m_Data->m_RankTileData,
				m_Data->m_IsFirstPolyTile
			);
		}
		DispatcherData* m_Data = nullptr;
	};

	struct Dispatcher : tl::fold_t<typelists::partition_elements, DispatcherBase, UnitVisitorImpl>
	{};

public:
	PointInRankedPolygonOperator()
		: AbstrPointInRankedPolygonOperator(Arg1Type::GetStaticClass(), Arg2Type::GetStaticClass(), Arg3Type::GetStaticClass())
	{}

	// Override Operator
	void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& spIndexHandle, ResourceHandle& polyTileHandle) const override
	{
		const Arg2Type* polyData = const_array_cast<PolygonType>(polyDataA);
		dms_assert(polyData);

		auto polyTile = polyData->GetDataRead(u);

		spIndexHandle = makeResource<PolygonIndexType>(polyTile.begin(), polyTile.end(), UnionOfPointTileBoxes<PointType>(pointBoxDataHandle), nrPoints);
		polyTileHandle = makeResource<typename Arg2Type::locked_cseq_t>(std::move(polyTile));
	}

	void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const override
	{
		if (!pointBoxDataHandle)
			pointBoxDataHandle = makeResource<BoxArrayType>(pointDataA->GetAbstrDomainUnit()->GetNrTiles());
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);

		const Arg1Type* pointData = const_array_cast<PointType>(pointDataA);
		dms_assert(pointData);

		auto pointArray = pointData->GetDataRead(t);
		dms_assert(t < boxArray.size());
		boxArray[t] = RangeFromSequence(pointArray.begin(), pointArray.end());
	}

	bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& spIndexHandle) const override
	{
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);
		const SpatialIndexType& spIndex = GetAs<PolygonIndexType>(spIndexHandle).m_SpatialIndex;

		return ::IsIntersecting(spIndex.GetBoundingBox(), boxArray[t]);
	}

	void Calculate(AbstrDataObject* res, const AbstrUnit* resVU, const AbstrDataItem* pointDataA, const AbstrDataItem* polyDataA, const AbstrDataItem* rankDataA, tile_id t, tile_id u,
		bool mustInitPointTile, const ResourceHandle& pointBoxDataHandle, const ResourceHandle& spIndexHandle, const ResourceHandle& polyTileHandle) const override
	{
		const Arg1Type* pointData = const_array_cast<PointType>(pointDataA);
		const Arg2Type* polyData  = const_array_cast<PolygonType>(polyDataA);
		const Arg3Type* rankData  = const_array_cast<RankingType>(rankDataA);
		dms_assert(pointData);
		dms_assert(polyData);

		const PolygonIndexType& polyIndex = GetAs<PolygonIndexType>(spIndexHandle);

		DispatcherData data(res, pointData, polyData, t, u, mustInitPointTile, &polyIndex, GetAs<typename Arg2Type::locked_cseq_t>(polyTileHandle), rankData->GetDataRead(u));

		Dispatcher disp; disp.m_Data = &data;
		resVU->InviteUnitProcessor(disp);
	}
};


// *****************************************************************************
//	point_in_all_polygons
// *****************************************************************************

#include "ThreadScratch.h"

namespace PointInAllPolygonsParams
{
	// The points of a tile are tested in blocks of at most this many, one parallel task per block, and a block appends the
	// pairs it found to the result of the tile at once, under one lock (#1398). With a task per point and a lock per pair
	// found, every point paid for a task hand-out and a completion under the mutex that all worker threads share. The same
	// size as the blocks of parallel_for_if_separable (rtc/dll/src/tic/ParallelTiles.h), which connect_neighbour uses for its
	// points. A tile with few points gets smaller blocks, so that every thread still gets a few (element_block_size).
	constexpr SizeT MaxPointsPerBlock = 4096;
}

static CommonOperGroup s_grPiaP("point_in_all_polygons", oper_policy::dynamic_result_class | oper_policy::better_not_in_meta_scripting);

static TokenID
	s_tGM = token::geometry,
	s_tFR = token::first_rel,
	s_tSR = token::second_rel;

class AbstrPointInAllPolygonsOperator : public BinaryOperator
{
protected:
	AbstrPointInAllPolygonsOperator(const DataItemClass* pointAttrClass, const DataItemClass* polyAttrClass)
		: BinaryOperator(&s_grPiaP, Unit<UInt32>::GetStaticClass()
			, pointAttrClass
			, polyAttrClass
		)
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 2);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = AsDataItem(args[1]);
		dms_assert(arg1A);
		dms_assert(arg2A);

		const AbstrUnit* domain1Unit = arg1A->GetAbstrDomainUnit(); bool e1IsVoid = domain1Unit->GetValueType() == ValueWrap<Void>::GetStaticClass();
		const AbstrUnit* values1Unit = arg1A->GetAbstrValuesUnit();

		const AbstrUnit* domain2Unit = arg2A->GetAbstrDomainUnit(); bool e2IsVoid = domain2Unit->GetValueType() == ValueWrap<Void>::GetStaticClass();
		const AbstrUnit* values2Unit = arg2A->GetAbstrValuesUnit();

		values1Unit->UnifyValues(values2Unit, "v1", "v2", UM_Throw);

		auto res_owner = Unit<UInt32>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew()); AbstrUnit* res = res_owner.get();
		resultHolder = res;

		AbstrDataItem* res1 = e1IsVoid ? nullptr : CreateDataItem(res, s_tFR, res, domain1Unit).get(); // owned by res
		AbstrDataItem* res2 = e2IsVoid ? nullptr : CreateDataItem(res, s_tSR, res, domain2Unit).get(); // owned by res
		if (res1) res1->SetTSF(TSF_Categorical);
		if (res2) res2->SetTSF(TSF_Categorical);

		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			auto itemRef = resultHolder.GetProgressPrefix(); // #795: names the config item, also for an intermediate result

			ResourceHandle resData;
			ResourceHandle pointBoxDataHandle;

			for (tile_id t = 0, te = domain1Unit->GetNrTiles(); t != te; ++t)
			{
				ReadableTileLock readPointLock(arg1A->GetCurrRefObj().get(), t);
				CreatePointHandle(arg1A, t, pointBoxDataHandle);
			}

			std::atomic<tile_id> intersectCount = 0;

			for (tile_id u = 0, ue = domain2Unit->GetNrTiles(); u != ue; ++u)
			{
				ReadableTileLock readPolyLock(arg2A->GetCurrRefObj().get(), u);
				ResourceHandle polyInfoHandle;
				CreatePolyHandle(arg2A, u, pointBoxDataHandle, domain1Unit->GetCount(), polyInfoHandle);

				leveled_critical_section resInsertSection(item_level_type(0), ord_level_type::SpecificOperatorGroup, "PointInAllPolygons.InsertSection");


				parallel_tileloop(domain1Unit->GetNrTiles(), [this, &resInsertSection, arg1A, arg2A, u, &pointBoxDataHandle, &polyInfoHandle, &resData, &intersectCount](tile_id t)->void
					{
						if (this->IsIntersecting(t, u, pointBoxDataHandle, polyInfoHandle))
						{
							ReadableTileLock readPoly1Lock(arg1A->GetCurrRefObj().get(), t);

							Calculate(resData, resInsertSection, arg1A, arg2A, t, u, polyInfoHandle);

							++intersectCount;
						}
					}
				);

				reportF(SeverityTypeID::ST_MajorTrace, "{}point_in_all_polygons with {} point tiles after processing {}/{} polygon tiles resulted in {} matches"
					, itemRef.c_str()
					, domain1Unit->GetNrTiles()
					, u+1, ue
					, intersectCount
				);
			}

			StoreRes(res, res1, res2, resData);
		}
		return true;
	}
	virtual void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& polyInfoHandle) const = 0;
	virtual void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const = 0;
	virtual bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const = 0;
	virtual void Calculate(ResourceHandle& resData, leveled_critical_section& resInsertSection, const AbstrDataItem* poly1DataA, const AbstrDataItem* poly2DataA, tile_id t, tile_id u, const ResourceHandle& polyInfoHandle) const = 0;
	virtual void StoreRes(AbstrUnit* res, AbstrDataItem* res1, AbstrDataItem* res2, ResourceHandle& resData) const = 0;
};

template <typename P>
class PointInAllPolygonsOperator : public AbstrPointInAllPolygonsOperator
{
	using PointType = P;
	using PolygonType = sequence_traits<PointType>::container_type;
	typedef Unit<PointType>        PointUnitType;
	typedef Range<PointType>       BoxType;
	typedef std::vector<BoxType>   BoxArrayType;

	typedef DataArray<PointType>   Arg1Type;
	typedef DataArray<PolygonType> Arg2Type;

	using ResDataElemType = std::pair<tile_offset, tile_offset>;
	using ResTileDataType = std::vector<ResDataElemType>;
	using DualTileKey = std::pair<tile_id, tile_id>;
	using ResDataType     = std::map<DualTileKey, ResTileDataType>;

	typedef scalar_of_t<PointType>  ScalarType;
	typedef SpatialIndex<ScalarType, typename Arg2Type::const_iterator> SpatialIndexType;
	using PolygonIndexType = PolygonIndex<SpatialIndexType, PointType>;

public:
	PointInAllPolygonsOperator()
		: AbstrPointInAllPolygonsOperator(Arg1Type::GetStaticClass(), Arg2Type::GetStaticClass())
	{}

	// Override Operator
	void CreatePolyHandle(const AbstrDataItem* polyDataA, tile_id u, const ResourceHandle& pointBoxDataHandle, SizeT nrPoints, ResourceHandle& polyInfoHandle) const override
	{
		const Arg2Type* polyData = const_array_cast<PolygonType>(polyDataA);
		dms_assert(polyData);

		auto polyArray = polyData->GetTile(u);
		polyInfoHandle = makeResource<PolygonIndexType>(polyArray.begin(), polyArray.end(), UnionOfPointTileBoxes<PointType>(pointBoxDataHandle), nrPoints);
	}

	void CreatePointHandle(const AbstrDataItem* pointDataA, tile_id t, ResourceHandle& pointBoxDataHandle) const override
	{
		if (!pointBoxDataHandle)
			pointBoxDataHandle = makeResource<BoxArrayType>(pointDataA->GetAbstrDomainUnit()->GetNrTiles());
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);

		const Arg1Type* pointData = const_array_cast<PointType>(pointDataA);
		dms_assert(pointData);

		auto pointArray = pointData->GetTile(t);
		dms_assert(t < boxArray.size());
		boxArray[t] = RangeFromSequence(pointArray.begin(), pointArray.end());
	}

	bool IsIntersecting(tile_id t, tile_id u, ResourceHandle& pointBoxDataHandle, ResourceHandle& polyInfoHandle) const override
	{
		BoxArrayType& boxArray = GetAs<BoxArrayType>(pointBoxDataHandle);
		const SpatialIndexType& spIndex = GetAs<PolygonIndexType>(polyInfoHandle).m_SpatialIndex;

		return ::IsIntersecting(spIndex.GetBoundingBox(), boxArray[t]);
	}

	void Calculate(ResourceHandle& resDataHandle, leveled_critical_section& resInsertSection, const AbstrDataItem* pointDataA, const AbstrDataItem* polyDataA, tile_id t, tile_id u, const ResourceHandle& polyInfoHandle) const override
	{
		const Arg1Type* pointData = const_array_cast<PointType>(pointDataA);
		const Arg2Type* polyData  = const_array_cast<PolygonType>(polyDataA);

		dms_assert(pointData);
		dms_assert(polyData);

		auto pointArray = pointData->GetTile(t);
		auto polyArray = polyData->GetTile(u);

		const PolygonIndexType& polyIndex = GetAs<PolygonIndexType>(polyInfoHandle);
		const SpatialIndexType* spIndexPtr = &polyIndex.m_SpatialIndex;
		const PolygonEdgeIndex<PointType>& edgeIndex = polyIndex.m_EdgeIndex;

		using box_iter_type   = typename SpatialIndexType::template iterator<BoxType> ;
		using coordinate_type = scalar_of_t<P> ;
		using res_data_elem_type = ResDataElemType;

		ResTileDataType* resTileData = nullptr;
		if (!resTileData)
		{
			leveled_critical_section::scoped_lock resLock(resInsertSection); // free this lock after *resTileData has been created.

			if (!resDataHandle)
				resDataHandle = makeResource<ResDataType>();
			ResDataType& resData = GetAs<ResDataType>(resDataHandle);
			resTileData = &(resData[DualTileKey(t, u)]);
		}
		dms_assert(resTileData);

		leveled_critical_section resLocalAdditionSection(item_level_type(0), ord_level_type::SpecificOperator, "Polygon.LocalAdditionSection");

		// StoreRes sorts the pairs of a tile on point and polygon, so the order in which the blocks append them does not
		// change the result.
		const SizeT nrPoints = pointArray.size();
		const SizeT blockSize = element_block_size(nrPoints, PointInAllPolygonsParams::MaxPointsPerBlock);
		parallel_for<SizeT>((nrPoints + blockSize - 1) / blockSize,
			[&pointArray, &polyArray, spIndexPtr, &edgeIndex, resTileData, &resLocalAdditionSection, nrPoints, blockSize]
			(SizeT blockNr)->void
			{
				ResTileDataType blockRes;
				for (SizeT i = blockNr * blockSize, ie = std::min(nrPoints, i + blockSize); i != ie; ++i)
				{
					auto pointPtr = pointArray.begin() + i;
					if (!::IsIntersecting(spIndexPtr->GetBoundingBox(), *pointPtr))
						continue;

					for (auto iter = spIndexPtr->begin(*pointPtr); iter; ++iter)
					{
						SizeT c = (*iter)->get_ptr() - polyArray.begin();
						if (edgeIndex.IsInside(c, *((*iter)->get_ptr()), *pointPtr))
							blockRes.emplace_back(tile_offset(i), tile_offset(c));
					}
				}
				if (blockRes.empty())
					return;

				leveled_critical_section::scoped_lock resLock(resLocalAdditionSection);
				resTileData->insert(resTileData->end(), blockRes.begin(), blockRes.end());
			}
		);
	}

	void StoreRes(AbstrUnit* res, AbstrDataItem* res1, AbstrDataItem* res2, ResourceHandle& resDataHandle) const override
	{
		ResDataType* resData = GetOptional<ResDataType>(resDataHandle);

		SizeT count = 0;
		if (resData)
			for (auto& resTiles : *resData) // ordered by (t, u)
				count += resTiles.second.size();
		res->SetCount(count);

		if (resData)
		{
			std::vector<ResDataType::value_type> resTileDataArray; resTileDataArray.reserve(resData->size());
			for (auto& resTileData : *resData)
				resTileDataArray.emplace_back(std::move(resTileData));

			parallel_for<SizeT>(resTileDataArray.size()
			,	[&resTileDataArray](SizeT t)
				{
					auto& resTileData = resTileDataArray[t];
					std::sort(resTileData.second.begin(), resTileData.second.end()); // sort on (m_OrgRel)
				});
			if (res1)
				visit<typelists::domain_elements>(res1->GetAbstrValuesUnit()
				,	[res1, &resTileDataArray]<typename ResP>(const Unit<ResP>* resValuesUnit)
					{
						locked_tile_write_channel<ResP> resWriter(res1);
						auto tileRangeDataPtr = resValuesUnit->GetCurrSegmInfo();
						MG_CHECK(tileRangeDataPtr);

						for (auto& resTiles : resTileDataArray) // ordered by (t, u)
						{
							ResTileDataType& resTileData = resTiles.second;

							for (auto& resElemData : resTileData)
								resWriter.Write(tileRangeDataPtr->GetTileValue(resTiles.first.first, resElemData.first));
						}
						MG_CHECK(resWriter.IsEndOfChannel()); 
						resWriter.Commit();
					}
				);
			if (res2)
				visit<typelists::domain_elements>(res2->GetAbstrValuesUnit()
				,	[res2, &resTileDataArray]<typename ResP>(const Unit<ResP>*resValuesUnit)
					{
						locked_tile_write_channel<ResP> resWriter(res2);
						auto tileRangeDataPtr = resValuesUnit->GetCurrSegmInfo();
						MG_CHECK(tileRangeDataPtr);

						for (auto& resTiles : resTileDataArray) // ordered by (t, u)
						{
							ResTileDataType& resTileData = resTiles.second;

							for (auto& resElemData : resTileData)
								resWriter.Write(tileRangeDataPtr->GetTileValue(resTiles.first.second, resElemData.second));
						}
						MG_CHECK(resWriter.IsEndOfChannel());
						resWriter.Commit();
					}
				);
		}
		else
		{
			if (res1) { DataWriteLock wr1(res1); wr1.Commit(); }
			if (res2) { DataWriteLock wr2(res2); wr2.Commit(); }
		}
	}
};

// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************


namespace 
{
	CommonOperGroup cogLB("lower_bound", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogUB("upper_bound", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogCB("center_bound");

	CommonOperGroup cogFP("first_point", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogLP("last_point", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogCentroid     ("centroid", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogMid          ("mid", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogCentroidOrMid("centroid_or_mid", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogAL("arc_length", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogAREA("area", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogMLSL("mls_length", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogSEC("sequence_element_count", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogP2S    ("points2sequence", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2S_p  ("points2sequence_p", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2S_ps ("points2sequence_ps", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2S_po ("points2sequence_po", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2S_pso("points2sequence_pso", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogP2P    ("points2polygon", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2P_p  ("points2polygon_p", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2P_ps ("points2polygon_ps", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2P_po ("points2polygon_po", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2P_pso("points2polygon_pso", oper_policy::better_not_in_meta_scripting);

	// points2arc is a feature-type-named alias of points2sequence (both yield ValueComposition::Sequence).
	// The suffixes disambiguate the 2nd argument: _ps = (point, sequence_rel), _po = (point, ordinal).
	CommonOperGroup cogP2Arc    ("points2arc", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2Arc_p  ("points2arc_p", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2Arc_ps ("points2arc_ps", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2Arc_po ("points2arc_po", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2Arc_pso("points2arc_pso", oper_policy::better_not_in_meta_scripting);

	// points2multi_point constructs ValueComposition::MultiPoint geometry from a point table.
	CommonOperGroup cogP2MP    ("points2multi_point", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2MP_p  ("points2multi_point_p", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2MP_ps ("points2multi_point_ps", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2MP_po ("points2multi_point_po", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogP2MP_pso("points2multi_point_pso", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogS2P("sequence2points", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogS2P_uint64("sequence2points_uint64", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogArc2segm("arc2segm", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogArc2segm_uint64("arc2segm_uint64", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogDynaPoint("dyna_point", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaPointWithEnds("dyna_point_with_ends", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaSegment("dyna_segment", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaSegmentWithEnds("dyna_segment_with_ends", oper_policy::better_not_in_meta_scripting);

	CommonOperGroup cogDynaPoint_uint64("dyna_point_uint64", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaPointWithEnds_uint64("dyna_point_with_ends_uint64", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaSegment_uint64("dyna_segment_uint64", oper_policy::better_not_in_meta_scripting);
	CommonOperGroup cogDynaSegmentWithEnds_uint64("dyna_segment_with_ends_uint64", oper_policy::better_not_in_meta_scripting);

	template <typename T>
	struct SequenceOperators
	{
		//	Unary functions that have point results
		// Functors that return extreme value for empty and null sequences; checked version returns undefined for null sequecnes
		UnaryAttrFuncOperator<LowerBoundFunc <T> > lb;
		UnaryAttrFuncOperator<UpperBoundFunc <T> > ub;

		// Functors that return Undefined for empty and null sequences
		UnaryAttrSpecialFuncOperator<FirstFunc<T> > firstP;
		UnaryAttrSpecialFuncOperator<LastFunc <T> > lastP;

		// Functor that returns the number of elements in the sequence (0 for empty/null)
		UnaryAttrSpecialFuncOperator<ElementCountFunc<T> > elementCount;

		// points2sequence
		Points2SequenceOperator<T, Void> p2s1, p2s_p, p2s_po;
		Points2SequenceOperator<T, UInt32> p2s2_ui32, p2s3_ui32, p2s_ps_ui32, p2s_pso_ui32;
		Points2SequenceOperator<T, UInt64> p2p2_ui64, p2p3_ui64, p2p_ps_ui64, p2p_pso_ui64;

		// points2polygon
		Points2SequenceOperator<T, Void> p2p1, p2p_p, p2p_po;
		Points2SequenceOperator<T, UInt32> p2p2_ui32, p2p3_ui32, p2p_ps_ui32, p2p_pso_ui32;
		Points2SequenceOperator<T, UInt64> p2s2_ui64, p2s3_ui64, p2s_ps_ui64, p2s_pso_ui64;

		// points2arc (Sequence): base group (all arities) + _p/_ps/_po/_pso explicit-arity groups
		Points2SequenceOperator<T, Void>   p2arc1;
		Points2SequenceOperator<T, UInt32> p2arc2_ui32, p2arc3_ui32;
		Points2SequenceOperator<T, UInt64> p2arc2_ui64, p2arc3_ui64;
		Points2SequenceOperator<T, Void>   p2arc_p;
		Points2SequenceOperator<T, UInt32> p2arc_ps_ui32;
		Points2SequenceOperator<T, UInt64> p2arc_ps_ui64;
		Points2SequenceOperator<T, Void>   p2arc_po;
		Points2SequenceOperator<T, UInt32> p2arc_pso_ui32;
		Points2SequenceOperator<T, UInt64> p2arc_pso_ui64;

		// points2multi_point (MultiPoint): base group (all arities) + _p/_ps/_po/_pso explicit-arity groups
		Points2SequenceOperator<T, Void>   p2mp1;
		Points2SequenceOperator<T, UInt32> p2mp2_ui32, p2mp3_ui32;
		Points2SequenceOperator<T, UInt64> p2mp2_ui64, p2mp3_ui64;
		Points2SequenceOperator<T, Void>   p2mp_p;
		Points2SequenceOperator<T, UInt32> p2mp_ps_ui32;
		Points2SequenceOperator<T, UInt64> p2mp_ps_ui64;
		Points2SequenceOperator<T, Void>   p2mp_po;
		Points2SequenceOperator<T, UInt32> p2mp_pso_ui32;
		Points2SequenceOperator<T, UInt64> p2mp_pso_ui64;

		Arcs2SegmentsOperator <T> arc2segm, arc2segm_uint64, seq2point, seq2point_uint64;

		SequenceOperators()
			: lb(&cogLB)
			, ub(&cogUB)

			, firstP(&cogFP)
			, lastP(&cogLP)

			, elementCount(&cogSEC)

			// points2sequence
			, p2s1(&cogP2S, false, ValueComposition::Sequence)
			, p2s2_ui32(&cogP2S, false, ValueComposition::Sequence)
			, p2s3_ui32(&cogP2S, true, ValueComposition::Sequence)
			, p2s2_ui64(&cogP2S, false, ValueComposition::Sequence)
			, p2s3_ui64(&cogP2S, true, ValueComposition::Sequence)

			, p2s_p(&cogP2S_p, false, ValueComposition::Sequence)
			, p2s_ps_ui32(&cogP2S_ps, false, ValueComposition::Sequence)
			, p2s_ps_ui64(&cogP2S_ps, false, ValueComposition::Sequence)

			, p2s_po(&cogP2S_po, true, ValueComposition::Sequence)
			, p2s_pso_ui32(&cogP2S_pso, true, ValueComposition::Sequence)
			, p2s_pso_ui64(&cogP2S_pso, true, ValueComposition::Sequence)

			// points2polygon
			, p2p1(&cogP2P, false, ValueComposition::Polygon)
			, p2p2_ui32(&cogP2P, false, ValueComposition::Polygon)
			, p2p3_ui32(&cogP2P, true, ValueComposition::Polygon)
			, p2p2_ui64(&cogP2P, false, ValueComposition::Polygon)
			, p2p3_ui64(&cogP2P, true, ValueComposition::Polygon)

			, p2p_p(&cogP2P_p, false, ValueComposition::Polygon)
			, p2p_ps_ui32(&cogP2P_ps, false, ValueComposition::Polygon)
			, p2p_pso_ui32(&cogP2P_pso, true, ValueComposition::Polygon)

			, p2p_po(&cogP2P_po, true, ValueComposition::Polygon)
			, p2p_ps_ui64(&cogP2P_ps, false, ValueComposition::Polygon)
			, p2p_pso_ui64(&cogP2P_pso, true, ValueComposition::Polygon)

			// points2arc (alias of points2sequence, ValueComposition::Sequence)
			, p2arc1(&cogP2Arc, false, ValueComposition::Sequence)
			, p2arc2_ui32(&cogP2Arc, false, ValueComposition::Sequence)
			, p2arc3_ui32(&cogP2Arc, true, ValueComposition::Sequence)
			, p2arc2_ui64(&cogP2Arc, false, ValueComposition::Sequence)
			, p2arc3_ui64(&cogP2Arc, true, ValueComposition::Sequence)
			, p2arc_p(&cogP2Arc_p, false, ValueComposition::Sequence)            // (point)
			, p2arc_ps_ui32(&cogP2Arc_ps, false, ValueComposition::Sequence)     // (point, sequence_rel)
			, p2arc_ps_ui64(&cogP2Arc_ps, false, ValueComposition::Sequence)
			, p2arc_po(&cogP2Arc_po, true, ValueComposition::Sequence)           // (point, ordinal)
			, p2arc_pso_ui32(&cogP2Arc_pso, true, ValueComposition::Sequence)    // (point, sequence_rel, ordinal)
			, p2arc_pso_ui64(&cogP2Arc_pso, true, ValueComposition::Sequence)

			// points2multi_point (ValueComposition::MultiPoint)
			, p2mp1(&cogP2MP, false, ValueComposition::MultiPoint)
			, p2mp2_ui32(&cogP2MP, false, ValueComposition::MultiPoint)
			, p2mp3_ui32(&cogP2MP, true, ValueComposition::MultiPoint)
			, p2mp2_ui64(&cogP2MP, false, ValueComposition::MultiPoint)
			, p2mp3_ui64(&cogP2MP, true, ValueComposition::MultiPoint)
			, p2mp_p(&cogP2MP_p, false, ValueComposition::MultiPoint)            // (point)
			, p2mp_ps_ui32(&cogP2MP_ps, false, ValueComposition::MultiPoint)     // (point, sequence_rel)
			, p2mp_ps_ui64(&cogP2MP_ps, false, ValueComposition::MultiPoint)
			, p2mp_po(&cogP2MP_po, true, ValueComposition::MultiPoint)           // (point, ordinal)
			, p2mp_pso_ui32(&cogP2MP_pso, true, ValueComposition::MultiPoint)    // (point, sequence_rel, ordinal)
			, p2mp_pso_ui64(&cogP2MP_pso, true, ValueComposition::MultiPoint)

			, arc2segm(&cogArc2segm, DoCreateNextPoint | DoCreateNrOrgEntity)
			, arc2segm_uint64(&cogArc2segm_uint64, DoCreateNextPoint | DoCreateNrOrgEntity| CreateUInt64Domain)
			, seq2point(&cogS2P, DoCloseLast | DoCreateNrOrgEntity| DoCreateOrdinal)
			, seq2point_uint64(&cogS2P_uint64, DoCloseLast | DoCreateNrOrgEntity | DoCreateOrdinal | CreateUInt64Domain)
		{}

	};

	// the centre of the bounding box; not for unsigned points, see PolygonOperators
	template <typename T>
	struct CenterBoundOperator
	{
		UnaryAttrFuncOperator<CenterBoundFunc<T> > cb;

		CenterBoundOperator() : cb(&cogCB) {}
	};

	// the operators on arcs, for all point types
	template <typename P>
	struct ArcOperators
	{
	//Casted functions that result in scalars
		// Functors that return 0 for both empty and null sequences.
		// Each is registered twice (issue #1119): a binary form where the 2nd argument drives an
		// actual unit conversion (not just a label), and a unary form that auto-derives the result
		// unit from the geometry's coordinate system.
		MeasureConvertOperator<ArcLengthFunc<P> > arcLength;    MeasureAutoOperator<ArcLengthFunc<P> > arcLengthAuto;
		MeasureConvertOperator<MlsLengthFunc<P> > mlsLength;    MeasureAutoOperator<MlsLengthFunc<P> > mlsLengthAuto;

		DynaPointOperator<P>      dynaPoint1, dynaPoint2, dynaPoint3, dynaPoint4;
		DynaPointOperator<P>      dynaPoint1_64, dynaPoint2_64, dynaPoint3_64, dynaPoint4_64;

		ArcOperators()
			:	arcLength(&cogAL),     arcLengthAuto(&cogAL)
			,	mlsLength(&cogMLSL),   mlsLengthAuto(&cogMLSL)
			,	dynaPoint1(&cogDynaPoint,           DoCreateNrOrgEntity | DoCreateOrdinal)
			,	dynaPoint2(&cogDynaPointWithEnds,   DoCreateNrOrgEntity | DoCreateOrdinal | DoIncludeEndPoints)
			,	dynaPoint3(&cogDynaSegment,         DoCreateNextPoint | DoCreateNrOrgEntity | DoCreateOrdinal)
			,	dynaPoint4(&cogDynaSegmentWithEnds, DoCreateNextPoint | DoCreateNrOrgEntity | DoCreateOrdinal | DoIncludeEndPoints)
			,	dynaPoint1_64(&cogDynaPoint_uint64, DoCreateNrOrgEntity | DoCreateOrdinal | CreateUInt64Domain)
			,	dynaPoint2_64(&cogDynaPointWithEnds_uint64, DoCreateNrOrgEntity | DoCreateOrdinal | DoIncludeEndPoints | CreateUInt64Domain)
			,	dynaPoint3_64(&cogDynaSegment_uint64, DoCreateNextPoint | DoCreateNrOrgEntity | DoCreateOrdinal | CreateUInt64Domain)
			,	dynaPoint4_64(&cogDynaSegmentWithEnds_uint64, DoCreateNextPoint | DoCreateNrOrgEntity | DoCreateOrdinal | DoIncludeEndPoints | CreateUInt64Domain)
		{}

	};

	// The operators on polygons are there for signed coordinates only (#1456). They work with differences of coordinates, and
	// the area is negative for a polygon of which the points are in the wrong order; an unsigned type holds neither.
	template <typename P>
	struct PolygonOperators
	{
		// Functors that return Undefined for empty and null sequences
		UnaryAttrSpecialFuncOperator<CentroidFunc     <P> > centroid;
		UnaryAttrSpecialFuncOperator<MidFunc          <P> > mid;
		UnaryAttrSpecialFuncOperator<CentroidOrMidFunc<P> > centroidOrMid;

		// registered twice, as arc_length above
		MeasureConvertOperator<AreaFunc<P> > area;    MeasureAutoOperator<AreaFunc<P> > areaAuto;

		PointInPolygonOperator<P> pip;
		PointInRankedPolygonOperator<P, UInt8> pirpu8;
		PointInRankedPolygonOperator<P, UInt32> pirpu32;
		PointInRankedPolygonOperator<P, Int32>  pirpi32;
		PointInRankedPolygonOperator<P, Float32> pirpf32;
		PointInRankedPolygonOperator<P, Float64>  pirpf64;

		PointInAllPolygonsOperator<P> piap;

		PolygonOperators()
			:	centroid     (&cogCentroid)
			,	mid          (&cogMid)
			,	centroidOrMid(&cogCentroidOrMid)
			,	area(&cogAREA),        areaAuto(&cogAREA)
		{}
	};

	tl_oper::inst_tuple_templ<typelists::seq_points , SequenceOperators > seqOperPointInstances;
	tl_oper::inst_tuple_templ<typelists::num_objects, SequenceOperators > seqOperNumericInstances;
	tl_oper::inst_tuple_templ<typelists::seq_points , ArcOperators      > arcOperInstances;
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, PolygonOperators   > polygonOperInstances;
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, CenterBoundOperator> centerBoundPointInstances;
	tl_oper::inst_tuple_templ<typelists::num_objects,       CenterBoundOperator> centerBoundNumericInstances;
}

/******************************************************************************/

