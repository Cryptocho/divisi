#include <divisi/live_audio_capture.hpp>


#include <divisi/audio_input.hpp>

#include <array>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace divisi {
namespace {

using SteadyClock = std::chrono::steady_clock;

[[nodiscard]] std::uint64_t steady_nanoseconds() noexcept {
    const auto value = std::chrono::duration_cast<std::chrono::nanoseconds>(
        SteadyClock::now().time_since_epoch()).count();
    return value > 0 ? static_cast<std::uint64_t>(value) : 0U;
}

[[nodiscard]] bool add_overflows(std::uint64_t left, std::uint64_t right) noexcept {
    return right > std::numeric_limits<std::uint64_t>::max() - left;
}

[[nodiscard]] bool cycle_rate_matches(const AudioCycle& cycle,
                                     std::uint32_t sampleRate) noexcept {
    if (cycle.rateNum == 0 || cycle.rateDen == 0 || sampleRate == 0)
        return false;
    return static_cast<std::uint64_t>(cycle.rateNum) ==
           static_cast<std::uint64_t>(cycle.rateDen) * sampleRate;
}

[[nodiscard]] bool cycle_has_timing_change(const AudioCycle& cycle) noexcept {
    return has_audio_cycle_flag(cycle, AudioCycleFlag::discontinuity) ||
           has_audio_cycle_flag(cycle, AudioCycleFlag::sample_rate_changed) ||
           has_audio_cycle_flag(cycle, AudioCycleFlag::quantum_changed);
}

[[nodiscard]] const char* reason_message(AudioTakeReason reason) noexcept {
    switch (reason) {
    case AudioTakeReason::none: return "";
    case AudioTakeReason::userStop: return "录音已按指定边界停止。";
    case AudioTakeReason::rangeComplete: return "录音区间已完成。";
    case AudioTakeReason::cancelled: return "录音已停止，保留可恢复内容。";
    case AudioTakeReason::sourceDisconnected:
        return "音频输入中断，已保留可恢复内容；请重新选择输入源后重试。";
    case AudioTakeReason::clockDiscontinuity:
        return "音频时钟不连续，录音已中断并保留可恢复内容。";
    case AudioTakeReason::clockMismatch:
        return "输入与播放图时钟不匹配，录音已中断。";
    case AudioTakeReason::sampleRateMismatch:
        return "音频输入采样率与工程不匹配，录音已中断。";
    case AudioTakeReason::outputUnavailable:
        return "播放输出不可用或已停止，录音已中断并保留可恢复内容。";
    case AudioTakeReason::writerFailure:
        return "录音写入失败，已保留可恢复内容。";
    case AudioTakeReason::inputOverflow:
        return "音频输入缓冲区溢出，缺口已记录。";
    case AudioTakeReason::invalidInput:
        return "音频输入数据无效，录音已中断。";
    }
    return "录音已中断并保留可恢复内容。";
}

[[nodiscard]] bool report_is_terminal(const AudioTakeReport& report) noexcept {
    return report.state == AudioTakeState::finalized ||
           report.state == AudioTakeState::interrupted ||
           report.state == AudioTakeState::failed;
}

} // namespace

struct LiveAudioCapture::Impl {
    AudioInput input;
    std::unique_ptr<AudioTakeRecorder> recorder;
    AudioTakeRecorder* outputRecorder{};
    std::atomic<AudioTakeRecorder*> publishedRecorder{nullptr};
    std::atomic<std::uint32_t> outputReaders{0};
    std::atomic<bool> outputSealed{false};

    mutable std::mutex controlMutex;
    std::condition_variable controlChanged;
    std::jthread watcher;
    std::atomic<bool> active{false};
    bool drained{false};
    bool sourceStopped{true};
    LiveAudioCaptureState state{LiveAudioCaptureState::idle};
    std::string message;
    AudioTakeReport lastReport;
    LiveAudioCaptureRequest request;
    std::vector<std::uint32_t> physicalChannels;
    std::vector<float> stagedPcm;
    std::array<const float*, 64> stagedPlanes{};
    AudioInputBlock stagedInput{};
    bool stagedValid{false};

