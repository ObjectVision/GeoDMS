// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "TicPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "stg/MemoryMappedDataStorageManager.h"

#include <algorithm>
#include <map>

#include "act/ActorVisitor.h"      // #1264: MakeDerivedBoolVisitor over the rule's named suppliers
#include "act/SupplierVisitFlag.h" // #1264, #1288: SupplierVisitFlag::NamedSuppliers, ImplSuppliers
#include "act/TriggerOperator.h"
#include "dbg/debug.h"
#include "dbg/SeverityType.h"
#include "mci/Class.h"   // #1350: Mmd_ReadConstructionAttrs walks the property definitions as DumpPropList does
#include "mci/PropDef.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "ptr/InterestHolders.h"
#include "ser/AsString.h"
#include "ser/FileStreamBuff.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/IncrementalLock.h" // #1316: StaticMtIncrementalLock
#include "utl/StrFormat.h"
#include "utl/scoped_exit.h"
#include "utl/splitPath.h"
#include "xml/XMLOut.h"

#include "RtcVersionNumbers.h" // DMS_VERSION_MAJOR and DMS_DEPRECATION_ERROR_MAJOR: from that version on, data files without extension are no longer read (#1349)

#include "AbstrCalculator.h" // #1264: the rule's suppliers and IsDataBlock/IsStorageRead
#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "AbstrUnit.h"
#include "DataLocks.h" // DrlType
#include "ItemLocks.h"
#include "TreeItem.h"
#include "TicInterface.h"
#include "TreeItemProps.h"

#include "stg/StorageClass.h"

TIC_CALL AppendTreeFromConfigurationFuncPtr s_AppendTreeFromConfigurationPtr = nullptr;

thread_local const TreeItem* t_MmdDictionaryRoot = nullptr;
thread_local const Mmd_PresentationTagMap* t_MmdPresentationTags = nullptr; // #1275
thread_local MmdStorageManager* t_MmdDictionaryManager = nullptr; // #1316

//////////////////////////////////////////////////////////////////////
// #1154: restrictions on units external to the dictionary
//
// The dictionary describes what is INSIDE the storage; the value type and range of a unit
// declared OUTSIDE it only survive as a name in the attribute signatures, which re-resolves
// against whatever the reading configuration declares under that name. When that declaration
// changed since the write -- the fpoint->dpoint case of #1154 -- the reader silently binds the
// new type to the old bytes. These restrictions record what the bytes were written against, as
// an IntegrityCheck on the dictionary root: merged onto the read holder, #1180 folds them into
// every sub-item read through it, so a mismatch fails every consumer instead of delivering
// reinterpreted data. Units inside the dictionary are self-describing and need none of this.
//////////////////////////////////////////////////////////////////////

namespace {

	// How the reader must spell this unit: the very text the dictionary's own attribute declaration
	// carries for it -- the raw DomainUnit / ValuesUnit property, which is what DumpPropList writes
	// into the '(domain)' suffix and the 'attribute<values>' prefix. Anything else can resolve
	// differently than the declaration next to it: #1195 took the RAW configured token instead, so a
	// domain configured as '../RegioUnit' produced 'PropValue(../RegioUnit, ..)' beside a declaration
	// that said '(/BaseData/../RegioUnit)'. The reader merges the dictionary elsewhere in the tree,
	// where '../RegioUnit' is not resolvable, and the store could not be read at all. Deriving both
	// from one property keeps check and declaration in step by construction.
	SharedStr Mmd_UnitRefStr(const AbstrDataItem* adi, bool isDomainRole)
	{
		auto* propDef = isDomainRole ? s_DomainUnitPropDefPtr : s_ValuesUnitPropDefPtr;
		return propDef->GetRawValue(adi);
	}

	// The extent of a domain: the stored per-element files are only readable against the count they
	// were written with. Empty when it cannot be established (see the early returns), and empty for
	// a values unit, which needs no bounds -- a base unit's range would assert the full value-type
	// range, which restricts nothing.
	SharedStr Mmd_UnitBoundsRestriction(const AbstrUnit* u, WeakStr name, bool isDomainRole)
	{
		if (!isDomainRole)
			return {};
		auto rangeItem = u->GetCurrRangeItem();
		// asked without interest, as Mmd_AddRuleUnitRestriction and the Range subtag ask (#1266): IsCalculatingOrReady
		// asserts that the range item has interest, and the domain of a stored attribute need not have any when the
		// dump runs: the domain outside the store of the for_each in testcases\stor_mmd_carried_1_write.dms (#1350)
		if (!rangeItem || !(IsCalculating(rangeItem.get()) || IsDataCurrStandby(rangeItem.get())))
			return {}; // not known yet; a later re-emission (see UpdateDictionary) refreshes the dictionary
		InterestPtr<const TreeItem*> holder(u); // the same guarded access the Range subtag emission uses
		u->PrepareDataUsage(DrlType::Certain);

		auto vc = u->GetValueType();
		auto nrDims = vc->GetNrDims();
		if (nrDims == 1 && vc->IsNumeric())
		{
			// 64-bit integral bounds do not round-trip through the Float64 accessor; the ValueType
			// restriction still holds and the count mismatch surfaces at the file-size guards.
			auto vcid = vc->GetValueClassID();
			if (vcid == ValueClassID::VT_UInt64 || vcid == ValueClassID::VT_Int64)
				return {};
			auto [b, e] = u->GetRangeAsFloat64();
			if (!IsDefined(b) || !IsDefined(e) || b > e)
				return {};
			// cast-constructor literals: <vt>(<plain number>) needs no per-type literal suffix
			return mySSPrintF("LowerBound({0}) == {1}({2}) && UpperBound({0}) == {1}({3})"
				, name, vc->GetNameID()
				, AsString(b, FormattingFlags::None), AsString(e, FormattingFlags::None));
		}
		if (nrDims == 2)
		{
			auto [from, to_] = u->GetRangeAsDRect();
			if (!IsLowerBound(from, to_))
				return {};
			auto crdName = vc->GetScalarClass()->GetName();
			return mySSPrintF("LowerBound({0}) == point_xy({1}({2}), {1}({3}))"
				" && UpperBound({0}) == point_xy({1}({4}), {1}({5}))"
				, name, crdName
				, AsString(from.Col(), FormattingFlags::None), AsString(from.Row(), FormattingFlags::None)
				, AsString(to_.Col(), FormattingFlags::None), AsString(to_.Row(), FormattingFlags::None));
		}
		return {};
	}

	void Mmd_AddUnitRestriction(SharedStr& expr, std::vector<const AbstrUnit*>& seen
		, const TreeItem* dictRoot, const AbstrDataItem* adi, bool isDomainRole)
	{
		auto u = isDomainRole ? adi->GetAbstrDomainUnit() : adi->GetAbstrValuesUnit();
		if (!u || u->IsDefaultUnit() || dictRoot->DoesContain(u))
			return;
		if (std::find(seen.begin(), seen.end(), u) != seen.end())
			return;
		auto name = Mmd_UnitRefStr(adi, isDomainRole);
		if (name.empty() || name == ".")
			return;
		seen.push_back(u);

		assert(u->GetValueType());
		auto bounds = Mmd_UnitBoundsRestriction(u, name, isDomainRole);

		if (!expr.empty())
			expr += " && ";

		// A typed bound literal pins the value type as well: with 'LowerBound(u) == uint32(0)' there
		// is no eq operator left once u is declared int32 ("Cannot find operator for these
		// arguments"), so the read fails on that term alone. A PropValue(u,'ValueType') term beside
		// it would only restate that, so the ValueType restriction is emitted only where no bounds
		// could be: a values unit, an unknown range, a 64-bit integral or a non-numeric 1-d domain.
		expr += bounds.empty()
			? mySSPrintF("PropValue({}, 'ValueType') == '{}'", name, u->GetValueType()->GetNameID())
			: bounds;
	}

