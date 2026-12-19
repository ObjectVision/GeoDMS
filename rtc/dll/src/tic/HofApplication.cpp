// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "TicPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// Reduction of a function application: substituting an inlined function's body in the
// caller's scope, resolving body symbols against parameters, closure environment and
// definition scope, and yielding the resulting calculation key or closure binding.

#include "AbstrCalculator.h"
#include "TreeItemFunctionSpec.h"

#include "RtcInterface.h"
#include "act/ActorVisitor.h"
#include "act/SupplierVisitFlag.h"
#include "act/TriggerOperator.h"
#include "dbg/debug.h"
#include "dbg/DmsCatch.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "ptr/LifetimeProtector.h"
#include "ser/AsString.h"
#include "set/StackUtil.h"
#include "utl/IncrementalLock.h"
#include "utl/StrFormat.h"
#include "utl/splitPath.h"
#include "xct/DmsException.h"
#include "xct/ErrMsg.h"
#include "xml/XMLOut.h"

#include "LispList.h"
#include "LispTreeType.h"

#include "AbstrDataItem.h"
#include "AbstrUnit.h"
#include "CopyTreeContext.h"
#include "DataArray.h"
#include "DataController.h"
#include "DataItemClass.h"
#include "DC_Ptr.h"
#include "ExprRewrite.h"
#include "LispRef.h"
#include "OperGroups.h"
#include "Operator.h"
#include "OperSignature.h"
#include "SessionData.h"
#include "SupplCache.h"
#include "UnitClass.h"

#include "LispContextHandle.h"
#include "TreeItemContextHandle.h"
#include "TreeItemClass.h"
#include "TreeItemProps.h"
#include "MoreDataControllers.h"
#include "DataArrayValue.h"

#include <algorithm>
#include <bitset>
#include <functional>
#include <tuple>
#include <map>
#include <memory>
#include <set>

#include "HofTypeUnifier.h"

namespace hof {

	LispRef FunctionApplication::Reduce()
	{
		CallArg r = ReduceValue();
		if (r.binding)
			throwErrorF("ExprParser", "'{}': a function value can only be applied with '(...)', passed as an argument, or returned as a result"
				, m_FuncItem->GetFullName().c_str());
		return r.key;
	}

	void FunctionApplication::BindArgs()
	{
		assert(m_FuncItem && m_FuncItem->IsTemplate()); // functions are IsTemplate too
		assert(m_ErrorHolder);

		for (const FunctionApplication* ancestor = m_Parent; ancestor; ancestor = ancestor->m_Parent)
			if (ancestor->m_FuncItem == m_FuncItem && ancestor->m_Env == m_Env
				// same function AND same closure environment: §5.10 allows distinct
				// closures of one nested function within a single reduction chain.
				// '...x' rest folds recurse with STRICTLY FEWER arguments -- well-founded
				// on the parent chain, so permitted; equal-or-more args = true recursion
				&& m_ArgKeys.size() >= ancestor->m_ArgKeys.size())
				throwErrorF("ExprParser", "'{}': recursive function application is not supported"
					, m_FuncItem->GetFullName().c_str());

		// §5.9 'apply T(args)': a plain template applied as an ad-hoc function -- its params
		// are its first N sub-items with N = the number of provided arguments (the template
		// binding rule), and its designated result is the CI-unique 'result' sub-item
		bool isPlainTemplate = !m_FuncItem->IsFunctionItem();

		UInt32 nrParams = isPlainTemplate ? m_ArgKeys.size() : TreeItem_GetFunctionParamCount(m_FuncItem);
		bool hasRest = !isPlainTemplate && TreeItem_HasFunctionRestParam(m_FuncItem);
		if (hasRest ? m_ArgKeys.size() < nrParams : m_ArgKeys.size() != nrParams)
			throwErrorF("ExprParser", "'{}': function expects {}{} argument(s); {} provided"
				, m_FuncItem->GetFullName().c_str(), nrParams, hasRest ? " or more" : "", m_ArgKeys.size());
		if (isPlainTemplate)
		{
			UInt32 nrChildren = 0;
			for (const TreeItem* c = m_FuncItem->_GetFirstSubItem(); c; c = c->GetNextItem())
				++nrChildren;
			if (nrChildren < nrParams)
				throwErrorF("ExprParser", "'apply' on template '{}': {} argument(s) provided but the template has only {} sub-item(s)"
					, m_FuncItem->GetFullName().c_str(), nrParams, nrChildren);
		}
		else
			// tranche 3: definition-time check at every application entry (once per
			// function) -- uniformly covers closures, prelude functions and variant
			// members, which do not all pass through the direct-call substitution site
			CheckFunctionDefinition(m_FuncItem);

		// WP4.1: signature-instantiation constraints collected from 'sig<V, D>'-typed
		// parameters, merged into the type/domain variable bindings after the data
		// arguments have been processed
		struct SigConstraint
		{
			UInt32 paramIndex;
			SharedTreeItem sig, boundFn;
			const std::vector<std::pair<TokenID, TokenID>>* sigVars;
			const std::vector<TokenID>* typeArgs;
		};
		std::vector<SigConstraint> sigConstraints;

		m_Params.clear(); m_Params.reserve(nrParams);
		const TreeItem* child = m_FuncItem->_GetFirstSubItem();
		for (UInt32 i = 0; i != nrParams; ++i, child = child->GetNextItem())
		{
			MG_CHECK(child); // guaranteed by the parser: params are the first nrParams sub-items
			m_Params.push_back(child);

			// '...x' rest parameter (always last): binds the argument TAIL m_ArgKeys[i..end),
			// spliced where the body passes it as a trailing call argument -- never a scalar
			if (hasRest && i == nrParams - 1)
			{
				m_RestParam = child;
				continue;
			}

			// meta-reference parameter ('item x'): bind the RAW item reference (the same
			// sourceDescr form PropValue's subst_never argument gets in a direct call),
			// never the argument's calculation/range key -- so PropValue & co read the
			// CONFIG item's metadata, and the reduced key equals the direct call's key
			if (TreeItem_IsFunctionMetaRefParam(m_FuncItem, i))
			{
				if (!m_ArgItems[i])
					throwErrorF("ExprParser", "'{}': parameter '{}' is an item (meta-reference) parameter; its argument must be a reference to a config item, not a calculated expression"
						, m_FuncItem->GetFullName().c_str()
						, child->GetNameID());
				m_ArgKeys[i] = CreateLispTree(m_ArgItems[i].get(), false);
			}
			m_Reductions[child] = m_ArgKeys[i];

			if (auto declaredSig = TreeItem_GetFunctionParamSignature(m_FuncItem, i))
			{
				if (!m_ArgBindings[i])
					throwErrorF("ExprParser", "'{}': parameter '{}' requires a function argument matching signature '{}'"
						, m_FuncItem->GetFullName().c_str()
						, child->GetNameID()
						, declaredSig->GetFullName().c_str());
				// a partial application's residual arity must match; the full structural
				// check applies only to plain (all-holes) function references (WP3.1 v1)
				const FunctionBinding& bound = *m_ArgBindings[i];
				bool boundIsSet = TreeItem_IsFunctionVariantSet(bound.funcItem.get());
				UInt32 residualArity = bound.NrHoles();
				UInt32 requiredArity = TreeItem_GetFunctionParamCount(declaredSig.get());
				SharedStr childName(child->GetNameID()); // materialized (#1233 P16/B6): a TokenStr temporary as an argument lives to the end of the full expression, i.e. across the call
				if (bound.openArity)
					// #1375: a set of variants passed whole fits when one of its variants does; which
					// one applies is chosen where the body applies it, on the arguments there
					CheckVariantSetSignature(bound.funcItem.get(), declaredSig.get(), childName.c_str());
				else if (!boundIsSet && residualArity == TreeItem_GetFunctionParamCount(bound.funcItem.get()))
					CheckFunctionSignature(bound.funcItem.get(), declaredSig.get(), childName.c_str());
				else if (residualArity != requiredArity)
					throwErrorF("ExprParser", "'{}': partial application bound to parameter '{}' has {} remaining argument(s); signature '{}' requires {}"
						, m_FuncItem->GetFullName().c_str(), childName.c_str()
						, residualArity, declaredSig->GetFullName().c_str(), requiredArity);

				// WP4.1: enforce the type application 'sig<V, D>' -- the bound function's
				// CONCRETE positions constrain this application's type variables, shared
				// with (and checked against) the data-argument bindings below; a set of
				// variants has no positions of its own until a variant is chosen (#1375)
				if (auto sigTypeArgs = boundIsSet ? nullptr : TreeItem_GetFunctionParamSigTypeArgs(m_FuncItem, i))
					if (auto sigVars = TreeItem_GetFunctionTypeVars(declaredSig.get()); sigVars && sigTypeArgs->size() == sigVars->size())
						sigConstraints.push_back({ i, declaredSig, m_ArgBindings[i]->funcItem, sigVars, sigTypeArgs });
			}

			// K11a-3: a structured / by-example unit parameter carries a declared
			// member interface -- validate the ACTUAL argument against it here, at the
			// call boundary (clear attribution), instead of deep inside the reduced
			// body. The argument's CONFIG item (m_ArgItems -- the same reference the
			// body's member access binds to) carries the members; an expression
			// argument has none here and defers to the body's own resolution.
			// FUNCTION items only (review finding): a plain template's unit-parameter
			// sub-items (helper locals with calculation rules) are NOT a declared
			// member contract -- 'apply' on such templates must keep working.
			// K11a-4: CONTAINER parameters (plain non-data, non-function items with a
			// member block or exemplar) carry the same declared interface.
			if (!isPlainTemplate && m_ArgItems[i]
				&& (IsUnit(child) || (!IsDataItem(child) && !child->IsFunctionItem())))
			{
				const TreeItem* memberSrc = child->_GetFirstSubItem() ? child : nullptr;
				SharedTreeItem exKeep;
				if (!memberSrc)
					if (auto ex = TreeItem_GetFunctionParamTypeExemplar(m_FuncItem, i); ex && ex->_GetFirstSubItem())
					{
						exKeep = ex;
						memberSrc = exKeep.get();
					}
				if (memberSrc)
					CheckStructuredParamContract(m_FuncItem, child, memberSrc, m_ArgItems[i].get());
			}
		}

		// generic type variables: bind each variable from the actual arguments' value
		// classes / domain units into the unification store (WP4.1 tranche 2), which
		// also receives variable-variable links from the signature-typed parameters
		// below -- consistency and constraint satisfaction are checked per equivalence
		// class, with attribution
		TypeUnifier unifier{ m_FuncItem };
		SharedStr declSource = mySSPrintF("declared by function '{}'", m_FuncItem->GetFullName().c_str());
		UInt32 seqNr = 0, gpIndex; TokenID gpVar, gpConstraint; bool gpIsDomain;
		while (TreeItem_GetFunctionGenericParam(m_FuncItem, seqNr++, &gpIndex, &gpVar, &gpConstraint, &gpIsDomain))
		{
			MG_CHECK(gpIndex < nrParams);
			const TreeItem* gpParam = m_Params[gpIndex];
			if (m_ArgKeys[gpIndex].EndP())
				throwErrorF("ExprParser", "'{}': parameter '{}' requires an attribute or unit argument"
					, m_FuncItem->GetFullName().c_str(), gpParam->GetNameID());

			auto dc = GetOrCreateDataController(m_ArgKeys[gpIndex]);
			auto argResult = dc->MakeResult();
			if (!argResult)
			{
				dms_assert(dc->WasFailed(FailType::MetaInfo));
				m_ErrorHolder->ThrowFail(dc.get());
			}

			if (gpIsDomain)
			{
				// bind the domain variable from the argument's domain unit; a void
				// domain broadcasts into any D (the language's single implicit coercion)
				const AbstrUnit* du = IsDataItem(argResult.get()) ? AsDataItem(argResult.get())->GetAbstrDomainUnit() : nullptr;
				if (!du)
					throwErrorF("ExprParser", "'{}': parameter '{}' requires an attribute argument (its domain binds '{}')"
						, m_FuncItem->GetFullName().c_str(), gpParam->GetNameID(), gpVar);
				if (du->GetValueType()->GetValueClassID() == ValueClassID::VT_Void)
				{ /* void broadcasts into any D and does not constrain it */ }
				else
					unifier.BindUnit(unifier.UnitVar(m_FuncItem, 0, gpVar), argResult, du
						, mySSPrintF("via parameter '{}'", gpParam->GetNameID()));
				continue;
			}
			const ValueClass* vt = nullptr;
			if (IsDataItem(argResult.get()))
				vt = AsDataItem(argResult.get())->GetAbstrValuesUnit()->GetValueType();
			else if (IsUnit(argResult.get()))
				vt = AsUnit(argResult.get())->GetValueType();
			if (!vt)
				throwErrorF("ExprParser", "'{}': parameter '{}' requires an attribute or unit argument"
					, m_FuncItem->GetFullName().c_str(), gpParam->GetNameID());
			unifier.BindValue(unifier.ValueVar(m_FuncItem, 0, gpVar, declSource), vt
				, mySSPrintF("parameter '{}'", gpParam->GetNameID()));
		}

		// WP4.1: merge signature-instantiation constraints -- for each 'sig<V, D>'-typed
		// parameter, the bound function's positions instantiate or LINK the applied
		// variables (LinkSignatureBinding). Each binding gets its OWN instance of the
		// bound function's variables: two independent bindings of the same generic
		// function must not link through a shared node (tranche 3 fix).
		UInt32 bindingInstance = 0;
		for (const auto& sc : sigConstraints)
		{
			const TreeItem* viaParam = m_Params[sc.paramIndex];
			SharedStr sigSource = mySSPrintF("function '{}' bound to parameter '{}'"
				, sc.boundFn->GetFullName().c_str(), viaParam->GetNameID());
			LinkSignatureBinding(unifier, sc.sig.get(), sc.boundFn.get(), sc.sigVars, sc.typeArgs
				, [&](TokenID t) { return unifier.ValueVar(m_FuncItem, 0, t, declSource); }
				, [&](TokenID t) { return unifier.UnitVar(m_FuncItem, 0, t); }
				, ++bindingInstance, sigSource);
		}
	}

