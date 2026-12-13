cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED DIVISI_CLI OR NOT DEFINED DIVISI_TEST_PARENT)
    message(FATAL_ERROR "Expected DIVISI_CLI and DIVISI_TEST_PARENT")
endif()
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef run_id)
set(work "${DIVISI_TEST_PARENT}/cli-snapshot-${run_id}")
file(MAKE_DIRECTORY "${work}")
set(project "${work}/示例工程.divisi")

function(fail detail)
    file(REMOVE_RECURSE "${work}")
    message(FATAL_ERROR "${detail}")
endfunction()

function(run_cli variable expected_status)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env --unset=DISPLAY --unset=WAYLAND_DISPLAY
            "${DIVISI_CLI}" ${ARGN}
        WORKING_DIRECTORY "${work}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE output
        ERROR_VARIABLE errors
        TIMEOUT 10
    )
    if(NOT status STREQUAL "${expected_status}")
        fail("CLI ${ARGN}: expected ${expected_status}, got ${status}\n${errors}")
    endif()
    set("${variable}" "${output}" PARENT_SCOPE)
endfunction()

run_cli(created 0 fixture --out "${project}")
run_cli(original 0 snapshot --project "${project}/")
string(JSON revision ERROR_VARIABLE invalid_json GET "${original}" revision_id)
if(invalid_json OR NOT revision MATCHES "^[0-9a-f]+$")
    fail("Expected a pinned immutable revision in the snapshot: ${invalid_json}")
endif()
string(LENGTH "${revision}" revision_length)
if(NOT revision_length EQUAL 64)
    fail("Expected a complete immutable revision id")
endif()

run_cli(from_branch 0 snapshot --project "${project}" --branch main)
run_cli(from_revision 0 snapshot --project "${project}" --revision "${revision}")
if(NOT original STREQUAL from_branch OR NOT original STREQUAL from_revision)
    fail("Explicit revision and branch reads did not return the same committed project")
endif()
run_cli(missing 1 snapshot --project "${project}" --branch does-not-exist)
run_cli(no_clobber 1 fixture --out "${project}" --variant volume)
run_cli(after_failure 0 snapshot --project "${project}")
if(NOT original STREQUAL after_failure)
    fail("Attempted creation changed an existing repository")
endif()

set(mix "${work}/selection.wav")
run_cli(rendered 0 render --project "${project}" --revision "${revision}"
    --start-frame 1536000 --frames 4097 --out "${mix}")
if(NOT EXISTS "${mix}" OR NOT rendered MATCHES "Rendered 4097 frames at 48000 Hz")
    fail("The committed project did not export the requested WAV interval")
endif()
file(REMOVE_RECURSE "${work}")
