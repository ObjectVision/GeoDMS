# Recursion and the stack

*Status (2026-12-21): a policy for deep recursion, with the next steps at the end. Steps 1 and 2 are
done (PLN-A02 on OVSRV10, eb91d4ba2): two settings for the hand-off, its counters in GeoDmsRun, the
testcase line `// STACK-HANDOFF:`, the hand-off in `Actor::IncInterestCount` and the guard of the
parser. Step 4 is done for releasing interest and for ending an operation context: both empty their
garbage through a worklist per thread (`dispose_garbage`, see "Where a loop is used"). Steps 3 and 5
were measured on the regression machine on 2026-12-20: the chain now overflows in the data phase,
and the time grows quadratically in reading the configuration and in `OperationContext::Join`. The
data phase got its hand-off in `FuncDC::CallCalcResult` the same day, and destroying the data
controllers of a chain became a loop; the two quadratic costs are not addressed. On 2026-12-21 the
1,500 or so hand-offs of the chain of 2,000 steps were traced to that data phase (see step 1).*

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
the size of the setting `HandoffThreadStackSizeMB`, 64 MB by default.

## The rule

A nested recursion gets a hand-off. A nested recursion passes through other functions, virtual
calls, locks or other items before it calls itself again, as updating the meta info of a supplier
and taking interest in it do. It stays recursive, and where it recurses it asks how much stack is
left (`StackHandoffDue`, which measures with `RemainingStackSpace()`). When no more than the setting
`StackHandoffThresholdKB` (default 320 KB) is left, it hands the rest of the call to a new thread with
a stack of the setting `HandoffThreadStackSizeMB` (default 64 MB), through `RunMetaWorkOnNewThread`
in `rtc/dll/src/act/MainThread.cpp`, and waits for that thread. A hand-off is safer than rewriting the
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
| `Actor::IncInterestCount` (`rtc/dll/src/act/Actor.cpp`), around `StartInterest()` | taking interest, 1,440 bytes a step (see "Measured" below) | in place |
| `FuncDC::CallCalcResult` (`rtc/dll/src/tic/MoreDataControllers.cpp`), at its start | calculating a chain: `CallCalcResult` → `DataController::CalcResultWithValuesUnits` → `FuncDC::GetArgs` → `FuncDC::CallCalcResultImpl` → `CallCalcResult` of the supplier, 992 bytes a step (see "Measured: step 3") | in place |

The parser has a guard instead of a hand-off; see "The parser" below.

