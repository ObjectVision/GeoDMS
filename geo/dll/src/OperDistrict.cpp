// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "SpatialAnalyzer.h"

#include "dbg/debug.h"
#include "dbg/SeverityType.h"
#include "vt/Conversions.h"
#include "geom/Point.h"
#include "mci/CompositeCast.h"
#include "ptr/OwningPtrSizedArray.h"
#include "ser/AsString.h"

#include "Param.h"
#include "DataItemClass.h"
#include "DataArray.h"
#include "Unit.h"
#include "UnitClass.h"
#include "DataArrayValue.h"

// *****************************************************************************
//											Districting
// *****************************************************************************
//
// A district is a maximal set of cells with the same defined value that are connected through their
// 4 neighbours, or through their 8 neighbours when rule8 is set. Districts are numbered from 0 in the
// row-major order of their first cell; cells with an undefined value get no district.
//
// Each row is cut into runs: maximal sequences of cells with the same value. Runs of adjacent rows
// that have the same value and touch (overlapping columns, or with rule8 also diagonally) are joined
// with union-find. Strips of rows are labelled in parallel, after which the runs on both sides of each
// strip border are joined. A root is always the run with the lowest index of its set, so that a final
// pass over the runs in row-major order meets each district at its first cell, as the earlier flood
// fill did, and numbers it there.

namespace {

	// the grid is split into strips of rows of at least this many cells, which are labelled as parallel tasks
	constexpr SizeT DISTRICT_MIN_CELLS_PER_STRIP = SizeT(1) << 20;

	template <typename RunIndex>
	RunIndex FindRootRun(RunIndex* parent, RunIndex i)
	{
		while (parent[i] != i)
		{
			parent[i] = parent[parent[i]]; // path halving; keeps parent[i] <= i
			i = parent[i];
		}
		return i;
	}

	template <typename RunIndex>
	void UniteRuns(RunIndex* parent, RunIndex a, RunIndex b)
	{
		a = FindRootRun(parent, a);
		b = FindRootRun(parent, b);
		if (a < b)
			parent[b] = a;
		else if (b < a)
			parent[a] = b;
	}

