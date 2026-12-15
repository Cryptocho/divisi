#include <divisi/live_audio_capture.hpp>

#include <doctest/doctest.h>
#include <algorithm>

#include <atomic>
#include <chrono>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <thread>
#include <vector>

namespace {
using namespace divisi;

struct WrittenSpan {
    std::uint64_t projectFrame{};
    std::uint64_t sourceFrame{};
    std::uint32_t clockId{};
    std::uint32_t sampleRate{};
    std::uint32_t frames{};
    std::vector<std::string> trackIds;
    std::vector<float> firstLeft;
    std::vector<float> firstRight;
};

struct MemoryStoreState {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<WrittenSpan> spans;
    std::vector<AudioTakeGap> gaps;
    AudioTakeReport finalReport;
    std::uint64_t createCalls{};
    bool holdFirstAppend{};
    bool firstAppendEntered{};
    bool releaseFirstAppend{};
    bool finished{};

    bool wait_for_first_append() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(2), [this] {
            return firstAppendEntered;
        });
    }

    void release_first_append() {
        std::lock_guard lock(mutex);
        releaseFirstAppend = true;
        changed.notify_all();
    }
};

class MemoryWriter final : public AudioTakeWriter {
public:
    explicit MemoryWriter(std::shared_ptr<MemoryStoreState> state) : state_(std::move(state)) {}

    bool append(const AudioTakePcmBlock& block, std::string&) override {
        WrittenSpan span;
        span.projectFrame = block.projectFrame;
        span.sourceFrame = block.sourceFrame;
        span.clockId = block.sourceClockId;
        span.sampleRate = block.sampleRate;
        span.frames = block.frames;
        for (const auto& track : block.tracks) {
            span.trackIds.emplace_back(track.trackId);
            span.firstLeft.push_back(track.left.empty() ? 0.0F : track.left.front());
            span.firstRight.push_back(track.right.empty() ? 0.0F : track.right.front());
        }
        std::unique_lock lock(state_->mutex);
        state_->spans.push_back(std::move(span));
        if (state_->holdFirstAppend && !state_->firstAppendEntered) {
            state_->firstAppendEntered = true;
            state_->changed.notify_all();
            state_->changed.wait(lock, [this] { return state_->releaseFirstAppend; });
        }
        return true;
    }

    bool mark_gap(const AudioTakeGap& gap, std::string&) override {
        std::lock_guard lock(state_->mutex);
        state_->gaps.push_back(gap);
        return true;
    }

    bool checkpoint(const AudioTakeReport&, std::string&) override { return true; }

    bool finish(AudioTakeReport& report, std::string&) override {
        std::lock_guard lock(state_->mutex);
        state_->finalReport = report;
        state_->finished = true;
        return true;
    }

private:
    std::shared_ptr<MemoryStoreState> state_;
};

class MemoryStorage final : public AudioTakeStorage {
public:
    explicit MemoryStorage(std::shared_ptr<MemoryStoreState> state) : state_(std::move(state)) {}

    std::unique_ptr<AudioTakeWriter> create(const AudioTakeRequest&, std::string& error) override {
        std::lock_guard lock(state_->mutex);
        ++state_->createCalls;
        error.clear();
        return std::make_unique<MemoryWriter>(state_);
    }

    std::vector<AudioTakeReport> recover(std::string_view, std::string& error) override {
        error.clear();
        return {};
    }

    bool discard(std::string_view, std::string_view, std::string& error) override {
        error.clear();
        return true;
    }

private:
    std::shared_ptr<MemoryStoreState> state_;
};

Project audioProject() {
    Project project;
    project.id = "p3.capture.project";
    project.name = "P3 capture clock fixture";
    project.revisionId = "capture-head-1";
    project.sampleRate = 48'000;

    Track master;
    master.id = "capture.master";
    master.kind = TrackKind::master;
    Track first;
    first.id = "capture.audio.one";
    first.kind = TrackKind::audio;
    first.outputId = master.id;
    Track second;
    second.id = "capture.audio.two";
    second.kind = TrackKind::audio;
    second.outputId = master.id;
    project.tracks = {master, first, second};
    return project;
}