	CallArg FunctionApplication::ReduceValue()
	{
		BindArgs();
		bool isPlainTemplate = !m_FuncItem->IsFunctionItem();

		SharedTreeItem resultChild;
		if (isPlainTemplate)
		{
			// CI-unique 'result' sub-item designates the value of an applied template
			for (const TreeItem* c = m_FuncItem->_GetFirstSubItem(); c; c = c->GetNextItem())
				if (!stricmp(c->GetNameID().GetStrLock().c_str(), "result"))
				{
					if (resultChild)
						throwErrorF("ExprParser", "'apply' on template '{}': multiple sub-items named 'result'"
							, m_FuncItem->GetFullName().c_str());
					resultChild = make_shared_tree(c, existing_obj{});
				}
			if (!resultChild)
				throwErrorF("ExprParser", "'apply' on template '{}': no 'result' sub-item to take as the value; use 'instantiate {}(…)' for the steps"
					, m_FuncItem->GetFullName().c_str(), m_FuncItem->GetNameID());
			if (resultChild->GetExpr().empty())
				throwErrorF("ExprParser", "'apply' on template '{}': the 'result' sub-item has no calculation rule"
					, m_FuncItem->GetFullName().c_str());
		}
		else
		{
			TokenID resultName = TreeItem_GetFunctionResultName(m_FuncItem);
			resultChild = m_FuncItem->GetConstSubTreeItemByID(resultName);
			if (!resultChild)
				throwErrorF("ExprParser", "'{}': designated result '{}' not found"
					, m_FuncItem->GetFullName().c_str(), resultName);
		}

		// §5.10: a function-typed result yields a closure -- the nested function plus
		// this application's bound parameters, captured by value
		if (resultChild->IsFunctionItem())
		{
			auto env = MakeCurrentEnv();

			CallArg r;
			r.binding = std::make_shared<FunctionBinding>();
			r.binding->funcItem = resultChild;
			r.binding->slots.resize(TreeItem_GetFunctionParamCount(resultChild.get()));
			for (auto& s : r.binding->slots)
				s.isHole = true;
			r.binding->env = std::move(env);
			return r;
		}

		if (resultChild->GetExpr().empty())
			throwErrorF("ExprParser", "'{}' is a function signature without implementation and cannot be applied"
				, m_FuncItem->GetFullName().c_str());

		CallArg r;
		r.key = ReduceBodyItem(resultChild.get());
		if (auto iit = m_InstancesByItem.find(resultChild.get()); iit != m_InstancesByItem.end()) // #1365
			throwErrorF("ExprParser", "'{}': the result '{}' is a copy of function '{}' made with 'instantiate', which has no value of its own; make one of its items the result, such as {}/{}"
				, m_FuncItem->GetFullName().c_str(), resultChild->GetNameID(), iit->second->m_FuncItem->GetFullName().c_str()
				, resultChild->GetNameID(), TreeItem_GetFunctionResultName(iit->second->m_FuncItem));
		// A generic unit result is represented as a container in the inert
		// function tree (its concrete UnitClass is only known after applying the
		// function).  Retain its member block, but do not treat every container
		// result as structured: doing so changes ordinary container-returning HOFs
		// and can eagerly expand large generated trees.
		if ((IsUnit(resultChild.get()) || TreeItem_IsFunctionResultGenericUnit(m_FuncItem))
			&& resultChild->_GetFirstSubItem())
		{
			auto structured = std::make_shared<StructuredFunctionResult>();
			auto collectSubItems = [&](auto&& self, const TreeItem* source, std::vector<StructuredFunctionResultMember>& members) -> void
			{
				for (const TreeItem* child = source->_GetFirstSubItem(); child; child = child->GetNextItem())
				{
					StructuredFunctionResultMember member;
					member.id = child->GetNameID();
					if (!child->GetExpr().empty() || IsDataItem(child) || IsUnit(child))
						member.key = ReduceBodyItem(child);
					self(self, child, member.subItems);
					members.push_back(std::move(member));
				}
			};
			collectSubItems(collectSubItems, resultChild.get(), structured->subItems);
			r.structuredResult = std::move(structured);
		}
		else if (auto sit = m_StructuredByItem.find(resultChild.get()); sit != m_StructuredByItem.end())
			r.structuredResult = sit->second; // #1347, #1365: the result is a fold or a function result that declares sub-items
		return r;
	}

	namespace {
		StaticTokenID t_Loop("loop");
		StaticTokenID t_Iterate("iterate");

