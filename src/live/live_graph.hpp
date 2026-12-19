#pragma once

#include <divisi/engine.hpp>
#include <divisi/live.hpp>
#include <divisi/timeline_clock.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace divisi::live_detail {

inline constexpr std::size_t kTargetCapacity = 4096;
inline constexpr std::size_t kMeterCapacity = 1024;
inline constexpr std::size_t kQueueCapacity = 2048;
inline constexpr std::size_t kMidiTrackCapacity = 1024;

[[nodiscard]] inline std::uint64_t advancedTimeline(
    std::uint64_t frame, std::uint64_t amount,
    const std::optional<LoopRegion>& loop) noexcept {
    if (!loop) return frame + amount;
    if (frame < loop->startFrame) {
        const std::uint64_t untilStart = loop->startFrame - frame;
        if (amount < untilStart) return frame + amount;
        amount -= untilStart;
        frame = loop->startFrame;
    }
    const std::uint64_t length = loop->endFrame - loop->startFrame;
    if (length == 0) return frame + amount;
    if (frame >= loop->endFrame)
        frame = loop->startFrame + (frame - loop->startFrame) % length;
    const std::uint64_t offset = frame - loop->startFrame;
    return loop->startFrame + (offset + amount) % length;
}

[[nodiscard]] inline std::uint64_t loopWrapCount(
    std::uint64_t frame, std::uint64_t amount,
    const std::optional<LoopRegion>& loop) noexcept {
    if (!loop || amount == 0 || loop->endFrame <= loop->startFrame) return 0;
    if (frame < loop->startFrame) {
        const std::uint64_t untilLoop = loop->startFrame - frame;
        if (amount <= untilLoop) return 0;
        amount -= untilLoop;
        frame = loop->startFrame;
    }
    const std::uint64_t length = loop->endFrame - loop->startFrame;
    if (frame >= loop->endFrame)
        frame = loop->startFrame + (frame - loop->startFrame) % length;
    const std::uint64_t untilEnd = loop->endFrame - frame;
    if (amount < untilEnd) return 0;
    amount -= untilEnd;
    return 1U + amount / length;
}

// Bounded multi-producer/single-consumer (or single-producer/single-consumer)
// queue. The sequence protocol keeps all callback operations lock-free.
template <class T, std::size_t Capacity>
class BoundedQueue final {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0);
    struct Cell {
        std::atomic<std::size_t> sequence{};
        T value{};
    };

