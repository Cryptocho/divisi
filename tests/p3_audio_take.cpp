#include <divisi/audio_take.hpp>
#include <doctest/doctest.h>

#include <algorithm>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using namespace divisi;

Project audioProject() {
    Project project;
    project.id = "project.audio-take";
    project.name = "Audio take fixture";
    project.revisionId = "revision.base";
    project.sampleRate = 48'000;
    Track left;
    left.id = "track.left";
    left.kind = TrackKind::audio;
    Track right;
    right.id = "track.right";
    right.kind = TrackKind::audio;
    Track instrument;
    instrument.id = "track.instrument";
    instrument.kind = TrackKind::instrument;
    project.tracks = {left, right, instrument};
    return project;
}

AudioTakeRequest takeRequest(const Project& project, std::uint64_t start,
                             std::uint64_t end) {
    AudioTakeRequest request;
    request.takeId = "take.test-1";
    request.projectId = project.id;
    request.sessionIdentity = "repository.test";
    request.branch = "main";
    request.expectedHead = project.revisionId;
    request.sessionEpoch = 7;
    request.sourceSerial = "1234";
    request.startFrame = start;
    request.endFrame = end;
    request.sampleRate = project.sampleRate;
    request.sourceChannels = 2;
    request.expectedClockId = 77;
    request.routes = {{"track.left", 0, std::nullopt},
                      {"track.right", 1, std::nullopt}};
    return request;
}

AudioCycle cycle(std::uint64_t position, std::uint64_t frames,
                 std::uint32_t clockId = 77, std::uint32_t rate = 48'000,
                 std::uint32_t extraFlags = 0) {
    return AudioCycle{clockId, position, frames, rate, 1, 0,
        static_cast<std::uint32_t>(AudioCycleFlag::position_valid) | extraFlags};
}

struct CapturedSpan {
    std::uint64_t frame{};
    std::vector<float> left;
    std::vector<float> right;
};

struct WriterState {
    std::mutex mutex;
    std::condition_variable changed;
    std::unordered_map<std::string, std::vector<CapturedSpan>> tracks;
    std::vector<AudioTakeGap> gaps;
    std::uint64_t appendCalls{};
    bool holdFirstAppend{};
    bool firstAppendEntered{};
    bool releaseFirstAppend{};
    std::optional<AudioTakeRange> finishRangeOverride;
    std::vector<AudioTakeGap> finishGapOverrides;
    bool finished{};
    std::size_t activeWriters{};
    AudioTakeReport lastCheckpoint;
    AudioTakeReport lastReport;

    bool waitForFirstAppend() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), [this] {
            return firstAppendEntered;
        });
    }
    bool waitForFinished() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), [this] {
            return finished;
        });
    }
    bool waitForAppendCount(std::uint64_t count) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), [this, count] {
            return appendCalls >= count;
        });
    }
    void release() {
        std::lock_guard lock(mutex);
        releaseFirstAppend = true;
        changed.notify_all();
    }
};

class TestWriter final : public AudioTakeWriter {
public:
    explicit TestWriter(std::shared_ptr<WriterState> state) : state_(std::move(state)) {
        std::lock_guard lock(state_->mutex);
        ++state_->activeWriters;
    }

    ~TestWriter() override {
        std::lock_guard lock(state_->mutex);
        --state_->activeWriters;
        state_->changed.notify_all();
    }