		// "the parameter 'x'", "the parameters 'x' and 'y'", or "'st', a body item of the
		// enclosing function '/a/f'": the names that an argument of a meta function call depends on
		SharedStr DescribeOpenRefs(const BodyExprOpenRefs& refs)
		{
			std::vector<SharedStr> parts;
			if (!refs.params.empty())
			{
				SharedStr names;
				for (SizeT i = 0, n = refs.params.size(); i != n; ++i)
				{
					if (i)
						names = names + SharedStr(i + 1 == n ? " and " : ", ");
					names = names + mySSPrintF("'{}'", refs.params[i]->GetNameID());
				}
				parts.push_back(mySSPrintF("the parameter{} {}", refs.params.size() == 1 ? "" : "s", names.c_str()));
			}
			for (const TreeItem* c : refs.captures)
			{
				auto enc = c->GetTreeParent();
				bool isParam = false;
				UInt32 i = 0, np = TreeItem_GetFunctionParamCount(enc.get());
				for (const TreeItem* p = enc->_GetFirstSubItem(); p && i != np; p = p->GetNextItem(), ++i)
					if (p == c)
						isParam = true;
				parts.push_back(mySSPrintF("'{}', a {} of the enclosing function '{}'"
					, c->GetNameID(), isParam ? "parameter" : "body item", enc->GetFullName().c_str()));
			}
			SharedStr result;
			for (SizeT i = 0, n = parts.size(); i != n; ++i)
			{
				if (i)
					result = result + SharedStr(i + 1 == n ? " and " : ", ");
				result = result + parts[i];
			}
			return result;
		}
	}

	// #1366: a meta function call, such as for_each_nedv, in the body of a function that is
	// applied in an expression, F(args), cannot be reduced: its result is a set of items that
	// only a copy of the function, made with 'instantiate F(args)', has. The message says what
	// can be done instead. When an argument of the call depends on a parameter, it says which,
	// as the definition check decides it (AnalyseBodyCallArgs); expression strings, such as
	// 'x * 2.0', are not parsed for the names they mention. When no argument does, the call
	// can be moved into the container that holds the function. A copy made with instantiate
	// accepts the call in either case. And for loop and iterate, which repeat a step, fold and
	// fold_c do that inside a function body.
	[[noreturn]] void FunctionApplication::ThrowMetaCallInBody(const AbstrOperGroup* og, TokenID headID, const TreeItem* refScope, LispPtr argsList) const
	{
		// the name a call uses: a variant is called by the name of its set
		const TreeItem* callee = m_FuncItem;
		if (auto parent = callee->GetTreeParent(); parent && TreeItem_IsFunctionVariantSet(parent.get()))
			callee = parent.get();
		SharedStr calleeName(callee->GetNameID().AsStrRangeLock());

		SharedStr msg = mySSPrintF("'{}': meta function call is not supported inside function bodies when the function is applied in an expression; here in the body of '{}'."
			, headID, m_FuncItem->GetFullName().c_str());

		auto deps = AnalyseBodyCallArgs(m_FuncItem, m_Params, refScope, argsList);
		SharedStr dependent;
		bool allClosed = !deps.empty();
		for (SizeT k = 0; k != deps.size(); ++k)
		{
			allClosed = allClosed && deps[k].closed;
			if (deps[k].refs.empty())
				continue;
			if (dependent.empty())
				dependent = mySSPrintF("Argument {} of {} depends on {}", k + 1, headID, DescribeOpenRefs(deps[k].refs).c_str());
			else
				dependent = dependent + mySSPrintF("; argument {} depends on {}", k + 1, DescribeOpenRefs(deps[k].refs).c_str());
		}
		if (!dependent.empty())
			msg = msg + mySSPrintF(" {}.", dependent.c_str());
		if (allClosed)
		{
			const TreeItem* container = m_FuncItem->GetTreeParent().get();
			while (container && container->IsFunctionItem())
				container = container->GetTreeParent().get();
			// the root of a configuration has an empty full name
			SharedStr where = (container && container->GetTreeParent())
				? mySSPrintF("the container '{}'", container->GetFullName().c_str())
				: SharedStr("the root container of the configuration");
			msg = msg + mySSPrintF(" No argument depends on a parameter of the function: move the call into {}, which holds the function, and refer to the items that it makes from the body."
				, where.c_str());
		}
		msg = msg + mySSPrintF(" A copy of the function made with 'container c := instantiate {}(...)' {}accepts the call."
			, calleeName.c_str(), allClosed ? "also " : "");
		if (og->GetNameID() == t_Loop || og->GetNameID() == t_Iterate)
			msg = msg + SharedStr(" To repeat a step inside a function body, use fold(domain, step, initial state) or fold_c(step, condition, maxN, initial state); 'container trace := instantiate fold(...)' in the body keeps the state after each step as an item.");
		throwErrorD("ExprParser", msg.c_str());
	}

	LispRef FunctionApplication::ReduceBodyItem(const TreeItem* bodyItem)
	{
		auto memo = m_Reductions.find(bodyItem);
		if (memo != m_Reductions.end())
			return memo->second;

		if (!m_InProgress.insert(bodyItem).second)
			throwErrorF("ExprParser", "'{}': circular reference in function body"
				, bodyItem->GetFullName().c_str());

		LispRef result;
		SharedStr exprStr = bodyItem->GetExpr();
		if (exprStr.empty())
		{
			if (IsUnit(bodyItem))
				result = bodyItem->GetCheckedKeyExpr(); // local base unit: nominal identity, shared by all applications
			else
				throwErrorF("ExprParser", "'{}': local item without calculation rule cannot be used in an inlined function application"
					, bodyItem->GetFullName().c_str());
		}
		else
		{
			if (AbstrCalculator::MustEvaluate(exprStr.c_str()))
				throwErrorF("ExprParser", "'{}': leading-'=' string indirection is not supported inside function bodies"
					, bodyItem->GetFullName().c_str());
			auto bodyCalc = AbstrCalculator::ConstructFromStr(bodyItem, exprStr, CalcRole::Calculator);
			auto refScope = bodyItem->GetTreeParent(); // names resolve from the referencing item's own scope outward, as in instantiated form
			MG_CHECK(refScope);
			LispRef expr = RewriteExpr(bodyCalc->GetLispExprOrg());
			// #1365: 'instantiate G(args)', with G a function and not fold or fold_c
			if (expr.IsRealList() && expr.Left().IsSymb() && expr.Left().GetSymbID() == t_InstantiateItem
				&& expr.Right().Left().IsRealList() && expr.Right().Left().Left().IsSymb()
				&& !IsFoldHead(expr.Right().Left().Left().GetSymbID()))
				result = ReduceBodyInstance(bodyItem, refScope.get(), expr.Right().Left());
			else
			{
				// #1365: when the rule is the application of a function (or a fold) whose result
				// declares sub-items, member access to this item finds them under the item
				std::shared_ptr<const StructuredFunctionResult> structured;
				result = SubstituteBodyExpr(refScope.get(), expr, &structured);
				if (structured)
					m_StructuredByItem[bodyItem] = std::move(structured);
			}
		}

		m_InProgress.erase(bodyItem);
		m_Reductions[bodyItem] = result;
		return FoldBodyChecks(bodyItem, result);
	}

	// #1431: the IntegrityChecks that guard `bodyItem` in an instantiated copy of the function, its
	// own and those of the items it lies in up to and including the function item, folded around
	// its reduced key `key` as TreeItem_CreateCheckedExpr does for a configured item, so that a
	// direct call checks what 'instantiate' checks, and as lazily: only for the body items that
	// the result needs. On entry m_Reductions holds the unchecked key, which a condition that
	// refers to the guarded item takes, as its raw key in the instantiated form (#1180); the
	// reductions made while the conditions are reduced are dropped afterwards, because the ones
	// that depend on `bodyItem` hold that unchecked key
	LispRef FunctionApplication::FoldBodyChecks(const TreeItem* bodyItem, LispRef key)
	{
		if (m_InstancesByItem.contains(bodyItem) || IsFoldTraceKey(key))
			return key; // no value of its own to guard (#1347, #1365); its items have their own checks
		bool isUnit = IsUnit(bodyItem);
		std::vector<const TreeItem*> guardians;
		for (const TreeItem* g = bodyItem; g; g = (g == m_FuncItem) ? nullptr : g->GetTreeParent().get())
		{
			if (!integrityCheckPropDefPtr->HasNonDefaultValue(g))
				continue;
			if (isUnit)
			{
				if (g == bodyItem)
					throwErrorF("ExprParser", "'{}': an IntegrityCheck on a unit in a function body is not evaluated when the function is applied as a value; use 'instantiate {}(...)', or check the arguments at the call"
						, bodyItem->GetFullName().c_str(), m_FuncItem->GetNameID());
				continue; // the data items that use this unit carry the check of an enclosing item
			}
			guardians.push_back(g);
		}
		if (guardians.empty())
			return key;

		auto reductionsBefore = m_Reductions;
		for (const TreeItem* guardian : guardians)
		{
			SharedStr checkStr = integrityCheckPropDefPtr->GetValue(guardian);
			if (AbstrCalculator::MustEvaluate(checkStr.c_str()))
				throwErrorF("ExprParser", "'{}': leading-'=' string indirection is not supported in an IntegrityCheck inside a function body"
					, guardian->GetFullName().c_str());
			auto checkCalc = AbstrCalculator::ConstructFromStr(guardian, checkStr, CalcRole::Checker);
			// names resolve as in the rule of a data item: from the scope it lies in; for a container,
			// such as the function item with its parameters, from the container itself
			const TreeItem* refScope = (IsDataItem(guardian) && guardian != m_FuncItem) ? guardian->GetTreeParent().get() : guardian;
			MG_CHECK(refScope);
			LispRef cond = SubstituteBodyExpr(refScope, RewriteExpr(checkCalc->GetLispExprOrg()));
			key = ExprList(token::integrity_check, key, cond);
			if (m_SubstBuff)
			{
				SharedStr where = mySSPrintF("of {}", guardian->GetFullName());
				if (!m_SubstBuff->m_FunctionCall.empty())
					where += mySSPrintF(" in the call {}", m_SubstBuff->m_FunctionCall);
				m_SubstBuff->m_FoldedBodyChecks.push_back({ cond, checkStr, where });
			}
		}
		reductionsBefore[bodyItem] = key;
		m_Reductions = std::move(reductionsBefore);
		return key;
	}

