cmake_minimum_required(VERSION 3.25)
project(Divisi VERSION 0.1.0 LANGUAGES CXX)

option(DIVISI_BUILD_DESKTOP "Build the Qt Quick Divisi desktop" OFF)
option(DIVISI_BUILD_AGENT "Enable the Python SDK, gateway CLI and MCP tooling" OFF)
option(DIVISI_DEV_BRIDGE "Enable the opt-in desktop development test bridge" OFF)
option(DIVISI_BUILD_PRODUCTION_TESTS "Build and register opt-in production acceptance tests" OFF)
if(DIVISI_DEV_BRIDGE AND NOT DIVISI_BUILD_DESKTOP)
    message(FATAL_ERROR "DIVISI_DEV_BRIDGE requires DIVISI_BUILD_DESKTOP.")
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

include(cmake/Model.cmake)
divisi_add_model_target()

divisi_library(synth
    src/synth/synth.cpp src/synth/synth_parameters.cpp src/synth/synth_modulation.cpp
    src/synth/synth_wavetable.cpp src/synth/synth_voice.cpp)
divisi_library(modular src/synth/modular.cpp)

divisi_library(effects src/effects/effects.cpp src/effects/mastering.cpp)
target_link_libraries(divisi_synth PRIVATE divisi::effects)
target_link_libraries(divisi_synth PUBLIC divisi::catalog_metadata)
target_link_libraries(divisi_effects PUBLIC divisi::catalog_metadata)

divisi_library(sampler src/sampler/sampler.cpp src/sampler/kit.cpp)
target_link_libraries(divisi_sampler PUBLIC divisi::catalog_metadata)

divisi_library(audition src/audition/audition.cpp)

