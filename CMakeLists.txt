cmake_minimum_required(VERSION 3.10)
project(Phoenix LANGUAGES C CXX)

# LLVM 9 removed this helper from AddLLVM.cmake. Keep the project's legacy
# pass CMake files working with LLVM's module library target type.
function(add_llvm_loadable_module target)
  add_library(${target} MODULE ${ARGN})
  set_target_properties(${target} PROPERTIES PREFIX "")
  if(APPLE)
    set_target_properties(${target} PROPERTIES SUFFIX ".dylib")
  endif()
endfunction()

add_subdirectory(CountArith)
add_subdirectory(CountStores)
add_subdirectory(Collect)
add_subdirectory(Identify)
add_subdirectory(PDG)
add_subdirectory(ProgramSlicing)
add_subdirectory(DAG)
