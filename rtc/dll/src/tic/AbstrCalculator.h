// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif


#if !defined(__TIC_ABSTR_CALCULATOR_H)
#define __TIC_ABSTR_CALCULATOR_H

#include "TicBase.h"

#include "MetaInfo.h"

#include "OperArgPolicy.h"
#include "TreeItemSet.h"

enum class CalcRole : UInt8
{
	Other       = 0,
	Calculator  = 1,
	ArgCalc     = 2,
	Checker     = 3,
	SourceSubst = 4,
//	MASK       = 0x0003
};

struct ActorVisitor;
enum class SupplierVisitFlag;
struct KeptData; // #1364, DataController.h

// *****************************************************************************
// struct SubstitutionBuffer 
// *****************************************************************************

// #1431: an IntegrityCheck in a function body that a direct call folded into the expression of the calling item
struct FoldedBodyCheck
{
	LispRef   cond;      // the condition, with the arguments of the call substituted
	SharedStr checkText; // the check as written in the body
	SharedStr where;     // the item that carries the check, and the call, for the failure message
};

struct SubstitutionBuffer
{
	using TTreeItemSet = std::map<const TreeItem*, UInt32>;
	using LispRefAssoc = std::map<LispRef, LispRef>;

	const ActorVisitor* optionalVisitor = nullptr;
	SupplierVisitFlag svf = SupplierVisitFlag();
	ActorVisitState avs = AVS_Ready;

	LispRefAssoc m_SubstituteBuffer[3];
	TTreeItemSet m_SupplierSet;
	std::vector<std::weak_ptr<const TreeItem>> m_LocalSuppliers; // #1452: registered in scope(..) or to the right of an arrow, which is not added to m_SupplierSet
	std::shared_ptr<const StructuredFunctionResult> m_StructuredFunctionResult;
	std::vector<std::shared_ptr<KeptData>> m_KeptData; // #1364: data that the substitution calculated and that the calculator keeps (DataController.h, KeepDataUntilAsked)
	std::vector<FoldedBodyCheck> m_FoldedBodyChecks; // #1431: the IntegrityChecks in function bodies that the substitution folded into the expression
	SharedStr m_FunctionCall; // #1431: the call in the expression whose function body is being reduced, as written, for the failure message of a body check

	bool m_CollectSuppliers;
	bool m_VisitReferredItems = false; // #1452: a visit for AbstrCalculator::VisitReferredItems

	SubstitutionBuffer(bool mustCollectSuppliers = false)
		: m_CollectSuppliers(mustCollectSuppliers)
	{}

	LispRef& BufferedLispRef(metainfo_policy_flags mpf, LispPtr key);
};

// *****************************************************************************
// Section:     Calculator interface with Constructor Factory
// *****************************************************************************

AbstrCalculatorRef CreateCalculatorForTreeItem(TreeItem* context, const TreeItem* sourceObject, const CopyTreeContext& copyContext);

//----------------------------------------------------------------------
// now independent Calculator related function; TODO G8: dismantle Calculators
//----------------------------------------------------------------------

using make_result_t = DataControllerRef; // std::pair<DataControllerRef, SharedTreeItem>; second is optionallu owned by first
using calc_result_t = FutureData; // std::pair<DataControllerRef, SharedTreeItemInterestPtr>; second is optionallu owned by first

TIC_CALL auto GetDC(const AbstrCalculator* calculator)->DataControllerRef;
auto MakeResult(const AbstrCalculator* calculator)->make_result_t;
auto CalledCalcHandle(const AbstrCalculator* calculator, const Class* cls)->calc_result_t;
void ExplainResult(const AbstrCalculator* calculator, std::shared_ptr<Explain::Context> context);

void CheckResultingTreeItem(const TreeItem* refItem, const Class* desiredResultingClass);

TIC_CALL void InstantiateTemplate(TreeItem* holder, const TreeItem* applyItem, LispPtr templCallArgList);
void ApplyAsMetaFunction(TreeItem* holder, const AbstrCalculator* ac, const AbstrOperGroup* og,  LispPtr metaCallArgs);

//----------------------------------------------------------------------
// AcConstructor
//----------------------------------------------------------------------

