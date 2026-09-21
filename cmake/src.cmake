# ---------------------------------------------------------------------------
# Plugin DLL and auxiliary executables
# ---------------------------------------------------------------------------

# --- plugin DLL ---
add_library(wlx_ifc SHARED
    src/dllmain.cpp
    src/wlx_ifc.cpp
    src/ifc_log_sink.cpp
    src/ifc_shared.cpp
    src/ifc_property.cpp
    src/entity_inspection.cpp
    src/entity_tree.cpp
    src/wlx_ifc.rc
    src/ifc_log_sink.h
    src/ifc_shared.h
    src/ifc_model.h
    src/ifc_property.h
    src/entity_inspection.h
    src/entity_tree.h
    src/listplug.h
    src/resource.h
)

target_include_directories(wlx_ifc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${engine_web_ifc_SOURCE_DIR}/src/cpp
    ${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc
)

# web-ifc-library is STATIC with PUBLIC include dirs for all FetchContent deps
target_link_libraries(wlx_ifc PRIVATE web-ifc-library opengl32 glu32 comctl32 MINIZIP::minizip)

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

# --- geometry dump tool (links web-ifc-library directly) ---
add_executable(geomdump src/geomdump.cpp)
target_include_directories(geomdump PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${engine_web_ifc_SOURCE_DIR}/src/cpp
    ${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc
)
target_link_libraries(geomdump PRIVATE web-ifc-library)
target_compile_definitions(geomdump PRIVATE WIN32 _WINDOWS NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
target_compile_options(geomdump PRIVATE "/utf-8")
set_target_properties(geomdump PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)

# --- STEP text round-trip regression tool (engine_web-ifc issue #2146) ---
add_executable(step_text_test src/step_text_test.cpp)
target_include_directories(step_text_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${engine_web_ifc_SOURCE_DIR}/src/cpp
    ${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc
)
target_link_libraries(step_text_test PRIVATE web-ifc-library)
target_compile_definitions(step_text_test PRIVATE WIN32 _WINDOWS NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
target_compile_options(step_text_test PRIVATE "/utf-8")
set_target_properties(step_text_test PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)
