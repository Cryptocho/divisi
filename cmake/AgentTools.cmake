set(divisi_drop_example "${divisi_python_build_root}/examples/drop.py")
set(divisi_drop_tests "${divisi_python_build_root}/tests/production/test_drop.py")
file(MAKE_DIRECTORY
    "${divisi_python_build_root}/examples"
    "${divisi_python_build_root}/tests/production")
configure_file("${PROJECT_SOURCE_DIR}/examples/drop.py" "${divisi_drop_example}" COPYONLY)
configure_file("${PROJECT_SOURCE_DIR}/tests/production/test_drop.py" "${divisi_drop_tests}" COPYONLY)

if(BUILD_TESTING)
    add_test(NAME agent.python COMMAND "${CMAKE_COMMAND}" -E env
        "PYTHONPATH=${divisi_python_root}" "PYTHONNOUSERSITE=1"
        "${divisi_python_candidate}" -B -m unittest discover
        -s "${PROJECT_SOURCE_DIR}/tests/python" -v)
    set_tests_properties(agent.python PROPERTIES LABELS "agent;headless" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "Ran 0 tests")
    add_test(NAME agent.cli_help COMMAND divisi-cli agent --help)
    add_test(NAME agent.mcp_help COMMAND divisi-cli mcp --help)
    set_tests_properties(agent.cli_help agent.mcp_help PROPERTIES LABELS "agent;headless" TIMEOUT 10)
    add_test(NAME example.drop_help COMMAND
        "${divisi_python_candidate}" -I -B "${divisi_drop_example}" --help)
    set_tests_properties(example.drop_help PROPERTIES LABELS "agent;example;headless" TIMEOUT 10)

    # Preserve example-relative imports while testing the staged SDK and example.
    add_test(NAME agent.python_drop COMMAND
        "${divisi_python_candidate}" -I -B "${divisi_drop_tests}" -v)
    set_tests_properties(agent.python_drop PROPERTIES LABELS "agent;example;headless" TIMEOUT 15
        FAIL_REGULAR_EXPRESSION "Ran 0 tests")
endif()
