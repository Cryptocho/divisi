cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED DIVISI_CLI)
    message(FATAL_ERROR "Expected DIVISI_CLI")
endif()
if(NOT "$ENV{DIVISI_PRIVATE_PIPEWIRE}" STREQUAL "1" OR "$ENV{XDG_RUNTIME_DIR}" STREQUAL "")
    message(FATAL_ERROR "This test must be run under the private PipeWire fixture")
endif()
set(node "divisi-test-sink")

execute_process(COMMAND "${DIVISI_CLI}" devices
    RESULT_VARIABLE device_status OUTPUT_VARIABLE devices ERROR_VARIABLE device_errors TIMEOUT 5)
if(NOT device_status STREQUAL "0" OR NOT devices MATCHES "(^|\n)[0-9]+\t${node}(\t|\n|$)")
    message(FATAL_ERROR "No isolated PipeWire playback target: ${device_status}\n${devices}\n${device_errors}")
endif()

execute_process(COMMAND "${DIVISI_CLI}" play --variant filter --device "${node}" --quantum 128 --frames 8197
    RESULT_VARIABLE play_status OUTPUT_VARIABLE playback ERROR_VARIABLE play_errors TIMEOUT 16)
if(NOT play_status STREQUAL "0" OR NOT playback MATCHES "Played 8197 frames at 48000 Hz \\(callbacks=[1-9]")
    message(FATAL_ERROR "Isolated playback failed: ${play_status}\n${playback}\n${play_errors}")
endif()
message(STATUS "${playback}")
