# Licensed to the .NET Foundation under one or more agreements.
# The .NET Foundation licenses this file to you under the MIT license.

set(JIT_LLVM_SOURCES
  # Shared frontend support for hardware intrinsics and fgWasmRepairTryEntries.
  hwintrinsicwasm.cpp
  fgwasm.cpp
  simd.cpp
  regMaskTPOps.cpp
  targetllvm.cpp
  llvm.cpp
  llvmconsole.cpp
  llvmtypes.cpp
  llvmlower.cpp
  llvmlssa.cpp
  llvmssabuilder.cpp
  llvmabi.cpp
  llvmcodegen.cpp
  llvminline.cpp
  llvmdebuginfo.cpp
  llvmsimd.cpp
)
set_source_files_properties(llvmconsole.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
set(JIT_LLVM_HEADERS llvmconsole.h llvm.h llvmabi.h llvmcodegeninterface.h llvmjitassert.h llvmtypes.h targetllvm.h)
convert_to_absolute_path(JIT_LLVM_SOURCES ${JIT_LLVM_SOURCES})
convert_to_absolute_path(JIT_LLVM_HEADERS ${JIT_LLVM_HEADERS})

# Share the runtime-verified shadow-stack layout with the inline helpers.
set_property(SOURCE llvminline.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../nativeaot/Runtime/Llvm")

function(create_llvm_jits)
  # LLVM takes over after rationalized LIR. Filter only this function's copy of the source list.
  list(FILTER JIT_SOURCES EXCLUDE REGEX "/(stacklevelsetter|codegencommon|codegenlinear|emit|gcencode|instr|lower|lsra|lsrabuild|regalloc)[.]cpp$")

  set(LLVM_DIR $ENV{LLVM_CMAKE_CONFIG})
  find_package(LLVM REQUIRED CONFIG PATHS $ENV{LLVM_CMAKE_CONFIG} NO_DEFAULT_PATH)
  separate_arguments(LLVM_DEFINITIONS)
  # The JIT also assembles ILC's data and stubs into bitcode.
  llvm_map_components_to_libnames(llvm_libs core bitwriter asmparser instcombine)

  foreach(width IN ITEMS 32 64)
    set(jit clrjit_universal_llvm${width}_${ARCH_HOST_NAME})
    create_standalone_jit(TARGET ${jit} OS universal ARCH llvm${width} CMAKE_CXX_STANDARD 17)
    # LLVM is built without /guard:ehcont.
    set_target_properties(${jit} PROPERTIES CLR_EH_CONTINUATION OFF)
    if (MSVC)
      # NAOT-LLVM: LLVM's IR objects break at run time under /sdl (IRBuilder::CreatePHI fails), and the LLVM headers
      # trip C4624 (implicitly deleted destructor) and C4146 (unary minus on an unsigned value).
      target_compile_options(${jit} PRIVATE /sdl- /wd4624 /wd4146 /wd4996)
    endif()
    target_include_directories(${jit} PRIVATE "../tools/Common/JitInterface" ${LLVM_INCLUDE_DIRS})
    # Both JITs support vector IR. The target triple or WebAssembly simd128 option enables it.
    target_compile_definitions(${jit} PRIVATE ${LLVM_DEFINITIONS} FEATURE_SIMD FEATURE_HW_INTRINSICS)
    # LLVM distributions do not all ship the same targets. Link only the
    # available backends so installing ARM is sufficient to emit ARM objects.
    if(width EQUAL 32)
      set(console_components "")
      foreach(backend ARM PowerPC Mips)
        if("${backend}" IN_LIST LLVM_TARGETS_TO_BUILD)
          list(APPEND console_components ${backend}CodeGen)
          string(TOUPPER "${backend}" feature)
          target_compile_definitions(${jit} PRIVATE FEATURE_LLVM_CONSOLE_${feature})
        endif()
      endforeach()
      if("PowerPC" IN_LIST LLVM_TARGETS_TO_BUILD)
        list(APPEND console_components PowerPCAsmParser)
      endif()
      if(console_components)
        llvm_map_components_to_libnames(console_libs passes ${console_components})
        target_compile_definitions(${jit} PRIVATE FEATURE_LLVM_CONSOLE_OBJECTS)
        target_link_libraries(${jit} PRIVATE ${console_libs})
      endif()
    endif()
    target_link_libraries(${jit} PRIVATE ${llvm_libs})
    install_clr(TARGETS ${jit} DESTINATIONS . COMPONENT llvmjit)
  endforeach()
endfunction()

create_llvm_jits()