	template <typename T, typename D, typename RunIndex>
	D DistrictingImpl(UGrid<const T> input, UGrid<D> output, bool rule8)
	{
		const UCoordType nrRows = input.GetSize().Row();
		const UCoordType nrCols = input.GetSize().Col();
		assert(nrRows > 0 && nrCols > 0);

		const auto inputData = input.GetDataPtr();
		const auto outputData = output.GetDataPtr();
		auto value = [inputData, nrCols](UCoordType row, UCoordType col) -> T { return inputData[SizeT(row) * nrCols + col]; };

		const SizeT nrCells = SizeT(nrRows) * nrCols;
		const SizeT nrStrips = std::max<SizeT>(1, std::min<SizeT>(nrRows, nrCells / DISTRICT_MIN_CELLS_PER_STRIP));
		auto stripFirstRow = [nrRows, nrStrips](SizeT s) -> UCoordType { return UCoordType(s * nrRows / nrStrips); };

		// count the runs of each row
		std::vector<SizeT> rowRunStart(SizeT(nrRows) + 1, 0);
		parallel_for<SizeT>(nrStrips, [&](SizeT s)
			{
				for (UCoordType row = stripFirstRow(s), rowEnd = stripFirstRow(s + 1); row != rowEnd; ++row)
				{
					SizeT nrRuns = 1;
					T prev = value(row, 0);
					for (UCoordType col = 1; col != nrCols; ++col)
					{
						T curr = value(row, col);
						if (curr != prev)
						{
							++nrRuns;
							prev = curr;
						}
					}
					rowRunStart[SizeT(row) + 1] = nrRuns;
				}
			});
		for (SizeT row = 0; row != nrRows; ++row)
			rowRunStart[row + 1] += rowRunStart[row];
		const SizeT nrRuns = rowRunStart[nrRows];

		OwningPtrSizedArray<UCoordType> runFirstCol(nrRuns, dont_initialize MG_DEBUG_ALLOCATOR_SRC("district: runFirstCol"));
		OwningPtrSizedArray<RunIndex>   runParent  (nrRuns, dont_initialize MG_DEBUG_ALLOCATOR_SRC("district: runParent"));
		const auto firstCol = runFirstCol.begin();
		const auto parent   = runParent.begin();

		auto runEndCol = [&](SizeT run, SizeT rowRunEnd) -> SizeT { return run + 1 < rowRunEnd ? firstCol[run + 1] : nrCols; };

		// joins the runs of row-1 and row that have the same defined value and touch
		const SizeT diagonal = rule8 ? 1 : 0;
		auto joinWithRowAbove = [&](UCoordType row)
			{
				assert(row > 0);
				SizeT a = rowRunStart[row - 1], aEnd = rowRunStart[row], bEnd = rowRunStart[SizeT(row) + 1];
				for (SizeT b = aEnd; b != bEnd; ++b)
				{
					SizeT bFirst = firstCol[b], bEndCol = runEndCol(b, bEnd);
					T bValue = value(row, bFirst);
					if (!IsBitValueOrDefined(bValue))
						continue;
					while (runEndCol(a, aEnd) + diagonal <= bFirst) // the last run of a row ends at nrCols, so a stays below aEnd
						++a;
					for (SizeT j = a; j != aEnd && firstCol[j] < bEndCol + diagonal; ++j)
						if (value(row - 1, firstCol[j]) == bValue)
							UniteRuns<RunIndex>(parent, RunIndex(j), RunIndex(b));
				}
			};

		// label the runs of each strip; a task writes only the runs of its own rows
		parallel_for<SizeT>(nrStrips, [&](SizeT s)
			{
				UCoordType firstRow = stripFirstRow(s), rowEnd = stripFirstRow(s + 1);
				for (UCoordType row = firstRow; row != rowEnd; ++row)
				{
					SizeT run = rowRunStart[row];
					firstCol[run] = 0;
					parent[run] = RunIndex(run);
					T prev = value(row, 0);
					for (UCoordType col = 1; col != nrCols; ++col)
					{
						T curr = value(row, col);
						if (curr != prev)
						{
							++run;
							firstCol[run] = col;
							parent[run] = RunIndex(run);
							prev = curr;
						}
					}
					assert(run + 1 == rowRunStart[SizeT(row) + 1]);
					if (row != firstRow)
						joinWithRowAbove(row);
				}
			});

		// join the strips
		for (SizeT s = 1; s < nrStrips; ++s)
			joinWithRowAbove(stripFirstRow(s));

		// number the districts in the order of their first run; parent[run] <= run, and every run before
		// this one already holds its district number
		SizeT nrDistricts = 0;
		for (UCoordType row = 0; row != nrRows; ++row)
			for (SizeT run = rowRunStart[row], runEnd = rowRunStart[SizeT(row) + 1]; run != runEnd; ++run)
			{
				if (!IsBitValueOrDefined(value(row, firstCol[run])))
					continue;
				RunIndex p = parent[run];
				if (p == run)
				{
					// the id after the largest one is the null value (255 for uint8)
					if (nrDistricts > SizeT(MAX_VALUE(D)))
						throwErrorF("district", "number of found districts exceeds the maximum of the chosen district operator that stores only {} bytes per cell", sizeof(D));
					parent[run] = RunIndex(nrDistricts++);
				}
				else
					parent[run] = parent[p];
			}

		// write the district number of each run into its cells
		parallel_for<SizeT>(nrStrips, [&](SizeT s)
			{
				for (UCoordType row = stripFirstRow(s), rowEnd = stripFirstRow(s + 1); row != rowEnd; ++row)
				{
					auto rowOutput = outputData + SizeT(row) * nrCols;
					for (SizeT run = rowRunStart[row], runEnd = rowRunStart[SizeT(row) + 1]; run != runEnd; ++run)
					{
						SizeT first = firstCol[run], last = runEndCol(run, runEnd);
						if (IsBitValueOrDefined(value(row, first)))
							std::fill(rowOutput + first, rowOutput + last, D(parent[run]));
						else
							fast_undefine(rowOutput + first, rowOutput + last);
					}
				}
			});
		return D(nrDistricts);
	}

	template <typename T, typename D>
	D Districting(UGrid<const T> input, UGrid<D> output, bool rule8)
	{
		assert(input.GetSize() == output.GetSize());
		if (input.size() < SizeT(MAX_VALUE(UInt32)))
			return DistrictingImpl<T, D, UInt32>(input, output, rule8);
		return DistrictingImpl<T, D, UInt64>(input, output, rule8);
	}
}

// *****************************************************************************
//											DistrictOperator
// *****************************************************************************

static StaticLateTokenID s_Districts("Districts");

template <typename T, typename R = UInt32>
struct DistrictOperator : public UnaryOperator
{
	using district_type = R;
	using ArgType = DataArray<T>;
	using ResultUnitType = Unit<district_type>;
	using ResultSubType = DataArray<district_type>;
			
