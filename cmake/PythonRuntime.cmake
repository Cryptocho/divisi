# Included only when the Agent product or opt-in Python tests need an interpreter.
if(DEFINED DIVISI_PYTHON_EXECUTABLE AND NOT "${DIVISI_PYTHON_EXECUTABLE}" STREQUAL "")
    set(divisi_python_candidate "${DIVISI_PYTHON_EXECUTABLE}")
elseif(DEFINED ENV{VIRTUAL_ENV} AND NOT "$ENV{VIRTUAL_ENV}" STREQUAL "")
    set(divisi_python_candidate "$ENV{VIRTUAL_ENV}/bin/python")
elseif(EXISTS "${PROJECT_SOURCE_DIR}/.venv/bin/python")
    set(divisi_python_candidate "${PROJECT_SOURCE_DIR}/.venv/bin/python")
else()
    message(FATAL_ERROR
        "This preset needs a Python 3.10+ virtual environment. Set DIVISI_PYTHON_EXECUTABLE, "
        "activate a venv, or create the project uv environment with `uv venv`.")
endif()

if(NOT IS_ABSOLUTE "${divisi_python_candidate}" OR NOT EXISTS "${divisi_python_candidate}")
    message(FATAL_ERROR
        "DIVISI_PYTHON_EXECUTABLE must name an existing absolute venv interpreter: "
        "${divisi_python_candidate}")
endif()
execute_process(
    COMMAND "${divisi_python_candidate}" -I -B -c [=[
import json, os, sys
if sys.prefix == sys.base_prefix or sys.version_info < (3, 10):
    raise SystemExit(2)
base = os.path.realpath(getattr(sys, "_base_executable", ""))
prefix = os.path.realpath(sys.prefix)
try:
    base_is_venv = bool(base) and os.path.commonpath((prefix, base)) == prefix
except ValueError:
    base_is_venv = True
print(json.dumps({
    "implementation": sys.implementation.name,
    "base_executable": base,
    "base_is_venv": base_is_venv,
}, separators=(",", ":")))
]=]
    RESULT_VARIABLE _divisi_python_status
    OUTPUT_VARIABLE _divisi_python_metadata
    ERROR_VARIABLE _divisi_python_error
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _divisi_python_status STREQUAL "0")
    message(FATAL_ERROR
        "DIVISI_PYTHON_EXECUTABLE must be Python 3.10+ from a virtual environment. "
        "${_divisi_python_error}")
endif()
string(JSON divisi_python_implementation GET "${_divisi_python_metadata}" implementation)
string(JSON divisi_python_base_executable GET "${_divisi_python_metadata}" base_executable)
string(JSON _divisi_base_is_venv GET "${_divisi_python_metadata}" base_is_venv)
set(DIVISI_PYTHON_EXECUTABLE "${divisi_python_candidate}" CACHE FILEPATH
    "Selected Python 3.10+ virtual-environment interpreter" FORCE)