    bool append(const AudioTakePcmBlock& block, std::string&) override {
        std::unique_lock lock(state_->mutex);
        ++state_->appendCalls;
        state_->changed.notify_all();
        for (const AudioTakePcmTrack& track : block.tracks) {
            CapturedSpan span;
            span.frame = block.projectFrame;
            span.left.assign(track.left.begin(), track.left.end());
            span.right.assign(track.right.begin(), track.right.end());
            state_->tracks[std::string(track.trackId)].push_back(std::move(span));
        }
        if (state_->holdFirstAppend && state_->appendCalls == 1) {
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

    bool checkpoint(const AudioTakeReport& report, std::string&) override {
        std::lock_guard lock(state_->mutex);
        state_->lastCheckpoint = report;
        return true;
    }

    bool finish(AudioTakeReport& report, std::string&) override {
        std::lock_guard lock(state_->mutex);
        report.files.clear();
        for (const AudioTakeRoute& route : report.routes) {
            const auto found = state_->tracks.find(route.trackId);
            if (found == state_->tracks.end() || found->second.empty()) {
                continue;
            }
            std::uint64_t first = found->second.front().frame;
            std::uint64_t last = first;
            for (const CapturedSpan& span : found->second) {
                first = std::min(first, span.frame);
                const std::uint64_t spanFrames = span.left.size();
                last = std::max(last, span.frame + spanFrames);
            }
            report.files.push_back(AudioTakeFileMetadata{
                route.trackId,
                "takes/" + report.takeId + "/" + route.trackId + ".wav",
                "0123456789abcdef",
                report.sampleRate,
                static_cast<std::uint8_t>(route.inputRightChannel ? 2 : 1),
                first,
                last,
                last - first,
                report.state == AudioTakeState::finalized});
        }
        if (state_->finishRangeOverride)
            report.actualRange = *state_->finishRangeOverride;
        report.gaps.insert(report.gaps.end(), state_->finishGapOverrides.begin(),
                           state_->finishGapOverrides.end());
        state_->finished = true;
        state_->lastReport = report;
        state_->changed.notify_all();
        return true;
    }

private:
    std::shared_ptr<WriterState> state_;
};

class TestStorage final : public AudioTakeStorage {
public:
    explicit TestStorage(std::shared_ptr<WriterState> state) : state_(std::move(state)) {}

    std::unique_ptr<AudioTakeWriter> create(const AudioTakeRequest&,
                                            std::string& error) override {
        error.clear();
        return std::make_unique<TestWriter>(state_);
    }
    std::vector<AudioTakeReport> recover(std::string_view projectId,
                                         std::string& error) override {
        std::lock_guard lock(state_->mutex);
        if (state_->activeWriters != 0) {
            error = "test writer still holds exclusive take-store lock";
            return {};
        }
        error.clear();
        if (state_->finished && state_->lastReport.projectId == projectId) {
            return {state_->lastReport};
        }
        return {};
    }
    bool discard(std::string_view, std::string_view, std::string& error) override {
        error.clear();
        return true;
    }

private:
    std::shared_ptr<WriterState> state_;
};

AudioInputBlock inputBlock(const AudioCycle& stamp, std::uint32_t rate,
                           const float* const* planes, std::uint32_t frames,
                           std::uint64_t validMask = 3) {
    return AudioInputBlock{stamp, planes, frames, rate, 2, validMask};
}

const CapturedSpan* firstSpan(const std::shared_ptr<WriterState>& state,
                              std::string_view trackId) {
    const auto found = state->tracks.find(std::string(trackId));
    return found == state->tracks.end() || found->second.empty()
        ? nullptr : &found->second.front();
}

} // namespace

TEST_CASE("p3_audio_take_validation") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 10, 20);
    std::string error;
    CHECK(AudioTakeRecorder::validate_request(request, project, error));

    AudioTakeRequest badHead = request;
    badHead.expectedHead = "stale.head";
    CHECK_FALSE(AudioTakeRecorder::validate_request(badHead, project, error));

    AudioTakeRequest badChannel = request;
    badChannel.routes[1].inputLeftChannel = 2;
    CHECK_FALSE(AudioTakeRecorder::validate_request(badChannel, project, error));

    AudioTakeRequest badTrack = request;
    badTrack.routes[0].trackId = "track.instrument";
    CHECK_FALSE(AudioTakeRecorder::validate_request(badTrack, project, error));

    AudioTakeRequest badRate = request;
    badRate.sampleRate = 44'100;
    CHECK_FALSE(AudioTakeRecorder::validate_request(badRate, project, error));

    AudioTakeRequest overBudget = request;
    overBudget.maximumFramesPerBlock = 16'384;
    overBudget.ringSlots = 1'024;
    CHECK_FALSE(AudioTakeRecorder::validate_request(overBudget, project, error));

    auto recoveryState = std::make_shared<WriterState>();
    TestStorage recoveryStorage(recoveryState);
    CHECK(AudioTakeRecorder::recover(recoveryStorage, project.id, error).empty());
    CHECK(error.empty());
}

