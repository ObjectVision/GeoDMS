# Recursion and the stack

*Status (2026-12-18): rewritten as a policy for deep recursion, with the next steps at the end. Of
step 1 only the testcase `testcases/stack_chain_7000.dms` exists; steps 2 to 5 have not started.*

GeoDMS recurses as deep as a configuration nests. An iterated calculation, in which step i refers to
step i-1, nests as deep as it has steps, and it does so in several places: in substituting the
calculation rules, in updating the meta info, in taking and releasing interest, and in the data
phase. A stack overflow ends the process. This document says how a recursion is kept from running
off the end of the stack, where that is done, and what remains to be done.

## The stack that GeoDMS gets

| Host | Stack of the main thread |
|---|---|
| GeoDmsRun and GeoDmsGuiQt on Windows | a reserve of 64 MB: `/STACK:67108864,1048576` in `DmsDef.props` and in the CMakeLists of `run/exe` and `qtgui/exe` |
| GeoDmsRun and GeoDmsGuiQt on Linux | 64 MB: `main()` raises the soft `RLIMIT_STACK` with `RaiseMainThreadStackLimit`, where the hard limit allows |
| the Python module on Windows | 3,000,000 bytes, the reserve of python.exe |

On Windows every other thread gets the size in the header of the executable, so in the Python module
a worker thread has 3 MB as well; on Linux glibc gives it the `RLIMIT_STACK` of the process start,
8 MB by default. A thread started by a hand-off, described below, is the exception: it always gets
`META_THREAD_STACK_SIZE`, 64 MB (`rtc/dll/src/utl/Environment.h`);
step 1 makes that size a setting with 64 MB as its default.

## The rule

A nested recursion gets a hand-off. A nested recursion passes through other functions, virtual
calls, locks or other items before it calls itself again, as updating the meta info of a supplier
and taking interest in it do. It stays recursive, and where it recurses it asks how much stack is
left (`RemainingStackSpace()`). When no more than `META_THREAD_HANDOFF_REMAINING_STACK` (320 KB) is
left, it hands the rest of the call to a new thread with a stack of `META_THREAD_STACK_SIZE`, through
`RunOnNewThreadWithStack`, and waits for that thread. A hand-off is safer than rewriting the
recursion, because nothing on the recursion path changes. The waiting thread keeps its frames and
its locks. An exception that leaves the work is rethrown on the waiting thread and unwinds its frames
as it would without a hand-off, so that, for instance, the interest already taken in earlier
suppliers is released as before. A run that stays within its stack never starts such a thread. The
work on the new thread cannot use the thread-local state of the waiting thread; the hand-off makes
the new thread the meta thread and gives that role back to the waiting thread afterwards
(`SetMetaThreadID`, with a scope guard for when the work throws).

A simple recursion, a tail recursion and a recursion that disposes of objects may instead become a
loop over a worklist on the heap, where they can get deep. Disposal covers destructors, releasing
interest and the destruction of a `garbage_can`. A hand-off does not suit disposal: a destructor is
noexcept, and starting a thread can fail. Disposal also needs no result from the nested call, so the
outermost call can collect what the nested calls would dispose of and dispose of it in a loop.
`ListObj::~ListObj` in `rtc/dll/src/sym/LispRef.cpp` disposes of nested Lisp lists that way.

A nested recursion is not rewritten as an iterative driver. Such a rewrite has to carry the
exception and rollback semantics by hand, and the post-order drivers that did so in May 2026 also
changed when work ran: they starved the worker pool, a full.py regression experiment (t060) ran 60
times slower, and they were reverted on 2026-05-22 (the release notes of 20.0.4;
`doc/development/schedule-with-lookahead.md`). An iterative driver for the substitution is therefore
not planned. The substitution chain passes through `TreeItem::UpdateMetaInfo` at every step, and so
through the hand-off there.

## Where RunOnNewThreadWithStack is called