AudioTakeRequest takeRequest(const Project& project, std::uint64_t start,
                             std::uint64_t end, std::uint64_t placementDelay = 0) {
    AudioTakeRequest request;
    request.takeId = "capture.take.test";
    request.projectId = project.id;
    request.sessionIdentity = "capture-session";
    request.branch = "main";
    request.expectedHead = project.revisionId;
    request.sessionEpoch = 3;
    request.sourceSerial = "synthetic-test-source";
    request.mode = AudioTakeMode::record;
    request.startFrame = start;
    request.endFrame = end;
    request.sampleRate = project.sampleRate;
    request.sourceChannels = 2;
    request.expectedClockId = 77;
    request.placementDelayFrames = placementDelay;
    request.maximumFramesPerBlock = 64;
    request.ringSlots = 8;
    request.maximumGapRecords = 32;
    request.routes = {{"capture.audio.one", 0, 1}, {"capture.audio.two", 0, 1}};
    return request;
}

AudioCycle cycle(std::uint64_t position, std::uint32_t frames,
                 std::uint32_t clockId = 77,
                 std::uint32_t flags = static_cast<std::uint32_t>(AudioCycleFlag::position_valid)) {
    return AudioCycle{clockId, position, frames, 48'000, 1, 0, flags};
}

AudioInputBlock inputBlock(const AudioCycle& stamp, std::uint32_t frames,
                           const float* const* planes, std::uint64_t validMask = 3) {
    AudioInputBlock block;
    block.cycle = stamp;
    block.planes = planes;
    block.frames = frames;
    block.sampleRate = 48'000;
    block.channels = 2;
    block.validChannelMask = validMask;
    return block;
}

LiveAudioCaptureRequest controllerRequest(const Project& project, std::string takeId,
                                          std::uint64_t graphRequest,
                                          std::uint64_t start, std::uint64_t end) {
    LiveAudioCaptureRequest request;
    request.take = takeRequest(project, start, end);
    request.take.takeId = std::move(takeId);
    request.take.routes.clear();
    request.take.sourceSerial = "synthetic-unit-source";
    request.routes = {
        {"capture.audio.one", 0, 1},
        {"capture.audio.two", 1, std::nullopt},
    };
    request.graphRequest = graphRequest;
    request.callbackTimeout = std::chrono::milliseconds(500);
    request.sourcePrimeTimeout = std::chrono::seconds(2);
    return request;
}

bool wait_for_state(LiveAudioCapture& capture, LiveAudioCaptureState wanted) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        if (capture.poll().state == wanted)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return capture.poll().state == wanted;
}
} // namespace

TEST_CASE("LiveAudioCapture stays inert until explicit arm and output callbacks cannot arm it") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;

    CHECK(capture.poll().state == LiveAudioCaptureState::idle);
    CHECK(capture.poll().waitingFor == LiveAudioCaptureWait::none);
    const AudioCycle outputCycle = cycle(0, 64);
    capture.on_output(outputCycle, 0, 64, 91, true, false, false, true, true);
    CHECK(capture.poll().state == LiveAudioCaptureState::idle);
    CHECK(capture.poll().sourcePrimed == false);

    LiveAudioCaptureRequest invalid;
    invalid.take = takeRequest(project, 100, 200);
    invalid.graphRequest = 0;
    invalid.routes = {{"capture.audio.one", 0, std::nullopt}};
    std::string error;
    CHECK_FALSE(capture.begin(invalid, project, storage, error));
    CHECK_FALSE(error.empty());
    CHECK(state->createCalls == 0);
    CHECK(capture.poll().state == LiveAudioCaptureState::failed);
}

TEST_CASE("LiveAudioCapture holds input while stopped and rejects wrong graph generations") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    const auto request = controllerRequest(project, "capture.wrong-graph", 41, 1'000, 1'128);
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.2F);
    right.fill(-0.2F);
    const float* planes[] = {left.data(), right.data()};
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'000, 64), 64, planes)));
    CHECK(capture.poll().sourcePrimed);
    CHECK(capture.poll().waitingFor == LiveAudioCaptureWait::transport);
    CHECK(capture.poll().take.capturedFrames == 0);

    capture.on_output(cycle(10'000, 64), 936, 64, 42, true, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'064, 64), 64, planes)));
    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::interrupted));
    const AudioTakeReport expired = capture.drain();
    CHECK(expired.state == AudioTakeState::interrupted);
    CHECK(expired.reason == AudioTakeReason::clockMismatch);
    CHECK(expired.capturedFrames == 0);
    CHECK(expired.unknownResidual);
    {
        std::lock_guard lock(state->mutex);
        CHECK(state->spans.empty());
    }
}

