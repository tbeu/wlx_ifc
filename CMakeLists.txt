cmake_minimum_required(VERSION 3.18)

# Use static MSVC runtime (/MT)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(wlx_ifc LANGUAGES CXX)

# Check for C++20 support
include(CheckCXXCompilerFlag)
if(MSVC)
    check_cxx_compiler_flag("/std:c++20" HAS_CXX20)
else()
    check_cxx_compiler_flag("-std=c++20" HAS_CXX20)
endif()
if(NOT HAS_CXX20)
    message(FATAL_ERROR "A C++20 capable compiler is required to build this project.")
endif()

# C++20 standard is propagated from web-ifc-library's PUBLIC compile options
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enable Link Time Code Generation for Release builds
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

file(GENERATE OUTPUT .gitignore CONTENT "*")

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

include(FetchContent)

# Pull in engine_web-ifc which brings web-ifc-library
# and all FetchContent dependencies (GLM, spdlog, earcut, CDT, etc.)
FetchContent_Declare(engine_web_ifc
    GIT_REPOSITORY https://github.com/thbeu/engine_web-ifc.git
    GIT_TAG        e9d7fe64c238489a4642dda95ae2db444c190062
    SOURCE_SUBDIR  src/cpp
)
FetchContent_MakeAvailable(engine_web_ifc)

# Pull in minizip-ng for IFCZIP support — minimal config
set(MZ_COMPAT OFF CACHE BOOL "" FORCE)
set(MZ_BZIP2 OFF CACHE BOOL "" FORCE)
set(MZ_LZMA OFF CACHE BOOL "" FORCE)
set(MZ_PPMD OFF CACHE BOOL "" FORCE)
set(MZ_ZSTD OFF CACHE BOOL "" FORCE)
set(MZ_PKCRYPT OFF CACHE BOOL "" FORCE)
set(MZ_WZAES OFF CACHE BOOL "" FORCE)
set(MZ_OPENSSL OFF CACHE BOOL "" FORCE)
set(MZ_LIBBSD OFF CACHE BOOL "" FORCE)
set(MZ_SIGNING OFF CACHE BOOL "" FORCE)
set(MZ_ICONV OFF CACHE BOOL "" FORCE)
set(MZ_ZLIB_FLAVOR "zlib-ng" CACHE STRING "" FORCE)
set(MZ_FETCH_LIBS ON CACHE BOOL "" FORCE)
set(MZ_FORCE_FETCH_LIBS ON CACHE BOOL "" FORCE)
set(MZ_DECOMPRESS_ONLY ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(minizip_ng
    GIT_REPOSITORY https://github.com/zlib-ng/minizip-ng.git
    GIT_TAG        4.2.1
)
FetchContent_MakeAvailable(minizip_ng)

# --- plugin DLL ---
add_library(wlx_ifc SHARED
    src/dllmain.cpp
    src/wlx_ifc.cpp
    src/ifc_shared.cpp
    src/wlx_ifc.rc
    src/ifc_shared.h
    src/listplug.h
    src/resource.h
)

target_include_directories(wlx_ifc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${engine_web_ifc_SOURCE_DIR}/src/cpp
    ${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc
)

# web-ifc-library is STATIC with PUBLIC include dirs for all FetchContent deps
target_link_libraries(wlx_ifc PRIVATE web-ifc-library opengl32 glu32 MINIZIP::minizip)

target_compile_definitions(wlx_ifc PRIVATE
    WIN32 _WINDOWS NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE
)

target_compile_options(wlx_ifc PRIVATE "/utf-8")
target_compile_options(wlx_ifc PRIVATE "$<$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>:/arch:SSE2>")

# Module-definition file for controlled exports
set_target_properties(wlx_ifc PROPERTIES
    LINK_FLAGS "/DEF:\"${CMAKE_CURRENT_SOURCE_DIR}/src/wlx_ifc.def\""
)

# Output name and extension: ifcViewer.wlx (32-bit) or ifcViewer.wlx64 (64-bit)
set_target_properties(wlx_ifc PROPERTIES OUTPUT_NAME "ifcViewer")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set_target_properties(wlx_ifc PROPERTIES SUFFIX ".wlx64")
else()
    set_target_properties(wlx_ifc PROPERTIES SUFFIX ".wlx")
endif()

# Copy binary to package/ after Release build
add_custom_command(TARGET wlx_ifc POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E $<IF:$<CONFIG:Release>,copy_if_different,true>
        "$<TARGET_FILE:wlx_ifc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/package/$<TARGET_FILE_NAME:wlx_ifc>"
)

# --- stand-alone test exe (loads plugin DLL, calls ListLoadW) ---
add_executable(test_ifc src/test_ifc.cpp)
target_compile_definitions(test_ifc PRIVATE WIN32 _WINDOWS UNICODE _UNICODE)
target_compile_options(test_ifc PRIVATE "/utf-8")
target_compile_options(test_ifc PRIVATE "$<$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>:/arch:SSE2>")

# --- benchmark exe (profiles IFC load phases) ---
add_executable(bench_ifc src/bench_ifc.cpp src/ifc_shared.cpp)
target_include_directories(bench_ifc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${engine_web_ifc_SOURCE_DIR}/src/cpp
    ${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc
)
target_link_libraries(bench_ifc PRIVATE web-ifc-library)
target_compile_definitions(bench_ifc PRIVATE WIN32 _WINDOWS NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
target_compile_options(bench_ifc PRIVATE "/utf-8")
target_compile_options(bench_ifc PRIVATE "$<$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>:/arch:SSE2>")
set_target_properties(bench_ifc PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)