    std::atomic<bool> acceptInput{false};
    std::atomic<bool> outputEnabled{false};
    std::atomic<bool> sourcePrimed{false};
    std::atomic<bool> transportObserved{false};
    std::atomic<bool> transportReady{false};
    std::atomic<bool> transportWasActive{false};
    std::atomic<bool> outputStopped{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> pushRejected{false};
    std::atomic<bool> inputStoppedByRecorder{false};
    std::atomic<bool> outputClockSeen{false};
    std::atomic<std::uint32_t> outputClockId{0};
    std::atomic<bool> inputClockSeen{false};
    std::atomic<std::uint32_t> inputClockId{0};
    std::atomic<std::uint64_t> confirmedOutputEnd{};
    std::atomic<bool> confirmedOutputEndValid{};
    std::atomic<std::uint64_t> stopBoundaryFrame{0};
    std::atomic<bool> stopBoundaryValid{false};
    std::atomic<std::uint64_t> beginNs{0};
    std::atomic<std::uint64_t> lastInputNs{0};
    std::atomic<std::uint64_t> inputCallbackCount{0};
    std::atomic<std::uint64_t> inputFrameCount{0};
    std::atomic<AudioTakeReason> pendingReason{AudioTakeReason::none};

    [[nodiscard]] bool enter_output_reader() noexcept {
        outputReaders.fetch_add(1, std::memory_order_seq_cst);
        if (outputSealed.load(std::memory_order_seq_cst)) {
            outputReaders.fetch_sub(1, std::memory_order_seq_cst);
            return false;
        }
        return true;
    }

    void leave_output_reader() noexcept {
        outputReaders.fetch_sub(1, std::memory_order_seq_cst);
    }

    void clear_realtime_state() noexcept {
        stagedValid = false;
        stagedPlanes.fill(nullptr);
        acceptInput.store(false, std::memory_order_relaxed);
        outputEnabled.store(true, std::memory_order_relaxed);
        sourcePrimed.store(false, std::memory_order_relaxed);
        transportObserved.store(false, std::memory_order_relaxed);
        transportReady.store(false, std::memory_order_relaxed);
        transportWasActive.store(false, std::memory_order_relaxed);
        outputStopped.store(false, std::memory_order_relaxed);
        stopRequested.store(false, std::memory_order_relaxed);
        pushRejected.store(false, std::memory_order_relaxed);
        inputStoppedByRecorder.store(false, std::memory_order_relaxed);
        outputClockSeen.store(false, std::memory_order_relaxed);
        inputClockSeen.store(false, std::memory_order_relaxed);
        inputClockId.store(0, std::memory_order_relaxed);
        outputClockId.store(0, std::memory_order_relaxed);
        confirmedOutputEnd.store(0, std::memory_order_relaxed);
        confirmedOutputEndValid.store(false, std::memory_order_relaxed);
        stopBoundaryFrame.store(0, std::memory_order_relaxed);
        stopBoundaryValid.store(false, std::memory_order_relaxed);
        outputSealed.store(false, std::memory_order_relaxed);
        beginNs.store(steady_nanoseconds(), std::memory_order_relaxed);
        lastInputNs.store(0, std::memory_order_relaxed);
        inputCallbackCount.store(0, std::memory_order_relaxed);
        inputFrameCount.store(0, std::memory_order_relaxed);
        pendingReason.store(AudioTakeReason::none, std::memory_order_relaxed);
    }

    void request_interrupt(AudioTakeReason reason) noexcept {
        if (reason == AudioTakeReason::none)
            reason = AudioTakeReason::invalidInput;
        AudioTakeReason expected = AudioTakeReason::none;
        static_cast<void>(pendingReason.compare_exchange_strong(
            expected, reason, std::memory_order_release, std::memory_order_relaxed));
        outputSealed.store(true, std::memory_order_seq_cst);
        acceptInput.store(false, std::memory_order_release);
        outputEnabled.store(false, std::memory_order_release);
    }

    void stage_input(const AudioInputBlock& block) noexcept {
        stagedValid = false;
        stagedInput = block;
        if (block.frames > request.take.maximumFramesPerBlock) {
            stagedInput.planes = nullptr;
            stagedInput.validChannelMask = 0;
            stagedValid = true;
            return;
        }
        std::uint64_t mask = block.validChannelMask;
        for (std::uint32_t channel = 0; channel < block.channels; ++channel) {
            const std::uint64_t bit = std::uint64_t{1} << channel;
            const float* source = block.planes[channel];
            if ((mask & bit) == 0 || source == nullptr) {
                mask &= ~bit;
                stagedPlanes[channel] = nullptr;
                continue;
            }
            float* destination = stagedPcm.data() +
                static_cast<std::size_t>(channel) * request.take.maximumFramesPerBlock;
            for (std::uint32_t frame = 0; frame < block.frames; ++frame)
                destination[frame] = source[frame];
            stagedPlanes[channel] = destination;
        }
        for (std::uint32_t channel = block.channels; channel < stagedPlanes.size(); ++channel)
            stagedPlanes[channel] = nullptr;
        stagedInput.planes = stagedPlanes.data();
        stagedInput.validChannelMask = mask;
        stagedValid = true;
    }

    [[nodiscard]] bool submit_input(const AudioInputBlock& block) noexcept {
        if (!has_audio_cycle_flag(block.cycle, AudioCycleFlag::position_valid)) {
            request_interrupt(AudioTakeReason::clockDiscontinuity);
            return false;
        }
        if (cycle_has_timing_change(block.cycle) || block.cycle.duration != block.frames) {
            request_interrupt(AudioTakeReason::clockDiscontinuity);
            return false;
        }
        if (!cycle_rate_matches(block.cycle, request.take.sampleRate)) {
            request_interrupt(AudioTakeReason::clockMismatch);
            return false;
        }
        if (request.take.expectedClockId &&
            block.cycle.clockId != *request.take.expectedClockId) {
            request_interrupt(AudioTakeReason::clockMismatch);
            return false;
        }
        if (!outputClockSeen.load(std::memory_order_acquire) ||
            block.cycle.clockId != outputClockId.load(std::memory_order_acquire)) {
            request_interrupt(AudioTakeReason::clockMismatch);
            return false;
        }
        if (outputRecorder == nullptr) {
            request_interrupt(AudioTakeReason::invalidInput);
            return false;
        }
        if (!outputRecorder->push_input(block)) {
            acceptInput.store(false, std::memory_order_release);
            inputStoppedByRecorder.store(true, std::memory_order_release);
            pushRejected.store(true, std::memory_order_release);
            return true; // The control watcher distinguishes clean end from rejection.
        }
        return true;
    }

    static bool input_callback(void* context, const AudioInputBlock& block) noexcept {
        auto* self = static_cast<Impl*>(context);
        if (self == nullptr)
            return false;

        self->inputCallbackCount.fetch_add(1, std::memory_order_relaxed);
        self->inputFrameCount.fetch_add(block.frames, std::memory_order_relaxed);
        self->lastInputNs.store(steady_nanoseconds(), std::memory_order_release);

        if (self->outputRecorder == nullptr)
            return false;
        if (self->inputStoppedByRecorder.load(std::memory_order_acquire))
            return true;
        if (block.sampleRate == 0 || block.sampleRate != self->request.take.sampleRate) {
            self->request_interrupt(AudioTakeReason::sampleRateMismatch);
            return false;
        }
        if (block.channels != self->physicalChannels.size() || block.frames == 0 ||
            (block.frames <= self->request.take.maximumFramesPerBlock && block.planes == nullptr)) {
            self->request_interrupt(AudioTakeReason::invalidInput);
            return false;
        }

        self->sourcePrimed.store(true, std::memory_order_release);
        if (has_audio_cycle_flag(block.cycle, AudioCycleFlag::position_valid) &&
            cycle_rate_matches(block.cycle, self->request.take.sampleRate)) {
            self->inputClockId.store(block.cycle.clockId, std::memory_order_relaxed);
            self->inputClockSeen.store(true, std::memory_order_release);
        }
        if (!self->outputEnabled.load(std::memory_order_acquire) ||
            self->outputStopped.load(std::memory_order_acquire))
            return true;

        if (!self->transportReady.load(std::memory_order_acquire)) {
            const bool stageable =
                has_audio_cycle_flag(block.cycle, AudioCycleFlag::position_valid) &&
                !cycle_has_timing_change(block.cycle) &&
                block.cycle.duration == block.frames &&
                cycle_rate_matches(block.cycle, self->request.take.sampleRate) &&
                (!self->request.take.expectedClockId ||
                 block.cycle.clockId == *self->request.take.expectedClockId);
            if (stageable)
                self->stage_input(block);
            else
                self->stagedValid = false;
            return true;
        }

        self->acceptInput.store(true, std::memory_order_release);
        if (!self->outputEnabled.load(std::memory_order_acquire) ||
            self->outputStopped.load(std::memory_order_acquire) ||
            !self->transportReady.load(std::memory_order_acquire)) {
            self->acceptInput.store(false, std::memory_order_release);
            return true;
        }

        if (self->stagedValid) {
            const AudioInputBlock staged = self->stagedInput;
            self->stagedValid = false;
            if (!self->submit_input(staged))
                return false;
        }
        if (!self->outputEnabled.load(std::memory_order_acquire) ||
            self->outputStopped.load(std::memory_order_acquire) ||
            !self->transportReady.load(std::memory_order_acquire)) {
            self->acceptInput.store(false, std::memory_order_release);
            return true;
        }
        return self->submit_input(block);
    }

    void set_state_from_report_locked(const AudioTakeReport& report) {
        if (report.state == AudioTakeState::finalized) {
            state = LiveAudioCaptureState::complete;
            message = reason_message(report.reason);
            return;
        }
        if (report.state == AudioTakeState::interrupted) {
            state = LiveAudioCaptureState::interrupted;
            message = reason_message(report.reason);
            return;
        }
        if (report.state == AudioTakeState::failed) {
            state = LiveAudioCaptureState::failed;
            message = report.message.empty() ? reason_message(report.reason) : report.message;
            return;
        }
        if (stopRequested.load(std::memory_order_acquire) ||
            report.state == AudioTakeState::stopping) {
            state = LiveAudioCaptureState::stopping;
        } else if (!sourcePrimed.load(std::memory_order_acquire)) {
            state = LiveAudioCaptureState::connecting;
        } else if (!transportObserved.load(std::memory_order_acquire)) {
            state = LiveAudioCaptureState::waitingForTransport;
        } else {
            state = LiveAudioCaptureState::recording;
        }
        if (report.reason != AudioTakeReason::none)
            message = reason_message(report.reason);
    }

    void stop_source_locked() noexcept {
        if (!sourceStopped) {
            acceptInput.store(false, std::memory_order_release);
            input.stop();
            sourceStopped = true;
        }
    }

    void watch(std::stop_token token) noexcept {
        std::unique_lock lock(controlMutex);
        while (!token.stop_requested()) {
            if (!active.load(std::memory_order_acquire) || drained || recorder == nullptr)
                return;

            AudioTakeReport report = recorder->status();
            if (report_is_terminal(report)) {
                active.store(false, std::memory_order_release);
                outputSealed.store(true, std::memory_order_seq_cst);
                outputEnabled.store(false, std::memory_order_release);
                acceptInput.store(false, std::memory_order_release);
                stop_source_locked();
                set_state_from_report_locked(report);
                controlChanged.notify_all();
                return;
            }

            AudioTakeReason reason = pendingReason.load(std::memory_order_acquire);
            const auto now = steady_nanoseconds();
            const bool primed = sourcePrimed.load(std::memory_order_acquire);
            const std::uint64_t lastInput = lastInputNs.load(std::memory_order_acquire);
            if (reason == AudioTakeReason::none &&
                !inputStoppedByRecorder.load(std::memory_order_acquire) &&
                report.reason != AudioTakeReason::rangeComplete) {
                const auto inputStats = input.stats();
                if (inputStats.state == AudioInputState::error ||
                    (primed && lastInput != 0 &&
                     now - lastInput > static_cast<std::uint64_t>(request.callbackTimeout.count()) *
                                           1'000'000ULL) ||
                    (!primed && now - beginNs.load(std::memory_order_acquire) >
                     static_cast<std::uint64_t>(request.sourcePrimeTimeout.count()) *
                         1'000'000ULL)) {
                    reason = AudioTakeReason::sourceDisconnected;
                }
            }
            if (reason == AudioTakeReason::none &&
                pushRejected.exchange(false, std::memory_order_acq_rel)) {
                report = recorder->status();
                if (report.reason != AudioTakeReason::rangeComplete &&
                    report.reason != AudioTakeReason::userStop)
                    reason = report.reason != AudioTakeReason::none
                        ? report.reason : AudioTakeReason::invalidInput;
            }
            if (reason == AudioTakeReason::none &&
                outputStopped.load(std::memory_order_acquire) &&
                !(report.reason == AudioTakeReason::rangeComplete ||
                  (inputStoppedByRecorder.load(std::memory_order_acquire) &&
                   report.reason == AudioTakeReason::userStop))) {
                reason = AudioTakeReason::outputUnavailable;
            }

            if (reason != AudioTakeReason::none) {
                report = recorder->status();
                if (report_is_terminal(report)) {
                    active.store(false, std::memory_order_release);
                    outputSealed.store(true, std::memory_order_seq_cst);
                    outputEnabled.store(false, std::memory_order_release);
                    acceptInput.store(false, std::memory_order_release);
                    stop_source_locked();
                    set_state_from_report_locked(report);
                    controlChanged.notify_all();
                    return;
                }
                active.store(false, std::memory_order_release);
                outputSealed.store(true, std::memory_order_seq_cst);
                outputEnabled.store(false, std::memory_order_release);
                acceptInput.store(false, std::memory_order_release);
                recorder->interrupt(reason);
                stop_source_locked();
                report = recorder->status();
                if (report.state == AudioTakeState::recording ||
                    report.state == AudioTakeState::stopping)
                    state = LiveAudioCaptureState::interrupted;
                else
                    set_state_from_report_locked(report);
                message = reason_message(reason);
                controlChanged.notify_all();
                return;
            }

            set_state_from_report_locked(report);
            controlChanged.wait_for(lock, std::chrono::milliseconds(20), [&] {
                const bool normalInputEnd =
                    report.reason == AudioTakeReason::rangeComplete ||
                    (inputStoppedByRecorder.load(std::memory_order_acquire) &&
                     report.reason == AudioTakeReason::userStop);
                return token.stop_requested() ||
                       pendingReason.load(std::memory_order_acquire) != AudioTakeReason::none ||
                       pushRejected.load(std::memory_order_acquire) ||
                       (outputStopped.load(std::memory_order_acquire) && !normalInputEnd);
            });
        }
    }

    [[nodiscard]] LiveAudioCaptureStatus status_locked() const {
        LiveAudioCaptureStatus result;
        result.state = state;
        result.graphRequest = request.graphRequest;
        result.outputClockId = outputClockId.load(std::memory_order_acquire);
        result.inputClockId = inputClockId.load(std::memory_order_acquire);
        result.commonClockObserved =
            outputClockSeen.load(std::memory_order_acquire) &&
            inputClockSeen.load(std::memory_order_acquire) &&
            result.outputClockId == result.inputClockId;
        result.sourcePrimed = sourcePrimed.load(std::memory_order_acquire);
        result.transportObserved = transportObserved.load(std::memory_order_acquire);
        result.inputCallbacks = inputCallbackCount.load(std::memory_order_acquire);
        result.inputFrames = inputFrameCount.load(std::memory_order_acquire);
        result.inputState = input.stats().state;
        result.message = message;
        result.reason = pendingReason.load(std::memory_order_acquire);
        if (recorder != nullptr && !drained) {
            result.take = recorder->status();
            if (result.take.reason != AudioTakeReason::none)
                result.reason = result.take.reason;
        } else {
            result.take = lastReport;
            if (result.take.reason != AudioTakeReason::none)
                result.reason = result.take.reason;
        }
        if (report_is_terminal(result.take)) {
            result.state = result.take.state == AudioTakeState::finalized
                ? LiveAudioCaptureState::complete
                : (result.take.state == AudioTakeState::interrupted
                    ? LiveAudioCaptureState::interrupted : LiveAudioCaptureState::failed);
        } else if (active.load(std::memory_order_acquire) &&
                   state != LiveAudioCaptureState::stopping) {
            if (result.reason == AudioTakeReason::rangeComplete ||
                result.reason == AudioTakeReason::userStop)
                result.state = LiveAudioCaptureState::stopping;
            else if (result.reason != AudioTakeReason::none)
                result.state = LiveAudioCaptureState::interrupted;
            else if (!result.sourcePrimed)
                result.state = LiveAudioCaptureState::connecting;
            else if (!result.transportObserved)
                result.state = LiveAudioCaptureState::waitingForTransport;
            else
                result.state = LiveAudioCaptureState::recording;
        }
        result.waitingFor = result.state == LiveAudioCaptureState::connecting
            ? LiveAudioCaptureWait::source
            : (result.state == LiveAudioCaptureState::waitingForTransport
                ? LiveAudioCaptureWait::transport : LiveAudioCaptureWait::none);
        if (result.message.empty() && result.reason != AudioTakeReason::none)
            result.message = reason_message(result.reason);
        return result;
    }

    void process_output(const AudioCycle& cycle,
                        std::uint64_t timelineStart,
                        std::uint32_t frames,
                        std::uint64_t graphRequest,
                        bool playing,
                        bool loopActive,
                        bool audition,
                        bool graphValid,
                        bool renderSucceeded) noexcept;
};

void LiveAudioCapture::Impl::process_output(const AudioCycle& cycle,
                                            std::uint64_t timelineStart,
                                            std::uint32_t frames,
                                            std::uint64_t graphRequest,
                                            bool playing,
                                            bool loopActive,
                                            bool audition,
                                            bool graphValid,
                                            bool renderSucceeded) noexcept {
    AudioTakeRecorder* recorder = publishedRecorder.load(std::memory_order_seq_cst);
    if (recorder == nullptr || !outputEnabled.load(std::memory_order_acquire))
        return;

    if (!playing) {
        transportReady.store(false, std::memory_order_release);
        acceptInput.store(false, std::memory_order_release);
        if (transportObserved.load(std::memory_order_acquire)) {
            outputStopped.store(true, std::memory_order_release);
            outputEnabled.store(false, std::memory_order_release);
        }
        return;
    }
    AudioTakeReason failure = AudioTakeReason::none;
    if (!graphValid || !renderSucceeded || graphRequest != request.graphRequest) {
        failure = graphRequest != request.graphRequest
            ? AudioTakeReason::clockMismatch : AudioTakeReason::outputUnavailable;
    } else if (loopActive || audition) {
        failure = AudioTakeReason::outputUnavailable;
    } else if (!has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid) ||
               cycle_has_timing_change(cycle) || frames == 0 || cycle.duration != frames) {
        failure = AudioTakeReason::clockDiscontinuity;
    } else if (!cycle_rate_matches(cycle, request.take.sampleRate)) {
        failure = AudioTakeReason::sampleRateMismatch;
    } else if (request.take.expectedClockId &&
               cycle.clockId != *request.take.expectedClockId) {
        failure = AudioTakeReason::clockMismatch;
    }