| Place | The recursion it covers | State |
|---|---|---|
| `TreeItem::UpdateMetaInfo` (`rtc/dll/src/tic/TreeItemMetaInfo.cpp`) | updating the meta info, including the substitution chain `SubstituteExpr_impl` → `slSupplierExprImpl` → `UpdateMetaInfo` of the supplier, about 5.4 KB a step in the Release build of 2026-11-26 | in place |
| `TreeItem::SuspendibleUpdate` (same file) | updating an item | in place |
| `Actor::IncInterestCount` (`rtc/dll/src/act/Actor.cpp`), around `StartInterest()` | taking interest, 1,440 bytes a step (see "Measured" below) | step 2 |
| the data phase: `OperationContext_scheduleThis`, `FuncDC::MakeResult`, `FuncDC::CallCalcResultImpl`, the runDirect join through `JoinSupplOrSuspendTrigger` | only where step 3 finds an overflow | step 4 |
| the Spirit V1 grammars of the configuration and expression parser (`stx/dll/src/ConfigParse.cpp`, `stx/dll/src/ExprParse.h`), which recurse once per nested container or parenthesis, about ten frames a level | only if step 3 finds an overflow | step 4 |

## Where a loop is used

| Place | Kind | State |
|---|---|---|
| `ListObj::~ListObj` (`rtc/dll/src/sym/LispRef.cpp`) | disposal of Lisp lists | loop over a stack of detached nodes |
| `AbstrCalculator::SubstituteArgs` | tail recursion | loop, 2b6524aa2 |
| `AssocList_RepApplyTopEnvList` and `ApplyTopEnv` (`rtc/dll/src/sym/LispEval.cpp`) | tail recursion, the rewrite chain | loop, b07b954a2 and 43c4bbd40 |
| `Assoc::ApplyOnce` and `Assoc::ApplyMany` (`rtc/dll/src/sym/Assoc.h`) | simple recursion | worklist, 127d0415d |
| `XmlParser::ReadEncl` (`rtc/dll/src/xml/XmlParser.cpp`) | simple recursion | explicit stack, b55d2bb50 |
| `TreeItem_VisitConstVisibleSubTree` (`rtc/dll/src/tic/TreeItem.cpp`) | simple recursion | explicit stack, 1350254c1 |
| releasing interest: `~InterestPtr` → `DecInterestCount` → `StopInterest` → destruction of the `garbage_can` with the supplier interest list → `DecInterestCount` of the supplier | disposal | step 4, if step 3 finds it |
| `OperationContext::OnEnd` → `disconnect_waiters` → destruction of a `garbage_can` with `OnEnd` lambdas → `OnEnd` of the waiter | disposal | not planned; if a measurement shows the need, a queue per thread that the outermost `OnEnd` drains |

These stay recursive, because their depth is that of a rule template or a Lisp pattern, a few
levels: `AssocList_RepApplyTopEnv` and `Match` (`rtc/dll/src/sym/LispEval.cpp`), and `GetExpr` and
`GetExprList` of the Lisp parser (`rtc/dll/src/sym/Parser.cpp`).

## Measured: taking interest overflows first

The probe is a chain of N parameters, `p<i> := p<i-1> + 1.0`, with an IntegrityCheck on the last
one. On 2026-12-18 it ran in a copy of GeoDmsRun whose stack was set to 8 MB with `editbin /STACK`,
and in the Python module. All four crash dumps, read with cdb, overflow on the main thread in the
same cycle of calls, one round per step of the chain:

```
Actor::IncInterestCount                   [act/Actor.cpp]  on the 0 -> 1 transition only
  AbstrDataItem::StartInterest            [tic/AbstrDataItem.cpp]
    TreeItem::StartInterest               [tic/TreeItem.cpp]
      Actor::StartSupplInterest           [act/Actor.cpp]
        Actor::GetSupplInterest           visits the suppliers
          TreeItem::VisitSuppliers, AbstrCalculator::VisitSuppliers
            push_front -> InterestPtr ctor -> Actor::IncInterestCount of the supplier
```