	// #1365: 'instantiate G(args)' as the rule of a body item, with G a function. A function that is
	// applied as a value makes no items, so the copy of G that the rule asks for is the application
	// of G to these arguments, kept for the body item. Member access, c/total, reduces the item of G
	// that it names in that application, as a reference to it in the body of G would, and only the
	// items that are named. The arguments are bound and checked here, as for a call of G, so an
	// argument that does not fit is reported even when no item of the copy is used. The copy has no
	// value of its own: its key is a marker that member access recognises, and a bare reference to
	// the body item is refused
	LispRef FunctionApplication::ReduceBodyInstance(const TreeItem* bodyItem, const TreeItem* refScope, LispPtr innerCall)
	{
		TokenID calleeID = innerCall.Left().GetSymbID();
		std::shared_ptr<FunctionBinding> paramBinding;
		auto headFn = ResolveBodyHeadFunction(refScope, calleeID, &paramBinding);
		MG_CHECK(headFn);
		std::vector<CallArg> args;
		for (LispPtr a = innerCall.Right(); !a.EndP(); a = a.Right())
		{
			LispPtr ae = a.Left();
			if (ae.IsSymb() && IsRestParamSymbol(ae.GetSymbID()))
			{
				if (!a.Right().EndP())
					throwErrorF("ExprParser", "'{}': rest parameter '{}' must be the trailing argument of the call"
						, m_FuncItem->GetFullName().c_str(), ae.GetSymbStr().c_str());
				SpliceRestArgs(args); // '...x' passed on: splice the captured tail
				break;
			}
			args.push_back(ResolveBodyArg(refScope, ae));
		}
		FunctionBinding calleeBinding = paramBinding ? *paramBinding : *MakeAllHoles(headFn);
		if (!paramBinding && !calleeBinding.env && IsNestedInside(headFn.get(), m_FuncItem))
			calleeBinding.env = MakeCurrentEnv(); // #1166: a nested function sees the enclosing parameters
		FunctionBinding merged = MergeBinding(calleeBinding, args);
		if (merged.NrHoles() != 0)
			throwErrorF("ExprParser", "'{}': 'instantiate {}(...)' leaves {} argument(s) open; a copy of a function takes all its arguments (body of function '{}')"
				, bodyItem->GetFullName().c_str(), calleeID, merged.NrHoles(), m_FuncItem->GetFullName().c_str());
		// §5.7: a set of variants, named or bound to a parameter, chooses by the types of the arguments, as a call does
		if (TreeItem_IsFunctionVariantSet(merged.funcItem.get()))
			merged = ChooseVariantBinding(merged, m_SubstBuff, m_ErrorHolder);

		auto instance = std::make_shared<FunctionApplication>();
		instance->m_FuncItem = merged.funcItem.get(); // a function of the configuration, which outlives this reduction
		instance->m_Parent = this;                    // recursion detection; `this` outlives the instance, which it owns
		instance->m_SubstBuff = m_SubstBuff;
		instance->m_ErrorHolder = m_ErrorHolder;
		instance->m_Env = merged.env;
		for (const auto& slot : merged.slots)
			instance->PushArg(slot);
		instance->BindArgs();
		m_InstancesByItem[bodyItem] = instance;

		// the marker: (instantiate_item (<G> <argument keys>)), never a value
		LispRef argList;
		for (auto ri = merged.slots.rbegin(); ri != merged.slots.rend(); ++ri)
			if (!ri->key.EndP())
				argList = LispRef(ri->key, argList);
		return ExprList(t_InstantiateItem, LispRef(LispRef(TokenID(merged.funcItem->GetFullName())), std::move(argList)));
	}

	LispRef FunctionApplication::ResolveInstanceMember(const TreeItem* bodyItem, CharPtrRange relPath, CharPtr fullStr, SharedTreeItem* foundItemPtr, std::shared_ptr<const StructuredFunctionResult>* structuredPtr)
	{
		auto iit = m_InstancesByItem.find(bodyItem);
		MG_CHECK(iit != m_InstancesByItem.end());
		FunctionApplication& instance = *iit->second;
		const TreeItem* copied = instance.m_FuncItem;

		CharPtr slash = std::find(relPath.first, relPath.second, DELIMITER_CHAR);
		SharedStr memberName(CharPtrRange(relPath.first, slash));
		auto member = copied->GetConstSubTreeItemByID(GetTokenID_mt(relPath.first, slash));
		if (!member)
		{
			SharedStr items;
			for (const TreeItem* c = copied->_GetFirstSubItem(); c; c = c->GetNextItem())
				if (!c->IsFunctionItem())
					items = items + SharedStr(items.empty() ? "" : ", ") + mySSPrintF("'{}'", c->GetNameID());
			throwErrorF("ExprParser", "'{}': '{}' is a copy of function '{}', made with 'instantiate', and that function has no item '{}'; it has {} (body of function '{}')"
				, fullStr, bodyItem->GetFullName().c_str(), copied->GetFullName().c_str(), memberName.c_str()
				, items.empty() ? "none" : items.c_str(), m_FuncItem->GetFullName().c_str());
		}
		if (member->IsFunctionItem())
			throwErrorF("ExprParser", "'{}': '{}' is a function defined in '{}'; in the copy that '{}' is, it can be applied only by the items of that copy (body of function '{}')"
				, fullStr, memberName.c_str(), copied->GetFullName().c_str(), bodyItem->GetFullName().c_str(), m_FuncItem->GetFullName().c_str());
		// the rest of the path is a reference in the body of the copied function, from its root
		return instance.ResolveBodySymbol(copied, GetTokenID_mt(relPath.first, relPath.second), foundItemPtr, structuredPtr);
	}

	void FunctionApplication::RefuseValueless(const TreeItem* bodyItem, LispPtr key, CharPtr fullStr) const
	{
		if (auto iit = m_InstancesByItem.find(bodyItem); iit != m_InstancesByItem.end())
		{
			const TreeItem* copied = iit->second->m_FuncItem;
			throwErrorF("ExprParser", "'{}': the copy of function '{}' that 'instantiate {}(...)' makes has no value of its own; refer to one of its items, such as {}/{} (body of function '{}')"
				, fullStr, copied->GetFullName().c_str(), copied->GetNameID(), fullStr, TreeItem_GetFunctionResultName(copied), m_FuncItem->GetFullName().c_str());
		}
		if (IsFoldTraceKey(key)) // #1347
			throwErrorF("ExprParser", "'{}': the container that 'instantiate fold(...)' makes has no value of its own; refer to {}/result, or to a step such as {}/step0 (body of function '{}')"
				, fullStr, fullStr, fullStr, m_FuncItem->GetFullName().c_str());
	}

