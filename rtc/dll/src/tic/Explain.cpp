// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "TicPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include <memory>

#include "Explain.h"

#include "act/ActorVisitor.h"
#include "act/SupplierVisitFlag.h"
#include "act/SupplInterest.h"
#include "dbg/DmsCatch.h"
#include "mci/ValueWrap.h"
#include "mci/ValueClass.h"
#include "xct/DmsException.h"

#include "LockLevels.h"
#include "LispRef.h"

#include "AbstrDataItem.h"
#include "AbstrCalculator.h"
#include "AbstrDataObject.h"
#include "DataController.h"
#include "DataLocks.h"
#include "Unit.h"
#include "UnitClass.h"
#include "DisplayValue.h"
#include "Operator.h"
#include "LispTreeType.h"
#include "TreeItemProps.h"
#include "TreeItemClass.h"
#include "TreeItemContextHandle.h"
#include "TreeItemUtils.h" // GetPartialName, for #620 value-info name disambiguation
#include "Xml/XmlTreeOut.h"

//  -----------------------------------------------------------------------
//  Name        : dms\tic\src\Explain.cpp
//  Descr       : contains various functions for item and value description
//  Uses        : html/xml formatting and DMS urls
//  -----------------------------------------------------------------------

#define MAX_LEVEL 1
typedef InterestPtr<DataControllerRef> CalcInterestPtr;

leveled_critical_section scs_ExplainAccess(item_level_type(0), ord_level_type::ExplainAccess, "ExplainAccess");

//  -----------------------------------------------------------------------
//  struct CalcExplanation
//  -----------------------------------------------------------------------

namespace Explain { // local defs

	using CoordinateCollectionType = std::vector<CoordinateType>;
	static auto calculatingStr = SharedStr("Calculating...");

	struct AbstrCalcExplanation
	{
		SharedDataItemInterestPtr              m_DataItem;
		std::weak_ptr<const AbstrUnit>         m_UltimateDomainUnit;
		std::weak_ptr<const AbstrUnit>         m_UltimateValuesUnit;
		CoordinateCollectionType               m_Coordinates;
		mutable SharedDataItemInterestPtrTuple m_Interests;
		mutable GuiReadLockPair                m_UnitLabelLocks;
		bool                                   m_IsExprOfExistingItem = false;
		AbstrCalcExplanation(const AbstrDataItem* dataItem)
			: m_DataItem(dataItem)
			, m_UltimateDomainUnit(AsUnit(dataItem->GetAbstrDomainUnit()->GetUltimateItem()))
			, m_UltimateValuesUnit(AsUnit(dataItem->GetAbstrValuesUnit()->GetUltimateItem()))
		{
			// AddIndex never grows beyond MaxNrEntries, so reserving here keeps the CoordinateType*
			// that ProcessQueue hands to an explaining operator valid while that operator calls
			// AddQueueEntry, which can add coordinates to this same explanation.
			m_Coordinates.reserve(MaxNrEntries);
		}
		virtual ~AbstrCalcExplanation()
		{
			reportD(SeverityTypeID::ST_MinorTrace, "Byte");
		}

		virtual ArgRef GetCalcDataItem(std::shared_ptr<Explain::Context> context) const = 0;

		CoordinateType* AddIndex(SizeT index) // returns nullptr if abundant
		{
			if (!IsDefined(index))
				return nullptr;
			for (auto& c : m_Coordinates)
				if (c.first == index)
					return &c;

			if (m_Coordinates.size() >= MaxNrEntries)
				return nullptr;

			m_Coordinates.push_back(CoordinateType(index, AbstrValueRef())); // calculate later
			return &m_Coordinates.back();
		}

		const AbstrValue* CalcValue(std::shared_ptr<Explain::Context> context); // returns nullptr if suspended

		void GetDescr(CalcExplImpl* self, OutStreamBase& stream, bool& isFirst, bool showHidden) const;
		void DescrValue(OutStreamBase& stream) const;

		virtual void GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const = 0;
		virtual void PrintSeqNr(OutStreamBase& stream) const = 0;

		auto RelativeExprPath() const -> SharedStr
		{
			VectorOutStreamBuff buff;
			OutStream_DMS x(&buff, nullptr);
			PrintSeqNr(x);
			return SharedStr(CharPtrRange(buff.GetData(), buff.GetDataEnd()));
		}
		auto MatchesExtraInfo(std::string_view extraInfo) const -> match_status
		{
			CheckEqualityOutStreamBuff buff(CByteRange(begin_ptr(extraInfo), end_ptr(extraInfo)));
			OutStream_DMS x(&buff, nullptr);
			PrintSeqNr(x);
			return buff.GetStatus();
		}

	protected:
		void GetDescrBase(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, const AbstrUnit* domainUnit, const AbstrUnit* valuesUnit) const;
	};

	auto GetDisplayValueString(SharedStr default_result, const AbstrUnit* valuesUnit, const AbstrValue* valuesValue, bool useMetric, SharedDataItemInterestPtr& ipHolder, streamsize_t maxLen, GuiReadLock& lock) -> SharedStr
	{
		SharedStr valStr;
		if (valuesValue)
			valStr = DisplayValue(valuesUnit, valuesValue, useMetric, ipHolder, maxLen, lock);
		else
			valStr = default_result;

		return valStr;
	}

	struct DataCalcExplanation : AbstrCalcExplanation
	{
		DataCalcExplanation(const AbstrDataItem* dataItem)
			:	AbstrCalcExplanation(dataItem)
		{}

		ArgRef GetCalcDataItem(std::shared_ptr<Explain::Context> context) const override { return ArgRef(std::in_place_type<SharedTreeItem>, make_shared_tree(m_DataItem.get_ptr(), existing_obj{})); } // borrow the interest-held data item

		void GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const override;

		void PrintSeqNr(OutStreamBase& stream) const override
		{
			auto fullName = SharedStr(m_DataItem->GetFullName());
			stream << fullName.c_str();
		}
	};

	struct LispCalcExplanation : AbstrCalcExplanation
	{
		LispCalcExplanation(const AbstrCalculator* calcPtr, const AbstrCalcExplanation* parent, arg_index seqNr)
			: LispCalcExplanation(GetDC(calcPtr), calcPtr, parent, seqNr)

		{}

		LispCalcExplanation(DataControllerRef dc, const AbstrCalculator* calcPtr, const AbstrCalcExplanation* parent, arg_index seqNr)
			: AbstrCalcExplanation(AsDataItem(dc->MakeResult().get()))
			, m_DC(dc)
			, m_CalcPtr(calcPtr)
			, m_Parent(parent)
			, m_SeqNr(seqNr)
		{
			assert(calcPtr);
		}

