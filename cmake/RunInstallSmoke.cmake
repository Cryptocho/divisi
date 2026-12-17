string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef _token)
set(_parent "${DIVISI_BUILD_DIR}/Testing")
set(_stage "${_parent}/divisi-install-${_token}")
set(_relocated "${_parent}/divisi-install-${_token}-moved")
file(MAKE_DIRECTORY "${_parent}")
if(EXISTS "${_stage}" OR IS_SYMLINK "${_stage}" OR
   EXISTS "${_relocated}" OR IS_SYMLINK "${_relocated}")
    message(FATAL_ERROR "Refusing to reuse an existing install smoke-test path.")
endif()

function(_run_install prefix)
    execute_process(
        COMMAND "${DIVISI_CMAKE_COMMAND}" -E env --unset=DESTDIR
            "${DIVISI_CMAKE_COMMAND}" --install "${DIVISI_BUILD_DIR}"
            --prefix "${prefix}" --component Unspecified
        RESULT_VARIABLE _status
        OUTPUT_VARIABLE _output
        ERROR_VARIABLE _error)
    set(_install_status "${_status}" PARENT_SCOPE)
    set(_install_output "${_output}" PARENT_SCOPE)
    set(_install_error "${_error}" PARENT_SCOPE)
endfunction()

function(_run_agent_command command)
    execute_process(
        COMMAND "${DIVISI_CMAKE_COMMAND}" -E env
            --unset=VIRTUAL_ENV --unset=PYTHONPATH --unset=PYTHONHOME
            "PATH=/nonexistent"
            "${_relocated}/bin/divisi-cli" "${command}" --help
        RESULT_VARIABLE _status
        OUTPUT_VARIABLE _output
        ERROR_VARIABLE _error)
    set(_agent_status "${_status}" PARENT_SCOPE)
    set(_agent_output "${_output}" PARENT_SCOPE)
    set(_agent_error "${_error}" PARENT_SCOPE)
endfunction()

if(DIVISI_HAS_AGENT AND NOT DIVISI_AGENT_INSTALLABLE)
    _run_install("${_stage}")
    if(_install_status STREQUAL "0")
        message(FATAL_ERROR "Agent install unexpectedly accepted a non-distro Python runtime.")
    endif()
    string(FIND "${_install_output}\n${_install_error}"
        "Refusing Agent installation" _refusal_index)
    if(_refusal_index EQUAL -1 OR EXISTS "${_stage}/bin" OR
       EXISTS "${_stage}/libexec" OR EXISTS "${_stage}/share")
        message(FATAL_ERROR
            "Non-distro Agent install did not fail closed before writing files:\n"
            "${_install_output}\n${_install_error}")
    endif()
    return()
endif()

_run_install("${_stage}")
if(NOT _install_status STREQUAL "0")
    message(FATAL_ERROR "CMake install failed:\n${_install_output}\n${_install_error}")
endif()

foreach(_path IN ITEMS
        "${_stage}/bin/divisi-cli"
        "${_stage}/bin/divisi-faust-supervisor")
    if(NOT EXISTS "${_path}")
        message(FATAL_ERROR "Installation is missing ${_path}")
    endif()
endforeach()
if(DIVISI_HAS_DESKTOP AND NOT EXISTS "${_stage}/bin/divisi")
    message(FATAL_ERROR "Installation is missing bin/divisi")
endif()
if(DIVISI_HAS_AGENT)
    foreach(_path IN ITEMS
            "${_stage}/share/divisi/python/divisi/__init__.py"
            "${_stage}/share/divisi/python/divisi/cli.py"
            "${_stage}/share/divisi/examples/drop.py"
            "${_stage}/libexec/divisi/python/pyvenv.cfg"
            "${_stage}/libexec/divisi/python/bin/python")
        if(NOT EXISTS "${_path}")
            message(FATAL_ERROR "Agent installation is missing ${_path}")
        endif()
    endforeach()
    if(NOT IS_SYMLINK "${_stage}/libexec/divisi/python/bin/python")
        message(FATAL_ERROR "Installed Python runtime must remain a symlink to the distro interpreter.")
    endif()
    file(READ "${_stage}/libexec/divisi/python/pyvenv.cfg" _runtime_config)
    foreach(_private_path IN ITEMS "${DIVISI_SOURCE_DIR}" "${DIVISI_BUILD_DIR}")
        string(FIND "${_runtime_config}" "${_private_path}" _private_path_index)
        if(NOT _private_path_index EQUAL -1)
            message(FATAL_ERROR "Installed Python runtime config leaks a build or source path.")
        endif()
    endforeach()
endif()

file(RENAME "${_stage}" "${_relocated}" RESULT _move_result)
if(NOT _move_result STREQUAL "0")
    message(FATAL_ERROR "Could not relocate staged installation: ${_move_result}")
endif()

if(DIVISI_HAS_AGENT)
    foreach(_command IN ITEMS agent mcp)
        _run_agent_command("${_command}")
        if(NOT _agent_status STREQUAL "0")
            message(FATAL_ERROR
                "Relocated Agent CLI `${_command} --help` could not use its installed runtime:\n"
                "${_agent_output}\n${_agent_error}")
        endif()
    endforeach()

    set(_runtime_config "${_relocated}/libexec/divisi/python/pyvenv.cfg")
    file(RENAME "${_runtime_config}" "${_runtime_config}.missing" RESULT _config_move_result)
    if(NOT _config_move_result STREQUAL "0")
        message(FATAL_ERROR "Could not stage the missing-runtime-config check: ${_config_move_result}")
    endif()
    _run_agent_command(agent)
    string(FIND "${_agent_output}\n${_agent_error}" "pyvenv.cfg" _missing_config_message)
    if(_agent_status STREQUAL "0" OR _missing_config_message EQUAL -1)
        message(FATAL_ERROR "Agent CLI did not fail closed with a clear missing pyvenv.cfg error.")
    endif()
endif()

file(REMOVE_RECURSE "${_relocated}")