TEST_CASE("p3_audio_take_drain returns the writer's canonical finalized gaps and range") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 0, 8);
    auto state = std::make_shared<WriterState>();
    state->finishRangeOverride = AudioTakeRange{0, 4};
    state->finishGapOverrides.push_back(
        AudioTakeGap{0, 4, 3, AudioTakeGapReason::inputOverflow, true});
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.interrupt(AudioTakeReason::cancelled);
    const AudioTakeReport report = recorder.drain();

    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.actualRange.startFrame == 0);
    CHECK(report.actualRange.endFrame == 4);
    CHECK(std::any_of(report.gaps.begin(), report.gaps.end(), [](const auto& gap) {
        return gap.startFrame == 0 && gap.endFrame == 4 && gap.routeMask == 3 &&
               gap.reason == AudioTakeGapReason::inputOverflow && gap.exact;
    }));
    const auto recovered = AudioTakeRecorder::recover(storage, project.id, error);
    CHECK(error.empty());
    REQUIRE(recovered.size() == 1);
    CHECK(recovered.front().actualRange.startFrame == report.actualRange.startFrame);
    CHECK(recovered.front().actualRange.endFrame == report.actualRange.endFrame);
    CHECK(recovered.front().gaps.size() == report.gaps.size());
}

TEST_CASE("p3_audio_take_timestamp_alignment_and_trim") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 100, 112);
    request.placementDelayFrames = 2;
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    CHECK(recorder.status().state == AudioTakeState::recording);

    // Input arrives first and is not used as a time-zero anchor. It maps through
    // the separately published output anchor and is trimmed at [100,112).
    std::array<float, 8> leftFirst{0, 1, 2, 3, 4, 5, 6, 7};
    std::array<float, 8> rightFirst{100, 101, 102, 103, 104, 105, 106, 107};
    const float* planesFirst[] = {leftFirst.data(), rightFirst.data()};
    const AudioInputBlock first = inputBlock(cycle(998, 8), 48'000, planesFirst, 8);
    CHECK(recorder.push_input(first));
    recorder.publish_output(AudioTakeOutputCycle{cycle(1000, 6), 100, true});

    std::array<float, 8> leftSecond{8, 9, 10, 11, 12, 13, 14, 15};
    std::array<float, 8> rightSecond{108, 109, 110, 111, 112, 113, 114, 115};
    const float* planesSecond[] = {leftSecond.data(), rightSecond.data()};
    const AudioInputBlock second = inputBlock(cycle(1006, 8), 48'000, planesSecond, 8);
    CHECK(recorder.push_input(second));
    recorder.publish_output(AudioTakeOutputCycle{
        cycle(1006, 8, 77, 48'000,
              static_cast<std::uint32_t>(AudioCycleFlag::quantum_changed)),
        106, true});
    CHECK_FALSE(recorder.push_input(second));
    CHECK(recorder.status().reason == AudioTakeReason::rangeComplete);
    const auto lockedRecovery = AudioTakeRecorder::recover(storage, project.id, error);
    CHECK(lockedRecovery.empty());
    CHECK(error.find("exclusive") != std::string::npos);
    const AudioTakeReport report = recorder.drain();
    const auto recovered = AudioTakeRecorder::recover(storage, project.id, error);
    REQUIRE(recovered.size() == 1);
    CHECK(error.empty());
    CHECK(recovered.front().takeId == report.takeId);

    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.reason == AudioTakeReason::rangeComplete);
    CHECK(report.requestedRange.startFrame == 100);
    CHECK(report.requestedRange.endFrame == 112);
    CHECK(report.actualRange.startFrame == 100);
    CHECK(report.actualRange.endFrame == 112);
    CHECK(report.capturedFrames == 12);
    CHECK(report.gaps.empty());
    CHECK(report.sessionIdentity == "repository.test");
    CHECK(report.expectedHead == "revision.base");
    CHECK(report.sessionEpoch == 7);
    REQUIRE(report.routes.size() == 2);
    CHECK(report.routes[0].trackId == "track.left");
    CHECK(report.routes[1].trackId == "track.right");
    REQUIRE(report.files.size() == 2);
    CHECK(report.files[0].relativePath.find("takes/") == 0);
    CHECK(report.files[0].complete);

    const CapturedSpan* left = firstSpan(state, "track.left");
    REQUIRE(left != nullptr);
    REQUIRE(left->left.size() == 4);
    CHECK(left->frame == 100);
    CHECK(left->left[0] == doctest::Approx(4.0F));
    CHECK(left->left[3] == doctest::Approx(7.0F));
    const auto rightTrack = state->tracks.find("track.left");
    REQUIRE(rightTrack != state->tracks.end());
    REQUIRE(rightTrack->second.size() == 2);
    CHECK(rightTrack->second[1].left[0] == doctest::Approx(8.0F));
}