divisi_library(script src/script/script.cpp)
target_include_directories(divisi_script PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(divisi_script PUBLIC nlohmann_json::nlohmann_json)

divisi_library(faust_lab src/faust_lab/faust_lab.cpp)
target_link_libraries(divisi_faust_lab PUBLIC nlohmann_json::nlohmann_json PRIVATE OpenSSL::Crypto)
add_executable(divisi-faust-supervisor src/faust_lab/supervisor.cpp)
divisi_target_options(divisi-faust-supervisor)
add_dependencies(divisi_faust_lab divisi-faust-supervisor)

divisi_library(catalog src/commands/catalog.cpp)
target_link_libraries(divisi_catalog PUBLIC nlohmann_json::nlohmann_json
    divisi::catalog_metadata PRIVATE
    divisi::synth divisi::effects divisi::sampler divisi::modular)

divisi_library(modular_codec src/commands/modular_codec.cpp)
target_link_libraries(divisi_modular_codec PUBLIC
    divisi::modular nlohmann_json::nlohmann_json)

divisi_library(freeze src/model/freeze.cpp)
target_link_libraries(divisi_freeze PUBLIC divisi::model PRIVATE
    divisi::catalog divisi::modular_codec OpenSSL::Crypto)

divisi_library(external_dependencies src/model/external_dependencies.cpp)
target_link_libraries(divisi_external_dependencies PUBLIC divisi::model PRIVATE divisi::freeze)

divisi_library(engine src/engine/engine.cpp src/engine/engine_builder.cpp)
target_include_directories(divisi_engine SYSTEM PRIVATE "${DIVISI_POCKETFFT_INCLUDE_DIR}")
target_link_libraries(divisi_engine PUBLIC divisi::model PRIVATE divisi::freeze
    divisi::modular divisi::modular_codec divisi::synth divisi::effects divisi::sampler divisi::catalog)

divisi_library(demo src/demo/demo.cpp)
target_link_libraries(divisi_demo PUBLIC divisi::model)

divisi_library(media src/media/media.cpp src/media/elastic.cpp)
target_link_libraries(divisi_media PUBLIC divisi::engine PRIVATE PkgConfig::SndFile OpenSSL::Crypto Threads::Threads)

divisi_library(pipewire src/pipewire/pipewire.cpp src/pipewire/midi.cpp src/pipewire/audio_input.cpp)
target_link_libraries(divisi_pipewire PRIVATE PkgConfig::PipeWire Threads::Threads)

divisi_library(commands src/commands/commands.cpp)
target_link_libraries(divisi_commands PUBLIC divisi::model PRIVATE divisi::catalog divisi::modular_codec)

divisi_library(journal src/journal/journal.cpp src/journal/pack.cpp)
target_link_libraries(divisi_journal PUBLIC divisi::model PRIVATE
    divisi::catalog ${divisi_sqlite_target} OpenSSL::Crypto LibArchive::LibArchive PkgConfig::Zstd Threads::Threads)

divisi_library(history src/history/history.cpp)
target_link_libraries(divisi_history PUBLIC divisi::model)

divisi_library(take src/take/take.cpp)
target_link_libraries(divisi_take PUBLIC divisi::model)
divisi_library(recording src/recording/audio_take.cpp src/recording/audio_storage.cpp)
target_link_libraries(divisi_recording PRIVATE OpenSSL::Crypto nlohmann_json::nlohmann_json Threads::Threads)

divisi_library(analysis src/analysis/analysis.cpp src/analysis/reference_match.cpp)
target_include_directories(divisi_analysis SYSTEM PRIVATE "${DIVISI_POCKETFFT_INCLUDE_DIR}")
target_link_libraries(divisi_analysis PRIVATE Threads::Threads)

divisi_library(delivery src/delivery/delivery.cpp)
target_link_libraries(divisi_delivery PUBLIC divisi::media PRIVATE
    divisi::freeze divisi::external_dependencies)

# Session and Gateway consume independent revocable authority; the
# observation provider remains a higher layer.
divisi_library(authorized_jobs src/observation/authorized_jobs.cpp)
target_link_libraries(divisi_authorized_jobs PUBLIC divisi::model PRIVATE
    divisi::commands divisi::delivery divisi::external_dependencies divisi::script)

divisi_library(live
    src/live/live.cpp src/live/audio_capture.cpp src/live/midi_runtime.cpp)
target_link_libraries(divisi_live PUBLIC divisi::audition divisi::engine divisi::pipewire PRIVATE
    divisi::catalog divisi::freeze divisi::recording divisi::take Threads::Threads)

divisi_library(session
    src/session/session.cpp src/session/assets.cpp
    src/session/protocol.cpp src/session/protocol_edit.cpp src/session/protocol_history.cpp
    src/session/protocol_observation.cpp src/session/protocol_tap.cpp
    src/session/device_assets.cpp src/session/kit.cpp src/session/save_as.cpp
    src/session/audio_recording.cpp src/session/elastic_edit.cpp src/session/freeze_edit.cpp
    src/session/trial_lab.cpp)
target_link_libraries(divisi_session PUBLIC divisi::model PRIVATE
    divisi::authorized_jobs divisi::catalog divisi::commands divisi::demo divisi::engine
    divisi::external_dependencies divisi::freeze divisi::history divisi::journal
    divisi::live divisi::media divisi::analysis divisi::faust_lab divisi::recording divisi::sampler divisi::synth Threads::Threads OpenSSL::Crypto)
add_dependencies(divisi_session divisi-faust-supervisor)

divisi_library(observation_views src/observation/views.cpp)
target_link_libraries(divisi_observation_views PUBLIC divisi::analysis divisi::engine PRIVATE
    divisi::catalog PkgConfig::Cairo PkgConfig::PangoCairo)

divisi_library(observation
    src/observation/observation.cpp src/observation/rendering.cpp)
target_link_libraries(divisi_observation PUBLIC divisi::audition divisi::session PRIVATE
    divisi::analysis divisi::authorized_jobs divisi::engine
    divisi::external_dependencies divisi::freeze divisi::media
    divisi::observation_views OpenSSL::Crypto PkgConfig::Cairo PkgConfig::PangoCairo
    Threads::Threads)

divisi_library(gateway src/gateway/gateway.cpp)
target_link_libraries(divisi_gateway PUBLIC divisi::authorized_jobs divisi::session PRIVATE Threads::Threads)

add_library(divisi_cli_options STATIC app/cli/options.cpp)
divisi_target_options(divisi_cli_options)

add_executable(divisi-cli
    app/cli/main.cpp app/cli/project.cpp app/cli/playback.cpp
    app/cli/audio.cpp
    app/cli/agent.cpp
    app/cli/export.cpp
    app/cli/pack.cpp
)
target_link_libraries(divisi-cli PRIVATE
    divisi_cli_options divisi::demo divisi::delivery divisi::freeze divisi::journal divisi::media divisi::pipewire Threads::Threads)
target_include_directories(divisi-cli PRIVATE "${PROJECT_SOURCE_DIR}/src")
divisi_target_options(divisi-cli)

# Opt-in benchmark; it is neither a default build product nor a default test.
add_executable(divisi-performance EXCLUDE_FROM_ALL tests/performance/harness.cpp)
target_link_libraries(divisi-performance PRIVATE
    divisi::demo divisi::engine divisi::live divisi::media divisi::model
    divisi::observation divisi::pipewire Threads::Threads)
divisi_target_options(divisi-performance)

# Offline A06/A10 acceptance retains WAV/PNG artifacts for inspection.
add_executable(divisi-observation-acceptance EXCLUDE_FROM_ALL tests/production/observations.cpp)
target_link_libraries(divisi-observation-acceptance PRIVATE
    divisi::analysis divisi::audition divisi::delivery divisi::demo divisi::live
    divisi::media divisi::observation divisi::session PkgConfig::Cairo Threads::Threads)
divisi_target_options(divisi-observation-acceptance)

if(DIVISI_BUILD_AGENT OR
   (BUILD_TESTING AND (DIVISI_BUILD_PRODUCTION_TESTS OR DIVISI_DEV_BRIDGE)))
    include(cmake/PythonRuntime.cmake)
endif()
if(DIVISI_BUILD_DESKTOP)
    include(cmake/Desktop.cmake)
endif()
if(DIVISI_BUILD_AGENT)
    include(cmake/AgentTools.cmake)
endif()

install(TARGETS divisi-cli divisi-faust-supervisor RUNTIME DESTINATION "bin")
if(DIVISI_BUILD_DESKTOP)
    install(TARGETS divisi RUNTIME DESTINATION "bin")
endif()
set(divisi_production_targets
    divisi_catalog_metadata divisi_model divisi_synth divisi_modular divisi_effects divisi_engine divisi_freeze divisi_external_dependencies
    divisi_modular_codec divisi_demo divisi_media
    divisi_audition divisi_script divisi_faust_lab
    divisi_sampler divisi_catalog divisi_pipewire divisi_commands divisi_journal divisi_history divisi_take divisi_recording divisi_analysis divisi_delivery divisi_live
    divisi_authorized_jobs divisi_session divisi_observation_views divisi_observation
    divisi_gateway divisi_cli_options divisi-cli)
list(APPEND divisi_production_targets divisi-faust-supervisor)
if(DIVISI_BUILD_DESKTOP)
    list(APPEND divisi_production_targets divisi divisi_desktop_timeline)
endif()
if(TARGET divisi_debug_bridge)
    list(APPEND divisi_production_targets divisi_debug_bridge)
endif()
include(cmake/ClangTidy.cmake)
divisi_add_tidy(${divisi_production_targets})

if(BUILD_TESTING)
    add_executable(divisi-tests
        tests/main.cpp
        tests/model.cpp
        tests/p4_freeze.cpp
        tests/synth.cpp
        tests/synth_modulation.cpp
        tests/synth_production.cpp
        tests/r2_midivoices.cpp
        tests/sampler.cpp
        tests/kit.cpp
        tests/effects.cpp
        tests/p4_mastering.cpp
        tests/p4_modular.cpp
        tests/p3_lookahead.cpp
        tests/engine.cpp
        tests/p4_sound.cpp
        tests/p4_faust_lab.cpp
        tests/r2_midirender.cpp
        tests/demo.cpp
        tests/media.cpp
        tests/pipewire.cpp
        tests/r2_midiout.cpp
        tests/pipewire/midi.cpp
        tests/commands.cpp
        tests/commands_catalog.cpp
        tests/p4_catalog.cpp
        tests/commands_p2.cpp
        tests/journal.cpp
        tests/pack.cpp
        tests/history.cpp
        tests/p3_clock.cpp
        tests/p3_engine_clock.cpp
        tests/p3_live_clock.cpp
        tests/p3_session_clock.cpp
        tests/p3_io_clock.cpp
        tests/p3_time_ops.cpp
        tests/p3_elastic.cpp
        tests/p3_audio_take.cpp
        tests/p3_audio_storage.cpp
        tests/p3_latency_param.cpp
        tests/p3_pdc.cpp
        tests/p3_pdc_kernel.cpp
        tests/p3_feature_codec.cpp
        tests/p3_feature_history.cpp
        tests/p3_feature_io.cpp
        tests/p3_freeze_dependencies.cpp
        tests/p3_freeze_edit.cpp
        tests/p3_pdc_live.cpp
        tests/p3_pdc_media.cpp
        tests/p3_pdc_observe.cpp
        tests/p3_freeze_alignment.cpp
        tests/p3_frozen_kernel.cpp
        tests/r2_mididata.cpp
        tests/live.cpp
        tests/p3_capture.cpp
        tests/r2_midiperform.cpp
        tests/pipewire/audio_input.cpp
        tests/pipewire/live_audio_capture.cpp
        tests/take.cpp
        tests/analysis.cpp
        tests/p4_reference_match.cpp
        tests/audition.cpp
        tests/script.cpp
        tests/delivery.cpp
        tests/session.cpp
        tests/p5_binding.cpp
        tests/p5_storage.cpp
        tests/p5_recovery.cpp
        tests/p5_missing.cpp
        tests/p3_audio_recording.cpp
        tests/p3_elastic_edit.cpp
        tests/r2_touch.cpp
        tests/r2_revert.cpp
        tests/r2_drag.cpp
        tests/r2_scope.cpp
        tests/authorized_jobs.cpp
        tests/observation.cpp
        tests/observation_views.cpp
        tests/gateway.cpp
        app/cli/project.cpp
        app/cli/options_test.cpp
    )
    target_include_directories(divisi-tests PRIVATE "${PROJECT_SOURCE_DIR}/app/cli")
    target_link_libraries(divisi-tests PRIVATE
        doctest::doctest divisi::model divisi::freeze divisi::external_dependencies
        divisi::synth divisi::modular divisi::modular_codec divisi::effects divisi::engine
        divisi::demo divisi::media divisi::pipewire PkgConfig::PipeWire divisi_cli_options Threads::Threads
        divisi::commands divisi::journal divisi::history divisi::live
        divisi::authorized_jobs divisi::session divisi::observation divisi::observation_views divisi::gateway
        divisi::audition divisi::script divisi::faust_lab
        divisi::analysis divisi::sampler divisi::catalog divisi::delivery divisi::take
        PkgConfig::Cairo LibArchive::LibArchive OpenSSL::Crypto ${divisi_sqlite_target}
        divisi::recording
    )
    divisi_target_options(divisi-tests)
    add_dependencies(divisi-tests divisi-faust-supervisor)
    if(TARGET divisi-p5-fixture-cli)
        add_dependencies(divisi-tests divisi-p5-fixture-cli)
    endif()
    add_executable(divisi-p4-trial tests/p4_trial.cpp)
    target_link_libraries(divisi-p4-trial PRIVATE
        divisi::session divisi::media divisi::journal divisi::faust_lab Threads::Threads)
    divisi_target_options(divisi-p4-trial)
    add_dependencies(divisi-p4-trial divisi-faust-supervisor)
    add_test(NAME p4.trial COMMAND "${CMAKE_COMMAND}" -E env
        --unset=GIT_PAT "$<TARGET_FILE:divisi-p4-trial>")
    set_tests_properties(p4.trial PROPERTIES LABELS "unit;headless;p4;trial" TIMEOUT 180 SKIP_RETURN_CODE 77)
    add_test(NAME unit COMMAND divisi-tests
        "--test-case-exclude=PipeWire*,TimelineClock*,P3 time ops:*,P3 elastic:*,P3 audio storage:*,P3 elastic edit:*,p3_audio_take_*,p3-audio-recording*,*P3 PDC kernel*")
    add_test(NAME p3.clock COMMAND divisi-tests "--test-case=TimelineClock*")
    set_tests_properties(p3.clock PROPERTIES LABELS "unit;headless;clock" TIMEOUT 30
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.time_ops COMMAND divisi-tests "--test-case=P3 time ops:*")
    set_tests_properties(p3.time_ops PROPERTIES LABELS "unit;headless;time" TIMEOUT 30
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.elastic COMMAND divisi-tests "--test-case=P3 elastic:*")
    set_tests_properties(p3.elastic PROPERTIES LABELS "unit;headless;elastic" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.audio_take COMMAND divisi-tests "--test-case=p3_audio_take_*")
    set_tests_properties(p3.audio_take PROPERTIES LABELS "unit;headless;recording" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.audio_storage COMMAND divisi-tests "--test-case=P3 audio storage:*")
    set_tests_properties(p3.audio_storage PROPERTIES LABELS "unit;headless;recording" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.audio-recording COMMAND divisi-tests "--test-case=p3-audio-recording*")
    set_tests_properties(p3.audio-recording PROPERTIES LABELS "unit;headless;recording" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.elastic_edit COMMAND divisi-tests "--test-case=P3 elastic edit:*")
    set_tests_properties(p3.elastic_edit PROPERTIES LABELS "unit;headless;elastic" TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p3.pdc_kernel COMMAND divisi-tests "--test-case=*P3 PDC kernel*")
    set_tests_properties(p3.pdc_kernel PROPERTIES LABELS "unit;headless;pdc" TIMEOUT 30
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.modular COMMAND divisi-tests "--test-case=modular*")
    set_tests_properties(p4.modular PROPERTIES LABELS "unit;headless;p4" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.mastering COMMAND divisi-tests "--test-case=Mastering*")
    set_tests_properties(p4.mastering PROPERTIES LABELS "unit;headless;p4" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.reference COMMAND divisi-tests
        "--test-case=Reference*,Silence and short selections *")
    set_tests_properties(p4.reference PROPERTIES LABELS "unit;headless;p4;analysis" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.catalog COMMAND divisi-tests "--test-case=P4 catalog:*")
    set_tests_properties(p4.catalog PROPERTIES LABELS "unit;headless;p4;catalog" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.freeze COMMAND divisi-tests "--test-case=P4 freeze:*")
    set_tests_properties(p4.freeze PROPERTIES LABELS "unit;headless;p4;freeze" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.sound COMMAND divisi-tests "--test-case=*[p4][sound]")
    set_tests_properties(p4.sound PROPERTIES LABELS "unit;headless;p4;sound" TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p4.faust_lab COMMAND divisi-tests "--test-case=P4 Faust lab:*")
    set_tests_properties(p4.faust_lab PROPERTIES LABELS "unit;headless;p4;faust" TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p5.storage COMMAND divisi-tests "--test-case=P5 storage:*")
    set_tests_properties(p5.storage PROPERTIES LABELS "unit;headless;p5;storage" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p5.recovery COMMAND divisi-tests "--test-case=P5 recovery:*")
    set_tests_properties(p5.recovery PROPERTIES LABELS "unit;headless;p5;recovery" TIMEOUT 90
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p5.binding COMMAND divisi-tests "--test-case=*[p5_binding]")
    set_tests_properties(p5.binding PROPERTIES LABELS "unit;headless;p5;binding" TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME p5.missing COMMAND divisi-tests "--test-case=P5 missing device:*")
    set_tests_properties(p5.missing PROPERTIES LABELS "unit;headless;p5;missing-device" TIMEOUT 90
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    if(DIVISI_BUILD_PRODUCTION_TESTS)
        set_property(TARGET divisi-observation-acceptance PROPERTY EXCLUDE_FROM_ALL FALSE)
        add_test(NAME production.observations COMMAND divisi-observation-acceptance)
        set_tests_properties(production.observations PROPERTIES
            LABELS "production;headless;observations"
            TIMEOUT 240
            WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
        add_executable(divisi-p4-duo-acceptance tests/p4_duo.cpp)
        target_link_libraries(divisi-p4-duo-acceptance PRIVATE
            divisi::gateway divisi::observation divisi::session divisi::live Threads::Threads)
        divisi_target_options(divisi-p4-duo-acceptance)
        add_test(NAME production.p4_duo COMMAND "${CMAKE_COMMAND}" -E env
            --unset=GIT_PAT "PYTHONNOUSERSITE=1" "PYTHONDONTWRITEBYTECODE=1"
            "$<TARGET_FILE:divisi-p4-duo-acceptance>"
            --python "${divisi_python_candidate}"
            --driver "${PROJECT_SOURCE_DIR}/tests/production/p4_duo.py"
            --python-root "${PROJECT_SOURCE_DIR}/python")
        set_tests_properties(production.p4_duo PROPERTIES
            LABELS "production;headless;integration;p4;isolated"
            TIMEOUT 360
            WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    endif()
    add_test(NAME cli.help COMMAND divisi-cli --help)
    add_test(NAME install.layout COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_CMAKE_COMMAND=${CMAKE_COMMAND}"
        "-DDIVISI_BUILD_DIR=${PROJECT_BINARY_DIR}"
        "-DDIVISI_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
        "-DDIVISI_HAS_DESKTOP=${DIVISI_BUILD_DESKTOP}"
        "-DDIVISI_HAS_AGENT=${DIVISI_BUILD_AGENT}"
        "-DDIVISI_AGENT_INSTALLABLE=${divisi_python_installable}"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunInstallSmoke.cmake")
    set_tests_properties(install.layout PROPERTIES LABELS "install;headless" TIMEOUT 60)
    add_test(NAME cli.offline COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        "-DDIVISI_TEST_PARENT=${CMAKE_CURRENT_BINARY_DIR}/Testing"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunCliSmoke.cmake")
    set_tests_properties(cli.offline PROPERTIES TIMEOUT 60)
    add_test(NAME cli.snapshot COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        "-DDIVISI_TEST_PARENT=${CMAKE_CURRENT_BINARY_DIR}/Testing"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunSnapshotSmoke.cmake")
    set_tests_properties(cli.snapshot PROPERTIES TIMEOUT 45)
    add_test(NAME cli.production COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        "-DDIVISI_TEST_PARENT=${CMAKE_CURRENT_BINARY_DIR}/Testing"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunProductionCliSmoke.cmake")
    set_tests_properties(cli.production PROPERTIES LABELS "headless;delivery" TIMEOUT 90)
    find_program(DIVISI_BASH NAMES bash REQUIRED)
    add_executable(divisi-midi-sender tests/pipewire/midi_sender.cpp)
    target_link_libraries(divisi-midi-sender PRIVATE PkgConfig::PipeWire Threads::Threads)
    divisi_target_options(divisi-midi-sender)
    add_executable(divisi-test-audio-sender tests/pipewire/audio_sender.cpp)
    set_target_properties(divisi-test-audio-sender PROPERTIES OUTPUT_NAME divisi-audio-sender)
    target_link_libraries(divisi-test-audio-sender PRIVATE PkgConfig::PipeWire Threads::Threads)
    divisi_target_options(divisi-test-audio-sender)
    add_dependencies(divisi-tests divisi-midi-sender divisi-test-audio-sender)
    add_test(NAME pipewire.private COMMAND
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "$<TARGET_FILE:divisi-tests>" "--test-case=PipeWire*" "--test-case-exclude=PipeWireMidi*,PipeWireAudioCapture*")
    set_tests_properties(pipewire.private PROPERTIES LABELS "pipewire;isolated" TIMEOUT 30)
    add_test(NAME pipewire.audio.capture.private COMMAND
        "${CMAKE_COMMAND}" -E env "DIVISI_PRIVATE_AUDIO_SENDER=$<TARGET_FILE:divisi-test-audio-sender>"
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "$<TARGET_FILE:divisi-tests>" "--test-case=PipeWireAudioCapture*")
    set_tests_properties(pipewire.audio.capture.private PROPERTIES LABELS "pipewire;audio;isolated" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME pipewire.midi.private COMMAND
        "${CMAKE_COMMAND}" -E env "DIVISI_PRIVATE_MIDI_SENDER=$<TARGET_FILE:divisi-midi-sender>"
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "$<TARGET_FILE:divisi-tests>" "--test-case=PipeWireMidi*")
    set_tests_properties(pipewire.midi.private PROPERTIES LABELS "pipewire;midi;isolated" TIMEOUT 45
        FAIL_REGULAR_EXPRESSION "test cases: *0 ")
    add_test(NAME cli.play.private COMMAND
        "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/pipewire/run-private.sh"
        "${CMAKE_COMMAND}" "-DDIVISI_CLI=$<TARGET_FILE:divisi-cli>"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunCliPipeWireSmoke.cmake")
    set_tests_properties(cli.play.private PROPERTIES LABELS "pipewire;isolated" TIMEOUT 30)
    divisi_library(plugin_host_test
        src/plugin_host/plugin_host.cpp
        src/plugin_host/worker_protocol.cpp)
    target_include_directories(divisi_plugin_host_test PRIVATE
        "${PROJECT_SOURCE_DIR}/src/plugin_host")
    target_link_libraries(divisi_plugin_host_test PRIVATE Threads::Threads)

    add_executable(divisi-plugin-host-test-worker
        src/plugin_host/worker_main.cpp
        src/plugin_host/worker_protocol.cpp)
    target_include_directories(divisi-plugin-host-test-worker PRIVATE
        "${PROJECT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/src/plugin_host")
    target_link_libraries(divisi-plugin-host-test-worker PRIVATE Threads::Threads)
    divisi_target_options(divisi-plugin-host-test-worker)

    add_executable(divisi-p5-host tests/p5_host.cpp)
    target_link_libraries(divisi-p5-host PRIVATE divisi::plugin_host_test Threads::Threads)
    divisi_target_options(divisi-p5-host)

    add_executable(divisi-plugin-host-smoke src/plugin_host/plugin_host_smoke.cpp)
    target_link_libraries(divisi-plugin-host-smoke PRIVATE divisi::plugin_host_test Threads::Threads)
    divisi_target_options(divisi-plugin-host-smoke)

    set(_plugin_host_test_dir "${CMAKE_CURRENT_BINARY_DIR}/plugin-host-test")
    set_target_properties(divisi-plugin-host-test-worker divisi-p5-host divisi-plugin-host-smoke
        PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_plugin_host_test_dir}")
    add_dependencies(divisi-p5-host divisi-plugin-host-test-worker)
    add_dependencies(divisi-plugin-host-smoke divisi-plugin-host-test-worker)

    add_test(NAME p5.plugin_host COMMAND "${CMAKE_COMMAND}" -E env
        --unset=GIT_PAT "$<TARGET_FILE:divisi-p5-host>")
    set_tests_properties(p5.plugin_host PROPERTIES
        LABELS "headless;isolated;p5;plugin-host"
        TIMEOUT 300
        RUN_SERIAL TRUE
        WORKING_DIRECTORY "${_plugin_host_test_dir}")
    add_test(NAME p5.plugin_host.smoke COMMAND "${CMAKE_COMMAND}" -E env
        --unset=GIT_PAT "$<TARGET_FILE:divisi-plugin-host-smoke>")
    set_tests_properties(p5.plugin_host.smoke PROPERTIES
        LABELS "headless;isolated;p5;plugin-host"
        TIMEOUT 120
        RUN_SERIAL TRUE
        WORKING_DIRECTORY "${_plugin_host_test_dir}")
endif()