set(divisi_python_installable OFF)
if(DIVISI_BUILD_AGENT)
    if(NOT divisi_python_implementation STREQUAL "cpython" OR
       _divisi_base_is_venv OR
       NOT IS_ABSOLUTE "${divisi_python_base_executable}" OR
       NOT EXISTS "${divisi_python_base_executable}")
        message(FATAL_ERROR "The Agent runtime needs a CPython venv with a usable base interpreter.")
    endif()

    get_target_property(_divisi_runtime_output_dir divisi-cli RUNTIME_OUTPUT_DIRECTORY)
    if(NOT _divisi_runtime_output_dir OR
       _divisi_runtime_output_dir STREQUAL "_divisi_runtime_output_dir-NOTFOUND")
        set(_divisi_python_build_root "${PROJECT_BINARY_DIR}")
    else()
        if(_divisi_runtime_output_dir MATCHES "\\$<")
            message(FATAL_ERROR
                "Agent runtime staging does not support generator expressions in "
                "RUNTIME_OUTPUT_DIRECTORY.")
        endif()
        get_filename_component(_divisi_python_build_root "${_divisi_runtime_output_dir}"
            ABSOLUTE BASE_DIR "${PROJECT_BINARY_DIR}")
        file(RELATIVE_PATH _divisi_build_output_relative
            "${PROJECT_BINARY_DIR}" "${_divisi_python_build_root}")
        if(IS_ABSOLUTE "${_divisi_build_output_relative}" OR
           _divisi_build_output_relative MATCHES "^\\.\\.")
            message(FATAL_ERROR
                "Agent runtime staging requires RUNTIME_OUTPUT_DIRECTORY inside the build tree.")
        endif()
    endif()
    if(CMAKE_CONFIGURATION_TYPES)
        target_compile_definitions(divisi_script PRIVATE DIVISI_BUILD_RUNTIME_PARENT=1)
        target_compile_definitions(divisi-cli PRIVATE DIVISI_BUILD_RUNTIME_PARENT=1)
    endif()

    get_filename_component(_divisi_venv_bin "${divisi_python_candidate}" DIRECTORY)
    get_filename_component(_divisi_venv_root "${_divisi_venv_bin}" DIRECTORY)
    set(_divisi_venv_config "${_divisi_venv_root}/pyvenv.cfg")
    if(NOT EXISTS "${_divisi_venv_config}")
        message(FATAL_ERROR "The selected Agent venv has no pyvenv.cfg: ${_divisi_venv_config}")
    endif()

    # Preserve only safe runtime metadata. The original uv command can contain
    # developer paths and is not needed by the sandbox.
    file(STRINGS "${_divisi_venv_config}" _divisi_runtime_config_lines
        REGEX "^(home|implementation|version_info|include-system-site-packages|uv) = ")
    file(STRINGS "${_divisi_venv_config}" _divisi_local_home
        REGEX "^home = /usr/local(/|$)")
    string(REPLACE ";" "\n" _divisi_runtime_config_text "${_divisi_runtime_config_lines}")
    string(APPEND _divisi_runtime_config_text "\n")

    set(divisi_python_runtime_dir "${_divisi_python_build_root}/python-runtime")
    set(_divisi_runtime_bin "${divisi_python_runtime_dir}/bin")
    if(IS_SYMLINK "${divisi_python_runtime_dir}" OR IS_SYMLINK "${_divisi_runtime_bin}")
        message(FATAL_ERROR "Refusing to stage Python runtime through a symlink path.")
    endif()
    file(MAKE_DIRECTORY "${_divisi_runtime_bin}")
    set(_divisi_runtime_python "${_divisi_runtime_bin}/python")
    if(IS_SYMLINK "${_divisi_runtime_python}")
        file(READ_SYMLINK "${_divisi_runtime_python}" _divisi_current_python)
        if(NOT "${_divisi_current_python}" STREQUAL "${divisi_python_base_executable}")
            file(REMOVE "${_divisi_runtime_python}")
        endif()
    elseif(EXISTS "${_divisi_runtime_python}")
        message(FATAL_ERROR "Refusing to replace a non-symlink Python runtime path.")
    endif()
    if(NOT EXISTS "${_divisi_runtime_python}")
        file(CREATE_LINK "${divisi_python_base_executable}" "${_divisi_runtime_python}"
            SYMBOLIC RESULT _divisi_link_status)
        if(NOT _divisi_link_status STREQUAL "0")
            message(FATAL_ERROR "Could not stage Python runtime symlink: ${_divisi_link_status}")
        endif()
    endif()
    set(_divisi_runtime_config "${divisi_python_runtime_dir}/pyvenv.cfg")
    if(IS_SYMLINK "${_divisi_runtime_config}")
        message(FATAL_ERROR "Refusing to replace a symlink Python runtime configuration.")
    endif()
    file(WRITE "${_divisi_runtime_config}" "${_divisi_runtime_config_text}")

    # Stage the SDK only for the Agent product; ordinary C++ and test-only builds
    # do not acquire an application Python runtime.
    set(divisi_python_root "${_divisi_python_build_root}/python")
    set(divisi_python_build_root "${_divisi_python_build_root}")
    file(MAKE_DIRECTORY "${divisi_python_root}/divisi")
    foreach(module IN ITEMS __init__ __main__ sdk cli mcp)
        configure_file("${PROJECT_SOURCE_DIR}/python/divisi/${module}.py"
            "${divisi_python_root}/divisi/${module}.py" COPYONLY)
    endforeach()

    target_compile_definitions(divisi_script PRIVATE DIVISI_SCRIPT_PYTHON=1)
    target_compile_definitions(divisi-cli PRIVATE DIVISI_AGENT_RUNTIME_ENABLED=1)
    if(BUILD_TESTING)
        set_property(SOURCE tests/script.cpp tests/authorized_jobs.cpp APPEND PROPERTY COMPILE_DEFINITIONS
            DIVISI_SCRIPT_PYTHON=1)
    endif()

    set(_divisi_install_metadata TRUE)
    foreach(_required IN ITEMS
            "home = /usr/"
            "implementation = CPython"
            "version_info = "
            "include-system-site-packages = false"
            "uv = ")
        string(FIND "${_divisi_runtime_config_text}" "${_required}" _required_index)
        if(_required_index EQUAL -1)
            set(_divisi_install_metadata FALSE)
        endif()
    endforeach()
    if(_divisi_local_home)
        set(_divisi_install_metadata FALSE)
    endif()
    if(divisi_python_base_executable MATCHES "^/usr/" AND
       NOT divisi_python_base_executable MATCHES "^/usr/local(/|$)" AND
       _divisi_install_metadata)
        set(divisi_python_installable ON)
        install(FILES "${_divisi_runtime_config}" DESTINATION "libexec/divisi/python")
        install(FILES "${_divisi_runtime_python}" DESTINATION "libexec/divisi/python/bin")
        install(DIRECTORY "${PROJECT_SOURCE_DIR}/python/divisi"
            DESTINATION "share/divisi/python"
            FILES_MATCHING PATTERN "*.py")
        install(FILES "${PROJECT_SOURCE_DIR}/examples/drop.py"
            DESTINATION "share/divisi/examples")
    else()
        install(CODE [=[
message(FATAL_ERROR
    "Refusing Agent installation: this build does not use a uv venv backed by trusted distro Python under /usr (not /usr/local). "
    "The development Agent/MCP CLI remains usable, but its Python runtime must not be installed with workstation paths. "
    "Create a separate system-backed venv with `uv venv --python /usr/bin/python3 --no-managed-python .venv-distro`, "
    "then reconfigure with -DDIVISI_PYTHON_EXECUTABLE=<absolute-path-to-.venv-distro/bin/python>.")
]=])
    endif()
endif()
