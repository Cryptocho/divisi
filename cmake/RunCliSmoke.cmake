cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED DIVISI_CLI OR NOT DEFINED DIVISI_TEST_PARENT)
    message(FATAL_ERROR "Expected DIVISI_CLI and DIVISI_TEST_PARENT")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef run_id)
set(work "${DIVISI_TEST_PARENT}/cli-${run_id}")
file(MAKE_DIRECTORY "${work}")
set(project "${work}/测试工程.json")
set(demo_wav "${work}/fixture.wav")
set(project_wav "${work}/project.wav")

function(run_cli output_variable)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env --unset=DISPLAY --unset=WAYLAND_DISPLAY
            "${DIVISI_CLI}" ${ARGN}
        WORKING_DIRECTORY "${work}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE output
        ERROR_VARIABLE errors
        TIMEOUT 20
    )
    if(NOT status STREQUAL "0")
        file(REMOVE_RECURSE "${work}")
        message(FATAL_ERROR "CLI ${ARGN}: ${status}\n${output}\n${errors}")
    endif()
    set("${output_variable}" "${output}" PARENT_SCOPE)
endfunction()

function(check_wav path summary)
    if(NOT EXISTS "${path}" OR NOT summary MATCHES "8197 frames at 48000 Hz")
        file(REMOVE_RECURSE "${work}")
        message(FATAL_ERROR "Missing WAV or incorrect frame/rate summary: ${summary}")
    endif()
    string(REGEX MATCH " peak=([0-9.eE+-]+) " peak "${summary}")
    if(NOT peak OR CMAKE_MATCH_1 LESS_EQUAL 0.000001)
        file(REMOVE_RECURSE "${work}")
        message(FATAL_ERROR "Expected a non-silent starter segment: ${summary}")
    endif()
    file(READ "${path}" signature HEX LIMIT 36)
    file(SIZE "${path}" wav_size)
    math(EXPR min_wav_size "8197 * 2 * 4 + 44")
    # RIFF/WAVE, fmt chunk, IEEE float, 2 channels, 48 kHz, 8 bytes/frame, 32 bits/sample.
    if(NOT signature MATCHES "^52494646........57415645666d7420........0300020080bb000000dc050008002000$"
       OR wav_size LESS min_wav_size)
        file(REMOVE_RECURSE "${work}")
        message(FATAL_ERROR "Not a stereo float WAV of the expected length: ${signature} ${wav_size} bytes")
    endif()
endfunction()

run_cli(fixture_log fixture --variant filter --out "${project}")
run_cli(demo_log render --variant filter --out "${demo_wav}" --frames 8197)
check_wav("${demo_wav}" "${demo_log}")
run_cli(project_log render --project "${project}" --out "${project_wav}" --start-frame 1536000 --frames 8197)
check_wav("${project_wav}" "${project_log}")
string(REGEX MATCH " rms=.*" demo_levels "${demo_log}")
string(REGEX MATCH " rms=.*" project_levels "${project_log}")
if(NOT demo_levels OR NOT demo_levels STREQUAL project_levels)
    file(REMOVE_RECURSE "${work}")
    message(FATAL_ERROR "Saved and in-memory project levels differ: ${demo_log}\\n${project_log}")
endif()
file(REMOVE_RECURSE "${work}")
