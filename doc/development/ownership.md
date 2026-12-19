# TreeItem ownership: who owns whom

*Status (2026-12-19): reference for the ownership model. The code audit of 2026-09-27 found that two
reference-counting systems coexist and that the in-repo `WeakPtr<T>` was a raw pointer named like a weak
pointer (PLN-A05). On 2026-12-18 `WeakPtr<T>` was renamed `ObserverPtr<T>` (section 9.1), and on
2026-12-19 steps 9.2, 9.3, 9.4 and 9.7 landed in 3cdb7a868, step 9.6 in 82be8317d, and step 9.8 in
4b615f835 and a second commit for #1436, and the two defects of section 9.5 were fixed in 59a2e46c4
(#1437); section 5
records why the intrusive count stays, section 8 why sections 15.1, 15.2 and 15.7 of the migration
plan are not taken up, and section 9 the steps and what is left of them. The TreeItem family moved
from the intrusive `SharedPtr`/`WeakPtr` to `std::shared_ptr`/`std::weak_ptr` on 2026-06-28
(3f17a26e5 to ae5fecde5), the transitional wrappers went on 2026-07-02 (70c3f9422), and the
pointer-safety review was fixed in 36aa718b8, 55a3968ba and 3d5d95f96. This page replaces four
documents, now history in `doc/archive/`:
[std-ptr-migration-plan.md](../archive/std-ptr-migration-plan.md) (the design),
[stdptr-migration-handoff.md](../archive/stdptr-migration-handoff.md) (the work log),
[ptr-safety-review-2026-07-02.md](../archive/ptr-safety-review-2026-07-02.md) (the audit and its
fixes) and [teardown-leak-and-ownership-cycles.md](../archive/teardown-leak-and-ownership-cycles.md)
(the leak hunt that started it). Open work is in sections 8 and 9.*

## 1. Three kinds of count

- **Lifetime** of a TreeItem-family object (`TreeItem`, `AbstrUnit`, `Unit<V>`, `AbstrDataItem`;
  `AbstrParam` is an alias of `AbstrDataItem`) is a `std::shared_ptr` control block:
  `struct TreeItem : Actor, std::enable_shared_from_this<TreeItem>`. A TreeItem has no intrusive
  reference count.
- **Interest** (should the data be kept resident) is the intrusive `Actor::m_InterestCount`,
  independent of lifetime. An item can be destroyed while consumers still hold interest in it; its
  destructor therefore undoes its own supplier interest (`StopSupplInterest`).
- **Usage locks** are counts of a third kind: `TreeItem::m_ItemLockCount` (item read/write locks,
  `ItemLocks.cpp`) and `AbstrDataItem::m_DataLockCount` (data locks). `DataReadLock` declares its
  owning `m_KeepItemAlive` first, so that it is destroyed last and no count-bearing lock is ever the
  item's last owner.

Everything else that is reference counted stays intrusive (`SharedBase`, `SharedPtr<T>`): see section 5.

## 2. The tree and its side edges

Ownership in the tree points down. Every other edge between TreeItems is weak, with a few
deliberate owning exceptions.

| edge | type | kind |
|---|---|---|
| `TreeItem::m_FirstSub`, `m_Next` | `std::shared_ptr<TreeItem>` | owning: a parent owns its first child, each child owns its next sibling; `~TreeItem` tears the sibling chain down iteratively |
| `TreeItem::m_Parent` | `std::weak_ptr<const TreeItem>` | weak |
| `TreeItem::m_BackRef` | `std::weak_ptr<const TreeItem>` | weak: cache root to the config item that refers to it |
| `TreeItem::mc_RefItem`, `mc_OrgItem` | `std::weak_ptr<const TreeItem>` | weak |
| `AbstrDataItem::m_DomainUnit`, `m_ValuesUnit` | `WeakUnit` (`std::weak_ptr<const AbstrUnit>`) | weak; lock at use, or `GetDomainUnitOrThrow()`/`GetValuesUnitOrThrow()` |
| `UsingCache::m_Usings` | `std::vector<std::weak_ptr<const TreeItem>>` | weak; a namespace detaches itself from its incoming caches |
| `AbstrCalculator::m_Holder` | `std::weak_ptr<const TreeItem>` | weak |
| tile functor `m_ResultAdi` (`TileFunctorImpl.h`) | `std::weak_ptr<AbstrDataItem>` | weak, cleared by `ImLosingIt()`; since 0fc692c63 (TIC-A10) `OperAttrBin`'s apply function also captures its result weakly |
| `SessionData::m_ConfigRoot`, `m_ConfigSettings` | `SharedTreeItem` | owning: the session owns the configuration tree |
| `AbstrCalculator::m_SearchContext` | `SharedTreeItem` | owning, may point up the tree (to the config root as fallback) |
| `SupplCache` (explicit suppliers) | `std::shared_ptr<const TreeItem>[]` | owning |
| `ConfigProperties::mc_CheckGuardians` (#1218) | `std::shared_ptr<const TreeItemCheckGuardians>` | owning, may hold cross-branch suppliers |
| `s_ExtPins` (`TicItemSupport.cpp`) | `std::multiset<SharedTreeItem>` | owning: the pins of the C API `DMS_TreeItem_AddRef`/`Release` |

The upward owning edges of calculators, supplier caches and check guardians form cycles with the
tree. They are cut at teardown, not by weak pointers: `TreeItem::EnableAutoDelete` on the config root
marks the session cancelling, waits a bounded time for the session usages to drain (#1191),
resets interest, calls `ResetSubTreeConfigData` (calculators, integrity checkers, check guardians,
storage managers) and then `SessionData::ReleaseIt`, which drops the last owner.

Two consequences of `std::enable_shared_from_this` that code must respect: `weak_from_this()` of an
object expires when its destructor is entered, so during teardown a child can see an expired
`m_Parent` while it is still alive; and `shared_from_this()` on such an object throws
`std::bad_weak_ptr`.

## 3. Classifying a raw pointer

A raw pointer to a TreeItem-family object never becomes owning by itself. `ptr/SharedTreePtr.h`
provides the helpers:

- `make_shared_tree(p, newly_obj{})`: adopt a freshly created object as its first owner. It checks
  (`MG_CHECK2`) that the object has no control block yet.
- `make_shared_tree(p, existing_obj{})`: become an additional owner of an object that is already
  owned (`shared_from_this`; throws `bad_weak_ptr` if it is not).
- `make_shared_tree(p, no_zombies{})`: the safe weak-to-strong step; null if the object is expiring
  or not owned.
- `make_weak_tree(p)`: a weak reference from a raw pointer (empty when not owned).
- `lock_or_cancel(w)`: lock a stored weak pointer for a worker-side operation, and throw the task
  cancellation when it has expired (the configuration is being torn down).

Never write `std::shared_ptr<T>(rawPtr)` for a family object: that makes a second control block with
a delete deleter, and the object is freed under its real owners. The transitional wrapper made this
a compile error; since 70c3f9422 it is a convention, and `tools/check-ptr-discipline.ps1` enforces it
(section 6).

The policy: a pointer to a family object that is stored beyond a stack frame is a `std::weak_ptr`
(or one of the owning exceptions above); a stack-local borrow may stay raw. The validity of a raw
borrow rests on one of these rules, established by the verification round of 2026-07-03:
a `.lock()` temporary pins its target to the end of the full expression; a live item implies live
ancestors (parent owns child, and destruction runs top-down on the meta thread); a kind-1 result
holder cannot expire while it is set (section 4); an `OperationContext` co-owns the units of its
result and its arguments for its whole run; and a worker that finds an expired weak pointer cancels
or fails, it never skips silently. Check-then-lock (`if (!w.expired())` and a later `w.lock()->`)
is not a guard: lock once and keep the result.

## 4. DataControllers and the result holder

The DataController family (`TreeItemDualRef`, `DataController`, `FuncDC`, `SymbDC`, ...) stays
intrusive: `TreeItemDualRef : SharedActor`. A config item owns its DC through `mc_DC`
(`DataControllerRef`, an intrusive `SharedPtr<const DataController>`); a `FuncDC` owns its argument
DCs (`m_Args`, `m_OtherSuppliers`) and its `OperationContext` (`std::shared_ptr`). The links back
are not owning: `OperationContext::m_FuncDC` is an `ObserverPtr` (section 5), reset from both sides
before the `FuncDC` dies; code that reads it must hold `cs_ThreadMessing`, because a worker can reset it
(#1429 was a null check followed by a second read without that lock), and `s_DcMap` is a registry that `~DataController` erases itself from. Nothing
holds a `std::weak_ptr` to a DC, which is why DCs were left intrusive (section 14 of the migration plan).

The boundary between the two systems is `TreeItemDualRef::m_Data`, a `DcRef`
(`tic/TreeItemDualRef.h`): one `std::variant` whose active alternative is the state.

| arm | state | holds |
|---|---|---|
| 0 | empty | nothing |
| 1 | IsNew | `NewResult`: owns the fresh cache root result, which owns in turn the units that its cache items refer to only weakly and that no tree owns (`TreeItem::m_KeptUnits`) |
| 2 | IsOld, cache | `OldCacheSubItem`: owns the cache root of a sub-item, and borrows the sub-item itself |
| 3 | IsOld, config | `std::weak_ptr<const TreeItem>`: the tree owns the config item |
| 4 | IsTmp | `std::weak_ptr<TreeItem>`: an instantiation borrow at the calling site |

Accessors: `GetCurr()` returns an owning snapshot and is the safe way to read and hold the result.
`GetNew()` returns a mutable raw pointer and is `MG_CHECK`ed against the IsOld arms in Release too.
`GetOld()`, `operator->` and `GetCurrUlt()` return raw borrows (section 8). `operator bool`,
`IsNew()`, `IsOld()` and `IsTmp()` report which arm is set, not whether a weak arm is still alive.
A data item refers to its domain and values units only weakly, so the cache root of a result owns
the units that its items use and that no tree owns, in `TreeItem::m_KeptUnits`. Units that an
operator creates through a unit creator are handed to the kind-1 holder with `KeepAlive`, which
passes them on to `TreeItem::KeepUnitAlive` of the root; `CaptureResultUnits` collects the rest after
`CreateResultCaller`. `KeepUnitAlive` keeps each unit once and skips a unit in the root's own
subtree, which the tree owns already. Every owner of the root therefore owns the units, a kind-2
holder included, and `Clear()` on an invalidation drops only the DataController's own reference.
`GetOwnedSnapshot()` returns the cache root for arms 1 and 2, so that an `OperationContext` co-owns
it, with its subtree and its units, for its whole run (`m_KeptResultUnits`, `m_KeptArgUnits`), and a
meta-thread `DoInvalidate` cannot free them under a running worker.

Supplier interest crosses the boundary the same way: `SupplInterestListElem` holds a TreeItem
supplier through a weak `InterestPtr<std::weak_ptr<const Actor>>`, and a DataController supplier
through an owning `SharedActorInterestPtr` (`m_DcValue`).

## 5. What stays intrusive, and `ObserverPtr`

The intrusive count (`SharedBase`, `SharedPtr<T>`) stays for every type that uses it now; retiring either
of the two counting systems is not planned (PLN-A05, section 9). It owns the DataController family
(`TreeItemDualRef : SharedActor`), `AbstrDataObject` and the tile functors (`AbstrDataItem::m_DataObject`),
`AbstrCalculator`, `AbstrStorageManager`, `LispObj` (through `LispRef`), `UnitMetric`, `UnitProjection`
and `UnitCrs`, the range data, `SharedCharArray` behind `SharedStr`, `SharedArray`, in shv
`AbstrController`, `AbstrCaret`, `IndexCollector` and `FocusElemProvider`, and in stg `TNameSet`,
`TEnvironment` and `TRecordSet`. The two systems do not cross: no `std::shared_ptr` or `std::weak_ptr`
points to an intrusive type, and no `SharedPtr` to a TreeItem-family type. The reasons:

- These objects are made with `new` and then passed around as raw pointers (`LispPtr`,
  `const DataController*`). An intrusive count can be taken over again from any raw pointer to a live
  object; a `std::shared_ptr` made from a raw pointer to an object that already has an owner gets a second
  control block and deletes the object under its real owners (section 3).
- Nothing refers to them weakly except two registries that do it on the intrusive count: `s_DcMap`
  (`DataController.cpp`) and the hash-cons caches of Lisp (`set/Cache.h`, `ZeroSymbObjCache` in
  `LispRef.cpp`). They upgrade a raw entry with `DuplRef` (`no_zombies`) under the mutex in which the
  destructor removes its own entry, which is a correct liveness check. Section 14 of the migration plan found no weak
  reference to a DataController that would require `std::shared_ptr`, and that still holds.
- `std::shared_ptr` costs more memory: a pointer of 16 bytes instead of 8, a control block of 16 bytes per
  object (MSVC STL) instead of a 4-byte count, and 16 bytes more for `std::enable_shared_from_this`, which
  taking over from a raw pointer requires. A Lisp list cell holds two `LispRef`s.
- `SharedStr`, which uses the intrusive count, is on about 2950 lines in more than 360 files; retiring the
  toolkit would first need `SharedStr` replaced by `std::string`.
- The move of the TreeItem family showed what a change of ownership costs: a period in which one type was
  under both systems, rogue control blocks, ownerless units, lost interest of DataController suppliers and
  teardown hangs (the documents in `doc/archive/`).

`ObserverPtr<T>` (`ptr/ObserverPtr.h`, named after `std::experimental::observer_ptr`) is a non-owning raw
pointer: null by default, and `->` and `*` throw on null (`MG_CHECK`, also in Release). It does not check
whether the object is still alive. Until 2026-12-18 it was called `WeakPtr<T>`, which suggested the
liveness check of `std::weak_ptr`. `LispPtr`, `WeakStr`, `AssocPtr` and `AssocListPtr` are aliases over it
and keep their names: they are the borrowed counterparts of `LispRef` and `SharedStr`, as
`std::string_view` is of `std::string`.

The rule for new code: a pointer that is stored beyond one call and whose object may die before the
holder is a `std::weak_ptr` (for a std-managed object) or an owner. An `ObserverPtr` that is stored
beyond one call states in a comment why its object outlives every dereference: the object outlives the
holder by construction (a static registry, an iterator into its container), the holder lives within one
call while the caller keeps the owner, or named code resets the pointer before the object dies. A review
on 2026-12-18 sorted the 47 stored `ObserverPtr`s that way: one had a demonstrated gap (section 9.3)
and two a possible problem (section 9.5). Those three are fixed, and one of them,
`SelCaret::m_EntityIndexCollectorPtr`, is an owner since 59a2e46c4. Most of the others do not have that
comment yet; adding it, and removing the two that sit in code nothing uses (`ConstTileIter`,
`LockedIndexCollectorPtr`), is a small follow-up.

## 6. The guard

`tools/check-ptr-discipline.ps1` fails on a rogue `std::shared_ptr<TreeItem|Abstr*|Unit<...>>(raw)`
construction and warns on check-then-lock candidates. Its pattern covers only those type names: the rogue
control blocks for a `ViewPort` and a `GridLayer` in shv's `PasteGridController`, a double delete fixed in
48ed99e6c, were outside it. `analyze.bat` runs it since 6d2db64c8
(PLN-A06), and since 0563aa5a0 `batch\run_source_checks.bat` runs it with the other syntactic
checks from the `Test*Unit.bat` launchers and the setup scripts.

## 7. Known and accepted

What the pointer-safety review left alone on purpose, as of its last round (2026-07-03):

- Debug-only code and asserts that dereference a momentary lock; they are compiled out in Release.
- `AbstrBoundingBoxCache`: `g_BB_Register` is keyed by a raw `const AbstrDataObject*` and the cache
  keeps a raw `m_FeatureData`. The callers hold read locks, so this is hardening only, although a
  false hit after an address is reused remains possible.
- The C API in `AttrInterface.cpp` (then `attr_Interface.cpp`) has no in-template guard, so misuse
  dereferences null.
- `GetNew()` reads `kind()` and then the arm; a concurrent meta-thread `Clear()` in between is a data
  race, which now fails as `bad_variant_access` at the operation boundary instead of with a
  dangling pointer.

## 8. Open

- A UnitCreator site can hand `KeepAlive` a unit from the configuration: `plus` and `minus` return
  the values unit of an argument (`compatible_values_unit_creator_func`). `CollectCacheUnitsToKeepAlive`
  skips such a unit, because owning it closes a cycle through the config tree: the cache root owns the
  unit, the unit its sub-items, a sub-item its DataController, and that DataController the root.
  `KeepUnitAlive` does not skip it, and neither did the list in the kind-1 `DcRef` that it replaced in
  82be8317d, so the cycle is older than that commit. If nothing breaks it, the config unit with its
  subtree, the DataController and the cache root are never freed. A Debug `GeoDmsRun` on such a
  configuration (`attribute<zone> b := a + a` inside a unit `zone` of the configuration) reported no
  leaked TreeItems at exit; whether something breaks the cycle or the leak reports miss it is not
  known. #1441 proposes that `KeepUnitAlive` skips such a unit too.
- Raw borrows from temporaries remain. `GetOld()` is `m_Data.get().get()`, a raw pointer taken from a
  temporary owning snapshot, valid only while another owner holds the item. After 3cdb7a868 (section
  9.4) 33 code lines outside `TreeItemDualRef.h` call it, 61 use `resultHolder->` (which is
  `GetOld()`), and 4 call `GetCurrUlt()`, which takes its raw pointer from a temporary
  `GetCurrUltimateItem()`; on 2026-12-18 there were 58 and 8. Each rests on one of the rules of
  section 3. Returning a `std::weak_ptr` instead would not help: every TreeItem derives from
  `std::enable_shared_from_this`, arms 3 and 4 already store a `std::weak_ptr`, and a caller would
  have to `lock()` it, which gives the owning snapshot that `GetCurr()` already returns. Two points
  are open, and section 9.4 describes them: `GetItem` in `MoreDataControllers.cpp` (line 72), and the
  data race on the variant inside `DcRef`.
- Of the follow-ups in section 15 of the migration plan, 15.3, the temporary instrumentation
  (bae0848ce), 15.4, retiring `GraphicObject::Sync` (section 9.8, #1436), and 15.5, the wrappers
  (70c3f9422), are done. Open is 15.6, a keyed sub-item map. Three items rest
  on premises that no longer hold and are not taken up:
  - 15.1, flatten `DataController` into `TreeItemDualRef` and drop its `Actor` base, assumes a DC
    does no invalidation; `DataController` overrides `DoInvalidate` and `DoUpdate`, and `FuncDC`
    overrides `DoInvalidate` again. It is not a cleanup.
  - 15.2, retire the whole intrusive toolkit, contradicts section 14 of the same plan, which keeps
    the DC family intrusive; the other types of section 5 above use it as well, and the
    `newly_obj`/`existing_obj`/`no_zombies` tags that `make_shared_tree` takes live in
    `ptr/SharedPtr.h`. Section 5 records why the intrusive count stays.
  - 15.7, stop deriving `UnitClass` and `DataItemClass` from `TreeItemClass`: they do not.
    `UnitClass`, `DataItemClass` and `TreeItemClass` each derive from `Class` directly
    (`UnitClass.h`, `DataItemClass.h`, `TreeItemClass.h`).

## 9. Plan for the two counting systems (PLN-A05)

The code audit of 2026-09-27 (`doc/code-audit-2026-09-27.md`, PLN-A05) found that two
reference-counting systems coexist and that the in-repo `WeakPtr<T>` was a raw pointer spelled like
`std::weak_ptr`. Three directions were weighed on 2026-12-18: a rename, closing the specific gaps on
the intrusive side, and retiring one of the two systems. Retiring a system is not proposed, for the
reasons in section 5. Step 9.1 is done. The steps 9.2 to 9.8 were accepted on 2026-12-18; 9.2, 9.3,
9.4 and 9.7 landed on 2026-12-19 in 3cdb7a868, 9.6 in 82be8317d, and 9.8, option (a) of
`doc/development/save-load-desktop-findings.md`, in 4b615f835 and a second commit for #1436. The two
possible defects of 9.5 were fixed in 59a2e46c4 (#1437). Sections 9.6 to 9.8 worked out three points
of section 8; section 8 lists that of 9.8, item 15.4 of the migration plan, among the follow-ups that
are done, and the other two are gone from it.

### 9.1 Rename `WeakPtr<T>` to `ObserverPtr<T>` (done 2026-12-18)

The rename changed 128 lines in 58 files: 120 in the 57 files that name the type, among them
`RtcBase.h` (the forward declaration and its `pointer_traits`), `DmRtc.vcxproj` and its filters, and
`NatvisFile.natvis`, and 8 in the header itself, now `ptr/ObserverPtr.h`, whose title and class
comment were rewritten as well. It changes no behaviour and no layout. The 93 exported declaration
lines that mention `ObserverPtr`, `LispPtr`, `WeakStr` or `AssocPtr` get another mangled name, so the modules
must be built together, as they already are; the `DMS_*` functions of the C API and the Python binding
do not use these types. `MakeSharedFromWeakPtrInsideSync` keeps its name: it
upgrades a registry entry, which is a weak reference in the general sense, and does not take an
`ObserverPtr`. The aliases `LispPtr`, `WeakStr`, `AssocPtr` and `AssocListPtr` keep theirs (section 5).
Documents under `doc/archive/` and the release notes keep the old name, which is what they were
written about.

The Release build of `all22.sln` with the rename, on 2026-12-18 and together with uncommitted work
of other sessions, compiled and linked every module without errors, and the testcases battery on it
gave 661 cases with 0 bad. The Debug build and the two round-trip batteries had not yet run with the
rename when it was committed.

### 9.2 Debug checks of the intrusive count (done 2026-12-19, 3cdb7a868)

The three Debug checks that edd256437 relaxed on 2026-06-28 are restored. At that time a TreeItem was a
`SharedActor` and was managed by `std::shared_ptr` as well, so its intrusive count could be 0 while it
lived. The three checks are that `SharedPtr(p, existing_obj)` calls `IncRef` again instead of
`AdoptRef`, that `MG_DEBUG_REFCOUNT` is on in Debug, and that `~SharedBase` asserts again that no owner
is left. Since 3f17a26e5 no class derives from both systems, so the reason is gone. The change is in
`ptr/SharedPtr.h` and `ptr/SharedBase.cpp`, in Debug only. Since 59a2e46c4 `GetFuncDC()` takes its
reference with `no_zombies` and can no longer take over a `FuncDC` that is being destroyed (9.5); before
that, `MG_DEBUG_REFCOUNT` and the assert in `~SharedBase` would have shown that race in a Debug run, had
it occurred, and `IncRef` would not, because `GetFuncDC()` used the constructor for a new object. In the
Debug batteries the checks fired in one place: `~TRecordSet` in the ODBC storage
manager (`stg/dll/src/odbc/ODBCImp.cpp`) read its own count after the last release had stamped it as
released, and now asks `IsOwned()`, which recognises that stamp. With that change the testcases, XML
round-trip and DMS round-trip batteries pass in Debug. `doc/code-audit-2026-09-27.md` lists
`MG_DEBUG_REFCOUNT` as open in its section 4.1; this step closes that point.

### 9.3 The getter that `HistogramLayer` kept (the small fix, done 2026-12-19, 3cdb7a868)

`HistogramLayer::m_ValueGetter` held an `ObserverPtr<const AbstrThemeValueGetter>` that only the layer's
own `DoInvalidate` reset, while the Theme replaces the getter it owns (`m_ValueGetterPtr`) in
`Theme::DoInvalidate`, which any `GetValueGetter()` call can run. The gap was latent: every use of the
member is guarded by `m_BinsReady`, which is set and cleared together with it, and only the layer itself
asks its private Theme for a getter. The fix that was taken drops the member: `Draw` and `SelectBins`
ask the active Theme for its getter where they use it.

The general change that was weighed, `Theme::m_ValueGetterPtr` as a `std::shared_ptr` and a
`std::weak_ptr` in every layer and cache that keeps a getter, is larger than the 25 lines with
`ObserverPtr<const AbstrThemeValueGetter>` suggest, and is not taken up:

- `PenIndexCache`, `FontIndexCache` and `ResourceIndexCache` read their getters per element
  (`GetKeyIndex`, `GetWidth`), so each `DrawImpl` and `LabelDrawer` would lock them once per draw step,
  and an expired getter would have to rebuild the cache, whose keys are then stale, rather than read as
  "no getter". `m_CompatibleTheme` would become an index into the cache's own getters.
- `DataItemColumn::SetOrgColor` changes a `ConstVarGetter` through `m_ValueGetterPtr`, so the member
  stays non-const and only `GetValueGetter()` returns a pointer to const.
- `ArrayValueGetter::s_ArrayMap` shares class-index arrays between getters under a key of two raw item
  addresses, and erases an entry only when its last getter dies. A getter that outlives the Theme's
  replacement would hand its class indices to the new getter. Two live Themes with the same theme
  attribute and classification, as in two views of one attribute, can do that already; this is derived
  from the code and not reproduced, and reported as #1438.
- A getter that dies on another thread would touch that unsynchronised map, so its destructor would
  need a main-thread check.

The caches are safe in practice for the same reason as the histogram was: every use is inside `Draw`,
after the layer has checked its change timestamp.

### 9.4 Owning snapshots instead of raw borrows from `DcRef` (done 2026-12-19, 3cdb7a868; two points open)

At 20 places in `tic`, `clc` and `geo` the raw pointer that `GetOld()` or `GetCurrUlt()` takes from a
temporary (section 8) is replaced by an owning `GetCurr()` snapshot, where the arm can be weak (arm 3,
an old config item, and arm 4, a temporary). In `TreeItemDataUsage.cpp` that also removed a possible
null dereference. That adds no cost: `DcRef::get()` returns a `std::shared_ptr` by value in every arm, so
`GetOld()` already pays an atomic increment and decrement per call and `GetCurrUlt()` two, and holding
the snapshot is cheaper where a caller calls `GetOld()` several times or turns its result back into an
owner with `make_shared_tree(..., existing_obj{})`, as six lines do. No call site that was checked
on 2026-12-18 runs per tile or per element; they run once per operation. The 61 lines with
`resultHolder->` stay: 55 of them rest, according to the verification round of 2026-07-03
(`doc/archive/ptr-safety-review-2026-07-02.md`), on one of two fixed rules, an owning arm or an arm
that the operator sets again on every call from live arguments, and the other 6, in
`MetaFuncApply.cpp`, keep the DataController alive with a `LifetimeProtector`.

Two points are open:

- `GetItem(const ArgRef&)` in `MoreDataControllers.cpp` returns `fd->GetOld()` (line 72), a raw
  pointer to the result of an argument's DataController. The `ArgRef` owns that DataController, not
  its result, so the pointer stays valid only while another owner holds the result; whether every
  caller meets that has not been checked.
- `DcRef` does not synchronise its variant (`m_Holder`). A worker that reads it with `get()` while the
  meta thread sets or clears it (`Set`, or `Clear` on an invalidation) reads a variant that is being
  changed. An owning snapshot does not help there, because the copy that makes the snapshot is the
  read that races. This is derived from the code, not reproduced, and no failure has been reported.

### 9.5 Two possible defects, #1437 (fixed 2026-12-19, 59a2e46c4)

- `OperationContext::GetFuncDC()` made an owner of `m_FuncDC` under `cs_ThreadMessing` with the
  constructor for a new object, which calls `AdoptRef`. `~FuncDC` clears `m_FuncDC` under that lock,
  but only after `StopSupplInterest`, which runs without it, so in between the count of the `FuncDC`
  is already 0 while `m_FuncDC` still points at it. A thread that called `GetFuncDC()` in that window
  took over an object that was being destroyed, and released it a second time. `GetFuncDC()` now
  constructs with `no_zombies` (`DuplRef`), which gives an empty pointer when the count is 0, and
  `RefreshEstimateForAdmission` no longer asserts that it gets a `FuncDC`.
- `SelCaret::m_EntityIndexCollectorPtr` is half of the key under which `ViewPort::m_SelCaretMap`
  finds a caret. It was an `ObserverPtr`: when the address of a freed `IndexCollector` was reused, a
  new collector could find the caret made for the old one, which draws with the index array and the
  grid coordinates of the old collector, and so shows a selection computed for that collector. The
  caret now owns its collector (`SharedPtr<const IndexCollector>`), and `GridLayer::DoInvalidate`
  drops the caret before the layer drops its collector, so that an invalidated layer gets a new
  collector and not the old one back from `s_IndexCollectorMap`.

Neither defect was reproduced; the fix rests on reading the code.

### 9.6 Keep the kept units with the cache root (done 2026-12-19, 82be8317d, #1435)

A kind-2 holder owned the cache root but not the units that a UnitCreator made for it and that hang
in no tree, such as the values unit that the `cog_div` operator makes for the sub-items `RRC` and
`LRC` of a `canyon` result (`geo/dll/src/Canyon.cpp`; the testcases `canyon_segment_rel` and
`oper_canyon_equal_rc` read them). Only the list of kept units in the kind-1 `DcRef` of the
producing DataController owned them, a meta-thread `DoInvalidate` of that DataController cleared the
list, and `GetOwnedSnapshot()` returned nothing for kind 2. Of the two remedies, the one that the
work log of 2026-06-29 (`doc/archive/stdptr-migration-handoff.md`) named was taken: the list moved
to the cache root itself, as `TreeItem::m_KeptUnits`, a pointer to a vector that is allocated with
the first unit and released after the body of `~TreeItem` has released the sub-items.
`GetOwnedSnapshot()` returns the root for kind 2 as well, and `DcRef::NewResult` holds only the
root, which retired the plan to split it into four arms to avoid the vector allocation. The other
remedy, copying the producer's snapshot into the kind-2 arm, needed a link from a cache root to the
DataController that made it, which does not exist. The cost is one pointer per TreeItem. No new
ownership cycle comes with it: every unit that a root keeps was kept before by the DataController
that made the result, and every other owner of the root owns that DataController through its
arguments. A unit from the configuration can still be kept, as it could before; section 8 describes
that cycle (#1441). The failure itself was not reproduced; no testcase can invalidate the producer
while a sub-item holder is in use.

### 9.7 `UsingCache` and `AbstrStreamManager` (done 2026-12-19, 3cdb7a868)

`UsingCache` serves the name lookup of an item. It is owned by that item (`TreeItem::m_UsingCache`, a
`std::unique_ptr`), which destroys it in `~TreeItem` before its sub-items. The items it found stay
`std::weak_ptr`. Its `m_Context` becomes an `ObserverPtr<const TreeItem>` with the comment that its
owner destroys the cache before it dies; a `std::weak_ptr` would have expired in `~UsingCache` and
would cost a `lock()` per lookup. `m_Incoming`, a `std::vector<UsingCache*>`, stays raw with a
comment: `AddIncoming`, `DelIncoming` and `~UsingCache` keep it symmetric with the `m_Usings` of the
other caches, and `~TreeItem` destroys its cache first so that no dead cache is left in it (the
comment above `m_UsingCache.reset()` in `TreeItem.cpp`). `UpdateCache` starts its walk at
`m_Context` and owns only the referred items, which drops the `make_shared_tree(m_Context,
existing_obj{})` of the context and the `// TODO ownership` (one file, about eight lines).

`AbstrStreamManager` has no members. Like every storage manager it is owned by its item
(`TreeItem::m_StorageManager`), and during a call also by `StorageMetaInfo` and the storage handle.
The line with `// TODO ownership` holds the current range item as a `SharedTreeItem`, which is right:
`GetCurrRangeItem()` returns a `std::shared_ptr` and can return an empty one. The comment becomes a
plain one, and an `MG_CHECK(uti)` follows it, because in Release `dms_assert` is `CC_ASSUME`, so an
empty pointer on the next lines is undefined behaviour (two lines).

### 9.8 Retiring `GraphicObject::Sync` (item 15.4 of the migration plan, done 2026-12-19, 4b615f835, #1436)

`GraphicObject::Sync` and its 18 overrides did three things: in load mode they read the state of a
view from TreeItems under its view context, in save mode they wrote that state there, and in both
they bound the GraphicObject to its view context (`m_ViewContext`, set only in `GraphicObject::Sync`).
`Theme::Sync` and `ThemeSet::SyncThemes` did the same for themes.

The load branches read nothing that a user configuration provides once no configuration defines
views in TreeItems, which is option (a) of `doc/development/save-load-desktop-findings.md`: the Qt
GUI makes a new, empty view context under `/Desktops/Default` for every view it opens
(`MainWindow::createView`). It does not reach the palette editor that way: Default View on a
class-break attribute that cannot be shown on a map asked for `tvsClassificationEdit`, but
`SHV_DataView_Create` makes an `EditPaletteView` only when the view context is a data item, which the
context that `createView` makes is not, so such a request ended in the error "Cannot create view";
since #1440 it opens a table. The save branches ran, contrary to PLN-A15 of the code audit of
2026-09-27, which calls them unreachable: every `InsertEntry`, `InsertEntryAt` and `ReplaceEntryAt`
of a `GraphicContainer` went through `ConnectObject` to `Sync(..., SM_Save)`, and so did the
palette-editor views and some setters. What they wrote (visibility, sizes, the references to the
attributes of the themes, the columns of a table) only the load branches read back; a user saw it as
items in the TreeView and on the Configuration detail page.

The binding stays needed: `ViewPort` (its region of interest and world unit), `ItemSchemaView`, the
selections, the GroupBy of a table and the export find their items under `GetContext()`. On an empty
view context the load branches also created what a new view needs: the items ViewPort, Overview and
Contents and the world unit of a `ChartControl`. (The break column that `EditPaletteControl::Sync`
added in load mode was not reached from the Qt GUI, see above.)

4b615f835 replaced `Sync` by a bind step, `GraphicObject::BindContext`, which sets `m_ViewContext` and
creates the items that a new view needs; a `GraphicContainer` creates the view context item of each
entry that it inserts and binds the entry to it, and `DataView::SetContents` binds the contents. The load and save branches of
the 19 `Sync` functions and the two theme syncs went, with the helpers in `ShvSync.cpp` and
`ShvUtils.cpp`, the `ShvSyncMode` enum and the parameter that carried it, `SHV_DataView_StoreDesktopData`,
and `GraphicContainer::ConnectObject` and `SaveOrder`; the palette branch of `SHV_DataView_Create` adds
the break column itself. A second commit for #1436 removed `TreeItem::Reorder` with its export,
`double_linked_tree::Reorder`, which had no caller before either, and `GraphicGrid`, which only
`CreateFromContext` could create.
