# ---------------------------------------------------------------------------
# Third-party dependencies
# ---------------------------------------------------------------------------

include(FetchContent)

# Pull in engine_web-ifc which brings web-ifc-library
# and all FetchContent dependencies (GLM, spdlog, earcut, CDT, etc.)
if(NOT DEFINED WLX_IFC_USE_LOCAL_ENGINE_WEB_IFC)
    set(WLX_IFC_USE_LOCAL_ENGINE_WEB_IFC OFF)
endif()
set(WLX_IFC_ENGINE_WEB_IFC_PATH "" CACHE PATH "Path to local engine_web-ifc checkout")
if(WLX_IFC_USE_LOCAL_ENGINE_WEB_IFC)
    # Use the local checkout for local testing
    set(BUILD_TESTING OFF)
    if(WLX_IFC_ENGINE_WEB_IFC_PATH)
        set(engine_web_ifc_SOURCE_DIR ${WLX_IFC_ENGINE_WEB_IFC_PATH})
    else()
        set(engine_web_ifc_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/engine_web-ifc)
    endif()
    add_subdirectory(${engine_web_ifc_SOURCE_DIR}/src/cpp engine_web_ifc_build)
else()
    FetchContent_Declare(engine_web_ifc
        GIT_REPOSITORY https://github.com/thbeu/engine_web-ifc.git
        GIT_TAG        9e81b0921fd384e8779ebc03794823162caae5e0
        SOURCE_SUBDIR  src/cpp
    )
    # web-ifc-test uses C++17 string_view literals in a way that is not accepted by
    # VS 2017 without an explicit using-directive; disable the test executables.
    set(BUILD_TESTING OFF)
    FetchContent_MakeAvailable(engine_web_ifc)
endif()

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
    GIT_TAG        4.2.2
)
FetchContent_MakeAvailable(minizip_ng)
