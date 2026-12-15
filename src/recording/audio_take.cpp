#include <divisi/audio_take.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace divisi {
namespace {

constexpr std::uint32_t kMaximumChannels = 64;
constexpr std::uint32_t kMaximumRoutes = 64;
constexpr std::uint32_t kMaximumFramesPerBlock = 16'384;
constexpr std::uint32_t kMaximumRingSlots = 1'024;
constexpr std::uint32_t kMaximumGapRecords = 65'536;
constexpr std::uint64_t kMaximumTakeFrames = 50'000'000;
constexpr std::uint64_t kMaximumRingBytes = 64U * 1024U * 1024U;
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<AudioTakeReason>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

bool safeIdentifier(std::string_view value, std::size_t maximum = 128) noexcept {
    if (value.empty() || value.size() > maximum) {
        return false;
    }
    for (const unsigned char c : value) {
        if (c < 0x20U || c == 0x7fU || c == '/' || c == '\\') {
            return false;
        }
    }
    return true;
}

bool cycleRateMatches(const AudioCycle& cycle, std::uint32_t sampleRate) noexcept {
    return cycle.rateNum != 0 && cycle.rateDen != 0 && sampleRate != 0 &&
           static_cast<std::uint64_t>(cycle.rateNum) ==
               static_cast<std::uint64_t>(sampleRate) * cycle.rateDen;
}

bool addWithoutOverflow(std::uint64_t left, std::uint64_t right,
                        std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

std::uint64_t allRoutesMask(std::size_t count) noexcept {
    return count >= 64 ? std::numeric_limits<std::uint64_t>::max()
                       : ((std::uint64_t{1} << count) - 1U);
}

} // namespace

struct AudioTakeRecorder::Impl {
    struct Slot {
        std::uint64_t sourceFrame{};
        std::uint32_t frames{};
        std::uint32_t consumedFrames{};
        std::uint32_t clockId{};
        std::uint64_t validMask{};
    };
    struct DropRange {
        std::uint64_t sourceStart{};
        std::uint64_t sourceEnd{};
    };

    AudioTakeRequest request;
    std::unique_ptr<AudioTakeWriter> writer;
    std::vector<Slot> slots;
    std::vector<float> pcm;
    std::vector<AudioTakePcmTrack> writeTracks;
    std::vector<DropRange> dropRanges;
    AudioTakeReport report;
    mutable std::mutex reportMutex;
    std::thread worker;

