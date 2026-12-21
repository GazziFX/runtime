# Both the runtime and the EventPipe bridge inspect Thread and MethodTable.
# Compile them with identical managed layouts, independent of the native ABI.
set(LLVM_RUNTIME_DEFINITIONS TARGET_LLVM FEATURE_LLVM_MANAGED_THREADS FEATURE_PORTABLE_HELPERS)
if(CLR_CMAKE_TARGET_ARCH_ARM OR CLR_CMAKE_TARGET_ARCH_ARM64 OR CLR_CMAKE_TARGET_ARCH_LOONGARCH64 OR CLR_CMAKE_TARGET_ARCH_RISCV64)
  list(APPEND LLVM_RUNTIME_DEFINITIONS FEATURE_LLVM_WEAK_ORDERING)
endif()
if(CLR_CMAKE_TARGET_ARCH_AMD64 OR CLR_CMAKE_TARGET_ARCH_ARM64 OR CLR_CMAKE_TARGET_ARCH_RISCV64 OR CLR_CMAKE_TARGET_ARCH_LOONGARCH64)
  list(APPEND LLVM_RUNTIME_DEFINITIONS TARGET_64BIT)
  # Mach-O x64 cannot subtract an external symbol across LLVM modules.
  # Must agree with TargetDetails.SupportsRelativePointers.
  if(NOT (CLR_CMAKE_TARGET_APPLE AND CLR_CMAKE_TARGET_ARCH_AMD64))
    list(APPEND LLVM_RUNTIME_DEFINITIONS FEATURE_LLVM_RELATIVE_POINTERS)
  endif()
else()
  # Inherit FEATURE_64BIT_ALIGNMENT from the parent for ARM, but not for x86.
  list(APPEND LLVM_RUNTIME_DEFINITIONS TARGET_32BIT)
endif()

remove_definitions(
  -DFEATURE_HIJACK
  -DFEATURE_SUSPEND_REDIRECTION
  -DFEATURE_SPECIAL_USER_MODE_APC
  -DUNIX_AMD64_ABI
  -DUNIX_X86_ABI
  -DUNIX_ARM_ABI)

include_directories(BEFORE ${NATIVEAOT_RUNTIME_DIR}/Llvm)

function(configure_llvm_runtime_target target)
  set_target_properties(${target} PROPERTIES IGNORE_DEFAULT_TARGET_ARCH TRUE)
  target_compile_definitions(${target} PRIVATE ${LLVM_RUNTIME_DEFINITIONS})
  if(FEATURE_PERFTRACING)
    add_dependencies(${target} aot_eventing_headers)
  endif()
  if(MSVC)
    # The FCall macros use "__VA_OPT__".
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:C,CXX>:/Zc:preprocessor>)
  endif()
endfunction()
