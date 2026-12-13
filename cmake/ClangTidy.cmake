function(divisi_add_tidy)
    if(NOT CMAKE_EXPORT_COMPILE_COMMANDS OR NOT CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        message(STATUS "Divisi tidy target unavailable: configure with a compile_commands.json generator (e.g. preset headless)")
        return()
    endif()

    find_program(DIVISI_CLANG_TIDY NAMES clang-tidy clang-tidy-23)
    find_program(DIVISI_RUN_CLANG_TIDY NAMES run-clang-tidy run-clang-tidy-23 run-clang-tidy.py)
    if(NOT DIVISI_CLANG_TIDY OR NOT DIVISI_RUN_CLANG_TIDY)
        message(STATUS "Divisi tidy target unavailable: clang-tidy and run-clang-tidy were not both found")
        return()
    endif()

    # Use explicit production target sources rather than every compile database entry.
    # In particular, CTest fixtures and Qt's generated translation units are not scanned.
    set(source_filters)
    foreach(target IN LISTS ARGN)
        get_target_property(sources "${target}" SOURCES)
        get_target_property(target_directory "${target}" SOURCE_DIR)
        foreach(source IN LISTS sources)
            if(source MATCHES "\\$<" OR NOT source MATCHES "\\.(cpp|cc|cxx)$")
                continue()
            endif()
            get_source_file_property(generated "${source}" TARGET_DIRECTORY "${target}" GENERATED)
            if(generated)
                continue()
            endif()
            cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${target_directory}" NORMALIZE)
            string(REGEX REPLACE [[([][+.*()^$?|\])]] [[\\\1]] escaped "${source}")
            list(APPEND source_filters "^${escaped}$")
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES source_filters)
    if(NOT source_filters)
        message(FATAL_ERROR "The Divisi tidy target needs at least one production C++ source")
    endif()

    set(tidy_driver_args)
    if(DIVISI_BUILD_DESKTOP AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # Some system Qt builds propagate this GCC-only code-generation option.
        # Remove it from analysis commands, not from the actual Qt build.
        execute_process(COMMAND "${DIVISI_RUN_CLANG_TIDY}" --help
            OUTPUT_VARIABLE tidy_usage ERROR_QUIET)
        if(tidy_usage MATCHES "-removed-arg")
            list(APPEND tidy_driver_args "-removed-arg=-mno-direct-extern-access")
        endif()
    endif()

    string(REGEX REPLACE [[([][+.*()^$?|\])]] [[\\\1]] root_pattern "${PROJECT_SOURCE_DIR}")
    add_custom_target(tidy
        COMMAND "${DIVISI_RUN_CLANG_TIDY}" -j 2 -quiet
            "-clang-tidy-binary=${DIVISI_CLANG_TIDY}"
            "-config-file=${PROJECT_SOURCE_DIR}/.clang-tidy"
            "-header-filter=^${root_pattern}/(include/divisi|src|app)/"
            -p "${PROJECT_BINARY_DIR}" ${tidy_driver_args} ${source_filters}
        COMMENT "Checking Divisi production C++ with clang-tidy (2 jobs; no fixes)"
        USES_TERMINAL
        VERBATIM
    )
endfunction()
