// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ClcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "RtcTypeLists.h"

#include "vt/StringArray.h"
#include "vt/Conversions.h"
#include "mci/CompositeCast.h"
#include "set/VectorFunc.h"

#include "Unit.h"
#include "UnitClass.h"
#include "Param.h"
#include "DataItemClass.h"


#include "Prototypes.h"
#include "AggrFunc.h"
#include "AggrUniStructString.h"
#include "OperAccUni.h"
#include "OperRelUni.h"

// *****************************************************************************
//											Implementation of helper func
// *****************************************************************************

void InitOutput(sequence_traits<SharedStr>::seq_t& outputs, const length_finder_array& lengthFinderArray)
{
	assert(outputs.size() == lengthFinderArray.size());
	outputs.get_sa().data_reserve(lengthFinderArray.GetTotalLength() MG_DEBUG_ALLOCATOR_SRC("OperAccUniStr: outputs.get_sa().data_reserve()"));

	sequence_traits<SharedStr>::container_type::iterator
		outputsItr = outputs.begin(),
		outputsEnd = outputs.end();
	length_finder_array::const_iterator
		lengthFinderItr = lengthFinderArray.begin();

	while (outputsItr != outputsEnd)
		(outputsItr++)->resize_uninitialized(lengthFinderItr++->CurrPos() MG_DEBUG_ALLOCATOR_SRC("OperAttrStr.InitOutput")); // +1);
}



// *****************************************************************************
//											CLASSES
// *****************************************************************************

template <class TAcc1Func> 
struct OperAccTotUniStr : OperAccTotUni<TAcc1Func>
{
	OperAccTotUniStr(AbstrOperGroup* gr, bool valueMustBeDefined, TAcc1Func&& acc1Func = TAcc1Func())
		: OperAccTotUni<TAcc1Func>(gr, valueMustBeDefined, std::move(acc1Func))
	{}

	// Override Operator
	void Calculate(DataWriteHandle& res, const AbstrDataItem* arg1A, ArgRefs args, std::vector<ItemReadLock> readLocks) const override
	{
		auto arg1 = const_array_cast<typename OperAccTotUniStr::ValueType>(arg1A);
		assert(arg1);

		auto result = mutable_array_cast<typename OperAccTotUniStr::ResultValueType>(res);
		assert(result);

		Assign(result->GetDataWrite(no_tile, dms_rw_mode::write_only_all)[0], this->m_Acc1Func.InitialValue());

		// the _with_null forms are registered with valueMustBeDefined false, which was never read (CLC-A10)
		TAcc1Func acc1Func = this->m_Acc1Func;
		if constexpr (requires { acc1Func.SetWithNull(true); })
			acc1Func.SetWithNull(!this->m_ValueMustBeDefined);

		tile_id tn = arg1A->GetAbstrDomainUnit()->GetNrTiles();
		auto resultData = result->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto getTile = [arg1](tile_id t) { return arg1->GetTile(t); };
		if constexpr (requires { acc1Func.AccumulateTiles(resultData[0], tn, getTile); }) // the list forms (CLC-A20)
			acc1Func.AccumulateTiles(resultData[0], tn, getTile);
		else
			for (tile_id t = 0; t!=tn; ++t)
				acc1Func(resultData[0], getTile(t));
	}
};

// *****************************************************************************
//											asList
// *****************************************************************************

CommonOperGroup cogAsList("asList");

// the first value of a separator attribute was taken without a message, and an empty one was read past its end (CLC-A27)
static void CheckOneSeparator(SizeT nrSeparators)
{
	if (nrSeparators != 1)
		throwErrorF("asList", "the separator (2nd argument) must have one value, not {}", nrSeparators);
}

class OperAsListTot : public BinaryOperator
{
	typedef aslist_total         TAcc2Func;
	