    if (failure == AudioTakeReason::none) {
        if (outputClockSeen.load(std::memory_order_acquire)) {
            if (outputClockId.load(std::memory_order_acquire) != cycle.clockId)
                failure = AudioTakeReason::clockMismatch;
        } else {
            outputClockId.store(cycle.clockId, std::memory_order_relaxed);
            outputClockSeen.store(true, std::memory_order_release);
        }
    }
    if (failure != AudioTakeReason::none) {
        request_interrupt(failure);
        return;
    }

    if (add_overflows(timelineStart, frames)) {
        request_interrupt(AudioTakeReason::clockDiscontinuity);
        return;
    }
    const auto& range = request.take;
    const bool observed = transportObserved.load(std::memory_order_acquire);
    // Input frame E maps to an output watermark at E + placementDelayFrames.
    const std::uint64_t captureEnd = stopBoundaryValid.load(std::memory_order_acquire)
        ? stopBoundaryFrame.load(std::memory_order_relaxed) : range.endFrame;
    std::uint64_t outputEndLimit{};
    if (add_overflows(captureEnd, request.take.placementDelayFrames)) {
        request_interrupt(AudioTakeReason::clockDiscontinuity);
        return;
    }
    outputEndLimit = captureEnd + request.take.placementDelayFrames;
    if (!observed && (timelineStart > range.startFrame || timelineStart >= range.endFrame)) {
        request_interrupt(AudioTakeReason::outputUnavailable);
        return;
    }
    if (timelineStart >= outputEndLimit)
        return;

