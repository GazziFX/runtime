# Build the runtime-facing bridge against the LLVM layouts. The EventPipe
# implementation and the disabled stubs have no dependency on those layouts.
set(CMAKE_INCLUDE_CURRENT_DIR OFF)
include(${NATIVEAOT_RUNTIME_DIR}/Llvm/definitions.cmake)

set_source_files_properties(${GEN_EVENTPIPE_PROVIDER_SOURCES} ${GEN_EVENTPIPE_PLAT_AGNOSTIC_SOURCES} PROPERTIES GENERATED TRUE)
if(CLR_CMAKE_TARGET_WIN32)
  set_source_files_properties(${GEN_EVENTPIPE_PROVIDER_SOURCES} ${GEN_EVENTPIPE_PLAT_AGNOSTIC_SOURCES} ${AOT_EVENTTRACE_SOURCES}
    PROPERTIES COMPILE_FLAGS "/FI\"${AOT_EVENTPIPE_SHIM_DIR}/NativeaotEventPipeSupport.h\"")
endif()

add_library(eventpipe-enabled.Llvm STATIC ${EVENTPIPE_SOURCES})
configure_llvm_runtime_target(eventpipe-enabled.Llvm)
target_include_directories(eventpipe-enabled.Llvm PRIVATE ${AOT_EVENTPIPE_SHIM_DIR} ${CMAKE_CURRENT_BINARY_DIR}/..)
target_link_libraries(eventpipe-enabled.Llvm PRIVATE eventpipe-shared-objects dn-containers-no-lto)
add_dependencies(eventpipe-enabled.Llvm aot_eventpipe_sources)
install_static_library(eventpipe-enabled.Llvm aotsdk nativeaot)

if(CLR_CMAKE_TARGET_WIN32 AND CLR_CMAKE_TARGET_ARCH_AMD64)
  add_library(eventpipe-enabled.Llvm.NativeFrames STATIC EXCLUDE_FROM_ALL ${EVENTPIPE_SOURCES})
  configure_llvm_runtime_target(eventpipe-enabled.Llvm.NativeFrames)
  target_compile_definitions(eventpipe-enabled.Llvm.NativeFrames PRIVATE LLVM_NATIVE_FRAMES)
  target_include_directories(eventpipe-enabled.Llvm.NativeFrames PRIVATE ${AOT_EVENTPIPE_SHIM_DIR} ${CMAKE_CURRENT_BINARY_DIR}/..)
  target_link_libraries(eventpipe-enabled.Llvm.NativeFrames PRIVATE eventpipe-shared-objects dn-containers-no-lto)
  add_dependencies(eventpipe-enabled.Llvm.NativeFrames aot_eventpipe_sources)
endif()