    std::atomic<bool> acceptingInput{false};
    std::atomic<bool> acceptingOutput{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> quiesced{false};
    std::atomic<bool> workerDone{true};
    std::atomic<bool> inputClockReady{false};
    std::atomic<std::uint32_t> inputClockId{0};
    std::atomic<bool> anchorReady{false};
    std::atomic<std::uint32_t> anchorClockId{0};
    std::atomic<std::uint64_t> anchorGraphFrame{0};
    std::atomic<std::uint64_t> anchorTimelineFrame{0};
    std::atomic<std::uint32_t> activeClockId{0};
    std::atomic<std::uint64_t> outputWatermark{0};
    std::atomic<bool> hasOutputWatermark{false};
    std::atomic<std::uint64_t> inputSeenThrough{0};
    std::atomic<bool> hasInputSeenThrough{false};
    std::atomic<std::uint64_t> dropHead{0};
    std::atomic<std::uint64_t> dropTail{0};
    std::atomic<std::uint64_t> emergencyDropStart{0};
    std::atomic<std::uint64_t> emergencyDropEnd{0};
    std::atomic<bool> emergencyDropReady{false};
    std::atomic<std::uint64_t> droppedFrames{0};
    std::atomic<std::uint32_t> activeCallbacks{0};
    std::atomic<AudioTakeReason> requestedReason{AudioTakeReason::none};
    std::atomic<AudioTakeReason> terminalReason{AudioTakeReason::none};
    std::atomic<std::uint64_t> effectiveEndFrame{0};
    std::atomic<bool> hasEffectiveEndFrame{false};

    // SPSC indices. Only the input callback advances head; only worker advances tail.
    std::atomic<std::uint64_t> head{0};
    std::atomic<std::uint64_t> tail{0};
    std::uint64_t producerLastEnd{};
    bool producerHasLastEnd{};
    std::uint64_t producerDropHead{};
    std::uint64_t workerDropTail{};
    bool workerEmergencyConsumed{};

    // Worker-only timeline cursor.
    std::uint64_t lastProcessedGraphEnd{};
    bool workerHasProcessedGraph{};
    std::uint64_t lastCheckpointFrame{};
    bool writerFailed{};
    std::uint64_t selectedChannelsMask{};
    // Serializes the non-RT writer's range snapshot with a control-side end().
    std::mutex writerBoundaryMutex;

    void registerDrop(std::uint64_t sourceStart, std::uint64_t sourceEnd) noexcept {
        const std::uint64_t currentTail = dropTail.load(std::memory_order_acquire);
        if (producerDropHead - currentTail >= dropRanges.size()) {
            emergencyDropStart.store(sourceStart, std::memory_order_relaxed);
            emergencyDropEnd.store(sourceEnd, std::memory_order_relaxed);
            emergencyDropReady.store(true, std::memory_order_release);
            requestStop(AudioTakeReason::inputOverflow, std::nullopt, true);
            return;
        }
        dropRanges[static_cast<std::size_t>(producerDropHead % dropRanges.size())] =
            DropRange{sourceStart, sourceEnd};
        ++producerDropHead;
        dropHead.store(producerDropHead, std::memory_order_release);
    }

    [[nodiscard]] std::size_t slotPcmOffset(std::uint64_t slotIndex) const noexcept {
        return static_cast<std::size_t>(slotIndex % slots.size()) *
               request.sourceChannels * request.maximumFramesPerBlock;
    }

    [[nodiscard]] bool projectFrameForGraphWide(std::uint64_t graphFrame,
                                                __int128& projectFrame) const noexcept {
        if (!anchorReady.load(std::memory_order_acquire)) {
            return false;
        }
        projectFrame = static_cast<__int128>(anchorTimelineFrame.load(std::memory_order_relaxed)) +
                       static_cast<__int128>(graphFrame) -
                       static_cast<__int128>(anchorGraphFrame.load(std::memory_order_relaxed)) -
                       static_cast<__int128>(request.placementDelayFrames);
        return true;
    }

    [[nodiscard]] bool projectFrameForGraph(std::uint64_t graphFrame,
                                             std::uint64_t& projectFrame) const noexcept {
        __int128 mapped{};
        if (!projectFrameForGraphWide(graphFrame, mapped) || mapped < 0 ||
            mapped > static_cast<__int128>(std::numeric_limits<std::uint64_t>::max())) {
            return false;
        }
        projectFrame = static_cast<std::uint64_t>(mapped);
        return true;
    }

    [[nodiscard]] bool graphFrameForProject(std::uint64_t projectFrame,
                                             std::uint64_t& graphFrame) const noexcept {
        if (!anchorReady.load(std::memory_order_acquire)) {
            return false;
        }
        const __int128 mapped = static_cast<__int128>(anchorGraphFrame.load(std::memory_order_relaxed)) +
                                static_cast<__int128>(projectFrame) -
                                static_cast<__int128>(anchorTimelineFrame.load(std::memory_order_relaxed)) +
                                static_cast<__int128>(request.placementDelayFrames);
        if (mapped < 0 || mapped > static_cast<__int128>(std::numeric_limits<std::uint64_t>::max())) {
            return false;
        }
        graphFrame = static_cast<std::uint64_t>(mapped);
        return true;
    }

    void requestStop(AudioTakeReason reason, std::optional<std::uint64_t> stopFrame,
                     bool terminal) noexcept {
        if (stopFrame) {
            const std::uint64_t clamped = std::clamp(*stopFrame, request.startFrame, request.endFrame);
            effectiveEndFrame.store(clamped, std::memory_order_release);
            hasEffectiveEndFrame.store(true, std::memory_order_release);
        } else if (!hasEffectiveEndFrame.load(std::memory_order_acquire)) {
            effectiveEndFrame.store(request.endFrame, std::memory_order_release);
            hasEffectiveEndFrame.store(true, std::memory_order_release);
        }
        if (terminal) {
            AudioTakeReason expected = AudioTakeReason::none;
            (void)terminalReason.compare_exchange_strong(expected, reason,
                                                         std::memory_order_acq_rel);
            acceptingInput.store(false, std::memory_order_release);
            acceptingOutput.store(false, std::memory_order_release);
        } else {
            AudioTakeReason expected = AudioTakeReason::none;
            (void)requestedReason.compare_exchange_strong(expected, reason,
                                                         std::memory_order_acq_rel);
        }
        stopRequested.store(true, std::memory_order_release);
    }

    void maybeComplete() noexcept {
        if (!anchorReady.load(std::memory_order_acquire) ||
            !hasOutputWatermark.load(std::memory_order_acquire)) {
            return;
        }
        std::uint64_t endFrame = request.endFrame;
        if (hasEffectiveEndFrame.load(std::memory_order_acquire)) {
            endFrame = effectiveEndFrame.load(std::memory_order_relaxed);
        }
        std::uint64_t graphEnd{};
        if (!graphFrameForProject(endFrame, graphEnd)) {
            requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
            return;
        }
        if (outputWatermark.load(std::memory_order_acquire) >= graphEnd &&
            inputSeenThrough.load(std::memory_order_acquire) >= graphEnd) {
            AudioTakeReason expected = AudioTakeReason::none;
            (void)requestedReason.compare_exchange_strong(expected, AudioTakeReason::rangeComplete,
                                                           std::memory_order_acq_rel);
            stopRequested.store(true, std::memory_order_release);
            acceptingInput.store(false, std::memory_order_release);
            acceptingOutput.store(false, std::memory_order_release);
        }
    }
    void discardDropsBeforeRange() noexcept {
        if (!anchorReady.load(std::memory_order_acquire)) {
            return;
        }
        std::uint64_t graphStart{};
        if (!graphFrameForProject(request.startFrame, graphStart)) {
            return;
        }
        const std::uint64_t publishedHead = dropHead.load(std::memory_order_acquire);
        while (workerDropTail < publishedHead) {
            const DropRange loss = dropRanges[
                static_cast<std::size_t>(workerDropTail % dropRanges.size())];
            if (loss.sourceEnd > graphStart) {
                break;
            }
            ++workerDropTail;
            dropTail.store(workerDropTail, std::memory_order_release);
        }
        if (emergencyDropReady.load(std::memory_order_acquire) &&
            emergencyDropEnd.load(std::memory_order_relaxed) <= graphStart) {
            workerEmergencyConsumed = true;
        }
    }

    [[nodiscard]] bool cycleIsValid(const AudioCycle& cycle, AudioTakeReason& reason) const noexcept {
        if (!has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid) || cycle.duration == 0) {
            reason = AudioTakeReason::outputUnavailable;
            return false;
        }
        if (has_audio_cycle_flag(cycle, AudioCycleFlag::discontinuity)) {
            reason = AudioTakeReason::clockDiscontinuity;
            return false;
        }
        if (has_audio_cycle_flag(cycle, AudioCycleFlag::sample_rate_changed) ||
            !cycleRateMatches(cycle, request.sampleRate)) {
            reason = AudioTakeReason::sampleRateMismatch;
            return false;
        }
        if (request.expectedClockId && cycle.clockId != *request.expectedClockId) {
            reason = AudioTakeReason::clockMismatch;
            return false;
        }
        if (inputClockReady.load(std::memory_order_acquire) &&
            inputClockId.load(std::memory_order_relaxed) != cycle.clockId) {
            reason = AudioTakeReason::clockMismatch;
            return false;
        }
        return true;
    }

    void addUnknownResidual(std::uint64_t fromFrame) {
        std::lock_guard lock(reportMutex);
        report.unknownResidual = true;
        if (!report.residualFromFrame || fromFrame < *report.residualFromFrame) {
            report.residualFromFrame = fromFrame;
        }
    }

    void updateActualRange(std::uint64_t startFrame, std::uint64_t endFrame) {
        if (startFrame >= endFrame) {
            return;
        }
        std::lock_guard lock(reportMutex);
        if (report.actualRange.endFrame <= report.actualRange.startFrame) {
            report.actualRange.startFrame = startFrame;
            report.actualRange.endFrame = endFrame;
        } else {
            report.actualRange.startFrame = std::min(report.actualRange.startFrame, startFrame);
            report.actualRange.endFrame = std::max(report.actualRange.endFrame, endFrame);
        }
    }