    const std::uint64_t timelineEnd = timelineStart + frames;
    recorder->publish_output(AudioTakeOutputCycle{cycle, timelineStart, true});
    confirmedOutputEnd.store(timelineEnd, std::memory_order_release);
    confirmedOutputEndValid.store(true, std::memory_order_release);
    if (!observed) {
        transportObserved.store(true, std::memory_order_release);
        transportReady.store(true, std::memory_order_release);
        if (sourcePrimed.load(std::memory_order_acquire) &&
            outputEnabled.load(std::memory_order_acquire) &&
            !outputStopped.load(std::memory_order_acquire))
            acceptInput.store(true, std::memory_order_release);
    }
}

LiveAudioCapture::LiveAudioCapture() : impl_(std::make_unique<Impl>()) {}

LiveAudioCapture::~LiveAudioCapture() {
    if (impl_)
        static_cast<void>(drain());
}

bool LiveAudioCapture::begin(const LiveAudioCaptureRequest& request,
                             const Project& project,
                             AudioTakeStorage& storage,
                             std::string& error) {
    return begin_internal(request, project, storage, error, true);
}

bool LiveAudioCapture::begin_internal(const LiveAudioCaptureRequest& request,
                                      const Project& project,
                                      AudioTakeStorage& storage,
                                      std::string& error,
                                      bool startNativeInput) {
    auto& self = *impl_;
    std::unique_lock lock(self.controlMutex);
    if (self.active.load(std::memory_order_acquire) ||
        (self.recorder != nullptr && !self.drained)) {
        error = "已有录音尚未停止并排空。";
        return false;
    }
    if (self.watcher.joinable()) {
        self.watcher.request_stop();
        self.controlChanged.notify_all();
        lock.unlock();
        self.watcher.join();
        lock.lock();
    }

    const auto fail = [&](std::string message) {
        self.state = LiveAudioCaptureState::failed;
        self.message = message;
        error = std::move(message);
        return false;
    };
    if (request.graphRequest == 0)
        return fail("录音请求缺少已准备的播放图编号。");
    if (request.take.sourceSerial.empty())
        return fail("请选择一个有效的音频输入源。");
    if (request.take.routes.size() != 0)
        return fail("录音路由必须通过物理输入通道明确指定。");
    if (request.routes.empty() || request.routes.size() > 64)
        return fail("录音至少需要一条且不超过 64 条音轨路由。");
    const auto signedFrameLimit =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (request.take.startFrame >= request.take.endFrame ||
        request.take.endFrame > signedFrameLimit ||
        request.take.placementDelayFrames > signedFrameLimit)
        return fail("录音帧区间或补偿帧超出有效有符号范围。");
    if (project.sampleRate == 0 || request.take.sampleRate != project.sampleRate)
        return fail("录音采样率必须与工程采样率一致。");
    if (request.callbackTimeout < std::chrono::milliseconds(50) ||
        request.callbackTimeout > std::chrono::seconds(5) ||
        request.sourcePrimeTimeout < std::chrono::milliseconds(100) ||
        request.sourcePrimeTimeout > std::chrono::seconds(30))
        return fail("输入等待时间超出安全上限。");

    std::set<std::uint32_t> unionChannels;
    std::set<std::string, std::less<>> trackIds;
    for (const auto& route : request.routes) {
        if (route.trackId.empty() || !trackIds.insert(route.trackId).second)
            return fail("录音路由包含空白或重复音轨。");
        unionChannels.insert(route.leftSourceChannel);
        if (route.rightSourceChannel)
            unionChannels.insert(*route.rightSourceChannel);
    }
    if (unionChannels.empty() || unionChannels.size() > 64)
        return fail("选择的物理输入通道数量无效。");
    std::vector<std::uint32_t> physicalChannels(unionChannels.begin(), unionChannels.end());

    AudioTakeRequest recorderRequest = request.take;
    recorderRequest.routes.clear();
    recorderRequest.sourceChannels = static_cast<std::uint32_t>(physicalChannels.size());
    for (const auto& route : request.routes) {
        const auto left = std::lower_bound(physicalChannels.begin(), physicalChannels.end(),
                                           route.leftSourceChannel);
        if (left == physicalChannels.end() || *left != route.leftSourceChannel)
            return fail("录音路由引用了无效的物理输入通道。");
        AudioTakeRoute mapped;
        mapped.trackId = route.trackId;
        mapped.inputLeftChannel = static_cast<std::uint8_t>(left - physicalChannels.begin());
        if (route.rightSourceChannel) {
            const auto right = std::lower_bound(physicalChannels.begin(), physicalChannels.end(),
                                                *route.rightSourceChannel);
            if (right == physicalChannels.end() || *right != *route.rightSourceChannel)
                return fail("录音路由引用了无效的物理输入通道。");
            mapped.inputRightChannel = static_cast<std::uint8_t>(right - physicalChannels.begin());
        }
        recorderRequest.routes.push_back(std::move(mapped));
    }
    if (!AudioTakeRecorder::validate_request(recorderRequest, project, error)) {
        self.state = LiveAudioCaptureState::failed;
        self.message = error;
        return false;
    }
    std::vector<float> stagedPcm;
    try {
        stagedPcm.resize(physicalChannels.size() *
                         static_cast<std::size_t>(recorderRequest.maximumFramesPerBlock));
    } catch (...) {
        return fail("无法预分配有界的输入对齐缓冲区。");
    }

    if (startNativeInput) {
        std::vector<AudioInputSource> sources;
        try {
            sources = AudioInput::enumerate_sources();
        } catch (...) {
            return fail("无法读取当前音频输入源清单；请刷新后重新选择。");
        }
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return item.serial == request.take.sourceSerial;
        });
        if (source == sources.end() || source->channel_count == 0)
            return fail("所选音频输入源已不可用；请刷新并明确重新选择。");
        if (std::any_of(physicalChannels.begin(), physicalChannels.end(),
                        [&](std::uint32_t channel) { return channel >= source->channel_count; }))
            return fail("录音路由引用了所选输入源不存在的物理通道。");
    }
    auto recorder = std::make_unique<AudioTakeRecorder>();
    if (!recorder->begin(recorderRequest, project, storage, error)) {
        self.state = LiveAudioCaptureState::failed;
        self.message = error;
        return false;
    }

    self.request = request;
    self.request.take = std::move(recorderRequest);
    self.physicalChannels = std::move(physicalChannels);
    self.stagedPcm = std::move(stagedPcm);
    self.recorder = std::move(recorder);
    self.outputRecorder = self.recorder.get();
    self.lastReport = {};
    self.drained = false;
    self.active.store(true, std::memory_order_release);
    self.sourceStopped = !startNativeInput;
    self.message.clear();
    self.state = LiveAudioCaptureState::connecting;
    self.clear_realtime_state();
    self.publishedRecorder.store(self.outputRecorder, std::memory_order_seq_cst);

    if (startNativeInput) {
        AudioInputConfig inputConfig;
        inputConfig.source_serial = request.take.sourceSerial;
        inputConfig.channels = self.physicalChannels;
        inputConfig.sample_rate = request.take.sampleRate;
        if (!self.input.start(inputConfig, &Impl::input_callback, &self)) {
            self.outputSealed.store(true, std::memory_order_seq_cst);
            self.publishedRecorder.store(nullptr, std::memory_order_seq_cst);
            while (self.outputReaders.load(std::memory_order_seq_cst) != 0)
                std::this_thread::yield();
            self.recorder->interrupt(AudioTakeReason::sourceDisconnected);
            self.input.stop();
            self.sourceStopped = true;
            self.lastReport = self.recorder->drain();
            self.drained = true;
            self.active.store(false, std::memory_order_release);
            self.state = LiveAudioCaptureState::failed;
            self.message = "无法连接所选音频输入源；已保留恢复记录（如有数据）。";
            error = self.message;
            return false;
        }
    }
    try {
        self.watcher = std::jthread([&self](std::stop_token token) { self.watch(token); });
    } catch (...) {
        self.acceptInput.store(false, std::memory_order_release);
        self.outputSealed.store(true, std::memory_order_seq_cst);
        self.publishedRecorder.store(nullptr, std::memory_order_seq_cst);
        while (self.outputReaders.load(std::memory_order_seq_cst) != 0)
            std::this_thread::yield();
        self.recorder->interrupt(AudioTakeReason::outputUnavailable);
        self.stop_source_locked();
        self.lastReport = self.recorder->drain();
        self.drained = true;
        self.active.store(false, std::memory_order_release);
        self.state = LiveAudioCaptureState::failed;
        self.message = "无法启动录音监视器；已保留恢复记录（如有数据）。";
        error = self.message;
        return false;
    }
    error.clear();
    return true;
}

