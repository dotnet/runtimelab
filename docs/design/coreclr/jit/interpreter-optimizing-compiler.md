# An optimizing compiler for the CoreCLR interpreter

Status: prototype, off by default. It builds on [dotnet/runtime#135775](https://github.com/dotnet/runtime/pull/135775) and
[dotnet/runtime#132139](https://github.com/dotnet/runtime/pull/132139).

Most of this document describes the prototype as it is, with two compilers. The next step of the experiment is a build in which
RyuJIT is the only compiler of the interpreter, see [Direction: one compiler](#direction-one-compiler).

## Overview

CoreCLR's interpreter (`src/coreclr/interpreter` and `vm/interpexec.cpp`) compiles IL to bytecode and runs it. Its compiler is
simple and fast: apart from a few peephole optimizations, one IL instruction becomes one bytecode instruction, and only a small
set of intrinsics is expanded. That is the right trade-off for code that runs a few times. On platforms that do not allow new
machine code at run time, however, the same bytecode is all that a hot method ever gets.

This document describes a second compiler for hot methods. It is RyuJIT with a new target, `TARGET_INTERP`, that generates
bytecode for the existing interpreter. Everything up to rationalized LIR is shared with the other targets, so the bytecode
benefits from inlining, devirtualization, constant propagation, common subexpression elimination, loop optimizations, range check
elimination, escape analysis and struct promotion. The output is data. No machine code is generated, and no memory has to become
executable.

### Goals

- Higher throughput of interpreted code that runs often, without a change in behavior.
- Little cost when it is not enabled, see [When the feature is off](#when-the-feature-is-off).
- One interpreter: one bytecode format, one execution loop, one frame layout, one model for GC and exception handling.
- Nothing to maintain twice. The optimizer has no IL importer and no optimizations of its own.

### Not goals

- Replacing the JIT where the JIT can be used.
- Supporting every method, as long as there are two compilers. Methods that need something rare keep the bytecode of the
  interpreter's own compiler. In the build with [one compiler](#direction-one-compiler), supporting every method is the goal.

## Components

| Part | Location | Role |
| --- | --- | --- |
| Interpreter compiler (tier 0) | `interpreter/compiler.cpp` | Existing. Compiles every method on its first call. Emits counters if tiering is on. |
| Optimizer (tier 1) | `jit/*interp.cpp`, `jit/targetinterp.h` | RyuJIT with `TARGET_INTERP`, built as `clrjit_universal_interp_<arch>`. |
| Execution loop | `vm/interpexec*` | Existing. Has additional opcodes for the optimizer, see [Execution](#execution). |
| Tiering | `vm/interptiering.cpp` | New. Decides which methods are compiled again. |

### Configuration

| Setting | Default | Meaning |
| --- | --- | --- |
| `DOTNET_InterpTieredCompilation` | 0 | 0: off. 1: compile hot methods again on a background thread. 2: compile them on the thread that runs them, for tests and for runtimes without threads. |
| `DOTNET_InterpTieringThreshold` | 1000 (`3E8`) | How hot a method has to be. A call counts 32, a loop iteration counts 1. |
| `DOTNET_InterpTieringExcludeAssemblies` | none | Simple names of assemblies, separated by semicolons or white space. Case does not matter. Their methods are not optimized. |
| `DOTNET_InterpOptimizerName` | `clrjit_universal_interp_<arch>` | File name of the optimizer. It is loaded from the directory of the runtime. |

As for all `DOTNET_` settings, numbers are hexadecimal.

The subset `clr` contains the optimizer if the runtime contains the interpreter, `clr.interpjit` builds only the optimizer. If it is
missing or cannot be loaded, or on an architecture other than x64 and arm64, a message is logged and the feature is off. Interpreted
methods run as they do without the setting.

A Release build for a platform with a JIT contains no interpreter by default, so it also needs `-clrinterpreter`. This builds
everything: `./build.sh clr+libs -c Release -clrinterpreter` (`build.cmd` on Windows). With `-rc Release` instead of `-c Release`, all
libraries except `System.Private.CoreLib` are Debug builds, and their methods are not optimized. Delete `artifacts` before adding the
switch to an existing Release build. Otherwise the trimmer removes a method that interpreted runtime async methods need from
`System.Private.CoreLib`.

`artifacts/bin/testhost/net12.0-<os>-Release-<arch>/dotnet app.dll` runs an application with this build. Set
`DOTNET_JitDisasmSummary=1` and `DOTNET_JitStdOutFile` to list the methods that were optimized, see [Testing](#testing).

The runtime and the optimizer must have the same configuration. A Checked optimizer in a Release runtime ends in a crash or an
endless loop without a message, because `InterpMethod` and the numbers of the opcodes differ.

### When the feature is off

The optimizer is not loaded, no counters are emitted and no thread is created. Some changes to the interpreter apply in any case:

- Loads and stores through a pointer with an address below 64 KB throw `NullReferenceException`, see [Null checks](#null-checks).
  Before, only address zero did, and other small addresses ended the process.
- Indirect calls and delegate calls remember the methods of the entry points that they have called.
- Calls between interpreted methods, and between interpreted and compiled methods, take fewer steps. Most virtual methods of boxed
  structs are called without the unboxing stub.
- The interpreter's own compiler is faster.
- On 64-bit platforms, the interpreter stack of a thread can grow to 8 MB, see [Frame](#frame).
- Each instruction has its own function on arm64 if the C++ compiler supports it, see [Execution](#execution).

On osx-arm64, these changes make most interpreted code faster. The main loop of an application took 2 to 14 % less time, with up to
4 MB more memory. Of the 17 micro benchmarks in `src/tests/JIT/interpreter/Benchmarks`, 15 took less time than before and two took
more: `Strings` 18 % and `Collections` 5 %.

The effect depends on the form of the loop. On windows-x64, where MSVC compiles a plain `switch`, the same 17 micro benchmarks took
1 % more time than before with MSVC 19.44 and 9 % less with MSVC 19.52 (geometric means, on virtual machines with an EPYC 9V74 and
an EPYC 9V45). On linux-x64, where clang 18 compiles a loop with computed goto, they took 6 % less time, and `FixedPoint` took 2 %
more (on a virtual machine with a Xeon).

## Two-step compilation

1. `UnsafeJitFunction` compiles an interpreted method with the interpreter's compiler. If
   `InterpreterTieringManager::IsEligible` agrees, it passes `CORJIT_FLAG_TIER0`, and the compiler emits `INTOP_TIER_COUNT` at the
   entry of the method and in its loops. This instruction decrements `InterpMethod::tierCounter`.
2. When the counter reaches zero, the execution loop calls `InterpreterTieringManager::OnMethodHot`, once per method. It appends
   the method to a list and makes sure that a background worker runs.
3. The worker calls `MethodDesc::JitCompileCode` with a `PrepareCodeConfig` for tier 1. This is the path that all compilations
   take: it acquires the lock of the method, raises the events for profilers, EventPipe and perf map, and ends in
   `UnsafeJitFunction`, now with `CORJIT_FLAG_TIER1`. `invokeCompileMethod` tries the optimizer first. If that returns
   `CORJIT_SKIPPED`, the interpreter's compiler produces bytecode without counters.
4. The new bytecode replaces the old one behind the existing entry point, see [Publishing](#publishing).

The counter is not atomic. Threads that run a method at the same time may lose decrements, which delays the second compilation a
little. An interlocked operation in every call would cost more.

`TieredCompilationManager` is not involved, and stays disabled when methods are interpreted. Its background worker cannot be shared
as it is, for these reasons:

- It does not exist in runtimes without `FEATURE_TIERED_COMPILATION`, which requires `FEATURE_DYNAMIC_CODE_COMPILED`. These are the
  runtimes that need the interpreter most.
- It works on native code versions. It activates a new version by changing the entry point of the method, for which it needs call
  counting stubs and entry points that can be backpatched. Here, the entry point and the code version stay the same.
- Its timer delays the second compilation until no new methods have been called for a while, so that it does not compete with
  startup. The first compilation of the interpreter is cheap, and its bytecode is slow, so waiting costs more here.

If tiering for interpreted methods becomes permanent, the two workers could share the thread and the queue.

### Methods that are not compiled again

- Dynamic methods and IL stubs. They are often short-lived, and their resolvers keep track of one block of code only.
- Code versions other than the default one, that is, methods that a profiler has rewritten (ReJIT).
- Methods of modules with Edit and Continue enabled, and methods with optimizations disabled.
- Methods of the assemblies that `DOTNET_InterpTieringExcludeAssemblies` lists, for example because the optimizer has a problem
  with one of them. They are not inlined into optimized methods either. What counts is the assembly that contains the IL: generic
  methods of other assemblies are optimized, even if they are instantiated over types of a listed one.
- All methods, if a profiler has disabled tiered compilation.
- Methods that become hot while a debugger is attached. Breakpoints are patched into the bytecode.

### Frames that already run

A frame keeps the bytecode that it was started with. Only calls that start after the replacement run the optimized version, so a
method that is called once and then loops for a long time stays in tier 0. See [Open points](#open-points).

## Publishing

There are two ways to the bytecode of a method: its entry point (an `InterpreterPrecode` or a portable entry point), and
`MethodDesc::m_interpreterCode`, which the execution loop uses for direct calls.

- The entry point never changes. Its pointer to the bytecode is replaced with a store-release, so that a thread that reads the new
  pointer also sees the contents of the new bytecode.
- `m_interpreterCode` is then replaced with a compare-exchange against the old bytecode.
- Between the two stores, some calls run the old bytecode and others the new one. Both are correct, and nothing requires that all
  threads switch at the same moment.
- `MethodDesc::JitCompileCode` serializes compilations of a method, so the second one normally starts after the first one has
  published its entry point. The lock is skipped when it would cause a deadlock between class constructors, so two threads can do
  the first compilation. The first entry point to be published wins, and the other thread then sets `m_interpreterCode` to the
  bytecode that this entry point has by now (`SetInterpreterCodeFromEntryPoint` in `prestub.cpp`).

## Memory and lifetime

Both versions of the bytecode, with their GC, exception and debug information, are allocated from the code heap of the method's
`LoaderAllocator` and are freed with it. The old version is not freed earlier, because frames may still run it. The tier-0 code of
the JIT is treated in the same way.

Waiting for the second compilation does not keep a collectible assembly alive. The list holds a short weak handle to the managed
object of the `LoaderAllocator`. The worker turns it into a strong reference while it compiles, and drops the method if the object
is gone. An unload can therefore finish later, by up to the time that the methods of the assembly in the list take to compile. On
Windows, the file of the assembly stays open that long. Tests that expect an assembly to be gone after a fixed number of
collections can fail for this reason with `interpmode1_tiering`.

The worker thread exits when it has had nothing to do for four seconds. If the thread cannot be created or if memory runs out,
the affected method keeps its bytecode, and the program does not notice.

## The optimizer

### Compilation phases

The phases up to rationalization are those of the other targets. Lowering, register allocation and the native emitter do not run.
Shared code that runs later, such as the last liveness pass and the flow graph update after it, must not rely on lowering. For
example, the operand of a switch can still have side effects.

`InterpCodeGen` in `codegeninterp.cpp` generates bytecode from LIR.

`TARGET_INTERP` has 64-bit little-endian target properties. All parameters are passed on the interpreter stack, in IL order.

### Inlining

Inlining is the most important optimization here. RyuJIT weighs the size of the callee against the size of the call, multiplied by
the expected benefit. For compiled code a call without arguments counts as 5.5 bytes. For the interpreter, a call costs about as
much as ten simple instructions, so 40 bytes are added (`DefaultPolicy::DetermineCallsiteNativeSizeEstimate`). The limits for the
IL size and the number of basic blocks of a callee are twice as high as for compiled code. Higher limits make the bytecode larger
and the compilation slower without further benefit.

None of this applies to a callee that has machine code, because the inlined copy is interpreted. The runtime reports these methods
to the optimizer with `CORINFO_FLG_COMPILED` (`MethodDesc::IsExpectedToRunMachineCode`). It knows the answer when interpreted code
has called the method before. Otherwise it looks for the method in the ReadyToRun images. Such code can still be rejected later,
for example because the processor lacks an instruction set. Then the callee is interpreted and only not inlined as often.

A callee with machine code is not inlined if it calls one of the [hardware-dependent members](#hardware-dependent-members). The
machine code contains the instructions of the hardware, but the inlined copy would call each of these members. Rotating a vector by
a quaternion took more than ten times as long with inlining.

Inlining also stops when the method has about 200 locals, instead of about 900. The memory that the largest compilation needs
often stays with the process, and a few methods needed five times as much as all others. The limit did not make a simulated
application slower. A very large method with hundreds of small calls can take two to three times as long as without it. That is
still only a quarter of the time with the interpreter's compiler.

### Frame

Every value has a slot in the interpreter frame:

```text
parameters | constants | locals | locals to zero | GC locals | GC temporaries | other temporaries | outgoing arguments
```

Slots have eight bytes, and structs take as many as they need. Fields of promoted structs have their own slots, or stay in the
parent if the promotion is dependent. Temporaries are assigned while code is generated, but the layout needs to know their number.
The code is therefore generated twice: the first pass counts, and the second pass uses the final offsets.

Locals share a slot if they are not live at the same time and are of the same kind for the GC (`InterpCodeGen::ComputeLiveRanges`).
Frames can still be larger than in tier 0, because they contain the locals of inlined methods. A recursion that fits into the
interpreter stack should not overflow it when the method becomes hot. On 64-bit platforms, a thread therefore reserves 8 MB instead
of 1 MB. On Windows, it commits 1 MB at first and more when a frame does not fit. Each interpreted call also takes 48 bytes of the
native stack, which can now be used up first. The interpreter checks both. These 48 bytes are only given back when
`InterpExecMethod` returns, so when they add up to 64 KB, the next call starts another one, except on wasm and arm32.

Inlining a method with large structs could still make a recursion overflow, even if the inlined method is never called. A method
therefore stays in tier 0 if its frame would be more than eight times as large as its own locals and evaluation stack, or larger
than 1 MB. Frames up to 2 KB are always allowed; about 4,000 nested calls of that size fit.
The estimate counts 8 bytes for each entry of the evaluation stack and no temporaries of the JIT. Methods that pass structs of more
than 2 KB by value, and large methods with more than about 1,000 temporaries, can therefore stay in tier 0 as well, even if their
frame is just as large there.

Memory for `localloc` comes from the allocator that the interpreter's compiler uses as well, and is freed when the method returns.
There is no GS cookie, as in tier 0. Return addresses are not stored in the interpreter frame, so an overflow cannot change them.

### Instruction selection

Dispatch is the main cost of an interpreter, so the number of executed instructions matters more than what each of them does. A
node is *contained* in its user when there is an opcode for the combination. Each block is analyzed for this before its code is
generated. The `INTOP_J_*` opcodes cover

- compare and branch, also with an immediate operand,
- arithmetic with an immediate operand, or with a field as the second operand, and common pairs of operations,
- loads and stores with an offset or a scaled index, and of array elements with a range check,
- the addition of a value to a field,
- the load of a field through another field,
- the increment, compare and branch at the end of counted loops,
- copies of neighbouring fields, blocks and structs, and calls whose result goes directly to a local.

A node is contained only if nothing between it and its user can change its value or observe that its side effects have moved.
Some pairs, such as the load of an operand from a field, are only visible while the code is generated. An instruction is then
combined with the previous one, unless a branch can go in between.

An opcode has to earn its place. Each group of opcodes was left out in turn, and the groups with little effect were removed again,
for example branches on a field, divisions by a constant, comparisons whose result is a value, conditional selection and the
address of an array element.

### Calls

The optimizer uses the call opcodes of the interpreter's compiler, and its conventions. Arguments are written to the outgoing
area, which becomes the parameter area of the callee. The runtime writes a result from the start of its slot, and at most up to its
size rounded up to a multiple of eight bytes. A struct result therefore goes directly to its destination only if it fills complete
slots, and through a temporary otherwise (`InterpCodeGen::FillsSlots`).

Native functions can write a struct result while they still read the memory that their arguments point to, for example in
`x = Native(&x)`. These results always go through a temporary (`InterpCodeGen::IsNativeStructCall`).

Structs that need more than eight bytes of alignment, such as `Vector128<T>`, start at a multiple of 16 bytes in the argument area
(`InterpClassifier::PlaceArg`). Delegate calls remove the first argument, so they need to know where the first of these structs is.

P/Invoke methods without marshalling are called with `INTOP_CALL_PINVOKE`, and all others through their IL stub. The two compilers
have to make the same choice, because the call stub of a method remembers its target.

### Null checks

RyuJIT folds field offsets into addresses, so an access through a null reference has a small address that is not always zero. The
load and store opcodes treat every address in the null area as a null reference. The limit is 64 KB (1 KB on wasm), as for access
violations in compiled code. RyuJIT emits explicit null checks for larger offsets.

### Hardware-dependent members

A result must not change when a method is optimized. Tier 0 calls members such as `Vector128.IsHardwareAccelerated`,
`double.MaxNative` and `Vector128.Sum`, whose precompiled versions use the instructions of the hardware. The optimizer calls them
too. It neither knows their value nor inlines their IL, which can have other results. Therefore it cannot remove the code for
hardware that does not support an instruction. Only the payload and the sign of a NaN can change.

### Memory model

A barrier follows volatile loads and precedes volatile stores. `Interlocked` methods use the existing opcodes.

### GC information

The information uses the existing encoder and decoder, with offsets relative to the frame.

- Locals and temporaries with references are *untracked*: they are zeroed on entry and reported for the whole method. References,
  byrefs and other values use different temporaries, so that a slot never changes its kind.
- Outgoing arguments are reported as pinned interior pointers during the call instruction, also while the runtime looks up the
  target, because the callee can report them as well.

An object can stay alive until the method that used it returns. That is allowed, and the JIT does the same without optimizations.
Inlining makes it more visible, because the references of the inlined method then belong to its caller. Some tests expect that an
object is collected earlier. They can fail if their methods are optimized, and pass with the default threshold.
Known so far:

- `JIT/Methodical/Arrays/misc/arrres_il_r`
- `GC/API/GC/Finalize`, `GC/API/GC/GetGenerationWR` and `GC/API/GC/KeepAliveNull`
- `GC/API/GCHandle/HandleCopy` and `GC/API/GCHandle/Weak`
- `GC/API/WeakReference/Finalize`
- `GC/Features/Finalizer/finalizeio/finalizeio` and `GC/Features/KeepAlive/keepaliveother/keepalivescope`
- `GC/Scenarios/DoublinkList/doublinknoleak`, `GC/Scenarios/Dynamo/dynamo`, `GC/Scenarios/FinalNStruct/nstructtun` and
  `GC/Scenarios/Samples/gc`
- `Interop/GCBridge/BridgeTest`

All except `arrres_il_r` pass without inlining (`DOTNET_JitNoInline=1` in checked builds).

The JIT already computes the lifetimes, and reporting them would also save zeroing the slots. The difficulty is that an interpreter
frame that waits for a callee has the same code offset as the instruction after the call. The destination of the call has no valid
value at the first time, and must be reported at the second. The stack walk would have to tell the two apart.

### Exceptions

Clauses are reported in bytecode offsets. As in tier 0, handlers run in the frame of their method and are not separate funclets.
Values that are live into handlers need no special treatment, because every value is in memory.

The optimizer leaves out branches to the next instruction, so a call can be the last instruction of a try region. While a call is in
progress, the IP of the frame is the return address, which is then outside the region. The runtime therefore has to attribute
exceptions from preparing the target to the call, as it does for exceptions from the called method.

A filter runs while the frames of the methods that the try region called are still there. It has its own frame of the same size at
the end of the stack. The temporaries of the filter are in that frame, and it accesses the locals through the address of the frame
of its method. Values are not contained there, because the instructions with local operands would use the wrong frame.

### Debugging and profiling

- IL offsets follow the rules of the native targets. Code of an inlined method belongs to the call. Stack traces show line numbers.
- Breakpoints and steps work as in the bytecode of tier 0. The debugger has to know the branches in order to step over them, see
  `InterpOpIsCondBranch` in `intops.h`.
- If a debugger attaches later, a method can have two versions, and frames from before the replacement still run the old one.
  `InterpMethod::pReplacedCode` leads to it, so that breakpoints are set in both versions, and addresses in the old one belong to
  the right debug information.
- Locations of variables are not reported.
- Crash reports tell for each interpreted method whether the initial or the optimized bytecode ran.
- Profilers and event listeners get the compilation events for every version of a method, as with the JIT.

## Execution

### One function per instruction

A compiler sees the execution loop as one function with hundreds of cases. It has to keep `ip`, the stack and the frame in the same
registers in all of them, and saves registers that only a few cases need. On arm64, if the C++ compiler supports the attributes
`preserve_none` and `musttail`, each instruction is a function instead, and ends with a jump to the function of the next one. The
state of the interpreter is in the argument registers. The next 16 bytes of bytecode are in registers too, so most operands need no
load. A function that makes a rare call, for example to throw an exception, jumps to another function for it and needs no frame of
its own.

The opcodes in published bytecode contain the distance of the function from the first one, so that a dispatch does not read a
table: `InterpEncodeOpcodes` adds it, and `InterpGetOpcode` removes it.

The source of the instructions is the same for both forms. Macros such as `INTOP_CASE` and `INTOP_NEXT` make it a case of the loop
or a function, see `interpexechandlers.h`. All other platforms use the loop, and so do Debug builds: without optimizations, the
functions are too large for the distances in the opcodes.

### Two instructions with one dispatch

`interpcombinations.def` lists pairs of instructions that often follow each other. Each of them has an opcode that runs both
instructions. If only the second instruction uses the result of the first one, it gets it in a register and the result is not
stored.

After the bytecode of a method is complete, the optimizer replaces the opcodes of such pairs (`InterpCodeGen::CombineInstructions`).
Nothing else changes: the operands stay where they are, and the second instruction keeps its opcode. This has several advantages:

- A branch can go to the second instruction.
- An exception has the address of the instruction that causes it, so the EH and debug information stay correct.
- The debugger can put the original opcodes back before it sets the first breakpoint in a method (`InterpSeparateInstructions`),
  while other threads run it.
- Any pair can be added to the list or removed from it without other changes.

A pair does not poll for a suspension between its instructions. If the second one is the branch of a loop, the poll comes first.

The pairs only exist where each instruction runs in a function of its own (`INTERP_USE_HANDLER_FUNCTIONS`). Otherwise, one function has
all handlers, and each of them ends with a jump to any other. With 800 more handlers, that function would take far too long to compile,
for example with clang 18.

Instructions that only access locals and memory are defined once, in `interpinstructionbodies.inl`. `interpexecinstructions.h` makes a
class of each of them, and their own handlers and those of the pairs are generated from these classes. The compiler checks that the
types of a result and of its use fit together.

MSVC takes far too long to inline hundreds of such classes in one function. It has no pairs, so the cases of the loop contain the code
of the instructions there, without the classes (`USE_INSTRUCTION_CLASSES`).

The pairs were chosen from the executed instructions of about 120 programs. The number of times that a pair is executed in one
program counts only up to a limit, so a pair has to be useful in several programs. Sequences of three or four instructions saved
more in the programs that they were chosen from, but less than pairs in all other programs.

## Fallback

The optimizer finds out whether it supports a method before it allocates memory for the result. It returns `CORJIT_SKIPPED` for

- runtime async methods,
- methods with explicit tail calls that the JIT accepts, because this target has no fast tail calls and the helpers identify the
  caller by its native return address, and methods with `jmp`,
- `varargs` methods and methods with `UnmanagedCallersOnlyAttribute`,
- LIR nodes without an implementation.

The caller then uses the interpreter's compiler. This keeps the optimizer simple: a gap costs performance, not correctness.

The JIT does not optimize methods over certain limits, for example 60,000 bytes of IL or 2,000 blocks. Here, methods up to five times
as large are optimized without the phases that need SSA and the ones for loops, whose time and memory grow faster than the method
(`Compiler::compUseLargeMethodPhases`). Even larger methods are compiled with minimal optimizations.

## Relation to the interpreter's compiler

There are three ways to combine the two compilers.

1. **Two libraries** (this prototype). It is the easiest to evaluate. The cost is a second library of about 1.9 MB on arm64 (0.8 MB
   with gzip, 0.6 MB with xz).
2. **One library, two importers.** The interpreter's compiler is linked with the optimizer. This removes duplicated infrastructure,
   such as the GC information encoder and the host interface, but not the second IL importer.
3. **One library, one importer.** RyuJIT with `TARGET_INTERP` and minimal optimizations also compiles the first version, and the
   existing compiler is removed.

The third way is the cleanest and could be the end state. It has two conditions: the optimizer has to support every method, and its
throughput without optimizations has to be close to that of the existing compiler. The tiering part does not depend on the choice,
because it only uses `ICorJitCompiler`.

Configurations where size matters most can leave out the optimizer. Nothing else depends on it. Its opcodes are always part of the
execution loop so far.

## Direction: one compiler

The experiment aims at the third way, to find out how good it can get. This needs a build that has nothing to fall back on. As
long as the existing compiler is there, gaps in the optimizer stay hidden, and the size, the startup time and the compile time
of the end state cannot be measured. Nothing is removed from the repository until there are results, see [Decision](#decision).

This section describes the plan. None of it is implemented yet.

### The feature flag

`FEATURE_JIT_AS_INTERP_BACKEND` is a build-time flag, and is off by default. If it is on, the code that is not needed is not
compiled. It is not enough to skip it at run time.

| Part | With the flag |
| --- | --- |
| `interpreter/*.cpp` (IL importer, code generation, GC information, intrinsics, `ICorJitCompiler` implementation) | Not compiled. There is no `clrinterpreter` library. |
| `interpreter/inc`, `interpreter/intops.h` | Kept. The JIT, the execution loop and the debugger share the bytecode format. |
| RyuJIT with `TARGET_INTERP` | The compiler of the interpreter. It is loaded, or linked statically, in place of `clrinterpreter`. |
| `vm/interpexec.cpp`, call stubs, code manager, stack walk, debugger support | Kept. Opcodes that only the existing compiler emits are left out. |
| Separate loading of an optimizer, fallback in `invokeCompileMethod` | Not compiled. |
| `vm/interptiering.cpp` | Kept. Both tiers come from the same compiler. |

Runtimes that link the interpreter statically then contain one compiler and one GC information encoder, so the optimizer no
longer needs [other names](#static-linking) for them. `FEATURE_INTERPRETER_DIRECT_CALLS` stays off until the JIT can use it.

### No fallback

`CORJIT_SKIPPED` is an error in this build. The runtime stops with the name of the method and the reason. A method that belongs
to the interpreter must not fall back to the native JIT either, because that would hide the gap on platforms that have one.

The reasons are the list of work. At the beginning, the runtime may not even start, so the first milestone is a program that
prints a line with `DOTNET_InterpMode=3`.

### What is missing

| Today compiled by the existing compiler | Direction |
| --- | --- |
| Methods without optimizations, for example for debugging or Edit and Continue | Compile them with minimal optimizations. Debuggers need the locations of variables. |
| Dynamic methods, IL stubs and methods that a profiler has rewritten | Compile them once, without tiering. Their resolvers then still have one block of code to keep track of. |
| Runtime async methods | Emit the suspension and resumption opcodes, and the table of suspension points in `InterpMethod`. |
| Methods with explicit tail calls or `jmp` | Use the tail call opcodes of the interpreter instead of the helpers of the JIT. |
| Methods with `UnmanagedCallersOnlyAttribute` | Follow the conventions of the existing compiler. |
| `varargs` methods | The existing compiler rejects calls to them as well. The behavior only has to be the same. |
| LIR nodes without an implementation | Implement them. |
| Intrinsics that are left to the existing compiler | Give each of them an opcode or a call. |
| 32-bit targets and wasm | Choose opcodes and immediates by the size of a pointer. Slots keep their eight bytes. |

### Tiers

1. **First version.** Minimal optimizations, with the counters that the existing compiler emits today. The compile time matters
   most here. Lowering, register allocation and the native emitter do not run, which helps. The code generator runs twice to
   find the size of the frame, and may need a cheaper way for this tier.
2. **Optimized version.** The same as today.
3. **On-stack replacement.** It moves long loops in methods that are called once to the optimized version. The JIT supports
   patchpoints for other targets, and both versions come from one compiler that knows both frame layouts.

Precompiled bytecode in ReadyToRun images could avoid the first compilation completely. It is a separate step, and only worth it
if startup is still slower after the others.

### Steps

1. Add the flag, and make the build work without the existing compiler.
2. Close the gaps until the build passes the same tests in `src/tests` as the existing compiler, with the same settings. Tests
   that depend on [earlier garbage collection](#gc-information) are listed separately.
3. Improve what the measurements show: the compile time of the first version, on-stack replacement, and the size of the library.
   Parts of the JIT that this target never uses should not be linked.
4. Measure again and decide.

A CI leg that builds with the flag shows the progress, and keeps gaps that are closed from opening again.

### Measurements

All of them compare three builds from the same commit: the existing compiler alone, two compilers, and one compiler. The native
JIT is a useful reference where it is available.

| What | How |
| --- | --- |
| Correctness | Pass rate of `src/tests` |
| Size | `coreclr` with static linking, trimmed, raw and compressed. Also the size of a whole application at the same speed, because faster interpreted code allows for less precompiled code. |
| Startup | Time to `Main` and to the first screen of an application, with and without ReadyToRun |
| Compile time | Time per byte of IL, with minimal and with full optimizations |
| Speed | The benchmarks in `src/tests/JIT/interpreter/Benchmarks` and applications, also the slowest single iteration |
| Memory | Peak and after startup |

### Decision

With these numbers, the advantages and disadvantages can be weighed. The options are

1. **One compiler.** The flag becomes the default and is then removed, together with the existing compiler. This fits if the
   optimizer supports every method, and if its size and startup time are acceptable on all platforms.
2. **Both compilers.** Each platform or configuration selects one, or uses both as in the prototype. Two IL importers have to be
   maintained in this case, so it needs a clear benefit that one compiler cannot offer.
3. **The existing compiler only.** The experiment ends, and the results that do not depend on RyuJIT move to the existing
   compiler, for example the additional opcodes.

The results can differ between platforms. On iOS, there is no other way to run code that was not compiled ahead of time. Wasm is
more sensitive to size, and may be able to tier up to compiled code instead.

## Static linking

Runtimes without `FEATURE_DYNAMIC_CODE_COMPILED` contain the interpreter's compiler instead of loading it. This applies to iOS,
tvOS, Mac Catalyst and wasm. On x64 and arm64, these runtimes can contain the optimizer as well, if they are built with
`/p:FeatureStaticInterpreterOptimizer=true` (`FEATURE_STATIC_INTERPRETER_OPTIMIZER` in CMake). It is off by default because of the
size. Without it, `DOTNET_InterpTieredCompilation` has no effect there.

- The two compilers and the runtime are linked together, but the optimizer is built for another target. Functions and classes that
  exist twice, such as `getJit` and the encoder of the GC information, have other names in the optimizer
  (`jit/static/CMakeLists.txt`).
- `FEATURE_INTERPRETER_DIRECT_CALLS` is off in these builds. It removes the virtual functions of `ICorJitInfo`, and the optimizer
  calls the runtime through them.
- The optimizer needs no executable memory, and no code is loaded or generated at run time.
- The library `coreclr` grows by 1.9 MB on arm64 (0.8 MB with gzip, 0.6 MB with xz).

This was tested on macOS arm64 with `FEATURE_DYNAMIC_CODE_COMPILED=0`, which is the configuration of iOS, also with
`DOTNET_ReadyToRun=0` in a process that could not get any executable memory.

## Testing

- `src/tests/JIT/interpreter/Optimizer` contains a test for each problem that was found so far. It runs in both modes. Some tests
  also check that methods are really optimized. They skip that if the build does not contain both the interpreter and the optimizer,
  and in the stress modes of the JIT.
- With `DOTNET_InterpMode=1`, `DOTNET_InterpTieredCompilation=2` and `DOTNET_InterpTieringThreshold=1`, every eligible method is
  compiled by the optimizer when it is first called, including those of the libraries. The test scenario `interpmode1_optimized`
  runs the existing tests with these settings. Methods that are built without optimization are not eligible, so tests that are built
  this way only test optimized library methods. The IL tests under `src/tests/JIT` are especially useful, because the optimizer has
  to handle IL that no C# compiler generates.
- `DOTNET_InterpTieredCompilation=1` tests the replacement of bytecode while methods run, and methods that are called by both kinds
  of bytecode. The test scenario is `interpmode1_tiering`.
- Checked builds validate the IR after each phase, as for other targets. `DOTNET_JitDump` works and ends with the bytecode.
  In these builds, `DOTNET_JitDisasm` prints the bytecode of a method, and the dump of a method that was skipped contains the reason.
  `DOTNET_JitDisasmSummary` lists the methods that the optimizer has compiled. It works in release builds too.
- The optimizer generates code without optimization for methods that are more than five times as large as the limits of the JIT
  (`LARGE_METHOD_LIMIT_FACTOR`), and in the second attempt after an internal error. `DOTNET_JITMinOptsName=*` tests this for all
  methods in checked builds. `DOTNET_JITMinOpts=1` does not, because the runtime then uses only tier 0.

## Open points

These apply to the prototype. [What is missing](#what-is-missing) lists what a build with one compiler needs in addition.

- **On-stack replacement.** The mechanism of the JIT fits: the optimized version can use the same frame base, find the locals of
  tier 0 at their old offsets and place its own slots behind them. `INTOP_TIER_COUNT` in loops would be the patchpoint.
- **Profile data.** Tier 0 could collect block counts and class profiles for the optimizer.
- **32-bit targets.** The code generator assumes that a pointer fills a slot.
- **Dynamic methods.** Freeing two versions needs a change in their resolvers.
- **Variable locations** for debuggers.
