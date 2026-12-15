#include <divisi/demo.hpp>
#include <divisi/live.hpp>
#include <divisi/session.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace {

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        root = std::filesystem::current_path() / "build" / "r2-touch" /
            (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() { std::filesystem::remove_all(root); }
};

divisi::SessionOptions options() {
    divisi::SessionOptions value;
    value.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return value;
}

constexpr std::string_view kDeviceId = "demo.chord_bus.filter";
constexpr std::string_view kLaneId = "r2.touch.cutoff";
const divisi::ParameterAddress kTarget{std::string(kDeviceId), "cutoff"};
constexpr double kQnPerEngineFrame =
    divisi::kDemoTempoBpm / (60.0 * static_cast<double>(divisi::kDemoSampleRate));
constexpr double kLinearValueAtThree = 6'000.0 + 4'000.0 / 6.0;

divisi::Automation laneFixture() {
    divisi::Automation lane;
    lane.id = std::string(kLaneId);
    lane.target = kTarget;
    lane.interpolation = "linear";
    lane.points = {
        {divisi::MusicalTime{0}, 4'000.0, {}},
        {divisi::MusicalTime{2}, 6'000.0, {}},
        {divisi::MusicalTime{8}, 10'000.0, {}},
        {divisi::MusicalTime{10}, 12'000.0, {}},
    };
    return lane;
}

divisi::Project projectFixture() {
    auto project = divisi::make_demo_project();
    project.sampleRate = 44'100;
    auto device = std::find_if(project.devices.begin(), project.devices.end(), [](const auto& value) {
        return value.id == kDeviceId;
    });
    if (device != project.devices.end()) device->parameters["cutoff"] = 8'000.0;
    project.automation.push_back(laneFixture());
    return project;
}

const divisi::Automation& laneFor(const divisi::Project& project) {
    const auto found = std::find_if(project.automation.begin(), project.automation.end(), [](const auto& lane) {
        return lane.id == kLaneId;
    });
    REQUIRE(found != project.automation.end());
    return *found;
}

double laneValueAt(const divisi::Automation& lane, double qn) {
    REQUIRE(lane.points.size() >= 2);
    for (std::size_t i = 1; i < lane.points.size(); ++i) {
        const auto leftAt = lane.points[i - 1].at.quarterNotes();
        const auto rightAt = lane.points[i].at.quarterNotes();
        if (qn < rightAt) {
            if (lane.interpolation == "step") return lane.points[i - 1].value;
            const auto alpha = (qn - leftAt) / (rightAt - leftAt);
            return lane.points[i - 1].value +
                (lane.points[i].value - lane.points[i - 1].value) * alpha;
        }
        if (qn == rightAt) return lane.points[i].value;
    }
    return lane.points.back().value;
}

} // namespace

TEST_CASE("R2 Touch writes timed automation without changing base or adjacent curve, in one undo") {
    ScratchRepository scratch("write-preserve-undo");
    auto session = divisi::Session::createNew(scratch.root, projectFixture(), options());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto original = session->snapshot(user);
    const auto originalLane = laneFor(original);
    const auto initialHead = session->state(user).headRevision;

    auto [gesture, begun] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId,
        3.0 + 0.25 * kQnPerEngineFrame, 48'000);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 4.0).ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'250.0, 4.0).ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'500.0, 5.0).ok);
    const auto committed = session->endGesture(user, gesture.value, "Touch write", 6.0);
    REQUIRE(committed.ok);
    CHECK_FALSE(committed.transactionId.empty());
    CHECK(committed.revisionId != initialHead);

    const auto written = session->snapshot(user);
    const auto& device = *std::find_if(written.devices.begin(), written.devices.end(), [](const auto& value) {
        return value.id == kDeviceId;
    });
    CHECK(device.parameters.at("cutoff") == doctest::Approx(8'000.0));
    const auto& writtenLane = laneFor(written);
    CHECK(writtenLane.points.size() == 10);
    CHECK(std::count_if(writtenLane.points.begin(), writtenLane.points.end(), [](const auto& point) {
        return std::abs(point.at.quarterNotes() - 4.0) < 1e-9;
    }) == 1);
    const auto p0 = std::find_if(writtenLane.points.begin(), writtenLane.points.end(), [](const auto& point) {
        return point.at == divisi::MusicalTime{0};
    });
    const auto p2 = std::find_if(writtenLane.points.begin(), writtenLane.points.end(), [](const auto& point) {
        return point.at == divisi::MusicalTime{2};
    });
    const auto p8 = std::find_if(writtenLane.points.begin(), writtenLane.points.end(), [](const auto& point) {
        return point.at == divisi::MusicalTime{8};
    });
    const auto p10 = std::find_if(writtenLane.points.begin(), writtenLane.points.end(), [](const auto& point) {
        return point.at == divisi::MusicalTime{10};
    });
    REQUIRE(p0 != writtenLane.points.end());
    REQUIRE(p2 != writtenLane.points.end());
    REQUIRE(p8 != writtenLane.points.end());
    REQUIRE(p10 != writtenLane.points.end());
    CHECK(p0->value == 4'000.0);
    CHECK(p2->value == 6'000.0);
    CHECK(p8->value == 10'000.0);
    CHECK(p10->value == 12'000.0);
    CHECK(laneValueAt(writtenLane, 2.5) == doctest::Approx(laneValueAt(originalLane, 2.5)).epsilon(1e-6));
    CHECK(laneValueAt(writtenLane, 7.0) == doctest::Approx(laneValueAt(originalLane, 7.0)).epsilon(1e-6));
    CHECK(laneValueAt(writtenLane, 3.0 - kQnPerEngineFrame) ==
          doctest::Approx(laneValueAt(originalLane, 3.0 - kQnPerEngineFrame)).epsilon(1e-6));
    CHECK(laneValueAt(writtenLane, 6.0 + kQnPerEngineFrame) ==
          doctest::Approx(laneValueAt(originalLane, 6.0 + kQnPerEngineFrame)).epsilon(1e-6));

    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(laneFor(undone).points.size() == originalLane.points.size());
    for (std::size_t i = 0; i < originalLane.points.size(); ++i) {
        CHECK(laneFor(undone).points[i].at == originalLane.points[i].at);
        CHECK(laneFor(undone).points[i].value == originalLane.points[i].value);
    }
}

TEST_CASE("R2 Touch keeps Read, Escape, no-op, and discontinuous capture non-destructive") {
    ScratchRepository scratch("read-cancel-discontinuity");
    auto session = divisi::Session::createNew(scratch.root, projectFixture(), options());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto original = session->snapshot(user);
    const auto initialHead = session->state(user).headRevision;

    auto [readGesture, readBegin] = session->beginGesture(user, "main", kTarget, 8'000.0);
    REQUIRE(readBegin.ok);
    REQUIRE(session->changeGesture(user, readGesture.value, 9'000.0).ok);
    REQUIRE(session->cancelGesture(user, readGesture.value).ok);
    CHECK(session->state(user).headRevision == initialHead);
    CHECK(laneFor(session->snapshot(user)).points.size() == laneFor(original).points.size());

    auto [escapeGesture, escapeBegin] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId, 3.0, 48'000);
    REQUIRE(escapeBegin.ok);
    REQUIRE(session->changeGesture(user, escapeGesture.value, 9'000.0, 4.0).ok);
    REQUIRE(session->cancelGesture(user, escapeGesture.value).ok);
    CHECK(session->state(user).headRevision == initialHead);
    CHECK(laneFor(session->snapshot(user)).points.size() == laneFor(original).points.size());

    auto [noOpGesture, noOpBegin] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId, 3.0, 48'000);
    REQUIRE(noOpBegin.ok);
    const auto noOp = session->endGesture(user, noOpGesture.value, "Touch no-op", 5.0);
    REQUIRE(noOp.ok);
    CHECK(noOp.transactionId.empty());
    CHECK(session->state(user).headRevision == initialHead);

    auto [seekGesture, seekBegin] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId, 3.0, 48'000);
    REQUIRE(seekBegin.ok);
    REQUIRE(session->changeGesture(user, seekGesture.value, 9'000.0, 4.0).ok);
    REQUIRE(session->changeGesture(user, seekGesture.value, 9'500.0, 2.0).ok);
    const auto invalid = session->endGesture(user, seekGesture.value, "Touch discontinuity", 5.0);
    CHECK_FALSE(invalid.ok);
    CHECK(invalid.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK(session->state(user).headRevision == initialHead);
    CHECK(laneFor(session->snapshot(user)).points.size() == laneFor(original).points.size());

    auto [boundedGesture, boundedBegin] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId, 3.0, 48'000);
    REQUIRE(boundedBegin.ok);
    bool previewsAccepted = true;
    for (int i = 0; i < 4'100; ++i) {
        const double at = 3.1 + static_cast<double>(i) * 0.0001;
        if (!session->changeGesture(user, boundedGesture.value, 9'000.0, at).ok) {
            previewsAccepted = false;
            break;
        }
    }
    CHECK(previewsAccepted);
    const auto boundedEnd = session->endGesture(
        user, boundedGesture.value, "Touch bounded capture", 3.6);
    CHECK_FALSE(boundedEnd.ok);
    CHECK(boundedEnd.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK(session->state(user).headRevision == initialHead);

    ScratchRepository manualScratch("default-read-base");
    auto noLaneProject = projectFixture();
    noLaneProject.automation.clear();
    auto manualSession = divisi::Session::createNew(
        manualScratch.root, std::move(noLaneProject), options());
    auto [manualGesture, manualBegin] = manualSession->beginGesture(
        user, "main", kTarget, 8'000.0);
    REQUIRE(manualBegin.ok);
    REQUIRE(manualSession->changeGesture(user, manualGesture.value, 9'000.0).ok);
    REQUIRE(manualSession->endGesture(user, manualGesture.value).ok);
    const auto manuallyEdited = manualSession->snapshot(user);
    const auto& manualDevice = *std::find_if(
        manuallyEdited.devices.begin(), manuallyEdited.devices.end(), [](const auto& value) {
            return value.id == kDeviceId;
        });
    CHECK(manualDevice.parameters.at("cutoff") == doctest::Approx(9'000.0));
    CHECK(manuallyEdited.automation.empty());
}

TEST_CASE("R2 Touch refuses curve gaps and keeps the original release endpoint") {
    ScratchRepository scratch("gap-and-endpoint");
    auto project = projectFixture();
    project.automation.front().points = {
        {divisi::MusicalTime{4}, 6'000.0, {}},
        {divisi::MusicalTime{8}, 10'000.0, {}},
    };
    auto session = divisi::Session::createNew(scratch.root, std::move(project), options());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto original = session->snapshot(user);
    const auto originalPoints = laneFor(original).points;
    const auto initialHead = session->state(user).headRevision;

    const auto beforeGap = session->beginGesture(
        user, "main", kTarget, 8'000.0, kLaneId, 2.0, 48'000);
    CHECK_FALSE(beforeGap.second.ok);
    CHECK(beforeGap.second.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK(session->state(user).headRevision == initialHead);

    const auto afterGap = session->beginGesture(
        user, "main", kTarget, 8'000.0, kLaneId, 20.0, 48'000);
    CHECK_FALSE(afterGap.second.ok);
    CHECK(afterGap.second.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK(session->state(user).headRevision == initialHead);
    CHECK(laneFor(session->snapshot(user)).points.size() == originalPoints.size());

    auto [crossGesture, crossBegin] = session->beginGesture(
        user, "main", kTarget, 9'000.0, kLaneId, 7.0, 48'000);
    REQUIRE(crossBegin.ok);
    REQUIRE(session->changeGesture(user, crossGesture.value, 9'500.0, 7.5).ok);
    const auto crossedGap = session->endGesture(
        user, crossGesture.value, "Touch crossed gap", 9.0);
    CHECK_FALSE(crossedGap.ok);
    CHECK(crossedGap.code == "AUTOMATION_CAPTURE_INVALID");
    CHECK(session->state(user).headRevision == initialHead);
    CHECK(laneFor(session->snapshot(user)).points.size() == originalPoints.size());

    auto [endpointGesture, endpointBegin] = session->beginGesture(
        user, "main", kTarget, 9'000.0, kLaneId, 7.0, 48'000);
    REQUIRE(endpointBegin.ok);
    REQUIRE(session->changeGesture(user, endpointGesture.value, 9'500.0, 7.5).ok);
    const auto endpointCommit = session->endGesture(
        user, endpointGesture.value, "Touch endpoint", 8.0);
    REQUIRE(endpointCommit.ok);
    CHECK_FALSE(endpointCommit.transactionId.empty());
    const auto written = session->snapshot(user);
    CHECK(laneFor(written).points.back().at == divisi::MusicalTime{8});
    CHECK(laneFor(written).points.back().value == 10'000.0);
    CHECK(laneValueAt(laneFor(written), 8.0) == doctest::Approx(10'000.0));
    const auto writtenGestureValue = std::find_if(
        laneFor(written).points.begin(), laneFor(written).points.end(), [](const auto& point) {
            return std::abs(point.at.quarterNotes() - 7.5) < 1e-9;
        });
    REQUIRE(writtenGestureValue != laneFor(written).points.end());
    CHECK(writtenGestureValue->value == 9'500.0);
    const auto& device = *std::find_if(written.devices.begin(), written.devices.end(), [](const auto& value) {
        return value.id == kDeviceId;
    });
    CHECK(device.parameters.at("cutoff") == doctest::Approx(8'000.0));
}

TEST_CASE("R2 Touch preserves a same-frame value change instead of coalescing it into a no-op") {
    ScratchRepository scratch("same-frame-touch");
    auto session = divisi::Session::createNew(scratch.root, projectFixture(), options());
    const auto user = divisi::ClientContext::trustedStudio();
    auto [gesture, begun] = session->beginGesture(
        user, "main", kTarget, kLinearValueAtThree, kLaneId, 3.0, 48'000);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 3.0).ok);
    const auto committed = session->endGesture(user, gesture.value, "Touch one frame", 3.0);
    REQUIRE(committed.ok);
    CHECK_FALSE(committed.transactionId.empty());
    const auto written = session->snapshot(user);
    const auto& lane = laneFor(written);
    const auto atTouch = std::find_if(lane.points.begin(), lane.points.end(), [](const auto& point) {
        return std::abs(point.at.quarterNotes() - 3.0) < 1e-9;
    });
    REQUIRE(atTouch != lane.points.end());
    CHECK(atTouch->value == 9'000.0);
    const auto& device = *std::find_if(written.devices.begin(), written.devices.end(), [](const auto& value) {
        return value.id == kDeviceId;
    });
    CHECK(device.parameters.at("cutoff") == doctest::Approx(8'000.0));
}

TEST_CASE("R2 Touch preserves the step lane at both frame-aligned handoff guards") {
    ScratchRepository scratch("step-touch-guards");
    auto project = projectFixture();
    auto originalLane = std::find_if(project.automation.begin(), project.automation.end(),
        [](const auto& lane) { return lane.id == kLaneId; });
    REQUIRE(originalLane != project.automation.end());
    originalLane->interpolation = "step";
    auto session = divisi::Session::createNew(scratch.root, std::move(project), options());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto original = session->snapshot(user);
    auto [gesture, begun] = session->beginGesture(
        user, "main", kTarget, 6'000.0, kLaneId, 3.0, 48'000);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 4.0).ok);
    const auto committed = session->endGesture(user, gesture.value, "Touch step write", 6.0);
    REQUIRE(committed.ok);
    CHECK_FALSE(committed.transactionId.empty());
    const auto written = session->snapshot(user);
    const auto& beforeLane = laneFor(original);
    const auto& writtenLane = laneFor(written);
    CHECK(writtenLane.interpolation == "step");
    CHECK(laneValueAt(writtenLane, 3.0 - kQnPerEngineFrame) ==
          laneValueAt(beforeLane, 3.0 - kQnPerEngineFrame));
    CHECK(laneValueAt(writtenLane, 6.0 + kQnPerEngineFrame) ==
          laneValueAt(beforeLane, 6.0 + kQnPerEngineFrame));
    const auto handoff = std::find_if(writtenLane.points.begin(), writtenLane.points.end(),
        [](const auto& point) { return point.at == divisi::MusicalTime{6}; });
    REQUIRE(handoff != writtenLane.points.end());
    CHECK(handoff->value == 6'000.0);
}

TEST_CASE("R2 Touch captures through tempo changes and preserves exact frame handoff guards") {
    ScratchRepository scratch("multi-tempo-touch");
    auto project = projectFixture();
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
    auto& originalLane = project.automation.front();
    originalLane.points = {
        {divisi::MusicalTime{3}, 1'000.0, {}},
        {divisi::MusicalTime{5}, 8'000.0, {}},
    };
    auto session = divisi::Session::createNew(scratch.root, std::move(project), options());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto head = session->state(user).headRevision;
    auto [gesture, begun] = session->beginGesture(
        user, "main", kTarget, 2'500.0, kLaneId, 3.5, 48'000);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0, 4.0).ok);
    const auto committed = session->endGesture(
        user, gesture.value, "Multi-tempo Touch write", 4.25);
    REQUIRE(committed.ok);
    CHECK(committed.revisionId != head);

    const auto written = session->snapshot(user);
    const auto& lane = laneFor(written);
    CHECK(lane.interpolation == "linear");
    const divisi::TimelineClock clock(written, 48'000);
    const auto pointAtFrame = [&](std::uint64_t frame) {
        return std::find_if(lane.points.begin(), lane.points.end(), [&](const auto& point) {
            return clock.frame_at(point.at) == frame;
        });
    };
    const auto guard = pointAtFrame(83'999);
    REQUIRE(guard != lane.points.end());
    CHECK(guard->value == doctest::Approx(2'499.875));
    const auto start = pointAtFrame(84'000);
    REQUIRE(start != lane.points.end());
    CHECK(start->value == 2'500.0);
    const auto touched = pointAtFrame(96'000);
    REQUIRE(touched != lane.points.end());
    CHECK(touched->value == 9'000.0);
    const auto handoff = pointAtFrame(104'000);
    REQUIRE(handoff != lane.points.end());
    CHECK(handoff->value == 5'000.0);
    const auto& device = *std::find_if(written.devices.begin(), written.devices.end(), [](const auto& value) {
        return value.id == kDeviceId;
    });
    CHECK(device.parameters.at("cutoff") == doctest::Approx(8'000.0));
    CHECK(session->state(user).activeBranch == "main");
}

TEST_CASE("R2 Touch hands the committed base value to Live without rebuilding or bouncing") {
    ScratchRepository scratch("live-gesture-handoff");
    divisi::LiveRuntime live;
    auto sessionOptions = options();
    sessionOptions.live = &live;
    auto project = projectFixture();
    project.automation.clear();
    project.modulations.clear();
    auto session = divisi::Session::createNew(
        scratch.root, std::move(project), std::move(sessionOptions));
    const auto user = divisi::ClientContext::trustedStudio();
    const std::string initialRevision = session->state(user).headRevision;

    std::array<float, 128> left{};
    std::array<float, 128> right{};
    const auto process = [&] {
        return live.process(left.data(), right.data(), 128, 44'100);
    };
    const auto waitForRevision = [&](std::string_view revision) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(5);
        do {
            if (!process()) return false;
            const auto status = live.graph_status();
            if (status.activeRevision == revision &&
                status.activeRequest == status.request) return true;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    REQUIRE(waitForRevision(initialRevision));
    REQUIRE(live.play());
    REQUIRE(process());

    auto [gesture, begun] = session->beginGesture(user, "main", kTarget, 8'000.0);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'000.0).ok);
    REQUIRE(process());
    const auto beforeEnd = live.parameter_snapshots();
    const auto liveCutoff = std::find_if(beforeEnd.begin(), beforeEnd.end(),
        [](const auto& parameter) {
            return parameter.target.branch == "main" &&
                   parameter.target.address == kTarget;
        });
    REQUIRE(liveCutoff != beforeEnd.end());
    CHECK(liveCutoff->manualGestureActive);
    CHECK(liveCutoff->effectiveValue == doctest::Approx(9'000.0));

    const std::uint64_t adoptionsBeforeEnd = live.stats().graphAdoptions;
    std::atomic<bool> audioRunning{true};
    std::atomic<bool> audioReady{};
    std::thread audioThread([&] {
        std::array<float, 128> audioLeft{};
        std::array<float, 128> audioRight{};
        do {
            if (!live.process(audioLeft.data(), audioRight.data(), 128, 44'100)) break;
            audioReady.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } while (audioRunning.load(std::memory_order_acquire));
    });
    const auto audioDeadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    while (!audioReady.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < audioDeadline)
        std::this_thread::yield();
    const bool audioStarted = audioReady.load(std::memory_order_acquire);
    const auto committed = session->endGesture(user, gesture.value, "Live touch");
    audioRunning.store(false, std::memory_order_release);
    audioThread.join();
    CHECK(audioStarted);
    REQUIRE(committed.ok);
    CHECK_FALSE(committed.transactionId.empty());
    const auto duringHandoff = live.parameter_snapshots();
    const auto handoffCutoff = std::find_if(duringHandoff.begin(), duringHandoff.end(),
        [](const auto& parameter) {
            return parameter.target.branch == "main" &&
                   parameter.target.address == kTarget;
        });
    REQUIRE(handoffCutoff != duringHandoff.end());
    CHECK(handoffCutoff->effectiveValue == doctest::Approx(9'000.0));
    REQUIRE(waitForRevision(committed.revisionId));
    CHECK(live.stats().graphAdoptions == adoptionsBeforeEnd);
    const auto afterEnd = live.parameter_snapshots();
    const auto committedCutoff = std::find_if(afterEnd.begin(), afterEnd.end(),
        [](const auto& parameter) {
            return parameter.target.branch == "main" &&
                   parameter.target.address == kTarget;
        });
    REQUIRE(committedCutoff != afterEnd.end());
    CHECK_FALSE(committedCutoff->manualGestureActive);
    CHECK(committedCutoff->baseValue == doctest::Approx(9'000.0));
    CHECK(committedCutoff->effectiveValue == doctest::Approx(9'000.0));
}
