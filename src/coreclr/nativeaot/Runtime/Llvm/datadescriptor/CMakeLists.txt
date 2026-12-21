# The LLVM thread and exception records differ from the full runtime's records.
# Generate the same contracts from the same sources, using the LLVM layout for
# both the tool's input and the pointers linked into the executable.
set(CMAKE_INCLUDE_CURRENT_DIR OFF)
include(${CLR_DIR}/clrdatadescriptors.cmake)
set(descriptor_dir "${NATIVEAOT_RUNTIME_DIR}/datadescriptor")
set(gc_descriptor_dir "${CLR_DIR}/gc/datadescriptor")
configure_file("${descriptor_dir}/configure.h.in" "${CMAKE_CURRENT_BINARY_DIR}/configure.h")

function(add_llvm_descriptor library contract directory)
  add_library(${library}_interface INTERFACE)
  target_include_directories(${library}_interface INTERFACE ${directory} ${CMAKE_CURRENT_BINARY_DIR})
  generate_data_descriptors(
    LIBRARY_NAME ${library}
    CONTRACT_NAME ${contract}
    INTERFACE_TARGET ${library}_interface
    ${ARGN})
  configure_llvm_runtime_target(${library})
  if(TARGET ${library}_temp)
    configure_llvm_runtime_target(${library}_temp)
  endif()
endfunction()

add_llvm_descriptor(llvm_cdac_contract_descriptor DotNetRuntimeContractDescriptor "${descriptor_dir}" EXPORT_VISIBLE)
set(llvm_arch ${CLR_CMAKE_TARGET_ARCH})
if(CLR_CMAKE_TARGET_ARCH_ARM)
  set(llvm_arch arm)
endif()
target_compile_definitions(llvm_cdac_contract_descriptor_interface INTERFACE LLVM_RUNTIME_ARCH=${llvm_arch})

add_llvm_descriptor(llvm_gc_wks_descriptor GCContractDescriptorWKS "${gc_descriptor_dir}")
add_llvm_descriptor(llvm_gc_svr_descriptor GCContractDescriptorSVR "${gc_descriptor_dir}")
target_compile_definitions(llvm_gc_svr_descriptor_interface INTERFACE SERVER_GC FEATURE_SVR_GC)