struct AcConstructor
{
	virtual AbstrCalculatorRef ConstructExpr    (const TreeItem* context, WeakStr expr, CalcRole cr) =0;
	virtual AbstrCalculatorRef ConstructDBT     (AbstrDataItem* context, const AbstrCalculator* src) =0;
	// #1261: a value array ('[ 1, 2, 3 ]') from its configured text, for a reader that is not the
	// .dms parser. The XML configuration reader lives here in rtc and cannot reach DataBlockTask,
	// which is a stx type; the writer has always written the value array into the .xml, so without
	// this the data was written and dropped on the way back in.
	virtual AbstrCalculatorRef ConstructDataBlock(AbstrDataItem* context, WeakStr dataBlockText) =0;
	virtual LispRef RewriteExprTop(LispPtr org) =0;
};

//----------------------------------------------------------------------
// AbstrCalculator
//----------------------------------------------------------------------

class DMS_TYPE_VISIBLE AbstrCalculator: public SharedObj // TODO G8: RENAME TO AbstrExprKey
{
public:

	TIC_CALL AbstrCalculator(const TreeItem* context, CalcRole cr);
	TIC_CALL AbstrCalculator(const TreeItem* context, LispPtr lispRefOrg, CalcRole cr);

	TIC_CALL ~AbstrCalculator();

	TIC_CALL static AcConstructor* GetConstructor();
	TIC_CALL static void SetConstructor(AcConstructor* constructor);

	TIC_CALL static AbstrCalculatorRef ConstructFromStr      (const TreeItem* context, WeakStr expr, CalcRole cr);
	static AbstrCalculatorRef ConstructFromDirectStr(const TreeItem* context, WeakStr expr, CalcRole cr);
	TIC_CALL static AbstrCalculatorRef ConstructFromLispRef  (const TreeItem* context, LispPtr lispExpr, CalcRole cr);
	static AbstrCalculatorRef ConstructFromDBT      (AbstrDataItem* context, const AbstrCalculator* src);
	TIC_CALL static AbstrCalculatorRef ConstructFromDataBlockStr(AbstrDataItem* context, WeakStr dataBlockText); // #1261

	static bool MustEvaluate(CharPtr expr) { dms_assert(expr); return *expr == '='; }
	static LispRef RewriteExprTop(LispPtr org) { return GetConstructor()->RewriteExprTop(org); }

	static BestItemRef GetErrorSource(const TreeItem* context, WeakStr expr);
	static SharedStr EvaluatePossibleStringExpr(const TreeItem* context, WeakStr expr, CalcRole cr);
	TIC_CALL static SharedStr EvaluateExpr(const TreeItem* context, CharPtrRange expr, CalcRole cr, UInt32 nrEvals);

	TIC_CALL virtual ActorVisitState VisitSuppliers(SupplierVisitFlag svf, const ActorVisitor& visitor) const;
	static ActorVisitState VisitImplSuppl(SupplierVisitFlag svf, const ActorVisitor& visitor, const TreeItem* context, WeakStr expr, CalcRole cr);
	// #1452: visits the items that this rule refers to, an item as often as the rule names it: also the ones named to the
	// right of an arrow, in scope(..), and in the arguments of a template instantiation or of a meta function such as
	// for_each, and what a function that the rule calls reads from outside its arguments. NamedSuppliers lacks those of
	// an arrow, scope(..) and such arguments; ImplSuppliers adds the containers in the path of each name.
	void VisitReferredItems(const ActorVisitor& visitor) const;
	// the same for the rules that the leading '='s of expr evaluate, before they give the rule itself
	static void VisitItemsReferredByIndirections(const TreeItem* context, WeakStr expr, CalcRole cr, const ActorVisitor& visitor);
	static SharedTreeItem GetSearchContext(const TreeItem* holder, CalcRole cr);
	auto VisitSourceItem(TokenID supplRefID, SupplierVisitFlag svf, const ActorVisitor& visitor) const->std::optional<SharedTreeItem>;

	TIC_CALL virtual bool CheckSyntax () const;
	BestItemRef FindErrorneousItem() const;
	BestItemRef FindPrimaryDataFailedItem() const;

	auto GetSourceItem() const->SharedTreeItem;  // directly referred persistent object.

	virtual SharedStr GetExpr() const;
	TIC_CALL virtual void      WriteHtmlExpr(OutStreamBase& stream) const;
	virtual TIC_CALL MetaInfo  GetMetaInfo() const;
	// #1431: the conditions of the IntegrityChecks in the bodies of the functions that this expression calls directly. GetMetaInfo folds
	// them into the expression, and the validate phase of the item evaluates them, as it evaluates the checks of an instantiated body.
	TIC_CALL const std::vector<FoldedBodyCheck>& GetFoldedBodyChecks() const;
	virtual LispRef   GetLispExprOrg() const { return m_LispExprOrg; } // overridable, but with default behaviour