	// #1318: a unit outside the holder that the rule of a rule-only attribute names (see
	// Mmd_QualifiesAsRuleOnly) gets the check an outside domain gets: the reader must declare it with
	// the extent the writer had, or the rule computes over another one. Named by its full path, which
	// is how the reader's holder reaches it. The rule names it from a sub-item of the holder and may
	// have reached it up-scope; a reader that declares it at that path satisfies both. Asked without
	// interest first: the dump may visit a unit that nothing in this session holds.
	// #1350: and so does a unit outside the holder that a declaration carried over from the previous dictionary
	// names as its domain or values unit (isDomainRole false), as it would for the item that this tree lacks.
	// Such a unit is mostly one that nothing in this session asked for, so its range is not known here:
	// carriedBounds is then the check that the previous dictionary put on it, which is what the files of
	// the carried item were written against.
	void Mmd_AddRuleUnitRestriction(SharedStr& expr, std::vector<const AbstrUnit*>& seen, const TreeItem* dictRoot, const AbstrUnit* u, bool isDomainRole = true, const SharedStr& carriedBounds = SharedStr())
	{
		if (!u || u->IsDefaultUnit() || dictRoot->DoesContain(u))
			return;
		if (std::find(seen.begin(), seen.end(), u) != seen.end())
			return;
		seen.push_back(u);

		auto name = u->GetFullName();
		SharedStr bounds;
		if (isDomainRole && (u->Was(ProgressState::MetaInfo) || u->IsPassor()))
			if (auto rangeItem = u->GetCurrRangeItem(); rangeItem && (IsCalculating(rangeItem.get()) || IsDataCurrStandby(rangeItem.get())))
			{
				InterestPtr<const TreeItem*> holder(rangeItem.get()); // what Mmd_UnitBoundsRestriction asks next requires it
				bounds = Mmd_UnitBoundsRestriction(u, name, true);
			}
		if (bounds.empty() && isDomainRole && !carriedBounds.empty())
			bounds = SharedStr(carriedBounds);

		if (!expr.empty())
			expr += " && ";
		expr += bounds.empty()
			? mySSPrintF("PropValue({}, 'ValueType') == '{}'", name, u->GetValueType()->GetNameID())
			: bounds;
	}

	// #1350: the bounds check of the unit name in the IntegrityCheck that the dump of the previous dictionary
	// wrote on the holder, "LowerBound(name) == .. && UpperBound(name) == ..", as Mmd_UnitBoundsRestriction
	// writes it; empty when that check gives the unit none
	SharedStr Mmd_CarriedBoundsTerm(WeakStr check, WeakStr name)
	{
		static constexpr std::string_view sep = " && ";
		if (check.empty() || name.empty())
			return {};
		std::string text(check.begin(), check.send()), unitName(name.begin(), name.send());
		std::string lower = "LowerBound(" + unitName + ") == ", upper = " && UpperBound(" + unitName + ") == ";
		for (auto pos = text.find(lower); pos != std::string::npos; pos = text.find(lower, pos + 1))
		{
			if (pos != 0 && (pos < sep.size() || text.compare(pos - sep.size(), sep.size(), sep) != 0))
				continue; // not where a term starts
			auto upperPos = text.find(sep, pos);
			if (upperPos == std::string::npos || text.compare(upperPos, upper.size(), upper) != 0)
				continue;
			auto end = upperPos + upper.size();
			for (int depth = 0; end != text.size(); ++end) // the term ends at the next separator outside brackets
			{
				if (text[end] == '(')
					++depth;
				else if (text[end] == ')')
					--depth;
				else if (depth == 0 && text.compare(end, sep.size(), sep) == 0)
					break;
			}
			return SharedStr(text.substr(pos, end - pos));
		}
		return {};
	}

	// #1350: the item at an absolute path, found through the raw links of the configuration, as a carried-over
	// declaration names a unit outside the store; nothing when a container on the way has not made it yet
	const TreeItem* Mmd_FindRawAbsolute(const TreeItem* anyItem, CharPtrRange path)
	{
		const TreeItem* curr = anyItem;
		while (auto parent = curr->GetTreeParent().get())
			curr = parent;
		CharPtr i = path.begin(), e = path.end();
		if (i == e || *i != '/')
			return nullptr;
		++i;
		while (curr && i != e)
		{
			CharPtr j = std::find(i, e, '/');
			const TreeItem* found = nullptr;
			for (auto sub = curr->_GetFirstSubItem(); sub && !found; sub = sub->GetNextItem())
			{
				auto subName = sub->GetName();
				if (std::equal(i, j, subName.begin(), subName.send()))
					found = sub;
			}
			curr = found;
			i = (j == e) ? j : j + 1;
		}
		return curr;
	}

	// #1350: the check of the unit name in the IntegrityCheck of the previous dictionary: its bounds check
	// (Mmd_CarriedBoundsTerm), or else its value-type check "PropValue(name, 'ValueType') == '..'", as
	// Mmd_AddUnitRestriction writes them; empty when that check gives the unit neither
	SharedStr Mmd_CarriedUnitTerm(WeakStr check, WeakStr name)
	{
		if (auto bounds = Mmd_CarriedBoundsTerm(check, name); !bounds.empty())
			return bounds;
		static constexpr std::string_view sep = " && ";
		if (check.empty() || name.empty())
			return {};
		std::string text(check.begin(), check.send());
		std::string start = "PropValue(" + std::string(name.begin(), name.send()) + ", 'ValueType') == '";
		for (auto pos = text.find(start); pos != std::string::npos; pos = text.find(start, pos + 1))
		{
			if (pos != 0 && (pos < sep.size() || text.compare(pos - sep.size(), sep.size(), sep) != 0))
				continue; // not where a term starts
			auto close = text.find('\'', pos + start.size());
			if (close == std::string::npos)
				break;
			return SharedStr(text.substr(pos, close + 1 - pos));
		}
		return {};
	}

	// #1350: the units that the IntegrityCheck of the previous dictionary checks, by the absolute path it
	// names them with, in the order of that check
	std::vector<std::string> Mmd_CheckedUnitNames(WeakStr check)
	{
		std::vector<std::string> names;
		std::string text(check.begin(), check.send());
		for (std::string_view opener : { std::string_view("LowerBound("), std::string_view("PropValue(") })
			for (auto pos = text.find(opener); pos != std::string::npos; pos = text.find(opener, pos + 1))
			{
				auto b = pos + opener.size();
				auto e = text.find_first_of("),", b);
				if (e == std::string::npos)
					break;
				auto name = text.substr(b, e - b);
				if (!name.empty() && name[0] == '/' && std::find(names.begin(), names.end(), name) == names.end())
					names.emplace_back(std::move(name));
			}
		return names;
	}

	// #1350: whether a rule names the unit at the absolute path unitPath. A rule-only attribute may not name
	// anything by an absolute path (Mmd_QualifiesAsRuleOnly); it names a unit outside the store by a path
	// that is found up-scope from the attribute (#1318), so that path is the end of the unit's full path.
	// A path in a string literal counts as well, which can only keep a check too many.
	bool Mmd_RuleNamesUnit(WeakStr rule, const std::string& unitPath)
	{
		auto isNameChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
		CharPtr i = rule.begin(), e = rule.send();
		while (i != e)
		{
			if (!isNameChar(*i) && *i != '.')
			{
				++i;
				continue;
			}
			CharPtr b = i;
			while (i != e && (isNameChar(*i) || *i == '/' || *i == '.'))
				++i;
			std::string_view path(b, i - b);
			while (!path.empty() && (path.front() == '.' || path.front() == '/'))
				path.remove_prefix(1); // "../", "./" and the dots notation ".../" all lead up-scope
			while (path.ends_with('/'))
				path.remove_suffix(1);
			if (path.empty() || !isNameChar(path.front()))
				continue;
			if (unitPath.size() > path.size() && unitPath.ends_with(path) && unitPath[unitPath.size() - path.size() - 1] == '/')
				return true;
		}
		return false;
	}

