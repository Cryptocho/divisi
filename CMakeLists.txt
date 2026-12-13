cmake_minimum_required(VERSION 3.25)
project(Divisi VERSION 0.1.0 LANGUAGES CXX)

option(DIVISI_BUILD_DESKTOP "Build the Qt Quick Divisi desktop" OFF)
option(DIVISI_BUILD_AGENT "Build the local Agent service and SDK integration" OFF)
if(DIVISI_BUILD_DESKTOP OR DIVISI_BUILD_AGENT)
    message(FATAL_ERROR
        "Desktop and Agent integration are not implemented in P0. Use the headless preset.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
include(cmake/Dependencies.cmake)

function(divisi_target_options target)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

function(divisi_library name)
    add_library(divisi_${name} STATIC ${ARGN})
    add_library(divisi::${name} ALIAS divisi_${name})
    target_include_directories(divisi_${name} PUBLIC "${PROJECT_SOURCE_DIR}/include")
    target_compile_features(divisi_${name} PUBLIC cxx_std_23)
    divisi_target_options(divisi_${name})
endfunction()

divisi_library(model src/model/model.cpp src/model/json.cpp)
target_link_libraries(divisi_model PUBLIC nlohmann_json::nlohmann_json)

divisi_library(synth src/synth/synth.cpp)
divisi_library(effects src/effects/effects.cpp)

divisi_library(engine src/engine/engine.cpp)
target_link_libraries(divisi_engine PUBLIC divisi::model PRIVATE divisi::synth divisi::effects)

divisi_library(demo src/demo/demo.cpp)
target_link_libraries(divisi_demo PUBLIC divisi::model)

divisi_library(media src/media/media.cpp)
target_link_libraries(divisi_media PUBLIC divisi::engine PRIVATE PkgConfig::SndFile)

divisi_library(pipewire src/pipewire/pipewire.cpp)
target_link_libraries(divisi_pipewire PRIVATE PkgConfig::PipeWire Threads::Threads)

add_library(divisi_cli_options STATIC app/cli/options.cpp)
divisi_target_options(divisi_cli_options)

add_executable(divisi-cli
    app/cli/main.cpp app/cli/project.cpp app/cli/playback.cpp
    app/cli/audio.cpp
)
target_link_libraries(divisi-cli PRIVATE
    divisi_cli_options divisi::demo divisi::media divisi::pipewire Threads::Threads)
divisi_target_options(divisi-cli)

include(cmake/ClangTidy.cmake)
divisi_add_tidy(
    divisi_model divisi_synth divisi_effects divisi_engine divisi_demo divisi_media
    divisi_pipewire divisi_cli_options divisi-cli
)

if(BUILD_TESTING)
    add_executable(divisi-tests
        tests/main.cpp
        tests/model.cpp
        tests/synth.cpp
        tests/effects.cpp
        tests/engine.cpp
        tests/demo.cpp
        tests/media.cpp
        tests/pipewire.cpp
        app/cli/options_test.cpp
    )
    target_include_directories(divisi-tests PRIVATE "${PROJECT_SOURCE_DIR}/app/cli")
    target_link_libraries(divisi-tests PRIVATE
        doctest::doctest divisi::model divisi::synth divisi::effects divisi::engine
        divisi::demo divisi::media divisi::pipewire divisi_cli_options Threads::Threads
    )
    divisi_target_options(divisi-tests)
    add_test(NAME unit COMMAND divisi-tests "--test-case-exclude=PipeWire*")
    add_test(NAME cli.help COMMAND divisi-cli --help)
    add_test(NAME cli.offline COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        "-DDIVISI_TEST_PARENT=${CMAKE_CURRENT_BINARY_DIR}/Testing"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunCliSmoke.cmake")
    set_tests_properties(cli.offline PROPERTIES TIMEOUT 60)
    find_program(DIVISI_BASH NAMES bash REQUIRED)
    add_test(NAME pipewire.private COMMAND
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "$<TARGET_FILE:divisi-tests>" "--test-case=PipeWire*")
    set_tests_properties(pipewire.private PROPERTIES LABELS "pipewire;isolated" TIMEOUT 30)
    add_test(NAME cli.play.private COMMAND
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "${CMAKE_COMMAND}" "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunCliPipeWireSmoke.cmake")
    set_tests_properties(cli.play.private PROPERTIES LABELS "pipewire;isolated" TIMEOUT 30)
endif()