	typedef DataArray<SharedStr> Arg1Type;
	typedef DataArray<SharedStr> Arg2Type;
	typedef DataArray<SharedStr> ResultType;
			
public:
	OperAsListTot() 
		: BinaryOperator(&cogAsList, ResultType::GetStaticClass(),
				Arg1Type::GetStaticClass(), Arg2Type::GetStaticClass()
			) 
	{}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 2);
		
		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = AsDataItem(args[1]);

		if (!resultHolder)
			resultHolder = CreateCacheDataItem(Unit<Void>::GetStaticClass()->CreateDefault(), arg1A->GetAbstrValuesUnit());

		if (mustCalc)
		{		
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);

			const Arg1Type* arg1 = const_array_cast<SharedStr>(arg1A);
			const Arg2Type* arg2 = const_array_cast<SharedStr>(arg2A);

			auto arg2Data = arg2->GetDataRead();
			CheckOneSeparator(arg2Data.size());

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res, dms_rw_mode::write_only_mustzero);

			ResultType* result = mutable_array_cast<SharedStr>(resLock);
			assert(result);

			auto resData  = result->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
			assert(resData .size() == 1);

			Arg2Type::const_reference arg2Value = arg2Data[0];
			ResultType::reference     resValue  = resData[0];

			unary_ser_aslist m_SerFunc(arg2Data[0]);

			aslist_total::accumulation_ref output = resValue;

			tile_id tn = arg1A->GetAbstrDomainUnit()->GetNrTiles();
			{
				InfiniteNullOutStreamBuff lengthFinderStreamBuff;
				for (tile_id t=0; t!=tn; ++t)
				{
					auto arg1Data = arg1->GetLockedDataRead(t);

					aggr1_total<unary_ser_aslist>(lengthFinderStreamBuff, arg1Data.begin(), arg1Data.end(), m_SerFunc);
				}
				output.resize_uninitialized(lengthFinderStreamBuff.CurrPos() MG_DEBUG_ALLOCATOR_SRC("AsListTot"));
			}
			ThrowingMemoOutStreamBuff outStr(ByteRange(begin_ptr( output ), end_ptr( output )));
			for (tile_id t=0; t!=tn; ++t)
			{
				auto arg1Data = arg1->GetLockedDataRead(t);
				aggr1_total<unary_ser_aslist>(outStr, arg1Data.begin(), arg1Data.end(), m_SerFunc);
			}
			resLock.Commit();
		}
		return true;
	}
};

// *****************************************************************************
//											asList partitioned
// *****************************************************************************


class AbstrOperAsListPart : public TernaryOperator
{
public:
	typedef DataArray<SharedStr> Arg1Type; // value vector
	typedef DataArray<SharedStr> Arg2Type; // separator
	typedef DataArray<SharedStr> ResultType;

	AbstrOperAsListPart() 
		: TernaryOperator(&cogAsList,
				ResultType::GetStaticClass(), 
				Arg1Type::GetStaticClass(), Arg2Type::GetStaticClass(), AbstrDataItem::GetStaticClass()
			)
	{}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 3);

		const AbstrDataItem* arg1A = AsDataItem(args[0]);
		const AbstrDataItem* arg2A = AsDataItem(args[1]);
		const AbstrDataItem* arg3A = AsDataItem(args[2]);
		assert(arg1A);
		assert(arg2A);
		assert(arg3A);

		const AbstrUnit* e1 = arg1A->GetAbstrDomainUnit();
		const AbstrUnit* e2 = arg2A->GetAbstrDomainUnit();
		const AbstrUnit* e3	= arg3A->GetAbstrDomainUnit();
		const AbstrUnit* p3	= arg3A->GetAbstrValuesUnit();

		e3->UnifyDomain(e1, "e3", "e1", UM_Throw);
		MG_PRECONDITION(p3);

		if (!resultHolder)
			resultHolder =
				CreateCacheDataItem(p3, 
					arg1A->GetAbstrValuesUnit(), 
					COMPOSITION(SharedStr)
				);
		if (mustCalc)
		{
			DataReadLock arg1Lock(arg1A);
			DataReadLock arg2Lock(arg2A);
			DataReadLock arg3Lock(arg3A);

			AbstrDataItem* res = AsDataItem(resultHolder.GetNew());
			DataWriteLock resLock(res, dms_rw_mode::write_only_mustzero);

			Calculate(resLock, arg1A, arg2A, arg3A);
			resLock.Commit();
		}
		return true;
	}
	virtual void Calculate(DataWriteHandle& res, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A, const AbstrDataItem* arg3A) const = 0;
};