	// #1350: the outside units of the declarations that the dump carries over below item (see Mmd_StoredDecl):
	// the domain and values unit of each, and the units that the rule of a carried rule-only attribute names
	// (#1318). A unit that this tree has gets the check of Mmd_AddRuleUnitRestriction, with the check of the
	// previous dictionary for when its range is not known here. A unit that this tree lacks, as it lies in a
	// container outside the store whose rule this session did not apply either, keeps the check that the
	// previous dictionary put on it, as the carried declaration itself does.
	void Mmd_AddCarriedUnitRestrictions(SharedStr& expr, std::vector<const AbstrUnit*>& seen, const TreeItem* dictRoot, const TreeItem* item)
	{
		auto relName = (item == dictRoot) ? std::string() : std::string(item->GetRelativeName(dictRoot).c_str());
		auto decls = t_MmdDictionaryManager->GetCarriedSubItems(item, relName);
		if (decls.empty())
			return;
		auto previousRoot = t_MmdDictionaryManager->FindStoredDecl(std::string());
		SharedStr previousCheck = previousRoot ? previousRoot->integrityCheck : SharedStr();
		auto checkedNames = Mmd_CheckedUnitNames(previousCheck);

		auto addUnit = [&](const std::string& path, bool isDomainRole)
		{
			SharedStr pathStr(path.c_str());
			if (auto ti = Mmd_FindRawAbsolute(dictRoot, pathStr.AsRange()); ti && IsUnit(ti))
			{
				Mmd_AddRuleUnitRestriction(expr, seen, dictRoot, AsUnit(ti), isDomainRole
					, isDomainRole ? Mmd_CarriedBoundsTerm(previousCheck, pathStr) : SharedStr());
				return;
			}
			auto term = Mmd_CarriedUnitTerm(previousCheck, pathStr);
			if (term.empty() || std::string(expr.begin(), expr.send()).find(term.c_str()) != std::string::npos)
				return; // no check to keep, or another carried declaration already kept it
			if (!expr.empty())
				expr += " && ";
			expr += term;
		};

		while (!decls.empty())
		{
			auto [declRelName, decl] = decls.back();
			decls.pop_back();
			for (const auto& [path, isDomainRole] : decl->outsideUnits)
				addUnit(std::string(path.begin(), path.send()), isDomainRole);
			if (auto entry = t_MmdDictionaryManager->FindStoredEntry(declRelName); entry && entry->kind == Mmd_StoredEntryKind::rule)
				for (const auto& name : checkedNames)
					if (Mmd_RuleNamesUnit(entry->text, name))
						addUnit(name, true); // #1318 checks a unit that a rule names as it checks a domain
			for (const auto& sub : decl->subItems)
				if (auto subDecl = t_MmdDictionaryManager->FindStoredDecl(sub.second))
					decls.emplace_back(sub.second, subDecl);
		}
	}

} // anonymous namespace

auto Mmd_SynthesizeExternalUnitRestrictions(const TreeItem* dictRoot) -> SharedStr
{
	SharedStr expr;
	std::vector<const AbstrUnit*> seen; // first-encounter order keeps the dictionary text deterministic

	std::vector<std::pair<const TreeItem*, bool>> stack{ { dictRoot, false } }; // #1350: with whether an ancestor's rule is unapplied
	while (!stack.empty())
	{
		auto [ti, belowUnapplied] = stack.back();
		stack.pop_back();
		belowUnapplied = belowUnapplied || Mmd_IsRuleUnapplied(ti);
		for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
			if (!sub->IsDisabledStorage()) // mirrors what the dictionary dump includes
				stack.emplace_back(sub, belowUnapplied);
		if (belowUnapplied && t_MmdDictionaryManager)
			Mmd_AddCarriedUnitRestrictions(expr, seen, dictRoot, ti);
		if (!IsDataItem(ti))
			continue;
		auto adi = AsDataItem(ti);
		Mmd_AddUnitRestriction(expr, seen, dictRoot, adi, true);
		Mmd_AddUnitRestriction(expr, seen, dictRoot, adi, false);
		if (adi->IsMmdRuleOnly() && t_MmdDictionaryManager) // #1318: and the outside units its rule names
			for (const auto& u : t_MmdDictionaryManager->GetRuleUnits(adi))
				Mmd_AddRuleUnitRestriction(expr, seen, dictRoot, AsUnit(u.get()));
	}
	return expr;
}

//////////////////////////////////////////////////////////////////////
// #1264: a rule the reader can re-apply is stored as a rule, not as bytes
//
// #1247 made the store materialise every attribute it declares. Where an attribute's rule can be
// re-applied by the reader WITHOUT the writer's configuration, the store can carry the rule instead
// and save the bytes. The criterion is syntactic, on the formal identifiers the rule NAMES rather
// than on what it resolves to: `y := x + 1` with x in the store qualifies, `y := f(src) + 1` does
// not, even where the two compute the same values. Testing the resolved key instead would call the
// second one store-local and then have to turn that key back into something meaningful in the
// reader's context, which is the part that does not work.
//
// The rule text goes into the dictionary verbatim: a reader merges the dictionary as a subtree
// under its own holder and the relative shape is preserved, so a store-relative identifier resolves
// to the same place there as here. That is why an identifier naming a store item by an ABSOLUTE
// path disqualifies the item -- it is store-local but would resolve outside the store in the
// reader, where the store sits somewhere else entirely.
//
// This saves DISK, not compute: an item in interest is still calculated, its array simply is not
// mapped into the store (DataWriteLock's MMD arm skips the write-through on TSF_MmdRuleOnly).
//
// #1288: "inside" means HELD by the store, and every identifier counts, wherever the rule names it.
// 20.20.0 asked only whether a supplier was below the holder, and only of the suppliers that
// substitution registers. That kept `v := org_rel -> v` below a select_with_org_rel holder as a
// rule twice over: its org_rel is below the holder but not in the store, and the v it reads is
// Src/v, which substitution never registered. The write succeeded, and the reader failed on
// org_rel. The copied columns of select_with_attr_by_org_rel and select_with_attr_by_cond were kept
// as rules in the same way.
//////////////////////////////////////////////////////////////////////

namespace {

	// An identifier that names an item by an absolute path, i.e. a '/' that starts a token rather
	// than separating two name parts. Conservative by construction: anything this cannot read as
	// clearly relative disqualifies the item, and materialising is always correct, merely larger.
	bool Mmd_RuleHasAbsolutePath(WeakStr expr)
	{
		for (auto p = expr.begin(), e = expr.send(); p != e; ++p)
		{
			if (*p != '/')
				continue;
			if (p == expr.begin())
				return true;
			char prev = p[-1];
			// a relative path has a name character before the separator ('a/b', '../a/b');
			// anything else -- '(', ',', an operator, a space -- starts a new token with '/'
			if (!isalnum(UChar(prev)) && prev != '_' && prev != '.' && prev != '/')
				return true;
		}
		return false;
	}

	// #1288: an item below the holder is in the store only when the dictionary declares it, as data
	// or as a rule. The dump leaves out an item with DisableStorage, with its subtree, and DoWriteTree
	// refuses one that a configuration declared (#1245), so what remains are the engine's own shadows
	// of the sub-items of the holder's result (TSF_MergedFromRefItem, which also disables storage):
	// the org_rel of a select_with_org_rel holder is one. A reader cannot resolve a name of such a
	// shadow, because its holder has no rule that could produce it.
	bool Mmd_StoreHolds(const TreeItem* storageHolder, const TreeItem* ti)
	{
		if (!storageHolder->DoesContain(ti))
			return false;
		for (; ti != storageHolder; ti = ti->GetTreeParent().get())
			if (ti->IsDisabledStorage() || ti->IsMergedFromRefItem())
				return false;
		return true;
	}

} // anonymous namespace

