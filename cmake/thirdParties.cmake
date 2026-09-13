# ---------------------------------------------------------------------------
# Third-party dependencies
# ---------------------------------------------------------------------------

include(FetchContent)

# Pull in engine_web-ifc which brings web-ifc-library
# and all FetchContent dependencies (GLM, spdlog, earcut, CDT, etc.)
FetchContent_Declare(engine_web_ifc
    GIT_REPOSITORY https://github.com/thbeu/engine_web-ifc.git
    GIT_TAG        8d9a8e153046bf02fb8a5fa0fc8a1b4c6c08ae17
    SOURCE_SUBDIR  src/cpp
)
# web-ifc-test uses C++17 string_view literals in a way that is not accepted by
# VS 2017 without an explicit using-directive; disable the test executables.
set(BUILD_TESTING OFF)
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
    GIT_TAG        4.2.2
)
FetchContent_MakeAvailable(minizip_ng)
