set(DIVISI_PYTHON_EXECUTABLE "${PROJECT_SOURCE_DIR}/.venv/bin/python" CACHE FILEPATH
    "Python interpreter of the project's uv virtual environment")
if(NOT IS_ABSOLUTE "${DIVISI_PYTHON_EXECUTABLE}" OR NOT EXISTS "${DIVISI_PYTHON_EXECUTABLE}")
    message(FATAL_ERROR "The full preset requires a project virtual environment. Run uv venv or set DIVISI_PYTHON_EXECUTABLE to its absolute Python executable.")
endif()
execute_process(COMMAND "${DIVISI_PYTHON_EXECUTABLE}" -I -B -c
    "import sys; raise SystemExit(sys.prefix == sys.base_prefix or sys.version_info < (3, 10))"
    RESULT_VARIABLE divisi_python_status)
if(NOT divisi_python_status STREQUAL "0")
    message(FATAL_ERROR "DIVISI_PYTHON_EXECUTABLE must be Python 3.10+ from a project virtual environment.")
endif()

# Stage the exact stdlib-only package beside the full build. Both delegated
# frontends use the same SDK; the C++ launcher implements no socket protocol.
set(divisi_python_root "${PROJECT_BINARY_DIR}/python")
foreach(module IN ITEMS __init__ __main__ sdk cli mcp)
    configure_file("${PROJECT_SOURCE_DIR}/python/divisi/${module}.py"
        "${divisi_python_root}/divisi/${module}.py" COPYONLY)
endforeach()
set(divisi_drop_example "${PROJECT_BINARY_DIR}/examples/drop.py")
configure_file("${PROJECT_SOURCE_DIR}/examples/drop.py" "${divisi_drop_example}" COPYONLY)
target_compile_definitions(divisi-cli PRIVATE
    "DIVISI_AGENT_PYTHON=\"${DIVISI_PYTHON_EXECUTABLE}\""
    "DIVISI_AGENT_PACKAGE_ROOT=\"${divisi_python_root}\"")
target_compile_definitions(divisi_script PRIVATE
    "DIVISI_SCRIPT_PYTHON=\"${DIVISI_PYTHON_EXECUTABLE}\"")

if(BUILD_TESTING)
    set_property(SOURCE tests/script.cpp tests/authorized_jobs.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "DIVISI_SCRIPT_PYTHON=\"${DIVISI_PYTHON_EXECUTABLE}\"")
    add_test(NAME agent.python COMMAND "${CMAKE_COMMAND}" -E env
        "PYTHONPATH=${divisi_python_root}" "PYTHONNOUSERSITE=1"
        "${DIVISI_PYTHON_EXECUTABLE}" -B -m unittest discover
        -s "${PROJECT_SOURCE_DIR}/tests/python" -v)
    set_tests_properties(agent.python PROPERTIES LABELS "agent;headless" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "Ran 0 tests")
    add_test(NAME agent.cli_help COMMAND divisi-cli agent --help)
    add_test(NAME agent.mcp_help COMMAND divisi-cli mcp --help)
    set_tests_properties(agent.cli_help agent.mcp_help PROPERTIES LABELS "agent;headless" TIMEOUT 10)
    add_test(NAME example.drop_help COMMAND
        "${DIVISI_PYTHON_EXECUTABLE}" -I -B "${divisi_drop_example}" --help)
    set_tests_properties(example.drop_help PROPERTIES LABELS "agent;example;headless" TIMEOUT 10)

    # Preserve the example-relative imports, but test the packaged SDK and example.
    set(divisi_drop_tests "${PROJECT_BINARY_DIR}/tests/production/test_drop.py")
    configure_file("${PROJECT_SOURCE_DIR}/tests/production/test_drop.py" "${divisi_drop_tests}" COPYONLY)
    add_test(NAME agent.python_drop COMMAND
        "${DIVISI_PYTHON_EXECUTABLE}" -I -B "${divisi_drop_tests}" -v)
    set_tests_properties(agent.python_drop PROPERTIES LABELS "agent;example;headless" TIMEOUT 15
        FAIL_REGULAR_EXPRESSION "Ran 0 tests")
endif()