    [[nodiscard]] bool markGap(AudioTakeGap gap) {
        if (gap.startFrame >= gap.endFrame || gap.routeMask == 0) {
            return true;
        }
        AudioTakeGap persistedGap = gap;
        {
            std::lock_guard lock(reportMutex);
            bool merged = false;
            if (!report.gaps.empty()) {
                AudioTakeGap& last = report.gaps.back();
                if (last.endFrame == gap.startFrame && last.routeMask == gap.routeMask &&
                    last.reason == gap.reason && last.exact == gap.exact) {
                    last.endFrame = gap.endFrame;
                    persistedGap = last;
                    merged = true;
                } else if (last.startFrame == gap.startFrame && last.endFrame == gap.endFrame &&
                           last.reason == gap.reason && last.exact == gap.exact) {
                    last.routeMask |= gap.routeMask;
                    persistedGap = last;
                    merged = true;
                }
            }
            if (!merged && report.gaps.size() >= request.maximumGapRecords) {
                AudioTakeGap& last = report.gaps.back();
                if (last.reason == AudioTakeGapReason::interrupted && !last.exact) {
                    last.endFrame = std::max(last.endFrame, gap.endFrame);
                    persistedGap = last;
                } else {
                    persistedGap = AudioTakeGap{gap.startFrame, gap.endFrame,
                        allRoutesMask(request.routes.size()),
                        AudioTakeGapReason::interrupted, false};
                    report.gaps.push_back(persistedGap);
                }
                report.unknownResidual = true;
                if (!report.residualFromFrame ||
                    gap.startFrame < *report.residualFromFrame) {
                    report.residualFromFrame = gap.startFrame;
                }
            } else if (!merged) {
                report.gaps.push_back(gap);
            }
            report.actualRange.startFrame = report.actualRange.endFrame == 0
                                                ? gap.startFrame
                                                : std::min(report.actualRange.startFrame,
                                                           gap.startFrame);
            report.actualRange.endFrame = std::max(report.actualRange.endFrame,
                                                   gap.endFrame);
            report.droppedFrames = droppedFrames.load(std::memory_order_relaxed);
        }
        std::string error;
        try {
            if (!writer->mark_gap(persistedGap, error)) {
                failWriter(error);
                return false;
            }
        } catch (...) {
            failWriter("take writer threw while marking a gap");
            return false;
        }
        return true;
    }

    void failWriter(const std::string& error) {
        writerFailed = true;
        requestStop(AudioTakeReason::writerFailure, std::nullopt, true);
        std::lock_guard lock(reportMutex);
        report.state = AudioTakeState::failed;
        report.reason = AudioTakeReason::writerFailure;
        report.message = error.empty() ? "private take writer failed" : error;
    }

    [[nodiscard]] bool mapGap(std::uint64_t graphStart, std::uint64_t graphEnd,
                              std::uint64_t routeMask, AudioTakeGapReason why,
                              bool exact = true) {
        if (graphStart >= graphEnd) {
            return true;
        }
        __int128 timelineStart{};
        __int128 timelineEnd{};
        if (!projectFrameForGraphWide(graphStart, timelineStart) ||
            !projectFrameForGraphWide(graphEnd, timelineEnd)) {
            addUnknownResidual(request.startFrame);
            return true;
        }
        const __int128 clipStart = std::max(timelineStart,
                                             static_cast<__int128>(request.startFrame));
        const __int128 clipEnd = std::min(timelineEnd,
            static_cast<__int128>(effectiveEndFrame.load(std::memory_order_acquire)));
        if (clipStart >= clipEnd) {
            return true;
        }
        if (clipStart < 0 ||
            clipEnd > static_cast<__int128>(std::numeric_limits<std::uint64_t>::max())) {
            addUnknownResidual(request.startFrame);
            return true;
        }
        const auto first = static_cast<std::uint64_t>(clipStart);
        const auto last = static_cast<std::uint64_t>(clipEnd);
        if (why == AudioTakeGapReason::inputOverflow) {
            droppedFrames.fetch_add(last - first, std::memory_order_relaxed);
        }
        updateActualRange(first, last);
        return markGap(AudioTakeGap{first, last, routeMask, why, exact});
    }

    [[nodiscard]] bool mapInputGap(std::uint64_t graphStart, std::uint64_t graphEnd,
                                   AudioTakeGapReason otherReason) {
        if (graphStart >= graphEnd) {
            return true;
        }
        const std::uint64_t routeMask = allRoutesMask(request.routes.size());
        std::uint64_t cursor = graphStart;
        const std::uint64_t publishedHead = dropHead.load(std::memory_order_acquire);
        while (workerDropTail < publishedHead) {
            const DropRange loss = dropRanges[
                static_cast<std::size_t>(workerDropTail % dropRanges.size())];
            if (loss.sourceEnd <= graphStart) {
                ++workerDropTail;
                dropTail.store(workerDropTail, std::memory_order_release);
                continue;
            }
            if (loss.sourceStart >= graphEnd) {
                break;
            }
            const std::uint64_t lossStart = std::max(graphStart, loss.sourceStart);
            const std::uint64_t lossEnd = std::min(graphEnd, loss.sourceEnd);
            if (cursor < lossStart &&
                !mapGap(cursor, lossStart, routeMask, otherReason)) {
                return false;
            }
            if (lossStart < lossEnd &&
                !mapGap(lossStart, lossEnd, routeMask,
                        AudioTakeGapReason::inputOverflow)) {
                return false;
            }
            cursor = std::max(cursor, lossEnd);
            if (loss.sourceEnd <= graphEnd) {
                ++workerDropTail;
                dropTail.store(workerDropTail, std::memory_order_release);
            } else {
                break;
            }
        }

        if (emergencyDropReady.load(std::memory_order_acquire) &&
            !workerEmergencyConsumed) {
            const std::uint64_t lossStart = emergencyDropStart.load(std::memory_order_relaxed);
            const std::uint64_t lossEnd = emergencyDropEnd.load(std::memory_order_relaxed);
            if (lossEnd <= graphStart) {
                workerEmergencyConsumed = true;
            } else if (lossStart < graphEnd) {
                const std::uint64_t overlapStart = std::max(graphStart, lossStart);
                const std::uint64_t overlapEnd = std::min(graphEnd, lossEnd);
                if (cursor < overlapStart &&
                    !mapGap(cursor, overlapStart, routeMask, otherReason)) {
                    return false;
                }
                if (overlapStart < overlapEnd &&
                    !mapGap(overlapStart, overlapEnd, routeMask,
                            AudioTakeGapReason::inputOverflow)) {
                    return false;
                }
                cursor = std::max(cursor, overlapEnd);
                if (lossEnd <= graphEnd) {
                    workerEmergencyConsumed = true;
                }
            }
        }
        return cursor >= graphEnd ||
               mapGap(cursor, graphEnd, routeMask, otherReason);
    }

