# Incremental LLVM compilation

ILC groups reachable methods into bitcode modules. Clang can reuse the object
for a module whose bytes and compiler arguments are unchanged. ILC still
scans and compiles the program when its managed inputs change.

The default `IlcLlvmModulePartition=type` keeps a type and its nested types
together. This limits the number of files affected by changes to source
locations in builds with debug information.

For release builds with large types, try `-p:IlcLlvmModulePartition=method`.
The compiler hashes each method's mangled name, so unrelated methods on the
same type can compile in parallel. This can reduce the time spent recompiling
a large module after a small edit. It can also increase the number of changed
modules after a broad refactor and change inlining, code size and layout.
The corresponding ILC switch is `--codegenopt:LlvmModulePartition=method`.

`IlcMaxLlvmModuleCount` controls the number of buckets for either scheme.
Changing the scheme or bucket count invalidates existing assignments. Compare
clean builds and repeated one-method edits separately with
`dotnet publish -c Release -clp:PerformanceSummary`. Inspect the elapsed
times for `IlcCompile`, `CompileWasmObjects` and `LinkNativeLlvm`.

[The partition smoke test](../../../../tests/nativeaot/SmokeTests/HelloWasm/LlvmModulePartition.py)
replays an ILC response file with both partition schemes and different levels of parallelism.

## Win64 native frame code size

Optimized builds with `LlvmNativeFrames=true` use compact code generation by
default unless `OptimizationPreference=Speed`. Compare the same project with
`-p:LlvmCompactNativeCode=false` to isolate the effect on the linked `.text`
section. Use matching copies of the build targets and `ilc-statepoints`.

The compiler keeps allocation in runtime helpers but preserves typed write
barriers until the statepoint pass can share them. It combines eligible
GC homes with native frames and skips unused frame storage. Small fixed
frames share leaf initialization routines. The JIT requests size optimization
and uses the trap check inside the GC poll helper. This trades more calls
for less code at each site. Use the speed preference for call-heavy workloads.

For direct invocation, pass `--Os --codegenopt:JitLlvmCompact=20D` to ILC and
`--auto-frames --native-frames --compact-native-code` to `ilc-statepoints`.
Use `-Oz` for Clang. In the split pipeline, run `--compact-copies 128 input.bc output.bc` on
the lowered ABI before optimization and put `--compact-native-code`
immediately after `--native-final` in the last step.

### Opt-in Win64 register roots

Build the workstation NativeFrames runtime with standard object headers,
Clang on PATH and CMake option `-DCLR_LLVM_REGISTER_ROOTS=ON`. Build
`Runtime.Llvm.NativeFrames` and `eventpipe-enabled.Llvm.NativeFrames`
together and use them in the private v4 runtime pack. Rebuild the statepoint
driver and use the matching targets. Add `-p:LlvmRegisterRoots=true` to
the existing win-x64 NativeFrames publish command. The direct driver flag
is `--register-roots`, after `--native-frames` and any `--compact-native-code`.
The switch is off by default. Keep it off for Server GC.

Scalar GC roots can use Win64 nonvolatile GPRs. The LGCR encoding tags
these locations so the walk can update the actual restore slots after
compaction. P/Invoke and QCall transitions force stack locations. Vector
roots stay on the stack. The allocation and poll fast paths have no spills.
The slow paths capture all eight nonvolatile GPRs. In compact builds, bit 31
of the packed native layout's word count identifies fixed frames that only
need the unwind token. The active call chain and the Win64 unwind information
supply the other three fields. Reverse and variable frames keep their full
headers. A forced reference to `RhpLlvmRegisterRootsV2` prevents linking
these objects against a stack-only runtime. The register-aware runtime
also accepts LGC1 stack maps and full headers.

Measure the final linked image and the application's critical paths before
enabling this configuration. Include GC suspension, exception handling,
native callbacks and allocation-heavy workloads in that comparison.

### CompactFastFullLTO (Win64, workstation GC)

For this profile use matching NativeFrames build targets, compiler and
runtime, plus LLVM 23. The profile supplies IlcLlvmLto=full,
LlvmFullLtoScript, LlvmFullLtoPython, LlvmFullLtoToolPath and LlvmFullLtoTool.
The script consumes the complete ILC module list before MSBuild filters
unchanged inputs. Lower ABI v4 on each method module, compact plain copies,
compile with -Oz -flto=full, and run LLVM Full LTO over the method modules.
The optimized IR can be partitioned for parallel code generation. Use
--native-final --compact-native-code --register-roots --defer-frame-tokens
--trim-dead-gc-arguments for those partitions. Compile data and debug modules
in their original order outside LTO. Pack the resulting objects and verify
the final linked image as in other NativeFrames builds. No linker LTO or
ICF may run after the statepoints have been assigned.

The optional deferred-token layout (bits 31 and 30 of the word count)
retains one address per activation. A zero-root forwarding frame can use
its immutable token from the ordered .llvmpf table. The exception walker
materializes the token in the current thread. EventPipe reads the table
without writing to a sampled stack. The linker guard and post-link audit
require the corresponding runtime, ordered entries and one-word layouts.
Dead argument pruning retains GC calls, KeepAlive and all live projections.

The compact Full LTO profile also passes `--compact-dispatch` after
`--trim-dead-gc-arguments`. Before statepoint rewriting, eligible dense
switches share identical case bodies. Only integer constants and static
native addresses are indexed. GC references, TLS, exceptional blocks,
non-matching callees and differing argument contracts are excluded.
The default edge stays outside the table lookup.