One round takes 1,440 bytes of stack in the Release build of 2026-11-26.

| Probe | Stack reserve | Chain length | Steps on the stack at the overflow | Expected at 1,440 bytes a step |
|---|---|---|---|---|
| GeoDmsRun | 8 MB | 7,000 | 5,813 | 5,825 |
| GeoDmsRun | 8 MB | 30,000 | 5,811 | 5,825 |
| Python | 3,000,000 bytes | 3,000 | 2,078 | 2,083 |
| Python | 3,000,000 bytes | 5,000 | 2,077 | 2,083 |

The difference of 5 to 14 steps is the stack in use below and above the cycle. In 64 MB about
46,600 steps fit; that is derived, not measured, and a chain of 30,000 steps passes there.
`TreeItem::StartInterest` calls `UpdateMetaInfo`, but `UpdateMetaInfo` returns before the interest in
the suppliers is taken, so its hand-off does not cover this cycle.

The probe also takes superlinear time: 9.8 s for a chain of 10,000 steps, 158 s for 30,000. Why is
not known yet.

## Next steps

1. Testcases, counters and two settings, with no change in behaviour at the defaults.
   `testcases/stack_chain_7000.dms` already holds a chain of 7,000 steps with an IntegrityCheck on
   the last one. Step 1 adds a fold over a large domain and negatives for a circular dependency in a
   calculation rule (the battery has only `indirect_cycle_neg.dms`, for an indirect expression).
   GeoDmsRun will log at the end of a run the number of hand-offs and the lowest remaining stack. The
   hand-off threshold (default 320 KB) and the stack size of a hand-off thread (default 64 MB) become
   settings in the table of `RegDWordEnum` (`rtc/dll/src/utl/Registry.h`), each with an environment
   variable that overrides it, so that a runner can set them for one case without touching the
   registry. A testcase sets them through a new kind of line that `run_testcases.ps1` and
   `run_testcases.sh` read, like `// RESTRICTED-MODE:`, so that a chain of 2,000 steps hands off
   every few hundred steps. Without such a line no battery case reaches a hand-off at 64 MB: that
   takes about 46,600 steps, and 30,000 steps already take 158 s against a limit of 300 s.
2. A hand-off in `Actor::IncInterestCount` around `StartInterest()`, with the scope guard for
   `SetMetaThreadID` of `TreeItem::UpdateMetaInfo`; the `catch` of `DmsException` with
   `DoFailCaller` stays around it. The thread that hands off keeps its own per-item lock and
   `UpdateLock`, and the new thread takes only the locks of the suppliers. A circular dependency back
   to a waiting item through `IncInterestCount` does not deadlock: `UpdateLock` finds the
   `AF_ChangingInterest` flag on that item and throws ("check for recursive dependencies") before its
   per-item lock is taken, and that flag belongs to the item, not to the thread.
3. Measure again with the probe, in GeoDmsRun with an 8 MB stack and in the Python module, and read
   the new dump with cdb: which path overflows first now, and at how many steps. For a chain of
   30,000 steps not to overflow at 8 MB, every other path would have to stay under 280 bytes a step,
   so it will most likely still overflow, in the data phase or in releasing interest. Measure in the
   Python module also how deeply a configuration can nest its containers and parentheses.
4. The paths that step 3 finds, by the rule above: a hand-off where it is a nested recursion, as in
   the data phase and the parser, and a loop where it disposes of objects, as in releasing interest,
   where `DecInterestCount` would put the released lists on a worklist that the outermost call
   drains.
5. A profile of the probe, to see why the time per step grows with the length of the chain.

The 64 MB reserve of the executables stays, and so does the default of 64 MB for a hand-off thread:
the data phase keeps its recursion, and the hand-offs rely on that size.
