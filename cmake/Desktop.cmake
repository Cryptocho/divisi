set(divisi_qt_components Core Gui Qml Quick QuickControls2 QuickDialogs2 QuickLayouts QuickShapes Svg)
if(DIVISI_DEV_BRIDGE)
    list(APPEND divisi_qt_components Network Test)
endif()
find_package(Qt6 6.6 REQUIRED COMPONENTS ${divisi_qt_components})

include("${CMAKE_CURRENT_LIST_DIR}/TimelineCanvas.cmake")
add_library(divisi_desktop_timeline STATIC
    ${divisi_timeline_canvas_sources}
    app/desktop/timeline/timeline_qml.cpp
    app/desktop/timeline/timeline_qml.hpp
)
set_target_properties(divisi_desktop_timeline PROPERTIES AUTOMOC ON)
target_link_libraries(divisi_desktop_timeline PUBLIC Qt6::Core Qt6::Gui Qt6::Quick divisi::model PRIVATE Qt6::Qml)
divisi_target_options(divisi_desktop_timeline)

add_executable(divisi
    app/desktop/main.cpp
    app/desktop/studio_controller.cpp
    app/desktop/studio_controller.hpp
    app/desktop/delivery_controller.cpp
    app/desktop/delivery_controller.hpp
    app/desktop/access_controller.cpp
    app/desktop/access_controller.hpp
    app/desktop/review_controller.cpp
    app/desktop/review_controller.hpp
    app/desktop/audio_workspace.cpp
    app/desktop/audio_workspace.hpp
    app/desktop/freeze_workspace.cpp
    app/desktop/freeze_workspace.hpp
    app/desktop/trial_workspace.cpp
    app/desktop/trial_workspace.hpp
    app/desktop/studio_trials.cpp
    app/desktop/studio_trials.hpp
    app/desktop/studio_review.cpp
    app/desktop/studio_review.hpp
)
set_target_properties(divisi PROPERTIES AUTOMOC ON)
target_link_libraries(divisi PRIVATE
    Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2
    Qt6::QuickDialogs2 Qt6::QuickLayouts Qt6::QuickShapes Qt6::Svg divisi_desktop_timeline
    divisi::audition divisi::authorized_jobs divisi::commands divisi::delivery
    divisi::demo divisi::effects divisi::gateway
    divisi::journal divisi::live divisi::media divisi::observation divisi::pipewire
    divisi::external_dependencies divisi::sampler divisi::script
    divisi::session divisi::synth divisi::take divisi::recording
)
divisi_target_options(divisi)
add_dependencies(divisi divisi-faust-supervisor)

