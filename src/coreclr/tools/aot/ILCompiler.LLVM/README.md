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