	bool m_Use8Neighbours;

	DistrictOperator(AbstrOperGroup& og, bool use8Neighbours)
		:	UnaryOperator(&og, ResultUnitType::GetStaticClass(), ArgType::GetStaticClass()) 
		, m_Use8Neighbours(use8Neighbours)
	{}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		MG_PRECONDITION(args.size() == 1);

		const AbstrDataItem* inputGridA = debug_cast<const AbstrDataItem*>(args[0]);
		assert(inputGridA);

		const AbstrUnit* domain = inputGridA->GetAbstrDomainUnit();
		MG_CHECK(domain);
		if (domain->GetValueType()->GetNrDims() != 2)
			throwErrorD("district", "domain of input grid-data is not a raster");

		auto resUnit_owner = ResultUnitType::GetStaticClass()->CreateResultUnit(resultHolder.GetNew()); auto resUnit = resUnit_owner.get();
		resUnit->SetTSF(TSF_Categorical);

		assert(resUnit);

		AbstrDataItem* resSub = CreateDataItem(resUnit, s_Districts, domain, resUnit).get(); // owned by resUnit
		assert(resSub);

		assert(resSub->GetAbstrDomainUnit() == domain);

		if (mustCalc)
		{
			DataReadLock arg1Lock(inputGridA);
			const ArgType* inputGrid = debug_cast<const ArgType*>(inputGridA->GetCurrRefObj().get());
			assert(inputGrid);

			auto resLockUnique = CreateHeapTileArrayV<district_type>(inputGrid->GetTiledRangeData().get(), nullptr, false MG_DEBUG_ALLOCATOR_SRC("OperDistrict: resLock"));
			auto resLock = MakeSharedForNewlyCreatedObject(resLockUnique.release());

			district_type nrDistricts = 0;

			auto inputVec  = inputGrid->GetDataRead();
			// write_only_all: Districting() fills every cell when the rect is non-empty, and an empty rect
			// means a zero-length result. The tile functor above is created with mustClear=false, so the
			// mustzero request could never have been honoured.
			auto outputVec = resLock->GetDataWrite(no_tile, dms_rw_mode::write_only_all);

			IRect rect = domain->GetRangeAsIRect();
			if (!rect.empty())
			{
				assert(Left(rect) < Right(rect));
				assert(Top(rect) < Bottom(rect));
				assert(inputVec.size() == Cardinality(rect));
				assert(outputVec.size() == Cardinality(rect));

				UGrid<const typename ArgType::value_type> input(Size(rect), inputVec.begin());
				UGrid<typename ResultSubType::value_type> output(input.GetSize(), outputVec.begin());

				nrDistricts = Districting(input, output, this->m_Use8Neighbours);
			}
			auto resultUnit = debug_cast<ResultUnitType*>(std::move(resUnit));
			assert(resultUnit);
			resultUnit->SetRange(typename Unit<R>::range_t(0, nrDistricts));

			resLock->InitValueRangeData( resultUnit->m_RangeDataPtr );
			resSub->m_DataObject = resLock.get();
		}
		resultHolder = resUnit;
		return true;
	}
};

// *****************************************************************************
//											DiversityOperator
// *****************************************************************************

CommonOperGroup cogDiversity("diversity");

