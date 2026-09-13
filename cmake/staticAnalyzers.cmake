# ---------------------------------------------------------------------------
# Static analysis targets (optional — tools need to be installed separately)
# ---------------------------------------------------------------------------
# Run with: cmake --build <build-dir> --target cppcheck
# Or:       cmake --build <build-dir> --target cpplint
# Or:       cmake --build <build-dir> --target format
# Or:       cmake --build <build-dir> --target tidy
# ---------------------------------------------------------------------------

# --- cppcheck ---
set(_CPPCHECK_HINTS
    "$ENV{CPPCHECK_ROOT}"
    "$ENV{ProgramFiles}/Cppcheck"
    "${CMAKE_CURRENT_SOURCE_DIR}/.venv/Scripts"
)
find_program(CPPCHECK_EXECUTABLE cppcheck
    HINTS ${_CPPCHECK_HINTS}
)
find_program(CPPCHECK_EXECUTABLE cppcheck)
if(CPPCHECK_EXECUTABLE)
    file(GLOB_RECURSE CPPCHECK_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    )
    set(CPPCHECK_INCLUDES
        -I "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    if(engine_web_ifc_SOURCE_DIR)
        list(APPEND CPPCHECK_INCLUDES -I "${engine_web_ifc_SOURCE_DIR}/src/cpp")
        list(APPEND CPPCHECK_INCLUDES -I "${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc")
    endif()
    if(minizip_ng_SOURCE_DIR)
        list(APPEND CPPCHECK_INCLUDES -I "${minizip_ng_SOURCE_DIR}")
    endif()
    set(CPPCHECK_SUPPRESSIONS "${CMAKE_CURRENT_SOURCE_DIR}/.cppcheck-suppressions.txt")

    add_custom_target(cppcheck
        COMMAND "${CPPCHECK_EXECUTABLE}"
            --std=c++17
            --platform=win64
            --enable=warning,style,performance,portability,information
            --check-level=exhaustive
            --suppressions-list="${CPPCHECK_SUPPRESSIONS}"
            --inline-suppr
            --inconclusive
            --quiet
            --template=gcc
            -D WIN32 -D _WINDOWS -D NOMINMAX -D UNICODE -D _UNICODE
            -D _CRT_SECURE_NO_WARNINGS -D _USE_MATH_DEFINES
            ${CPPCHECK_INCLUDES}
            ${CPPCHECK_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Running cppcheck (exhaustive, warning/style/performance/portability/info)..."
    )
else()
    add_custom_target(cppcheck
        COMMAND ${CMAKE_COMMAND} -E echo "cppcheck not found — install it (winget install cppcheck) or add to PATH"
    )
endif()

# --- cpplint ---
find_program(CPPLINT_EXECUTABLE cpplint
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/.venv/Scripts"
)
if(CPPLINT_EXECUTABLE)
    add_custom_target(cpplint
        COMMAND "${CPPLINT_EXECUTABLE}" "--linelength=120" "--recursive" "src/"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Running cpplint on src/..."
    )
else()
    add_custom_target(cpplint
        COMMAND ${CMAKE_COMMAND} -E echo "cpplint not found — install it (pip install cpplint) or add to PATH"
    )
endif()

# --- clang-format ---
find_program(CLANG_FORMAT_EXECUTABLE clang-format
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/.venv/Scripts"
)
if(CLANG_FORMAT_EXECUTABLE)
    file(GLOB_RECURSE ALL_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    )
    add_custom_target(format
        COMMAND "${CLANG_FORMAT_EXECUTABLE}" -i -style=file ${ALL_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Running clang-format on all sources..."
    )
    add_custom_target(format-check
        COMMAND "${CLANG_FORMAT_EXECUTABLE}" --dry-run -Werror -style=file ${ALL_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Checking clang-format compliance..."
    )
else()
    add_custom_target(format
        COMMAND ${CMAKE_COMMAND} -E echo "clang-format not found — install it or add to PATH"
    )
    add_custom_target(format-check
        COMMAND ${CMAKE_COMMAND} -E echo "clang-format not found — install it or add to PATH"
    )
endif()

# --- clang-tidy ---
find_program(CLANG_TIDY_EXECUTABLE clang-tidy
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/.venv/Scripts"
)
if(CLANG_TIDY_EXECUTABLE)
    file(GLOB TIDY_ALL_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

    # Build POSIX-style include flags so clang-tidy can find headers without relying
    # on compile_commands.json (which CMake/VS generates with MSVC backslash paths).
    set(TIDY_INCLUDES
        "--extra-arg-before=-I${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    # Dependencies populated by engine_web-ifc only expose their source dirs through
    # FetchContent global properties; FetchContent_GetProperties reads them back into
    # this scope so the include flags resolve correctly.
    foreach(_DEP IN ITEMS minizip_ng glm spdlog tinynurbs fastfloat cdt earcut stduuid microsoft_gsl)
        FetchContent_GetProperties(${_DEP})
        if(${_DEP}_SOURCE_DIR)
            list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${${_DEP}_SOURCE_DIR}")
            if(EXISTS "${${_DEP}_SOURCE_DIR}/include")
                list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${${_DEP}_SOURCE_DIR}/include")
            endif()
        endif()
    endforeach()
    if(cdt_SOURCE_DIR)
        list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${cdt_SOURCE_DIR}/CDT/include")
    endif()
    if(engine_web_ifc_SOURCE_DIR)
        list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${engine_web_ifc_SOURCE_DIR}/src/cpp")
        list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${engine_web_ifc_SOURCE_DIR}/src/cpp/web-ifc")
    endif()
    if(minizip_ng_SOURCE_DIR)
        list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${minizip_ng_SOURCE_DIR}/..")
        # mz_config.h is generated by configure_file into the binary dir.
        list(APPEND TIDY_INCLUDES "--extra-arg-before=-I${minizip_ng_BINARY_DIR}")
    endif()

    add_custom_target(tidy
        COMMAND "${CLANG_TIDY_EXECUTABLE}"
            --config-file="${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy"
            --header-filter="^${CMAKE_CURRENT_SOURCE_DIR}/src"
            --quiet
            ${TIDY_INCLUDES}
            ${TIDY_ALL_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Running clang-tidy on all src/ files..."
    )

    add_custom_target(tidy-fix
        COMMAND "${CLANG_TIDY_EXECUTABLE}"
            --config-file="${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy"
            --header-filter="^${CMAKE_CURRENT_SOURCE_DIR}/src"
            --quiet
            --fix
            --format-style=file
            ${TIDY_INCLUDES}
            ${TIDY_ALL_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Running clang-tidy --fix on all src/ files..."
    )
else()
    add_custom_target(tidy
        COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy not found — install it (pip install clang-tidy) or add to PATH"
    )
    add_custom_target(tidy-fix
        COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy not found — install it (pip install clang-tidy) or add to PATH"
    )
endif()
