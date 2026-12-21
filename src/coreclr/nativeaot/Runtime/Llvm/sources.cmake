# NAOT-LLVM: WASM keeps its GC root statistics in the same place in the link order.
if (CLR_CMAKE_TARGET_ARCH_WASM)
  set(LLVM_GC_ROOT_STATS_SOURCE ${CMAKE_CURRENT_LIST_DIR}/GcRootStats.cpp)
endif()

set(LLVM_SHARED_SOURCES
  ${CMAKE_CURRENT_LIST_DIR}/AllocFast.cpp
  ${CMAKE_CURRENT_LIST_DIR}/AsyncHelpers.cpp
  ${CMAKE_CURRENT_LIST_DIR}/ExceptionHandling/ExceptionHandling.cpp
  ${CMAKE_CURRENT_LIST_DIR}/GcStress.cpp
  ${LLVM_GC_ROOT_STATS_SOURCE}
  ${CMAKE_CURRENT_LIST_DIR}/PInvoke.cpp
  ${CMAKE_CURRENT_LIST_DIR}/StackOverflow.cpp
  ${CMAKE_CURRENT_LIST_DIR}/StubDispatch.cpp
  ${CMAKE_CURRENT_LIST_DIR}/WriteBarriers.cpp
)
