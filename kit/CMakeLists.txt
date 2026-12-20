cmake_minimum_required(VERSION 3.18)
project(tradingplayground_core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Reuse the Milestone 1 engine core (only tp_core builds here — apps/tests are
# guarded by PROJECT_IS_TOP_LEVEL in engine/CMakeLists.txt).
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../engine ${CMAKE_BINARY_DIR}/engine_build)

# Locate nanobind via the active Python interpreter (works for scikit-build-core
# wheels and for manual CMake builds alike).
find_package(Python 3.9 REQUIRED COMPONENTS Interpreter Development.Module)
execute_process(
  COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
  OUTPUT_STRIP_TRAILING_WHITESPACE OUTPUT_VARIABLE nanobind_ROOT)
find_package(nanobind CONFIG REQUIRED)

nanobind_add_module(_core NB_STATIC src/bindings.cpp)
target_link_libraries(_core PRIVATE tp_core)

install(TARGETS _core LIBRARY DESTINATION tradingplayground)