// Declared at its use in TreeItemDataUsage.cpp: this is private to the MMD write side and the
// header reaches most of Clc.
bool Mmd_QualifiesAsRuleOnly(const TreeItem* storageHolder, const TreeItem* item, std::vector<const AbstrUnit*>* outsideUnits)
{
	assert(IsMetaThread());
	assert(storageHolder && item);
	if (outsideUnits)
		outsideUnits->clear();

	if (!IsDataItem(item))
		return false; // a unit contributes its Range to the dictionary, which is metadata, not bytes
	if (item->IsDisabledStorage() || item->IsMergedFromRefItem())
		return false; // not part of the store to begin with

	// KeepData says the modeller wants this data kept, and a store is a place where it is kept.
	// The bound is the PROPAGATED flag (the user's decision): SetKeepDataState pushes the value
	// down to sub-items and pushes False down too, so this answers "has it, or inherited it with no
	// intermediate False". It also carries a KeepData set ABOVE the storage holder, which the rule
	// as #1264 states it excludes -- so a KeepData anywhere above a store materialises that whole
	// store. That is the accepted reading, not an oversight.
	if (item->GetKeepDataState())
		return false;

	if (!item->HasConfiguredCalcRule())
		return false; // nothing to write in place of the bytes
	auto calc = item->GetCalculator();
	if (!calc || calc->IsDataBlock() || calc->IsStorageRead())
		return false; // literal data, or an engine-installed read (#587): neither is a rule to re-apply
	if (calc->IsDcPtr())
		return false; // #1288: an assigned key, not a configured rule; its supplier walk visits nothing

	auto ruleText = calcRulePropDefPtr->GetRawValue(item);
	if (ruleText.empty() || Mmd_RuleHasAbsolutePath(ruleText))
		return false;

	// every identifier the rule names must be held by this store, so the reader can resolve it, or be a
	// unit outside the holder. #1318: such a unit is what the domain or values unit of a stored
	// attribute declared outside the holder already is, which the dictionary writes by its path and
	// guards with a range check on the holder: the reader declares it. Named in the rule, as in
	// const(7, sourcedata/pand) or id(sourcedata/pand), it transfers the same responsibility to the
	// reader and is not a reason to store the values. A data item outside the store is: it is the
	// source the store exists to do without (a parameter as well; define it inside the store and it
	// is stored as one value, after which a rule naming it qualifies). An outside container is
	// accepted only as a part of the path of such a unit, which the walk below also visits.
	bool allInside = true;
	std::vector<const AbstrUnit*> units;
	std::vector<const TreeItem*> pathParts;
	auto visitor = MakeDerivedBoolVisitor(
		[storageHolder, &allInside, &units, &pathParts](const Actor* a) -> ActorVisitState
		{
			auto ti = dynamic_cast<const TreeItem*>(a);
			if (ti && Mmd_StoreHolds(storageHolder, ti))
				return AVS_Ready;
			if (ti && !storageHolder->DoesContain(ti) && !IsDataItem(ti))
			{
				if (IsUnit(ti))
					units.push_back(AsUnit(ti));
				else
					pathParts.push_back(ti);
				return AVS_Ready;
			}
			allInside = false;
			return AVS_SuspendedOrFailed; // stop the walk; one outsider settles it
		});
	if (calc->VisitSuppliers(SupplierVisitFlag::NamedSuppliers, visitor) != AVS_Ready || !allInside)
		return false;

	// #1288: the named suppliers are only what substitution registered, and it registers nothing
	// that is named to the right of an arrow or inside scope(..): both are substituted in a buffer of
	// their own, in another search context. So the rule is walked again, the way the IntegrityChecked
	// visit of Actor::UpdateMetaInfo walks it, which goes into both and visits every item a name
	// resolves to, and the parts of its path. A walk that does not finish has not seen everything,
	// and disqualifies as well: materialising is always correct, merely larger.
	auto substitutionWalk = SupplierVisitFlag::NamedSuppliers | SupplierVisitFlag::ImplSuppliers;
	if (calc->VisitSuppliers(substitutionWalk, visitor) != AVS_Ready || !allInside)
		return false;

	for (auto part : pathParts)
		if (std::none_of(units.begin(), units.end(), [part](const AbstrUnit* u) { return part->DoesContain(u); }))
			return false; // an outside container for its own sake, a function say, which the reader does not have

	if (outsideUnits) // in the order the rule names them, which keeps the dictionary text deterministic
		for (auto u : units)
			if (std::find(outsideUnits->begin(), outsideUnits->end(), u) == outsideUnits->end())
				outsideUnits->push_back(u);
	return true;
}

//////////////////////////////////////////////////////////////////////
// MmdStorageManager implementation
//////////////////////////////////////////////////////////////////////

SharedStr MmdStorageManager::GetFullFileName(CharPtr name) const
{
	return DelimitedConcat(GetNameStr().c_str(), MakeFileName(name).c_str());
}

SharedStr MmdStorageManager::GetDataFileName(CharPtrRange relItemName) const
{
	return MakeStoreDataFileName(GetNameStr(), relItemName);
}

SharedStr MmdStorageManager::FindDataFileName(CharPtrRange relItemName, bool warn) const
{
	auto storeFolder = GetNameStr();
	auto fileName = MakeStoreDataFileName(storeFolder, relItemName);
	if (IsFileOrDirAccessible(fileName))
		return fileName;

#if DMS_VERSION_MAJOR < DMS_DEPRECATION_ERROR_MAJOR
	// a folder under that name holds the items of a container, and is no data file
	auto unsuffixedName = MakeStoreUnsuffixedFileName(storeFolder, relItemName);
	if (!IsExistingRegularFile(unsuffixedName))
		return fileName;
	if (warn && !m_UnsuffixedReported.exchange(true))
		reportF(SeverityTypeID::ST_Warning,
			"Deprecated: MMD storage {} was written by GeoDMS 20.28 or earlier, which named a data file after its item without an extension; "
			"{} is read from {} instead of {}. Write the storage again to convert it: a write gives each data file the extension {} "
			"and removes the file without it. GeoDms {} will not read data files without the extension. "
			"This warning is given once per storage per session."
			, storeFolder.c_str(), SharedStr(relItemName).c_str(), unsuffixedName.c_str(), fileName.c_str(), STORE_DATA_FILE_EXTENSION
			, DMS_DEPRECATION_ERROR_MAJOR);
	return unsuffixedName;
#else
	return fileName;
#endif
}

FileDateTime MmdStorageManager::GetLastChangeDateTime(const TreeItem* storageHolder, CharPtr path) const
{
	if (DoesExist(storageHolder)) // TODO: lock this file from here on.
	{
		// a data file, or else, for a unit or container, the folder of its items, as in DoCheckExistence (#1349)
		auto fileName = *path ? FindDataFileName(CharPtrRange(path, StrLen(path)), false) : GetFullFileName(path);
		if (!IsFileOrDirAccessible(fileName))
			fileName = GetFullFileName(path);
		m_FileTime = GetFileOrDirDateTime(fileName);
	}
	return m_FileTime;
}

bool MmdStorageManager::DoCheckExistence(const TreeItem* storageHolder, const TreeItem* storageItem) const
{
	if (!storageItem)
		return AbstrStorageManager::DoCheckExistence(storageHolder, storageItem);

	// a unit or container below the holder is the folder of its items, which has no extension (#1349)
	auto relName = storageItem->GetRelativeName(storageHolder);
	if (relName.empty() || !IsDataItem(storageItem))
		return IsFileOrDirAccessible(GetFullFileName(relName.c_str()));
	return IsFileOrDirAccessible(FindDataFileName(relName.AsRange(), false));
}

