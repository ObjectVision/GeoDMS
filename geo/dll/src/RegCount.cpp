// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "RtcTypeLists.h"
#include "act/any.h"
#include "utl/TypeListOper.h"

#include "OperationContext.h"
#include "TreeItemClass.h"
#include "Unit.h"
#include "UnitClass.h"
#include "UnitCreators.h"

// *****************************************************************************
//                            RegCountOperator
// an operator that computes the 27 pcounts of the design map in one go.
//	reg_count<K>: (
//		tekenkaart: GRID->K; 
//		naam: K->STRING;
//		regiogridcontainer: { regio[i]: GRID->R[I] }; 
//		indelingen: K->regio[I]
//	): { naam[K]: R[ I[K] ] -> #GRID }
// *****************************************************************************

#include "DataLockContainers.h"
#include "UnitProcessor.h"
#include "IndexGetterCreator.h"

namespace 
{

oper_arg_policy oap_regCount[4] = { 
	oper_arg_policy::calc_as_result,
	oper_arg_policy::calc_always,
	oper_arg_policy::subst_with_subitems,
	oper_arg_policy::calc_always
};

SpecialOperGroup sog_regCount  ("reg_count"       , 4, oap_regCount, oper_policy::better_not_in_meta_scripting);
SpecialOperGroup sog_regCount32("reg_count_uint32", 4, oap_regCount, oper_policy::better_not_in_meta_scripting);
SpecialOperGroup sog_regCount16("reg_count_uint16", 4, oap_regCount, oper_policy::better_not_in_meta_scripting);
SpecialOperGroup sog_regCount8 ("reg_count_uint8" , 4, oap_regCount, oper_policy::better_not_in_meta_scripting);

typedef UInt32 ActorTypeIndex;
typedef SizeT  PartitionIndex;

struct RegionMeta
{
	RegionMeta(const AbstrDataItem* partition, AbstrDataItem* result)
		:	m_Partition(make_shared_tree(partition, existing_obj{})) // borrow the tree-owned partition arg (co-own its real control block)
		,	m_Result  (make_weak_tree(result))
	{}

	RegionMeta(const RegionMeta&) noexcept = default;

	std::shared_ptr<const AbstrDataItem>  m_Partition;
	std::weak_ptr<AbstrDataItem>          m_Result;
};

struct RegionInfo : RegionMeta
{
	RegionInfo(const RegionMeta& meta) noexcept
		: RegionMeta(meta)
	{}

	RegionInfo(RegionInfo&&) noexcept = default;
	RegionInfo(const RegionInfo&) = delete;

	DataReadLock                    m_ReadLock;
	std::unique_ptr<IndexGetter>    m_IndexGetter;
	SizeT                           m_NrParts = UNDEFINED_VALUE(SizeT);
	DataWriteLock                   m_WriteLock;

};

struct RegionMetaArray : std::vector<RegionMeta> 
{
	ConstUnitRef m_ResUnit;
};

struct RegionInfoArray : std::vector<RegionInfo>
{
	ConstUnitRef m_ResUnit;

	//	RegionInfoArray() = default;
	RegionInfoArray(RegionInfoArray&&) = default;

	RegionInfoArray(const RegionMetaArray& metaArray)
		: m_ResUnit(metaArray.m_ResUnit)
	{
		this->reserve(metaArray.size());
		for (const auto& rm : metaArray)
			this->emplace_back(rm);
	}

private:
	RegionInfoArray(const RegionInfoArray&) = delete;
	void operator = (const RegionInfoArray&) = delete;
};

void PrepareTile(RegionInfoArray* regionInfoArrayPtr, tile_id t)
{
	for (auto i=regionInfoArrayPtr->begin(), e=regionInfoArrayPtr->end(); i!=e; ++i)
		if (i->m_Partition)
			i->m_IndexGetter.reset( IndexGetterCreator::Create(i->m_Partition.get(), t) );
}

template <typename ActorType>
struct RegTileCounterBase : UnitProcessor
{
	template <typename CounterType>
	void VisitImpl(const Unit<CounterType>* inviter) const
	{
		assert(regionInfoArrayPtr);
		ActorTypeIndex n = regionInfoArrayPtr->size();
		using counts_tile_t = typename DataArray<CounterType>::locked_seq_t;
		std::vector<counts_tile_t> countsArray;
		countsArray.reserve(n);
		for (auto i=regionInfoArrayPtr->begin(), e=regionInfoArrayPtr->end(); i!=e; ++i)
			countsArray.push_back(debug_valcast<TileFunctor<CounterType>*>(i->m_WriteLock.GetRefObjOrThrow())->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero)); // empty lock (raced-away result) fails here, not as a null deref