public:
    BoundedQueue() {
        for (std::size_t i = 0; i < Capacity; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }
    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    [[nodiscard]] bool push(const T& value) noexcept {
        std::size_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[position & (Capacity - 1)];
            const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) -
                                             static_cast<std::intptr_t>(position);
            if (difference == 0) {
                if (enqueue_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                    cell.value = value;
                    cell.sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_.load(std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] bool pop(T& value) noexcept {
        std::size_t position = dequeue_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[position & (Capacity - 1)];
            const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) -
                                             static_cast<std::intptr_t>(position + 1);
            if (difference == 0) {
                if (dequeue_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                    value = cell.value;
                    cell.sequence.store(position + Capacity, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = dequeue_.load(std::memory_order_relaxed);
            }
        }
    }
    [[nodiscard]] std::size_t available() const noexcept {
        const std::size_t written = enqueue_.load(std::memory_order_acquire);
        const std::size_t read = dequeue_.load(std::memory_order_acquire);
        const std::size_t used = written - read;
        return used >= Capacity ? 0 : Capacity - used;
    }
    [[nodiscard]] bool has_space() const noexcept { return available() != 0; }

private:
    alignas(64) std::array<Cell, Capacity> cells_{};
    alignas(64) std::atomic<std::size_t> enqueue_{};
    alignas(64) std::atomic<std::size_t> dequeue_{};
};

struct SourceValueRecord {
    std::string sourceDeviceId;
    std::string sourcePort{"out"};
    std::atomic<double> value{};
};
struct TapRecord {
    std::string nodeId;
    std::uint32_t capacity{};
    std::unique_ptr<std::atomic<float>[]> left;
    std::unique_ptr<std::atomic<float>[]> right;
    std::atomic<std::uint64_t> sequence{};
    std::atomic<bool> valid{};
    std::atomic<std::uint64_t> firstFrame{};
    std::atomic<std::uint32_t> frames{};
    std::atomic<std::uint32_t> delayCompensationFrames{};
};

struct ParameterBinding {
    std::uint32_t target{};
    ParameterHandle handle{};
    std::vector<SourceValueRecord*> modulationSources;
    ParameterHandle monitorHandle{};
    double mainBaseValue{};
    double monitorBaseValue{};
    bool mainOverrideActive{};
    bool monitorOverrideActive{};
    double mainOverrideValue{};
    double monitorOverrideValue{};
    bool liveWriteAllowed{true};
};
struct FaderBinding {
    std::uint32_t target{};
    TrackHandle handle{};
    TrackHandle monitorHandle{};
    double mainBaseDb{};
    double monitorBaseDb{};
    bool mainOverrideActive{};
    bool monitorOverrideActive{};
    double mainOverrideDb{};
    double monitorOverrideDb{};
};
struct MeterBinding {
    std::uint32_t meter{};
    TapHandle tap{};
    TapHandle monitorTap{};
};
struct TapBinding {
    TapRecord* record{};
    TapHandle tap{};
    TapHandle monitorTap{};
};
struct ProbeBinding {
    std::string sourceId;
    ProbeHandle handle{};
    ProbeHandle monitorHandle{};
    ProbeValueKind kind{ProbeValueKind::stereo};
};
struct WetTailTap {
    TapHandle inputTap{};
    TapHandle effectTap{};
    ParameterHandle wetParameter{};
    ParameterHandle timeParameter{};
    ParameterHandle feedbackParameter{};
    ParameterHandle syncParameter{};
    ParameterHandle divisionParameter{};
    ParameterHandle roomSizeParameter{};
    TapHandle monitorInputTap{};
    TapHandle monitorEffectTap{};
    ParameterHandle monitorWetParameter{};
    ParameterHandle monitorTimeParameter{};
    ParameterHandle monitorFeedbackParameter{};
    ParameterHandle monitorSyncParameter{};
    ParameterHandle monitorDivisionParameter{};
    ParameterHandle monitorRoomSizeParameter{};
    double minimumTempoBpm{120.0};
    std::uint64_t periodFrames{};
    std::uint64_t tailFrames{};
    bool delay{};
};
struct WetTailMonitor {
    std::uint32_t trackSlot{};
    std::uint64_t quietFramesRequired{};
    std::uint64_t maximumTailFrames{};
    std::vector<WetTailTap> taps;
    bool tapsComplete{true};
};
struct MetronomeTick {
    std::uint32_t frameOffset{};
    bool accent{};
};

struct Graph {
    std::unique_ptr<Engine> engine;
    std::unique_ptr<Engine> monitorEngine;
    EnginePerformanceStateMetadata performanceStateMetadata;
    EnginePerformanceStateMetadata monitorPerformanceStateMetadata;
    std::shared_ptr<const LiveCommittedSnapshot> source;
    std::unique_ptr<TimelineClock> clock;
    std::string branch;
    std::string revision;
    std::uint64_t branchId{};
    std::uint64_t projectHash{};
    std::uint64_t revisionHash{};
    std::uint64_t topologyHash{};
    std::uint64_t request{};
    std::uint64_t mainFaultDropsSeen{};
    std::uint64_t monitorFaultDropsSeen{};
    std::uint64_t transportSequenceAtBuild{};
    std::uint64_t restartEpochAtBuild{};
    std::uint64_t adoptAt{};
    std::uint64_t targetTimeline{};
    std::uint64_t targetLoopPass{};
    std::optional<LoopRegion> loop;
    std::uint32_t delayCompensationFrames{};
    std::uint32_t monitorDelayCompensationFrames{};
    bool renderingOriginalSources{};
    bool supportsLiveStateTransfer{};
    std::optional<LiveTransportSnapshot::State> stateAfterAdoption;
    bool anchorTransport{};
    bool clearsRestart{};
    bool explicitSeek{};
    std::uint64_t transferSourceRequest{};
    bool transferPrepared{};
    std::array<bool, kMidiTrackCapacity> liveMidiControlStateCompatible{};
    std::vector<std::uint32_t> targetSlots;
    std::vector<ParameterBinding> parameters;
    std::vector<FaderBinding> faders;
    std::vector<MeterBinding> meters;
    std::vector<TapBinding> taps;
    std::array<bool, kMeterCapacity> activeMeterSlots{};
    std::array<bool, kMidiTrackCapacity> liveWetTrackSlots{};
    std::uint32_t masterMeter{std::numeric_limits<std::uint32_t>::max()};
    std::vector<TrackHandle> inputTrackHandles;
    std::vector<TrackHandle> monitorInputTrackHandles;
    std::vector<bool> liveMidiInputAllowed;
    std::vector<PerformanceEvent> performanceEvents;
    std::vector<PerformanceEvent> monitorPerformanceEvents;
    std::vector<std::uint16_t> pausedLiveChannels;
    std::vector<float> scratchLeft;
    std::vector<float> scratchRight;
    std::vector<Stereo> auditionMix;
    std::vector<ProbeBinding> probes;
    std::vector<MetronomeTick> metronomeTicks;
    std::vector<WetTailMonitor> liveWetTailMonitors;
};

} // namespace divisi::live_detail
