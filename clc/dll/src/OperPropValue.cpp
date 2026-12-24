// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ClcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// string x:= PropValue(treeitem, propName)

#include "vt/StringArray.h"
#include "mci/CompositeCast.h"
#include "mci/PropDef.h"
#include "mci/ValueWrap.h"
#include "ser/StringStream.h"
#include "utl/StrFormat.h"

#include "Param.h"
#include "UnitClass.h"
#include "DataItemClass.h"
#include "TreeItemClass.h"
#include "AbstrCalculator.h"
#include "DataArrayValue.h"

struct AbstrItemSet
{
	AbstrItemSet(const TreeItem* currItem) : m_CurrItem(currItem) {}

	const TreeItem* operator *() const { return m_CurrItem; }

	virtual void operator ++() = 0;

protected:
	const TreeItem* m_CurrItem;
};

struct AbstrItemSetProvider
{
	virtual AbstrItemSet* CreateItemSet(const TreeItem* focus) const =0;

	virtual SizeT CountItems(const TreeItem* focus) const
	{
		auto set = std::unique_ptr<AbstrItemSet>( CreateItemSet(focus) );
		SizeT count = 0;
		for (; **set; ++*set)
			++count;
		return count;
	}
};

//	direct, tree, explicit-suppliers, using,
//	direct
//	inherited.
//	namespace

struct SubItemSet: AbstrItemSet
{
	SubItemSet(const TreeItem* focus)
		:	AbstrItemSet( focus->GetFirstSubItem() )
	{}

	void operator ++() override
	{
		assert(m_CurrItem);
		m_CurrItem = m_CurrItem->GetNextItem();
	}
};

struct SubTreeSet: AbstrItemSet
{
	SubTreeSet(const TreeItem* focus)
		:	AbstrItemSet( focus->GetFirstSubItem() )
		,	m_Focus(focus)
	{}

	void operator ++() override
	{
		assert(m_CurrItem);
		m_CurrItem = const_cast<TreeItem*>(m_Focus)->WalkCurrSubTree(const_cast<TreeItem*>(m_CurrItem));
	}
	const TreeItem* m_Focus;
};

struct InheritedSet: AbstrItemSet
{
	InheritedSet(const TreeItem* focus)
		:	AbstrItemSet( GetFirstSubOrInheritedItem(focus) )
		,	m_Focus(focus)
	{}

	const TreeItem* GetFirstSubOrInheritedItem(const TreeItem*& focus)
	{
		while (focus)
		{
			auto firstSubItem = focus->GetFirstSubItem();
			if (firstSubItem)
				return firstSubItem;
			focus = focus->GetCurrRefItem().get();
		}
		return nullptr;
	}

	void operator ++() override
	{
		assert(m_CurrItem);
		m_CurrItem = m_CurrItem->GetNextItem();
		if (!m_CurrItem)
		{
			m_Focus = m_Focus->GetCurrRefItem().get();
			m_CurrItem = GetFirstSubOrInheritedItem(m_Focus);
		}
	}
	const TreeItem* m_Focus;
};

template <typename ItemSet>
struct ItemSetProvider : AbstrItemSetProvider
{
	AbstrItemSet* CreateItemSet(const TreeItem* focus) const override
	{
		return new ItemSet(focus);
	}
};

// The value of a property of item or, when item has none, of the nearest of its source items that has one.
static SharedStr GetPropValueOfItem(const TreeItem* item, TokenID propName)
{
	const Class* cls = item->GetDynamicClass();
	assert(cls);
	const AbstrPropDef* propDef = cls->FindPropDef(propName);
	if (!propDef)
		return mySSPrintF("{}::{} unknown", item->GetCurrentObjClass()->GetNameID(), propName);

	// TODO: scan the string contents in FuncDC::VisitSuppliers, possibly with a dedicated Eval function
	while (true)
	{
		SharedStr value = propDef->GetValueAsSharedStr(item);
		if (!value.empty())
			return value;
		item = item->GetSourceItem();
		if (!item)
			return value;
	}
}

//	DECL + DEF

struct PropValueOperator : public BinaryOperator
{
	typedef DataArray<SharedStr> ResultType;
	typedef DataArray<SharedStr> Arg2Type;

	PropValueOperator(AbstrOperGroup* gr, const AbstrItemSetProvider* itemSetProvider = nullptr)
		:	BinaryOperator(gr
			,	itemSetProvider ? typesafe_cast<const Class*>(Unit<UInt32>::GetStaticClass()) : typesafe_cast<const Class*>(ResultType::GetStaticClass())
			,	TreeItem::GetStaticClass()
			,	Arg2Type::GetStaticClass()
			)
		,	m_ItemSetProvider(itemSetProvider)
		{}

	std::unique_ptr<const AbstrItemSetProvider> m_ItemSetProvider;

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		assert(args.size() == 2);

		const TreeItem* arg1  = args[0];
		const AbstrDataItem* arg2A = debug_cast<const AbstrDataItem*>(args[1]);

		assert(arg1);

		const AbstrUnit* argDomain = arg2A->GetAbstrDomainUnit();