		auto arg1ALock = lock_or_cancel(arg1A); // owning for this scope; throws if torn down
		DataReadLock arg1Lock(arg1ALock.get());

		const AbstrUnit* gridDomain = arg1ALock->GetAbstrDomainUnit();
		typename Unit<ActorType>::range_t actorTypeRange = const_array_checked_cast<ActorType>(arg1ALock.get())->GetValueRangeData()->GetRange();

		tile_id te = gridDomain->GetNrTiles();
		for (tile_id t=0; t!=te; ++t)
		{
			auto arg1Data = const_array_cast<ActorType>(arg1ALock.get())->GetDataRead(t);
			PrepareTile(regionInfoArrayPtr, t);

			SizeT c = 0;
			for	(auto iLU = arg1Data.begin(), eLU = arg1Data.end(); iLU != eLU; ++c, ++iLU)
			{
				ActorTypeIndex lu = Range_GetIndex_checked(actorTypeRange, *iLU);
				if (lu >= n)
					continue;
				RegionInfo& ri = regionInfoArrayPtr->begin()[lu];
				PartitionIndex j = ri.m_Partition ? ri.m_IndexGetter->Get( c ) : 0;

				auto& counts = countsArray[lu];
				if (j >= counts.size())
					continue;
				// test before the increment: the count after the largest value is the null value (255 for uint8),
				// not 0, so testing for a wrap after it stored exactly 255 cells as null
				if (counts[j] >= MAX_VALUE(CounterType))
					throwErrorF("RegCount", "Overflow in count for region {} of class {}", j, lu);
				++(counts[j]);
			}
		}
	}
	ObserverPtr<RegionInfoArray> regionInfoArrayPtr;
	std::weak_ptr<const AbstrDataItem>     arg1A;
};

template <typename ActorType>
struct RegTileCounter : tl::fold_t<typelists::uints, RegTileCounterBase<ActorType>, UnitVisitorImpl>
{};


template <typename ActorType>
struct RegCountOperator : public QuaternaryOperator
{
	const UnitClass* m_CountUnitClass;
	RegCountOperator(AbstrOperGroup& regCountGroup, const UnitClass* countUnitClass)
		:	QuaternaryOperator(&regCountGroup
			,	TreeItem            ::GetStaticClass() // result container with per actortype name: counts per partition
			,	DataArray<ActorType>::GetStaticClass() // actortype indices per domain-element
			,	DataArray<SharedStr>::GetStaticClass() // name per actortype
			,	TreeItem            ::GetStaticClass() // container with domain partitionings per partitioning name
			,	DataArray<SharedStr>::GetStaticClass() // partitioning name per actortype
			)
		,	m_CountUnitClass(countUnitClass)
	{}

	void CreateResultCaller(TreeItemDualRef& resultHolder, const ArgRefs& args, LispPtr) const override
	{
		assert(args.size() == 4);

		const AbstrDataItem* arg1A = AsDataItem(args[0]); assert(arg1A);
		const AbstrDataItem* arg2A = AsDataItem(args[1]); assert(arg2A);
		const TreeItem*      partitionContainer = GetItem(args[2]); assert(partitionContainer);
		const AbstrDataItem* arg4A = AsDataItem(args[3]); assert(arg4A);

		const AbstrUnit* gridDomain = arg1A->GetAbstrDomainUnit();
		assert(gridDomain);

		auto actorTypeUnit = arg1A->GetAbstrValuesUnit(); // LANDUSE CLASSES
		assert(actorTypeUnit);
		ActorTypeIndex n = actorTypeUnit->GetCount();

		actorTypeUnit->UnifyDomain(arg2A->GetAbstrDomainUnit(), "v1", "e2", UM_Throw);
		actorTypeUnit->UnifyDomain(arg4A->GetAbstrDomainUnit(), "v1", "e4", UM_Throw);

		RegionMetaArray regionMetaArray; regionMetaArray.reserve(n);
		regionMetaArray.m_ResUnit = make_shared_tree((m_CountUnitClass)
			? (gridDomain->GetStaticClass() == m_CountUnitClass)
			? gridDomain
			: m_CountUnitClass->CreateDefault()
			: count_unit_creator(GetItems(args)).get(), existing_obj{});
		assert(regionMetaArray.m_ResUnit);

		if (!resultHolder)
			resultHolder = TreeItem::CreateCacheRoot();

		DataReadLock arg2Lock(arg2A);
		DataReadLock arg4Lock(arg4A);
		for (ActorTypeIndex i = 0; i != n; ++i)
		{
			SharedStr partitionName = arg4A->GetValue<SharedStr>(i);
			SharedDataItem partition;
			DataControllerRef partitionResultHolder;
			if (!partitionName.empty())
			{
				partition = AsDynamicDataItem(partitionContainer->ResolveItemPath(partitionName));
				if (!partition)
					GetGroup()->throwOperErrorF("Partition {} not found in partition container {}",
						partitionName.c_str(),
						partitionContainer->GetFullName().c_str()
					);
				partition->UpdateMetaInfo();
				gridDomain->UnifyDomain(partition->GetAbstrDomainUnit(), "e1", "Domain of partitioning attribute", UM_Throw);
			}
			auto className = arg2A->GetValue<SharedStr>(i);
			if (className.empty())
				throwErrorF("RegCount", "no ItemName for row {} of 2nd argument", i);
			TokenID nameID = GetTokenID_mt(className.c_str());
			assert(nameID);
			const AbstrUnit* regionalDomain = partition ? partition->GetAbstrValuesUnit() : Unit<Void>::GetStaticClass()->CreateDefault();
			auto resultItem = CreateDataItem(resultHolder.GetNew(), nameID, regionalDomain, regionMetaArray.m_ResUnit.get());
			assert(resultItem);
			regionMetaArray.emplace_back(partition.get(), resultItem.get()); // resultItem owned by resultHolder (parent)
			if (partition)
			{
				debug_refcast<FuncDC&>(resultHolder).AddDependency(partition->GetCheckedDC().get()); // requires Meta info.
//				debug_refcast<FuncDC&>(resultHolder).AddDependency(partition->GetAbstrValuesUnit()); // and of valuesunit, or is that included?
			}
		}
		resultHolder->m_ReadAssets.emplace<RegionMetaArray>(std::move(regionMetaArray));
	}