	LispRef FunctionApplication::SubstituteBodyExpr(const TreeItem* refScope, LispPtr expr, std::shared_ptr<const StructuredFunctionResult>* structuredPtr)
	{
		if (expr.EndP())
			return expr;

		if (expr.IsRealList())
		{
			MG_CHECK(expr.Left().IsSymb());
			LispRef head = expr.Left();
			TokenID headID = head.GetSymbID();

			if (headID == token::sourceDescr)
				return ResolveBodySymbol(refScope, expr.Right().Left().GetSymbID(), nullptr, structuredPtr);

			if (headID == token::arrow || headID == token::scope || headID == token::subitem)
				throwErrorF("ExprParser", "the '{}' construct is not yet supported inside inlined function bodies"
					"; bind the function application to a container to use the instantiating form"
					, headID);

			// §5.10 applied call result in a data position: must reduce all the way to data
			if (headID == t_ApplyValue)
			{
				CallArg r = ResolveBodyArg(refScope, expr);
				if (r.binding)
					throwErrorF("ExprParser", "a function value can only be applied with '(...)', passed as an argument, or returned as a result");
				if (structuredPtr)
					*structuredPtr = std::move(r.structuredResult);
				return r.key;
			}

			// #1347: fold(...) or fold_c(...) in a data position: the final state, with the
			// declared sub-items of a structured state
			if (IsFoldHead(headID))
			{
				CallArg r = ResolveBodyArg(refScope, expr);
				if (structuredPtr)
					*structuredPtr = std::move(r.structuredResult);
				return r.key;
			}

			// #1347: 'instantiate fold(...)' or 'instantiate fold_c(...)' as the rule of a body
			// item. A function applied as a value has no items, so the states after the steps
			// become sub-items by key, step0, step1, ..., and result, recorded for the body item,
			// where member access finds them as it finds the sub-items of a structured fold
			// state. Its key is no value: a bare reference to the body item is refused.
			// 'instantiate G(...)' of a function G is handled by ReduceBodyItem when it is the
			// whole rule of a body item (#1365), and refused anywhere else
			if (headID == t_InstantiateItem)
			{
				LispPtr innerCall = expr.Right().Left();
				MG_CHECK(innerCall.IsRealList() && innerCall.Left().IsSymb());
				TokenID calleeID = innerCall.Left().GetSymbID();
				if (!IsFoldHead(calleeID))
					throwErrorF("ExprParser", "'instantiate {}(...)' in the body of function '{}' can only be the whole calculation rule of a body item, as in 'container c := instantiate {}(...)', whose items are then c/name"
						, calleeID, m_FuncItem->GetFullName().c_str(), calleeID);
				std::vector<CallArg> foldArgs;
				for (LispPtr a = innerCall.Right(); !a.EndP(); a = a.Right())
					foldArgs.push_back(ResolveBodyArg(refScope, a.Left()));
				std::vector<CallArg> trace;
				auto result = ReduceFoldCall(calleeID, foldArgs, this, m_SubstBuff, m_ErrorHolder, &trace);
				RejectNestedFunctionResultMetaCall(result.key);
				if (structuredPtr)
					*structuredPtr = MakeFoldTrace(trace, result);
				return ExprList(t_InstantiateItem, result.key);
			}

			const AbstrOperGroup* og = AbstrOperGroup::FindName(headID);
			assert(og);
			// arity-aware head dispatch: an argument count no operator member accepts may
			// be served by a same-named function (prelude folds, log(x,base), ...).
			// The count is the EFFECTIVE arity: a trailing '...x' rest symbol expands to
			// its captured argument count -- this is what lets a fold body's recursive
			// call resolve to the binary OPERATOR on the last step (rest = 1 element)
			// and back to the function while more remain
			bool arityFallback = false;
			if (!og->IsTemplateCall())
			{
				UInt32 nrCallArgs = 0;
				for (LispPtr argPtr = expr.Right(); argPtr.IsRealList(); argPtr = argPtr.Right())
				{
					LispPtr a = argPtr.Left();
					if (a.IsSymb() && IsRestParamSymbol(a.GetSymbID()) && argPtr.Right().EndP())
					{
						nrCallArgs += m_ArgKeys.size() - (TreeItem_GetFunctionParamCount(m_FuncItem) - 1);
						break;
					}
					++nrCallArgs;
				}
				arityFallback = !og->AcceptsArity(nrCallArgs);
			}
			if (og->IsTemplateCall() || arityFallback)
			{
				// a function application in a data (body-expression) position: resolve the
				// head to a function value (a function-valued parameter's binding, or a
				// plain import), fill its holes with the call arguments, and reduce; a
				// residual (partially applied) result cannot stand in a data position.
				std::shared_ptr<FunctionBinding> paramBinding;
				auto headFn = ResolveBodyHeadFunction(refScope, headID, &paramBinding, /*mayFail*/ arityFallback);
				if (headFn)
				{
					std::vector<CallArg> holeFills;
					for (LispPtr argPtr = expr.Right(); !argPtr.EndP(); argPtr = argPtr.Right())
					{
						LispPtr a = argPtr.Left();
						if (a.IsSymb() && IsRestParamSymbol(a.GetSymbID()))
						{
							if (!argPtr.Right().EndP())
								throwErrorF("ExprParser", "'{}': rest parameter '{}' must be the trailing argument of the call"
									, m_FuncItem->GetFullName().c_str(), a.GetSymbStr().c_str());
							SpliceRestArgs(holeFills); // '...x' passed on: splice the captured tail
							break;
						}
						holeFills.push_back(ResolveBodyArg(refScope, a));
					}

					// §5.7: a variant set called from a body, by name or through a parameter,
					// dispatches by argument type in ReduceMerged, exactly like the direct-call
					// site (also reached by '...x' recursive fold steps)
					FunctionBinding calleeBinding = paramBinding ? *paramBinding : *MakeAllHoles(headFn);
					if (!paramBinding && !calleeBinding.env && IsNestedInside(headFn.get(), m_FuncItem))
						calleeBinding.env = MakeCurrentEnv(); // #1166: nested callee sees the enclosing parameters

					FunctionBinding merged = MergeBinding(calleeBinding, holeFills);
					if (merged.NrHoles() != 0)
						throwErrorF("ExprParser", "'{}': a partial application can only be passed as an argument, not used as a value"
							, headID);
					// #1365: with the sub-items that the result of the callee declares
					return ReduceMerged(merged, this, m_SubstBuff, m_ErrorHolder, structuredPtr);
				}
				// arity-fallback probe found no function: fall through to the operator path,
				// whose FindOper reports the arity error
			}
			if (!og->MustCacheResult())
			{
				if (!og->AllowsAsFunctionResult())
					ThrowMetaCallInBody(og, headID, refScope, expr.Right()); // #1366

				// A result-eligible generating call survives beta reduction so the
				// caller's typed holder can instantiate it.  Tree arguments must remain
				// item references; calculated arguments are reduced normally.  Embedding
				// sites reject a surviving call before placing it in another expression.
				std::vector<LispRef> substArgs;
				arg_index argNr = 0;
				for (LispPtr argPtr = expr.Right(); !argPtr.EndP(); argPtr = argPtr.Right(), ++argNr)
				{
					LispPtr a = argPtr.Left();
					auto argPolicy = og->GetArgPolicy(argNr, nullptr);
					if (argPolicy == oper_arg_policy::calc_never || argPolicy == oper_arg_policy::is_templ)
					{
						CallArg bound = ResolveBodyArg(refScope, a);
						if (!bound.item)
							throwErrorF("ExprParser", "'{}': argument {} of meta function '{}' must reduce to a direct item reference"
								, m_FuncItem->GetFullName().c_str(), argNr + 1, headID);
						substArgs.emplace_back(TokenID(bound.item->GetFullName()));
					}
					else
					{
						auto substArg = SubstituteBodyExpr(refScope, a);
						RejectNestedFunctionResultMetaCall(substArg);
						substArgs.push_back(std::move(substArg));
					}
				}

				LispRef argList;
				for (auto ri = substArgs.rbegin(); ri != substArgs.rend(); ++ri)
					argList = LispRef(*ri, argList);
				return LispRef(head, std::move(argList));
			}

			// ordinary operator application: substitute the arguments
			std::vector<LispRef> substArgs;
			for (LispPtr argPtr = expr.Right(); !argPtr.EndP(); argPtr = argPtr.Right())
			{
				LispPtr a = argPtr.Left();
				if (a.IsSymb() && IsRestParamSymbol(a.GetSymbID()))
				{
					// trailing '...x' into an OPERATOR call: splice the captured argument
					// keys (a fold body's last recursive step lands here: rest = 1 element
					// -> the binary operator)
					if (!argPtr.Right().EndP())
						throwErrorF("ExprParser", "'{}': rest parameter '{}' must be the trailing argument of the call"
							, m_FuncItem->GetFullName().c_str(), a.GetSymbStr().c_str());
					for (UInt32 k = TreeItem_GetFunctionParamCount(m_FuncItem) - 1; k != m_ArgKeys.size(); ++k)
					{
						if (m_ArgBindings[k] || m_ArgLiterals[k])
							throwErrorF("ExprParser", "'{}': a function value or container literal in '...{}' cannot be passed to operator '{}'"
								, m_FuncItem->GetFullName().c_str(), a.GetSymbStr().c_str(), headID);
						RejectNestedFunctionResultMetaCall(m_ArgKeys[k]);
						substArgs.push_back(m_ArgKeys[k]);
					}
					break;
				}
				auto substArg = SubstituteBodyExpr(refScope, a);
				RejectNestedFunctionResultMetaCall(substArg);
				substArgs.push_back(std::move(substArg));
			}

			LispRef argList;
			for (auto ri = substArgs.rbegin(); ri != substArgs.rend(); ++ri)
				argList = LispRef(*ri, argList);

			LispRef result = RewriteExprTop(LispRef(head, std::move(argList)));

			if (og->CanResultToConfigItem())
			{
				DataControllerRef dc = GetOrCreateDataController(result);
				auto supplier = dc->MakeResult();
				if (!supplier)
				{
					dms_assert(dc->WasFailed(FailType::MetaInfo));
					m_ErrorHolder->ThrowFail(dc.get());
				}
				if (!supplier->IsCacheItem())
					result = supplier->GetCheckedKeyExpr();
			}
			return result;
		}

		if (expr.IsSymb())
		{
			TokenID symbID = expr.GetSymbID();
			if (token::isConst(symbID))
				return ExprList(symbID);
			if (ValueClass::FindByScriptName(symbID))
				return List(LispRef(expr)); // unitName -> [UnitName []], i.e. unitName()
			return ResolveBodySymbol(refScope, symbID, nullptr, structuredPtr);
		}

		return expr; // numeric, string and UInt64 literals
	}

	// §5.10: look a name up in the captured closure environment(s): the enclosing
	// applications' parameters, nearest enclosure first. Returns the captured argument, or
	// null when the name is not bound there.
	const CallArg* FunctionApplication::FindEnvArg(TokenID symbID) const
	{
		for (auto env = m_Env; env; env = env->next)
		{
			UInt32 i = 0;
			for (const TreeItem* c = env->funcItem->_GetFirstSubItem(); c && i < env->args.size(); c = c->GetNextItem(), ++i)
				if (c->GetNameID() == symbID)
					return &env->args[i];
		}
		return nullptr;
	}

	namespace {
		// #1365: what TreeItem::GetCurrItem(path) finds below a calculation result, for the check on a
		// misspelt sub-item in ResolveBodySymbol. GetCurrItem reads the sub-items of each item on the
		// path, and when the name is not among them those of the item it refers to, and asserts that the
		// meta info of each of them is ready (TreeItem::GetCurrFirstSubItem). Here the result has just
		// been made, and its meta info has not been updated yet, so the sub-items are read raw. That is
		// complete for a cache item: its operator makes its sub-items with it, and updating its meta
		// info copies none into it (TreeItem_MergeReferredCacheRoot skips that copy for a cache item).
		// For another item, one that a cache item refers to, it is complete only once its meta info is
		// ready; before that the check cannot know (unknown), and the reference goes to the SubItem
		// operator, which decides once its argument is ready, as it did before the check.
		enum class ResultSubItem { found, missing, unknown };

