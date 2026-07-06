# ---------------------------------------------------------------------------
# CTest registration
# ---------------------------------------------------------------------------

enable_testing()

# Smoke tests: load each IFC example through the plugin DLL
# Requires the plugin DLL to be in PATH (set via ENVIRONMENT property)
file(GLOB_RECURSE IFC_EXAMPLES
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.ifc"
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.ifczip"
)

foreach(example_file IN LISTS IFC_EXAMPLES)
    file(RELATIVE_PATH ifc_rel "${CMAKE_CURRENT_SOURCE_DIR}/examples" "${example_file}")
    string(REPLACE "/" "_" ifc_rel_safe "${ifc_rel}")
    string(REPLACE " " "_" ifc_rel_safe "${ifc_rel_safe}")
    string(REPLACE "(" "_" ifc_rel_safe "${ifc_rel_safe}")
    string(REPLACE ")" "_" ifc_rel_safe "${ifc_rel_safe}")

    add_test(
        NAME "load_${ifc_rel_safe}"
        COMMAND test_ifc "${example_file}"
    )
    set_tests_properties("load_${ifc_rel_safe}" PROPERTIES
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:wlx_ifc>;$ENV{PATH}"
        TIMEOUT 120
    )
endforeach()