	bool CalcResult(TreeItemDualRef& resultHolder, const ArgRefs& args, std::vector<ItemReadLock> readLocks, Explain::Context* context) const override
	{
		assert(resultHolder);
		const RegionMetaArray* regionMetaArrayPtr = rtc::any::any_cast<RegionMetaArray>(&resultHolder->m_ReadAssets);
		MG_CHECK(regionMetaArrayPtr);
		RegionInfoArray regionInfoArray(*regionMetaArrayPtr);

		const AbstrDataItem* arg1A = AsDataItem(args[0]); assert(arg1A);
		const AbstrDataItem* arg2A = AsDataItem(args[1]); assert(arg2A);
		const TreeItem*      partitionContainer = GetItem(args[2]); assert(partitionContainer);
		const AbstrDataItem* arg4A = AsDataItem(args[3]); assert(arg4A);

		auto actorTypeRange = const_array_cast<ActorType>(arg1A)->GetValueRangeData(); // LANDUSE CLASSES (raw local)
		assert(actorTypeRange);
		ActorTypeIndex n = Cardinality(actorTypeRange->GetRange());
		MG_CHECK(regionInfoArray.size() == n);

		// ================ lock data

		for (ActorTypeIndex i=0; i!=n; ++i)
		{
			RegionInfo& ri = regionInfoArray[i];
			ri.m_NrParts  = ri.m_Partition ? ri.m_Partition->GetValuesUnitOrThrow()->GetCount() : 1;
			ri.m_ReadLock  = DataReadLock(ri.m_Partition.get());
			auto res = lock_or_cancel(ri.m_Result); // owning for the DataWriteLock construction; throws if torn down
			ri.m_WriteLock = DataWriteLock(res.get(), dms_rw_mode::write_only_mustzero);
		}

		// ================ do calc

		RegTileCounter<ActorType> regTileCounter;
		regTileCounter.regionInfoArrayPtr = &regionInfoArray;
		regTileCounter.arg1A = make_weak_tree(arg1A);

		regionInfoArray.m_ResUnit->InviteUnitProcessor(regTileCounter);

		// ================ store results

		for (ActorTypeIndex i=0; i!=n; ++i)
			regionInfoArray[i].m_WriteLock.Commit();

		resultHolder->SetIsInstantiated();
		return true;
	}
};

template <typename ActorType>
struct RegCountOperators
{
	RegCountOperator<ActorType> m_AsDomain, m_UInt32, m_UInt16, m_UInt8;

	RegCountOperators()
	:	m_AsDomain(sog_regCount, nullptr)
	,	m_UInt32(sog_regCount32, Unit<UInt32>::GetStaticClass())
	,	m_UInt16(sog_regCount16, Unit<UInt16>::GetStaticClass())
	,	m_UInt8 (sog_regCount8 , Unit<UInt8 >::GetStaticClass())
	{}
};

}	// anonymous namespace

// *****************************************************************************
//                               INSTANTIATION
// *****************************************************************************


namespace 
{
	tl_oper::inst_tuple_templ<typelists::domain_elements, RegCountOperators > regCountOpers;
}	// end anonymous namespace

/******************************************************************************/