qt_add_resources(divisi studio_surface
    PREFIX "/"
    BASE "${PROJECT_SOURCE_DIR}"
    FILES
        app/desktop/qml/Main.qml
        app/desktop/qml/Entry.qml
        app/desktop/qml/AccessActivity.qml
        app/desktop/qml/AccessPanel.qml
        app/desktop/qml/AccessScope.qml
        app/desktop/qml/AnalysisPanel.qml
        app/desktop/qml/AnalysisPicker.qml
        app/desktop/qml/AnalysisReadouts.qml
        app/desktop/qml/AnalysisSources.qml
        app/desktop/qml/AnalysisViewer.qml
        app/desktop/qml/AudioEditor.qml
        app/desktop/qml/AudioRecordPanel.qml
        app/desktop/qml/AudioWaveform.qml
        app/desktop/qml/AutomationCurve.qml
        app/desktop/qml/AutomationPanel.qml
        app/desktop/qml/AutomationPoint.qml
        app/desktop/qml/ChangeLabels.js
        app/desktop/qml/Collaboration.qml
        app/desktop/qml/CompareMember.qml
        app/desktop/qml/ComparePanel.qml
        app/desktop/qml/ComparePicker.qml
        app/desktop/qml/DeliveryArtifactOption.qml
        app/desktop/qml/DeliveryAssetChoice.qml
        app/desktop/qml/DeliveryPanel.qml
        app/desktop/qml/DeviceChain.qml
        app/desktop/qml/DeviceRack.qml
        app/desktop/qml/DisplayMenu.qml
        app/desktop/qml/DisplayProfiles.js
        app/desktop/qml/DockPopup.qml
        app/desktop/qml/EnvelopeScope.qml
        app/desktop/qml/FilterResponse.qml
        app/desktop/qml/Glyph.qml
        app/desktop/qml/Ink.qml
        app/desktop/qml/Knob.qml
        app/desktop/qml/LibraryPane.qml
        app/desktop/qml/LfoCurveEditor.qml
        app/desktop/qml/MergeTray.qml
        app/desktop/qml/ModularEditor.qml
        app/desktop/qml/MasteringEditor.qml
        app/desktop/qml/Mixer.qml
        app/desktop/qml/ModulationLink.qml
        app/desktop/qml/Pad.qml
        app/desktop/qml/PeakMeter.qml
        app/desktop/qml/PerformanceKeyboard.qml
        app/desktop/qml/PerformancePanel.qml
        app/desktop/qml/PhraseInspector.qml
        app/desktop/qml/PresetShelf.qml
        app/desktop/qml/ProductionDock.qml
        app/desktop/qml/ReviewDock.qml
        app/desktop/qml/TrialLab.qml
        app/desktop/qml/RoutePicker.qml
        app/desktop/qml/RouteSend.qml
        app/desktop/qml/RoutingPanel.qml
        app/desktop/qml/SampleField.qml
        app/desktop/qml/SampleWave.qml
        app/desktop/qml/SamplerPanel.qml
        app/desktop/qml/ShortcutEditor.qml
        app/desktop/qml/SourceActions.qml
        app/desktop/qml/SynthMatrix.qml
        app/desktop/qml/SynthPanel.qml
        app/desktop/qml/SynthPlot.qml
        app/desktop/qml/SynthWavetable.qml
        app/desktop/qml/FreezeDialog.qml
        app/desktop/qml/LatencyControl.qml
        app/desktop/qml/TempoMapEditor.qml
        app/desktop/qml/TrackHeaders.qml
        app/desktop/qml/Transport.qml
        app/desktop/qml/Style.js
        app/desktop/qml/StretchEditor.qml
        app/desktop/qml/divisi.svg
        app/desktop/timeline/Arrangement.qml
        app/desktop/timeline/PianoRoll.qml
)