		ResultSubItem LookupResultSubItem(const TreeItem* item, CharPtrRange path)
		{
			auto isReady = [](const TreeItem* ti) { return ti->IsCacheItem() || ti->Was(ProgressState::MetaInfo) || ti->WasFailed(); };
			std::vector<std::shared_ptr<const TreeItem>> referred; // keeps each referred item alive while it is read
			CharPtr segBegin = path.begin();
			while (true)
			{
				CharPtr segEnd = std::find(segBegin, path.end(), DELIMITER_CHAR);
				TokenID id = GetTokenID_mt(segBegin, segEnd);
				const TreeItem* found = nullptr;
				for (const TreeItem* curr = item; curr && !found; )
				{
					if (!isReady(curr))
						return ResultSubItem::unknown;
					for (auto sub = curr->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
						if (sub->GetNameID() == id)
						{
							found = sub;
							break;
						}
					if (!found)
					{
						referred.emplace_back(curr->GetCurrRefItem());
						curr = referred.back().get();
					}
				}
				if (!found)
					return ResultSubItem::missing;
				if (segEnd == path.end())
					return ResultSubItem::found;
				item = found;
				segBegin = segEnd + 1;
			}
		}

		// §5.9: a name bound to a container literal, directly as a parameter or captured from an
		// enclosing application: a bare use (slash == e) is the domain of the literal, and
		// 'name/member' the value of the named member; `boundAs` says how, for the messages
		LispRef ResolveLiteralUse(const ContainerLiteralArg& lit, CharPtr fullStr, TokenID name, CharPtr slash, CharPtr e, CharPtr boundAs)
		{
			if (slash == e)
			{
				if (!lit.hasDomain)
					throwErrorF("ExprParser", "'{}': the container literal {} '{}' has no domain unit and cannot be used as a unit"
						, fullStr, boundAs, name);
				return lit.domainKey;
			}
			TokenID memberName = GetTokenID_mt(slash + 1, e);
			for (const auto& mv : lit.members)
				if (mv.first == memberName)
					return mv.second;
			throwErrorF("ExprParser", "'{}': the container literal {} '{}' has no member '{}'"
				, fullStr, boundAs, name, SharedStr(CharPtrRange(slash + 1, e)).c_str());
		}
	}

