cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED DIVISI_TIMELINE_TEST OR NOT DEFINED DIVISI_TEST_PARENT OR NOT DEFINED DIVISI_XVFB_RUN)
    message(FATAL_ERROR "Expected DIVISI_TIMELINE_TEST, DIVISI_TEST_PARENT and DIVISI_XVFB_RUN")
endif()
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef run_id)
set(work "${DIVISI_TEST_PARENT}/timeline-${run_id}")
file(MAKE_DIRECTORY "${work}/home" "${work}/runtime" "${work}/config" "${work}/cache"
                    "${work}/data" "${work}/state")
file(CHMOD "${work}" "${work}/home" "${work}/runtime" "${work}/config" "${work}/cache"
           "${work}/data" "${work}/state" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=DISPLAY --unset=WAYLAND_DISPLAY
        --unset=QT_QUICK_BACKEND
        "HOME=${work}/home" "XDG_RUNTIME_DIR=${work}/runtime" "XDG_CONFIG_HOME=${work}/config"
        "XDG_CACHE_HOME=${work}/cache" "XDG_DATA_HOME=${work}/data" "XDG_STATE_HOME=${work}/state"
        QT_QPA_PLATFORM=xcb QSG_RHI_BACKEND=opengl LIBGL_ALWAYS_SOFTWARE=1
        "${DIVISI_XVFB_RUN}" -a "${DIVISI_TIMELINE_TEST}"
    WORKING_DIRECTORY "${work}"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 25)
file(REMOVE_RECURSE "${work}")
if(NOT status STREQUAL "0" OR NOT output MATCHES "timeline_audio: all checks passed")
    message(FATAL_ERROR "Timeline regression did not pass (${status}):\n${output}\n${errors}")
endif()
message(STATUS "${output}")
