project(LlvmRuntime)

# The runtime for non-WASM targets whose managed code is compiled by the LLVM backend ("TARGET_LLVM").
# A shadow stack tracks managed frames and GC references for both native and emulated
# exception handling. The managed frame layout depends only on pointer size.

# Only the thunk allocator and its signature-independent entry stubs use the platform ABI.
# Configure them before replacing the native architecture definitions with the LLVM model.
# TODO-LLVM: no delegate thunks, a writable GS cookie and position dependent images, since the embedded platforms cannot
#   map executable or protect pages; remove once ILC pregenerates delegate thunks. See issue #431.
# NAOT-LLVM: the embedded platforms cannot map executable data pages, so they have no thunks (see portable.cpp).
if(NOT CLR_CMAKE_TARGET_EMBEDDED)
  add_subdirectory(Thunks)
endif()
include(definitions.cmake)
add_subdirectory(datadescriptor)

# The JIT polls for suspension at loop back edges, so threads (including the regular
# finalizer thread) can cooperate with the GC without a hijack mechanism.
set(LLVM_RUNTIME_SOURCES ${COMMON_RUNTIME_SOURCES})
# The LLVM target supplies its own code manager and uses the platform thunk object.
list(FILTER LLVM_RUNTIME_SOURCES EXCLUDE REGEX "/(CoffNativeCodeManager|ThunksMapping)[.]cpp$")
if(CLR_CMAKE_TARGET_EMBEDDED)
  list(APPEND LLVM_RUNTIME_SOURCES ${NATIVEAOT_RUNTIME_DIR}/embedded/HardwareExceptions.cpp
    ${NATIVEAOT_RUNTIME_DIR}/embedded/IdleCollection.cpp)
else()
  if(CLR_CMAKE_TARGET_UNIX)
    list(APPEND LLVM_RUNTIME_SOURCES ${NATIVEAOT_RUNTIME_DIR}/unix/cgroupcpu.cpp)
  endif()
  list(APPEND LLVM_RUNTIME_SOURCES
    HardwareExceptions.cpp
    $<TARGET_OBJECTS:Runtime.Llvm.Thunks>
    $<FILTER:$<TARGET_OBJECTS:Runtime.AsmHelpers>,INCLUDE,InteropThunksHelpers|ThunkPoolThunks>
  )
endif()
if(CLR_CMAKE_TARGET_WIN32 AND CLR_CMAKE_TARGET_ARCH_I386)
  list(APPEND LLVM_RUNTIME_SOURCES AtomicLibcalls.cpp MsvcX86Math.cpp)
endif()
list(APPEND LLVM_RUNTIME_SOURCES
  ${NATIVEAOT_RUNTIME_DIR}/AsmOffsetsVerify.cpp
  ${LLVM_SHARED_SOURCES}
)

# The server variant includes the workstation GC for single-processor hosts,
# just like the full runtime in Full/CMakeLists.txt.
add_library(Runtime.Llvm.GC.Workstation OBJECT ${GC_WKS_SVR_SOURCES})
add_library(Runtime.Llvm.GC.Server OBJECT ${GC_WKS_SVR_SOURCES})
target_compile_definitions(Runtime.Llvm.GC.Server PRIVATE FEATURE_SVR_GC SERVER_GC)
set_target_properties(Runtime.Llvm.GC.Workstation Runtime.Llvm.GC.Server PROPERTIES UNITY_BUILD ON UNITY_BUILD_BATCH_SIZE 0)
if(MSVC)
  set_target_properties(Runtime.Llvm.GC.Workstation Runtime.Llvm.GC.Server PROPERTIES MSVC_DEBUG_INFORMATION_FORMAT Embedded)
endif()

add_library(Runtime.Llvm STATIC ${LLVM_RUNTIME_SOURCES} $<TARGET_OBJECTS:Runtime.Llvm.GC.Workstation>)
add_library(Runtime.Llvm.ServerGC STATIC ${LLVM_RUNTIME_SOURCES}
  $<TARGET_OBJECTS:Runtime.Llvm.GC.Workstation>
  $<TARGET_OBJECTS:Runtime.Llvm.GC.Server>)
target_compile_definitions(Runtime.Llvm.ServerGC PRIVATE FEATURE_SVR_GC)
target_link_libraries(Runtime.Llvm.ServerGC PRIVATE llvm_gc_svr_descriptor)
add_library(EmulatedExceptionHandling STATIC ${NATIVEAOT_RUNTIME_DIR}/Llvm/ExceptionHandling/ExceptionHandling.Emulated.cpp)
add_library(NativeExceptionHandling STATIC NativeExceptionHandling.cpp)
if(CLR_CMAKE_TARGET_WIN32 AND CLR_CMAKE_TARGET_ARCH_AMD64)
  # Capturing and restoring the nonvolatile registers for the direct unwind to a landing pad.
  target_sources(NativeExceptionHandling PRIVATE amd64/NativeExceptionHandling.asm)
  add_library(NativeExceptionHandling.NativeFrames STATIC EXCLUDE_FROM_ALL NativeExceptionHandling.cpp amd64/NativeExceptionHandling.asm)
  configure_llvm_runtime_target(NativeExceptionHandling.NativeFrames)
  target_compile_definitions(NativeExceptionHandling.NativeFrames PRIVATE LLVM_NATIVE_FRAMES)
