#include <divisi/demo.hpp>
#include <divisi/live.hpp>
#include <divisi/media.hpp>
#include <divisi/session.hpp>
#include <divisi/take.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct ScratchRoot {
    std::filesystem::path path;
    explicit ScratchRoot(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        path = std::filesystem::current_path() / "build" / "p3-session-clock" /
            (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path.parent_path());
    }
    ~ScratchRoot() { std::filesystem::remove_all(path); }
};

struct ScratchFile {
    std::filesystem::path path;
    ~ScratchFile() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};

[[nodiscard]] divisi::Project clockProject(std::uint32_t sampleRate = 48'000) {
    auto project = divisi::make_demo_project();
    project.sampleRate = sampleRate;
    project.tempoMap = {
        {divisi::MusicalTime{0}, 120.0, {}},
        {divisi::MusicalTime{4}, 90.0, {}},
        {divisi::MusicalTime{7}, 150.0, {}},
    };
    project.timeSignatureMap = {
        {divisi::MusicalTime{0}, 4, 4, {}},
        {divisi::MusicalTime{4}, 3, 4, {}},
        {divisi::MusicalTime{7}, 7, 8, {}},
    };
    return project;
}

[[nodiscard]] divisi::Automation captureLane() {
    divisi::Automation lane;
    lane.id = "p3.session.clock.cutoff";
    lane.target = {"demo.chord_bus.filter", "cutoff"};
    lane.interpolation = "linear";
    lane.points = {
        {divisi::MusicalTime{3}, 1'000.0, {}},
        {divisi::MusicalTime{5}, 8'000.0, {}},
    };
    return lane;
}

[[nodiscard]] divisi::SessionOptions testOptions() {
    divisi::SessionOptions options;
    options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return options;
}

[[nodiscard]] nlohmann::json rpc(divisi::Session& session, std::string_view method,
                                 nlohmann::json params, const divisi::ClientContext& client,
                                 std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string commitOps(divisi::Session& session,
                                    const divisi::ClientContext& client,
                                    std::string_view expectedHead,
                                    nlohmann::json operations,
                                    std::string_view key) {
    const auto edited = rpc(session, "edit", {
        {"branch", "main"}, {"base_revision", std::string(expectedHead)},
        {"idempotency_key", std::string(key) + ".edit"},
        {"label", std::string(key)}, {"ops", std::move(operations)},
    }, client, std::string(key) + ".edit.request");
    if (!edited.contains("result")) return {};
    const auto transaction = edited.at("result").at("transaction_id").get<std::string>();
    const auto committed = rpc(session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction},
        {"expected_head", std::string(expectedHead)},
        {"idempotency_key", std::string(key) + ".commit"},
    }, client, std::string(key) + ".commit.request");
    if (!committed.contains("result")) return {};
    return committed.at("result").at("revision").get<std::string>();
}

struct SnapshotSink final : divisi::LiveSink {
    double publishedRate{};
    std::uint32_t publishedProjectRate{};
    std::size_t publications{};

    bool publish_committed_snapshot(divisi::LiveCommittedSnapshot snapshot) override {
        if (!snapshot.project) return false;
        publishedRate = snapshot.compileOptions.engine.sampleRate;
        publishedProjectRate = snapshot.project->sampleRate;
        ++publications;
        return true;
    }
    bool parameter_gesture_begin(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_change(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_cancel(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_end(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool submit_agent_parameter(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool invalidate_agent_target(const divisi::LiveParameterTarget&, std::uint64_t) noexcept override {
        return true;
    }
};

[[nodiscard]] divisi::MidiTakeEvent takeEvent(
    divisi::MidiTakeEventKind kind, std::uint64_t monotonicFrame,
    std::uint64_t timelineFrame, std::uint64_t sequence,
    std::uint64_t token = 0, std::uint8_t pitch = 0,
    std::uint8_t velocity = 0, std::uint8_t controller = 0,
    std::uint16_t value = 0) {
    divisi::MidiTakeEvent event;
    event.kind = kind;
    event.monotonicFrame = monotonicFrame;
    event.timelineFrame = timelineFrame;
    event.sequence = sequence;
    event.token = token;
    event.pitch = pitch;
    event.velocity = velocity;
    event.controller = controller;
    event.value = value;
    return event;
}

[[nodiscard]] std::vector<char> fileBytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("P3 Session publishes its project rate without forcing the Live output rate") {
    ScratchRoot scratch("publish-rate");
    auto project = divisi::make_demo_project();
    project.sampleRate = 44'100;
    SnapshotSink sink;
    divisi::SessionOptions options;
    options.live = &sink;
    auto session = divisi::Session::createNew(scratch.path, std::move(project), options);
    REQUIRE(sink.publications == 1);
    CHECK(sink.publishedProjectRate == 44'100);
    CHECK(sink.publishedRate == doctest::Approx(44'100.0));
}

TEST_CASE("P3 Touch maps original half-frame automation positions as exact rationals") {
    ScratchRoot scratch("rational-half-frame-touch");
    auto project = divisi::make_demo_project();
    constexpr std::uint32_t rate = 48'000;
    const divisi::MusicalTime halfFrame{1, 48'000};
    divisi::Automation lane;
    lane.id = "p3.session.rational-half-frame";
    lane.target = {"demo.chord_bus.filter", "cutoff"};
    lane.interpolation = "linear";
    lane.points = {
        {halfFrame, 1'000.0, {}},
        {divisi::MusicalTime{1, 12'000}, 8'000.0, {}},
    };
    project.automation.push_back(lane);
    const divisi::TimelineClock clock(project, rate);
    REQUIRE(clock.frame_at(halfFrame) == 1);
    const auto roundedDoubleFrame = clock.frame_at_qn_rt(halfFrame.quarterNotes());
    REQUIRE(roundedDoubleFrame.has_value());
    CHECK(*roundedDoubleFrame == 0);

    auto session = divisi::Session::createNew(scratch.path, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto head = session->state(user).headRevision;
    const auto [gesture, begun] = session->beginGesture(
        user, "main", lane.target, 1'000.0, lane.id,
        halfFrame.quarterNotes(), rate);
    CHECK_FALSE(begun.ok);
    CHECK(begun.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK_FALSE(static_cast<bool>(gesture));
    CHECK(session->state(user).headRevision == head);
}

TEST_CASE("P3 Session step Touch restores the exact frame-domain read value after a multi-tempo handoff") {
    ScratchRoot scratch("step-touch-handoff");
    auto project = clockProject();
    auto lane = captureLane();
    lane.interpolation = "step";
    project.automation.push_back(std::move(lane));
    auto session = divisi::Session::createNew(scratch.path, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto [gesture, begun] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 1'000.0,
        "p3.session.clock.cutoff", 3.5, 48'000);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 4.0).ok);
    const auto ended = session->endGesture(user, gesture.value, "Step clock write", 4.25);
    REQUIRE(ended.ok);

    const auto written = session->snapshot(user);
    const auto storedLane = std::find_if(written.automation.begin(), written.automation.end(),
        [](const auto& item) { return item.id == "p3.session.clock.cutoff"; });
    REQUIRE(storedLane != written.automation.end());
    CHECK(storedLane->interpolation == "step");
    const divisi::TimelineClock clock(written, 48'000);
    const auto pointAtFrame = [&](std::uint64_t frame) {
        return std::find_if(storedLane->points.begin(), storedLane->points.end(),
            [&](const auto& point) { return clock.frame_at(point.at) == frame; });
    };
    const auto guard = pointAtFrame(83'999);
    REQUIRE(guard != storedLane->points.end());
    CHECK(guard->value == 1'000.0);
    const auto touched = pointAtFrame(96'000);
    REQUIRE(touched != storedLane->points.end());
    CHECK(touched->value == 9'000.0);
    const auto handoff = pointAtFrame(104'000);
    REQUIRE(handoff != storedLane->points.end());
    CHECK(handoff->value == 1'000.0);
    CHECK(session->state(user).activeBranch == "main");
}

TEST_CASE("P3 Session abandons stale Touch writes after tempo or meter graph edits") {
    const auto user = divisi::ClientContext::trustedStudio();
    const std::array<std::pair<std::string_view, nlohmann::json>, 2> changes{{
        {"tempo", nlohmann::json{{"op", "tempo.point.update"},
                                  {"at", {{"numerator", 4}, {"denominator", 1}}},
                                  {"bpm", 88.0}}},
        {"meter", nlohmann::json{{"op", "time_signature.point.update"},
                                  {"at", {{"numerator", 4}, {"denominator", 1}}},
                                  {"numerator", 5}, {"denominator", 4}}},
    }};
    for (const auto& [kind, operation] : changes) {
        ScratchRoot scratch(std::string("stale-") + std::string(kind));
        auto project = clockProject();
        project.automation.push_back(captureLane());
        auto session = divisi::Session::createNew(scratch.path, std::move(project), testOptions());
        const auto initial = session->snapshot(user);
        const auto initialHead = session->state(user).headRevision;
        const auto originalLane = std::find_if(initial.automation.begin(), initial.automation.end(),
            [](const auto& item) { return item.id == "p3.session.clock.cutoff"; });
        REQUIRE(originalLane != initial.automation.end());
        auto [gesture, begun] = session->beginGesture(
            user, "main", {"demo.chord_bus.filter", "cutoff"}, 2'500.0,
            "p3.session.clock.cutoff", 3.5, 48'000);
        REQUIRE(begun.ok);
        REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 4.0).ok);

        const auto changedHead = commitOps(*session, user, initialHead,
            nlohmann::json::array({operation}), std::string("graph-change-") + std::string(kind));
        REQUIRE_FALSE(changedHead.empty());
        CHECK(changedHead != initialHead);
        const auto ended = session->endGesture(user, gesture.value,
            "Stale clock write", 4.25);
        CHECK_FALSE(ended.ok);
        CHECK(ended.code == "AUTOMATION_CAPTURE_INVALID");
        CHECK(ended.transactionId.empty());
        CHECK(session->state(user).headRevision == changedHead);
        CHECK(session->state(user).activeBranch == "main");
        const auto after = session->snapshot(user);
        const auto lane = std::find_if(after.automation.begin(), after.automation.end(),
            [](const auto& item) { return item.id == "p3.session.clock.cutoff"; });
        REQUIRE(lane != after.automation.end());
        REQUIRE(lane->points.size() == 2);
        CHECK(lane->points[0].at == originalLane->points[0].at);
        CHECK(lane->points[0].value == originalLane->points[0].value);
        CHECK(lane->points[1].at == originalLane->points[1].at);
        CHECK(lane->points[1].value == originalLane->points[1].value);
        const auto filter = std::find_if(after.devices.begin(), after.devices.end(),
            [](const auto& item) { return item.id == "demo.chord_bus.filter"; });
        REQUIRE(filter != after.devices.end());
        CHECK(filter->parameters.at("cutoff") == doctest::Approx(12'000.0));
    }
}

TEST_CASE("P3 MIDI take notes and controls use the frozen multi-tempo clock at 44.1 and 48 kHz") {
    for (const std::uint32_t rate : {44'100U, 48'000U}) {
        auto project = clockProject(rate);
        const divisi::TimelineClock clock(project, rate);
        const auto threeFour = clock.bar_at_qn(4.0L);
        CHECK(threeFour.bar == 2);
        CHECK(threeFour.numerator == 3);
        CHECK(threeFour.denominator == 4);
        CHECK(threeFour.barStart == doctest::Approx(4.0));
        CHECK(threeFour.barEnd == doctest::Approx(7.0));
        const auto sevenEight = clock.bar_at_qn(7.0L);
        CHECK(sevenEight.bar == 3);
        CHECK(sevenEight.numerator == 7);
        CHECK(sevenEight.denominator == 8);
        const std::uint64_t startFrame = clock.frame_at_qn(3.5L);
        const std::uint64_t controlFrame = clock.frame_at_qn(5.0L);
        const std::uint64_t releaseFrame = clock.frame_at_qn(7.5L);
        const std::uint64_t stopFrame = clock.frame_at_qn(8.0L);
        CHECK(startFrame == (rate == 44'100 ? 77'175U : 84'000U));
        CHECK(controlFrame == (rate == 44'100 ? 117'600U : 128'000U));
        CHECK(releaseFrame == (rate == 44'100 ? 185'220U : 201'600U));
        CHECK(stopFrame == (rate == 44'100 ? 194'040U : 211'200U));
        constexpr std::uint64_t monotonicStart = 1'000'000;

        divisi::MidiTakeStart start;
        start.takeId = "take.p3.variable-clock." + std::to_string(rate);
        start.branch = "main";
        start.headRevision = "head.frozen";
        start.trackId = "demo.kick";
        start.project = project;
        start.monotonicStartFrame = monotonicStart;
        start.timelineStartFrame = startFrame;
        start.sampleRate = static_cast<double>(rate);
        divisi::MidiTakeRecorder recorder(std::move(start));

        CHECK(recorder.record(takeEvent(divisi::MidiTakeEventKind::noteOn,
            monotonicStart, startFrame, 1, 71, 60, 100)));
        CHECK(recorder.record(takeEvent(divisi::MidiTakeEventKind::controlChange,
            monotonicStart + controlFrame - startFrame, controlFrame, 2,
            0, 0, 0, 7, 96)));
        CHECK(recorder.record(takeEvent(divisi::MidiTakeEventKind::noteOff,
            monotonicStart + releaseFrame - startFrame, releaseFrame, 3,
            71, 60)));

        const auto plan = recorder.finish(divisi::MidiTakeBoundary{
            monotonicStart + stopFrame - startFrame, stopFrame, 0});
        REQUIRE(plan.state == divisi::TakePlanState::ready);
        REQUIRE(plan.notes.size() == 1);
        CHECK(plan.notes[0].start == divisi::MusicalTime{0});
        CHECK(plan.notes[0].length.quarterNotes() == doctest::Approx(4.0));
        CHECK(plan.notes[0].sourceStartFrame == monotonicStart);
        CHECK(plan.notes[0].sourceEndFrame == monotonicStart + releaseFrame - startFrame);
        REQUIRE(plan.midiControls.size() == 1);
        CHECK(plan.midiControls[0].kind == divisi::MidiControlKind::controlChange);
        CHECK(plan.midiControls[0].controller == 7);
        CHECK(plan.midiControls[0].value == 96);
        CHECK(plan.midiControls[0].at.quarterNotes() == doctest::Approx(1.5));
        const auto& clip = plan.operations.back().at("clip");
        CHECK(clip.at("start").at("numerator") == 7);
        CHECK(clip.at("start").at("denominator") == 2);
        CHECK(clip.at("length").at("numerator") == 9);
        CHECK(clip.at("length").at("denominator") == 2);
    }
}

TEST_CASE("P3 audio import maps the multi-tempo anchor at project rate and preserves source PCM") {
    ScratchRoot scratch("audio-import");
    const auto sourcePath = scratch.path.parent_path() / (scratch.path.filename().string() + ".wav");
    [[maybe_unused]] const ScratchFile cleanup{sourcePath};
    std::vector<divisi::Stereo> samples(5'000);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const float value = static_cast<float>((static_cast<int>(i % 37) - 18) / 37.0);
        samples[i] = {value, -value};
    }
    REQUIRE(divisi::write_wav(sourcePath, samples, 44'100));
    const auto originalBytes = fileBytes(sourcePath);
    REQUIRE_FALSE(originalBytes.empty());

    const auto user = divisi::ClientContext::trustedStudio();
    for (const std::uint32_t projectRate : {44'100U, 48'000U}) {
        ScratchRoot repository(std::string("audio-rate-") + std::to_string(projectRate));
        auto project = clockProject(projectRate);
        auto session = divisi::Session::createNew(repository.path, std::move(project), testOptions());
        const auto head = session->state(user).headRevision;
        divisi::AudioClipImportRequest request;
        request.sourcePath = sourcePath;
        request.branch = "main";
        request.expectedHead = head;
        request.start = divisi::MusicalTime{4};
        request.sourceStartFrame = 100;
        request.sourceEndFrame = 4'510;
        const auto imported = session->importAudioClip(user, request);
        REQUIRE(imported.ok);

        const auto snapshot = session->snapshot(user);
        const auto clip = std::find_if(snapshot.clips.begin(), snapshot.clips.end(),
            [&](const auto& item) { return item.id == imported.clipId; });
        REQUIRE(clip != snapshot.clips.end());
        const std::uint64_t expectedAnchor = projectRate == 44'100 ? 88'200 : 96'000;
        const std::uint64_t expectedDuration = projectRate == 44'100 ? 4'410 : 4'800;
        CHECK(clip->timebase == divisi::ClipTimebase::absolute);
        CHECK(clip->absoluteFrameAnchor == expectedAnchor);
        CHECK(clip->absoluteDurationFrames == expectedDuration);
        CHECK(clip->sourceStartFrame == 100);
        CHECK(clip->sourceEndFrame == 4'510);
        CHECK(clip->length.quarterNotes() == doctest::Approx(0.15));

        const auto asset = std::find_if(snapshot.assets.begin(), snapshot.assets.end(),
            [&](const auto& item) { return item.id == imported.assetId; });
        REQUIRE(asset != snapshot.assets.end());
        CHECK(asset->sampleRate == 44'100);
        CHECK(asset->frames == samples.size());
        CHECK(fileBytes(session->assetRoot() / asset->contentHash) == originalBytes);
    }
}