		if (!resultHolder)
		{
			if (m_ItemSetProvider)
			{
				resultHolder = Unit<UInt32>::GetStaticClass()->CreateResultUnit(resultHolder.GetNew()); // count subitems.
				resultHolder->SetTSF(TSF_Categorical);

				resultHolder.GetNew()->SetKeepDataState(true);
				for (SizeT p=0, pe = argDomain->GetCount(); p!=pe; ++p)
					AbstrDataItem* resAttr = CreateDataItem(
						resultHolder.GetNew(), TokenID(GetValue<SharedStr>(arg2A, p)),
						AsUnit(resultHolder.GetNew()),
						Unit<SharedStr>::GetStaticClass()->CreateDefault()
					).get(); // owned by resultHolder
			}
			else
				resultHolder = CreateCacheDataItem(argDomain, Unit<SharedStr>::GetStaticClass()->CreateDefault());
		}

		if (!mustCalc) 
			return true;

		if (!m_ItemSetProvider) // one attribute, with a value for each property
		{
			DataWriteLock resLock(AsDataItem(resultHolder.GetNew()));
			auto resData = mutable_array_cast<SharedStr>(resLock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
			assert(resData.size() == argDomain->GetCount());

			for (SizeT p=0, pe = argDomain->GetCount(); p!=pe; ++p)
				Assign(resData[p], GetPropValueOfItem(arg1, TokenID(GetCurrValue<SharedStr>(arg2A, p))));
			resLock.Commit();
			return true;
		}

		AsUnit(resultHolder.GetNew())->SetCount(m_ItemSetProvider->CountItems(arg1));

		for (SizeT p=0, pe = argDomain->GetCount(); p!=pe; ++p) // an attribute for each property, with a value for each item
		{
			TokenID propName = TokenID(GetCurrValue<SharedStr>(arg2A, p));

			DataWriteLock resLock(AsDataItem(resultHolder.GetNew()->GetSubTreeItemByID(propName)));
			ResultType* result = debug_valcast<ResultType*>(resLock.GetRefObjOrThrow()); // res from a name lookup can miss -> empty lock; fail here
			assert(result);

			auto resData = result->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);

			std::unique_ptr<AbstrItemSet> itemSet(m_ItemSetProvider->CreateItemSet(arg1));
			SizeT ri = 0;
			for (const TreeItem* item = **itemSet; item; item = **itemSet)
			{
				assert(ri < resData.size());
				Assign(resData[ri++], GetPropValueOfItem(item, propName));
				++*itemSet;
			}
			resLock.Commit();
		}
		return true;
	}
};


struct GenerateOperator : public UnaryOperator
{
	GenerateOperator(AbstrOperGroup* gr, bool doAsMetaInfo)
		:	UnaryOperator(gr, TreeItem::GetStaticClass(), TreeItem::GetStaticClass())
		,	m_DoAsMetaInfo(doAsMetaInfo)
		{}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() == 1);

		const TreeItem* arg1  = args[0];

		dms_assert(arg1);

		if (!resultHolder)
			resultHolder.SetOld(arg1);

		if (m_DoAsMetaInfo || mustCalc)
		{
			ActorVisitState result = arg1->SuspendibleUpdate();

			if (result == AVS_SuspendedOrFailed)
			{
				dms_assert(!(m_DoAsMetaInfo && SuspendTrigger::DidSuspend()));
				dms_assert( SuspendTrigger::DidSuspend() || arg1->WasFailed());
				return false;
			}
		}
		return true;
	}
	bool m_DoAsMetaInfo;
};


// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************
namespace {

	oper_arg_policy oap_PropValue [2] = { oper_arg_policy::calc_never, oper_arg_policy::calc_as_result };
	oper_arg_policy oap_PropValues[2] = { oper_arg_policy::calc_never, oper_arg_policy::calc_always };

	oper_arg_policy oap_Generate[1] = { oper_arg_policy::calc_never };

	SpecialOperGroup sog_PropValue("PropValue", 2, oap_PropValue, oper_policy::calc_requires_metainfo | oper_policy::is_transient); // transient because of for example 'CaseDir'
	SpecialOperGroup sog_PropValuessi("SubItem_PropValues", 2, oap_PropValues, oper_policy::calc_requires_metainfo | oper_policy::is_transient);
	SpecialOperGroup sog_PropValuesst("SubTree_PropValues", 2, oap_PropValues, oper_policy::calc_requires_metainfo | oper_policy::is_transient);
	SpecialOperGroup sog_PropValuesih("Inherited_PropValues", 2, oap_PropValues, oper_policy::calc_requires_metainfo | oper_policy::is_transient);


	PropValueOperator propValueOper(&sog_PropValue);
	PropValueOperator propValueOperssi(&sog_PropValuessi, new ItemSetProvider<SubItemSet>);
	PropValueOperator propValueOpersst(&sog_PropValuesst, new ItemSetProvider<SubTreeSet>);
	PropValueOperator propValueOpersih(&sog_PropValuesih, new ItemSetProvider<InheritedSet>);

	SpecialOperGroup sog_Generate("Generate", 1, oap_Generate, oper_policy::calc_requires_metainfo | oper_policy::dynamic_result_class | oper_policy::existing | oper_policy::has_external_effects);
	SpecialOperGroup sog_GenerateDirect("GenerateDirect", 1, oap_Generate, oper_policy::dynamic_result_class | oper_policy::existing);

	GenerateOperator  generateOper(&sog_Generate, false);
	GenerateOperator  generateDirectOper(&sog_GenerateDirect, true);
}