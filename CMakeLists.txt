cmake_minimum_required(VERSION 3.16)
project(axms LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")

# linked into every program that axms compiles
add_library(axms_rt STATIC runtime/runtime.c)

add_executable(axms
  src/main.cpp
  src/lexer.cpp
  src/ast.cpp
  src/parser.cpp
  src/checker.cpp
  src/codegen.cpp
)
add_dependencies(axms axms_rt)

separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
target_compile_definitions(axms PRIVATE
  ${LLVM_DEFINITIONS_LIST}
  AXMS_RUNTIME_PATH="$<TARGET_FILE:axms_rt>"
)
target_include_directories(axms SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})

if(LLVM_LINK_LLVM_DYLIB)
  target_link_libraries(axms PRIVATE LLVM)
else()
  llvm_map_components_to_libnames(LLVM_LIBS core support passes native)
  target_link_libraries(axms PRIVATE ${LLVM_LIBS})
endif()

if(NOT MSVC)
  target_compile_options(axms PRIVATE -Wall -Wextra -Wpedantic)
endif()