template <typename T>
class DiversityOperator : public TernaryOperator
{
	typedef DataArray<T>      Arg1Type; // inputGrid (SPoint)
	typedef DataArray<UInt16> Arg2Type; // radius    (void)
	typedef DataArray<UInt16> Arg3Type; // isCircle  (void)
	typedef Unit<T>           ResultUnitType;
	typedef DataArray<T>      ResultType;
			
public:
	DiversityOperator()
		:	TernaryOperator(&cogDiversity, 
				ResultType::GetStaticClass(), 
				Arg1Type::GetStaticClass(), 
				Arg2Type::GetStaticClass(), 
				Arg3Type::GetStaticClass()
			) 
	{}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 3);

		const AbstrDataItem* inputGridA= debug_cast<const AbstrDataItem*>(args[0]);
		const AbstrDataItem* radiusA   = debug_cast<const AbstrDataItem*>(args[1]);
		const AbstrDataItem* isCircleA = debug_cast<const AbstrDataItem*>(args[2]);

		const AbstrUnit* domain = inputGridA->GetAbstrDomainUnit();
		const ResultUnitType* values = debug_cast<const ResultUnitType*>(inputGridA->GetAbstrValuesUnit());
		dms_assert(domain);
		dms_assert(values);

		checked_domain<Void>(radiusA, "a1");
		checked_domain<Void>(isCircleA, "a2");

		if (!resultHolder)
			resultHolder = CreateCacheDataItem(domain, values, COMPOSITION(T));

		if (mustCalc)
		{
			DataReadLock arg1Lock(inputGridA);
			const Arg1Type* inputGrid = debug_cast<const Arg1Type*>(inputGridA->GetCurrRefObj().get());
			assert(inputGrid);

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res);

			ResultType* result= mutable_array_cast<T>(resLock);

			auto inputVec  = inputGrid->GetDataRead();
			// write_only_all: Diversity() fills every cell when the rect is non-empty, and an empty rect
			// means a zero-length result; the lock above is write_only_all so mustzero was a no-op.
			auto outputVec = result   ->GetDataWrite(no_tile, dms_rw_mode::write_only_all);
		
			Range<T> range = values->GetRange();
			assert(range.first < range.second);

			IRect rect = domain->GetRangeAsIRect();
			if (!rect.empty())
			{
				assert(rect.first.first < rect.second.first);
				assert(rect.first.second < rect.second.second);
				assert(inputVec.size() == Cardinality(rect));
				assert(outputVec.size() == Cardinality(rect));

				UGrid<const typename Arg1Type::value_type> input(Size(rect), inputVec.begin());
					UGrid<      typename Arg1Type::value_type> output(input.GetSize(), outputVec.begin());

					Diversity(
						input,
						range,
						GetCurrValue<typename Arg2Type::value_type>(radiusA, 0),
						GetCurrValue<typename Arg3Type::value_type>(isCircleA, 0),
						output
				);
			}
			resLock.Commit();
		}
		return true;
	}
};

CommonOperGroup cogDistrict("district");
CommonOperGroup cogDistrict4("district_4");
CommonOperGroup cogDistrict8("district_8");

CommonOperGroup cogDistrict_uint8("district_uint8");
CommonOperGroup cogDistrict4_uint8("district_4_uint8");
CommonOperGroup cogDistrict8_uint8("district_8_uint8");

CommonOperGroup cogDistrict_uint16("district_uint16");
CommonOperGroup cogDistrict4_uint16("district_4_uint16");
CommonOperGroup cogDistrict8_uint16("district_8_uint16");

CommonOperGroup cogDistrict_uint32("district_uint32");
CommonOperGroup cogDistrict4_uint32("district_4_uint32");
CommonOperGroup cogDistrict8_uint32("district_8_uint32");

CommonOperGroup cogDistrict_uint64("district_uint64");
CommonOperGroup cogDistrict4_uint64("district_4_uint64");
CommonOperGroup cogDistrict8_uint64("district_8_uint64");


// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************

namespace
{
	template <typename R>
	struct DistrictOperators
	{
		DistrictOperators(AbstrOperGroup& og, bool use8Neighbours)
		: distrUInt32(og, use8Neighbours)
		, distrUInt16(og, use8Neighbours)
		, distrUInt8 (og, use8Neighbours)
		, distrBool  (og, use8Neighbours)
		{
			og.SetBetterNotInMetaScripting();
		}

		DistrictOperator <UInt32, R>  distrUInt32;
		DistrictOperator <UInt16, R>  distrUInt16;
		DistrictOperator <UInt8 , R>  distrUInt8;
		DistrictOperator <Bool  , R>  distrBool;
	};


	DistrictOperators <UInt32>  distr(cogDistrict, false), distr4(cogDistrict4, false), distr8(cogDistrict8, true);
	DistrictOperators <UInt8 >  distr_UInt8 (cogDistrict_uint8 , false), distr4_UInt8 (cogDistrict4_uint8 , false), distr8_uint8 (cogDistrict8_uint8 , true);
	DistrictOperators <UInt16>  distr_UInt16(cogDistrict_uint16, false), distr4_UInt16(cogDistrict4_uint16, false), distr8_uint16(cogDistrict8_uint16, true);
	DistrictOperators <UInt32>  distr_UInt32(cogDistrict_uint32, false), distr4_UInt32(cogDistrict4_uint32, false), distr8_uint32(cogDistrict8_uint32, true);
	DistrictOperators <UInt64>  distr_UInt64(cogDistrict_uint64, false), distr4_UInt64(cogDistrict4_uint64, false), distr8_uint64(cogDistrict8_uint64, true);

	DiversityOperator<UInt32>  divUInt32;
	DiversityOperator<UInt8>   divUInt8;
}

/******************************************************************************/

