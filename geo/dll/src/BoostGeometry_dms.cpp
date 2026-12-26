// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// The dms_ backend of the shared operator machinery in BoostGeometryImpl.h: dms_minkowski_sum,
// dms_minkowski_difference and the dms_buffer operators, which assemble their result per element
// from the pieces of DmsMinkowski.h in one sweep of DMS_Traits.h instead of with a geometry
// library, and the dms_simplify operators of DmsSimplify.h. They accept a polygon argument that is
// not a valid polygon.
//
// The rest of the dms_ family: the four Boolean operators in PolygonOper.cpp, and dms_polygon,
// dms_union_polygon, their split_ variants, dms_overlay_polygon and dms_polygon_connectivity in
// BoostPolygon.cpp, each next to the machinery it plugs into.

#include "BoostGeometryImpl.h"
#include "DmsSimplify.h"

#include <span>

static CommonOperGroup grDmsMinkowskiSum("dms_minkowski_sum", oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsMinkowskiDifference("dms_minkowski_difference", oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsBuffer_point        ("dms_buffer_point",         oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsBuffer_multi_point  ("dms_buffer_multi_point",   oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsBuffer_linestring   ("dms_buffer_linestring",    oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsBuffer_multi_polygon("dms_buffer_multi_polygon", oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsBuffer              ("dms_buffer",               oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsSimplify_linestring   ("dms_simplify_linestring",    oper_policy::better_not_in_meta_scripting);
static CommonOperGroup grDmsSimplify_multi_polygon("dms_simplify_multi_polygon", oper_policy::better_not_in_meta_scripting);

namespace
{
	// Both signatures of issue #917, as the other four backends register them: (geometry, kernel)
	// with the kernel as a polygon argument, and (geometry, size, variant) with one of the named
	// shapes. Convex kernels only (#1301).
	template <typename P> using DmsMinkowskiSumKernel  = MinkowskiKernelOperator<P, geometry_library::dms, false>;
	template <typename P> using DmsMinkowskiDiffKernel = MinkowskiKernelOperator<P, geometry_library::dms, true >;
	template <typename P> using DmsMinkowskiSumNamed   = MinkowskiNamedOperator <P, geometry_library::dms, false>;
	template <typename P> using DmsMinkowskiDiffNamed  = MinkowskiNamedOperator <P, geometry_library::dms, true >;

	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsMinkowskiSumKernel > dmsMinkowskiSumKernelOperators (grDmsMinkowskiSum);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsMinkowskiDiffKernel> dmsMinkowskiDiffKernelOperators(grDmsMinkowskiDifference);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsMinkowskiSumNamed  > dmsMinkowskiSumNamedOperators  (grDmsMinkowskiSum,        "dms_minkowski_difference");
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsMinkowskiDiffNamed > dmsMinkowskiDiffNamedOperators (grDmsMinkowskiDifference, "dms_minkowski_sum");

	// The buffers (#1302, #1344), each with the arguments of its geos_ counterpart: a geometry, a
	// distance and a uint8, the last two each a parameter or one per element. The points are placed as
	// GEOS places them (see DmsMinkowski.h), so that a configuration can switch between the two families
	// with the same arguments. That includes what the uint8 means: for a polygon GEOS takes it as the
	// number of segments per quarter circle, and for the other three it is the number of points of a full
	// circle, of which GEOS gets a quarter, rounded up.
	inline UInt8 QuadrantSegments(UInt8 pointsPerCircle) { return UInt8((pointsPerCircle + 3) / 4); }

	// The elements of a tile: bufferElement(worker, result, i, distance, n) for each.
	template <typename P, typename BufferElement>
	void DmsBufferTile(const AbstrOperGroup* gr, AbstrDataObject* resObj
		, bool e2IsVoid, const AbstrDataItem* bufDistItem, Float64 bufferDistance
		, bool e3IsVoid, const AbstrDataItem* ppcItem, UInt8 pointsPerCircle
		, tile_id t, Timer& processTimer, CharPtr itemRef, BufferElement&& bufferElement)
	{
		using PolygonType = typename sequence_traits<P>::container_type;

		auto distData = e2IsVoid ? DataArray<Float64>::locked_cseq_t{} : const_array_cast<Float64>(bufDistItem)->GetTile(t);
		auto ppcData  = e3IsVoid ? DataArray<UInt8  >::locked_cseq_t{} : const_array_cast<UInt8  >(ppcItem)->GetTile(t);
		auto resData = mutable_array_cast<PolygonType>(resObj)->GetWritableTile(t);

		SizeT n = resData.size();
		CharPtr operName = gr->GetNameStr();
		dms_overlay::dms_minkowski_tile<P>(resData, n, operName
			, [&](dms_overlay::DmsMinkowskiWorker<P>& w, SizeT i, dms_overlay::dms_polygon_t<P>& result)
			{
				bufferElement(w, result, i
					, e2IsVoid ? bufferDistance  : distData[i]
					, e3IsVoid ? pointsPerCircle : ppcData[i]
				);
			}
			, [&](SizeT nrDone)
			{
				if (processTimer.PassedSecs())
					reportF(SeverityTypeID::ST_MajorTrace, "{}{}: processed {} / {} sequences of tile {} / {}"
						, itemRef
						, operName
						, AsString(nrDone), AsString(n)
						, AsString(t), AsString(resObj->GetTiledRangeData()->GetNrTiles())
					);
			}
		);
	}

	template <typename P>
	struct DmsBufferPointOperator : AbstrBufferOperator
	{
		using PolygonType = typename sequence_traits<P>::container_type;

		DmsBufferPointOperator(AbstrOperGroup& gr)
			: AbstrBufferOperator(gr, ValueComposition::Single, DataArray<PolygonType>::GetStaticClass(), DataArray<P>::GetStaticClass())
		{}

		void Calculate(AbstrDataObject* resObj, const AbstrDataItem* pointItem
			, bool e2IsVoid, const AbstrDataItem* bufDistItem, Float64 bufferDistance
			, bool e3IsVoid, const AbstrDataItem* ppcItem, UInt8 pointsPerCircle
			, tile_id t, Timer& processTimer, CharPtr itemRef) const override
		{
			auto pointData = const_array_cast<P>(pointItem)->GetTile(t);
			DmsBufferTile<P>(GetGroup(), resObj, e2IsVoid, bufDistItem, bufferDistance, e3IsVoid, ppcItem, pointsPerCircle, t, processTimer, itemRef
				, [&](auto& w, auto& result, SizeT i, Float64 distance, UInt8 ppc)
				{
					const P p = pointData[i];
					dms_overlay::dms_buffer_multi_point<P>(w, result, std::span<const P>(&p, 1), distance, QuadrantSegments(ppc));
				}
			);
		}
	};

	// The other three, by composition: fixed for the operator that names it, and that of the argument for
	// dms_buffer, whose VC is Unknown.
	template <typename P, ValueComposition VC>
	struct DmsBufferSequenceOperator : AbstrBufferOperator
	{
		using PolygonType = typename sequence_traits<P>::container_type;
		using Arg1Type = DataArray<PolygonType>;

		DmsBufferSequenceOperator(AbstrOperGroup& gr)
			: AbstrBufferOperator(gr, VC, Arg1Type::GetStaticClass())
		{}

		void Calculate(AbstrDataObject* resObj, const AbstrDataItem* geometryItem
			, bool e2IsVoid, const AbstrDataItem* bufDistItem, Float64 bufferDistance
			, bool e3IsVoid, const AbstrDataItem* ppcItem, UInt8 pointsPerCircle
			, tile_id t, Timer& processTimer, CharPtr itemRef) const override
		{
			ValueComposition vc = VC == ValueComposition::Unknown ? geometryItem->GetValueComposition() : VC;
			if (vc != ValueComposition::Polygon && vc != ValueComposition::Sequence && vc != ValueComposition::MultiPoint)
				GetGroup()->throwOperErrorF("unsupported ValueComposition '{}' of the first argument; expected polygon, arc, multipoint or point geometry"
					, GetValueCompositionID(vc));

			auto geometryData = const_array_cast<PolygonType>(geometryItem)->GetTile(t);
			DmsBufferTile<P>(GetGroup(), resObj, e2IsVoid, bufDistItem, bufferDistance, e3IsVoid, ppcItem, pointsPerCircle, t, processTimer, itemRef
				, [&](auto& w, auto& result, SizeT i, Float64 distance, UInt8 ppc)
				{
					if (vc == ValueComposition::Polygon)
						dms_overlay::dms_buffer<P>(w, result, geometryData[i], distance, ppc); // segments per quarter circle; a negative distance erodes
					else if (vc == ValueComposition::Sequence)
						dms_overlay::dms_buffer_linestring<P>(w, result, geometryData[i], distance, QuadrantSegments(ppc));
					else
						dms_overlay::dms_buffer_multi_point<P>(w, result, geometryData[i], distance, QuadrantSegments(ppc));
				}
			);
		}
	};

	template <typename P> using DmsBufferMultiPointOperator   = DmsBufferSequenceOperator<P, ValueComposition::MultiPoint>;
	template <typename P> using DmsBufferLinestringOperator   = DmsBufferSequenceOperator<P, ValueComposition::Sequence>;
	template <typename P> using DmsBufferMultiPolygonOperator = DmsBufferSequenceOperator<P, ValueComposition::Polygon>;
	template <typename P> using DmsBufferAnyOperator          = DmsBufferSequenceOperator<P, ValueComposition::Unknown>;

	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferPointOperator       > dmsBufferPointOperators       (grDmsBuffer_point);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferMultiPointOperator  > dmsBufferMultiPointOperators  (grDmsBuffer_multi_point);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferLinestringOperator  > dmsBufferLinestringOperators  (grDmsBuffer_linestring);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferMultiPolygonOperator> dmsBufferMultiPolygonOperators(grDmsBuffer_multi_polygon);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferAnyOperator         > dmsBufferAnyOperators         (grDmsBuffer);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsBufferPointOperator       > dmsBufferAnyPointOperators    (grDmsBuffer);

	// dms_simplify_linestring(arcs, tolerance) and dms_simplify_multi_polygon(polygons, tolerance), with
	// the arguments and the results of their geos_ counterparts (#1344, see DmsSimplify.h).
	template <typename P>
	struct DmsSimplifyLinestringOperator : AbstrSimplifyOperator
	{
		using PolygonType = typename sequence_traits<P>::container_type;

		DmsSimplifyLinestringOperator(AbstrOperGroup& gr)
			: AbstrSimplifyOperator(gr, ValueComposition::Sequence, DataArray<PolygonType>::GetStaticClass())
		{}

		void Calculate(AbstrDataObject* resObj, const AbstrDataItem* lineItem, Float64 maxError, tile_id t) const override
		{
			auto lineData = const_array_cast<PolygonType>(lineItem)->GetTile(t);
			auto resData = mutable_array_cast<PolygonType>(resObj)->GetWritableTile(t);
			assert(lineData.size() == resData.size());

			dms_overlay::DmsSimplifyScratch scratch;
			for (SizeT i = 0, n = lineData.size(); i != n; ++i)
				dms_overlay::dms_simplify_linestring(scratch, resData[i], lineData[i], maxError);
		}
	};

	template <typename P>
	struct DmsSimplifyMultiPolygonOperator : AbstrSimplifyOperator
	{
		using PolygonType = typename sequence_traits<P>::container_type;

		DmsSimplifyMultiPolygonOperator(AbstrOperGroup& gr)
			: AbstrSimplifyOperator(gr, ValueComposition::Polygon, DataArray<PolygonType>::GetStaticClass())
		{}

		void Calculate(AbstrDataObject* resObj, const AbstrDataItem* polyItem, Float64 maxError, tile_id t) const override
		{
			auto polyData = const_array_cast<PolygonType>(polyItem)->GetTile(t);
			auto resData = mutable_array_cast<PolygonType>(resObj)->GetWritableTile(t);
			assert(polyData.size() == resData.size());

			using worker_t = dms_overlay::DmsSimplifyWorker<P>;
			dms_overlay::dms_minkowski_tile<P, worker_t>(resData, polyData.size(), GetGroup()->GetNameStr()
				, [&](worker_t& w, SizeT i, dms_overlay::dms_polygon_t<P>& result)
				{
					dms_overlay::dms_simplify_polygon<P>(w, result, polyData[i], maxError);
				}
				, [](SizeT) {}
			);
		}
	};

	tl_oper::inst_tuple_templ<typelists::points, DmsSimplifyLinestringOperator  > dmsSimplifyLinestringOperators  (grDmsSimplify_linestring);
	tl_oper::inst_tuple_templ<typelists::seq_signed_points, DmsSimplifyMultiPolygonOperator> dmsSimplifyMultiPolygonOperators(grDmsSimplify_multi_polygon);
}