`CallCalcResult` gets its own place because the calculation of a chain passes none of the other
three while the meta info is current: it calls `UpdateMetaInfo` at every step, but that returns at
once for an item whose meta info is current, and the work it would hand off is only its own, not
the rest of the calculation. Moving the check in `UpdateMetaInfo` before that return would start a
thread with nothing to do and leave the recursion on the same stack. `CallCalcResult` hands off only
on the meta thread. It carries the request of its thread along (`KeptDataRequestState` in
`rtc/dll/src/tic/DataController.h`): the depth of `KeptDataRequestScope` and the kept data released
so far go to the new thread and come back, so that the outermost `CallCalcResult` of the request
still lets that data go (#1364), and not the first one on the new thread. The other thread-local
state that a calculation reads is context for error messages (`TreeItemDualRefContextHandle`),
which on the new thread starts empty; the state of `SuspendTrigger` is global and follows the
meta-thread role.

## The settings and the counters

The two settings are RegDWord settings (`RegDWordEnum` in `rtc/dll/src/utl/Registry.h`), read once
and cached (`GetStackHandoffThreshold`, `GetHandoffThreadStackSize` in `rtc/dll/src/utl/Environment.cpp`),
since the check runs at every `UpdateMetaInfo`. The environment variable `GEODMS_settings_<name>`
overrides the registry for these two, so that a runner can set them for one process. It is read
outside `RTC_GetRegDWord`, whose lock ranks above the token registry that formatting the name of the
variable may take. The threshold is at least 128 KB and the stack size between 1 and 4095 MB; a
threshold that would leave a hand-off thread less than 256 KB is lowered to leave that much, since
otherwise every new thread would hand off again at once. A value outside its bounds is clamped, with a
warning. When the operating system refuses a thread, `RunOnNewThreadWithStack` throws an error
instead of ending the process: `UpdateMetaInfo` and `IncInterestCount` fail the item with it, and
`SuspendibleUpdate` passes it on to its caller. No testcase reaches that path. `RaiseMainThreadStackLimit` keeps raising the main thread on Linux to the fixed
`META_THREAD_STACK_SIZE`, 64 MB: it runs first in `main()`, before any setting can be read, and is the
counterpart of the fixed `/STACK` of the Windows executables.

`UpdateMetaInfo` hands off only for an item whose meta info is not current. Before, it handed off at
every call made with little stack left, also when the call had nothing to do, and a chain of 2,000
steps at a threshold of 63.5 MB started 1,591 threads in `UpdateMetaInfo`.

At the end of a run GeoDmsRun reports to its /L log and to stdout, per place of the check, the number
of hand-offs and the lowest remaining stack measured there, in four lines of the form
`Stack hand-offs in UpdateMetaInfo: 0, lowest remaining stack: 26154 KB`, for `UpdateMetaInfo`,
`SuspendibleUpdate`, `IncInterestCount` and `CallCalcResult` (`ReportStackHandoffStatistics`). A place that was never
reached says `lowest remaining stack: not measured`.

A testcase with a line `// STACK-HANDOFF: <threshold in KB> <stack size in MB>` runs with those two
settings (AGENTS.md); `testcases/stack_handoff_chain_2000.dms` uses `65024 64`, so that a thread hands
off once it has used about 0.5 MB, and so does `testcases/stack_handoff_calc_chain_5000.dms`, whose
chain hands off in `CallCalcResult` as well.

## Where a loop is used

| Place | Kind | State |
|---|---|---|
| `ListObj::~ListObj` (`rtc/dll/src/sym/LispRef.cpp`) | disposal of Lisp lists | loop over a stack of detached nodes |
| `AbstrCalculator::SubstituteArgs` | tail recursion | loop, 2b6524aa2 |
| `AssocList_RepApplyTopEnvList` and `ApplyTopEnv` (`rtc/dll/src/sym/LispEval.cpp`) | tail recursion, the rewrite chain | loop, b07b954a2 and 43c4bbd40 |
| `Assoc::ApplyOnce` and `Assoc::ApplyMany` (`rtc/dll/src/sym/Assoc.h`) | simple recursion | worklist, 127d0415d |
| `XmlParser::ReadEncl` (`rtc/dll/src/xml/XmlParser.cpp`) | simple recursion | explicit stack, b55d2bb50 |
| `TreeItem_VisitConstVisibleSubTree` (`rtc/dll/src/tic/TreeItem.cpp`) | simple recursion | explicit stack, 1350254c1 |
| releasing interest: `~InterestPtr` → `DecInterestCount` → `StopInterest` → destruction of the `garbage_can` with the supplier interest list → `~InterestPtr` of the supplier | disposal | worklist per thread: `InterestPtr::dec_interest` passes the can to `dispose_garbage` (`rtc/dll/src/act/ActorSupport.cpp`) |
| ending the supplier contexts of a context that ends: `OnEnd` → its release bin → the node of `m_Suppliers` that owns a supplier context → `~OperationContext` → `OnEnd` of the supplier | disposal | the same worklist: `OnEnd`, `CancelIfNoInterestOrForced`, `HandleFail` and `ProcessReleasedContexts` empty their release bin through `dispose_garbage` |
| `OperationContext::OnEnd` ending the waiters of a context that failed | disposal | loop, 5e176ed47 (#1418): `disconnect_supplier` queues such a waiter in `s_ReleasedContexts` under `cs_ThreadMessing`, and `ProcessReleasedContexts` ends the queued waiters in a loop once that lock is released |
| destroying the data controllers of a chain: `~FuncDC` → its list of arguments (`DcRefListElem`) → the last owner of the `FuncDC` of the step before → `~FuncDC` | disposal | worklist per thread: `ReleaseArgs` (`rtc/dll/src/tic/MoreDataControllers.cpp`) |

Releasing interest and ending a context each leave a `garbage_can` whose objects, when destroyed,
release interest in the next item or end the next context, and so leave the next can from inside the
destructor of an object in the can before. `dispose_garbage` empties a can on the calling thread.
Called while that thread is emptying a can through it already, it puts the can on a worklist of the
thread and returns, and the outermost call empties the worklist in a loop, the can added last first.
When the worklist cannot grow, the can is emptied in place, nested as before. A can that
`DecInterestCount` returns is merged into the can of its caller or passed to `dispose_garbage`.

A chain of contexts ends that way when it is scheduled but unfinished and its consumer goes, as when
an argument of the consumer fails in the data phase or a calculation is cancelled: the release bin of
a context holds the node of `m_Suppliers` with its supplier context, and when that is the last owner,
`~OperationContext` calls `OnEnd` of the supplier. A calculation that succeeds releases its interest
from the bottom up, each step when its data is ready, and nests nothing. The scheduler pass that
follows the end of a context (`StartOperationContextsAfterEnd`) goes through `after_disposal`: it runs
once the worklist is empty, so after the garbage of every context that ended in the same disposal, as
it ran after the garbage of the one context before.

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

The probe also takes superlinear time: 9.8 s for a chain of 10,000 steps, 158 s for 30,000; step 5
found why (see "Measured: step 3").

## Measured: releasing interest

The same chain, at 200 and 400 steps, ran on 2026-12-18 in GeoDmsRun under cdb with `/S1 /S2 /S3`,
which switch the three levels of multithreading on (`RTC_ParseRegStatusFlag`), in the build with step 4 and in a Release build made earlier that day, before step 4
and before the commits for version 21.0.0, which change no code of releasing interest or of ending a
context. cdb
recorded how far the stack of the main thread went below the outermost destructor of a supplier
interest list (`~SupplInterestListPtr`, releasing interest), below the outermost
`OperationContext::OnEnd` (ending a context) and below the outermost destructor of a `FuncDC`, so
the stack that the rest of the run uses does not count. A call counts as the outermost one until it
returns, or until the return address it left on the stack has been overwritten: cdb does not always
see such a call return, and without that check a call that had returned long before made later,
unrelated calls look deeply nested. Three requests:

- the IntegrityCheck on the last step, which calculates the chain;
- the last step itself, which takes interest in the chain and releases it without calculating, as
  `testcases/stack_release_chain.dms` does;
- a consumer of the last step that fails in the data phase, so that the chain of scheduled contexts
  ends without being calculated, as in `testcases/stack_release_cancel_neg.dms`.

The table gives bytes of stack below the outermost call. The `OnEnd` nesting with a failing consumer
before step 4 differs from run to run, by up to 5 percent, and for it the table gives the median of
three runs.

| Request | Below the outermost | Before, 200 steps | Before, 400 steps | After, 200 steps | After, 400 steps |
|---|---|---|---|---|---|
| IntegrityCheck | `~SupplInterestListPtr` | 1,168 | 1,168 | 1,168 | 1,168 |
| last step only | `~SupplInterestListPtr` | 39,360 | 77,760 | 1,152 | 1,152 |
| failing consumer | `~SupplInterestListPtr` | 1,168 | 1,168 | 1,168 | 1,168 |
| failing consumer | `OnEnd` | 41,952 | 86,640 | 0 | 0 |
| failing consumer | `~FuncDC` | 22,576 | 44,976 | 22,576 | 44,976 |

Before step 4, releasing interest took 192 bytes a step and ending a chain of contexts 223 bytes a
step; with step 4 neither grows with the length of the chain. At 223 bytes a step, about 300,000
steps fit in 64 MB (derived), so before step 4 these paths overflowed long after taking interest did.

Step 4 does not cover the destruction of the data controllers of a chain. It nests 112 bytes a step
with each of the three requests after step 4, and as much before step 4 with a failing consumer, the
one request measured on both builds: `~FuncDC` destroys its list of arguments
(`DcRefListElem`), which holds the last owner of the `FuncDC` of the step before. In the stack that
cdb captured, that happened at the end of the run, when the configuration was destroyed. In the
Python module, where `python.exe` gives its main thread a stack of 3,000,000 bytes, a chain of
30,000 steps overflowed there after its result was out. Since then the outermost `~FuncDC` on a
thread collects the arguments in a list and releases them one at a time, and a `~FuncDC` that such a
release runs adds its arguments to that list (`ReleaseArgs` in `MoreDataControllers.cpp`), so this
destruction no longer grows with the chain either.

## Measured: step 3

On 2026-12-20 the probe ran on the regression machine on main 54c6626e0, with steps 1, 2 and 4 and
before the hand-off in `CallCalcResult`, in GeoDmsRun with the stack of the build (64 MB) and with a
copy of it whose stack `editbin` set to 8 MB, and in the Python module. The times are of the
regression machine and are not compared with those above.

| Host and stack | Longest chain that passed | Shortest chain that overflowed |
|---|---|---|
| GeoDmsRun, 64 MB | 30,000, the longest tried | none |
| GeoDmsRun, 8 MB | 7,000 | 10,000 |
| the Python module, 3 MB | 3,000 | 5,000 |

All five dumps, two of GeoDmsRun at 8 MB and three of the Python module, overflow on the main thread
in the cycle `FuncDC::CallCalcResult` → `DataController::CalcResultWithValuesUnits` →
`FuncDC::GetArgs` → `FuncDC::CallCalcResultImpl` → `FuncDC::CallCalcResult`, whose four frames take
992 bytes a step; the cycle stood 8,434 times on the stack at 8 MB and 3,014 times in the Python
module. At the top `CallCalcResult` called `UpdateMetaInfo` for an item whose meta info was not
current, which tried to hand off and overflowed in `CreateThread`, with about 16 KB left in the dump
where that was measured. From the lowest remaining stack in the counters at 64 MB, without hand-offs,
a step of the chain takes 5,792 bytes in `UpdateMetaInfo`, 1,744 bytes in `IncInterestCount` and
1,072 bytes in `SuspendibleUpdate`.

Per level of nesting in the Python module, a pair of parentheses and a call cost as much as on
2026-12-18; a nested container costs about 17 percent more while the configuration is read and about
44 percent more while it is calculated, for a reason not looked into.

Step 5 sampled the stacks with cdb during runs at 64 MB. Nearly always one thread was busy, the main
thread. The run of 30,000 steps took 35.8 s against 4.4 s for 10,000, eight times as long for three
times the steps, in two phases that both grow about quadratically:

- reading the configuration, about 13 s against 0.9 s: `TreeItem::GetSubTreeItemByID`
  (`rtc/dll/src/tic/TreeItemPath.cpp`) looks a name up by walking the sub-items of its container one
  by one, and all parameters of the probe are in one container;
- calculating, 21.7 s against 2.5 s for the update of the IntegrityCheck: the samples fall in the
  wait loop of `OperationContext::Join` (`rtc/dll/src/tic/OperationContext.cpp`), which walks from the
  context through `m_Suppliers.begin()` to the first context without suppliers, up to N contexts in
  this chain, and starts over each time a task finishes. That the walk is made about N times is read
  from the code; how often the loop goes round was not counted.

## The parser

The configuration and expression grammars (Spirit Classic, `stx/dll/src/ConfigParse.cpp` and
`stx/dll/src/ExprParse.h`) recurse once per nested container, pair of parentheses or nested call.
On 2026-12-18 that was measured in the Python module with a Release build of that day, from the
stack that the main thread had committed after reading a configuration with a small nesting and one
with a large nesting:

| Nested | Reading the configuration, per level | Parsing the calculation rule again to calculate it, per level |
|---|---|---|
| a container | about 370 bytes | a calculation rule has no containers |
| a pair of parentheses | about 2.1 KB | about 3.7 KB |
| a call | about 2.8 KB | about 4.8 KB |

A pair of parentheses passes through twelve rules: `expression`, the ten levels of precedence from
`exprL0` to `compound_element`, and `element`. The length of a configuration costs no stack:
30,000 parameters side by side did not grow it. In the 4,025 `.dms` files at hand (the testcases,
the regression suite and a set of models), parentheses nest at most 10 deep and braces at most 8.

Derived from those figures, a parse that starts on an empty stack has room for more than 500 levels
of calls in the Python module and for more than 13,000 at 64 MB. A calculation rule is parsed when
it is needed (`ExprCalculator::GetLispExprOrg`), during the update of the meta info and possibly
deep in a chain. There the parse may start with just over the 320 KB at which the update hands off,
which leaves room for roughly 70 levels of calls or 90 pairs of parentheses, derived as well.

The parser gets no hand-off. All parsing runs under one recursive mutex for the process
(`GetSpiritGrammarMutex` in `stx/dll/src/SpiritTools.h`), and an `#include` or the lifting of a
function literal (`ConfigProd::ParseNestedDeclaration`) starts a nested parse that takes the mutex
again. A thread that handed off in the middle of a parse would hold the mutex while it waits, and a
nested parse on the new thread would wait for that mutex forever. The parser has a guard instead,
`stack_guard_p` in `stx/dll/src/SpiritTools.h`, at the start of `element` in the expression grammar,
which every pair of parentheses, argument list, unary operator and container literal passes, and of
`itemBlock` in the configuration grammar. When no more than `STACK_GUARD_PARSER_REMAINING` (64 KB) is
left, it fails the parse with "nesting too deep", so that a nesting too deep for the stack gives a
parse error instead of a stack overflow. 64 KB lies well below the hand-off threshold, so that a
calculation rule parsed with just over 320 KB left still has 256 KB for nesting: some 50 nested calls
at the 4.8 KB a level that a call takes when it is calculated, or some 90 to 120 levels while it is only
read (2.1 to 2.8 KB a level; measured with the Python module on 2026-12-18). It also leaves
enough to throw and report the error; on Windows the handlers of an exception run on top of the
deepest frame. `testcases/parse_nesting_too_deep_neg.dms` reaches the guard with 40,000 pairs of
parentheses.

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
   Done on 2026-12-18; see "The settings and the counters". The cases are
   `stack_handoff_chain_2000.dms`, `stack_fold_large_domain.dms` (a fold over 5,000 elements),
   `calc_rule_self_cycle_neg.dms`, `calc_rule_two_item_cycle_neg.dms` and
   `stack_handoff_chain_cycle_neg.dms`. In the Release build of that day the chain of 2,000 steps
   handed off about 1,500 times in `UpdateMetaInfo` (1,468, 1,491 and 1,493 in three runs; 1,593 on
   Linux), 12 or 13 times in `IncInterestCount` and 4 times in `SuspendibleUpdate`. The descent of
   the meta info needs about 22 of them: at 5,792 bytes a step about 90 steps fit in the 0.5 MB that a
   thread may use (the chain with a cycle hands off 22 times before the cycle is found on Windows, 86
   times on Linux). The rest came from the data phase, which had no hand-off yet. At 992 bytes a step
   it reached the threshold after about 529 steps, and from there every step called `UpdateMetaInfo`
   for an item whose meta info was not current yet, with too little stack left, which handed that
   call off. That accounts for the order of the count, and for a lowest remaining stack about
   1,100 KB past the threshold. Since the hand-off in `FuncDC::CallCalcResult` the chain hands off
   69 to 113 times in `UpdateMetaInfo` in the Release build, a number that varies from run to run.
   About 21 of them are the descent. The others come from a thread that has handed off the descent:
   when that returns, the thread finishes its own step and calls `UpdateMetaInfo` for the result
   items of the arguments (`FuncDC::GetArgs`) and for the units that `AbstrDataItem::CheckResultItem`
   compares, items not current yet, and each such call starts a thread of its own. That costs threads
   but is not wrong, and at the default threshold no case of the battery hands off at all. In `stack_chain_7000.dms` at the
   defaults, the lowest remaining stack in `UpdateMetaInfo` was 26,154 KB of 65,536, about 5.6 KB a
   step, and in `IncInterestCount` 53,825 KB, about 1.7 KB a step.
2. A hand-off in `Actor::IncInterestCount` around `StartInterest()`, with the scope guard for
   `SetMetaThreadID` of `TreeItem::UpdateMetaInfo`; the `catch` of `DmsException` with
   `DoFailCaller` stays around it. The thread that hands off keeps its own per-item lock and
   `UpdateLock`, and the new thread takes only the locks of the suppliers. A circular dependency back
   to a waiting item through `IncInterestCount` does not deadlock: `UpdateLock` finds the
   `AF_ChangingInterest` flag on that item and throws ("check for recursive dependencies") before its
   per-item lock is taken, and that flag belongs to the item, not to the thread. In the same step the
   parser gets its guard (see "The parser"), with a testcase that nests deep enough to reach it.
   Done on 2026-12-18. No configuration was found that reaches a cycle through `IncInterestCount`:
   a cycle through calculation rules or through `ExplicitSuppliers` is found earlier, by
   `UpdateMetaInfoImpl2` ("Invalid Recursion in UpdateMetaInfo detected"), before any interest is
   taken. `stack_handoff_chain_cycle_neg.dms` shows that such a cycle is reported across 22 hand-offs (86 on Linux)
   and does not wait for itself; the reasoning above about `AF_ChangingInterest` is not tested.
3. Measure again with the probe, in GeoDmsRun with an 8 MB stack and in the Python module, and read
   the new dump with cdb: which path overflows first now, and at how many steps. For a chain of
   30,000 steps not to overflow at 8 MB, every other path would have to stay under 280 bytes a step,
   so it will most likely still overflow, in the data phase. How deeply a
   configuration can nest its containers and parentheses was measured for the parser on 2026-12-18;
   step 3 measures it again on the new build.
   Done on 2026-12-20 on the regression machine; see "Measured: step 3". The chain overflows in the
   data phase, in `FuncDC::CallCalcResult`, which got a hand-off the same day. The same data phase
   explains the 1,500 or so hand-offs in `UpdateMetaInfo` in the chain of 2,000 steps (see step 1).
4. Done for releasing interest and for ending a context: both empty their garbage through the
   worklist of `dispose_garbage` (see "Where a loop is used" and "Measured: releasing interest"). The
   other paths that step 3 finds get a hand-off or a loop by the rule above: a hand-off where a path
   is a nested recursion, as in the data phase, and a loop where a path disposes of objects, as the
   destruction of the data controllers of a chain does. That destruction got its loop on 2026-12-20
   (`ReleaseArgs`, see "Where a loop is used").
5. A profile of the probe, to see why the time per step grows with the length of the chain.
   Done on 2026-12-20; see "Measured: step 3". The two quadratic costs, the lookup of a name among
   the sub-items of a container and the walk in `OperationContext::Join`, are not addressed.

The 64 MB reserve of the executables stays, and so does the default of 64 MB for a hand-off thread:
the data phase keeps its recursion, and the hand-offs rely on that size.