void MmdStorageManager::DoUpdateTree(const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const
{
	if (curr != storageHolder) // only update the root item
		return;
	if (curr->HasConfiguredCalcRule()) // don't read schema info if the item has a calculation rule; this is the production case (#587: a read installed by the engine is not one)
		return;

	bool isReadHolder = storageReadOnlyPropDefPtr->GetValue(storageHolder);
	if (isReadHolder)
	{
		// #1154/#1179 usage contract for a read holder: the reader declares ONLY the holder --
		// StorageName plus StorageReadOnly -- and everything below it comes from the dictionary.
		// Anything else is refused loudly rather than merged over: a reader-declared sub-item
		// would collide with its dictionary namesake, and a reader-declared IntegrityCheck on
		// the holder would be silently replaced by the restrictions the dictionary carries
		// (which, conversely, guard all merged sub-items since #1180).
		if (m_MergedReadHolders.contains(curr))
			return; // this holder's dictionary is already merged; its sub-items are the dictionary's
		if (curr->_GetFirstSubItem())
			curr->throwItemErrorF(
				"a read-only MMD storage holder must not declare sub-items; "
				"they are defined by the dictionary of {}", GetNameStr());
		if (integrityCheckPropDefPtr->HasNonDefaultValue(curr))
			curr->throwItemErrorF(
				"an IntegrityCheck on a read-only MMD storage holder is not supported; "
				"the restrictions of {} come from its dictionary", GetNameStr());
	}
	else if (curr->_GetFirstSubItem())
		return;

	auto dictFileName = GetFullFileName("0Dictionary.dms");

	if (!IsFileOrDirAccessible(dictFileName))
	{
		if (!isReadHolder)
			return; // the store is yet to be written: DoWriteTree creates the dictionary at OpenForWrite

		// #1272: for a read holder the dictionary IS the store; without it the holder would become an
		// empty container, ready, with nothing below it that could ever fail -- the missing store went
		// unreported where a gdal.vect holder on a missing shape file turns red. The two cases are told
		// apart: no folder at all, or a folder that is not (or no longer) a complete store.
		if (!IsFileOrDirAccessible(GetNameStr()))
			curr->throwItemErrorF("MMD storage {} does not exist", GetNameStr());
		curr->throwItemErrorF(
			"MMD storage {} has no dictionary {}: the folder is not a complete MMD store"
			, GetNameStr(), dictFileName);
	}
	if (!s_AppendTreeFromConfigurationPtr)
		throwErrorD("MmdStorageManager::DoUpdateTree", "s_AppendTreeFromConfigurationPtr is not set");

	s_AppendTreeFromConfigurationPtr(dictFileName.c_str(), curr);
	m_MergedReadHolders.insert(curr);
}

namespace {

	// #1245: DisableStorage below an MMD holder is refused, not skipped. Everything below the holder
	// is the store: skipping an item wrote the attributes declared on it against a domain the
	// dictionary does not carry, and where the flag had been lost -- a template's case parameters
	// lost it on instantiation -- the parameter unit was written as a stored domain of its own,
	// which the reader could not combine with the store it was derived from. Either way the store
	// was written without complaint and failed much later, in the reader. Only the engine's own
	// shadows of a referred cache root's sub-items (TSF_MergedFromRefItem) are still skipped, as
	// XML_Dump does: no configuration declared those. The shadow's own subtree is not visited
	// either, mirroring the dump.
	void Mmd_RefuseDisabledStorage(const TreeItem* storageHolder, WeakStr storageName)
	{
		std::vector<const TreeItem*> stack{ storageHolder };
		while (!stack.empty())
		{
			auto ti = stack.back();
			stack.pop_back();
			for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
			{
				if (!sub->IsDisabledStorage())
				{
					stack.push_back(sub);
					continue;
				}
				if (sub->IsMergedFromRefItem())
					continue;
				sub->throwItemErrorF(
					"DisableStorage is not supported below the MMD storage {} that is being written: "
					"every item below its holder {} is part of the store. "
					"Move this item outside the holder or drop the property."
					, storageName, storageHolder->GetFullName());
			}
		}
	}

} // anonymous namespace

//////////////////////////////////////////////////////////////////////
// #1275: the properties that say how an item is shown travel with the store
//
// The dictionary is written without DumpSubTags, which would also carry the rule, the storage
// properties and the checks. Five properties describe an item rather than compute or store it:
// Descr, Label, DialogType, and the references DialogData and cdf. Without them a BrushColor
// written with DialogType = "BrushColor" came back as a plain uint32 attribute, a constant style
// parameter as its rule without its DialogType, and a store could not carry a visualisation
// style of its own (ObjectVision/BAG-Tools#5); a reader may declare nothing under its holder.
//
// A reference is kept only when every item it names lies inside the store, resolved the way a
// reader can resolve it: up-scope for the first name part, down for the rest, dots as in any
// path, and never past the holder. The dictionary is merged under the reader's holder, where a
// store-relative path names the same item and any other path names something else or nothing,
// and a DialogData or cdf that names nothing is an error on the reader (GetDialogDataRef throws,
// a map view refuses an item whose cdf names no data item). The lookup walks the raw tree: the
// configuration does not change during a write session, so what it finds at OpenForWrite holds
// for every later emission.
//////////////////////////////////////////////////////////////////////

namespace {

	const TreeItem* Mmd_RawSubItem(const TreeItem* ti, CharPtrRange name)
	{
		for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
		{
			auto subName = sub->GetName();
			if (std::equal(name.begin(), name.end(), subName.begin(), subName.send()))
				return sub;
		}
		return nullptr;
	}

	// a part of k dots goes up k-1 levels: '.' is here, '..' the parent, '...' the grandparent
	const TreeItem* Mmd_Ascend(const TreeItem* ti, SizeT nrDots)
	{
		for (; ti && nrDots > 1; --nrDots)
			ti = ti->GetTreeParent().get();
		return ti;
	}

	const TreeItem* Mmd_ResolveInside(const TreeItem* root, const TreeItem* item, CharPtrRange path)
	{
		if (path.empty() || *path.begin() == '/')
			return nullptr; // absolute: the writer's tree, not the reader's
		const TreeItem* curr = nullptr;
		CharPtr i = path.begin(), e = path.end();
		while (true)
		{
			CharPtr j = std::find(i, e, '/');
			CharPtrRange part(i, j);
			if (part.empty())
				return nullptr;
			bool dots = std::all_of(part.begin(), part.end(), [](char ch) { return ch == '.'; });
			if (curr)
				curr = dots ? Mmd_Ascend(curr, part.end() - part.begin()) : Mmd_RawSubItem(curr, part);
			else if (dots)
				curr = Mmd_Ascend(item, part.end() - part.begin());
			else // the first name part is searched from the item upward, as an identifier is
				for (auto loc = item; loc && !curr && root->DoesContain(loc); loc = loc->GetTreeParent().get())
					curr = Mmd_RawSubItem(loc, part);
			if (!curr || !root->DoesContain(curr))
				return nullptr;
			if (j == e)
				return curr;
			i = j + 1;
		}
	}

	// DialogData holds one path or several separated by ';' (GetNextDialogDataRef); cdf holds one
	bool Mmd_RefersInside(const TreeItem* root, const TreeItem* item, const SharedStr& refs)
	{
		CharPtr i = refs.begin(), e = refs.send();
		while (true)
		{
			CharPtr j = std::find(i, e, ';');
			if (!Mmd_ResolveInside(root, item, CharPtrRange(i, j)))
				return false;
			if (j == e)
				return true;
			i = j + 1;
		}
	}

	void Mmd_GatherPresentationTags(const TreeItem* root, Mmd_PresentationTagMap& tags)
	{
		assert(IsMetaThread()); // the only thread that may read a stored property
		tags.clear();
		std::vector<const TreeItem*> stack{ root };
		while (!stack.empty())
		{
			auto ti = stack.back(); stack.pop_back();
			for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
				stack.push_back(sub);
			if (ti == root)
				continue; // the reader declares its holder itself
			Mmd_PresentationTags t;
			if (descrPropDefPtr->HasNonDefaultValue(ti))
				t.descr = descrPropDefPtr->GetRawValueAsSharedStr(ti);
			if (labelPropDefPtr->HasNonDefaultValue(ti))
				t.label = labelPropDefPtr->GetRawValueAsSharedStr(ti);
			if (dialogTypePropDefPtr->HasNonDefaultValue(ti))
				t.dialogType = dialogTypePropDefPtr->GetRawValueAsSharedStr(ti);
			if (dialogDataPropDefPtr->HasNonDefaultValue(ti))
			{
				auto dialogData = dialogDataPropDefPtr->GetRawValueAsSharedStr(ti);
				if (Mmd_RefersInside(root, ti, dialogData))
					t.dialogData = dialogData;
			}
			if (cdfPropDefPtr->HasNonDefaultValue(ti))
			{
				auto cdf = cdfPropDefPtr->GetRawValueAsSharedStr(ti);
				if (Mmd_RefersInside(root, ti, cdf))
					t.cdf = cdf;
			}
			if (!t.descr.empty() || !t.label.empty() || !t.dialogType.empty() || !t.dialogData.empty() || !t.cdf.empty())
				tags[ti] = std::move(t);
		}
	}

	// #1350: the construction attributes of an item as OutStreamBase::DumpPropList writes them into a
	// dictionary, which is DMS: the properties in xml_mode::attribute, base classes first
	void Mmd_ReadConstructionAttrs(const Object* self, const Class* cls, std::vector<std::pair<SharedStr, SharedStr>>& attrs)
	{
		if (auto base = cls->GetBaseClass())
			Mmd_ReadConstructionAttrs(self, base, attrs);
		for (auto propDef = cls->GetLastPropDef(); propDef; propDef = propDef->GetPrevPropDef())
			if (propDef->GetSetMode() > set_mode::none && propDef->GetXmlMode() == xml_mode::attribute && propDef->HasNonDefaultValue(self))
				attrs.emplace_back(SharedStr(propDef->GetNameID()), propDef->GetRawValueAsSharedStr(self));
	}

	// #1350: what the dump of the previous dictionary wrote for ti, read back from the merged copy. Its
	// unit references were never resolved there, so the raw accessors give them as that dictionary
	// spelled them: relative inside the store, by the absolute path outside it (UnitRefDumpValue).
	Mmd_StoredDecl Mmd_ReadStoredDecl(const TreeItem* ti, const TreeItem* root)
	{
		bool isRoot = (ti == root);
		Mmd_StoredDecl decl;
		decl.signature = ti->GetSignature();
		decl.name = SharedStr(ti->GetNameID());
		Mmd_ReadConstructionAttrs(ti, ti->GetDynamicClass(), decl.attrs);
		if (!isRoot) // as Mmd_GatherPresentationTags; the references were checked when that dictionary was written
		{
			if (descrPropDefPtr->HasNonDefaultValue(ti))      decl.tags.descr      = descrPropDefPtr->GetRawValueAsSharedStr(ti);
			if (labelPropDefPtr->HasNonDefaultValue(ti))      decl.tags.label      = labelPropDefPtr->GetRawValueAsSharedStr(ti);
			if (dialogTypePropDefPtr->HasNonDefaultValue(ti)) decl.tags.dialogType = dialogTypePropDefPtr->GetRawValueAsSharedStr(ti);
			if (dialogDataPropDefPtr->HasNonDefaultValue(ti)) decl.tags.dialogData = dialogDataPropDefPtr->GetRawValueAsSharedStr(ti);
			if (cdfPropDefPtr->HasNonDefaultValue(ti))        decl.tags.cdf        = cdfPropDefPtr->GetRawValueAsSharedStr(ti);
		}
		else if (integrityCheckPropDefPtr->HasNonDefaultValue(ti))
			decl.integrityCheck = integrityCheckPropDefPtr->GetRawValueAsSharedStr(ti); // what Mmd_SynthesizeExternalUnitRestrictions wrote
		if (IsDataItem(ti))
		{
			auto adi = AsDataItem(ti);
			if (auto& calc = adi->GetCalculatorMember(); calc && calc->IsDataBlock())
				decl.dataBlock = calc->GetExpr();
			for (bool isDomainRole : { true, false })
			{
				auto* propDef = isDomainRole ? s_DomainUnitPropDefPtr : s_ValuesUnitPropDefPtr;
				if (isDomainRole && !propDef->HasNonDefaultValue(adi))
					continue; // a parameter
				auto unitRef = propDef->GetRawValue(adi);
				if (!unitRef.empty() && *unitRef.begin() == '/')
					decl.outsideUnits.emplace_back(std::move(unitRef), isDomainRole);
			}
		}
		for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
			decl.subItems.emplace_back(sub->GetNameID(), std::string(sub->GetRelativeName(root).c_str()));
		return decl;
	}

	// #1316: what the dictionary that an earlier session left says of each unit and each rule-only
	// attribute. Read the way a reader reads it: the dictionary is merged into an item of the class
	// of the holder, here a detached one that nothing shows and that never gets its meta info, and
	// what the merge set on each item is read back through the raw accessors, which read a member
	// and nothing more. A dictionary this configuration cannot take, a unit holder over a container
	// store say, fails the merge and describes nothing.
	// #1350: and how it declares each item, in decls.
	Mmd_StoredEntryMap Mmd_ReadStoredEntries(const TreeItem* storageHolder, const SharedStr& dictFileName, Mmd_StoredDeclMap& decls)
	{
		assert(IsMetaThread());
		Mmd_StoredEntryMap entries;
		decls.clear();
		if (!s_AppendTreeFromConfigurationPtr || !IsFileOrDirAccessible(dictFileName))
			return entries; // the first write session of this store

		StaticMtIncrementalLock<TreeItem::s_NotifyChangeLockCount> dontNotify;
		auto root = TreeItem::CreateConfigRoot(GetTokenID_mt("MmdPreviousDictionary"));
		// as at the release of a configuration root: what the merge made, the calculator of a data block
		// among them, holds its suppliers, and those cycles are broken before the last owning reference
		// goes, or the tree and the Lisp terms it holds outlive the process (a Debug teardown assertion)
		auto breakCycles = make_scoped_exit([&root] { root->ResetSubTreeConfigData(); });
		auto previous = TreeItem_CreateItem(root.get(), storageHolder->GetNameID(), storageHolder->GetDynamicClass());
		s_AppendTreeFromConfigurationPtr(dictFileName.c_str(), previous.get());
		if (previous->WasFailed(FailType::MetaInfo))
			return entries;

		static const TokenID rangeID = GetTokenID_mt("range"), catRangeID = GetTokenID_mt("cat_range"); // the names RangeProp registers
		auto addEntry = [&](const TreeItem* ti)
			{
				auto relName = (ti == previous.get()) ? std::string() : std::string(ti->GetRelativeName(previous.get()).c_str());
				if (!ti->GetExprMember().empty())
				{
					entries[relName] = Mmd_StoredEntry{ Mmd_StoredEntryKind::rule, ti->GetExprMember() };
					return;
				}
				if (!IsUnit(ti))
					return;
				for (auto [kind, id] : { std::pair{ Mmd_StoredEntryKind::range, rangeID }, std::pair{ Mmd_StoredEntryKind::cat_range, catRangeID } })
				{
					auto pd = ti->GetDynamicClass()->FindPropDef(id);
					if (pd && pd->HasNonDefaultValue(ti))
					{
						entries[relName] = Mmd_StoredEntry{ kind, pd->GetRawValueAsSharedStr(ti) };
						return;
					}
				}
			};
		// the raw walk, as Mmd_GatherPresentationTags does: WalkConstSubTree updates the meta info of each
		// item it passes, which made keys and DataControllers for this tree that outlived it
		std::vector<const TreeItem*> stack{ previous.get() };
		while (!stack.empty())
		{
			auto ti = stack.back();
			stack.pop_back();
			for (auto sub = ti->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
				stack.push_back(sub);
			addEntry(ti);
			auto relName = (ti == previous.get()) ? std::string() : std::string(ti->GetRelativeName(previous.get()).c_str());
			decls[relName] = Mmd_ReadStoredDecl(ti, previous.get());
		}
		return entries;
	}

} // anonymous namespace

void MmdStorageManager::DoWriteTree(const TreeItem* storageHolder)
{
	if (!storageHolder)
		return;

	ExportMetaInfo(storageHolder, storageHolder);

	Mmd_RefuseDisabledStorage(storageHolder, GetNameStr());

	auto dictFileName = GetFullFileName("0Dictionary.dms");

	auto osb = VectorOutStreamBuff();
	auto out = OutStream_DMS(&osb, calcRulePropDefPtr);

	// #1154: let XML_Dump synthesize the external-unit restrictions at this root
	t_MmdDictionaryRoot = storageHolder;
	auto resetRoot = make_scoped_exit([] { t_MmdDictionaryRoot = nullptr; });

	// #1275: the presentation properties, gathered by GatherPresentationTagsOnce when the first item
	// under this store was prepared (TreeItemDataUsage.cpp). Not here: an emission can run on the
	// thread that commits a unit (#1155), or on the meta thread inside a commit, where a stored
	// property may not be read (StoredPropDef::HasNonDefaultValue enters IndexedString under the
	// commit's ceiling; that is where the Debug battery stopped the first two cuts of this).
	assert(m_PresentationTagsGathered);
	t_MmdPresentationTags = &m_PresentationTags;
	auto resetTags = make_scoped_exit([] { t_MmdPresentationTags = nullptr; });

	// #1316: what an earlier session wrote for the items this one does not produce, see m_StoredEntries
	t_MmdDictionaryManager = this;
	auto resetManager = make_scoped_exit([] { t_MmdDictionaryManager = nullptr; });

	TreeItem_XML_DumpOrThrow(storageHolder, &out, false);

	// #1298: the first emission begins the write session; another process that writes this store stops it here,
	// before the dictionary is touched
	GetStoreLockForWrite();

	// #1298: a new dictionary replaces the old one as a whole; overwriting it in place left half a dictionary
	// to a reader, and to the next session when the write was interrupted
	auto tmpFileName = MakeStoreTmpName(dictFileName, 'w', NextStoreFileNr());
	try {
		{
			auto fsb = FileOutStreamBuff(tmpFileName, true);
			fsb.WriteBytes(osb.GetData(), osb.CurrPos());
			fsb.Close(); // RTC-A05: a dictionary that was not written, or only in part, is an error
		}
		ReplaceFileBy(dictFileName, tmpFileName);
	}
	catch (...)
	{
		KillFileOrDir(tmpFileName, false);
		throw;
	}
}

auto MmdStorageManager::GetStoreLockForWrite() const -> std::shared_ptr<StoreLock>
{
	auto lock = std::scoped_lock(m_StoreLockMutex);
	if (!m_StoreLock || !m_StoreLock->IsForWrite())
	{
		auto storeLock = std::make_shared<StoreLock>(GetNameStr(), true);
		storeLock->BeginWriteSession(); // throws when another process writes this store
		RemoveStoreLeftovers(GetNameStr()); // of another process: none writes now
		m_StoreLock = std::move(storeLock);
	}
	return m_StoreLock;
}

auto MmdStorageManager::GetStoreLockForRead() const -> std::shared_ptr<StoreLock>
{
	auto lock = std::scoped_lock(m_StoreLockMutex);
	if (!m_StoreLock)
		m_StoreLock = std::make_shared<StoreLock>(GetNameStr(), false);
	return m_StoreLock;
}

// #1275: called from TreeItem::PrepareDataUsage for every item under an MMD store, on the meta
// thread with no lock ceiling in force, where Mmd_QualifiesAsRuleOnly reads a stored property as
// well. The first call gathers for the whole store; the configuration does not change during a
// write session, so what it finds holds for every emission of the dictionary.
void MmdStorageManager::GatherPresentationTagsOnce(const TreeItem* storageHolder)
{
	if (m_PresentationTagsGathered)
		return;
	assert(IsMetaThread());

	// #1316: parsed before the lock is taken; only the meta thread gets here, and the store is not
	// opened for writing before this call returns (every OpenForWrite of an MMD store comes after it)
	Mmd_StoredDeclMap storedDecls;
	auto storedEntries = IsReadOnly() ? Mmd_StoredEntryMap() : Mmd_ReadStoredEntries(storageHolder, GetFullFileName("0Dictionary.dms"), storedDecls);

	auto lock = lock_t(m_CriticalSection);
	if (m_PresentationTagsGathered)
		return;
	Mmd_GatherPresentationTags(storageHolder, m_PresentationTags);
	m_StoredEntries = std::move(storedEntries);
	m_StoredDecls = std::move(storedDecls);
	m_PresentationTagsGathered = true;
}

auto MmdStorageManager::FindStoredEntry(const std::string& relName) const -> const Mmd_StoredEntry*
{
	auto i = m_StoredEntries.find(relName);
	return (i == m_StoredEntries.end()) ? nullptr : &i->second;
}

auto MmdStorageManager::FindStoredDecl(const std::string& relName) const -> const Mmd_StoredDecl*
{
	auto i = m_StoredDecls.find(relName);
	return (i == m_StoredDecls.end()) ? nullptr : &i->second;
}

auto MmdStorageManager::GetCarriedSubItems(const TreeItem* item, const std::string& relName) const -> std::vector<std::pair<std::string, const Mmd_StoredDecl*>>
{
	std::vector<std::pair<std::string, const Mmd_StoredDecl*>> result;
	auto decl = FindStoredDecl(relName);
	if (!decl)
		return result;
	for (const auto& [id, subRelName] : decl->subItems)
	{
		bool inTree = false;
		for (auto sub = item->_GetFirstSubItem(); sub && !inTree; sub = sub->GetNextItem())
			inTree = (sub->GetNameID() == id);
		if (inTree)
			continue; // declared by this tree, as this session has it
		if (auto subDecl = FindStoredDecl(subRelName))
			result.emplace_back(subRelName, subDecl);
	}
	return result;
}

bool Mmd_IsRuleUnapplied(const TreeItem* item)
{
	return !item->GetExprMember().empty() && !item->Was(ProgressState::MetaInfo) && !item->IsPassor();
}

void MmdStorageManager::NoteStoredEntry(const std::string& relName, Mmd_StoredEntryKind kind, SharedStr text)
{
	m_StoredEntries[relName] = Mmd_StoredEntry{ kind, std::move(text) };
}

void MmdStorageManager::NoteRuleUnits(const TreeItem* item, const std::vector<const AbstrUnit*>& units)
{
	assert(IsMetaThread());
	std::vector<std::weak_ptr<const TreeItem>> refs;
	for (auto u : units)
		refs.emplace_back(make_shared_tree(u, no_zombies{}));
	auto lock = lock_t(m_CriticalSection);
	m_RuleUnits[item] = std::move(refs);
}

auto MmdStorageManager::GetRuleUnits(const TreeItem* item) const -> std::vector<std::shared_ptr<const TreeItem>>
{
	std::vector<std::shared_ptr<const TreeItem>> result;
	if (auto i = m_RuleUnits.find(item); i != m_RuleUnits.end())
		for (const auto& ref : i->second)
			if (auto u = ref.lock())
				result.emplace_back(std::move(u));
	return result;
}

bool MmdStorageManager::HasProducedContent(const TreeItem* item) const
{
	if (m_MaterializedAt.contains(item))
		return true;
	auto lock = std::lock_guard(m_WriteThroughMutex);
	return m_WrittenThrough.contains(item);
}

void MmdStorageManager::UpdateDictionary(const TreeItem* storageHolder)
{
	// #1155: called when a unit under this storage commits, i.e. when its range has just
	// become ready. The dictionary emitted at OpenForWrite time skipped the Range subtag
	// of units that were not calculated yet (see the var-range branch of TreeItem::XML_Dump,
	// #1130); re-emitting it here completes the dictionary before the write session ends.
	auto lock = lock_t(m_CriticalSection);
	// Not `m_IsOpen && m_IsOpenedForWrite`: the storage is already CLOSED when the last stored
	// attribute finishes committing, and that is exactly the moment the extent of a domain
	// declared outside this storage first becomes readable (#1154). The dictionary is a separate
	// text file, so refreshing it needs the write SESSION, not the mapped storage. Before
	// OpenForWrite has run there is nothing to refresh, which m_IsOpenedForWrite still states.
	if (!m_IsOpenedForWrite)
		return; // nothing emitted yet: OpenForWrite will dump the dictionary with the now-ready range

	SuspendTrigger::FencedBlocker blockSuspension("MmdStorageManager::UpdateDictionary");
	DoWriteTree(storageHolder);
}

// #587: an attribute of the store is read by mapping its file (storage_read_attr / storage_read_value,
// the mapping arm of StorageReadOperators.cpp); the units keep the ranges the dictionary gave them and
// are not read.
ReadCallSpec MmdStorageManager::DescribeReadCall(const TreeItem* storageHolder, const TreeItem* item) const
{
	if (!IsDataItem(item))
		return {};
	return DescribeAttrRead(storageHolder, AsDataItem(item));
}

void MmdStorageManager::NoteWriteThrough(const TreeItem* configItem, const TreeItem* producedItem)
{
	assert(configItem && producedItem);
	auto produced = make_shared_tree(producedItem, no_zombies{});
	auto lock = std::lock_guard(m_WriteThroughMutex);
	m_WrittenThrough[configItem] = produced;
}

void MmdStorageManager::OpenForWriteFrom(const TreeItem* storageHolder, const TreeItem* item)
{
	assert(IsMetaThread());
	auto lock = lock_t(m_CriticalSection); // OpenForWrite asserts it held
	if (!IsOpenForWrite())
	{
		auto smi = StorageMetaInfo(storageHolder, item);
		OpenForWrite(smi);
	}
}

// #1247: see the declaration for why a stored item can end up without a file of its own.
void MmdStorageManager::MaterializeSharedContent(const TreeItem* storageHolder, const AbstrDataItem* adi)
{
	assert(IsMetaThread()); // what lets the lock be dropped for the copy: only this thread writes m_MaterializedAt
	assert(storageHolder);
	assert(adi);

	// Whose file holds this content? The produced array was filed under the back reference of the
	// shared cache item (see DataWriteLock in DataLocks.cpp), so when that is another item, this
	// item has no file and the dictionary would declare data that is not there.
	auto ultimate = adi->GetCurrUltimateItem();
	if (!ultimate || !ultimate->IsCacheItem())
		return; // nothing shared: this item produced its own array, write-through already wrote it

	// #1318: and when the back reference is this item, that says nothing about whether an array was
	// produced at all. A tile functor, the result of const() and id(), computes a tile when asked for
	// and never passes a DataWriteLock, so the store got no file while the dictionary declared data,
	// or kept the file an earlier session wrote. So skip only when the write-through mapped THIS
	// result into this item's file.
	{
		auto lock = std::lock_guard(m_WriteThroughMutex);
		if (auto i = m_WrittenThrough.find(adi); i != m_WrittenThrough.end() && i->second.lock() == ultimate)
			return;
	}

	auto stamp = adi->GetLastChangeTS();

	auto relName = adi->GetRelativeName(storageHolder);
	if (relName.empty())
		relName = SharedStr("@main"); // the same name DataWriteLock gives the holder itself
	auto fileName = GetDataFileName(relName.AsRange()); // #1349: with the extension

	{
		// m_CriticalSection is a binary_semaphore, not recursive, and OpenForWrite asserts that the
		// caller already holds it. Held for the guard check and the open only: a worker running a
		// storage_read_* CalcResult of this store holds the same semaphore, so keeping it across a
		// copy that can be gigabytes would block every read of the store for that whole time.
		// Releasing it for the copy costs no safety, because the ordinary write-through path holds
		// no such lock at all -- an operator fills its FileTileArray with this section untaken.
		auto lock = lock_t(m_CriticalSection);
		if (auto i = m_MaterializedAt.find(adi); i != m_MaterializedAt.end() && i->second == stamp)
			return; // already copied, and neither this item nor a supplier has changed since

		// The store may never have been opened: TreeItem::PrepareDataUsage takes its
		// CheckCalculatingOrReady short cut before the arm that calls OpenForWrite, so a store whose
		// every item is already ready produced no folder and no dictionary at all, silently and with
		// exit 0. Opening it here rather than there keeps that hot path untouched.
		if (!IsOpenForWrite())
		{
			auto smi = StorageMetaInfo(storageHolder, const_cast<AbstrDataItem*>(adi));
			OpenForWrite(smi);
		}
	}

	{
		DataReadLock readLock(adi); // nests with the one CommitDataChanges holds: lock_shared only counts
		auto adu = adi->GetAbstrDomainUnit();
		assert(adu && adu->HasInterest()); // CreateFileTileArray needs a defined, interested domain;
		                                   // both hold here: the domain IS the ready source's

		// An AbstrDataObject is a SharedObj, counted intrusively, so it must be held in a
		// SharedPtr and never in the bare unique_ptr the factory hands back: CopyData takes a
		// counted reference of its own, and letting that be the FIRST one drives the count 0->1->0,
		// which destroys the object while the unique_ptr still owns it and deletes it again. This
		// release-into-a-SharedPtr is the same handoff DataWriteLock makes (DataLocks.cpp).
		SharedPtr<AbstrDataObject> target;
		target.reset(CreateFileTileArray(adi, nullptr, dms_rw_mode::write_only_all, fileName, false, GetStoreLockForWrite()).release()); // #1298: published by FinishWrite
		MG_CHECK(target);
		CopyData(adi->GetRefObj().get(), target.get());
		target->FinishWrite(); // #1280
	} // mapping closed here, before the caller's UpdateDictionary declares the file

	auto lock = lock_t(m_CriticalSection);
	m_MaterializedAt[adi] = stamp; // only after the copy returned: a throw or a suspension leaves no mark
}

bool IsInMMD(const AbstrDataItem* cacheItem)
{
	auto configItem = (!cacheItem->m_BackRef.expired() && IsDataItem(cacheItem->m_BackRef.lock().get())) ? AsDataItem(cacheItem->m_BackRef.lock().get()) : cacheItem;
	if (auto sp = configItem->GetCurrStorageParent(true))
	{
		auto sm = sp->GetStorageManager();
		assert(sm);
		if (auto mmd = dynamic_cast<MmdStorageManager*>(sm))
			return true;
	}
	return false;
}

//----------------------------------------------------------------------
// instantiation and registration
//----------------------------------------------------------------------

// lower case like every other storage type name: the type name is a token, the registry folds
// case, and StorageType = "mmd", the spelling the wiki and the configurations use, reported a case
// mix-up against "MMD" (#1262).
IMPL_DYNC_STORAGECLASS(MmdStorageManager, "mmd")