if(BUILD_TESTING)
    find_program(DIVISI_XVFB_RUN NAMES xvfb-run REQUIRED)
    add_executable(divisi-tests-timeline tests/timeline_audio.cpp)
    target_link_libraries(divisi-tests-timeline PRIVATE divisi_desktop_timeline)
    divisi_target_options(divisi-tests-timeline)
    add_test(NAME desktop.timeline_audio COMMAND "${CMAKE_COMMAND}"
        "-DDIVISI_TIMELINE_TEST=$<TARGET_FILE:divisi-tests-timeline>"
        "-DDIVISI_TEST_PARENT=${CMAKE_CURRENT_BINARY_DIR}/Testing"
        "-DDIVISI_XVFB_RUN=${DIVISI_XVFB_RUN}"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunTimelineSmoke.cmake")
    set_tests_properties(desktop.timeline_audio PROPERTIES LABELS "desktop;isolated" TIMEOUT 35)
    add_executable(divisi-tests-editor-completion tests/desktop_editor_completion.cpp)
    set_target_properties(divisi-tests-editor-completion PROPERTIES AUTOMOC ON)
    target_link_libraries(divisi-tests-editor-completion PRIVATE
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2)
    divisi_target_options(divisi-tests-editor-completion)
    add_test(NAME desktop.editor_completion COMMAND "${CMAKE_COMMAND}" -E env
        --unset=GIT_PAT --unset=DISPLAY --unset=WAYLAND_DISPLAY --unset=XAUTHORITY
        "QT_QPA_PLATFORM=offscreen" "QT_QUICK_BACKEND=software"
        "QML_DISABLE_DISK_CACHE=1"
        "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/Testing/editor-completion/config"
        "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/Testing/editor-completion/cache"
        "$<TARGET_FILE:divisi-tests-editor-completion>"
        "${PROJECT_SOURCE_DIR}/app/desktop/qml")
    set_tests_properties(desktop.editor_completion PROPERTIES
        LABELS "desktop;isolated;qml" TIMEOUT 30)
    add_executable(divisi-tests-display-profiles tests/desktop_display_profiles.cpp)
    target_link_libraries(divisi-tests-display-profiles PRIVATE Qt6::Core Qt6::Qml)
    divisi_target_options(divisi-tests-display-profiles)
    add_test(NAME desktop.display_profiles.unit COMMAND divisi-tests-display-profiles
        "${PROJECT_SOURCE_DIR}/app/desktop/qml/DisplayProfiles.js")
    set_tests_properties(desktop.display_profiles.unit PROPERTIES LABELS "desktop;unit" TIMEOUT 15)
    if(DIVISI_DEV_BRIDGE)
        add_executable(divisi-p5-fixture-cli tests/p5_fixture_cli.cpp)
        target_link_libraries(divisi-p5-fixture-cli PRIVATE
            divisi::freeze divisi::journal divisi::media)
        divisi_target_options(divisi-p5-fixture-cli)
        add_test(NAME p5.missing.gui COMMAND "${CMAKE_COMMAND}" -E env
            --unset=GIT_PAT --unset=DISPLAY --unset=WAYLAND_DISPLAY --unset=XAUTHORITY
            --unset=PIPEWIRE_REMOTE --unset=PIPEWIRE_RUNTIME_DIR
            "PYTHONNOUSERSITE=1" "PYTHONDONTWRITEBYTECODE=1"
            "DIVISI_WORKFLOW_BINARY=$<TARGET_FILE:divisi>"
            "DIVISI_TEST_OUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/Testing/p5-missing"
            "DIVISI_WORKFLOW_RUNTIME_DIR=${CMAKE_CURRENT_BINARY_DIR}/Testing/p5-missing/runtime"
            "${divisi_python_candidate}"
            "${PROJECT_SOURCE_DIR}/tests/workflow/p5_missing.py"
            --binary "$<TARGET_FILE:divisi>"
            --fixture-cli "$<TARGET_FILE:divisi-p5-fixture-cli>")
        set_tests_properties(p5.missing.gui PROPERTIES
            LABELS "desktop;headless;isolated;p5;missing-device"
            TIMEOUT 300
            RUN_SERIAL TRUE
            WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    endif()
endif()

if(DIVISI_DEV_BRIDGE)
    add_library(divisi_debug_bridge STATIC
        app/desktop/debug/debug_bridge.cpp
        app/desktop/debug/debug_bridge.hpp
    )
    set_target_properties(divisi_debug_bridge PROPERTIES AUTOMOC ON)
    target_link_libraries(divisi_debug_bridge PUBLIC Qt6::Core Qt6::Gui Qt6::Quick Qt6::Network PRIVATE Qt6::Test)
    target_include_directories(divisi_debug_bridge PUBLIC "${PROJECT_SOURCE_DIR}/app/desktop/debug")
    divisi_target_options(divisi_debug_bridge)
    target_compile_definitions(divisi PRIVATE DIVISI_DEV_BRIDGE=1)
    target_link_libraries(divisi PRIVATE divisi_debug_bridge)

    if(BUILD_TESTING)
        find_program(DIVISI_BASH NAMES bash REQUIRED)
        add_executable(divisi-debug-fixture tests/debug/bridge_fixture.cpp)
        target_link_libraries(divisi-debug-fixture PRIVATE divisi_debug_bridge Qt6::Qml Qt6::Test)
        divisi_target_options(divisi-debug-fixture)

        add_executable(divisi-debug-client tests/debug/client.cpp)
        target_link_libraries(divisi-debug-client PRIVATE Qt6::Core Qt6::Network)
        divisi_target_options(divisi-debug-client)

        add_test(NAME desktop.debug_bridge COMMAND
            "${DIVISI_BASH}" "${PROJECT_SOURCE_DIR}/tests/debug/run-xvfb.sh"
            "$<TARGET_FILE:divisi-debug-fixture>" "$<TARGET_FILE:divisi-debug-client>")
        set_tests_properties(desktop.debug_bridge PROPERTIES LABELS "desktop;isolated;dev" TIMEOUT 30)
    endif()
endif()