TEST_CASE("LiveAudioCapture does not admit stopped transport input") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    const auto request = controllerRequest(project, "capture.stopped", 51, 1'000, 1'128);
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.3F);
    right.fill(-0.3F);
    const float* planes[] = {left.data(), right.data()};
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(20'000, 64), 64, planes)));
    capture.on_output(cycle(20'000, 64), 0, 64, 51, false, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(20'064, 64), 64, planes)));
    CHECK(capture.poll().transportObserved == false);
    CHECK(capture.poll().take.capturedFrames == 0);

    const AudioTakeReport stopped = capture.drain();
    CHECK(stopped.state == AudioTakeState::interrupted);
    CHECK(stopped.capturedFrames == 0);
    std::lock_guard lock(state->mutex);
    CHECK(state->spans.empty());
}

TEST_CASE("LiveAudioCapture interrupts on output stop and admits no later source blocks") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    const auto request = controllerRequest(project, "capture.output-stop", 56, 1'000, 5'000);
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.25F);
    right.fill(-0.5F);
    const float* planes[] = {left.data(), right.data()};
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'000, 64), 64, planes)));
    capture.on_output(cycle(10'000, 64), 936, 64, 56, true, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'064, 64), 64, planes)));
    capture.on_output(cycle(10'064, 64), 1'000, 64, 56, true, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'128, 64), 64, planes)));
    capture.on_output(cycle(10'128, 64), 1'064, 64, 56, true, false, false, true, true);

    capture.on_output(cycle(10'192, 64), 1'128, 64, 56, false, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'192, 64), 64, planes)));
    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::interrupted));
    const AudioTakeReport interrupted = capture.drain();
    CHECK(interrupted.state == AudioTakeState::interrupted);
    CHECK(interrupted.reason == AudioTakeReason::outputUnavailable);
    CHECK(interrupted.capturedFrames > 0);
    std::lock_guard lock(state->mutex);
    CHECK_FALSE(state->spans.empty());
}

TEST_CASE("LiveAudioCapture transitions from primed input to correlated finite completion") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    auto request = controllerRequest(project, "capture.complete", 61, 1'000, 1'128);
    request.take.placementDelayFrames = 130; // greater than two input/output quanta.
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.25F);
    right.fill(-0.5F);
    const float* planes[] = {left.data(), right.data()};

    // Source input is primed before any PLAYING output anchor; the block is staged
    // without writing, then the output lead-in anchors and clips it at S.
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'000, 64), 64, planes)));
    CHECK(capture.poll().sourcePrimed);
    CHECK(capture.poll().waitingFor == LiveAudioCaptureWait::transport);
    for (std::uint32_t block = 0; block < 6; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        const std::uint64_t timelineFrame = 936U + block * 64U;
        capture.on_output(cycle(graphFrame, 64), timelineFrame, 64, 61,
                          true, false, false, true, true);
    }
    for (std::uint32_t block = 1; block < 6; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        CHECK(detail::LiveAudioCaptureTestAccess::input(
            capture, inputBlock(cycle(graphFrame, 64), 64, planes)));
    }

    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::complete));
    const LiveAudioCaptureStatus status = capture.poll();
    CHECK(status.transportObserved);
    CHECK(status.commonClockObserved);
    CHECK(status.outputClockId == status.inputClockId);
    const AudioTakeReport complete = capture.drain();
    CHECK(complete.state == AudioTakeState::finalized);
    CHECK(complete.reason == AudioTakeReason::rangeComplete);
    CHECK(complete.clockId == status.outputClockId);
    CHECK(complete.actualRange.startFrame == 1'000);
    CHECK(complete.actualRange.endFrame == 1'128);
    CHECK(complete.capturedFrames == 128);
    CHECK(complete.gaps.empty());
    std::lock_guard lock(state->mutex);
    REQUIRE(state->finished);
    std::uint64_t written = 0;
    bool sawExactStart = false;
    for (const auto& span : state->spans) {
        CHECK(span.projectFrame >= request.take.startFrame);
        CHECK(span.projectFrame + span.frames <= request.take.endFrame);
        written += span.frames;
        if (span.projectFrame == request.take.startFrame) {
            sawExactStart = true;
            CHECK(span.sourceFrame == 10'194);
        }
    }
    CHECK(sawExactStart);
    CHECK(written == 128);
}

TEST_CASE("LiveAudioCapture maps early stop through the output watermark exactly once") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    auto request = controllerRequest(project, "capture.early-stop", 62, 1'000, 5'000);
    request.take.placementDelayFrames = 130;
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.25F);
    right.fill(-0.5F);
    const float* planes[] = {left.data(), right.data()};
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'000, 64), 64, planes)));
    for (std::uint32_t block = 0; block < 4; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        const std::uint64_t timelineFrame = 936U + block * 64U;
        capture.on_output(cycle(graphFrame, 64), timelineFrame, 64, 62,
                          true, false, false, true, true);
    }

    // Latest output end is 1192; placementDelay=130 confirms input through 1062.
    REQUIRE(capture.stop());
    CHECK(capture.poll().state == LiveAudioCaptureState::stopping);
    capture.on_output(cycle(10'256, 64), 1'192, 64, 62,
                      true, false, false, true, true);
    capture.on_output(cycle(10'320, 64), 1'256, 64, 62,
                      true, false, false, true, true);
    for (std::uint32_t block = 1; block < 4; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        CHECK(detail::LiveAudioCaptureTestAccess::input(
            capture, inputBlock(cycle(graphFrame, 64), 64, planes)));
    }
    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::complete));
    const AudioTakeReport report = capture.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.reason == AudioTakeReason::userStop);
    CHECK(report.actualRange.startFrame == 1'000);
    CHECK(report.actualRange.endFrame == 1'062);
    CHECK(report.capturedFrames == 62);
    CHECK(report.gaps.empty());
}

TEST_CASE("LiveAudioCapture interrupts when the output clock changes during a take") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    const auto request = controllerRequest(project, "capture.clock-change", 63, 1'000, 2'000);
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    capture.on_output(cycle(10'000, 64), 1'000, 64, 63, true,
                      false, false, true, true);
    capture.on_output(cycle(10'064, 64, 78), 1'064, 64, 63, true,
                      false, false, true, true);
    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::interrupted));
    const AudioTakeReport report = capture.drain();
    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::clockMismatch);
    CHECK(report.unknownResidual);
    CHECK(report.capturedFrames == 0);
}