	LispRef FunctionApplication::ResolveBodySymbol(const TreeItem* refScope, TokenID symbID, SharedTreeItem* foundItemPtr, std::shared_ptr<const StructuredFunctionResult>* structuredPtr)
	{
		SharedStr fullStr(symbID.AsStrRangeLock());
		CharPtr b = fullStr.begin(), e = fullStr.send();

		if (b != e && (*b == '.' || *b == '/'))
			throwErrorF("ExprParser", "'{}': dot-relative and absolute references are not supported inside function bodies"
				, fullStr.c_str());

		CharPtr slash = std::find(b, e, '/');
		TokenID firstTok = (slash == e) ? symbID : GetTokenID_mt(b, slash);

		// nearest-scope resolution: from the referencing item's scope outward, up to and
		// including the function item -- matching the resolution order of the instantiated form
		for (const TreeItem* scope = refScope; scope; scope = scope->GetTreeParent().get())
		{
			bool atFuncRoot = (scope == m_FuncItem);
			auto child = scope->GetConstSubTreeItemByID(firstTok);
			if (child)
			{
				// parameter?
				for (UInt32 i = 0, n = m_Params.size(); i != n; ++i)
					if (m_Params[i] == child.get())
					{
						if (child.get() == m_RestParam)
							throwErrorF("ExprParser", "'{}': parameter '{}' is a '...' rest parameter; it can only be passed on as the trailing argument of a function call"
								, m_FuncItem->GetFullName().c_str(), child->GetNameID());
						// §5.9 parameter bound to a container literal: reduce a bare use to the
						// domain and 'param/member' to the named member value -- no arg item exists
						if (m_ArgLiterals[i])
						{
							if (foundItemPtr)
								*foundItemPtr = nullptr;
							return ResolveLiteralUse(*m_ArgLiterals[i], fullStr.c_str(), firstTok, slash, e, "bound to parameter");
						}

						bool boundToFunction = (m_ArgBindings[i] != nullptr);
						if (slash == e)
						{
							if (boundToFunction)
								throwErrorF("ExprParser", "'{}': a function-valued parameter can only be applied or passed on as an argument"
									, fullStr.c_str());
							if (foundItemPtr)
								*foundItemPtr = m_ArgItems[i];
							if (structuredPtr)
								*structuredPtr = m_ArgStructured[i]; // #1347: the result of a function application passes its declared sub-items on
							return m_ArgKeys[i];
						}
						// member access through a (structured or composite-typed) parameter:
						// descend into the actual argument only (never its ancestors)
						auto argItem = m_ArgItems[i];
						if (!argItem && m_ArgStructured[i])
						{
							// #1347: the result of a function application, such as the state of
							// a fold, carries the keys of the sub-items its function declares
							LispRef memberKey = FindStructuredMember(*m_ArgStructured[i], CharPtrRange(slash + 1, e));
							if (memberKey.EndP())
								throwErrorF("ExprParser", "'{}': the value bound to parameter '{}' is the result of a function that declares no sub-item '{}'"
									, fullStr.c_str(), firstTok, SharedStr(CharPtrRange(slash + 1, e)).c_str());
							if (foundItemPtr)
								*foundItemPtr = nullptr;
							return memberKey;
						}
						if (!argItem)
							throwErrorF("ExprParser", "'{}': member access through parameter '{}' requires the corresponding argument to be a direct item reference"
								, fullStr.c_str(), firstTok);
						if (boundToFunction)
							throwErrorF("ExprParser", "'{}': member access through a function-valued parameter is not supported"
								, fullStr.c_str());
						auto member = FindSubItem(argItem.get(), SharedStr(CharPtrRange(slash + 1, e)));
						if (!member)
							throwErrorF("ExprParser", "'{}': the argument '{}' bound to parameter '{}' has no member '{}'"
								, fullStr.c_str(), argItem->GetFullName().c_str(), firstTok
								, SharedStr(CharPtrRange(slash + 1, e)).c_str());
						member->UpdateMetaInfo();
						if (m_SubstBuff)
							registerSupplier(*m_SubstBuff, member.get());
						if (foundItemPtr)
							*foundItemPtr = member;
						return member->GetCheckedKeyExpr();
					}

				// local body item (possibly a nested path into it)
				SharedTreeItem target = child;
				if (slash != e)
				{
					// §12.7 slSubItemCall tranche: descend the DECLARED structure
					// segment-wise; a miss below an item WITH a calculation rule
					// resolves INTO its computed result -- slSubItemCall(reducedKey,
					// rest), the cache layer's canonical sub-item form (u/Values on
					// u := unique(x) & co.). SubItemOperator reports a missing
					// member per application; meta rules keep their own rejection
					// (ReduceBodyItem throws it). The deepest rule-bearing item on
					// the walked path wins (its members are keyed from itself);
					// rule-less misses keep the FindSubItem report exactly as before.
					CharPtr segBegin = slash + 1;
					std::vector<std::pair<SharedTreeItem, CharPtr>> descended;
					descended.emplace_back(target, segBegin);
					while (segBegin != e)
					{
						CharPtr segEnd = std::find(segBegin, e, DELIMITER_CHAR);
						auto sub = target->GetConstSubTreeItemByID(GetTokenID_mt(segBegin, segEnd));
						if (!sub)
						{
							for (auto ri = descended.rbegin(); ri != descended.rend(); ++ri)
								if (!ri->first->GetExpr().empty())
								{
									LispRef baseKey = ReduceBodyItem(ri->first.get());
									// #1365: a local whose rule is 'instantiate G(args)' has the items of G
									if (m_InstancesByItem.contains(ri->first.get()))
										return ResolveInstanceMember(ri->first.get(), CharPtrRange(ri->second, e), fullStr.c_str(), foundItemPtr, structuredPtr);
									// #1347: a local whose rule is a fold has the declared
									// sub-items of the fold's state, and a local whose rule is
									// 'instantiate fold(...)' the states after its steps;
									// #1365: a local whose rule applies a function has the
									// sub-items that the result of that function declares.
									// A sub-item they do not declare, such as one that the
									// operator of the result computes, goes on as before
									if (auto sit = m_StructuredByItem.find(ri->first.get()); sit != m_StructuredByItem.end())
									{
										if (LispRef memberKey = FindStructuredMember(*sit->second, CharPtrRange(ri->second, e)); !memberKey.EndP())
										{
											if (foundItemPtr)
												*foundItemPtr = nullptr;
											return memberKey;
										}
										if (IsFoldTraceKey(baseKey))
										{
											SizeT nrSteps = sit->second->subItems.size() - 1; // the last one is result
											SharedStr steps = nrSteps == 0 ? SharedStr("") : nrSteps == 1 ? SharedStr("step0 and ") : mySSPrintF("step0 to step{} and ", nrSteps - 1);
											throwErrorF("ExprParser", "'{}': '{}' has the sub-items {}result, one per step that the fold took and the final state; '{}' is not among them (body of function '{}')"
												, fullStr.c_str(), ri->first->GetFullName().c_str(), steps.c_str()
												, SharedStr(CharPtrRange(ri->second, e)).c_str(), m_FuncItem->GetFullName().c_str());
										}
									}
									// A CONFIG-item reference (a sourceDescr key: the
									// local's rule was a bare import/def-scope/param alias
									// to a config item) is NOT a cache result, so the
									// cache-layer SubItemOperator cannot take it as a base.
									// But the member is directly resolvable: descend the
									// remaining path against the referenced config item and
									// emit that item's own key -- exactly as member access
									// through a structured parameter does (see above) --
									// instead of routing through the cache layer.
									if (baseKey.IsRealList() && baseKey.Left().IsSymb()
										&& baseKey.Left().GetSymbID() == token::sourceDescr)
									{
										LispPtr fullNameRef = baseKey.Right().Left();
										if (fullNameRef.IsSymb())
										{
											// materialize the name first: a TokenStr range holds the
											// token-registry lock, which ResolveItemPath (parse-capable) must not span
											SharedStr baseName(fullNameRef.GetSymbID().AsStrRangeLock());
											if (auto baseItem = m_FuncItem->ResolveItemPath(baseName))
											{
												// FindSubItem throws a clean FindSubItem error on a genuinely missing member
												auto member = FindSubItem(baseItem.get(), SharedStr(CharPtrRange(ri->second, e)));
												member->UpdateMetaInfo();
												if (m_SubstBuff)
													registerSupplier(*m_SubstBuff, member.get());
												if (foundItemPtr)
													*foundItemPtr = member;
												return member->GetCheckedKeyExpr();
											}
										}
										break; // config base could not be resolved -> keep the pre-tranche throw
									}
									// #1365: a sub-item that the calculation of the item does not make
									// either fails now, with the path and the function, instead of in
									// the SubItem operator, which can only name the nameless result
									// item. The test is the one that operator makes; when the result
									// cannot be made, the application reports that as before, and when
									// its meta info is not ready yet, the SubItem operator decides
									{
										SharedStr rest(CharPtrRange(ri->second, e));
										if (auto baseDC = GetOrCreateDataController(baseKey))
											if (auto baseRes = baseDC->MakeResult(); baseRes && baseRes->IsCacheItem() && LookupResultSubItem(baseRes.get(), CharPtrRange(ri->second, e)) == ResultSubItem::missing)
											{
												SharedStr declared;
												if (auto sit = m_StructuredByItem.find(ri->first.get()); sit != m_StructuredByItem.end())
													for (const auto& m : sit->second->subItems)
														declared = declared + SharedStr(declared.empty() ? "; the function or fold whose result it is declares " : ", ") + mySSPrintF("'{}'", m.id);
												throwErrorF("ExprParser", "'{}': Cannot find '{}' from '{}', a body item of function '{}'{}"
													, fullStr.c_str(), rest.c_str(), ri->first->GetFullName().c_str(), m_FuncItem->GetFullName().c_str(), declared.c_str());
											}
									}
									if (foundItemPtr)
										*foundItemPtr = nullptr;
									return slSubItemCall(std::move(baseKey), CharPtrRange(ri->second, e));
								}
							throwErrorF("FindSubItem", "Cannot find {} from {}"
								, SharedStr(CharPtrRange(segBegin, segEnd)), target->GetFullName().c_str());
						}
						target = sub;
						segBegin = (segEnd == e) ? e : segEnd + 1;
						descended.emplace_back(target, segBegin);
					}
				}
				if (foundItemPtr)
					*foundItemPtr = nullptr; // reduced local: no item identity to bind member access to
				LispRef localKey = ReduceBodyItem(target.get());
				RefuseValueless(target.get(), localKey, fullStr.c_str()); // #1347, #1365
				if (structuredPtr)
					if (auto sit = m_StructuredByItem.find(target.get()); sit != m_StructuredByItem.end())
						*structuredPtr = sit->second; // #1365: a local passed on or referred to keeps the declared sub-items of its value
				return localKey;
			}
			if (atFuncRoot)
				break;
		}

		// §5.10: the captured closure environment -- the enclosing applications' bound
		// parameters -- is lexically nearer than any import or definition-scope item
		if (const CallArg* envArg = FindEnvArg(firstTok))
		{
			if (envArg->binding)
				throwErrorF("ExprParser", "'{}': a captured function value can only be applied or passed on as an argument"
					, fullStr.c_str());
			// #1365: a captured container literal, as one bound to a parameter
			if (envArg->literal)
			{
				if (foundItemPtr)
					*foundItemPtr = nullptr;
				return ResolveLiteralUse(*envArg->literal, fullStr.c_str(), firstTok, slash, e, "captured as");
			}
			if (slash == e)
			{
				if (foundItemPtr)
					*foundItemPtr = envArg->item;
				if (structuredPtr)
					*structuredPtr = envArg->structuredResult;
				return envArg->key;
			}
			// #1365: a captured result of a function application carries the keys of the
			// sub-items that its function declares, as for a directly bound parameter
			if (!envArg->item && envArg->structuredResult)
			{
				LispRef memberKey = FindStructuredMember(*envArg->structuredResult, CharPtrRange(slash + 1, e));
				if (memberKey.EndP())
					throwErrorF("ExprParser", "'{}': the value captured as '{}' is the result of a function that declares no sub-item '{}'"
						, fullStr.c_str(), firstTok, SharedStr(CharPtrRange(slash + 1, e)).c_str());
				if (foundItemPtr)
					*foundItemPtr = nullptr;
				return memberKey;
			}
			// member access through a captured structured value: descend into the
			// argument item, as for a directly bound parameter
			if (!envArg->item)
				throwErrorF("ExprParser", "'{}': member access through captured '{}' requires the corresponding argument to be a direct item reference"
					, fullStr.c_str(), firstTok);
			auto member = FindSubItem(envArg->item.get(), SharedStr(CharPtrRange(slash + 1, e)));
			if (!member)
				throwErrorF("ExprParser", "'{}': the argument captured as '{}' has no member '{}'"
					, fullStr.c_str(), firstTok, SharedStr(CharPtrRange(slash + 1, e)).c_str());
			member->UpdateMetaInfo();
			if (m_SubstBuff)
				registerSupplier(*m_SubstBuff, member.get());
			if (foundItemPtr)
				*foundItemPtr = member;
			return member->GetCheckedKeyExpr();
		}

		// imports and externals: own scope + explicit imports first, then the lexical
		// definition scope (§4.6 revision 2026-07-13: identifiers resolve to what is
		// visible from the point of definition; the call site stays invisible).
		// The definition scope is the WHOLE enclosing chain, not just the immediate
		// parent: a function nested in another function's body must still see the
		// container scope. FindTreeItemByID stops ascending at the first item with a
		// using-cache, so one GetTreeParent() step only suffices while the function
		// sits directly in a container; from '/outer/inner' it lands on '/outer' and
		// the container was never consulted (ObjectVision/GeoDMS#1166).
		auto found = m_FuncItem->ResolveItemPath(fullStr);
		for (auto defScope = m_FuncItem->GetTreeParent(); !found && defScope; defScope = defScope->GetTreeParent())
			found = defScope->ResolveItemPath(fullStr);
		// #1365: 'st/v' where st is a body item of an enclosing function and v is no sub-item
		// of st in the tree, but one that the fold or function whose result st is declares.
		// Only the application of the enclosing function knows those, so the whole path goes
		// to that application on the parent chain, which resolves it as a reference of its
		// own body. The enclosing member is found as the definition check finds it
		// (FindEnclosingFunctionMember); with no such application on the chain, the nested
		// function was returned as a closure and applied elsewhere, and the reference fails
		// as before
		if (!found && slash != e)
			for (auto enc = m_FuncItem->GetTreeParent(); enc && enc->IsFunctionItem(); enc = enc->GetTreeParent())
				if (enc->GetConstSubTreeItemByID(firstTok))
				{
					for (const FunctionApplication* p = m_Parent; p; p = p->m_Parent)
						if (p->m_FuncItem == enc.get())
							return const_cast<FunctionApplication*>(p)->ResolveBodySymbol(enc.get(), symbID, foundItemPtr, structuredPtr); // non-const: see the delegation below
					break;
				}
		if (!found)
			throwErrorF("ExprParser", "'{}': unknown identifier in body of function '{}' (visible are: parameters, local items, 'using' imports, and the definition scope)"
				, fullStr.c_str(), m_FuncItem->GetFullName().c_str());
		if (found->IsFunctionItem())
		{
			if (foundItemPtr)
			{
				if (m_SubstBuff)
					registerSupplier(*m_SubstBuff, found.get());
				*foundItemPtr = found; // function passed on as an argument: binding only, no key expression
				return {};
			}
			throwErrorF("ExprParser", "'{}': a function can only be applied or passed on as an argument"
				, fullStr.c_str());
		}
		if (found->InTemplate())
		{
			// #1166: a nested function's body may reference the ENCLOSING function's
			// LOCAL items. Those have no value of their own here -- they must be reduced
			// in the enclosing application, which holds its bindings. Its parameters are
			// captured by value in the environment (resolved above); a local is reduced
			// in place by delegating to that application on the parent chain. When the
			// nested function was returned as a closure and applied elsewhere, no parent
			// on the chain owns 'found' and the reference is rejected as before.
			for (const FunctionApplication* p = m_Parent; p; p = p->m_Parent)
				if (IsNestedInside(found.get(), p->m_FuncItem))
				{
					// non-const: the parent is a live stack application, and this is the
					// very reduction it would perform for the item itself (its memo and
					// in-progress set keep circular-reference detection intact)
					auto* encl = const_cast<FunctionApplication*>(p);
					if (foundItemPtr)
						*foundItemPtr = nullptr; // reduced in the enclosing scope: no item identity to bind member access to
					LispRef enclKey = encl->ReduceBodyItem(found.get());
					encl->RefuseValueless(found.get(), enclKey, fullStr.c_str()); // #1347, #1365
					if (structuredPtr) // #1365: with the declared sub-items of its value, when it is passed on
						if (auto sit = encl->m_StructuredByItem.find(found.get()); sit != encl->m_StructuredByItem.end())
							*structuredPtr = sit->second;
					return enclKey;
				}
			throwErrorF("ExprParser", "'{}': reference to (part of) a template or function from body of function '{}'"
				, fullStr.c_str(), m_FuncItem->GetFullName().c_str());
		}
		found->UpdateMetaInfo();
		if (m_SubstBuff)
			registerSupplier(*m_SubstBuff, found.get());
		if (foundItemPtr)
			*foundItemPtr = found;
		return found->GetCheckedKeyExpr();
	}