    void updateCaptureCount(std::uint32_t frames, std::uint64_t projectFrame) {
        std::lock_guard lock(reportMutex);
        report.capturedFrames += frames;
        report.actualRange.startFrame = report.actualRange.endFrame == 0
                                            ? projectFrame
                                            : std::min(report.actualRange.startFrame, projectFrame);
        report.actualRange.endFrame = std::max(report.actualRange.endFrame,
                                               projectFrame + frames);
        report.droppedFrames = droppedFrames.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool appendSlot(std::uint64_t slotIndex, Slot& slot,
                                  std::uint32_t offset, std::uint32_t frames,
                                  std::uint64_t graphFrame,
                                  std::uint64_t projectFrame) {
        const std::size_t base = slotPcmOffset(slotIndex);
        writeTracks.clear();
        std::uint64_t invalidRouteMask{};
        for (std::size_t routeIndex = 0; routeIndex < request.routes.size(); ++routeIndex) {
            const AudioTakeRoute& route = request.routes[routeIndex];
            const bool leftValid = (slot.validMask & (std::uint64_t{1} << route.inputLeftChannel)) != 0;
            const bool rightValid = !route.inputRightChannel ||
                (slot.validMask & (std::uint64_t{1} << *route.inputRightChannel)) != 0;
            if (!leftValid || !rightValid) {
                invalidRouteMask |= std::uint64_t{1} << routeIndex;
                continue;
            }
            const float* left = pcm.data() + base +
                static_cast<std::size_t>(route.inputLeftChannel) * request.maximumFramesPerBlock + offset;
            std::span<const float> right;
            if (route.inputRightChannel) {
                const float* rightData = pcm.data() + base +
                    static_cast<std::size_t>(*route.inputRightChannel) * request.maximumFramesPerBlock + offset;
                right = std::span<const float>(rightData, frames);
            }
            writeTracks.push_back(AudioTakePcmTrack{
                route.trackId, std::span<const float>(left, frames), right});
        }

        if (!writeTracks.empty()) {
            const AudioTakePcmBlock block{projectFrame, graphFrame,
                                          slot.clockId, request.sampleRate, frames,
                                          std::span<const AudioTakePcmTrack>(writeTracks)};
            std::string error;
            try {
                if (!writer->append(block, error)) {
                    failWriter(error);
                    return false;
                }
            } catch (...) {
                failWriter("take writer threw while appending PCM");
                return false;
            }
            updateCaptureCount(frames, projectFrame);
        }
        if (invalidRouteMask != 0) {
            std::uint64_t endFrame{};
            if (!addWithoutOverflow(projectFrame, frames, endFrame)) {
                addUnknownResidual(projectFrame);
                return false;
            }
            if (!markGap(AudioTakeGap{projectFrame, endFrame, invalidRouteMask,
                                      AudioTakeGapReason::invalidChannel, true})) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool processOneReady() {
        std::lock_guard boundaryLock(writerBoundaryMutex);
        const std::uint64_t currentTail = tail.load(std::memory_order_relaxed);
        const std::uint64_t currentHead = head.load(std::memory_order_acquire);
        if (currentTail == currentHead || !anchorReady.load(std::memory_order_acquire) ||
            !hasOutputWatermark.load(std::memory_order_acquire)) {
            return false;
        }
        Slot& slot = slots[static_cast<std::size_t>(currentTail % slots.size())];
        const std::uint64_t slotStart = slot.sourceFrame;
        std::uint64_t slotEnd{};
        if (!addWithoutOverflow(slotStart, slot.frames, slotEnd)) {
            addUnknownResidual(request.startFrame);
            tail.store(currentTail + 1U, std::memory_order_release);
            return true;
        }
        const std::uint64_t watermark = outputWatermark.load(std::memory_order_acquire);
        const std::uint64_t segmentStart = slotStart + slot.consumedFrames;
        const std::uint64_t processEnd = std::min(slotEnd, watermark);
        if (processEnd <= segmentStart) {
            return false;
        }

        if (workerHasProcessedGraph && segmentStart < lastProcessedGraphEnd) {
            requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
            addUnknownResidual(request.startFrame);
            tail.store(currentTail + 1U, std::memory_order_release);
            return true;
        }
        if (!workerHasProcessedGraph) {
            std::uint64_t expectedStart{};
            if (graphFrameForProject(request.startFrame, expectedStart) &&
                segmentStart > expectedStart &&
                !mapInputGap(expectedStart, segmentStart,
                             AudioTakeGapReason::missingInput)) {
                return true;
            }
        } else if (segmentStart > lastProcessedGraphEnd &&
                   !mapInputGap(lastProcessedGraphEnd, segmentStart,
                                AudioTakeGapReason::missingInput)) {
            return true;
        }

        __int128 timelineStart{};
        __int128 timelineEnd{};
        if (!projectFrameForGraphWide(segmentStart, timelineStart) ||
            !projectFrameForGraphWide(processEnd, timelineEnd)) {
            addUnknownResidual(request.startFrame);
            requestStop(AudioTakeReason::invalidInput, std::nullopt, true);
            tail.store(currentTail + 1U, std::memory_order_release);
            return true;
        }
        const __int128 clippedStart = std::max(
            timelineStart, static_cast<__int128>(request.startFrame));
        const __int128 captureEnd =
            static_cast<__int128>(effectiveEndFrame.load(std::memory_order_acquire));
        const __int128 clippedEnd = std::min(timelineEnd, captureEnd);
        if (clippedStart < clippedEnd) {
            const __int128 leadingWide = clippedStart - timelineStart;
            const __int128 countWide = clippedEnd - clippedStart;
            if (leadingWide < 0 || countWide <= 0 ||
                leadingWide + countWide > static_cast<__int128>(processEnd - segmentStart) ||
                clippedStart > static_cast<__int128>(std::numeric_limits<std::uint64_t>::max())) {
                addUnknownResidual(request.startFrame);
                requestStop(AudioTakeReason::invalidInput, std::nullopt, true);
                tail.store(currentTail + 1U, std::memory_order_release);
                return true;
            }
            const auto leading = static_cast<std::uint32_t>(leadingWide);
            const auto count = static_cast<std::uint32_t>(countWide);
            const auto projectFrame = static_cast<std::uint64_t>(clippedStart);
            const std::uint32_t offset = slot.consumedFrames + leading;
            const std::uint64_t sourceFrame = segmentStart + leading;
            if (!appendSlot(currentTail, slot, offset, count, sourceFrame, projectFrame)) {
                if (!writerFailed) {
                    addUnknownResidual(projectFrame);
                    requestStop(AudioTakeReason::invalidInput, std::nullopt, true);
                }
                tail.store(currentTail + 1U, std::memory_order_release);
                return true;
            }
            lastProcessedGraphEnd = sourceFrame + count;
            workerHasProcessedGraph = true;
        } else {
            lastProcessedGraphEnd = processEnd;
            workerHasProcessedGraph = true;
        }
        slot.consumedFrames += static_cast<std::uint32_t>(processEnd - segmentStart);
        if (slot.consumedFrames >= slot.frames) {
            tail.store(currentTail + 1U, std::memory_order_release);
        }
        const std::uint64_t maybeEndFrame = clippedEnd > clippedStart
            ? static_cast<std::uint64_t>(clippedEnd) : request.startFrame;
        if (maybeEndFrame >= lastCheckpointFrame &&
            maybeEndFrame - lastCheckpointFrame >=
                static_cast<std::uint64_t>(request.sampleRate) * 2U) {
            checkpoint();
            lastCheckpointFrame = maybeEndFrame;
        }
        return true;
    }

    void checkpoint() {
        AudioTakeReport snapshot;
        {
            std::lock_guard lock(reportMutex);
            report.clockId = activeClockId.load(std::memory_order_acquire);
            report.droppedFrames = droppedFrames.load(std::memory_order_relaxed);
            snapshot = report;
        }
        std::string error;
        try {
            if (!writer->checkpoint(snapshot, error)) {
                failWriter(error);
            }
        } catch (...) {
            failWriter("take writer threw while checkpointing");
        }
    }

    [[nodiscard]] bool boundaryReached() const noexcept {
        if (!anchorReady.load(std::memory_order_acquire) ||
            !hasOutputWatermark.load(std::memory_order_acquire) ||
            !hasInputSeenThrough.load(std::memory_order_acquire)) {
            return false;
        }
        std::uint64_t graphEnd{};
        if (!graphFrameForProject(effectiveEndFrame.load(std::memory_order_acquire), graphEnd)) {
            return false;
        }
        return outputWatermark.load(std::memory_order_acquire) >= graphEnd &&
               inputSeenThrough.load(std::memory_order_acquire) >= graphEnd;
    }

    void addFinalTailGaps() {
        if (!anchorReady.load(std::memory_order_acquire) ||
            !hasOutputWatermark.load(std::memory_order_acquire)) {
            addUnknownResidual(request.startFrame);
            return;
        }
        std::uint64_t graphStart{};
        std::uint64_t graphEnd{};
        if (!graphFrameForProject(request.startFrame, graphStart) ||
            !graphFrameForProject(effectiveEndFrame.load(std::memory_order_acquire), graphEnd)) {
            addUnknownResidual(request.startFrame);
            return;
        }
        const std::uint64_t outputEnd = outputWatermark.load(std::memory_order_acquire);
        const std::uint64_t coveredEnd = std::min(graphEnd, outputEnd);
        std::uint64_t gapStart = graphStart;
        if (workerHasProcessedGraph) {
            gapStart = std::max(gapStart, lastProcessedGraphEnd);
        }
        if (gapStart < coveredEnd) {
            (void)mapInputGap(gapStart, coveredEnd,
                              AudioTakeGapReason::missingInput);
        }
        if (coveredEnd < graphEnd) {
            std::uint64_t residualFrame = request.startFrame;
            __int128 mappedResidual{};
            if (projectFrameForGraphWide(coveredEnd, mappedResidual)) {
                const std::uint64_t captureEnd =
                    effectiveEndFrame.load(std::memory_order_acquire);
                if (mappedResidual >= static_cast<__int128>(captureEnd)) {
                    residualFrame = captureEnd;
                } else if (mappedResidual > static_cast<__int128>(request.startFrame)) {
                    residualFrame = static_cast<std::uint64_t>(mappedResidual);
                }
            }
            addUnknownResidual(residualFrame);
        }
        const AudioTakeReason terminal = terminalReason.load(std::memory_order_acquire);
        if (terminal == AudioTakeReason::clockMismatch ||
            terminal == AudioTakeReason::clockDiscontinuity ||
            terminal == AudioTakeReason::sampleRateMismatch ||
            terminal == AudioTakeReason::outputUnavailable ||
            terminal == AudioTakeReason::invalidInput) {
            std::uint64_t from = request.startFrame;
            {
                std::lock_guard lock(reportMutex);
                from = report.actualRange.endFrame > report.actualRange.startFrame
                    ? report.actualRange.endFrame : request.startFrame;
            }
            addUnknownResidual(from);
        }
    }

    void finalize() {
        addFinalTailGaps();
        const AudioTakeReason terminal = terminalReason.load(std::memory_order_acquire);
        const bool wasTerminal = terminal != AudioTakeReason::none;
        AudioTakeReason reason = terminal;
        if (reason == AudioTakeReason::none) {
            reason = requestedReason.load(std::memory_order_acquire);
        }
        if (reason == AudioTakeReason::none) {
            reason = AudioTakeReason::rangeComplete;
        }
        AudioTakeReport snapshot;
        {
            std::lock_guard lock(reportMutex);
            report.clockId = activeClockId.load(std::memory_order_acquire);
            report.droppedFrames = droppedFrames.load(std::memory_order_relaxed);
            report.reason = reason;
            if (!writerFailed) {
                report.state = !wasTerminal &&
                                       (reason == AudioTakeReason::rangeComplete ||
                                        reason == AudioTakeReason::userStop ||
                                        reason == AudioTakeReason::inputOverflow)
                                   ? AudioTakeState::finalized
                                   : AudioTakeState::interrupted;
            }
            snapshot = report;
        }
        if (!writerFailed) {
            std::string error;
            try {
                if (!writer->finish(snapshot, error)) {
                    writerFailed = true;
                    error = error.empty() ? "private take writer failed to finish" : error;
                }
            } catch (...) {
                writerFailed = true;
                error = "take writer threw while finalizing";
            }
            std::lock_guard lock(reportMutex);
            if (writerFailed) {
                report.state = AudioTakeState::failed;
                report.reason = AudioTakeReason::writerFailure;
                report.message = std::move(error);
            } else {
                // Storage finalization canonicalizes ranges, gaps and counters
                // after sealing the last segment. Return that exact report from
                // drain(), rather than only copying the file list.
                report = std::move(snapshot);
            }
        }
        workerDone.store(true, std::memory_order_release);
    }

    void workerMain() {
        // Publish the initial typed take record before draining any media.
        checkpoint();
        for (;;) {
            bool progressed = false;
            discardDropsBeforeRange();
            while (processOneReady()) {
                progressed = true;
                if (writerFailed) {
                    break;
                }
            }
            if (writerFailed) {
                break;
            }
            maybeComplete();
            const bool terminal = terminalReason.load(std::memory_order_acquire) !=
                                  AudioTakeReason::none;
            const bool normalComplete = stopRequested.load(std::memory_order_acquire) &&
                                        boundaryReached();
            const bool canFinalize =
                activeCallbacks.load(std::memory_order_acquire) == 0 &&
                (terminal || quiesced.load(std::memory_order_acquire) || normalComplete);
            if (canFinalize) {
                // A terminal stop can leave blocks beyond the last output-confirmed watermark.
                if (hasOutputWatermark.load(std::memory_order_acquire)) {
                    while (processOneReady()) {
                        if (writerFailed) {
                            break;
                        }
                    }
                }
                break;
            }
            if (!progressed) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        finalize();
    }
};

AudioTakeRecorder::AudioTakeRecorder() : impl_(std::make_unique<Impl>()) {}

AudioTakeRecorder::~AudioTakeRecorder() {
    if (!impl_) {
        return;
    }
    if (impl_->worker.joinable()) {
        impl_->requestStop(AudioTakeReason::cancelled, std::nullopt, true);
        impl_->quiesced.store(true, std::memory_order_release);
        impl_->worker.join();
    }
}


bool AudioTakeRecorder::validate_request(const AudioTakeRequest& request,
                                         const Project& project,
                                         std::string& error) {
    const auto fail = [&error](const char* message) {
        error = message;
        return false;
    };
    if (!safeIdentifier(request.takeId)) {
        return fail("take ID is empty, too long, or contains a path/control character");
    }
    if (!safeIdentifier(request.projectId) || request.projectId != project.id) {
        return fail("take project identity does not match the frozen project");
    }
    if (!safeIdentifier(request.sessionIdentity, 256) || !safeIdentifier(request.branch) ||
        (!request.expectedHead.empty() && !safeIdentifier(request.expectedHead))) {
        return fail("take session, branch, or head identity is invalid");
    }
    if (request.expectedHead != project.revisionId) {
        return fail("take expected head does not match the frozen project revision");
    }
    if (!safeIdentifier(request.sourceSerial)) {
        return fail("an explicit source serial is required");
    }
    if (request.mode != AudioTakeMode::record && request.mode != AudioTakeMode::punch) {
        return fail("unsupported audio take mode");
    }
    if (request.sampleRate < 8'000 || request.sampleRate != project.sampleRate ||
        request.sampleRate > 768'000) {
        return fail("take sample rate must match the project's sample rate");
    }
    if (request.startFrame >= request.endFrame ||
        request.endFrame - request.startFrame > kMaximumTakeFrames) {
        return fail("take range must be finite, nonempty, and within the frame budget");
    }
    if (request.sourceChannels == 0 || request.sourceChannels > kMaximumChannels) {
        return fail("source channel count must be between 1 and 64");
    }
    if (request.routes.empty() || request.routes.size() > kMaximumRoutes) {
        return fail("take requires between 1 and 64 track routes");
    }
    if (request.maximumFramesPerBlock == 0 ||
        request.maximumFramesPerBlock > kMaximumFramesPerBlock ||
        request.ringSlots < 2 || request.ringSlots > kMaximumRingSlots) {
        return fail("input block/ring budget is outside the supported bound");
    }
    const std::uint64_t sampleCount = static_cast<std::uint64_t>(request.sourceChannels) *
                                      request.maximumFramesPerBlock * request.ringSlots;
    if (sampleCount > kMaximumRingBytes / sizeof(float)) {
        return fail("preallocated PCM ring exceeds the 64 MiB memory budget");
    }
    if (request.maximumGapRecords == 0 || request.maximumGapRecords > kMaximumGapRecords) {
        return fail("gap-record budget must be between 1 and 65536");
    }
    std::vector<std::string_view> routeIds;
    routeIds.reserve(request.routes.size());
    for (const AudioTakeRoute& route : request.routes) {
        if (!safeIdentifier(route.trackId)) {
            return fail("route track ID is empty, too long, or unsafe");
        }
        if (std::find(routeIds.begin(), routeIds.end(), route.trackId) != routeIds.end()) {
            return fail("duplicate track route");
        }
        routeIds.push_back(route.trackId);
        if (route.inputLeftChannel >= request.sourceChannels ||
            (route.inputRightChannel && *route.inputRightChannel >= request.sourceChannels) ||
            (route.inputRightChannel && *route.inputRightChannel == route.inputLeftChannel)) {
            return fail("route channel map is outside the selected source channels");
        }
        const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
            [&route](const Track& candidate) { return candidate.id == route.trackId; });
        if (track == project.tracks.end() || track->kind != TrackKind::audio) {
            return fail("each take route must target an existing audio track");
        }
    }
    error.clear();
    return true;
}

bool AudioTakeRecorder::begin(const AudioTakeRequest& request,
                              const Project& project,
                              AudioTakeStorage& storage,
                              std::string& error) {
    if (!impl_) {
        error = "recorder has been moved from";
        return false;
    }
    if (impl_->worker.joinable()) {
        if (!impl_->workerDone.load(std::memory_order_acquire)) {
            error = "a take is already active";
            return false;
        }
        impl_->worker.join();
    }
    impl_->writer.reset();
    if (!validate_request(request, project, error)) {
        return false;
    }

    std::unique_ptr<AudioTakeWriter> writer;
    std::vector<Impl::Slot> slots;
    std::vector<float> pcm;
    std::vector<AudioTakePcmTrack> writeTracks;
    std::vector<Impl::DropRange> dropRanges;
    try {
        slots.resize(request.ringSlots);
        const std::size_t sampleCount = static_cast<std::size_t>(request.ringSlots) *
                                        request.sourceChannels * request.maximumFramesPerBlock;
        pcm.resize(sampleCount);
        writeTracks.reserve(request.routes.size());
        dropRanges.resize(static_cast<std::size_t>(request.maximumGapRecords) + 1U);
        writer = storage.create(request, error);
    } catch (const std::exception& exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "could not allocate the bounded audio take recorder";
        return false;
    }
    if (!writer) {
        if (error.empty()) {
            error = "private take storage refused the request";
        }
        return false;
    }

    impl_->request = request;
    impl_->writer = std::move(writer);
    impl_->slots = std::move(slots);
    impl_->pcm = std::move(pcm);
    impl_->writeTracks = std::move(writeTracks);
    impl_->dropRanges = std::move(dropRanges);
    impl_->head.store(0, std::memory_order_relaxed);
    impl_->tail.store(0, std::memory_order_relaxed);
    impl_->dropHead.store(0, std::memory_order_relaxed);
    impl_->dropTail.store(0, std::memory_order_relaxed);
    impl_->emergencyDropStart.store(0, std::memory_order_relaxed);
    impl_->emergencyDropEnd.store(0, std::memory_order_relaxed);
    impl_->emergencyDropReady.store(false, std::memory_order_relaxed);
    impl_->producerLastEnd = 0;
    impl_->producerHasLastEnd = false;
    impl_->producerDropHead = 0;
    impl_->workerDropTail = 0;
    impl_->workerEmergencyConsumed = false;
    impl_->lastProcessedGraphEnd = 0;
    impl_->workerHasProcessedGraph = false;
    impl_->lastCheckpointFrame = request.startFrame;
    impl_->writerFailed = false;
    impl_->anchorReady.store(false, std::memory_order_relaxed);
    impl_->activeClockId.store(0, std::memory_order_relaxed);
    impl_->selectedChannelsMask = 0;
    for (const AudioTakeRoute& route : request.routes) {
        impl_->selectedChannelsMask |= std::uint64_t{1} << route.inputLeftChannel;
        if (route.inputRightChannel) {
            impl_->selectedChannelsMask |= std::uint64_t{1} << *route.inputRightChannel;
        }
    }
    impl_->inputClockReady.store(false, std::memory_order_relaxed);
    impl_->hasOutputWatermark.store(false, std::memory_order_relaxed);
    impl_->hasInputSeenThrough.store(false, std::memory_order_relaxed);
    impl_->droppedFrames.store(0, std::memory_order_relaxed);
    impl_->activeCallbacks.store(0, std::memory_order_relaxed);
    impl_->requestedReason.store(AudioTakeReason::none, std::memory_order_relaxed);
    impl_->terminalReason.store(AudioTakeReason::none, std::memory_order_relaxed);
    impl_->stopRequested.store(false, std::memory_order_relaxed);
    impl_->quiesced.store(false, std::memory_order_relaxed);
    impl_->effectiveEndFrame.store(request.endFrame, std::memory_order_relaxed);
    impl_->hasEffectiveEndFrame.store(true, std::memory_order_relaxed);
    impl_->acceptingInput.store(true, std::memory_order_release);
    impl_->acceptingOutput.store(true, std::memory_order_release);

    {
        std::lock_guard lock(impl_->reportMutex);
        impl_->report = AudioTakeReport{};
        impl_->report.takeId = request.takeId;
        impl_->report.projectId = request.projectId;
        impl_->report.sessionIdentity = request.sessionIdentity;
        impl_->report.branch = request.branch;
        impl_->report.expectedHead = request.expectedHead;
        impl_->report.sessionEpoch = request.sessionEpoch;
        impl_->report.mode = request.mode;
        impl_->report.routes = request.routes;
        impl_->report.requestedRange = {request.startFrame, request.endFrame};
        impl_->report.actualRange = {request.startFrame, request.startFrame};
        impl_->report.state = AudioTakeState::recording;
        impl_->report.sampleRate = request.sampleRate;
        impl_->report.gaps.reserve(static_cast<std::size_t>(request.maximumGapRecords) + 1U);
    }
    impl_->workerDone.store(false, std::memory_order_release);
    try {
        impl_->worker = std::thread([state = impl_.get()] { state->workerMain(); });
    } catch (const std::exception& exception) {
        impl_->workerDone.store(true, std::memory_order_release);
        impl_->acceptingInput.store(false, std::memory_order_release);
        impl_->acceptingOutput.store(false, std::memory_order_release);
        impl_->writer.reset();
        error = exception.what();
        return false;
    }
    error.clear();
    return true;
}

void AudioTakeRecorder::publish_output(const AudioTakeOutputCycle& output) noexcept {
    if (!impl_ || !impl_->acceptingOutput.load(std::memory_order_acquire)) {
        return;
    }
    impl_->activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
    struct CallbackExit {
        std::atomic<std::uint32_t>& active;
        ~CallbackExit() { active.fetch_sub(1, std::memory_order_release); }
    } callbackExit{impl_->activeCallbacks};
    if (!impl_->acceptingOutput.load(std::memory_order_acquire)) {
        return;
    }
    AudioTakeReason invalidReason{};
    if (!output.timelineValid || !impl_->cycleIsValid(output.cycle, invalidReason)) {
        if (!output.timelineValid) {
            invalidReason = AudioTakeReason::outputUnavailable;
        }
        impl_->requestStop(invalidReason, std::nullopt, true);
        return;
    }
    std::uint64_t cycleEnd{};
    if (!addWithoutOverflow(output.cycle.position, output.cycle.duration, cycleEnd)) {
        impl_->requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
        return;
    }

    if (!impl_->anchorReady.load(std::memory_order_acquire)) {
        impl_->anchorGraphFrame.store(output.cycle.position, std::memory_order_relaxed);
        impl_->anchorTimelineFrame.store(output.timelineFrame, std::memory_order_relaxed);
        impl_->anchorClockId.store(output.cycle.clockId, std::memory_order_relaxed);
        impl_->anchorReady.store(true, std::memory_order_release);
    } else {
        if (impl_->anchorClockId.load(std::memory_order_relaxed) != output.cycle.clockId) {
            impl_->requestStop(AudioTakeReason::clockMismatch, std::nullopt, true);
            return;
        }
        const __int128 expectedTimeline =
            static_cast<__int128>(impl_->anchorTimelineFrame.load(std::memory_order_relaxed)) +
            static_cast<__int128>(output.cycle.position) -
            static_cast<__int128>(impl_->anchorGraphFrame.load(std::memory_order_relaxed));
        if (expectedTimeline < 0 ||
            expectedTimeline > static_cast<__int128>(std::numeric_limits<std::uint64_t>::max()) ||
            static_cast<std::uint64_t>(expectedTimeline) != output.timelineFrame ||
            output.cycle.position != impl_->outputWatermark.load(std::memory_order_relaxed)) {
            impl_->requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
            return;
        }
    }
    if (impl_->inputClockReady.load(std::memory_order_acquire) &&
        impl_->inputClockId.load(std::memory_order_relaxed) != output.cycle.clockId) {
        impl_->requestStop(AudioTakeReason::clockMismatch, std::nullopt, true);
        return;
    }
    impl_->anchorClockId.store(output.cycle.clockId, std::memory_order_relaxed);
    impl_->activeClockId.store(output.cycle.clockId, std::memory_order_release);
    impl_->outputWatermark.store(cycleEnd, std::memory_order_release);
    impl_->hasOutputWatermark.store(true, std::memory_order_release);
    impl_->maybeComplete();
}

bool AudioTakeRecorder::push_input(const AudioInputBlock& block) noexcept {
    if (!impl_ || !impl_->acceptingInput.load(std::memory_order_acquire)) {
        return false;
    }
    impl_->activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
    struct CallbackExit {
        std::atomic<std::uint32_t>& active;
        ~CallbackExit() { active.fetch_sub(1, std::memory_order_release); }
    } callbackExit{impl_->activeCallbacks};
    if (!impl_->acceptingInput.load(std::memory_order_acquire)) {
        return false;
    }

    AudioTakeReason invalidReason{};
    if (!impl_->cycleIsValid(block.cycle, invalidReason)) {
        impl_->requestStop(invalidReason, std::nullopt, true);
        return false;
    }
    if (block.sampleRate != impl_->request.sampleRate) {
        impl_->requestStop(AudioTakeReason::sampleRateMismatch, std::nullopt, true);
        return false;
    }
    if (block.channels != impl_->request.sourceChannels || block.frames == 0 ||
        block.cycle.duration != block.frames) {
        impl_->requestStop(AudioTakeReason::invalidInput, std::nullopt, true);
        return false;
    }
    std::uint64_t sourceEnd{};
    if (!addWithoutOverflow(block.cycle.position, block.frames, sourceEnd)) {
        impl_->requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
        return false;
    }
    if (impl_->producerHasLastEnd && block.cycle.position < impl_->producerLastEnd) {
        impl_->requestStop(AudioTakeReason::clockDiscontinuity, std::nullopt, true);
        return false;
    }
    if (!impl_->inputClockReady.load(std::memory_order_acquire)) {
        impl_->inputClockId.store(block.cycle.clockId, std::memory_order_relaxed);
        impl_->inputClockReady.store(true, std::memory_order_release);
        impl_->activeClockId.store(block.cycle.clockId, std::memory_order_release);
    } else if (impl_->inputClockId.load(std::memory_order_relaxed) != block.cycle.clockId) {
        impl_->requestStop(AudioTakeReason::clockMismatch, std::nullopt, true);
        return false;
    }
    if (impl_->anchorReady.load(std::memory_order_acquire) &&
        impl_->anchorClockId.load(std::memory_order_relaxed) != block.cycle.clockId) {
        impl_->requestStop(AudioTakeReason::clockMismatch, std::nullopt, true);
        return false;
    }

    impl_->producerLastEnd = sourceEnd;
    impl_->producerHasLastEnd = true;
    impl_->inputSeenThrough.store(sourceEnd, std::memory_order_release);
    impl_->hasInputSeenThrough.store(true, std::memory_order_release);
    impl_->maybeComplete();

    if (block.frames > impl_->request.maximumFramesPerBlock) {
        impl_->registerDrop(block.cycle.position, sourceEnd);
        return true;
    }
    const std::uint64_t allowedMask = impl_->request.sourceChannels == 64
        ? std::numeric_limits<std::uint64_t>::max()
        : ((std::uint64_t{1} << impl_->request.sourceChannels) - 1U);
    std::uint64_t validMask = block.validChannelMask & allowedMask &
                              impl_->selectedChannelsMask;
    for (std::uint32_t channel = 0; channel < impl_->request.sourceChannels; ++channel) {
        const std::uint64_t bit = std::uint64_t{1} << channel;
        if ((validMask & bit) == 0) {
            continue;
        }
        if (!block.planes || !block.planes[channel]) {
            validMask &= ~bit;
            continue;
        }
        for (std::uint32_t frame = 0; frame < block.frames; ++frame) {
            if (!std::isfinite(block.planes[channel][frame])) {
                validMask &= ~bit;
                break;
            }
        }
    }

    const std::uint64_t currentHead = impl_->head.load(std::memory_order_relaxed);
    const std::uint64_t currentTail = impl_->tail.load(std::memory_order_acquire);
    if (currentHead - currentTail >= impl_->slots.size()) {
        impl_->registerDrop(block.cycle.position, sourceEnd);
        return true;
    }
    Impl::Slot& slot = impl_->slots[static_cast<std::size_t>(currentHead % impl_->slots.size())];
    slot.sourceFrame = block.cycle.position;
    slot.frames = block.frames;
    slot.consumedFrames = 0;
    slot.clockId = block.cycle.clockId;
    slot.validMask = validMask;
    const std::size_t base = impl_->slotPcmOffset(currentHead);
    for (std::uint32_t channel = 0; channel < impl_->request.sourceChannels; ++channel) {
        const std::uint64_t bit = std::uint64_t{1} << channel;
        if ((validMask & bit) == 0) {
            continue;
        }
        float* destination = impl_->pcm.data() + base +
                             static_cast<std::size_t>(channel) *
                                 impl_->request.maximumFramesPerBlock;
        std::copy_n(block.planes[channel], block.frames, destination);
    }
    impl_->head.store(currentHead + 1U, std::memory_order_release);
    return true;
}

void AudioTakeRecorder::end(AudioTakeReason reason,
                            std::optional<std::uint64_t> stopFrame) noexcept {
    if (!impl_) {
        return;
    }
    if (reason != AudioTakeReason::userStop && reason != AudioTakeReason::rangeComplete &&
        reason != AudioTakeReason::inputOverflow) {
        impl_->requestStop(reason, stopFrame, true);
        return;
    }
    {
        // Never take this lock from push_input()/publish_output(). The worker
        // holds it only while clipping and committing one bounded PCM segment.
        std::lock_guard boundaryLock(impl_->writerBoundaryMutex);
        impl_->requestStop(reason, stopFrame, false);
    }
    impl_->maybeComplete();
}

void AudioTakeRecorder::interrupt(AudioTakeReason reason) noexcept {
    if (!impl_) {
        return;
    }
    if (reason == AudioTakeReason::none || reason == AudioTakeReason::userStop ||
        reason == AudioTakeReason::rangeComplete) {
        reason = AudioTakeReason::cancelled;
    }
    impl_->requestStop(reason, std::nullopt, true);
}

AudioTakeReport AudioTakeRecorder::drain() {
    if (!impl_) {
        return {};
    }
    if (impl_->worker.joinable()) {
        if (!impl_->stopRequested.load(std::memory_order_acquire)) {
            impl_->requestStop(AudioTakeReason::userStop, std::nullopt, false);
        }
        impl_->acceptingInput.store(false, std::memory_order_release);
        impl_->acceptingOutput.store(false, std::memory_order_release);
        impl_->quiesced.store(true, std::memory_order_release);
        impl_->worker.join();
    }
    // Releasing the writer unlocks the private take store for immediate recovery.
    impl_->writer.reset();
    return status();
}

AudioTakeReport AudioTakeRecorder::status() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->reportMutex);
    AudioTakeReport snapshot = impl_->report;
    snapshot.clockId = impl_->activeClockId.load(std::memory_order_acquire);
    snapshot.droppedFrames = impl_->droppedFrames.load(std::memory_order_relaxed);
    const AudioTakeReason terminal = impl_->terminalReason.load(std::memory_order_acquire);
    const AudioTakeReason requested = impl_->requestedReason.load(std::memory_order_acquire);
    if (terminal != AudioTakeReason::none) {
        snapshot.reason = terminal;
    } else if (requested != AudioTakeReason::none) {
        snapshot.reason = requested;
    }
    if (!impl_->workerDone.load(std::memory_order_acquire) &&
        snapshot.state != AudioTakeState::failed) {
        snapshot.state = impl_->stopRequested.load(std::memory_order_acquire)
            ? AudioTakeState::stopping : AudioTakeState::recording;
    }
    return snapshot;
}

std::vector<AudioTakeReport> AudioTakeRecorder::recover(
    AudioTakeStorage& storage, std::string_view projectId, std::string& error) {
    if (!safeIdentifier(projectId)) {
        error = "recovery requires a valid project identity";
        return {};
    }
    try {
        std::vector<AudioTakeReport> reports = storage.recover(projectId, error);
        for (AudioTakeReport& report : reports) {
            if (report.projectId != projectId) {
                error = "private storage returned a take for a different project";
                return {};
            }
            if (report.routes.size() > kMaximumRoutes || report.gaps.size() > kMaximumGapRecords + 1U) {
                error = "private storage returned an unbounded recovery report";
                return {};
            }
            const std::uint64_t validMask = allRoutesMask(report.routes.size());
            for (const AudioTakeGap& gap : report.gaps) {
                if (gap.startFrame >= gap.endFrame || (gap.routeMask & ~validMask) != 0) {
                    error = "private storage returned an invalid route/gap mapping";
                    return {};
                }
            }
        }
        return reports;
    } catch (const std::exception& exception) {
        error = exception.what();
        return {};
    } catch (...) {
        error = "private take recovery failed";
        return {};
    }
}

} // namespace divisi