namespace detail {

bool LiveAudioCaptureTestAccess::begin(LiveAudioCapture& capture,
                                       const LiveAudioCaptureRequest& request,
                                       const Project& project,
                                       AudioTakeStorage& storage,
                                       std::string& error) {
    return capture.begin_internal(request, project, storage, error, false);
}

bool LiveAudioCaptureTestAccess::input(LiveAudioCapture& capture,
                                       const AudioInputBlock& block) noexcept {
    if (!capture.impl_)
        return false;
    return LiveAudioCapture::Impl::input_callback(capture.impl_.get(), block);
}

bool LiveAudioCaptureTestAccess::hold_output_reader(LiveAudioCapture& capture) noexcept {
    return capture.impl_ != nullptr && capture.impl_->enter_output_reader();
}

void LiveAudioCaptureTestAccess::process_output_for_held_reader(
    LiveAudioCapture& capture, const AudioCycle& cycle,
    std::uint64_t timelineStart, std::uint32_t frames,
    std::uint64_t graphRequest, bool playing, bool loopActive,
    bool audition, bool graphValid, bool renderSucceeded) noexcept {
    if (capture.impl_ != nullptr) {
        capture.impl_->process_output(cycle, timelineStart, frames, graphRequest,
                                      playing, loopActive, audition,
                                      graphValid, renderSucceeded);
    }
}

void LiveAudioCaptureTestAccess::release_output_reader(LiveAudioCapture& capture) noexcept {
    if (capture.impl_ != nullptr)
        capture.impl_->leave_output_reader();
}

bool LiveAudioCaptureTestAccess::output_sealed(const LiveAudioCapture& capture) noexcept {
    return capture.impl_ != nullptr &&
           capture.impl_->outputSealed.load(std::memory_order_seq_cst);
}

bool LiveAudioCaptureTestAccess::stop_boundary_valid(
    const LiveAudioCapture& capture) noexcept {
    return capture.impl_ != nullptr &&
           capture.impl_->stopBoundaryValid.load(std::memory_order_acquire);
}

} // namespace detail