		ArgRef GetCalcDataItem(std::shared_ptr<Explain::Context> context) const override
		{
			ExplainResult(m_CalcPtr.get(), context);
			return CalledCalcHandle(m_CalcPtr.get(), AbstrDataItem::GetStaticClass());
		}

		void GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const override;

		virtual void AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level);

		void PrintSeqNr(OutStreamBase& stream) const override
		{
			if (!m_Parent) 
				stream << "#";
			else
			{
				m_Parent->PrintSeqNr(stream);
				if (dynamic_cast<const DataCalcExplanation*>(m_Parent))
					stream << "?";
			}
			stream << AsString(m_SeqNr).c_str() << ".";
		}

		DataControllerRef                m_DC;
		SharedPtr<const AbstrCalculator> m_CalcPtr;
		const AbstrCalcExplanation*      m_Parent;
		arg_index                        m_SeqNr;
		SupplInterestListPtr             m_SupplInterest;
	};

	using Factor = LispRef;
	using Term = std::vector<Factor>;
	using SignedTerm = std::pair<bool, Term>;
	using SumOfTermsExpr = std::vector<SignedTerm>;

	using Predicate = LispRef;
	using Intersection = std::vector<Predicate>;
	using Union = std::vector<Intersection>;

	void operator <<=(Term& left, Term&& right)
	{
		left.reserve(left.size() + right.size());
		for (auto& factor : right)
			left.emplace_back(std::move(factor));
	}


	struct SumOfTermsExplanation : LispCalcExplanation
	{
		SumOfTermsExplanation(const AbstrCalculator* calcPtr, const AbstrCalcExplanation* parent, arg_index seqNr)
			: LispCalcExplanation(calcPtr, parent, seqNr)
		{
			ProcessTerms(calcPtr->GetLispExprOrg(), true);
		}

		void ProcessTerms(LispPtr terms, bool additive)
		{
			assert(CanHandle(terms));
			if (!IsSumOfTerms(terms))
			{
				auto term = ProcessFactors(terms);
				m_Expr.emplace_back(additive, std::move(term));
				return;
			}

			bool addThisTerm = additive;
			bool isSub = (terms.Left().GetSymbID() == token::sub);
			bool addNextTerms = isSub ? (!addThisTerm) : addThisTerm;

			for (auto termListPtr = terms.Right(); termListPtr.IsRealList(); termListPtr = termListPtr.Right())
			{
				auto nextTerm = termListPtr.Left();
				if (CanHandle(nextTerm))
					ProcessTerms(nextTerm, addThisTerm);
				else
				{
					auto term = ProcessFactors(nextTerm);
					m_Expr.emplace_back(addThisTerm, std::move(term));
				}
				addThisTerm = addNextTerms;
			}
		}
		Term ProcessFactors(LispPtr factors)
		{
			Term result;
			if (IsProductOfFactors(factors))
				for (auto factorListPtr = factors.Right(); factorListPtr.IsRealList(); factorListPtr = factorListPtr.Right())
					result <<= ProcessFactors(factorListPtr.Left());
			else
				result.emplace_back(ProcessFactor(factors));
			return result;
		}

		Factor ProcessFactor(LispPtr factors)
		{
			return factors;
		}

		SumOfTermsExpr m_Expr;

		static bool CanHandle(LispPtr lispExpr)
		{
			return IsSumOfTerms(lispExpr) || IsProductOfFactors(lispExpr);
		}

		static bool IsSumOfTerms(LispPtr lispExpr)
		{
			if (!lispExpr.IsRealList())
				return false;
			if (!lispExpr.Left().IsSymb())
				return false;
			auto symbID = lispExpr.Left().GetSymbID();
			return symbID == token::add || symbID == token::sub;
		}

		static bool IsProductOfFactors(LispPtr lispExpr)
		{
			if (!lispExpr.IsRealList())
				return false;
			if (!lispExpr.Left().IsSymb())
				return false;
			auto symbID = lispExpr.Left().GetSymbID();
			return symbID == token::mul ;
		}

		void GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const override;
		void AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level) override;
	};

	struct UnionOfAndsExplanation : LispCalcExplanation
	{
		UnionOfAndsExplanation(const AbstrCalculator* calcPtr, const AbstrCalcExplanation* parent, arg_index seqNr)
			: LispCalcExplanation(calcPtr, parent, seqNr)
		{
			Process(calcPtr->GetLispExprOrg(), 0);
		}

		void Process(LispPtr terms, UInt32 level)
		{
			assert(CanHandle(terms));
			if (!IsUnion(terms))
			{
				assert(IsIntersection(terms));
				auto term = ProcessIntersection(terms, level);
				m_Expr.emplace_back(std::move(term));
				return;
			}

			for (auto termListPtr = terms.Right(); termListPtr.IsRealList(); termListPtr = termListPtr.Right())
			{
				auto nextTerm = termListPtr.Left();
				if (CanHandle(nextTerm))
					Process(nextTerm, level+1);
				else
				{
					auto term = ProcessIntersection(nextTerm, level+1);
					m_Expr.emplace_back(std::move(term));
				}
			}
		}
		Intersection ProcessIntersection(LispPtr factors, UInt32 level)
		{
			Intersection result;
			if (IsIntersection(factors) && level < 3)
			{
				bool isRightIntersection = false;
				for (auto factorListPtr = factors.Right(); factorListPtr.IsRealList(); factorListPtr = factorListPtr.Right())
				{
					result <<= ProcessIntersection(factorListPtr.Left(), level + UInt32(isRightIntersection));
					isRightIntersection = true;
				}
			}
			else
				result.emplace_back(ProcessPredicate(factors));
			return result;
		}

		Factor ProcessPredicate(LispPtr factors)
		{
			return factors;
		}

		Union m_Expr;

		static bool CanHandle(LispPtr lispExpr)
		{
			return IsUnion(lispExpr) || IsIntersection(lispExpr);
		}

		static bool IsUnion(LispPtr lispExpr)
		{
			if (!lispExpr.IsRealList())
				return false;
			if (!lispExpr.Left().IsSymb())
				return false;
			auto symbID = lispExpr.Left().GetSymbID();
			return symbID == token::or_;
		}

		static bool IsIntersection(LispPtr lispExpr)
		{
			if (!lispExpr.IsRealList())
				return false;
			if (!lispExpr.Left().IsSymb())
				return false;
			auto symbID = lispExpr.Left().GetSymbID();
			return symbID == token::and_;
		}
		void GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const override;
		void AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level) override;
	};


	/*
	Description of value(s) of <dataitemname>
	*   the value of the <x>-th <loc-unit> is <y> <values-unit>
	because is is calculated according to <expr> / because this is read from (storagefilename)
	It has the following supplier(s):
	*  <suppliers>
	*/

	
	using QueueEntry        = std::pair<std::weak_ptr<const AbstrUnit>, SizeT>;
	using ExplArrayEntry    = std::unique_ptr<AbstrCalcExplanation>;
	using ExplArray         = std::vector<ExplArrayEntry>;
	using ItemInterestArray = std::vector<SharedTreeItemInterestPtr>;
	using CalcInterestArray = std::vector<CalcInterestPtr>;

	struct CalcExplImpl
	{
		void Init(const AbstrDataItem* studyObject, SizeT studyIdx, CharPtr extraInfo);
		bool IsClear() const;
		void AddQueueEntry(const AbstrUnit* domain, SizeT index);
		bool ProcessQueue(); // returns false if suspended
		void AddExplanation(const AbstrDataItem* explItem);
		void AddLispExplanation(LispPtr lispExprOrg, UInt32 level, const AbstrCalcExplanation* parent, arg_index seqNr);
		void AddExplanations(const Actor* studyActor);
		void AddExplanations();
		auto GetExprLevel() -> arg_index {return m_ExprLevel;};
		bool IsKnownDomain(const AbstrUnit* valuesUnit);
		bool IsExplainable(const AbstrUnit* valuesUnit, SizeT index);
		auto FindReason(const AbstrUnit* ultimateDomain, SizeT index) const -> SharedStr;
		auto FindExpl(LispPtr key) -> const LispCalcExplanation*;
		auto URL(const LispCalcExplanation* expl, SizeT recNo) -> SharedStr;


		ExplArray                m_Expl;
		std::set<LispRef>        m_KnownExpr;
		std::vector<QueueEntry > m_Queue;
		SizeT                    m_DoneQueueEntries = 0, m_DoneExpl = 0;

		ItemInterestArray        m_ItemInterests;
		CalcInterestArray        m_CalcInterests;

		SharedDataItem           m_StudyObject;
		SizeT                    m_StudyIdx = -1;
		std::string              m_ExtraInfo;
		std::string_view         m_ExprRelPath;
		SizeT                    m_ExprLocationIdx = -1;
		arg_index                m_ExprSeqNr  = 0;
		arg_index                m_ExprLevel  = 0;
		TimeStamp                m_LastChange = 0;

		// #620: running, order-of-appearance name disambiguation across the value-info page.
		// Each item's name starts at its leaf and only grows enough parent context to differ
		// from the names of items shown *earlier* on the page; the first (requested) item is
		// therefore never qualified. m_ShownNames records (item, shown name) in display order.
		std::vector<std::pair<const TreeItem*, SharedStr>> m_ShownNames;
		SharedStr QualifyName(const TreeItem* item);

		friend struct CalcExplanations;
	};

	SharedStr CalcExplImpl::QualifyName(const TreeItem* item)
	{
		if (!item)
			return {};
		if (item->IsCacheItem())
			return SharedStr(item->GetName()); // intermediate results keep their short generated name

		for (const auto& shown : m_ShownNames)
			if (shown.first == item)
				return shown.second; // same item seen again on this page: reuse its (possibly qualified) name

		UInt32 nameLevel = 1; // 1 == leaf name
		SharedStr result;
		while (true)
		{
			result = GetPartialName(item, nameLevel);
			bool collidesWithEarlier = false;
			for (const auto& shown : m_ShownNames)
				if (shown.second == result)
				{
					collidesWithEarlier = true;
					break;
				}
			if (!collidesWithEarlier || nameLevel >= 10) // 10: same loop guard as GetDisplayNameWithinContext
				break;
			++nameLevel;
		}
		m_ShownNames.emplace_back(item, result);
		return result;
	}

	void CalcExplImpl::Init(const AbstrDataItem* studyObject, SizeT studyIdx, CharPtr extraInfo)
	{
		if (!extraInfo)
			extraInfo = "";

		if (studyObject == m_StudyObject.get()
			&& studyIdx == m_StudyIdx
			&& (strcmp(extraInfo, m_ExtraInfo.c_str()) == 0)
			&& (!studyObject || studyObject->GetLastChangeTS() == m_LastChange)
			)
			return;

		m_StudyObject = make_shared_tree(studyObject, existing_obj{});
		m_StudyIdx = studyIdx;
		m_ExtraInfo = extraInfo;
		m_ExprSeqNr = 0;
		m_ExprLevel = 0;
		m_Queue.clear();
		m_DoneQueueEntries = m_DoneExpl = 0;
		if (m_ExtraInfo.contains(':'))
		{
			auto colonPos = m_ExtraInfo.find(':');
			m_ExprRelPath = std::string_view(m_ExtraInfo.data(), colonPos);
			m_ExprLocationIdx = Convert<SizeT>(std::string_view(m_ExtraInfo.begin() + colonPos + 1, m_ExtraInfo.end()));
		}
		else
		{
			m_ExprRelPath = m_ExtraInfo;
			m_ExprLocationIdx = m_StudyIdx;
		}

		auto oldExpl = std::move(m_Expl);
		auto oldLispRefSet = std::move(m_KnownExpr);
		auto oldItemInterests = std::move(m_ItemInterests);
		auto oldCalcInterests = std::move(m_CalcInterests);

		if (studyObject)
		{
			m_LastChange = studyObject->GetLastChangeTS();

			AddExplanations();

			if (m_ExtraInfo.empty())
				if (auto ultimateDomainUnit = m_Expl[0]->m_UltimateDomainUnit.lock())
					AddQueueEntry(ultimateDomainUnit.get(), studyIdx);
			AddQueueEntry(Unit<Void>::GetStaticClass()->CreateDefault(), 0);
		}
	}

	bool CalcExplImpl::IsClear() const
	{
		assert(m_Queue.empty());
		assert(m_Expl.empty());
		assert(m_ItemInterests.empty());
		assert(m_CalcInterests.empty());
		assert(m_StudyObject == nullptr);
		return m_Expl.empty() && m_Queue.empty() && m_ItemInterests.empty() && m_CalcInterests.empty() && m_StudyObject == nullptr;
	}

	void CalcExplImpl::AddQueueEntry(const AbstrUnit* domain, SizeT index)
	{
		DMS_ENTERS(ord_level_type::ExplainAccess, dms_exclusive_v);
		leveled_critical_section::scoped_lock lock(scs_ExplainAccess);

		dms_assert(domain);
		auto ultimateDomain = AsUnit(domain->GetCurrUltimateItem()); // owning local; the queue only stores a weak ref
		dms_assert(ultimateDomain);
		for (auto entryPtr = m_Queue.begin(); entryPtr != m_Queue.end(); ++entryPtr)
			if (entryPtr->first.lock() == ultimateDomain && entryPtr->second == index)
				return;

		if (IsExplainable(ultimateDomain.get(), index))
			m_Queue.push_back(QueueEntry(ultimateDomain, index));
	}

	bool CalcExplImpl::ProcessQueue() // returns false if suspended
	{
		while (m_DoneQueueEntries < m_Queue.size())
		{
			QueueEntry entry = m_Queue[m_DoneQueueEntries];
			auto entryDomain = entry.first.lock(); // expired: the domain unit is gone, skip this entry
			for (; entryDomain && m_DoneExpl < m_Expl.size(); ++m_DoneExpl)
			{
				AbstrCalcExplanation* explanation = m_Expl[m_DoneExpl].get();

				if (entryDomain != explanation->m_UltimateDomainUnit.lock())
					continue;

				CoordinateType* coordPtr = explanation->AddIndex(entry.second);
				if (!coordPtr || !IsDefined(coordPtr->first))
					continue;
				assert(!coordPtr->second); // we don't expect to process the same entry twice

				auto context = std::make_shared<Context>( this, entryDomain.get(), coordPtr );

				const AbstrValue* value = explanation->CalcValue(context);
				if (!value)
					return false; // suspend or NULL

				auto valuesUnit = explanation->m_UltimateValuesUnit.lock(); // expired: skip the follow-up queue entry
				if (valuesUnit && !value->IsNull() && (value->GetValueClass() != ValueWrap<SharedStr>::GetStaticClass()) && IsKnownDomain(valuesUnit.get()))
				{
					if (!valuesUnit->PrepareDataUsage(DrlType::Suspendible))
					{
						if (valuesUnit->WasFailed(FailType::Data))
							continue;
						dms_assert(SuspendTrigger::DidSuspend());
						return false;
					}
					AddQueueEntry(valuesUnit.get(), valuesUnit->GetIndexForAbstrValue(*value));
				}
			}

			m_DoneExpl = 0;
			++m_DoneQueueEntries;
		}
		return true;
	}

	void CalcExplImpl::AddExplanation(const AbstrDataItem* explItem)
	{
		for (const auto& explPtr : m_Expl)
			if (explPtr->m_DataItem == explItem)
				return;

		m_Expl.push_back(
			ExplArrayEntry(
				new DataCalcExplanation(explItem)
			)
		);
	}

	void CalcExplImpl::AddLispExplanation(LispPtr lispExprOrg, UInt32 level, const AbstrCalcExplanation* parent, arg_index seqNr)
	{
		if (!lispExprOrg.IsRealList() || !lispExprOrg.Left().IsSymb() || lispExprOrg.Left().GetSymbID() == token::sourceDescr)
			return;
		if (IsStorageReadHead(lispExprOrg.Left().GetSymbID())) // #587: a read is a source, not a calculation to explain further
			return;
		if (m_KnownExpr.contains(lispExprOrg))
			return;

		m_KnownExpr.insert(lispExprOrg);

		std::unique_ptr<LispCalcExplanation> newExpl;
		LispCalcExplanation* newExplPtr = nullptr;
		try {

			AbstrCalculatorRef calc = AbstrCalculator::ConstructFromLispRef(m_StudyObject.get(), lispExprOrg, CalcRole::Calculator); // lispExpr already substitited ?
			auto metaInfo = calc->GetMetaInfo();


			if (metaInfo.index() != 1)
				return;
			auto dc = GetExistingDataController(std::get<LispRef>(metaInfo));
			if (!dc)
				return;
			auto res = dc->MakeResult();
			if (!IsDataItem(res.get()))
				return;

			bool mustCalcNextLevel = true;
			if (SumOfTermsExplanation::CanHandle(lispExprOrg))
				newExpl = std::make_unique<SumOfTermsExplanation>(calc.get(), parent, seqNr);
			else if (UnionOfAndsExplanation::CanHandle(lispExprOrg))
				newExpl = std::make_unique<UnionOfAndsExplanation>(calc.get(), parent, seqNr);
			else
			{
				newExpl = std::make_unique<LispCalcExplanation>(calc.get(), parent, seqNr);
				mustCalcNextLevel = false;
			}
			auto matchInfo = newExpl->MatchesExtraInfo(m_ExprRelPath);
			if (matchInfo == match_status::different)
				return;

			if (matchInfo > match_status::partial)
				if (mustCalcNextLevel || (level + 1 < MaxLevel))
					++level;

			// check if already covered by visible supplying data item
			for (const auto& oldExpl : m_Expl)
			{
				const AbstrDataItem* adi = oldExpl->m_DataItem;
				if (adi && !adi->IsCacheItem() && adi->HasCalculator())
					if (adi->GetCheckedKeyExpr() == dc->GetLispRef())
					{
						newExpl->m_IsExprOfExistingItem = true;
						break;
					}
			}

			newExplPtr = newExpl.release();
			m_Expl.push_back(ExplArrayEntry(newExplPtr));
			m_CalcInterests.push_back(dc);
			if (matchInfo == match_status::full)
				if (auto ultimateDomainUnit = newExplPtr->m_UltimateDomainUnit.lock())
					AddQueueEntry(ultimateDomainUnit.get(), m_ExprLocationIdx);
		}
		catch (const DmsException&)
		{
		}

		if (level < MaxLevel && newExplPtr)
			newExplPtr->AddLispExplanations(this, lispExprOrg, level);
	}

	void CalcExplImpl::AddExplanations(const Actor* studyActor)
	{
		VisitSupplProcImpl(studyActor, SupplierVisitFlag::Explain,
			[&](const Actor* supplier)
			{
				const AbstrDataItem* supplDI = AsDynamicDataItem(supplier);
				if (supplDI && !supplDI->IsCacheItem())
					AddExplanation(supplDI);
				else if (dynamic_cast<const AbstrCalculator*>(supplier))
					AddExplanations(supplier);
			}
		);
	}
	void CalcExplImpl::AddExplanations()
	{
		AddExplanation(m_StudyObject.get());
		AddExplanations(m_StudyObject.get());

		if (m_StudyObject->HasCalculator())
		{
			auto metaInfo = m_StudyObject->GetCurrMetaInfo({});
			if (metaInfo.index() == 2)
				AddExplanation(AsDataItem(std::get<SharedTreeItem>(metaInfo).get()));
			if (metaInfo.index() == 1)
				AddLispExplanation(std::get<LispRef>(metaInfo), 0, nullptr, ++m_ExprSeqNr);
		}
	}


	bool CalcExplImpl::IsKnownDomain(const AbstrUnit* valuesUnit)
	{
		for (const auto& expl : m_Expl)
			if (expl->m_UltimateDomainUnit.lock().get() == valuesUnit)
				return true;
		return false;
	}

	bool CalcExplImpl::IsExplainable(const AbstrUnit* valuesUnit, SizeT index)
	{
		bool result = false;
		for (const auto& expl : m_Expl)
			if (expl->m_UltimateDomainUnit.lock().get() == valuesUnit)
				if (expl->AddIndex(index))
					result = true;

		return result;
	}

	// #612: an explaining operator records its note on the coordinate of the *expression* that it
	// implements. When that expression is the calculation rule of a configured item, its own
	// explanation is not rendered (m_IsExprOfExistingItem), so the note has to be picked up from
	// there when the item's value is shown.
	auto CalcExplImpl::FindReason(const AbstrUnit* ultimateDomain, SizeT index) const -> SharedStr
	{
		for (const auto& expl : m_Expl)
		{
			if (expl->m_UltimateDomainUnit.lock().get() != ultimateDomain)
				continue;
			for (const auto& coordinate : expl->m_Coordinates)
				if (coordinate.first == index && !coordinate.m_Reason.empty())
					return coordinate.m_Reason;
		}
		return {};
	}

	auto CalcExplImpl::FindExpl(LispPtr key) -> const LispCalcExplanation*
	{
		for (const auto& expl : m_Expl)
		{
			const auto* lispCalc = dynamic_cast<const LispCalcExplanation*>(expl.get());
			if (!lispCalc)
				continue;
			if (lispCalc->m_CalcPtr->GetLispExprOrg() == key)
				return lispCalc;
		}
		return nullptr;
	}
	auto CalcExplImpl::URL(const LispCalcExplanation* expl, SizeT recNo) -> SharedStr
	{
		auto fullPath = SharedStr(m_StudyObject->GetFullName());
		auto relExprPath = expl->RelativeExprPath();
		return mySSPrintF("dms:dp.vi.attr!{}:{}?{}:{}", m_StudyIdx, fullPath.c_str(), relExprPath.c_str(), recNo);
	}


	struct CalcExplanations
	{
		CalcExplanations(OutStreamBase& xmlOutStr, bool bShowHidden, CalcExplImpl* calcExplImplPtr)
			:	m_OutStream(xmlOutStr)
			,	m_bShowHidden(bShowHidden)
			,	m_CalcExplImplPtr(calcExplImplPtr)
		{}

		bool MakeExplanationIdx(const AbstrDataItem* studyObject, SizeT index, CharPtr extraInfo)
		{
			try {

				m_CalcExplImplPtr->Init(studyObject, index, extraInfo);
				return m_CalcExplImplPtr->ProcessQueue();

			}
			catch (...) 
			{
				m_LastErrorPtr = catchException(true);
			}
			return true; // don't come back
		}

		bool MakeExplanationLoc(const AbstrDataItem* studyObject, const AbstrValue& location, CharPtr extraInfo)
		{
			return 
				MakeExplanationIdx(
					studyObject, 
					studyObject->GetAbstrDomainUnit()->GetIndexForAbstrValue(location),
					extraInfo
				);
		}

		void GetDescr(const AbstrDataItem* studyObject) const
		{
			SuspendTrigger::FencedBlocker nowProvideValuesWithLabelsWithoutSuspension("@CalcExplanations::GetDescr");

			assert(m_CalcExplImplPtr->m_Expl.size() >= 1);

			m_CalcExplImplPtr->m_ShownNames.clear(); // #620: fresh name disambiguation per page render

			NewLine(m_OutStream);
			bool isFirst = true;
			for (const auto& expl: m_CalcExplImplPtr->m_Expl)
			{
				if (expl->m_Coordinates.empty())
					continue;
				expl->GetDescr(m_CalcExplImplPtr, m_OutStream, isFirst, m_bShowHidden);
			}
			GetSupplDescr(studyObject);

			if (m_LastErrorPtr && !IsDefaultValue(*m_LastErrorPtr))
			{
				NewLine(m_OutStream);
				m_OutStream << *m_LastErrorPtr;
			}
		}

		void GetSupplDescr(const AbstrDataItem* studyObject) const
		{
			bool headerShown = false;

			VisitSupplProcImpl(studyObject, SupplierVisitFlag::Explain,
				[&] (const Actor* supplier)
				{
					if (supplier->IsPassor())
						return;
					const TreeItem* suppl = dynamic_cast<const TreeItem*>(supplier);
					if (!suppl)
						return;

					if (suppl->GetTSF(TSF_InHidden) && !m_bShowHidden )
						return;

					if (IsDataItem(suppl))
						return;

					if (!headerShown)
					{
						NewLine(m_OutStream);
						m_OutStream << " Other suppliers:";
						NewLine(m_OutStream);
						headerShown = true;
					}

					XML_hRef supplRef(m_OutStream, ItemUrl(suppl).c_str());
					m_OutStream << suppl->GetFullName().c_str();
					NewLine(m_OutStream);
				}
			);
		}
		OutStreamBase&  m_OutStream;
		bool            m_bShowHidden;;
		ErrMsgPtr       m_LastErrorPtr;
		CalcExplImpl*   m_CalcExplImplPtr;
	};

	// ========================== impl struct NonStaticCalcExplanation

	NonStaticCalcExplanations::NonStaticCalcExplanations(OutStreamBase& xmlOutStr, const AbstrDataItem* studyObject, SizeT index, CharPtr extraInfo)
		: m_Impl(std::make_unique<CalcExplImpl>())
		, m_Interface(std::make_unique<CalcExplanations>(xmlOutStr, true, m_Impl.get()))
		, m_StudyObject(make_shared_tree(studyObject, existing_obj{})) // borrow the tree-owned study object (co-own its real control block)
	{
		m_Impl->Init(studyObject, index, extraInfo);
	}

	bool NonStaticCalcExplanations::ProcessQueue()
	{
		try {
			return m_Impl->ProcessQueue();
		}
		catch (...)
		{
			m_Interface->m_LastErrorPtr = catchException(true); // will be processed in WriteDescr
		}
		return true; // don't come back
	}

	void NonStaticCalcExplanations::WriteDescr()
	{
		m_Interface->GetDescr(m_StudyObject.get());
	}


	// ========================== impl struct LispCalcExplanation, SumOfTermsExplanation, UnionOfAndsExplanation

	void LispCalcExplanation::AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level)
	{
		assert(self);		
		for (arg_index seqNr = 0; lispExprPtr.IsRealList(); lispExprPtr = lispExprPtr->Right())
			self->AddLispExplanation(lispExprPtr->Left(), level, this, ++seqNr);

		dms_assert(lispExprPtr.EndP());
	}

	void SumOfTermsExplanation::AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level)
	{
		arg_index seqNr = 0;
		for (auto& term: m_Expr)
			for (auto& factor: term.second)
				self->AddLispExplanation(factor, level, this, ++seqNr);
	}
	
	void DataCalcExplanation::GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const
	{
		auto domain_unit = m_DataItem->GetAbstrDomainUnit();
		auto is_parameter = domain_unit->IsKindOf(Unit<Void>::GetStaticClass());
		auto values_unit = m_DataItem->GetAbstrValuesUnit();
		if (isFirst)
		{
			SizeT recno = m_Coordinates[0].first;
			const AbstrValue* valuesValue = m_Coordinates[0].second.get();
			auto val_str = GetDisplayValueString(calculatingStr, m_DataItem->GetAbstrValuesUnit(), valuesValue, true, m_Interests.m_valuesLabel, MAX_TEXTOUT_SIZE, m_UnitLabelLocks.second);
			auto explaining_string = is_parameter ? SharedStr("Explaining parameter value ") : SharedStr("Explaining row: ") + AsString(recno).c_str() + " with value ";
			stream << explaining_string.c_str();

			{
				XML_OutElement bold(stream, "B");
				stream << val_str.c_str();
			}

			auto reason = m_Coordinates[0].m_Reason; // #612: why is the value what it is?
			if (reason.empty())
				reason = self->FindReason(m_UltimateDomainUnit.lock().get(), recno);
			if (!reason.empty())
				stream << " (" << reason.c_str() << ")";

			stream << " of item: ";
		}

		{
			{
				XML_OutElement br(stream, "P", "", ClosePolicy::pairedButWithoutSeparator);
				{
					auto indentation_level_str = SharedStr("margin-left: " + AsString(isFirst ? (self->m_ExprLevel - 1) : self->m_ExprLevel * 15) + "px");
					stream.WriteAttr("style", indentation_level_str.c_str());
					stream.WriteValue(""); // Close attr list
					if (!isFirst)
						stream.FormattingStream() << "&#8226;";
					{
						XML_hRef supplRef(stream, ItemUrl(m_DataItem.get_ptr()).c_str());
						stream << self->QualifyName(m_DataItem.get_ptr()).c_str();
					}
					stream << " := ";  WriteExprOrSourceDescr(stream, m_DataItem.get_ptr());
				}
			}


			if (isFirst)
			{
				NewLine(stream);
				NewLine(stream);
				if (self->m_Expl.size()>2)
					stream << "With suppliers:";
				return;
			}
			{
				XML_OutElement br(stream, "P", "", ClosePolicy::pairedButWithoutSeparator);
				auto indentation_level_str = SharedStr("margin-left: " + AsString(self->m_ExprLevel * 15+5) + "px");
				stream.WriteAttr("style", indentation_level_str.c_str());
				stream.WriteValue(""); // Close attr list
				GetDescrBase(self, stream, isFirst, domain_unit, values_unit);
			}
		}

		//NewLine(stream);
	}

	void UnionOfAndsExplanation::AddLispExplanations(CalcExplImpl* self, LispPtr lispExprPtr, UInt32 level)
	{
		arg_index seqNr = 0;
		for (auto& term : m_Expr)
			for (auto& factor : term)
				self->AddLispExplanation(factor, level, this, ++seqNr);
	}

	const AbstrValue* AbstrCalcExplanation::CalcValue(std::shared_ptr<Explain::Context> context) // returns nullptr if suspended
	{
		dms_assert(context);
		dms_assert(context->m_CalcExpl);
		dms_assert(context->m_Domain == m_UltimateDomainUnit.lock().get());
		CoordinateType* crd = context->m_Coordinate;
		dms_assert(crd);
		dms_assert(!crd->second);

		SizeT entityNr = crd->first;
		assert(IsDefined(entityNr));

		try {
			auto result = GetCalcDataItem(context);
			auto resultData = GetItem(result);
			if (!resultData)
			{
				dms_assert(SuspendTrigger::DidSuspend());
				return nullptr; // calc suspended
			}
			dms_assert(resultData);
			resultData->UpdateMetaInfo();

			if (!resultData->PrepareDataUsage(DrlType::Suspendible))
			{
				if (resultData->WasFailed(FailType::Data))
					resultData->ThrowFail();
				dms_assert(SuspendTrigger::DidSuspend());
				return nullptr;
			}

			if (!IsDefined(entityNr))
			{
				static SharedStr nullStr("<null>");
				crd->second.reset(new ValueWrap<SharedStr>(nullStr));
			}
			else
			{
				auto ultimateItem = resultData->GetCurrUltimateItem();
				if (!WaitForReadyOrSuspendTrigger(ultimateItem.get()))
				{
					if (SuspendTrigger::DidSuspend())
						return nullptr;
					// #1411: the wait also returns false when the item failed while it was waited for. Its
					// failure is the value to show, as for a failure found by PrepareDataUsage above, and
					// it is passed on to the item, as TreeItem::PrepareData does; returning nullptr reported
					// the page as not done, and every renderer rendered it again.
					assert(ultimateItem->WasFailed());
					if (ultimateItem.get() != resultData)
						resultData->ThrowFail(ultimateItem.get());
					ultimateItem->ThrowFail();
				}

				DataReadLock dlr(AsDataItem(resultData));
				dms_assert(dlr.IsLocked());

				const AbstrDataObject* resultObj = dlr.get_ptr();
				if (not (entityNr < resultObj->GetTiledRangeData()->GetRangeSize()))
				{
					static SharedStr oorStr("<OutOfRange>");
					crd->second.reset(new ValueWrap<SharedStr>(oorStr));
				}
				else
				{
					auto valuePtr = resultObj->CreateAbstrValue();

					resultObj->GetAbstrValue(crd->first, *valuePtr);

					crd->second = std::move(valuePtr);
				}
			}
		}
		catch (const DmsException& x)
		{
			crd->second = std::unique_ptr<AbstrValue>(new ValueWrap<SharedStr>(x.GetAsText()));
		}

		assert(crd->second);
		return crd->second.get();
	}

	SharedStr ItemOrValueTypeName(const AbstrUnit* au)
	{
		assert(au);
		return au->GetNameID().empty() ? au->GetValueType()->GetName() : au->GetName();
	}

	void AbstrCalcExplanation::GetDescrBase(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, const AbstrUnit* domainUnit, const AbstrUnit* valuesUnit) const
	{
		if (domainUnit->IsKindOf(Unit<Void>::GetStaticClass()))
			domainUnit = nullptr;

		SizeT n = m_Coordinates.size();
		if (!n)
			return;

		XML_Table tab(stream);
		{
			XML_Table::Row row(tab);
			if (domainUnit)
			{
				XML_Table::Row::Cell xmlElemTD(row);
				stream << "id in ";
				SharedStr domainName = self->QualifyName(domainUnit); // #620
				hRefWithText(stream, domainName.c_str(), ItemUrl(domainUnit).c_str());


				//row.ClickableCell(domainUnit->GetName().c_str(), ItemUrl(domainUnit).c_str());
			}
			SharedStr dataItemName = self->QualifyName(m_DataItem.get_ptr()); // #620
			row.ClickableCell(dataItemName.c_str(), ItemUrl(m_DataItem.get_ptr()).c_str());// ItemOrValueTypeName(valuesUnit).c_str(), ItemUrl(valuesUnit).c_str());
		}

		for (SizeT i = 0; i != n; ++i)
		{
			SizeT recno = m_Coordinates[i].first;


			SharedStr locStr;
			if (domainUnit)
				locStr = DisplayValue(
					domainUnit,
					recno,
					true,
					m_Interests.m_DomainLabel, MAX_TEXTOUT_SIZE, m_UnitLabelLocks.first
				);

			const AbstrValue* valuesValue = m_Coordinates[i].second.get();
			auto valStr = GetDisplayValueString(calculatingStr, valuesUnit, valuesValue, true, m_Interests.m_valuesLabel, MAX_TEXTOUT_SIZE, m_UnitLabelLocks.second);
			if (!m_Coordinates[i].m_Reason.empty()) // #612
				valStr = valStr + " (" + m_Coordinates[i].m_Reason.c_str() + ")";

			if (n == 1 && isFirst)
			{
				XML_Table::Row row(tab);
				if (domainUnit)
					row.ValueCell(locStr.c_str());
				row.ValueCell(valStr.c_str());
				return;
			}

			XML_Table::Row row(tab);
			stream.WriteAttr("bgcolor", CLR_HROW);

			SharedStr explainUrl;
			if (m_DataItem->IsCacheItem())
			{
				auto lispExpr = dynamic_cast<const LispCalcExplanation*>(this);
				if (lispExpr)
					explainUrl = self->URL(lispExpr, recno);
			}
			else
				explainUrl = mySSPrintF("dms:dp.vi.attr!{}:{}", recno, m_DataItem->GetFullName().c_str());
			if (domainUnit)
				row.ClickableCell(locStr.c_str(), explainUrl.c_str());
			row.ClickableCell(valStr.c_str(), explainUrl.c_str());
		}

		auto domain_count = domainUnit ? domainUnit->GetCount() : 0;
		if (domain_count > MaxNrEntries)
		{
			XML_Table::Row row(tab);
			stream.WriteAttr("bgcolor", CLR_HROW);
			if (domainUnit)
				row.ValueCell("...");
			row.ValueCell("...");
		}
	}

	void AbstrCalcExplanation::GetDescr(CalcExplImpl* self, OutStreamBase& stream, bool& isFirst, bool showHidden) const
	{
		if (MatchesExtraInfo(self->m_ExprRelPath) < match_status::full)
			return;

		auto parent = this;
		do {
			if (parent->m_IsExprOfExistingItem)
			{
				if (parent != this)
				{
					if (MatchesExtraInfo(self->m_ExprRelPath) >= match_status::full)
						return;
				}
				else if (   dynamic_cast<const SumOfTermsExplanation*>(this) == nullptr
					&& dynamic_cast<const UnionOfAndsExplanation*>(this) == nullptr)
					return;
			}
			auto castedParent = dynamic_cast<const LispCalcExplanation*>(parent);
			if (!castedParent)
				break;
			parent = castedParent->m_Parent;

		} while (parent);

		if (self->m_ExprLevel > 3)
			return;

		DynamicIncrementalLock lock(self->m_ExprLevel);
		GetDescrImpl(self, stream, isFirst, showHidden);
		isFirst = false;
	}

	void LispCalcExplanation::GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const
	{
		if (!isFirst)
			NewLine(stream);
		stream << "Expression ";
		PrintSeqNr(stream);
		stream << ": "; stream.WriteTrimmed(m_CalcPtr->GetAsFLispExprOrg(FormattingFlags::ThousandSeparator).c_str());
		NewLine(stream);

		auto ultimateDomainUnit = m_UltimateDomainUnit.lock();
		auto ultimateValuesUnit = m_UltimateValuesUnit.lock();
		if (!ultimateDomainUnit || !ultimateValuesUnit)
			return; // a unit expired: skip the value table
		GetDescrBase(self, stream, isFirst, ultimateDomainUnit.get(), ultimateValuesUnit.get());
	}

	void AbstrCalcExplanation::DescrValue(OutStreamBase& stream) const
	{
		auto domainHolder = m_UltimateDomainUnit.lock();
		if (!domainHolder)
			return; // domain unit expired: skip this value description
		const AbstrUnit* domain = domainHolder.get();
		if (domain->IsKindOf(Unit<Void>::GetStaticClass()))
			domain = nullptr;

		SizeT n = m_Coordinates.size(); if (!n) return;

		stream << "Value ";
		SizeT recno = m_Coordinates[0].first;
		if (domain)
		{
			auto locStr = DisplayValue(domain, recno, true, m_Interests.m_DomainLabel, MAX_TEXTOUT_SIZE, m_UnitLabelLocks.first);
			stream << "at " << locStr.c_str() << " ";
		}

		SharedStr valStr;
		const AbstrValue* valuesValue = m_Coordinates[0].second.get();
		auto valuesUnit = m_UltimateValuesUnit.lock();
		if (valuesValue && valuesUnit)
			valStr = DisplayValue(valuesUnit.get(), valuesValue, true, m_Interests.m_valuesLabel, MAX_TEXTOUT_SIZE, m_UnitLabelLocks.second);
		else
		{
			static auto calculatingStr = SharedStr("being calculated...");
			valStr = calculatingStr;
		}
		stream << "is " << valStr.c_str();
		NewLine(stream);
	}

	void SumOfTermsExplanation::GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const
	{
		if (!isFirst)
			NewLine(stream);

		if (m_Expr.empty())
			return;

		XML_OutElement paragraph(stream, "P", "", ClosePolicy::nonPairedElement);
		if (m_Expr.size() == 1)
			stream << mySSPrintF("Summary of values of {} factors", m_Expr[0].second.size()).c_str();
		else
			stream << mySSPrintF("Summary of values of {} terms ", m_Expr.size()).c_str();

		stream << " of ";
		PrintSeqNr(stream);
		stream << m_CalcPtr->GetAsFLispExprOrg(FormattingFlags::ThousandSeparator).c_str();
		NewLine(stream);

		DescrValue(stream);

		XML_Table tab(stream);
		UInt32 rowCounter = 0;
		for (const auto& signedTerm : m_Expr)
		{
			XML_Table::Row row(tab);
			row.ValueCell(signedTerm.first ? (rowCounter>0 ? "+" : " ") : "-" );
			++rowCounter;

			UInt32 colCounter = 0;
			for (const auto& factor : signedTerm.second)
			{
				if (colCounter > 0)
					row.ValueCell(CharPtr(u8"⋅"));

				++colCounter;
				auto expl = self->FindExpl(factor);
				if (expl)
				{
					auto valueURL = self->URL(expl, expl->m_Coordinates[0].first);
					auto valuePtr = expl->m_Coordinates[0].second.get();
					if (valuePtr)
						row.ClickableCell(valuePtr->AsString().c_str(), valueURL.c_str());
					else
						row.ClickableCell(calculatingStr.c_str(), valueURL.c_str());
				}
				else
				{
					auto factorStr = AsFLispSharedStr(factor, FormattingFlags::ThousandSeparator);
					row.ValueCell(factorStr.c_str());
				}
			}
		}
	}

	void UnionOfAndsExplanation::GetDescrImpl(CalcExplImpl* self, OutStreamBase& stream, bool isFirst, bool showHidden) const
	{
		if (!isFirst)
			NewLine(stream);

		if (m_Expr.empty())
			return;

		XML_OutElement paragraph(stream, "P", "", ClosePolicy::nonPairedElement);
		if (m_Expr.size()==1)
			stream << mySSPrintF("Summary of {} conjunctions of boolean values", m_Expr[0].size()).c_str();
		else
			stream << mySSPrintF("Summary of {} disjuctions of (conjuncted) boolean values", m_Expr.size()).c_str();

		stream << " of ";
		PrintSeqNr(stream);
		stream << m_CalcPtr->GetAsFLispExprOrg(FormattingFlags::ThousandSeparator).c_str();
		NewLine(stream);

		DescrValue(stream);

		XML_Table tab(stream);
		UInt32 rowCounter = 0;
		for (const auto& signedTerm : m_Expr)
		{
			XML_Table::Row row(tab);
			row.ValueCell((rowCounter>0) ? CharPtr(u8"∨") : "");
			rowCounter++;

			UInt32 colCounter = 0;
			for (const auto& factor : signedTerm)
			{

				if (colCounter > 0)
					row.ValueCell(CharPtr(u8"∧"));
				colCounter++;
				auto expl = self->FindExpl(factor);
				assert(expl);
				if (expl)
				{
					auto valueURL = self->URL(expl, expl->m_Coordinates[0].first);
					auto valuePtr = expl->m_Coordinates[0].second.get();
					if (valuePtr)
						row.ClickableCell(valuePtr->AsString().c_str(), valueURL.c_str());
					else
						row.ClickableCell(calculatingStr.c_str(), valueURL.c_str());
				}
				else
				{
					auto factorStr = AsFLispSharedStr(factor, FormattingFlags::ThousandSeparator);
					row.ValueCell(factorStr.c_str());
				}
			}
		}
	}
} // end of anonymous namespace