TEST_CASE("LiveAudioCapture seals the last in-flight output reader before finalizing stop PCM") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    state->holdFirstAppend = true;
    MemoryStorage storage(state);
    LiveAudioCapture capture;
    const auto request = controllerRequest(project, "capture.stop-interleave", 64, 1'000, 2'000);
    std::string error;
    REQUIRE_MESSAGE(detail::LiveAudioCaptureTestAccess::begin(
                        capture, request, project, storage, error), error);

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.25F);
    right.fill(-0.5F);
    const float* planes[] = {left.data(), right.data()};
    capture.on_output(cycle(10'000, 64), 1'000, 64, 64,
                      true, false, false, true, true);
    CHECK(detail::LiveAudioCaptureTestAccess::input(
        capture, inputBlock(cycle(10'000, 64), 64, planes)));
    const bool writerEntered = state->wait_for_first_append();
    if (!writerEntered)
        state->release_first_append();
    REQUIRE(writerEntered);
    const bool readerHeld = detail::LiveAudioCaptureTestAccess::hold_output_reader(capture);
    if (!readerHeld)
        state->release_first_append();
    REQUIRE(readerHeld);

    std::atomic<bool> stopReturned{false};
    std::atomic<bool> stopSucceeded{false};
    std::thread stopThread([&] {
        stopSucceeded.store(capture.stop(), std::memory_order_release);
        stopReturned.store(true, std::memory_order_release);
    });
    const auto gateDeadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(25);
    while (!detail::LiveAudioCaptureTestAccess::output_sealed(capture) &&
           std::chrono::steady_clock::now() < gateDeadline)
        std::this_thread::yield();
    const bool gateClosed = detail::LiveAudioCaptureTestAccess::output_sealed(capture);
    CHECK(gateClosed);

    if (gateClosed) {
        // This reader entered before stop sealed publication, then completes its
        // cycle after the seal. Stop must wait and use its newer watermark.
        detail::LiveAudioCaptureTestAccess::process_output_for_held_reader(
            capture, cycle(10'064, 64), 1'064, 64, 64,
            true, false, false, true, true);
    }

    bool releasedWriterEarly = false;
    const auto completesWhileWriterHeld = [&](auto&& callback) {
        std::atomic<bool> returned{false};
        std::thread callbackThread([&] {
            callback();
            returned.store(true, std::memory_order_release);
        });
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(5);
        while (!returned.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        const bool returnedInTime = returned.load(std::memory_order_acquire);
        if (!returnedInTime) {
            releasedWriterEarly = true;
            state->release_first_append();
        }
        callbackThread.join();
        return returnedInTime;
    };

    bool outputCallbackReturned = false;
    bool nextInputAccepted = false;
    bool trailingInputAccepted = false;
    if (gateClosed) {
        outputCallbackReturned = completesWhileWriterHeld([&] {
            capture.on_output(cycle(10'128, 64), 1'128, 64, 64,
                              true, false, false, true, true);
        });
        nextInputAccepted = completesWhileWriterHeld([&] {
            nextInputAccepted = detail::LiveAudioCaptureTestAccess::input(
                capture, inputBlock(cycle(10'064, 64), 64, planes));
        });
        trailingInputAccepted = completesWhileWriterHeld([&] {
            trailingInputAccepted = detail::LiveAudioCaptureTestAccess::input(
                capture, inputBlock(cycle(10'128, 64), 64, planes));
        });
    }
    CHECK(outputCallbackReturned);
    CHECK(nextInputAccepted);
    CHECK(trailingInputAccepted);

    detail::LiveAudioCaptureTestAccess::release_output_reader(capture);
    const auto boundaryDeadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(15);
    while (!detail::LiveAudioCaptureTestAccess::stop_boundary_valid(capture) &&
           std::chrono::steady_clock::now() < boundaryDeadline)
        std::this_thread::yield();
    const bool boundaryPublished =
        detail::LiveAudioCaptureTestAccess::stop_boundary_valid(capture);
    CHECK(boundaryPublished);
    const bool stopWaitsForInFlightWriter =
        boundaryPublished && !stopReturned.load(std::memory_order_acquire);
    CHECK(stopWaitsForInFlightWriter);
    if (!stopWaitsForInFlightWriter) {
        releasedWriterEarly = true;
        state->release_first_append();
    }
    if (!releasedWriterEarly)
        state->release_first_append();
    stopThread.join();
    CHECK(stopSucceeded.load(std::memory_order_acquire));

    REQUIRE(wait_for_state(capture, LiveAudioCaptureState::complete));
    const AudioTakeReport report = capture.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.reason == AudioTakeReason::userStop);
    CHECK(report.actualRange.startFrame == 1'000);
    CHECK(report.actualRange.endFrame == 1'128);
    CHECK(report.capturedFrames == 128);
    CHECK(report.gaps.empty());
    {
        std::lock_guard lock(state->mutex);
        REQUIRE(state->spans.size() == 2);
        std::uint64_t written = 0;
        for (const auto& span : state->spans) {
            CHECK(span.projectFrame >= 1'000);
            CHECK(span.projectFrame + span.frames <= 1'128);
            written += span.frames;
        }
        CHECK(written == 128);
        CHECK(state->finished);
    }
}

TEST_CASE("LiveAudioCapture recorder clamps correlated input once to [S,E) and preserves placement delay") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    AudioTakeRecorder recorder;
    AudioTakeRequest request = takeRequest(project, 1'000, 1'200, 2);
    std::string error;
    REQUIRE_MESSAGE(recorder.begin(request, project, storage, error), error);

    for (std::uint32_t block = 0; block < 4; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        const std::uint64_t timelineFrame = 960U + block * 64U;
        recorder.publish_output({cycle(graphFrame, 64), timelineFrame, true});
    }

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.25F);
    right.fill(-0.5F);
    const float* planes[] = {left.data(), right.data()};
    for (std::uint32_t block = 0; block < 4; ++block) {
        const std::uint64_t graphFrame = 10'000U + block * 64U;
        const AudioInputBlock input = inputBlock(cycle(graphFrame, 64), 64, planes);
        CHECK(recorder.push_input(input));
    }

    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.reason == AudioTakeReason::rangeComplete);
    CHECK(report.requestedRange.startFrame == 1'000);
    CHECK(report.requestedRange.endFrame == 1'200);
    CHECK(report.actualRange.startFrame == 1'000);
    CHECK(report.actualRange.endFrame == 1'200);
    CHECK(report.capturedFrames == 200);
    CHECK(report.droppedFrames == 0);
    CHECK(report.gaps.empty());

    std::lock_guard lock(state->mutex);
    REQUIRE(state->finished);
    REQUIRE_FALSE(state->spans.empty());
    std::uint64_t written = 0;
    for (const auto& span : state->spans) {
        CHECK(span.projectFrame >= request.startFrame);
        CHECK(span.projectFrame + span.frames <= request.endFrame);
        CHECK(span.clockId == 77);
        CHECK(span.sampleRate == 48'000);
        REQUIRE(span.trackIds.size() == 2);
        CHECK(span.trackIds[0] == "capture.audio.one");
        CHECK(span.trackIds[1] == "capture.audio.two");
        written += span.frames;
        if (span.projectFrame == request.startFrame)
            CHECK(span.sourceFrame == 10'042); // placementDelayFrames is applied once.
    }
    CHECK(written == 200);
}

TEST_CASE("LiveAudioCapture recorder marks late input and clock discontinuity as incomplete evidence") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    AudioTakeRecorder recorder;
    AudioTakeRequest request = takeRequest(project, 1'000, 1'128);
    std::string error;
    REQUIRE_MESSAGE(recorder.begin(request, project, storage, error), error);

    recorder.publish_output({cycle(10'000, 64), 1'000, true});
    recorder.publish_output({cycle(10'064, 64), 1'064, true});
    recorder.publish_output({cycle(10'128, 64), 1'128, true});

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    left.fill(0.2F);
    right.fill(-0.2F);
    const float* planes[] = {left.data(), right.data()};
    CHECK(recorder.push_input(inputBlock(cycle(10'064, 64), 64, planes)));
    const AudioTakeReport late = recorder.drain();
    CHECK(late.state == AudioTakeState::finalized);
    CHECK(late.actualRange.startFrame == 1'000);
    CHECK(late.actualRange.endFrame == 1'128);
    CHECK(late.capturedFrames == 64);
    REQUIRE_FALSE(late.gaps.empty());
    CHECK(std::any_of(late.gaps.begin(), late.gaps.end(), [](const auto& gap) {
        return gap.startFrame == 1'000 && gap.endFrame == 1'064 && gap.exact &&
               gap.reason == AudioTakeGapReason::missingInput;
    }));

    auto mismatchState = std::make_shared<MemoryStoreState>();
    MemoryStorage mismatchStorage(mismatchState);
    AudioTakeRecorder mismatch;
    REQUIRE_MESSAGE(mismatch.begin(request, project, mismatchStorage, error), error);
    mismatch.publish_output({cycle(20'000, 64), 1'000, true});
    const AudioInputBlock wrongClock = inputBlock(cycle(20'000, 64, 78), 64, planes);
    CHECK_FALSE(mismatch.push_input(wrongClock));
    const AudioTakeReport interrupted = mismatch.drain();
    CHECK(interrupted.state == AudioTakeState::interrupted);
    CHECK(interrupted.reason == AudioTakeReason::clockMismatch);
    CHECK(interrupted.unknownResidual);

    auto discontinuityState = std::make_shared<MemoryStoreState>();
    MemoryStorage discontinuityStorage(discontinuityState);
    AudioTakeRecorder discontinuity;
    REQUIRE_MESSAGE(discontinuity.begin(request, project, discontinuityStorage, error), error);
    discontinuity.publish_output({cycle(30'000, 64), 1'000, true});
    const auto discontinuityFlags =
        static_cast<std::uint32_t>(AudioCycleFlag::position_valid) |
        static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
    discontinuity.publish_output({cycle(30'064, 64, 77, discontinuityFlags), 1'064, true});
    const AudioTakeReport brokenClock = discontinuity.drain();
    CHECK(brokenClock.state == AudioTakeState::interrupted);
    CHECK(brokenClock.reason == AudioTakeReason::clockDiscontinuity);
    CHECK(brokenClock.unknownResidual);
}

TEST_CASE("LiveAudioCapture recorder refuses to guess when a common graph timestamp is missing") {
    Project project = audioProject();
    auto state = std::make_shared<MemoryStoreState>();
    MemoryStorage storage(state);
    AudioTakeRecorder recorder;
    const AudioTakeRequest request = takeRequest(project, 1'000, 1'128);
    std::string error;
    REQUIRE_MESSAGE(recorder.begin(request, project, storage, error), error);
    recorder.publish_output({cycle(30'000, 64), 1'000, true});

    std::array<float, 64> left{};
    std::array<float, 64> right{};
    const float* planes[] = {left.data(), right.data()};
    const AudioInputBlock untimed = inputBlock(cycle(30'000, 64, 77, 0), 64, planes);
    CHECK_FALSE(recorder.push_input(untimed));
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::outputUnavailable);
    CHECK(report.unknownResidual);
}