bool LiveAudioCapture::stop(std::optional<std::uint64_t> stopFrame) noexcept {
    auto& self = *impl_;
    std::lock_guard lock(self.controlMutex);
    if (!self.active.load(std::memory_order_acquire) || self.recorder == nullptr ||
        self.drained || self.state == LiveAudioCaptureState::complete ||
        self.state == LiveAudioCaptureState::interrupted ||
        self.state == LiveAudioCaptureState::failed)
        return false;
    if (self.pendingReason.load(std::memory_order_acquire) != AudioTakeReason::none ||
        !self.outputEnabled.load(std::memory_order_acquire))
        return false;
    if (self.stopRequested.exchange(true, std::memory_order_acq_rel))
        return true;

    // A transport stop freezes future output publications. Callbacks which
    // entered before this seal are counted and included in the final watermark.
    // Explicit future stop frames keep the output stream live until that target.
    if (!stopFrame)
        self.outputSealed.store(true, std::memory_order_seq_cst);

    if (!self.confirmedOutputEndValid.load(std::memory_order_acquire)) {
        self.request_interrupt(AudioTakeReason::cancelled);
        self.state = LiveAudioCaptureState::stopping;
        self.message = "录音在播放对齐前停止，未写入输入预卷。";
        self.controlChanged.notify_all();
        return true;
    }
    const auto quiescenceDeadline = SteadyClock::now() + std::chrono::milliseconds(50);
    // Keep publishing cycles until the output watermark is sealed below; skipping
    // one here and accepting the next would turn a clean stop into a clock jump.
    while (self.outputReaders.load(std::memory_order_seq_cst) != 0 &&
           SteadyClock::now() < quiescenceDeadline)
        std::this_thread::yield();
    if (self.outputReaders.load(std::memory_order_seq_cst) != 0) {
        self.request_interrupt(AudioTakeReason::outputUnavailable);
        self.state = LiveAudioCaptureState::stopping;
        self.message = "无法及时确认输出回调边界，录音已中断。";
        self.controlChanged.notify_all();
        return true;
    }
    std::uint64_t boundary{};
    if (stopFrame) {
        boundary = *stopFrame;
    } else {
        const std::uint64_t outputEnd = self.confirmedOutputEnd.load(std::memory_order_acquire);
        const std::uint64_t delay = self.request.take.placementDelayFrames;
        boundary = outputEnd > delay ? outputEnd - delay : 0;
    }
    boundary = std::clamp(boundary, self.request.take.startFrame,
                          self.request.take.endFrame);
    self.stopBoundaryFrame.store(boundary, std::memory_order_relaxed);
    self.stopBoundaryValid.store(true, std::memory_order_release);
    self.recorder->end(AudioTakeReason::userStop, boundary);
    self.state = LiveAudioCaptureState::stopping;
    self.message = "正在停止并确认最后一个输入区间。";
    self.controlChanged.notify_all();
    return true;
}