	TIC_CALL virtual bool IsSourceRef() const;

	SharedStr GetAsFLispExprOrg(FormattingFlags ff) const;

	virtual bool        IsDataBlock() const { return false; }
	virtual bool        IsDcPtr    () const { return false; }

	// A checker that names the item it guards while that item has no raw key expression (an item
	// read from a storage, #587) refers to it by its source description. Such a check cannot be a
	// supplier of that item: materialising its DataController resolves the item, which is what
	// the item's own DetermineState is doing at that moment. Set during substitution.
	bool RefersToHolderBySource() const { return m_RefersToHolderBySource; }

	// #587: this calculator is the read of a stored item, the operator application the engine installs
	// (TreeItem_InstallStorageReadCalculator, or the cache-root merge for the members of a table), not a
	// configured calculation rule. TreeItem::HasConfiguredCalcRule and TreeItem::IsReadFromStorage read it.
	bool IsStorageRead() const { return m_IsStorageRead; }
	void SetIsStorageRead() const { m_IsStorageRead = true; }

	bool            HasTemplSource() const;
	const TreeItem* GetTemplSource() const;

	bool IsForEachTemplHolder () const;
	auto GetForEachTemplSource() const -> SharedTreeItem;

	const TreeItem* GetHolder() const { return m_Holder.lock().get(); }

	TIC_CALL auto SearchContext() const -> SharedTreeItem;
	auto FindItem(TokenID itemRef) const -> SharedTreeItem;
	auto FindOrVisitItem(SubstitutionBuffer& buff, TokenID itemRef) const -> SharedTreeItem;
	auto FindOrVisitCallHead(SubstitutionBuffer& buff, TokenID headID) const -> SharedTreeItem;
	BestItemRef FindBestItem(TokenID itemRef) const;
	TIC_CALL MetaInfo SubstituteExpr(SubstitutionBuffer& substBuff, LispPtr localExpr) const;

	LispRef slSupplierExpr(SubstitutionBuffer& substBuff, LispPtr supplRef, metainfo_policy_flags mpf) const;
	LispRef slSupplierExprImpl(SubstitutionBuffer& substBuff, const TreeItem* supplier, metainfo_policy_flags mpf) const;

//	void ScanArgsForSuppliers(SubstitutionBuffer& substBuff, LispPtr localArgs) const;

	LispRef SubstituteArgs(SubstitutionBuffer& substBuff, LispPtr localArgs, const AbstrOperGroup* og, arg_index argNr, SharedStr firstArgValue) const;
	LispRef SubstituteExpr_impl(SubstitutionBuffer& substBuff, LispRef localExpr, metainfo_policy_flags mpf) const;
	void VisitMetaCallArgs(SubstitutionBuffer& substBuff, LispPtr metaCallArgs) const;

	mutable std::weak_ptr<const TreeItem>   m_Holder;
	mutable SharedTreeItem            m_SearchContext; // parent of instantiatior in case of argument binding

//protected:
	mutable LispRef m_LispExprOrg; // TODO G8: required for ExprCalculator and DC_Ptr(ArgCalc), but not for DataBlockTask and maybe also not for DC_Ptr(Calc)
	mutable MetaInfo m_LispExprSubst;
	
	mutable bool
		m_HasParsed      : 1 = false,
		m_HasSubstituted : 1 = false,
		m_HasCollectedNamedSuppliers: 1 = false,
		m_RefersToHolderBySource: 1 = false, // see RefersToHolderBySource
		m_IsStorageRead: 1 = false;          // see IsStorageRead

	CalcRole m_CalcRole : 3 = CalcRole::Calculator;

	mutable BestItemRef m_BestGuessErrorSuppl;
	mutable std::vector<SharedTreeItem> m_NamedSuppliers;
	mutable std::vector<std::weak_ptr<const TreeItem>> m_LocalSuppliers; // #1452: those in scope(..) and to the right of an arrow, for VisitReferredItems only
	mutable std::vector<std::shared_ptr<KeptData>> m_KeptData; // #1364: data that GetMetaInfo calculated (the final state of a fold_c), kept until it is asked for or this calculator goes
	mutable std::vector<FoldedBodyCheck> m_FoldedBodyChecks; // #1431: see GetFoldedBodyChecks

	friend struct TreeItem;
	friend struct InterestReporter;
};


#endif // __TIC_ABSTR_CALCULATOR_H