endif()
if(CLR_CMAKE_TARGET_UNIX)
  target_compile_options(NativeExceptionHandling PRIVATE -fexceptions)
  # FailedAllocation throws from managed code through the native allocation helper.
  # Emit unwind info for that frame even when the rest of the runtime omits it.
  set_property(SOURCE ${NATIVEAOT_RUNTIME_DIR}/Llvm/AllocFast.cpp APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
endif()
add_library(standalonegc-disabled.Llvm STATIC ${STANDALONEGC_DISABLED_SOURCES})

foreach(LLVM_RUNTIME_TARGET Runtime.Llvm.GC.Workstation Runtime.Llvm.GC.Server EmulatedExceptionHandling NativeExceptionHandling standalonegc-disabled.Llvm)
  configure_llvm_runtime_target(${LLVM_RUNTIME_TARGET})
endforeach()

# Baseline LLVM targets can lower llvm.roundeven to a C23 libm call.
if(CLR_CMAKE_TARGET_UNIX)
  check_library_exists(m roundeven "" HAVE_ROUNDEVEN)
  check_library_exists(m roundevenf "" HAVE_ROUNDEVENF)
endif()
set(LLVM_FRAME_TARGETS)
if(CLR_CMAKE_TARGET_WIN32 AND CLR_CMAKE_TARGET_ARCH_AMD64)
  # Never replace the shipping runtime or silently change its FCALL contract.
  add_library(Runtime.Llvm.NativeFrames STATIC EXCLUDE_FROM_ALL ${LLVM_RUNTIME_SOURCES}
    $<TARGET_OBJECTS:Runtime.Llvm.GC.Workstation>)
  add_library(Runtime.Llvm.NativeFrames.ServerGC STATIC EXCLUDE_FROM_ALL ${LLVM_RUNTIME_SOURCES}
    $<TARGET_OBJECTS:Runtime.Llvm.GC.Workstation> $<TARGET_OBJECTS:Runtime.Llvm.GC.Server>)
  target_compile_definitions(Runtime.Llvm.NativeFrames.ServerGC PRIVATE FEATURE_SVR_GC)
  target_link_libraries(Runtime.Llvm.NativeFrames.ServerGC PRIVATE llvm_gc_svr_descriptor)
  option(CLR_LLVM_REGISTER_ROOTS "Build Win64 workstation NativeFrames with register GC roots" OFF)
  if(CLR_LLVM_REGISTER_ROOTS)
    find_program(LLVM_REGISTER_CLANG NAMES clang.exe clang REQUIRED)
    set(register_entries "${CMAKE_CURRENT_BINARY_DIR}/RegisterRoots.obj")
    add_custom_command(OUTPUT "${register_entries}"
      COMMAND "${LLVM_REGISTER_CLANG}" --target=x86_64-pc-windows-msvc -c
              "${CMAKE_CURRENT_SOURCE_DIR}/amd64/RegisterRoots.s" -o "${register_entries}"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/amd64/RegisterRoots.s" VERBATIM)
    set_source_files_properties("${register_entries}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    target_sources(Runtime.Llvm.NativeFrames PRIVATE "${register_entries}")
    target_compile_definitions(Runtime.Llvm.NativeFrames PRIVATE LLVM_REGISTER_ROOTS)
  endif()
  set(LLVM_FRAME_TARGETS Runtime.Llvm.NativeFrames Runtime.Llvm.NativeFrames.ServerGC)
  foreach(t ${LLVM_FRAME_TARGETS})
    target_compile_definitions(${t} PRIVATE LLVM_NATIVE_FRAMES)
  endforeach()
endif()
foreach(LLVM_RUNTIME_TARGET Runtime.Llvm Runtime.Llvm.ServerGC ${LLVM_FRAME_TARGETS})
  configure_llvm_runtime_target(${LLVM_RUNTIME_TARGET})
  target_link_libraries(${LLVM_RUNTIME_TARGET} PRIVATE aotminipal llvm_cdac_contract_descriptor llvm_gc_wks_descriptor)
  if(NOT HAVE_ROUNDEVEN OR NOT HAVE_ROUNDEVENF)
    target_sources(${LLVM_RUNTIME_TARGET} PRIVATE RoundEven.cpp)
  endif()
  if(NOT HAVE_ROUNDEVEN)
    target_compile_definitions(${LLVM_RUNTIME_TARGET} PRIVATE NEED_ROUNDEVEN)
  endif()
  if(NOT HAVE_ROUNDEVENF)
    target_compile_definitions(${LLVM_RUNTIME_TARGET} PRIVATE NEED_ROUNDEVENF)
  endif()
endforeach()

# Get the current list of definitions
get_compile_definitions(DEFINITIONS)
foreach(LLVM_RUNTIME_DEFINITION ${LLVM_RUNTIME_DEFINITIONS})
  list(APPEND DEFINITIONS -D${LLVM_RUNTIME_DEFINITION})
endforeach()
list(FILTER DEFINITIONS EXCLUDE REGEX "TARGET_(AMD64|ARM64|ARM|X86|RISCV64|LOONGARCH64)$")

set(ASM_OFFSETS_CSPP ${NATIVEAOT_RUNTIME_DIR}/../Runtime.Base/src/AsmOffsets.cspp)
if(WIN32)
  set(COMPILER_LANGUAGE "")
  set(PREPROCESSOR_FLAGS -EP -nologo)
else()
  set(COMPILER_LANGUAGE -x c++)
  set(PREPROCESSOR_FLAGS -E -P -C)
endif()

add_custom_command(
  # The AsmOffsets.cs is consumed later by the managed build
  TARGET Runtime.Llvm
  POST_BUILD
  COMMAND ${CMAKE_CXX_COMPILER} ${COMPILER_LANGUAGE} ${DEFINITIONS} ${PREPROCESSOR_FLAGS}
          -I"${NATIVEAOT_RUNTIME_DIR}/Llvm" "${ASM_OFFSETS_CSPP}" >"${CMAKE_CURRENT_BINARY_DIR}/AsmOffsets.cs"
)

# NAOT-LLVM: Optimize the DS runtime across translation units, retaining a
# native archive for devkitARM's GNU linker and its Calico linker script.
if(CLR_CMAKE_TARGET_NDS AND NAOT_NDS_LTO)
  find_program(NDS_LLD ld.lld HINTS "$ENV{LLVM_BIN}" REQUIRED)
  target_compile_options(Runtime.Llvm PRIVATE -flto)
  add_custom_command(TARGET Runtime.Llvm POST_BUILD
    COMMAND ${NDS_LLD} -r --lto-O3 --whole-archive $<TARGET_FILE:Runtime.Llvm> -o nds-runtime.o
    COMMAND ${CMAKE_AR} rcs nds-runtime.a nds-runtime.o
    COMMAND ${CMAKE_COMMAND} -E rename nds-runtime.a $<TARGET_FILE:Runtime.Llvm>
    VERBATIM)
endif()

install_static_library(Runtime.Llvm aotsdk nativeaot)
install_static_library(Runtime.Llvm.ServerGC aotsdk nativeaot)
install_static_library(EmulatedExceptionHandling aotsdk nativeaot)
install_static_library(NativeExceptionHandling aotsdk nativeaot)
install_static_library(standalonegc-disabled.Llvm aotsdk nativeaot)
if(CLR_CMAKE_TARGET_EMBEDDED)
  # The full runtime, which installs it elsewhere, is not built for the embedded platforms.
  install_static_library(aotminipal aotsdk nativeaot)
endif()

# The bootstrapper of LLVM targets does not register the OS module with a native code manager.
add_library(bootstrapper.Llvm OBJECT ${NATIVEAOT_RUNTIME_DIR}/../Bootstrap/main.cpp)
target_compile_definitions(bootstrapper.Llvm PRIVATE TARGET_LLVM)
install_bootstrapper_object(bootstrapper.Llvm aotsdk)

add_library(bootstrapperdll.Llvm OBJECT ${NATIVEAOT_RUNTIME_DIR}/../Bootstrap/main.cpp)
target_compile_definitions(bootstrapperdll.Llvm PRIVATE TARGET_LLVM NATIVEAOT_DLL)
install_bootstrapper_object(bootstrapperdll.Llvm aotsdk)

# NAOT-LLVM: Use the same code size options for the GC, startup objects and
# libraries linked into a cartridge. Managed methods have their own options.
if(CLR_CMAKE_TARGET_NDS)
  foreach(target Runtime.Llvm Runtime.Llvm.GC.Workstation Runtime.Llvm.ServerGC Runtime.Llvm.GC.Server
                 System.Native aotminipal EmulatedExceptionHandling NativeExceptionHandling
                 standalonegc-disabled.Llvm bootstrapper.Llvm bootstrapperdll.Llvm)
    if(NAOT_NDS_RUNTIME_OZ)
      target_compile_options(${target} PRIVATE -Oz)
    endif()
    if(NAOT_NDS_RUNTIME_THUMB)
      target_compile_options(${target} PRIVATE -mthumb)
    endif()
  endforeach()
endif()