void LiveAudioCapture::interrupt(AudioTakeReason reason) noexcept {
    auto& self = *impl_;
    std::lock_guard lock(self.controlMutex);
    if (!self.active.load(std::memory_order_acquire))
        return;
    self.request_interrupt(reason);
    self.controlChanged.notify_all();
}

LiveAudioCaptureStatus LiveAudioCapture::poll() const {
    auto& self = *impl_;
    std::lock_guard lock(self.controlMutex);
    return self.status_locked();
}

AudioTakeReport LiveAudioCapture::drain() {
    auto& self = *impl_;
    std::unique_lock lock(self.controlMutex);
    if (self.recorder == nullptr)
        return self.lastReport;
    if (self.drained)
        return self.lastReport;

    self.acceptInput.store(false, std::memory_order_release);
    self.outputSealed.store(true, std::memory_order_seq_cst);
    self.publishedRecorder.store(nullptr, std::memory_order_seq_cst);
    while (self.outputReaders.load(std::memory_order_seq_cst) != 0)
        std::this_thread::yield();

    const AudioTakeReport before = self.recorder->status();
    if (!report_is_terminal(before)) {
        AudioTakeReason reason = self.pendingReason.load(std::memory_order_acquire);
        if (reason == AudioTakeReason::none)
            reason = AudioTakeReason::cancelled;
        self.recorder->interrupt(reason);
    }
    self.outputEnabled.store(false, std::memory_order_release);
    self.stop_source_locked();
    self.active.store(false, std::memory_order_release);
    if (self.watcher.joinable()) {
        self.watcher.request_stop();
        self.controlChanged.notify_all();
        lock.unlock();
        self.watcher.join();
        lock.lock();
    }

    self.lastReport = self.recorder->drain();
    self.drained = true;
    self.set_state_from_report_locked(self.lastReport);
    if (self.lastReport.state == AudioTakeState::idle) {
        self.state = LiveAudioCaptureState::failed;
        if (self.message.empty())
            self.message = "录音未产生可恢复报告。";
    }
    return self.lastReport;
}

std::vector<AudioTakeReport> LiveAudioCapture::recover(AudioTakeStorage& storage,
                                                       std::string_view projectId,
                                                       std::string& error) {
    return AudioTakeRecorder::recover(storage, projectId, error);
}

void LiveAudioCapture::on_output(const AudioCycle& cycle,
                                 std::uint64_t timelineStart,
                                 std::uint32_t frames,
                                 std::uint64_t graphRequest,
                                 bool playing,
                                 bool loopActive,
                                 bool audition,
                                 bool graphValid,
                                 bool renderSucceeded) noexcept {
    auto& self = *impl_;
    if (!self.enter_output_reader())
        return;
    struct ReaderScope {
        Impl& self;
        ~ReaderScope() { self.leave_output_reader(); }
    } readerScope{self};
    self.process_output(cycle, timelineStart, frames, graphRequest, playing,
                       loopActive, audition, graphValid, renderSucceeded);
}

} // namespace divisi