TEST_CASE("p3_audio_take_frame_zero_compensation_trims_negative_prefix") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 0, 6);
    request.placementDelayFrames = 2;
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(1000, 8), 0, true});

    std::array<float, 8> left{0, 1, 2, 3, 4, 5, 6, 7};
    std::array<float, 8> right{10, 11, 12, 13, 14, 15, 16, 17};
    const float* planes[] = {left.data(), right.data()};
    REQUIRE(recorder.push_input(inputBlock(cycle(1000, 8), 48'000, planes, 8)));
    const AudioTakeReport report = recorder.drain();

    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.reason == AudioTakeReason::rangeComplete);
    CHECK(report.actualRange.startFrame == 0);
    CHECK(report.actualRange.endFrame == 6);
    CHECK(report.capturedFrames == 6);
    CHECK(report.gaps.empty());
    CHECK_FALSE(report.unknownResidual);
    const CapturedSpan* captured = firstSpan(state, "track.left");
    REQUIRE(captured != nullptr);
    CHECK(captured->frame == 0);
    REQUIRE(captured->left.size() == 6);
    CHECK(captured->left[0] == doctest::Approx(2.0F));
    CHECK(captured->left[5] == doctest::Approx(7.0F));
}

TEST_CASE("p3_audio_take_two_channel_pulses") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 10, 18);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));

    // Output-first ordering is also valid. Distinct impulses prove the explicit
    // 2-channel -> 2-track route map is preserved rather than downmixed.
    recorder.publish_output(AudioTakeOutputCycle{cycle(500, 8), 10, true});
    std::array<float, 8> left{0, 1, 0, 0, 0, 0, 0, 0};
    std::array<float, 8> right{0, 0, 0, 0, 0, 0, 1, 0};
    const float* planes[] = {left.data(), right.data()};
    CHECK(recorder.push_input(inputBlock(cycle(500, 8), 48'000, planes, 8)));
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::finalized);
    REQUIRE(firstSpan(state, "track.left") != nullptr);
    REQUIRE(firstSpan(state, "track.right") != nullptr);
    CHECK(firstSpan(state, "track.left")->left[1] == doctest::Approx(1.0F));
    CHECK(firstSpan(state, "track.left")->left[6] == doctest::Approx(0.0F));
    CHECK(firstSpan(state, "track.right")->left[1] == doctest::Approx(0.0F));
    CHECK(firstSpan(state, "track.right")->left[6] == doctest::Approx(1.0F));
}

TEST_CASE("p3_audio_take_overflow_interior_and_tail") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 100, 120);
    request.maximumFramesPerBlock = 4;
    request.ringSlots = 3;
    auto state = std::make_shared<WriterState>();
    state->holdFirstAppend = true;
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(1000, 20), 100, true});

    std::array<float, 4> a{1, 1, 1, 1};
    std::array<float, 4> b{2, 2, 2, 2};
    const float* planes[] = {a.data(), b.data()};
    REQUIRE(recorder.push_input(inputBlock(cycle(1000, 4), 48'000, planes, 4)));
    REQUIRE(state->waitForFirstAppend());
    REQUIRE(recorder.push_input(inputBlock(cycle(1004, 4), 48'000, planes, 4)));
    REQUIRE(recorder.push_input(inputBlock(cycle(1008, 4), 48'000, planes, 4)));
    CHECK(recorder.push_input(inputBlock(cycle(1012, 4), 48'000, planes, 4)));
    CHECK(recorder.push_input(inputBlock(cycle(1016, 4), 48'000, planes, 4)));
    state->release();

    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.droppedFrames == 8);
    CHECK(report.actualRange.startFrame == 100);
    CHECK(report.actualRange.endFrame == 120);
    CHECK(report.capturedFrames == 12);
    CHECK_FALSE(report.unknownResidual);
    bool foundTailOverflow = false;
    for (const AudioTakeGap& gap : report.gaps) {
        if (gap.reason == AudioTakeGapReason::inputOverflow &&
            gap.startFrame == 112 && gap.endFrame == 120) {
            foundTailOverflow = true;
            CHECK(gap.routeMask == 3);
            CHECK(gap.exact);
        }
    }
    CHECK(foundTailOverflow);

    AudioTakeRequest interiorRequest = takeRequest(project, 100, 124);
    interiorRequest.takeId = "take.interior";
    interiorRequest.maximumFramesPerBlock = 4;
    interiorRequest.ringSlots = 3;
    auto interiorState = std::make_shared<WriterState>();
    interiorState->holdFirstAppend = true;
    TestStorage interiorStorage(interiorState);
    AudioTakeRecorder interiorRecorder;
    REQUIRE(interiorRecorder.begin(interiorRequest, project, interiorStorage, error));
    interiorRecorder.publish_output(AudioTakeOutputCycle{cycle(1000, 24), 100, true});
    REQUIRE(interiorRecorder.push_input(inputBlock(cycle(1000, 4), 48'000, planes, 4)));
    REQUIRE(interiorState->waitForFirstAppend());
    REQUIRE(interiorRecorder.push_input(inputBlock(cycle(1004, 4), 48'000, planes, 4)));
    REQUIRE(interiorRecorder.push_input(inputBlock(cycle(1008, 4), 48'000, planes, 4)));
    CHECK(interiorRecorder.push_input(inputBlock(cycle(1012, 4), 48'000, planes, 4)));
    CHECK(interiorRecorder.push_input(inputBlock(cycle(1016, 4), 48'000, planes, 4)));
    interiorState->release();
    REQUIRE(interiorState->waitForAppendCount(3));
    REQUIRE(interiorRecorder.push_input(inputBlock(cycle(1020, 4), 48'000, planes, 4)));
    const AudioTakeReport interiorReport = interiorRecorder.drain();
    CHECK(interiorReport.state == AudioTakeState::finalized);
    CHECK(interiorReport.droppedFrames == 8);
    CHECK(interiorReport.capturedFrames == 16);
    CHECK_FALSE(interiorReport.unknownResidual);
    bool foundInteriorOverflow = false;
    for (const AudioTakeGap& gap : interiorReport.gaps) {
        if (gap.reason == AudioTakeGapReason::inputOverflow &&
            gap.startFrame == 112 && gap.endFrame == 120) {
            foundInteriorOverflow = true;
            CHECK(gap.routeMask == 3);
            CHECK(gap.exact);
        }
    }
    CHECK(foundInteriorOverflow);
}

TEST_CASE("p3_audio_take_noncontiguous_tail_overflow_survives_recovery") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 0, 24);
    request.maximumFramesPerBlock = 4;
    request.ringSlots = 2;
    auto state = std::make_shared<WriterState>();
    state->holdFirstAppend = true;
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(1000, 24), 0, true});

    std::array<float, 4> left{1, 1, 1, 1};
    std::array<float, 4> right{2, 2, 2, 2};
    const float* planes[] = {left.data(), right.data()};
    REQUIRE(recorder.push_input(inputBlock(cycle(1000, 4), 48'000, planes, 4)));
    REQUIRE(state->waitForFirstAppend());
    REQUIRE(recorder.push_input(inputBlock(cycle(1004, 4), 48'000, planes, 4)));
    CHECK(recorder.push_input(inputBlock(cycle(1008, 4), 48'000, planes, 4)));
    // No input callback for [12,16); the next full-ring block is a second,
    // non-contiguous overflow range [16,20).
    CHECK(recorder.push_input(inputBlock(cycle(1016, 4), 48'000, planes, 4)));
    state->release();

    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.droppedFrames == 8);
    CHECK(report.capturedFrames == 8);
    CHECK_FALSE(report.unknownResidual);
    std::vector<AudioTakeRange> overflows;
    for (const AudioTakeGap& gap : report.gaps) {
        if (gap.reason == AudioTakeGapReason::inputOverflow) {
            overflows.push_back({gap.startFrame, gap.endFrame});
            CHECK(gap.routeMask == 3);
            CHECK(gap.exact);
        }
    }
    REQUIRE(overflows.size() == 2);
    CHECK(overflows[0].startFrame == 8);
    CHECK(overflows[0].endFrame == 12);
    CHECK(overflows[1].startFrame == 16);
    CHECK(overflows[1].endFrame == 20);

    const auto recovered = AudioTakeRecorder::recover(storage, project.id, error);
    REQUIRE(recovered.size() == 1);
    CHECK(error.empty());
    CHECK(recovered[0].droppedFrames == 8);
    REQUIRE(recovered[0].gaps.size() == report.gaps.size());
    CHECK(recovered[0].gaps[0].startFrame == report.gaps[0].startFrame);
    CHECK(recovered[0].gaps[0].endFrame == report.gaps[0].endFrame);
}

TEST_CASE("p3_audio_take_invalid_clock_and_unknown_residual") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 200, 220);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));

    std::array<float, 4> left{1, 2, 3, 4};
    std::array<float, 4> right{5, 6, 7, 8};
    const float* planes[] = {left.data(), right.data()};
    AudioCycle missingPosition = cycle(10'000, 4);
    missingPosition.flags = 0;
    CHECK_FALSE(recorder.push_input(inputBlock(missingPosition, 48'000, planes, 4)));
    REQUIRE(state->waitForFinished());
    CHECK(recorder.status().reason == AudioTakeReason::outputUnavailable);
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::outputUnavailable);
    CHECK(report.unknownResidual);
    REQUIRE(report.residualFromFrame.has_value());
    CHECK(*report.residualFromFrame == 200);
    CHECK(report.clockId == 0);
    CHECK(report.files.empty());
}

TEST_CASE("p3_audio_take_disconnect_retains_confirmed_span") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 20, 40);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(700, 6), 20, true});

    std::array<float, 6> left{1, 1, 1, 1, 1, 1};
    std::array<float, 6> right{2, 2, 2, 2, 2, 2};
    const float* planes[] = {left.data(), right.data()};
    REQUIRE(recorder.push_input(inputBlock(cycle(700, 6), 48'000, planes, 6)));
    recorder.interrupt(AudioTakeReason::sourceDisconnected);
    const AudioTakeReport report = recorder.drain();

    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::sourceDisconnected);
    CHECK(report.capturedFrames == 6);
    CHECK(report.actualRange.startFrame == 20);
    CHECK(report.actualRange.endFrame == 26);
    CHECK(report.unknownResidual);
    CHECK(report.residualFromFrame == 26);
    REQUIRE(report.files.size() == 2);
    CHECK_FALSE(report.files.front().complete);
}

TEST_CASE("p3_audio_take_channel_map_marks_per_track_loss") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 10, 14);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(200, 4), 10, true});

    std::array<float, 4> left{1, 0, 0, 0};
    const float* planes[] = {left.data(), nullptr};
    REQUIRE(recorder.push_input(inputBlock(cycle(200, 4), 48'000, planes, 4, 1)));
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::finalized);
    CHECK(report.droppedFrames == 0);
    REQUIRE(report.gaps.size() == 1);
    CHECK(report.gaps[0].startFrame == 10);
    CHECK(report.gaps[0].endFrame == 14);
    CHECK(report.gaps[0].routeMask == 2);
    CHECK(report.gaps[0].reason == AudioTakeGapReason::invalidChannel);
    REQUIRE(report.files.size() == 1);
    CHECK(report.files[0].trackId == "track.left");
}

TEST_CASE("p3_audio_take_cancel_keeps_only_confirmed_audio") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 0, 8);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(300, 4), 0, true});

    std::array<float, 4> left{1, 1, 1, 1};
    std::array<float, 4> right{2, 2, 2, 2};
    const float* planes[] = {left.data(), right.data()};
    REQUIRE(recorder.push_input(inputBlock(cycle(300, 4), 48'000, planes, 4)));
    recorder.interrupt(AudioTakeReason::cancelled);
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::cancelled);
    CHECK(report.capturedFrames == 4);
    CHECK(report.actualRange.endFrame == 4);
    CHECK(report.unknownResidual);
    CHECK(report.residualFromFrame == 4);
}

TEST_CASE("p3_audio_take_rejects_mismatched_live_clock_and_rate") {
    Project project = audioProject();
    AudioTakeRequest request = takeRequest(project, 0, 8);
    auto state = std::make_shared<WriterState>();
    TestStorage storage(state);
    AudioTakeRecorder recorder;
    std::string error;
    REQUIRE(recorder.begin(request, project, storage, error));
    recorder.publish_output(AudioTakeOutputCycle{cycle(100, 4), 0, true});

    std::array<float, 4> left{1, 1, 1, 1};
    std::array<float, 4> right{2, 2, 2, 2};
    const float* planes[] = {left.data(), right.data()};
    CHECK_FALSE(recorder.push_input(inputBlock(cycle(100, 4, 78), 48'000, planes, 4)));
    const AudioTakeReport report = recorder.drain();
    CHECK(report.state == AudioTakeState::interrupted);
    CHECK(report.reason == AudioTakeReason::clockMismatch);
    CHECK(report.unknownResidual);

    auto rateState = std::make_shared<WriterState>();
    TestStorage rateStorage(rateState);
    AudioTakeRecorder rateRecorder;
    REQUIRE(rateRecorder.begin(request, project, rateStorage, error));
    rateRecorder.publish_output(AudioTakeOutputCycle{cycle(200, 4, 77, 44'100), 0, true});
    const AudioTakeReport rateReport = rateRecorder.drain();
    CHECK(rateReport.state == AudioTakeState::interrupted);
    CHECK(rateReport.reason == AudioTakeReason::sampleRateMismatch);
    CHECK(rateReport.unknownResidual);

    auto inputRateState = std::make_shared<WriterState>();
    TestStorage inputRateStorage(inputRateState);
    AudioTakeRecorder inputRateRecorder;
    REQUIRE(inputRateRecorder.begin(request, project, inputRateStorage, error));
    inputRateRecorder.publish_output(AudioTakeOutputCycle{cycle(300, 4), 0, true});
    CHECK_FALSE(inputRateRecorder.push_input(
        inputBlock(cycle(300, 4), 44'100, planes, 4)));
    const AudioTakeReport inputRateReport = inputRateRecorder.drain();
    CHECK(inputRateReport.state == AudioTakeState::interrupted);
    CHECK(inputRateReport.reason == AudioTakeReason::sampleRateMismatch);
    CHECK(inputRateReport.unknownResidual);
}