class OperAsListPart : public AbstrOperAsListPart
{
	typedef aslist_partial              TAcc2Func;
	typedef TAcc2Func::accumulation_seq AccumulationSeq;
	typedef TAcc2Func::dms_result_type  ResultValueType;
	typedef DataArray<ResultValueType>  ResultType;
			
public:
	OperAsListPart()
	{
		assert(ResultType::GetStaticClass() == GetResultClass());
	}

	void Calculate(DataWriteHandle& res, const AbstrDataItem* arg1A, const AbstrDataItem* arg2A, const AbstrDataItem* arg3A) const override
	{
		assert(arg3A);

		auto arg2Data = const_array_cast<SharedStr>(arg2A)->GetDataRead(); // no tiles, data locked by base class.

		CheckOneSeparator(arg2Data.size());

		CalcOperAccPartUniSer< aslist_partial>(res, arg1A, arg3A, aslist_partial(arg2Data[0]));
	}
};


// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************

#include "AggrUniStructNum.h"

namespace 
{
	CommonOperGroup cogAsExprList("asExprList");
	CommonOperGroup cogAsItemList("asItemList");
	CommonOperGroup cogAsExprListWN("asExprList_with_null");
	CommonOperGroup cogAsItemListWN("asItemList_with_null");


	tl_oper::inst_tuple<typelists::num_objects, tl::bind_placeholders<OperAccTotUniStr, asexprlist_total <ph::_1>>> s_AsExprListT(&cogAsExprList, true);
	tl_oper::inst_tuple<typelists::num_objects, tl::bind_placeholders<OperAccTotUniStr, asexprlist_total <ph::_1>>> s_AsExprListWNT(&cogAsExprListWN, false);

	OperAccTotUniStr<asexprlist_total<SharedStr>> f1(&cogAsExprList, true);
	OperAccTotUniStr<asitemlist_total<SharedStr>> f2(&cogAsItemList, true);
	OperAccTotUniStr<asexprlist_total<SharedStr>> f1WN(&cogAsExprListWN, false);
	OperAccTotUniStr<asitemlist_total<SharedStr>> f2WN(&cogAsItemListWN, false);
	OperAccTotUniStr<min_total_best<SharedStr>> f3(&cog_Min, true);
	OperAccTotUniStr<max_total_best<SharedStr>> f4(&cog_Max, true);
	OperAccTotUniStr<first_total_best<SharedStr>> f5(&cog_First, true);
	OperAccTotUniStr<last_total_best<SharedStr>> f6(&cog_Last, true);

//	OPERPART_NUMB_INSTANTIATION  (OperAccPartUniSer, asexprlist_partial, cogAsExprList);
	tl_oper::inst_tuple<typelists::num_objects, tl::bind_placeholders<OperAccPartUniSer, asexprlist_partial<ph::_1>>> s_AsExprListPartNum  (&cogAsExprList, true);
	tl_oper::inst_tuple<typelists::num_objects, tl::bind_placeholders<OperAccPartUniSer, asexprlist_partial<ph::_1>>> s_AsExprListPartNumWN(&cogAsExprListWN, false);

	OperAccPartUniSer<asexprlist_partial   <SharedStr> > s_AsExprListPart(&cogAsExprList, true);
	OperAccPartUniSer<asitemlist_partial   <SharedStr> > s_AsItemListPart(&cogAsItemList, true);
	OperAccPartUniSer<asexprlist_partial   <SharedStr> > s_AsExprListPartWN(&cogAsExprListWN, false);
	OperAccPartUniSer<asitemlist_partial   <SharedStr> > s_AsItemListPartWN(&cogAsItemListWN, false);
	OperAccPartUniDirect<min_partial_best  <SharedStr> > s_MinStrPart(&cog_Min, true);
	OperAccPartUniDirect<max_partial_best  <SharedStr> > s_MaxStrPart(&cog_Max, true);
	OperAccPartUniDirect<first_partial_best<SharedStr> > s_FirstStrPart(&cog_First, true);
	OperAccPartUniDirect<last_partial_best <SharedStr> > s_LastStrPart(&cog_Last, true);

	OperAsListTot alt;
//	OperAsListPart<UInt32> alpui32(cogAsList);
	
	OperAsListPart aoalp;
}