//  -----------------------------------------------------------------------
//  extern "C" interface functions
//  -----------------------------------------------------------------------


namespace Explain
{
	void DeleteContext(Explain::CalcExplImpl* self)
	{
		delete self;
	}

	context_handle CreateContext()
	{
		return context_handle( new Explain::CalcExplImpl, DeleteContext );
	}

	void AddQueueEntry(Explain::CalcExplImpl* explImpl, const AbstrUnit * domain, SizeT index)
	{
		DMS_ENTERS(ord_level_type::ExplainAccess, dms_exclusive_v);
		assert(explImpl);
		assert(domain);
		explImpl->AddQueueEntry(domain, index);
	}

	void SetValueReason(Explain::Context* context, SharedStr reason)
	{
		if (!context || !context->m_Coordinate)
			return;
		if (!context->m_Coordinate->m_Reason.empty())
			return; // an inner explanation was more specific; keep it
		context->m_Coordinate->m_Reason = std::move(reason);
	}

	bool AttrValueToXML(Explain::CalcExplImpl* context, const AbstrDataItem* studyObject, OutStreamBase* xmlOutStrPtr, SizeT index, CharPtr extraInfo, bool bShowHidden)
	{
		XML_ItemBody itemBody(*xmlOutStrPtr, "Value Info", "", studyObject);
		try {
			TreeItemContextHandle hnd(studyObject, AbstrDataItem::GetStaticClass(), "DMS_DataItem_ExplainAttrValue");

			assert(!SuspendTrigger::DidSuspend());
			SuspendTrigger::Resume();
			assert(IsMetaThread());

			Explain::CalcExplanations expl(*xmlOutStrPtr, bShowHidden, context);

			bool result = expl.MakeExplanationIdx(studyObject, index, extraInfo);

			expl.GetDescr(studyObject);

			return result;
		}
		catch (...) {
			auto result = catchException(true);
			if (result)
				*xmlOutStrPtr << "Error occured during EplainAttrValue: " << *result;
		}
		return true;
	}

	CalcExplImpl g_CalcExplImpl;
}

#if defined(MG_DEBUG)
bool ExplainValue_IsClear()
{
	return Explain::g_CalcExplImpl.IsClear();
}
#endif

