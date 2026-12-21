# Define all the individually buildable components of the CoreCLR build and their respective targets
add_component(jit)
add_component(llvmjit)
add_component(wasmjit)
add_component(alljits)
add_component(hosts)
add_component(runtime)
add_component(paltests paltests_install)
add_component(iltools)
add_component(nativeaot)
add_component(spmi)
add_component(debug)
add_component(cdac)

# NAOT-LLVM: the JIT interface library belongs to every JIT component; install it once, as a component of its own that the
# JIT components depend on, so that building several of them does not install the same file concurrently.
add_component(jitinterface jitinterface EXCLUDE_FROM_ALL)
foreach(jitComponent jit llvmjit wasmjit alljits)
  add_dependencies(${jitComponent} jitinterface)
endforeach()

# Define coreclr_all as the fallback component and make every component depend on this component.
# iltools and paltests should be minimal subsets, so don't add a dependency on coreclr_misc
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME coreclr_misc)
add_component(coreclr_misc)
add_dependencies(runtime coreclr_misc)

# The runtime build requires the clrjit and iltools builds
add_dependencies(runtime jit iltools)

# The runtime build requires the debugger tools builds
add_dependencies(runtime debug)

add_dependencies(runtime hosts)