	// resolve a body-call head to the function being applied; sets *paramBinding when the
	// head is a function-valued parameter (so its pre-bound slots participate).
	// mayFail: arity-fallback probe -- return null instead of throwing when no function
	// is found (the caller then falls through to the operator path).
	SharedTreeItem FunctionApplication::ResolveBodyHeadFunction(const TreeItem* /*refScope*/, TokenID headID, std::shared_ptr<FunctionBinding>* paramBinding, bool mayFail)
	{
		if (paramBinding) *paramBinding = nullptr;

		if (auto headChild = m_FuncItem->GetConstSubTreeItemByID(headID))
			for (UInt32 i = 0, n = m_Params.size(); i != n; ++i)
				if (m_Params[i] == headChild.get())
				{
					if (!m_ArgBindings[i])
						throwErrorF("ExprParser", "'{}': parameter is applied as a function but the corresponding argument is not a function reference"
							, headID);
					if (paramBinding) *paramBinding = m_ArgBindings[i];
					return m_ArgBindings[i]->funcItem;
				}

		// §5.10: a captured function value from the closure environment
		if (const CallArg* envArg = FindEnvArg(headID))
		{
			if (!envArg->binding)
				throwErrorF("ExprParser", "'{}': captured value is applied as a function but is not a function reference"
					, headID);
			if (paramBinding) *paramBinding = envArg->binding;
			return envArg->binding->funcItem;
		}

		SharedStr headName(headID.AsStrRangeLock()); // materialized (#1233 P16/B6): a TokenStr temporary as an argument lives to the end of the full expression, i.e. across the call
		auto callee = m_FuncItem->ResolveItemPath(headName);
		if (!callee || !callee->IsFunctionItem())
			if (auto defParent = m_FuncItem->GetTreeParent()) // lexical definition scope (§4.6)
				if (auto lex = defParent->ResolveItemPath(headName); lex && lex->IsFunctionItem())
					callee = lex;
		if (!callee || !callee->IsFunctionItem())
			// the auto-imported prelude is the implicit outermost namespace for call heads
			if (auto pf = FindPreludeFunction(headID); pf && pf->IsFunctionItem())
				callee = pf;
		if (!callee || !callee->IsFunctionItem())
		{
			if (mayFail) // arity-aware head dispatch probe: no function -> operator path reports
				return {};
			if (!callee)
				throwErrorF("ExprParser", "'{}': unknown operator or function in body of function '{}'"
					, headID, m_FuncItem->GetFullName().c_str());
			throwErrorF("ExprParser", "'{}': template instantiations are not supported inside function bodies"
				, headID);
		}
		if (m_SubstBuff)
			registerSupplier(*m_SubstBuff, callee.get());
		return callee;
	}

	// resolve one argument of a body-level function application to a CallArg (which may be
	// a data key, a function value / partial binding, or a hole).
	CallArg FunctionApplication::ResolveBodyArg(const TreeItem* refScope, LispPtr argExpr)
	{
		if (argExpr.IsSymb())
		{
			TokenID sym = argExpr.GetSymbID();
			if (sym == t_Hole)
			{
				CallArg a; a.isHole = true; return a;
			}
			if (!token::isConst(sym) && !ValueClass::FindByScriptName(sym))
			{
				SharedStr s(sym.AsStrRangeLock());
				bool bare = std::find(s.begin(), s.send(), '/') == s.send();
				if (bare)
				{
					// function-valued parameter?
					if (auto headChild = m_FuncItem->GetConstSubTreeItemByID(sym))
						for (UInt32 i = 0, n = m_Params.size(); i != n; ++i)
							if (m_Params[i] == headChild.get() && m_ArgBindings[i])
							{
								CallArg a; a.binding = m_ArgBindings[i]; return a;
							}
					// §5.10: a captured value from the closure environment, with the declared
					// sub-items of the result of a function application (#1365); a captured
					// container literal stands for its domain, as one bound to a parameter does
					if (const CallArg* envArg = FindEnvArg(sym))
					{
						if (!envArg->literal)
							return *envArg;
						CallArg a; a.key = ResolveLiteralUse(*envArg->literal, s.c_str(), sym, s.send(), s.send(), "captured as");
						return a;
					}
					// import or lexically visible function?
					auto callee = m_FuncItem->ResolveItemPath(s);
					if (!callee || !callee->IsFunctionItem())
						if (auto defParent = m_FuncItem->GetTreeParent()) // lexical definition scope (§4.6)
							if (auto lex = defParent->ResolveItemPath(s); lex && lex->IsFunctionItem())
								callee = lex;
					if (!callee)
						if (auto pf = FindPreludeFunction(sym); pf && pf->IsFunctionItem())
							callee = pf; // prelude: implicit outermost namespace, also for function references
					if (callee && callee->IsFunctionItem())
					{
						if (m_SubstBuff) registerSupplier(*m_SubstBuff, callee.get());
						CallArg a; a.binding = MakeAllHoles(callee); return a;
					}
				}
				// #1347, #1365: a parameter bound to the result of a function application (the
				// state of a fold), or a local whose rule is such an application, passes its
				// declared sub-items on
				CallArg a; a.key = ResolveBodySymbol(refScope, sym, &a.item, &a.structuredResult);
				RejectNestedFunctionResultMetaCall(a.key);
				return a;
			}
		}
		if (argExpr.IsRealList() && argExpr.Left().IsSymb())
		{
			TokenID headID = argExpr.Left().GetSymbID();

			// §5.9 container literal passed to a nested call: resolve in body scope ('.' -> domain)
			if (headID == t_ContainerLiteral)
			{
				CallArg a; a.literal = BuildContainerLiteral(argExpr,
					[&](LispPtr e) { return SubstituteBodyExpr(refScope, e); });
				return a;
			}

			// §5.10 applied call result: reduce the inner expression to a function value,
			// bind the outer arguments; the result may again be a value or a binding
			if (headID == t_ApplyValue)
			{
				CallArg fnVal = ResolveBodyArg(refScope, argExpr.Right().Left());
				if (!fnVal.binding)
					throwErrorF("ExprParser", "'(...)' applied to an expression that is not a function value");
				std::vector<CallArg> outer;
				for (LispPtr a = argExpr.Right().Right(); !a.EndP(); a = a.Right())
					outer.push_back(ResolveBodyArg(refScope, a.Left()));
				FunctionBinding merged = MergeBinding(*fnVal.binding, outer);
				if (merged.NrHoles() == 0)
				{
					auto result = ReduceMergedValue(merged, this, m_SubstBuff, m_ErrorHolder);
					RejectNestedFunctionResultMetaCall(result.key);
					return result;
				}
				return PartialBindingArg(std::move(merged), m_ErrorHolder);
			}

			// #1347: fold(...) as an argument: its value, including the declared sub-items
			// of a structured state (SubstituteBodyExpr passes them on to a local that the
			// fold is the rule of)
			if (IsFoldHead(headID))
			{
				std::vector<CallArg> foldArgs;
				for (LispPtr a = argExpr.Right(); !a.EndP(); a = a.Right())
					foldArgs.push_back(ResolveBodyArg(refScope, a.Left()));
				auto result = ReduceFoldCall(headID, foldArgs, this, m_SubstBuff, m_ErrorHolder);
				RejectNestedFunctionResultMetaCall(result.key);
				return result;
			}

			const AbstrOperGroup* og = AbstrOperGroup::FindName(headID);
			if (og->IsTemplateCall())
			{
				std::shared_ptr<FunctionBinding> pb;
				auto headFn = ResolveBodyHeadFunction(refScope, headID, &pb);
				std::vector<CallArg> sub;
				for (LispPtr a = argExpr.Right(); !a.EndP(); a = a.Right())
				{
					LispPtr ae = a.Left();
					if (ae.IsSymb() && IsRestParamSymbol(ae.GetSymbID()))
					{
						if (!a.Right().EndP())
							throwErrorF("ExprParser", "'{}': rest parameter '{}' must be the trailing argument of the call"
								, m_FuncItem->GetFullName().c_str(), ae.GetSymbStr().c_str());
						SpliceRestArgs(sub); // '...x' passed on: splice the captured tail
						break;
					}
					sub.push_back(ResolveBodyArg(refScope, ae));
				}
				// §5.7: a set of variants chooses by the types of all its arguments once they are
				// all given, in ReduceMergedValue; a partial application of it stays a set (#1375)
				FunctionBinding calleeBinding = pb ? *pb : *MakeAllHoles(headFn);
				if (!pb && !calleeBinding.env && IsNestedInside(headFn.get(), m_FuncItem))
					calleeBinding.env = MakeCurrentEnv(); // #1166: nested callee sees the enclosing parameters
				FunctionBinding merged = MergeBinding(calleeBinding, sub);
				if (merged.NrHoles() == 0)
				{
					auto result = ReduceMergedValue(merged, this, m_SubstBuff, m_ErrorHolder); // §5.10: data key OR closure binding
					RejectNestedFunctionResultMetaCall(result.key);
					return result;
				}
				return PartialBindingArg(std::move(merged), m_ErrorHolder);
			}
		}
		CallArg a; a.key = SubstituteBodyExpr(refScope, argExpr);
		RejectNestedFunctionResultMetaCall(a.key);
		return a;
	}


} // namespace hof
