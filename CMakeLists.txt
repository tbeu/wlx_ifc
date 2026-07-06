cmake_minimum_required(VERSION 3.18)

# Use static MSVC runtime (/MT)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(wlx_ifc LANGUAGES CXX)

# Check for C++17 support
include(CheckCXXCompilerFlag)
if(MSVC)
    check_cxx_compiler_flag("/std:c++17" HAS_CXX17)
else()
    check_cxx_compiler_flag("-std=c++17" HAS_CXX17)
endif()
if(NOT HAS_CXX17)
    message(FATAL_ERROR "A C++17 capable compiler is required to build this project.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enable Link Time Code Generation for Release builds
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

file(GENERATE OUTPUT .gitignore CONTENT "*")

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(cmake/thirdParties.cmake)
include(cmake/src.cmake)
include(cmake/test.cmake)
include(cmake/staticAnalyzers.cmake)
