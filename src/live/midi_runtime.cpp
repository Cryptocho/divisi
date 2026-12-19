#include "midi_runtime.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <utility>

namespace divisi::live_detail {

namespace {
// Synthetic state is appended before this block's queued MIDI. At a shared
// frame, sequence zero keeps that replay ahead of real input; equal prelude
// sequences retain their append order in Engine.
constexpr std::uint64_t kReplayPreludeSequence = 0;

void reorderSameFrameSourceSequenceSlots(std::vector<QueuedMidiEvent>& events,
                                         std::vector<QueuedMidiEvent>& scratch) noexcept {
    const auto sourceSequenceLess = [](const QueuedMidiEvent& a,
                                       const QueuedMidiEvent& b) noexcept {
        if (a.frame != b.frame) return a.frame < b.frame;
        if (a.sourceSlot != b.sourceSlot) return a.sourceSlot < b.sourceSlot;
        const bool aSequenced = a.sourceSequence != 0;
        const bool bSequenced = b.sourceSequence != 0;
        if (aSequenced != bSequenced) return aSequenced;
        if (aSequenced && a.sourceSequence != b.sourceSequence)
            return a.sourceSequence < b.sourceSequence;
        return a.sequence < b.sequence;
    };
    std::sort(events.begin(), events.end(), sourceSequenceLess);
    // Keep the original arrival slots, but assign each same-frame source's
    // sequenced events those slots in sourceSequence order. Unsequenced events
    // and other sources retain their own slots.
    for (std::size_t begin = 0; begin < events.size();) {
        if (events[begin].sourceSequence == 0) {
            ++begin;
            continue;
        }
        std::size_t end = begin + 1U;
        while (end < events.size() &&
               events[end].frame == events[begin].frame &&
               events[end].sourceSlot == events[begin].sourceSlot &&
               events[end].sourceSequence != 0)
            ++end;
        bool inverted = false;
        for (std::size_t index = begin + 1U; index < end; ++index) {
            if (events[index].sequence < events[index - 1U].sequence) {
                inverted = true;
                break;
            }
        }
        if (inverted) {
            scratch.clear();
            scratch.insert(scratch.end(),
                events.begin() + static_cast<std::ptrdiff_t>(begin),
                events.begin() + static_cast<std::ptrdiff_t>(end));
            std::sort(scratch.begin(), scratch.end(),
                [](const QueuedMidiEvent& a, const QueuedMidiEvent& b) noexcept {
                    return a.sequence < b.sequence;
                });
            for (std::size_t index = begin; index < end; ++index)
                events[index].sequence = scratch[index - begin].sequence;
            scratch.clear();
        }
        begin = end;
    }
}
} // namespace

void MidiRuntime::rememberTransportBlock(std::uint64_t monotonicStart,
                                         std::uint64_t monotonicEnd,
                                         std::uint64_t timelineStart,
                                         std::uint64_t blockLoopPass,
                                         std::optional<LoopRegion> loop,
                                         bool playing) noexcept {
    TransportFrameStamp& stamp =
        transportHistory_[transportHistoryWrite_ % kTransportHistoryCapacity];
    stamp.monotonicStart = monotonicStart;
    stamp.monotonicEnd = monotonicEnd;
    stamp.timelineStart = timelineStart;
    stamp.loopPass = blockLoopPass;
    stamp.loop = loop;
    stamp.playing = playing;
    ++transportHistoryWrite_;
}

[[nodiscard]] std::pair<std::uint64_t, std::uint64_t> MidiRuntime::transportAtFrame(
    std::uint64_t frame, std::uint64_t fallbackTimeline, std::uint64_t fallbackLoopPass,
    std::optional<LoopRegion> fallbackLoop, bool fallbackPlaying,
    std::uint64_t monotonicNow) noexcept {
    const std::size_t available = std::min<std::size_t>(transportHistoryWrite_,
                                                        kTransportHistoryCapacity);
    for (std::size_t age = 0; age < available; ++age) {
        const std::size_t index =
            (transportHistoryWrite_ - 1U - age) % kTransportHistoryCapacity;
        const TransportFrameStamp& stamp = transportHistory_[index];
        if (frame < stamp.monotonicStart || frame >= stamp.monotonicEnd) continue;
        const std::uint64_t offset = frame - stamp.monotonicStart;
        if (!stamp.playing) return {stamp.timelineStart, stamp.loopPass};
        return {advancedTimeline(stamp.timelineStart, offset, stamp.loop),
                stamp.loopPass + loopWrapCount(stamp.timelineStart, offset, stamp.loop)};
    }
    if (frame < monotonicNow)
        lateEvents_.fetch_add(1, std::memory_order_relaxed);
    if (!fallbackPlaying) return {fallbackTimeline, fallbackLoopPass};
    const std::uint64_t offset =
        frame >= monotonicNow ? frame - monotonicNow : 0;
    return {advancedTimeline(fallbackTimeline, offset, fallbackLoop),
            fallbackLoopPass + loopWrapCount(fallbackTimeline, offset, fallbackLoop)};
}

[[nodiscard]] std::uint64_t MidiRuntime::allocateMidiToken() noexcept {
    constexpr std::uint64_t kIdentityMask = (std::uint64_t{1} << 63U) - 1U;
    if (nextToken_ == 0 || nextToken_ > kIdentityMask) nextToken_ = 1;
    return nextToken_++;
}

std::size_t MidiRuntime::midiKeyIndex(std::uint32_t sourceSlot,
                                              std::uint8_t channel,
                                              std::uint8_t pitch) noexcept {
    return (static_cast<std::size_t>(sourceSlot) * 16U + channel) * 128U + pitch;
}

[[nodiscard]] TrackHandle MidiRuntime::inputTrack(const Graph& graph, std::uint32_t slot) const noexcept {
    const auto& handles = monitorTarget_
        ? graph.monitorInputTrackHandles : graph.inputTrackHandles;
    return slot < handles.size() ? handles[slot] : TrackHandle{};
}

[[nodiscard]] bool MidiRuntime::appendPerformance(Graph& graph, std::uint32_t trackSlot,
                                      PerformanceEventKind kind, std::uint64_t token,
                                      std::uint64_t sequence, std::uint8_t channel,
                                      std::uint8_t pitch, std::uint8_t velocity,
                                      float controlValue, std::uint32_t sourceSlot,
                                      std::uint8_t controller,
                                      std::uint16_t value,
                                      bool internalControlReset) noexcept {
    const TrackHandle handle = inputTrack(graph, trackSlot);
    if (!handle) {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Engine& eventEngine = monitorTarget_
        ? *graph.monitorEngine : *graph.engine;
    if (!eventEngine.accepts_live_performance(handle)) {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    auto& events = monitorTarget_
        ? graph.monitorPerformanceEvents : graph.performanceEvents;
    if (events.size() >= events.capacity()) {
        droppedEvents_.fetch_add(1, std::memory_order_relaxed);
        take_.noteCaptureDrop(take_.activeId(), 1, true);
        performanceDropPending_ = true;
        if (sourceSlot < kMidiSourceCapacity)
            panicPending_[sourceSlot].store(true, std::memory_order_release);
        else
            panicAllPending_.store(true, std::memory_order_release);
        return false;
    }
    PerformanceEvent event{0, handle, token, sequence, kind, channel, pitch,
        static_cast<float>(velocity) / 127.0F, controlValue, controller, value};
    event.internalControlReset = internalControlReset;
    event.sourceSlot = static_cast<std::uint8_t>(sourceSlot);
    events.push_back(event);
    return true;
}
bool MidiRuntime::controlTouched(const MidiChannelControls& state,
                                         std::uint8_t controller) noexcept {
    return (state.touchedCC[controller / 64U] &
            (std::uint64_t{1} << (controller % 64U))) != 0;
}

void MidiRuntime::setControlTouched(MidiChannelControls& state, std::uint8_t controller,
                              bool touched) noexcept {
    const std::uint64_t mask = std::uint64_t{1} << (controller % 64U);
    if (touched) state.touchedCC[controller / 64U] |= mask;
    else state.touchedCC[controller / 64U] &= ~mask;
}
bool MidiRuntime::sourceControlTouched(
    const MidiSourceChannelControls& state, std::uint8_t controller) noexcept {
    return (state.touchedCC[controller / 64U] &
            (std::uint64_t{1} << (controller % 64U))) != 0;
}

void MidiRuntime::setSourceControlTouched(MidiSourceChannelControls& state,
                                    std::uint8_t controller, bool touched) noexcept {
    const std::uint64_t mask = std::uint64_t{1} << (controller % 64U);
    if (touched) state.touchedCC[controller / 64U] |= mask;
    else state.touchedCC[controller / 64U] &= ~mask;
}


[[nodiscard]] bool MidiRuntime::appendControlPerformance(Graph& graph, std::uint32_t trackSlot,
                                            std::uint8_t channel,
                                            PerformanceEventKind kind,
                                            std::uint8_t controller,
                                            std::uint16_t value,
                                            std::uint32_t sourceSlot,
                                            std::uint64_t sequence,
                                            bool internalControlReset) noexcept {
    return appendPerformance(graph, trackSlot, kind, 0, sequence, channel,
                             0, 0, 0.0F, sourceSlot, controller, value,
                             internalControlReset);
}

[[nodiscard]] bool MidiRuntime::hasPerformanceSpace(const Graph& graph, std::size_t count) const noexcept {
    const auto& events = monitorTarget_
        ? graph.monitorPerformanceEvents : graph.performanceEvents;
    return count <= events.capacity() - events.size();
}

void MidiRuntime::markControlTarget(MidiChannelControls& state, bool targetMonitor) noexcept {
    state.mainDirty = targetMonitor;
    state.monitorDirty = !targetMonitor;
}
void MidiRuntime::markControlStateDirtyForTarget(bool targetMonitor) noexcept {
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    for (std::size_t trackSlot = 0; trackSlot < trackCount; ++trackSlot) {
        for (MidiChannelControls& state : trackControls_[trackSlot]) {
            if (!state.pitchBendTouched &&
                state.touchedCC[0] == 0 && state.touchedCC[1] == 0) continue;
            if (targetMonitor) state.monitorDirty = true;
            else state.mainDirty = true;
        }
    }
}
void MidiRuntime::resetChannelCache(MidiChannelControls& state, bool targetMonitor,
                              bool otherTargetDirty) noexcept {
    state = MidiChannelControls{};
    state.mainDirty = targetMonitor ? otherTargetDirty : false;
    state.monitorDirty = targetMonitor ? false : otherTargetDirty;
}

void MidiRuntime::resetSourceControlState(std::uint32_t sourceSlot, Graph* graph,
                             std::uint64_t triggeringSequence) noexcept {
    if (sourceSlot >= sourceControls_.size()) return;
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    std::size_t requiredPerformanceEvents = 0;
    if (graph != nullptr) {
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            const MidiSourceChannelControls& removed =
                sourceControls_[sourceSlot][channel];
            const std::uint32_t trackSlot = removed.trackSlot;
            if (trackSlot >= trackCount) continue;
            const MidiChannelControls& state = trackControls_[trackSlot][channel];
            bool resetControllers = state.pitchBendTouched &&
                state.pitchBendSource == sourceSlot;
            for (std::uint8_t cc = 0; cc < 128; ++cc)
                resetControllers = resetControllers ||
                    (controlTouched(state, cc) && state.ccSources[cc] == sourceSlot);
            if (!resetControllers) continue;

            std::size_t eventCount = 1;
            for (std::uint8_t cc = 0; cc < 128; ++cc) {
                std::uint64_t latestSequence = 0;
                for (std::uint32_t other = 0; other < kMidiSourceCapacity; ++other) {
                    if (other == sourceSlot ||
                        !sourceClocks_[other].connected ||
                        sourceClocks_[other].terminalSeen) continue;
                    const MidiSourceChannelControls& candidate =
                        sourceControls_[other][channel];
                    if (candidate.trackSlot == trackSlot &&
                        sourceControlTouched(candidate, cc))
                        latestSequence = std::max(latestSequence,
                                                  candidate.ccSequences[cc]);
                }
                if (latestSequence != 0) ++eventCount;
            }

            if (state.pitchBendTouched) {
                std::uint64_t latestBendSequence = 0;
                for (std::uint32_t other = 0; other < kMidiSourceCapacity; ++other) {
                    if (other == sourceSlot ||
                        !sourceClocks_[other].connected ||
                        sourceClocks_[other].terminalSeen) continue;
                    const MidiSourceChannelControls& candidate =
                        sourceControls_[other][channel];
                    if (candidate.trackSlot == trackSlot && candidate.pitchBendTouched)
                        latestBendSequence = std::max(latestBendSequence,
                                                      candidate.pitchBendSequence);
                }
                if (latestBendSequence != 0) ++eventCount;
            }
            requiredPerformanceEvents += eventCount;
        }
        if (requiredPerformanceEvents != 0 &&
            !hasPerformanceSpace(*graph, requiredPerformanceEvents)) {
            droppedEvents_.fetch_add(requiredPerformanceEvents,
                                             std::memory_order_relaxed);
            panicPending_[sourceSlot].store(true, std::memory_order_release);
            return;
        }
    }
    for (std::uint8_t channel = 0; channel < 16; ++channel) {
        MidiSourceChannelControls& removed = sourceControls_[sourceSlot][channel];
        const std::uint32_t trackSlot = removed.trackSlot;
        if (trackSlot >= trackCount) {
            removed = {};
            continue;
        }
        MidiChannelControls& state = trackControls_[trackSlot][channel];
        bool resetControllers = false;
        for (std::uint8_t cc = 0; cc < 128; ++cc)
            resetControllers = resetControllers ||
                (controlTouched(state, cc) && state.ccSources[cc] == sourceSlot);
        const bool resetBend = state.pitchBendTouched &&
            state.pitchBendSource == sourceSlot;
        resetControllers = resetControllers || resetBend;
        const bool restoreBend = resetControllers && state.pitchBendTouched;
        if (!resetControllers) {
            removed = {};
            continue;
        }

        std::array<bool, 128> retainedTouched{};
        std::array<std::uint8_t, 128> retainedValues{};
        std::array<std::uint8_t, 128> retainedSources{};
        std::size_t retainedCount = 0;
        for (std::uint8_t cc = 0; cc < 128; ++cc) {
            std::uint64_t latestSequence = 0;
            for (std::uint32_t other = 0; other < kMidiSourceCapacity; ++other) {
                if (other == sourceSlot ||
                    !sourceClocks_[other].connected ||
                    sourceClocks_[other].terminalSeen) continue;
                const MidiSourceChannelControls& candidate =
                    sourceControls_[other][channel];
                if (candidate.trackSlot != trackSlot ||
                    !sourceControlTouched(candidate, cc) ||
                    candidate.ccSequences[cc] <= latestSequence) continue;
                latestSequence = candidate.ccSequences[cc];
                retainedValues[cc] = candidate.ccValues[cc];
                retainedSources[cc] = static_cast<std::uint8_t>(other);
            }
            if (latestSequence == 0) continue;
            retainedTouched[cc] = true;
            ++retainedCount;
        }

        std::uint64_t retainedBendSequence = 0;
        std::uint16_t retainedBend = 8192;
        std::uint8_t retainedBendSource = 0;
        if (restoreBend) {
            for (std::uint32_t other = 0; other < kMidiSourceCapacity; ++other) {
                if (other == sourceSlot ||
                    !sourceClocks_[other].connected ||
                    sourceClocks_[other].terminalSeen) continue;
                const MidiSourceChannelControls& candidate =
                    sourceControls_[other][channel];
                if (candidate.trackSlot != trackSlot || !candidate.pitchBendTouched ||
                    candidate.pitchBendSequence <= retainedBendSequence) continue;
                retainedBendSequence = candidate.pitchBendSequence;
                retainedBend = candidate.pitchBend;
                retainedBendSource = static_cast<std::uint8_t>(other);
            }
        }

        const std::size_t eventCount = 1U + retainedCount +
                                       (retainedBendSequence != 0 ? 1U : 0U);

        const bool anchoredToInputOrder = triggeringSequence != 0;
        const std::uint64_t firstSequence = anchoredToInputOrder
            ? triggeringSequence
            : eventSequence_.fetch_add(static_cast<std::uint64_t>(eventCount),
                                           std::memory_order_relaxed) + 1U;
        std::uint64_t nextSequence = firstSequence;
        std::uint64_t lastSequence = firstSequence;
        const auto eventSequence = [&]() noexcept {
            if (anchoredToInputOrder) return firstSequence;
            lastSequence = nextSequence++;
            return lastSequence;
        };
        const std::uint64_t resetSequence = eventSequence();
        if (graph != nullptr)
            (void)appendControlPerformance(*graph, trackSlot, channel,
                PerformanceEventKind::controlChange, 121, 0, sourceSlot,
                resetSequence, true);
        for (std::uint8_t cc = 0; cc < 128; ++cc) {
            if (!retainedTouched[cc]) continue;
            const std::uint64_t sequence = eventSequence();
            if (graph != nullptr)
                (void)appendControlPerformance(*graph, trackSlot, channel,
                    PerformanceEventKind::controlChange, cc, retainedValues[cc],
                    retainedSources[cc], sequence);
        }
        std::uint64_t bendOutputSequence = 0;
        if (retainedBendSequence != 0) {
            bendOutputSequence = eventSequence();
            if (graph != nullptr)
                (void)appendControlPerformance(*graph, trackSlot, channel,
                    PerformanceEventKind::pitchBend, 0, retainedBend,
                    retainedBendSource, bendOutputSequence);
        }

        state = MidiChannelControls{};
        state.resetSequence = firstSequence;
        state.replaySequence = lastSequence;
        if (retainedBendSequence != 0) {
            state.pitchBend = retainedBend;
            state.pitchBendSource = retainedBendSource;
            state.pitchBendSequence = bendOutputSequence;
            state.pitchBendTouched = true;
        }
        for (std::uint8_t cc = 0; cc < 128; ++cc) {
            if (!retainedTouched[cc]) continue;
            state.ccValues[cc] = retainedValues[cc];
            state.ccSources[cc] = retainedSources[cc];
            setControlTouched(state, cc, true);
        }
        markControlTarget(state, monitorTarget_);
        if (graph == nullptr) {
            state.mainDirty = true;
            state.monitorDirty = true;
        }
        removed = {};
    }
}

void MidiRuntime::resetTrackControlState(std::uint32_t trackSlot, Graph* graph,
                            std::uint32_t sourceSlot) noexcept {
    if (trackSlot >= kMidiTrackCapacity) return;
    if (graph != nullptr) {
        std::size_t resetCount = 0;
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            const MidiChannelControls& state = trackControls_[trackSlot][channel];
            if (state.pitchBendTouched || state.touchedCC[0] != 0 ||
                state.touchedCC[1] != 0)
                ++resetCount;
        }
        if (resetCount != 0 && !hasPerformanceSpace(*graph, resetCount)) {
            droppedEvents_.fetch_add(resetCount, std::memory_order_relaxed);
            panicAllPending_.store(true, std::memory_order_release);
            return;
        }
    }
    for (std::uint8_t channel = 0; channel < 16; ++channel) {
        MidiChannelControls& state = trackControls_[trackSlot][channel];
        const bool hasState = state.pitchBendTouched ||
            state.touchedCC[0] != 0 || state.touchedCC[1] != 0;
        if (!hasState) continue;
        if (graph != nullptr)
            (void)appendControlPerformance(*graph, trackSlot, channel,
                PerformanceEventKind::controlChange, 121, 0, sourceSlot, 0, true);
        resetChannelCache(state, monitorTarget_, true);
        if (graph == nullptr) {
            state.mainDirty = true;
            state.monitorDirty = true;
        }
        for (auto& source : sourceControls_)
            if (source[channel].trackSlot == trackSlot)
                source[channel] = {};
    }
}
void MidiRuntime::clearUntransferableMidiControlState(const Graph& candidate) noexcept {
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    for (std::uint32_t trackSlot = 0; trackSlot < trackCount; ++trackSlot) {
        if (candidate.liveMidiControlStateCompatible[trackSlot]) continue;
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            trackControls_[trackSlot][channel] = {};
            for (auto& source : sourceControls_)
                if (source[channel].trackSlot == trackSlot)
                    source[channel] = {};
        }
    }
}

void MidiRuntime::capturePausedLiveChannels(Graph& graph) noexcept {
    std::fill(graph.pausedLiveChannels.begin(), graph.pausedLiveChannels.end(), 0);
    for (const MidiActiveNote& note : activeNotes_) {
        if (!note.active || note.trackSlot >= graph.pausedLiveChannels.size() ||
            note.channel >= 16) continue;
        graph.pausedLiveChannels[note.trackSlot] |=
            static_cast<std::uint16_t>(std::uint16_t{1} << note.channel);
    }
    for (const MidiSourceClock& source : sourceClocks_) {
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            if (!source.sustainDown[channel]) continue;
            const std::uint32_t trackSlot = source.sustainTrackSlot[channel];
            if (trackSlot < graph.pausedLiveChannels.size())
                graph.pausedLiveChannels[trackSlot] |=
                    static_cast<std::uint16_t>(std::uint16_t{1} << channel);
        }
    }
}

[[nodiscard]] bool MidiRuntime::replayActiveMidiNotes(Graph& graph, bool targetMonitor,
                                          bool includeExternal) noexcept {
    const bool previousTarget = monitorTarget_;
    monitorTarget_ = targetMonitor;
    std::size_t required = 0;
    for (std::uint32_t trackSlot = 0;
         trackSlot < trackCount_.load(std::memory_order_acquire); ++trackSlot) {
        for (const MidiChannelControls& state : trackControls_[trackSlot]) {
            const bool dirty = targetMonitor ? state.monitorDirty : state.mainDirty;
            if (!dirty) continue;
            required += 1U + (state.pitchBendTouched ? 1U : 0U);
            for (std::uint8_t cc = 0; cc < 128; ++cc)
                if (controlTouched(state, cc)) ++required;
        }
    }
    for (const MidiActiveNote& note : activeNotes_)
        if (note.active &&
            (note.sourceSlot == liveKeyboardSourceSlot || includeExternal)) ++required;
    if (includeExternal) {
        for (std::uint32_t sourceSlot = 0; sourceSlot < liveKeyboardSourceSlot; ++sourceSlot)
            for (std::uint8_t channel = 0; channel < 16; ++channel)
                if (sourceClocks_[sourceSlot].sustainDown[channel]) ++required;
    }
    if (!hasPerformanceSpace(graph, required)) {
        droppedEvents_.fetch_add(1, std::memory_order_relaxed);
        panicAllPending_.store(true, std::memory_order_release);
        monitorTarget_ = previousTarget;
        return false;
    }
    bool complete = true;
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    for (std::uint32_t trackSlot = 0; trackSlot < trackCount; ++trackSlot) {
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            MidiChannelControls& state = trackControls_[trackSlot][channel];
            bool& dirty = targetMonitor ? state.monitorDirty : state.mainDirty;
            if (!dirty) continue;
            complete = appendControlPerformance(graph, trackSlot, channel,
                PerformanceEventKind::controlChange, 121, 0, liveKeyboardSourceSlot,
                kReplayPreludeSequence, true) && complete;
            for (std::uint8_t cc = 0; cc < 128; ++cc) {
                if (!controlTouched(state, cc)) continue;
                complete = appendControlPerformance(graph, trackSlot, channel,
                    PerformanceEventKind::controlChange, cc, state.ccValues[cc],
                    state.ccSources[cc], kReplayPreludeSequence) && complete;
            }
            if (state.pitchBendTouched)
                complete = appendControlPerformance(graph, trackSlot, channel,
                    PerformanceEventKind::pitchBend, 0, state.pitchBend,
                    state.pitchBendSource, kReplayPreludeSequence) && complete;
            if (complete) dirty = false;
        }
    }
    for (const MidiActiveNote& note : activeNotes_) {
        if (!note.active ||
            (note.sourceSlot != liveKeyboardSourceSlot && !includeExternal)) continue;
        complete = appendPerformance(graph, note.trackSlot, PerformanceEventKind::noteOn,
            note.token, kReplayPreludeSequence, note.channel, note.pitch, note.velocity, 0.0F,
            note.sourceSlot) && complete;
    }
    if (includeExternal) {
        for (std::uint32_t sourceSlot = 0; sourceSlot < liveKeyboardSourceSlot; ++sourceSlot) {
            const MidiSourceClock& source = sourceClocks_[sourceSlot];
            for (std::uint8_t channel = 0; channel < 16; ++channel) {
                if (!source.sustainDown[channel]) continue;
                complete = appendPerformance(graph, source.sustainTrackSlot[channel],
                    PerformanceEventKind::sustain, 0, kReplayPreludeSequence,
                    channel, 0, 0, 1.0F,
                    sourceSlot) && complete;
            }
        }
    }
    monitorTarget_ = previousTarget;
    return complete;
}

[[nodiscard]] bool MidiRuntime::appendPausedArrangementAllNotesOff(Graph& graph) noexcept {
    bool complete = true;
    const bool previousTarget = monitorTarget_;
    monitorTarget_ = false;
    for (std::uint32_t trackSlot = 0;
         trackSlot < graph.pausedLiveChannels.size(); ++trackSlot) {
        const std::uint16_t mask = graph.pausedLiveChannels[trackSlot];
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            if ((mask & (std::uint16_t{1} << channel)) == 0) continue;
            complete = appendPerformance(graph, trackSlot,
                PerformanceEventKind::allNotesOff, 0, kReplayPreludeSequence,
                channel, 0, 0, 0.0F,
                kUnspecifiedMidiSourceSlot) && complete;
        }
    }
    monitorTarget_ = previousTarget;
    return complete;
}


[[nodiscard]] std::int32_t MidiRuntime::allocateActiveMidiNote() noexcept {
    for (std::size_t i = 0; i < activeNotes_.size(); ++i)
        if (!activeNotes_[i].active) return static_cast<std::int32_t>(i);
    return -1;
}

void MidiRuntime::removeActiveMidiNote(std::int32_t index) noexcept {
    if (index < 0 || static_cast<std::size_t>(index) >= activeNotes_.size()) return;
    MidiActiveNote& note = activeNotes_[static_cast<std::size_t>(index)];
    if (!note.active) return;
    MidiNotePairQueue& queue = noteQueues_[midiKeyIndex(note.sourceSlot, note.channel, note.pitch)];
    std::int32_t previous = -1;
    for (std::int32_t cursor = queue.head; cursor >= 0;
         cursor = activeNotes_[static_cast<std::size_t>(cursor)].next) {
        if (cursor != index) {
            previous = cursor;
            continue;
        }
        const std::int32_t next = note.next;
        if (previous < 0) queue.head = next;
        else activeNotes_[static_cast<std::size_t>(previous)].next = next;
        if (queue.tail == index) queue.tail = previous;
        break;
    }
    note.active = false;
    note.next = -1;
    activeNoteCount_.fetch_sub(1, std::memory_order_relaxed);
}

[[nodiscard]] std::int32_t MidiRuntime::popActiveMidiNote(std::uint32_t sourceSlot,
                                             std::uint8_t channel,
                                             std::uint8_t pitch) noexcept {
    MidiNotePairQueue& queue = noteQueues_[midiKeyIndex(sourceSlot, channel, pitch)];
    const std::int32_t index = queue.head;
    if (index < 0) return -1;
    MidiActiveNote& note = activeNotes_[static_cast<std::size_t>(index)];
    queue.head = note.next;
    if (queue.head < 0) queue.tail = -1;
    note.next = -1;
    note.active = false;
    activeNoteCount_.fetch_sub(1, std::memory_order_relaxed);
    return index;
}

[[nodiscard]] bool MidiRuntime::hasActiveKeyboardMidiNotes() const noexcept {
    for (const MidiActiveNote& note : activeNotes_)
        if (note.active && note.sourceSlot == liveKeyboardSourceSlot) return true;
    return false;
}
[[nodiscard]] bool MidiRuntime::hasLiveInputStateForTrack(
    std::uint32_t trackSlot, const Graph& graph, bool playing) const noexcept {
    for (const MidiActiveNote& note : activeNotes_)
        if (note.active && note.trackSlot == trackSlot) return true;
    for (const MidiSourceClock& source : sourceClocks_) {
        for (std::uint8_t channel = 0; channel < 16; ++channel)
            if (source.sustainDown[channel] &&
                source.sustainTrackSlot[channel] == trackSlot)
                return true;
    }
    if (trackSlot >= graph.inputTrackHandles.size()) return false;
    const TrackHandle mainHandle = graph.inputTrackHandles[trackSlot];
    const TrackHandle monitorHandle = trackSlot <
            graph.monitorInputTrackHandles.size()
        ? graph.monitorInputTrackHandles[trackSlot] : TrackHandle{};
    return (playing && mainHandle &&
            graph.engine->has_live_performance_for_track(mainHandle)) ||
        (!playing && monitorHandle &&
            graph.monitorEngine->has_live_performance_for_track(monitorHandle));
}

[[nodiscard]] bool MidiRuntime::hasActiveGraphPerformance(
    const Graph& graph, bool playing) const noexcept {
    if (activeNoteCount_.load(std::memory_order_relaxed) != 0) return true;
    for (const MidiSourceClock& source : sourceClocks_) {
        if (std::any_of(source.sustainDown.begin(), source.sustainDown.end(),
                        [](bool down) { return down; })) return true;
    }
    const auto& handles = playing ? graph.inputTrackHandles
                                  : graph.monitorInputTrackHandles;
    const Engine& engine = playing ? *graph.engine : *graph.monitorEngine;
    for (const TrackHandle track : handles)
        if (track && engine.has_live_performance_for_track(track)) return true;
    return false;
}

[[nodiscard]] bool MidiRuntime::hasPendingWetLiveState() const noexcept {
    return std::any_of(wetStateDirty_.begin(), wetStateDirty_.end(),
                       [](bool dirty) { return dirty; });
}

void MidiRuntime::updateWetLiveTailState(Graph& graph, Engine& engine, bool monitorEngine,
                                         std::uint32_t frames, bool playing) noexcept {
    constexpr float kWetTailAudibilityThreshold = 1.0e-7F;
    constexpr double kTailLevelThreshold = 1.0e-7;
    const std::uint64_t sampleRate = std::max<std::uint32_t>(engine.sample_rate(), 1U);
    const auto saturatingAdd = [](std::uint64_t lhs, std::uint64_t rhs) noexcept {
        return lhs > std::numeric_limits<std::uint64_t>::max() - rhs
            ? std::numeric_limits<std::uint64_t>::max() : lhs + rhs;
    };
    for (std::size_t slot = 0; slot < wetStateDirty_.size(); ++slot) {
        if (!wetStateDirty_[slot]) continue;
        if (hasLiveInputStateForTrack(static_cast<std::uint32_t>(slot), graph, playing)) {
            wetQuietFrames_[slot] = 0;
            wetElapsedFrames_[slot] = 0;
            wetTailClockStarted_[slot] = false;
            continue;
        }
        const auto monitor = std::find_if(
            graph.liveWetTailMonitors.begin(), graph.liveWetTailMonitors.end(),
            [slot](const WetTailMonitor& item) { return item.trackSlot == slot; });
        if (monitor == graph.liveWetTailMonitors.end()) {
            wetStateDirty_[slot] = false;
            wetQuietFrames_[slot] = 0;
            wetElapsedFrames_[slot] = 0;
            wetTailClockStarted_[slot] = false;
            continue;
        }
        if (!wetTailClockStarted_[slot]) {
            wetTailClockStarted_[slot] = true;
            wetQuietFrames_[slot] = 0;
            wetElapsedFrames_[slot] = 0;
            continue;
        }

        bool audibleTail = false;
        std::uint64_t requiredQuietFrames = monitor->quietFramesRequired;
        std::uint64_t dynamicEffectIncrease = 0;
        for (const WetTailTap& tap : monitor->taps) {
            const TapHandle inputHandle =
                monitorEngine ? tap.monitorInputTap : tap.inputTap;
            const TapHandle effectHandle =
                monitorEngine ? tap.monitorEffectTap : tap.effectTap;
            const ParameterHandle wetHandle =
                monitorEngine ? tap.monitorWetParameter : tap.wetParameter;
            const ParameterHandle timeHandle =
                monitorEngine ? tap.monitorTimeParameter : tap.timeParameter;
            const ParameterHandle feedbackHandle =
                monitorEngine ? tap.monitorFeedbackParameter : tap.feedbackParameter;
            const ParameterHandle syncHandle =
                monitorEngine ? tap.monitorSyncParameter : tap.syncParameter;
            const ParameterHandle divisionHandle =
                monitorEngine ? tap.monitorDivisionParameter : tap.divisionParameter;
            const ParameterHandle roomSizeHandle =
                monitorEngine ? tap.monitorRoomSizeParameter : tap.roomSizeParameter;
            if (!effectHandle) continue;
            const std::span<const Stereo> input = engine.tap_buffer(inputHandle);
            const std::span<const Stereo> output = engine.tap_buffer(effectHandle);
            const double wetValue = engine.parameter_target(wetHandle);
            if (!inputHandle || !wetHandle || input.size() < frames || output.size() < frames ||
                !std::isfinite(wetValue)) {
                audibleTail = true;
            } else {
                const float dryGain = 1.0F - static_cast<float>(
                    std::clamp(wetValue, 0.0, 1.0));
                for (std::uint32_t frame = 0; frame < frames; ++frame) {
                    const Stereo residual{
                        output[frame].l - input[frame].l * dryGain,
                        output[frame].r - input[frame].r * dryGain};
                    if (std::abs(residual.l) > kWetTailAudibilityThreshold ||
                        std::abs(residual.r) > kWetTailAudibilityThreshold) {
                        audibleTail = true;
                        break;
                    }
                }
            }

            const auto targetValue = [&engine](ParameterHandle handle,
                                               double fallback) noexcept {
                if (!handle) return fallback;
                const double value = engine.parameter_target(handle);
                return std::isfinite(value) ? value : fallback;
            };
            std::uint64_t periodFrames = tap.periodFrames;
            double feedback = 0.70;
            if (tap.delay) {
                const bool sync = targetValue(syncHandle, 0.0) >= 0.5;
                const double periodMs = sync
                    ? 60'000.0 * targetValue(divisionHandle, 1.0) /
                        tap.minimumTempoBpm
                    : targetValue(timeHandle,
                        static_cast<double>(tap.periodFrames) * 1000.0 /
                            static_cast<double>(sampleRate));
                const double boundedMs = std::clamp(periodMs, 1.0, 8'000.0);
                periodFrames = std::max<std::uint64_t>(
                    1U, static_cast<std::uint64_t>(std::ceil(
                        static_cast<double>(sampleRate) * boundedMs / 1000.0)));
                feedback = std::clamp(targetValue(feedbackHandle, 0.35), 0.0, 0.95);
            } else {
                const double roomSize =
                    std::clamp(targetValue(roomSizeHandle, 0.72), 0.0, 1.0);
                feedback = std::clamp(0.70 + 0.27 * roomSize, 0.0, 0.97);
            }
            requiredQuietFrames = std::max(requiredQuietFrames, periodFrames);
            const double repeats = feedback > 0.0
                ? std::ceil(std::log(kTailLevelThreshold) / std::log(feedback)) : 1.0;
            const std::uint64_t repeatCount = std::max<std::uint64_t>(
                1U, static_cast<std::uint64_t>(repeats));
            const std::uint64_t currentTailFrames = repeatCount >
                    std::numeric_limits<std::uint64_t>::max() / periodFrames
                ? std::numeric_limits<std::uint64_t>::max()
                : periodFrames * repeatCount;
            if (currentTailFrames > tap.tailFrames)
                dynamicEffectIncrease =
                    std::max(dynamicEffectIncrease, currentTailFrames - tap.tailFrames);
        }
        if (audibleTail) {
            wetQuietFrames_[slot] = 0;
        } else {
            wetQuietFrames_[slot] =
                saturatingAdd(wetQuietFrames_[slot], frames);
        }
        wetElapsedFrames_[slot] =
            saturatingAdd(wetElapsedFrames_[slot], frames);
        const std::uint64_t dynamicTailIncrease = dynamicEffectIncrease;
        const std::uint64_t maximumTailFrames =
            saturatingAdd(monitor->maximumTailFrames, dynamicTailIncrease);
        if (wetQuietFrames_[slot] >= requiredQuietFrames ||
            wetElapsedFrames_[slot] >= maximumTailFrames) {
            wetStateDirty_[slot] = false;
            wetQuietFrames_[slot] = 0;
            wetElapsedFrames_[slot] = 0;
            wetTailClockStarted_[slot] = false;
        }
    }
}


void MidiRuntime::armKeyboardAuditionTail() noexcept {
    keyboardTailActive_ = true;
    keyboardSilentFrames_ = 0;
}

void MidiRuntime::updateKeyboardAuditionTail(const float* left, const float* right,
                                std::uint32_t frames,
                                std::uint32_t sampleRate) noexcept {
    if (!keyboardTailActive_) return;
    if (hasActiveKeyboardMidiNotes()) {
        keyboardSilentFrames_ = 0;
        return;
    }
    float peak = 0.0F;
    for (std::uint32_t i = 0; i < frames; ++i) {
        peak = std::max(peak, std::abs(left[i]));
        peak = std::max(peak, std::abs(right[i]));
    }
    if (peak > 1.0e-7F) {
        keyboardSilentFrames_ = 0;
        return;
    }
    const std::uint64_t quietLimit = std::max<std::uint64_t>(1, sampleRate) * 2U;
    keyboardSilentFrames_ += frames;
    if (keyboardSilentFrames_ >= quietLimit) {
        keyboardTailActive_ = false;
        keyboardSilentFrames_ = 0;
    }
}

void MidiRuntime::clearTokens(Graph* graph) noexcept {
    keyboardTailActive_ = false;
    if (graph != nullptr) {
        std::fill(graph->pausedLiveChannels.begin(),
                  graph->pausedLiveChannels.end(), std::uint16_t{});
        graph->monitorPerformanceEvents.clear();
    }
    keyboardSilentFrames_ = 0;
    wetStateDirty_.fill(false);
    wetQuietFrames_.fill(0);
    wetElapsedFrames_.fill(0);
    wetTailClockStarted_.fill(false);
    keyboardGeneration_.fetch_add(1, std::memory_order_acq_rel);
    std::uint64_t released = 0;
    for (std::size_t i = 0; i < activeNotes_.size(); ++i) {
        if (!activeNotes_[i].active) continue;
        removeActiveMidiNote(static_cast<std::int32_t>(i));
        ++released;
    }
    for (MidiSourceClock& source : sourceClocks_)
        source.sustainDown.fill(false);
    for (auto& source : sourceControls_)
        for (auto& channel : source) channel = {};
    activeNoteCount_.store(0, std::memory_order_relaxed);
    if (released != 0) panicReleases_.fetch_add(released, std::memory_order_relaxed);
    for (auto& trackControls : trackControls_)
        trackControls = {};
}

void MidiRuntime::releaseSourceMidi(std::uint32_t sourceSlot, int channelFilter, Graph* graph,
                       bool forceGraph, bool captureNoteOffs, bool disconnect,
                       std::uint64_t frame, std::uint64_t monotonicNow,
                       std::uint64_t timelineStart,
                       std::uint64_t blockLoopPass, std::optional<LoopRegion> loop,
                       bool playing, std::uint32_t sampleRate,
                       std::uint64_t resetControlSequence) noexcept {
    if (sourceSlot >= kMidiSourceCapacity) return;
    const auto [timeline, pass] = transportAtFrame(
        frame, timelineStart, blockLoopPass, loop, playing, monotonicNow);
    MidiSourceClock& source = sourceClocks_[sourceSlot];
    for (std::size_t i = 0; i < activeNotes_.size(); ++i) {
        MidiActiveNote& note = activeNotes_[i];
        if (!note.active || note.sourceSlot != sourceSlot ||
            (channelFilter >= 0 && note.channel != static_cast<std::uint8_t>(channelFilter)))
            continue;
        const std::uint64_t sequence =
            eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
        QueuedMidiEvent off{frame, sequence, note.token, sourceSlot, MidiInputKind::noteOff,
                            note.channel, note.pitch, 0, note.trackSlot};
        if (graph != nullptr && (forceGraph || monitorEnabled_.load(std::memory_order_acquire)))
            (void)appendPerformance(*graph, note.trackSlot, PerformanceEventKind::noteOff,
                                    note.token, sequence, note.channel, note.pitch, 0, 0.0F,
                                    sourceSlot);
        if (captureNoteOffs) take_.recordMidi(off, note.token, timeline, pass, sampleRate);
        if (sourceSlot == liveKeyboardSourceSlot) armKeyboardAuditionTail();
        removeActiveMidiNote(static_cast<std::int32_t>(i));
        panicReleases_.fetch_add(1, std::memory_order_relaxed);
    }
    for (std::uint8_t channel = 0; channel < 16; ++channel) {
        if (channelFilter >= 0 && channel != static_cast<std::uint8_t>(channelFilter)) continue;
        if (!source.sustainDown[channel]) continue;
        const std::uint32_t trackSlot = source.sustainTrackSlot[channel];
        const std::uint64_t sequence =
            eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
        QueuedMidiEvent pedalOff{frame, sequence, 0, sourceSlot, MidiInputKind::sustain,
                                 channel, 64, 0, trackSlot};
        if (graph != nullptr && (forceGraph || monitorEnabled_.load(std::memory_order_acquire)))
            (void)appendPerformance(*graph, trackSlot, PerformanceEventKind::sustain, 0,
                                    sequence, channel, 0, 0, 0.0F, sourceSlot);
        if (captureNoteOffs) take_.recordMidi(pedalOff, 0, timeline, pass, sampleRate);
        source.sustainDown[channel] = false;
    }
    if (disconnect) {
        resetSourceControlState(sourceSlot, graph, resetControlSequence);
        source.connected = false;
        source.initialized = false;
        source.lastSourceSequence = 0;
        source.watermarkFrame = 0;
        source.sustainDown.fill(false);
        source.sustainTrackSlot.fill(std::numeric_limits<std::uint32_t>::max());
    }
}

void MidiRuntime::stopDeletedTrackMidi(Graph& graph, const Graph& candidate,
                          std::uint64_t frame, std::uint64_t timelineStart,
                          std::uint64_t blockLoopPass,
                          std::optional<LoopRegion> loop, bool playing,
                          std::uint32_t sampleRate) noexcept {
    std::array<bool, kMidiTrackCapacity> removedTracks{};
    const auto isRemoved = [&](std::uint32_t slot) noexcept {
        return slot >= candidate.inputTrackHandles.size() ||
            !candidate.inputTrackHandles[slot] ||
            slot >= candidate.liveMidiInputAllowed.size() ||
            !candidate.liveMidiInputAllowed[slot];
    };
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    for (std::uint32_t slot = 0; slot < trackCount; ++slot) {
        const bool wasAllowed = slot < graph.liveMidiInputAllowed.size() &&
            graph.liveMidiInputAllowed[slot];
        if (wasAllowed && isRemoved(slot)) removedTracks[slot] = true;
    }
    for (const MidiActiveNote& note : activeNotes_)
        if (note.active && note.trackSlot < removedTracks.size() &&
            isRemoved(note.trackSlot))
            removedTracks[note.trackSlot] = true;
    for (const MidiSourceClock& source : sourceClocks_) {
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            const std::uint32_t slot = source.sustainTrackSlot[channel];
            if (source.sustainDown[channel] && slot < removedTracks.size() &&
                isRemoved(slot))
                removedTracks[slot] = true;
        }
    }
    const std::size_t controlTrackCount = trackCount;
    for (std::uint32_t slot = 0; slot < controlTrackCount; ++slot) {
        if (!isRemoved(slot)) continue;
        for (const MidiChannelControls& controls : trackControls_[slot]) {
            if (controls.pitchBendTouched || controls.touchedCC[0] != 0 ||
                controls.touchedCC[1] != 0) {
                removedTracks[slot] = true;
                break;
            }
        }
    }
    const std::uint32_t activeRoute =
        activeTrackSlot_.load(std::memory_order_acquire);
    if (activeRoute < removedTracks.size() && isRemoved(activeRoute))
        removedTracks[activeRoute] = true;
    if (std::none_of(removedTracks.begin(), removedTracks.end(),
                     [](bool removed) { return removed; }))
        return;

    const auto [timeline, pass] = transportAtFrame(
        frame, timelineStart, blockLoopPass, loop, playing, frame);
    for (std::uint32_t slot = 0; slot < removedTracks.size(); ++slot) {
        if (!removedTracks[slot]) continue;
        const TrackHandle mainHandle = slot < graph.inputTrackHandles.size()
            ? graph.inputTrackHandles[slot] : TrackHandle{};
        const TrackHandle monitorHandle = slot < graph.monitorInputTrackHandles.size()
            ? graph.monitorInputTrackHandles[slot] : TrackHandle{};
        if (mainHandle)
            (void)graph.engine->release_live_performance_for_track(mainHandle);
        if (monitorHandle)
            (void)graph.monitorEngine->release_live_performance_for_track(monitorHandle);
        if (activeRoute == slot)
            activeTrackSlot_.store(std::numeric_limits<std::uint32_t>::max(),
                                      std::memory_order_release);
        wetStateDirty_[slot] = false;
        wetQuietFrames_[slot] = 0;
        wetElapsedFrames_[slot] = 0;
        wetTailClockStarted_[slot] = false;
        for (auto& controls : trackControls_[slot]) controls = {};
        for (std::uint8_t channel = 0; channel < 16; ++channel)
            for (auto& source : sourceControls_)
                if (source[channel].trackSlot == slot) source[channel] = {};
    }
    for (std::size_t i = 0; i < activeNotes_.size(); ++i) {
        const MidiActiveNote& note = activeNotes_[i];
        if (!note.active || note.trackSlot >= removedTracks.size() ||
            !removedTracks[note.trackSlot]) continue;
        const std::uint64_t sequence =
            eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
        QueuedMidiEvent off{frame, sequence, note.token, note.sourceSlot,
            MidiInputKind::noteOff, note.channel, note.pitch, 0, note.trackSlot};
        take_.recordMidi(off, note.token, timeline, pass, sampleRate);
        if (note.sourceSlot == liveKeyboardSourceSlot) armKeyboardAuditionTail();
        removeActiveMidiNote(static_cast<std::int32_t>(i));
        panicReleases_.fetch_add(1, std::memory_order_relaxed);
    }
    for (std::uint32_t sourceSlot = 0; sourceSlot < sourceClocks_.size(); ++sourceSlot) {
        MidiSourceClock& source = sourceClocks_[sourceSlot];
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            const std::uint32_t slot = source.sustainTrackSlot[channel];
            if (!source.sustainDown[channel] || slot >= removedTracks.size() ||
                !removedTracks[slot]) continue;
            const std::uint64_t sequence =
                eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
            QueuedMidiEvent pedalOff{frame, sequence, 0, sourceSlot, MidiInputKind::sustain,
                channel, 64, 0, slot};
            take_.recordMidi(pedalOff, 0, timeline, pass, sampleRate);
            source.sustainDown[channel] = false;
            source.sustainTrackSlot[channel] = std::numeric_limits<std::uint32_t>::max();
        }
    }
}

void MidiRuntime::releaseRoutedInputMidi(Graph* graph, std::uint32_t route,
                            std::uint64_t frame, std::uint64_t timelineStart,
                            std::uint64_t blockLoopPass, std::optional<LoopRegion> loop,
                            bool playing, std::uint32_t sampleRate) noexcept {
    const auto [timeline, pass] = transportAtFrame(
        frame, timelineStart, blockLoopPass, loop, playing, frame);
    const std::size_t trackCount = std::min<std::size_t>(
        trackCount_.load(std::memory_order_acquire), kMidiTrackCapacity);
    for (std::uint32_t trackSlot = 0; trackSlot < trackCount; ++trackSlot)
        if (trackSlot != route)
            resetTrackControlState(trackSlot, graph, liveKeyboardSourceSlot);
    for (std::size_t i = 0; i < activeNotes_.size(); ++i) {
        MidiActiveNote& note = activeNotes_[i];
        if (!note.active || note.sourceSlot >= liveKeyboardSourceSlot ||
            note.trackSlot == route) continue;
        const std::uint64_t sequence =
            eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
        if (graph != nullptr)
            (void)appendPerformance(*graph, note.trackSlot, PerformanceEventKind::noteOff,
                note.token, sequence, note.channel, note.pitch, 0, 0.0F, note.sourceSlot);
        QueuedMidiEvent off{frame, sequence, note.token, note.sourceSlot,
            MidiInputKind::noteOff, note.channel, note.pitch, 0, note.trackSlot};
        take_.recordMidi(off, note.token, timeline, pass, sampleRate);
        removeActiveMidiNote(static_cast<std::int32_t>(i));
        panicReleases_.fetch_add(1, std::memory_order_relaxed);
    }
    for (std::uint32_t sourceSlot = 0; sourceSlot < liveKeyboardSourceSlot; ++sourceSlot) {
        MidiSourceClock& source = sourceClocks_[sourceSlot];
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            if (!source.sustainDown[channel] || source.sustainTrackSlot[channel] == route)
                continue;
            const std::uint32_t trackSlot = source.sustainTrackSlot[channel];
            const std::uint64_t sequence =
                eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
            if (graph != nullptr)
                (void)appendPerformance(*graph, trackSlot, PerformanceEventKind::sustain,
                    0, sequence, channel, 0, 0, 0.0F, sourceSlot);
            QueuedMidiEvent pedalOff{frame, sequence, 0, sourceSlot, MidiInputKind::sustain,
                channel, 64, 0, trackSlot};
            take_.recordMidi(pedalOff, 0, timeline, pass, sampleRate);
            source.sustainDown[channel] = false;
        }
    }
}

void MidiRuntime::panicExternalMidi(Graph* graph, std::uint64_t frame, std::uint64_t timelineStart,
                       std::uint64_t blockLoopPass, std::optional<LoopRegion> loop,
                       bool playing, std::uint32_t sampleRate) noexcept {
    for (std::uint32_t source = 0; source < liveKeyboardSourceSlot; ++source) {
        releaseSourceMidi(source, -1, graph, true, true, false, frame, frame,
                          timelineStart,
                          blockLoopPass, loop, playing, sampleRate, 0);
        resetSourceControlState(source, graph, 0);
    }
}

void MidiRuntime::dispatchMidiEvent(const QueuedMidiEvent& queued, Graph* graph, bool monitor,
                       std::uint64_t blockStart, std::uint64_t timelineStart,
                       std::uint64_t blockLoopPass, std::optional<LoopRegion> loop,
                       bool playing, std::uint32_t sampleRate) noexcept {
    if (queued.sourceSlot >= kMidiSourceCapacity) {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (queued.sourceSlot == liveKeyboardSourceSlot &&
        queued.keyboardGeneration != keyboardGeneration_.load(std::memory_order_acquire)) return;
    const bool eventMonitor = monitor || queued.sourceSlot == liveKeyboardSourceSlot;
    if (queued.frame < blockStart) lateEvents_.fetch_add(1, std::memory_order_relaxed);
    const auto [timeline, pass] = transportAtFrame(
        queued.frame, timelineStart, blockLoopPass, loop, playing, blockStart);
    const std::uint32_t route = queued.routeSlot;
    MidiInputKind kind = queued.kind;
    if (kind == MidiInputKind::noteOn && queued.data2 == 0) kind = MidiInputKind::noteOff;
    if (kind == MidiInputKind::captureLoss) {
        take_.recordOverflow(queued, timeline, pass, sampleRate);
        resetSourceControlState(queued.sourceSlot, graph, queued.sequence);
        return;
    }
    if (kind == MidiInputKind::sourceTerminated) {
        MidiSourceClock& source = sourceClocks_[queued.sourceSlot];
        source.terminalSeen = true;
        source.terminationReason = queued.terminationReason;
        source.connected = false;
        releaseSourceMidi(queued.sourceSlot, -1, graph, true, false, true,
            queued.frame, blockStart, timelineStart, blockLoopPass, loop, playing, sampleRate,
            queued.sequence);
        take_.recordSourceTerminal(queued.sourceSlot, queued.terminationReason,
                             queued.frame, timeline, pass, sampleRate);
        return;
    }
    if (!routeAllowed(route)) {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (queued.sourceSlot < liveKeyboardSourceSlot &&
        route != activeTrackSlot_.load(std::memory_order_acquire))
        return;
    if (graph != nullptr && !inputTrack(*graph, route)) {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (graph != nullptr) {
        const TrackHandle mainTrack = route < graph->inputTrackHandles.size()
            ? graph->inputTrackHandles[route] : TrackHandle{};
        const TrackHandle monitorTrack = route < graph->monitorInputTrackHandles.size()
            ? graph->monitorInputTrackHandles[route] : TrackHandle{};
        if (!mainTrack || !monitorTrack ||
            !graph->engine->accepts_live_performance(mainTrack) ||
            !graph->monitorEngine->accepts_live_performance(monitorTrack)) {
            rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (kind == MidiInputKind::noteOn) {
        const std::int32_t index = allocateActiveMidiNote();
        if (index < 0) {
            take_.noteCaptureDrop(take_.activeId());
            droppedEvents_.fetch_add(1, std::memory_order_relaxed);
            panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
            return;
        }
        const std::uint64_t token = allocateMidiToken();
        MidiActiveNote& note = activeNotes_[static_cast<std::size_t>(index)];
        note.next = -1;
        note.token = token;
        note.sequence = queued.sequence;
        note.sourceSlot = queued.sourceSlot;
        note.trackSlot = route;
        note.channel = queued.channel;
        note.pitch = queued.data1;
        note.velocity = queued.data2;
        note.active = true;
        MidiNotePairQueue& queue = noteQueues_[
            midiKeyIndex(queued.sourceSlot, queued.channel, queued.data1)];
        if (queue.tail < 0) queue.head = index;
        else activeNotes_[static_cast<std::size_t>(queue.tail)].next = index;
        queue.tail = index;
        activeNoteCount_.fetch_add(1, std::memory_order_relaxed);
        if (queued.sourceSlot == liveKeyboardSourceSlot) armKeyboardAuditionTail();
        if (graph != nullptr && eventMonitor) {
            if (!appendPerformance(*graph, route, PerformanceEventKind::noteOn, token,
                queued.sequence, queued.channel, queued.data1, queued.data2, 0.0F,
                queued.sourceSlot)) {
                panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
            } else if (route < graph->liveWetTrackSlots.size() &&
                       graph->liveWetTrackSlots[route]) {
                wetStateDirty_[route] = true;
                wetQuietFrames_[route] = 0;
                wetElapsedFrames_[route] = 0;
                wetTailClockStarted_[route] = false;
            }
        }
        QueuedMidiEvent captured = queued;
        captured.kind = kind;
        captured.token = token;
        take_.recordMidi(captured, token, timeline, pass, sampleRate);
        return;
    }
    if (kind == MidiInputKind::noteOff) {
        const std::int32_t index = popActiveMidiNote(
            queued.sourceSlot, queued.channel, queued.data1);
        const std::uint64_t token = index >= 0
            ? activeNotes_[static_cast<std::size_t>(index)].token : 0;
        const std::uint32_t trackSlot = index >= 0
            ? activeNotes_[static_cast<std::size_t>(index)].trackSlot : route;
        if (token != 0 && queued.sourceSlot == liveKeyboardSourceSlot)
            armKeyboardAuditionTail();
        if (token != 0 && graph != nullptr && eventMonitor)
            (void)appendPerformance(*graph, trackSlot, PerformanceEventKind::noteOff, token,
                queued.sequence, queued.channel, queued.data1, queued.data2, 0.0F,
                queued.sourceSlot);
        QueuedMidiEvent captured = queued;
        captured.kind = kind;
        captured.token = token;
        take_.recordMidi(captured, token, timeline, pass, sampleRate);
        return;
    }
    if (kind == MidiInputKind::sustain) {
        MidiSourceClock& source = sourceClocks_[queued.sourceSlot];
        source.sustainDown[queued.channel] = queued.data2 >= 64;
        if (source.sustainDown[queued.channel]) source.sustainTrackSlot[queued.channel] = route;
        if (graph != nullptr && eventMonitor) {
            if (!appendPerformance(*graph, route, PerformanceEventKind::sustain, 0,
                queued.sequence, queued.channel, 0, 0,
                static_cast<float>(queued.data2) / 127.0F, queued.sourceSlot)) {
                panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
            } else if (source.sustainDown[queued.channel] &&
                       route < graph->liveWetTrackSlots.size() &&
                       graph->liveWetTrackSlots[route]) {
                wetStateDirty_[route] = true;
                wetQuietFrames_[route] = 0;
                wetElapsedFrames_[route] = 0;
                wetTailClockStarted_[route] = false;
            }
        }
        take_.recordMidi(queued, 0, timeline, pass, sampleRate);
        return;
    }
    const bool allSoundOff =
        (kind == MidiInputKind::allNotesOff && queued.data1 == 120U) ||
        (kind == MidiInputKind::controlChange && queued.data1 == 120U);
    if (allSoundOff) {
        bool releasedKeyboardNote = false;
        for (std::size_t index = 0; index < activeNotes_.size(); ++index) {
            const MidiActiveNote& note = activeNotes_[index];
            if (!note.active || note.sourceSlot != queued.sourceSlot ||
                note.trackSlot != route || note.channel != queued.channel) continue;
            releasedKeyboardNote = releasedKeyboardNote ||
                note.sourceSlot == liveKeyboardSourceSlot;
            removeActiveMidiNote(static_cast<std::int32_t>(index));
            panicReleases_.fetch_add(1, std::memory_order_relaxed);
        }
        if (releasedKeyboardNote) armKeyboardAuditionTail();
        MidiSourceClock& source = sourceClocks_[queued.sourceSlot];
        if (source.sustainDown[queued.channel] &&
            source.sustainTrackSlot[queued.channel] == route) {
            source.sustainDown[queued.channel] = false;
            source.sustainTrackSlot[queued.channel] =
                std::numeric_limits<std::uint32_t>::max();
        }
        if (graph != nullptr && eventMonitor &&
            !appendPerformance(*graph, route, PerformanceEventKind::allNotesOff, 0,
                queued.sequence, queued.channel, 0, 0, 0.0F,
                queued.sourceSlot, 120U, queued.data2)) {
            panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
        }
        take_.recordMidi(queued, 0, timeline, pass, sampleRate);
        return;
    }
    if (kind == MidiInputKind::allNotesOff) {
        releaseSourceMidi(queued.sourceSlot, queued.channel, graph, eventMonitor, false, false,
                          queued.frame, blockStart, timelineStart, blockLoopPass,
                          loop, playing, sampleRate, 0);
        take_.recordMidi(queued, 0, timeline, pass, sampleRate);
        return;
    }
    if (kind == MidiInputKind::controlChange && queued.data1 == 121) {
        MidiChannelControls& state = trackControls_[route][queued.channel];
        bool liftTrackSustain = false;
        for (const MidiSourceClock& sourceClock : sourceClocks_) {
            liftTrackSustain = liftTrackSustain ||
                (sourceClock.sustainDown[queued.channel] &&
                 sourceClock.sustainTrackSlot[queued.channel] == route);
        }

        bool complete = true;
        if (graph != nullptr && eventMonitor) {
            const std::size_t needed = liftTrackSustain ? 2U : 1U;
            if (!hasPerformanceSpace(*graph, needed)) {
                droppedEvents_.fetch_add(needed, std::memory_order_relaxed);
                panicAllPending_.store(true, std::memory_order_release);
                complete = false;
            } else {
                complete = appendControlPerformance(*graph, route, queued.channel,
                    PerformanceEventKind::controlChange, 121, 0, queued.sourceSlot,
                    queued.sequence);
                if (complete && liftTrackSustain)
                    complete = appendPerformance(*graph, route,
                        PerformanceEventKind::sustain, 0, queued.sequence,
                        queued.channel, 0, 0, 0.0F, queued.sourceSlot);
                if (!complete)
                    panicAllPending_.store(true, std::memory_order_release);
            }
        }
        if (complete) {
            state = MidiChannelControls{};
            state.resetSequence = queued.sequence;
            if (graph != nullptr && eventMonitor)
                markControlTarget(state, monitorTarget_);
            else {
                state.mainDirty = true;
                state.monitorDirty = true;
            }
            for (auto& source : sourceControls_)
                if (source[queued.channel].trackSlot == route)
                    source[queued.channel] = {};
            for (MidiSourceClock& sourceClock : sourceClocks_) {
                if (!sourceClock.sustainDown[queued.channel] ||
                    sourceClock.sustainTrackSlot[queued.channel] != route) continue;
                sourceClock.sustainDown[queued.channel] = false;
                sourceClock.sustainTrackSlot[queued.channel] =
                    std::numeric_limits<std::uint32_t>::max();
            }
        }
        take_.recordMidi(queued, 0, timeline, pass, sampleRate);
        return;
    }
    if (kind == MidiInputKind::controlChange || kind == MidiInputKind::pitchBend) {
        if (graph != nullptr && eventMonitor) {
            MidiChannelControls& state = trackControls_[route][queued.channel];
            const bool isBend = kind == MidiInputKind::pitchBend;
            const std::uint16_t value = isBend
                ? static_cast<std::uint16_t>(queued.data1 |
                    (static_cast<std::uint16_t>(queued.data2) << 7U))
                : queued.data2;
            if (!hasPerformanceSpace(*graph, 1U)) {
                droppedEvents_.fetch_add(1U, std::memory_order_relaxed);
                panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
            } else {
                bool complete = appendControlPerformance(*graph, route,
                    queued.channel,
                    isBend ? PerformanceEventKind::pitchBend
                           : PerformanceEventKind::controlChange,
                    isBend ? 0 : queued.data1, value, queued.sourceSlot,
                    queued.sequence);
                if (complete) {
                    MidiSourceChannelControls& source =
                        sourceControls_[queued.sourceSlot][queued.channel];
                    if (source.trackSlot != route) {
                        source = {};
                        source.trackSlot = route;
                    }
                    if (isBend) {
                        state.pitchBend = value;
                        state.pitchBendSource =
                            static_cast<std::uint8_t>(queued.sourceSlot);
                        state.pitchBendTouched = true;
                        state.pitchBendSequence = queued.sequence;
                        state.replaySequence = queued.sequence;
                        source.pitchBend = value;
                        source.pitchBendSequence = queued.sequence;
                        source.pitchBendTouched = true;
                    } else {
                        state.ccValues[queued.data1] = queued.data2;
                        state.ccSources[queued.data1] =
                            static_cast<std::uint8_t>(queued.sourceSlot);
                        state.replaySequence = queued.sequence;
                        setControlTouched(state, queued.data1, true);
                        source.ccValues[queued.data1] = queued.data2;
                        source.ccSequences[queued.data1] = queued.sequence;
                        setSourceControlTouched(source, queued.data1, true);
                    }
                    markControlTarget(state, monitorTarget_);
                } else {
                    panicPending_[queued.sourceSlot].store(true, std::memory_order_release);
                }
            }
        }
        take_.recordMidi(queued, 0, timeline, pass, sampleRate);
    }
}

void MidiRuntime::applyPendingMidi(std::uint64_t currentFrame, std::size_t& cursor, Graph* graph,
                      bool monitor, std::uint64_t blockStart,
                      std::uint64_t timelineStart, std::uint64_t blockLoopPass,
                      std::optional<LoopRegion> loop, bool playing,
                      std::uint32_t sampleRate) noexcept {
    while (pendingEventStart_ + cursor < pendingEvents_.size() &&
           pendingEvents_[pendingEventStart_ + cursor].frame <= currentFrame) {
        dispatchMidiEvent(pendingEvents_[pendingEventStart_ + cursor], graph, monitor, blockStart,
                          timelineStart, blockLoopPass, loop, playing, sampleRate);
        ++cursor;
    }
}

[[nodiscard]] std::uint32_t MidiRuntime::findTrackSlot(std::string_view trackId,
                                               bool create) noexcept {
    try {
        std::string key(trackId);
        std::lock_guard lock(trackMutex_);
        if (const auto it = trackLookup_.find(key); it != trackLookup_.end())
            return it->second;
        const std::size_t count = trackCount_.load(std::memory_order_relaxed);
        if (!create || count >= kMidiTrackCapacity)
            return std::numeric_limits<std::uint32_t>::max();
        const std::uint32_t index = static_cast<std::uint32_t>(count);
        trackIds_[index] = key;
        trackLookup_.emplace(std::move(key), index);
        trackCount_.store(count + 1, std::memory_order_release);
        return index;
    } catch (...) {
        return std::numeric_limits<std::uint32_t>::max();
    }
}



[[nodiscard]] bool MidiRuntime::enqueueMidiInput(const MidiInputEvent& event, std::uint32_t routeSlot,
                                    std::uint64_t keyGeneration,
                                    bool keyboard, bool callbackOrigin) noexcept {
    const auto reject = [this]() noexcept {
        rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (event.sourceSlot >= kMidiSourceCapacity ||
        (!keyboard && event.sourceSlot == liveKeyboardSourceSlot) ||
        (keyboard && event.sourceSlot != liveKeyboardSourceSlot) ||
        event.sourceSampleRate == 0 || event.sourceFrame < event.cycleStartFrame ||
        event.sourceFrame - event.cycleStartFrame != event.frameOffset ||
        event.channel > 15 || event.data1 > 127 || event.data2 > 127)
        return reject();
    const bool bookkeepingOnly = event.kind == MidiInputKind::watermark ||
        event.kind == MidiInputKind::captureLoss ||
        event.kind == MidiInputKind::sourceTerminated;
    if (!bookkeepingOnly && !routeAllowed(routeSlot)) return reject();
    if (keyboard && take_.requestedForOtherTrack(routeSlot))
        return false;
    const std::uint64_t order =
        eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
    const bool controlReset = event.kind == MidiInputKind::controlChange &&
                              event.data1 == 121;
    const bool allSoundOff = event.kind == MidiInputKind::controlChange &&
                             event.data1 == 120;
    const bool critical = event.kind == MidiInputKind::noteOff ||
        event.kind == MidiInputKind::allNotesOff ||
        allSoundOff ||
        (event.kind == MidiInputKind::sustain && event.data2 < 64) ||
        controlReset || event.kind == MidiInputKind::watermark ||
        event.kind == MidiInputKind::captureLoss ||
        event.kind == MidiInputKind::sourceTerminated;
    bool ordinaryReserved = false;
    if (!critical) {
        std::size_t queued = ordinaryQueued_.load(std::memory_order_relaxed);
        while (queued < kQueueCapacity - kMidiCriticalCapacity) {
            if (ordinaryQueued_.compare_exchange_weak(
                    queued, queued + 1U, std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                ordinaryReserved = true;
                break;
            }
        }
        if (!ordinaryReserved) {
            if (!callbackOrigin) {
                droppedEvents_.fetch_add(1, std::memory_order_relaxed);
            MidiRuntime::storeLossFallback(event.sourceSlot, 1, true);
            }
            panicPending_[event.sourceSlot].store(true, std::memory_order_release);
            return false;
        }
    }
    const RawMidiEvent raw{event, order, routeSlot, keyGeneration, ordinaryReserved};
    if (!inputQueue_.push(raw)) {
        if (ordinaryReserved) ordinaryQueued_.fetch_sub(1, std::memory_order_release);
        const std::uint64_t reportedDrops =
            event.droppedEventCount == std::numeric_limits<std::uint64_t>::max()
                ? 1U : std::max<std::uint64_t>(event.droppedEventCount, 1U);
        if (event.kind == MidiInputKind::watermark) return false;
        const bool localLossOwner = !callbackOrigin ||
            event.kind == MidiInputKind::captureLoss;
        if (localLossOwner)
            droppedEvents_.fetch_add(reportedDrops, std::memory_order_relaxed);
        if (event.kind == MidiInputKind::captureLoss) {
            storeLossFallback(event.sourceSlot, reportedDrops,
                                  event.droppedEventCountExact);
            panicPending_[event.sourceSlot].store(true, std::memory_order_release);
        } else if (event.kind == MidiInputKind::sourceTerminated) {
            terminalReason_[event.sourceSlot].store(event.terminationReason,
                                                         std::memory_order_relaxed);
            terminalPending_[event.sourceSlot].store(true, std::memory_order_release);
            disconnectPending_[event.sourceSlot].store(true, std::memory_order_release);
        } else {
            if (localLossOwner)
                storeLossFallback(event.sourceSlot, reportedDrops, true);
            panicPending_[event.sourceSlot].store(true, std::memory_order_release);
        }
        return false;
    }
    if (event.kind != MidiInputKind::watermark &&
        event.kind != MidiInputKind::captureLoss &&
        event.kind != MidiInputKind::sourceTerminated)
        inputEvents_.fetch_add(1, std::memory_order_relaxed);
    return true;
}


[[nodiscard]] bool MidiRuntime::releaseKeyboardNotes() noexcept {
    keyboardGeneration_.fetch_add(1, std::memory_order_acq_rel);
    panicPending_[liveKeyboardSourceSlot].store(true, std::memory_order_release);
    return true;
}


[[nodiscard]] bool MidiRuntime::disconnectSource(std::uint32_t sourceSlot) noexcept {
    if (sourceSlot >= kMidiSourceCapacity) return false;
    disconnectPending_[sourceSlot].store(true, std::memory_order_release);
    panicPending_[sourceSlot].store(true, std::memory_order_release);
    return true;
}


[[nodiscard]] std::uint64_t MidiRuntime::mapSourceFrame(const MidiInputEvent& event,
                                            MidiSourceClock& clock,
                                            std::uint64_t blockStart,
                                            std::uint32_t outputRate) noexcept {
    if (!clock.initialized || clock.sourceClockId != event.sourceClockId ||
        clock.sourceSampleRate != event.sourceSampleRate ||
        clock.outputSampleRate != outputRate) {
        if (clock.initialized && clock.connected)
            panicPending_[event.sourceSlot].store(true, std::memory_order_release);
        clock.sourceAnchor = event.cycleStartFrame;
        clock.monotonicAnchor = blockStart;
        clock.sourceClockId = event.sourceClockId;
        clock.sourceSampleRate = event.sourceSampleRate;
        clock.outputSampleRate = outputRate;
        clock.watermarkFrame = blockStart;
        clock.lastSourceSequence = 0;
        clock.sustainDown.fill(false);
        clock.sustainTrackSlot.fill(std::numeric_limits<std::uint32_t>::max());
        clock.initialized = true;
        clock.terminalSeen = false;
        clock.terminationReason = MidiSourceTerminationReason::none;
    }
    clock.connected = !clock.terminalSeen;
    const bool afterAnchor = event.sourceFrame >= clock.sourceAnchor;
    const std::uint64_t delta = afterAnchor
        ? event.sourceFrame - clock.sourceAnchor
        : clock.sourceAnchor - event.sourceFrame;
    const std::uint64_t scaled = static_cast<std::uint64_t>(
        (static_cast<unsigned __int128>(delta) * outputRate) / event.sourceSampleRate);
    if (afterAnchor)
        return clock.monotonicAnchor > std::numeric_limits<std::uint64_t>::max() - scaled
            ? std::numeric_limits<std::uint64_t>::max()
            : clock.monotonicAnchor + scaled;
    return scaled > clock.monotonicAnchor ? 0 : clock.monotonicAnchor - scaled;
}


void MidiRuntime::storeLossFallback(std::uint32_t sourceSlot,
                                    std::uint64_t dropped, bool exact) noexcept {
    if (sourceSlot >= kMidiSourceCapacity) return;
    const std::uint64_t count = exact && dropped != midiInputDroppedEventCountUnknown
        ? std::max<std::uint64_t>(dropped, 1U) : 1U;
    droppedPending_[sourceSlot].fetch_add(count, std::memory_order_release);
    if (!exact || dropped == midiInputDroppedEventCountUnknown)
        droppedUnknown_[sourceSlot].store(true, std::memory_order_release);
}

void MidiRuntime::collectMidiInputs(std::uint64_t blockStart, std::uint32_t outputRate) noexcept {
    rawEvents_.clear();
    newPendingEvents_.clear();
    RawMidiEvent raw;
    while (inputQueue_.pop(raw)) {
        if (raw.ordinaryQueueItem)
            ordinaryQueued_.fetch_sub(1, std::memory_order_release);
        if (rawEvents_.size() < kMidiPendingCapacity) {
            rawEvents_.push_back(raw);
            continue;
        }
        const MidiInputEvent& lost = raw.event;
        const std::uint64_t lostCount = lost.kind == MidiInputKind::captureLoss &&
            lost.droppedEventCountExact &&
            lost.droppedEventCount != midiInputDroppedEventCountUnknown
                ? std::max<std::uint64_t>(lost.droppedEventCount, 1U) : 1U;
        droppedEvents_.fetch_add(lostCount, std::memory_order_relaxed);
        if (lost.kind == MidiInputKind::captureLoss) {
            storeLossFallback(lost.sourceSlot, lost.droppedEventCount,
                                   lost.droppedEventCountExact);
        } else if (lost.kind == MidiInputKind::sourceTerminated) {
            terminalReason_[lost.sourceSlot].store(lost.terminationReason,
                                                       std::memory_order_relaxed);
            terminalPending_[lost.sourceSlot].store(true, std::memory_order_release);
            disconnectPending_[lost.sourceSlot].store(true, std::memory_order_release);
        } else if (lost.kind == MidiInputKind::noteOff ||
                   lost.kind == MidiInputKind::allNotesOff ||
                   (lost.kind == MidiInputKind::controlChange && lost.data1 == 120) ||
                   (lost.kind == MidiInputKind::sustain && lost.data2 < 64)) {
            panicPending_[lost.sourceSlot].store(true, std::memory_order_release);
        } else if (lost.kind != MidiInputKind::watermark) {
            storeLossFallback(lost.sourceSlot, 1, true);
        }
    }
    std::sort(rawEvents_.begin(), rawEvents_.end(), [](const RawMidiEvent& a,
                                                             const RawMidiEvent& b) {
        if (a.event.sourceSlot != b.event.sourceSlot)
            return a.event.sourceSlot < b.event.sourceSlot;
        const bool aSequenced = a.event.sourceSequence != 0;
        const bool bSequenced = b.event.sourceSequence != 0;
        // Keep sequenced events in their source order; unsequenced events form
        // an ordered tail so mixed sequences still have a strict weak ordering.
        if (aSequenced != bSequenced) return aSequenced;
        if (aSequenced && a.event.sourceSequence != b.event.sourceSequence)
            return a.event.sourceSequence < b.event.sourceSequence;
        return a.order < b.order;
    });
    bool sourceSequenceArrivalInversion = false;
    std::uint32_t sequencedSourceSlot = std::numeric_limits<std::uint32_t>::max();
    std::uint64_t previousSequencedArrivalOrder = 0;
    // Raw events are source/sequence sorted; a falling enqueue order is the
    // uncommon case that needs same-frame slot correction.
    for (const RawMidiEvent& rawEvent : rawEvents_) {
        const MidiInputEvent& input = rawEvent.event;
        const bool keyboard = input.sourceSlot == liveKeyboardSourceSlot;
        if (keyboard && rawEvent.keyboardGeneration !=
            keyboardGeneration_.load(std::memory_order_acquire)) continue;
        if (input.sourceSequence != 0) {
            if (input.sourceSlot == sequencedSourceSlot &&
                rawEvent.order < previousSequencedArrivalOrder)
                sourceSequenceArrivalInversion = true;
            sequencedSourceSlot = input.sourceSlot;
            previousSequencedArrivalOrder = rawEvent.order;
        }
        MidiSourceClock& clock = sourceClocks_[input.sourceSlot];
        const std::uint64_t frame = keyboard ? input.sourceFrame
            : mapSourceFrame(input, clock, blockStart, outputRate);
        if (!keyboard && clock.terminalSeen &&
            input.kind != MidiInputKind::watermark) {
            rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!keyboard && input.sourceSequence != 0) {
            if (clock.lastSourceSequence != 0 &&
                input.sourceSequence <= clock.lastSourceSequence) {
                rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
                if (input.kind == MidiInputKind::noteOff ||
                    input.kind == MidiInputKind::allNotesOff ||
                    (input.kind == MidiInputKind::controlChange &&
                     input.data1 == 120) ||
                    (input.kind == MidiInputKind::sustain && input.data2 < 64))
                    panicPending_[input.sourceSlot].store(true, std::memory_order_release);
                continue;
            }
            clock.lastSourceSequence = input.sourceSequence;
        }
        if (input.kind == MidiInputKind::watermark) {
            if (!keyboard) clock.watermarkFrame = std::max(clock.watermarkFrame, frame);
            continue;
        }
        if (input.kind == MidiInputKind::sourceTerminated) {
            clock.watermarkFrame = std::max(clock.watermarkFrame, frame);
            clock.connected = false;
            clock.terminalSeen = true;
            clock.terminationReason = input.terminationReason;
        }
        const std::uint64_t inputLossCount =
            input.kind == MidiInputKind::captureLoss
                ? (input.droppedEventCountExact &&
                   input.droppedEventCount != midiInputDroppedEventCountUnknown
                    ? std::max<std::uint64_t>(input.droppedEventCount, 1U) : 1U)
                : 0U;
        if (inputLossCount != 0)
            droppedEvents_.fetch_add(inputLossCount, std::memory_order_relaxed);
        if (pendingEvents_.size() - pendingEventStart_ + newPendingEvents_.size() >=
            kMidiPendingCapacity) {
            if (input.kind == MidiInputKind::captureLoss) {
                storeLossFallback(input.sourceSlot, input.droppedEventCount,
                                      input.droppedEventCountExact);
            } else if (input.kind == MidiInputKind::sourceTerminated) {
                terminalReason_[input.sourceSlot].store(input.terminationReason,
                                                           std::memory_order_relaxed);
                terminalPending_[input.sourceSlot].store(true, std::memory_order_release);
                disconnectPending_[input.sourceSlot].store(true, std::memory_order_release);
            } else if (input.kind == MidiInputKind::noteOff ||
                       input.kind == MidiInputKind::allNotesOff ||
                       (input.kind == MidiInputKind::controlChange &&
                        input.data1 == 120) ||
                       (input.kind == MidiInputKind::sustain && input.data2 < 64)) {
                panicPending_[input.sourceSlot].store(true, std::memory_order_release);
            } else if (input.kind != MidiInputKind::watermark) {
                storeLossFallback(input.sourceSlot, 1, true);
            }
            continue;
        }
        QueuedMidiEvent queued;
        queued.frame = frame;
        queued.sequence = rawEvent.order;
        queued.sourceSequence = input.sourceSequence;
        queued.sourceSlot = input.sourceSlot;
        queued.kind = input.kind;
        queued.channel = input.channel;
        queued.data1 = input.data1;
        queued.data2 = input.data2;
        queued.routeSlot = rawEvent.routeSlot;
        queued.keyboardGeneration = rawEvent.keyboardGeneration;
        queued.droppedEvents = input.droppedEventCount;
        queued.lossStartFrame = input.lossStartFrame;
        queued.lossEndFrame = input.lossEndFrame;
        queued.lossFirstSequence = input.lossFirstSequence;
        queued.lossLastSequence = input.lossLastSequence;
        queued.lossReason = input.lossReason;
        queued.terminationReason = input.terminationReason;
        queued.droppedEventsExact = input.droppedEventCountExact;
        newPendingEvents_.push_back(queued);
    }
    for (std::uint32_t source = 0; source < kMidiSourceCapacity; ++source) {
        const std::uint64_t dropped =
            droppedPending_[source].exchange(0, std::memory_order_acq_rel);
        if (dropped == 0) continue;
        if (pendingEvents_.size() - pendingEventStart_ + newPendingEvents_.size() >=
            kMidiPendingCapacity) {
            droppedPending_[source].fetch_add(dropped, std::memory_order_release);
            continue;
        }
        QueuedMidiEvent fallback;
        fallback.frame = blockStart;
        fallback.sequence =
            eventSequence_.fetch_add(1, std::memory_order_relaxed) + 1U;
        fallback.sourceSlot = source;
        fallback.kind = MidiInputKind::captureLoss;
        fallback.droppedEvents = dropped;
        fallback.droppedEventsExact =
            !droppedUnknown_[source].exchange(false, std::memory_order_acq_rel);
        if (!fallback.droppedEventsExact)
            fallback.droppedEvents = midiInputDroppedEventCountUnknown;
        fallback.lossReason = MidiCaptureLossReason::downstreamRejected;
        newPendingEvents_.push_back(fallback);
    }
    if (newPendingEvents_.empty()) return;
    if (sourceSequenceArrivalInversion)
        reorderSameFrameSourceSequenceSlots(newPendingEvents_, pendingMerge_);
    const auto eventLess = [](const QueuedMidiEvent& a,
                              const QueuedMidiEvent& b) noexcept {
        if (a.frame != b.frame) return a.frame < b.frame;
        return a.sequence < b.sequence;
    };
    std::sort(newPendingEvents_.begin(), newPendingEvents_.end(), eventLess);
    pendingMerge_.clear();
    std::merge(pendingEvents_.begin() +
                   static_cast<std::ptrdiff_t>(pendingEventStart_),
               pendingEvents_.end(), newPendingEvents_.begin(),
               newPendingEvents_.end(), std::back_inserter(pendingMerge_),
        eventLess);
    pendingEvents_.swap(pendingMerge_);
    pendingMerge_.clear();
    newPendingEvents_.clear();
    pendingEventStart_ = 0;
}



[[nodiscard]] bool MidiTakeCaptureOwner::begin(std::uint64_t takeId,
                                               std::uint32_t route,
                                               bool routeAllowed) noexcept {
    if (takeId == 0 || route == std::numeric_limits<std::uint32_t>::max() ||
        !routeAllowed || events_.available() < kTakeCaptureReserved)
        return false;
    std::uint64_t expected = 0;
    if (!requestedId_.compare_exchange_strong(expected, takeId,
            std::memory_order_acq_rel, std::memory_order_acquire)) return false;
    requestedTrackSlot_.store(route, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    if (commands_.push({TakeCommandKind::begin, takeId})) return true;
    requestedTrackSlot_.store(std::numeric_limits<std::uint32_t>::max(),
                              std::memory_order_release);
    requestedId_.store(0, std::memory_order_release);
    return false;
}

[[nodiscard]] bool MidiTakeCaptureOwner::end(std::uint64_t takeId) noexcept {
    if (takeId == 0 || requestedId_.load(std::memory_order_acquire) != takeId) return false;
    bool expected = false;
    if (!stopRequested_.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel, std::memory_order_acquire)) return false;
    if (commands_.push({TakeCommandKind::end, takeId})) return true;
    stopRequested_.store(false, std::memory_order_release);
    return false;
}

void MidiTakeCaptureOwner::requestStop(std::uint64_t frame) noexcept {
    if (activeId_ == 0) return;
    stopPending_ = true;
    stopFrame_ = frame;
}


[[nodiscard]] bool MidiTakeCaptureOwner::poll(LiveTakeCaptureEvent& event) noexcept {
    return events_.pop(event);
}


void MidiTakeCaptureOwner::accumulatePendingLoss(const LiveTakeCaptureEvent& loss) noexcept {
    const std::uint64_t count = loss.droppedEventsExact &&
        loss.droppedEvents != midiInputDroppedEventCountUnknown
            ? std::max<std::uint64_t>(loss.droppedEvents, 1U) : 1U;
    if (pendingDropped_ == 0) {
        pendingLossStartFrame_ = loss.lossStartFrame;
        pendingLossEndFrame_ = loss.lossEndFrame;
        pendingLossFirstSequence_ = loss.lossFirstSequence;
        pendingLossLastSequence_ = loss.lossLastSequence;
        pendingLossReason_ = loss.lossReason;
        pendingLossExact_ = loss.droppedEventsExact;
    } else {
        if (loss.lossStartFrame != 0 &&
            (pendingLossStartFrame_ == 0 ||
             loss.lossStartFrame < pendingLossStartFrame_))
            pendingLossStartFrame_ = loss.lossStartFrame;
        pendingLossEndFrame_ = std::max(pendingLossEndFrame_, loss.lossEndFrame);
        if (loss.lossFirstSequence != 0 &&
            (pendingLossFirstSequence_ == 0 ||
             loss.lossFirstSequence < pendingLossFirstSequence_))
            pendingLossFirstSequence_ = loss.lossFirstSequence;
        pendingLossLastSequence_ = std::max(
            pendingLossLastSequence_, loss.lossLastSequence);
        if (pendingLossReason_ != loss.lossReason)
            pendingLossReason_ = MidiCaptureLossReason::none;
        pendingLossExact_ = pendingLossExact_ && loss.droppedEventsExact;
    }
    pendingDropped_ += count;
    overflowPending_.fetch_add(count, std::memory_order_release);
    overflowTakeId_.store(loss.takeId, std::memory_order_release);
}

void MidiTakeCaptureOwner::noteCaptureDrop(std::uint64_t takeId,
                                      std::uint64_t dropped,
                                      bool exact) noexcept {
    if (takeId == 0) return;
    const std::uint64_t count = exact && dropped != midiInputDroppedEventCountUnknown
        ? std::max<std::uint64_t>(dropped, 1U) : 1U;
    droppedEvents_.fetch_add(count, std::memory_order_relaxed);
    overflowPending_.fetch_add(count, std::memory_order_release);
    overflowTakeId_.store(takeId, std::memory_order_release);
    pendingDropped_ += count;
    partial_ = true;
    droppedForCurrent_ += count;
    droppedExact_ = droppedExact_ && exact &&
        dropped != midiInputDroppedEventCountUnknown;
    pendingLossReason_ = MidiCaptureLossReason::downstreamRejected;
    pendingLossExact_ = droppedExact_;
}

[[nodiscard]] bool MidiTakeCaptureOwner::push(const LiveTakeCaptureEvent& event) noexcept {
    const std::size_t available = events_.available();
    if (event.captureKind == LiveTakeCaptureKind::midi &&
        available <= kTakeCaptureReserved + 2U) {
        noteCaptureDrop(event.takeId);
        return false;
    }
    if ((event.captureKind == LiveTakeCaptureKind::overflow ||
         event.captureKind == LiveTakeCaptureKind::sourceTerminal) && available <= 2U)
        return false;
    if (event.captureKind == LiveTakeCaptureKind::stopBoundary && available == 0)
        return false;
    if (!events_.push(event)) {
        if (event.captureKind == LiveTakeCaptureKind::midi) noteCaptureDrop(event.takeId);
        return false;
    }
    if (event.captureKind == LiveTakeCaptureKind::midi)
        capturedEvents_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

[[nodiscard]] bool MidiTakeCaptureOwner::flushOverflow(std::uint64_t frame,
                                         std::uint64_t timelineFrame,
                                     std::uint64_t eventLoopPass,
                                     std::uint32_t sampleRate,
                                         std::size_t minimumAvailable) noexcept {
    const std::uint64_t dropped = overflowPending_.load(std::memory_order_acquire);
    if (dropped == 0) return true;
    if (events_.available() < minimumAvailable) return false;
    overflowPending_.fetch_sub(dropped, std::memory_order_acq_rel);
    LiveTakeCaptureEvent event;
    event.captureKind = LiveTakeCaptureKind::overflow;
    event.takeId = activeId_ != 0 ? activeId_ :
        overflowTakeId_.load(std::memory_order_acquire);
    event.monotonicFrame = frame;
    event.timelineFrame = timelineFrame;
    event.loopPass = eventLoopPass;
    event.sampleRate = sampleRate;
    event.droppedEvents = pendingDropped_ != 0 ? pendingDropped_ : dropped;
    event.lossStartFrame = pendingLossStartFrame_;
    event.lossEndFrame = pendingLossEndFrame_;
    event.lossFirstSequence = pendingLossFirstSequence_;
    event.lossLastSequence = pendingLossLastSequence_;
    event.lossReason = pendingLossReason_;
    event.droppedEventsExact = pendingLossExact_;
    event.partial = true;
    event.sequence = ++captureSequence_;
    if (!events_.push(event)) {
        overflowPending_.fetch_add(dropped, std::memory_order_release);
        return false;
    }
    pendingDropped_ = 0;
    pendingLossStartFrame_ = 0;
    pendingLossEndFrame_ = 0;
    pendingLossFirstSequence_ = 0;
    pendingLossLastSequence_ = 0;
    pendingLossReason_ = MidiCaptureLossReason::none;
    pendingLossExact_ = true;
    return true;
}

void MidiTakeCaptureOwner::recordOverflow(const QueuedMidiEvent& queued, std::uint64_t timelineFrame,
                        std::uint64_t eventLoopPass, std::uint32_t sampleRate) noexcept {
    if (activeId_ == 0 || queued.frame < startFrame_ ||
        (stopPending_ && queued.frame >= stopFrame_)) return;
    const std::uint64_t count = queued.droppedEventsExact &&
        queued.droppedEvents != midiInputDroppedEventCountUnknown
            ? std::max<std::uint64_t>(queued.droppedEvents, 1U) : 1U;
    droppedEvents_.fetch_add(count, std::memory_order_relaxed);
    droppedForCurrent_ += count;
    partial_ = true;
    droppedExact_ = droppedExact_ && queued.droppedEventsExact &&
        queued.droppedEvents != midiInputDroppedEventCountUnknown;
    LiveTakeCaptureEvent event;
    event.captureKind = LiveTakeCaptureKind::overflow;
    event.takeId = activeId_;
    event.monotonicFrame = queued.frame;
    event.timelineFrame = timelineFrame;
    event.loopPass = eventLoopPass;
    event.sequence = ++captureSequence_;
    event.droppedEvents = queued.droppedEvents;
    event.lossStartFrame = queued.lossStartFrame;
    event.lossEndFrame = queued.lossEndFrame;
    event.lossFirstSequence = queued.lossFirstSequence;
    event.lossLastSequence = queued.lossLastSequence;
    event.sourceSlot = queued.sourceSlot;
    event.sampleRate = sampleRate;
    event.lossReason = queued.lossReason;
    event.droppedEventsExact = queued.droppedEventsExact;
    event.partial = true;
    if (push(event)) return;
    accumulatePendingLoss(event);
}

void MidiTakeCaptureOwner::recordSourceTerminal(std::uint32_t sourceSlot, MidiSourceTerminationReason reason,
                          std::uint64_t frame, std::uint64_t timelineFrame,
                          std::uint64_t eventLoopPass, std::uint32_t sampleRate) noexcept {
    if (activeId_ == 0 || frame < startFrame_ ||
        (stopPending_ && frame >= stopFrame_)) return;
    sourceTerminal_ = true;
    terminationReason_ = reason;
    LiveTakeCaptureEvent event;
    event.captureKind = LiveTakeCaptureKind::sourceTerminal;
    event.takeId = activeId_;
    event.monotonicFrame = frame;
    event.timelineFrame = timelineFrame;
    event.loopPass = eventLoopPass;
    event.sequence = ++captureSequence_;
    event.sourceSlot = sourceSlot;
    event.sampleRate = sampleRate;
    event.terminationReason = reason;
    event.sourceTerminal = true;
    (void)push(event);
}

void MidiTakeCaptureOwner::recordMidi(const QueuedMidiEvent& event, std::uint64_t token,
                       std::uint64_t timelineFrame, std::uint64_t eventLoopPass,
                       std::uint32_t sampleRate) noexcept {
    if (activeId_ == 0 || event.frame < startFrame_ ||
        (stopPending_ && event.frame >= stopFrame_)) return;
    LiveTakeCaptureEvent capture;
    capture.captureKind = LiveTakeCaptureKind::midi;
    // CC120 is dispatched as allNotesOff so the live path can stop voices
    // immediately. Preserve its controller identity in the take so playback
    // can stop one-shots as well as fold held notes.
    capture.midiKind = event.kind == MidiInputKind::allNotesOff && event.data1 == 120U
        ? MidiInputKind::controlChange : event.kind;
    capture.takeId = activeId_;
    capture.monotonicFrame = event.frame;
    capture.timelineFrame = timelineFrame;
    capture.loopPass = eventLoopPass;
    capture.token = token;
    capture.sequence = ++captureSequence_;
    capture.sourceSlot = event.sourceSlot;
    capture.sampleRate = sampleRate;
    capture.channel = event.channel;
    capture.pitch = event.data1;
    capture.velocity = event.data2;
    if (capture.midiKind == MidiInputKind::controlChange) {
        capture.controller = event.data1;
        capture.value = event.data2;
    } else if (event.kind == MidiInputKind::pitchBend) {
        capture.controller = 0;
        capture.value = static_cast<std::uint16_t>(event.data1 |
            (static_cast<std::uint16_t>(event.data2) << 7U));
    }
    (void)push(capture);
}



bool MidiTakeCaptureOwner::readyForFinish(
    const std::array<MidiSourceClock, kMidiSourceCapacity>& sources) const noexcept {
    if (activeId_ == 0 || !stopPending_) return false;
    for (const MidiSourceClock& clock : sources)
        if (clock.connected && clock.watermarkFrame < stopFrame_) return false;
    return true;
}

bool MidiTakeCaptureOwner::popCommand(TakeCommand& command) noexcept {
    return commands_.pop(command);
}

bool MidiTakeCaptureOwner::beginCommandNeedsTimeline(
    const TakeCommand& command) const noexcept {
    return command.kind == TakeCommandKind::begin && activeId_ == 0;
}

void MidiTakeCaptureOwner::processCommand(const TakeCommand& command,
                                          std::uint64_t blockStart,
                                          std::uint64_t timeline,
                                          std::uint64_t pass,
                                          std::uint32_t sampleRate) noexcept {
    if (command.kind == TakeCommandKind::begin) {
        if (activeId_ != 0) {
            droppedEvents_.fetch_add(1, std::memory_order_relaxed);
            overflowPending_.fetch_add(1, std::memory_order_release);
            return;
        }
        activeId_ = command.takeId;
        trackSlot_ = requestedTrackSlot_.load(std::memory_order_acquire);
        startFrame_ = blockStart;
        pendingDropped_ = 0;
        pendingLossStartFrame_ = 0;
        pendingLossEndFrame_ = 0;
        pendingLossFirstSequence_ = 0;
        pendingLossLastSequence_ = 0;
        pendingLossReason_ = MidiCaptureLossReason::none;
        pendingLossExact_ = true;
        overflowPending_.store(0, std::memory_order_release);
        droppedForCurrent_ = 0;
        partial_ = false;
        sourceTerminal_ = false;
        droppedExact_ = true;
        terminationReason_ = MidiSourceTerminationReason::none;
        stopPending_ = false;
        captureActive_.store(true, std::memory_order_release);
        overflowTakeId_.store(activeId_, std::memory_order_release);
        LiveTakeCaptureEvent marker;
        marker.captureKind = LiveTakeCaptureKind::startBoundary;
        marker.takeId = activeId_;
        marker.monotonicFrame = blockStart;
        marker.timelineFrame = timeline;
        marker.loopPass = pass;
        marker.sequence = ++captureSequence_;
        marker.sampleRate = sampleRate;
        if (!events_.push(marker)) {
            captureActive_.store(false, std::memory_order_release);
            activeId_ = 0;
            requestedId_.store(0, std::memory_order_release);
            requestedTrackSlot_.store(std::numeric_limits<std::uint32_t>::max(),
                                      std::memory_order_release);
            droppedEvents_.fetch_add(1, std::memory_order_relaxed);
            overflowPending_.fetch_add(1, std::memory_order_release);
        }
    } else if (activeId_ == command.takeId) {
        stopPending_ = true;
        stopFrame_ = blockStart;
    }
}

void MidiTakeCaptureOwner::finishIfReady(std::uint64_t timeline,
                                         std::uint64_t pass,
                                         std::uint32_t sampleRate) noexcept {
    if (activeId_ == 0 || !stopPending_) return;
    if (!flushOverflow(stopFrame_, timeline, pass, sampleRate) ||
        overflowPending_.load(std::memory_order_acquire) != 0 ||
        events_.available() == 0) return;
    LiveTakeCaptureEvent marker;
    marker.captureKind = LiveTakeCaptureKind::stopBoundary;
    marker.takeId = activeId_;
    marker.monotonicFrame = stopFrame_;
    marker.timelineFrame = timeline;
    marker.loopPass = pass;
    marker.sequence = ++captureSequence_;
    marker.sampleRate = sampleRate;
    marker.droppedEvents = droppedForCurrent_;
    marker.droppedEventsExact = droppedExact_;
    marker.partial = partial_;
    marker.sourceTerminal = sourceTerminal_;
    marker.terminationReason = terminationReason_;
    if (!events_.push(marker)) return;
    activeId_ = 0;
    trackSlot_ = std::numeric_limits<std::uint32_t>::max();
    stopPending_ = false;
    pendingDropped_ = 0;
    droppedForCurrent_ = 0;
    partial_ = false;
    sourceTerminal_ = false;
    droppedExact_ = true;
    terminationReason_ = MidiSourceTerminationReason::none;
    captureActive_.store(false, std::memory_order_release);
    requestedId_.store(0, std::memory_order_release);
    requestedTrackSlot_.store(std::numeric_limits<std::uint32_t>::max(),
                                 std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
}


bool MidiTakeCaptureOwner::beginInterruptedTake(
    std::uint64_t takeId, const MidiBlockContext& context) noexcept {
    if (takeId == 0) return false;
    bool pendingBegin = false;
    bool pendingEnd = false;
    TakeCommand command;
    while (commands_.pop(command)) {
        if (command.takeId != takeId) continue;
        pendingBegin = pendingBegin || command.kind == TakeCommandKind::begin;
        pendingEnd = pendingEnd || command.kind == TakeCommandKind::end;
    }
    const std::uint64_t requested = requestedId_.load(std::memory_order_acquire);
    if (requested != takeId && activeId_ != takeId && !pendingBegin) return false;
    if (activeId_ != 0 && activeId_ != takeId) return false;

    const bool wasActive = activeId_ == takeId;
    if (wasActive) return true;
    if (!pendingBegin && !pendingEnd && requested != takeId) return false;
    if (events_.available() < 2U) return false;
    activeId_ = takeId;
    trackSlot_ = requestedTrackSlot_.load(std::memory_order_acquire);
    startFrame_ = context.blockStart;
    pendingDropped_ = 0;
    pendingLossStartFrame_ = 0;
    pendingLossEndFrame_ = 0;
    pendingLossFirstSequence_ = 0;
    pendingLossLastSequence_ = 0;
    pendingLossReason_ = MidiCaptureLossReason::none;
    pendingLossExact_ = true;
    overflowPending_.store(0, std::memory_order_release);
    droppedForCurrent_ = 0;
    partial_ = false;
    sourceTerminal_ = false;
    droppedExact_ = true;
    terminationReason_ = MidiSourceTerminationReason::none;
    LiveTakeCaptureEvent start;
    start.captureKind = LiveTakeCaptureKind::startBoundary;
    start.takeId = takeId;
    start.monotonicFrame = context.blockStart;
    start.timelineFrame = context.timelineStart;
    start.loopPass = context.loopPass;
    start.sampleRate = context.sampleRate;
    start.sequence = ++captureSequence_;
    if (!events_.push(start)) {
        activeId_ = 0;
        trackSlot_ = std::numeric_limits<std::uint32_t>::max();
        return false;
    }
    captureActive_.store(true, std::memory_order_release);
    return true;
}


bool MidiTakeCaptureOwner::finishInterruptedTake(
    std::uint64_t takeId, const MidiBlockContext& context,
    std::uint64_t boundaryTimeline, std::uint64_t boundaryPass) noexcept {
    if (!flushOverflow(context.blockStart, boundaryTimeline, boundaryPass,
                           context.sampleRate, 2U)) return false;
    if (events_.available() == 0) return false;
    LiveTakeCaptureEvent terminal;
    terminal.captureKind = LiveTakeCaptureKind::stopBoundary;
    terminal.takeId = takeId;
    terminal.monotonicFrame = context.blockStart;
    terminal.timelineFrame = boundaryTimeline;
    terminal.loopPass = boundaryPass;
    terminal.sampleRate = context.sampleRate;
    terminal.sequence = ++captureSequence_;
    terminal.droppedEvents = droppedForCurrent_;
    terminal.droppedEventsExact = droppedExact_;
    terminal.interrupted = true;
    terminal.partial = true;
    terminal.sourceTerminal = sourceTerminal_;
    terminal.terminationReason = terminationReason_;
    terminal.lossReason = pendingLossReason_;
    terminal.lossStartFrame = pendingLossStartFrame_;
    terminal.lossEndFrame = pendingLossEndFrame_;
    terminal.lossFirstSequence = pendingLossFirstSequence_;
    terminal.lossLastSequence = pendingLossLastSequence_;
    if (!events_.push(terminal)) return false;

    activeId_ = 0;
    trackSlot_ = std::numeric_limits<std::uint32_t>::max();
    stopFrame_ = context.blockStart;
    stopPending_ = false;
    pendingDropped_ = 0;
    pendingLossStartFrame_ = 0;
    pendingLossEndFrame_ = 0;
    pendingLossFirstSequence_ = 0;
    pendingLossLastSequence_ = 0;
    pendingLossReason_ = MidiCaptureLossReason::none;
    pendingLossExact_ = true;
    droppedForCurrent_ = 0;
    partial_ = false;
    sourceTerminal_ = false;
    droppedExact_ = true;
    terminationReason_ = MidiSourceTerminationReason::none;
    captureActive_.store(false, std::memory_order_release);
    requestedId_.store(0, std::memory_order_release);
    requestedTrackSlot_.store(std::numeric_limits<std::uint32_t>::max(),
                                  std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    return true;
}



std::uint64_t MidiTakeCaptureOwner::activeId() const noexcept { return activeId_; }
std::uint64_t MidiTakeCaptureOwner::stopFrame() const noexcept { return stopFrame_; }
std::uint64_t MidiTakeCaptureOwner::capturedEventCount() const noexcept {
    return capturedEvents_.load(std::memory_order_relaxed);
}
std::uint64_t MidiTakeCaptureOwner::droppedEventCount() const noexcept {
    return droppedEvents_.load(std::memory_order_relaxed);
}
bool MidiTakeCaptureOwner::captureActive() const noexcept {
    return captureActive_.load(std::memory_order_acquire);
}
bool MidiTakeCaptureOwner::requested() const noexcept {
    return requestedId_.load(std::memory_order_acquire) != 0;
}
bool MidiTakeCaptureOwner::requestedForOtherTrack(std::uint32_t trackSlot) const noexcept {
    return requestedId_.load(std::memory_order_acquire) != 0 &&
        trackSlot != requestedTrackSlot_.load(std::memory_order_acquire);
}
std::uint32_t MidiTakeCaptureOwner::requestedTrackSlot() const noexcept {
    return requestedTrackSlot_.load(std::memory_order_acquire);
}

MidiRuntime::MidiRuntime() {
    pendingEvents_.reserve(kMidiPendingCapacity);
    newPendingEvents_.reserve(kMidiPendingCapacity);
    pendingMerge_.reserve(kMidiPendingCapacity);
    rawEvents_.reserve(kMidiPendingCapacity);
    noteQueues_ = std::make_unique<MidiNotePairQueue[]>(kMidiKeyQueueCapacity);
    for (auto& allowed : routeAllowed_)
        allowed.store(true, std::memory_order_relaxed);
}

std::uint32_t MidiRuntime::activeTrackSlot() const noexcept {
    return activeTrackSlot_.load(std::memory_order_acquire);
}

std::size_t MidiRuntime::trackCount() const noexcept {
    return trackCount_.load(std::memory_order_acquire);
}

bool MidiRuntime::monitorTarget() const noexcept {
    return monitorTarget_;
}

bool MidiRuntime::routeAllowed(std::uint32_t trackSlot) const noexcept {
    return trackSlot < trackCount_.load(std::memory_order_acquire) &&
        trackSlot < routeAllowed_.size() &&
        routeAllowed_[trackSlot].load(std::memory_order_acquire);
}

bool MidiRuntime::beginTake(std::uint64_t takeId) noexcept {
    const std::uint32_t route = activeTrackSlot_.load(std::memory_order_acquire);
    const bool allowed = route < routeAllowed_.size() &&
        routeAllowed_[route].load(std::memory_order_acquire);
    return take_.begin(takeId, route, allowed);
}

bool MidiRuntime::endTake(std::uint64_t takeId) noexcept {
    return take_.end(takeId);
}

void MidiRuntime::requestTakeStop(std::uint64_t frame) noexcept {
    take_.requestStop(frame);
}

bool MidiRuntime::pollTakeCapture(LiveTakeCaptureEvent& event) noexcept {
    return take_.poll(event);
}

bool MidiRuntime::beginInterruptedTake(std::uint64_t takeId,
                                       const MidiBlockContext& context) noexcept {
    if (takeId == 0) return false;
    return take_.beginInterruptedTake(takeId, context);
}

bool MidiRuntime::finishInterruptedTake(std::uint64_t takeId,
                                        const MidiBlockContext& context) noexcept {
    const auto [timeline, pass] = transportAtFrame(
        context.blockStart, context.timelineStart, context.loopPass,
        context.loop, context.playing, context.blockStart);
    return take_.finishInterruptedTake(takeId, context, timeline, pass);
}

bool MidiRuntime::takeRequested() const noexcept {
    return take_.requested();
}

bool MidiRuntime::takeRequestedForOtherTrack(std::uint32_t trackSlot) const noexcept {
    return take_.requestedForOtherTrack(trackSlot);
}

std::uint64_t MidiRuntime::keyboardGeneration() const noexcept {
    return keyboardGeneration_.load(std::memory_order_acquire);
}

std::uint64_t MidiRuntime::nextKeyboardSequence() noexcept {
    return keyboardSequence_.fetch_add(1, std::memory_order_relaxed);
}

void MidiRuntime::setActiveTrackSlot(std::uint32_t trackSlot) noexcept {
    const std::uint32_t previous = activeTrackSlot_.exchange(
        trackSlot, std::memory_order_acq_rel);
    if (previous != trackSlot)
        routeChangePending_.store(true, std::memory_order_release);
}

void MidiRuntime::updateRouteAllowed(const Graph& graph) noexcept {
    for (std::size_t slot = 0; slot < routeAllowed_.size(); ++slot) {
        const bool allowed = slot < graph.liveMidiInputAllowed.size() &&
            graph.liveMidiInputAllowed[slot];
        routeAllowed_[slot].store(allowed, std::memory_order_release);
    }
}

void MidiRuntime::setMonitorEnabled(bool enabled) noexcept {
    const bool previous = monitorEnabled_.exchange(enabled, std::memory_order_acq_rel);
    if (previous && !enabled)
        panicAllPending_.store(true, std::memory_order_release);
}

bool MidiRuntime::monitorEnabled() const noexcept {
    return monitorEnabled_.load(std::memory_order_acquire);
}

void MidiRuntime::noteMonitorBlock() noexcept {
    monitorBlocks_.fetch_add(1, std::memory_order_relaxed);
}

void MidiRuntime::noteRejectedInput() noexcept {
    rejectedEvents_.fetch_add(1, std::memory_order_relaxed);
}

void MidiRuntime::noteDroppedPerformanceEvents(std::size_t count) noexcept {
    if (count == 0) return;
    droppedEvents_.fetch_add(static_cast<std::uint64_t>(count),
                             std::memory_order_relaxed);
    take_.noteCaptureDrop(take_.activeId(),
                          static_cast<std::uint64_t>(count), true);
}

bool MidiRuntime::consumePerformanceDropPending() noexcept {
    return std::exchange(performanceDropPending_, false);
}

void MidiRuntime::noteAppliedEvents(std::size_t count, std::uint64_t frame) noexcept {
    if (count == 0) return;
    appliedEvents_.fetch_add(count, std::memory_order_relaxed);
    lastAppliedFrame_.store(frame, std::memory_order_relaxed);
}

void MidiRuntime::setMonitorTarget(bool playing) noexcept {
    monitorTarget_ = !playing;
}

void MidiRuntime::prepareBlock(const MidiBlockContext& context,
                               bool transportStopped) noexcept {
    setMonitorTarget(context.playing);
    TakeCommand command;
    while (take_.popCommand(command)) {
        std::uint64_t timeline = context.timelineStart;
        std::uint64_t pass = context.loopPass;
        if (take_.beginCommandNeedsTimeline(command)) {
            const auto mapped = transportAtFrame(
                context.blockStart, context.timelineStart, context.loopPass,
                context.loop, context.playing, context.blockStart);
            timeline = mapped.first;
            pass = mapped.second;
        }
        take_.processCommand(command, context.blockStart, timeline, pass,
                             context.sampleRate);
    }
    if (transportStopped) take_.requestStop(context.blockStart);
    for (std::uint32_t source = 0; source < kMidiSourceCapacity; ++source) {
        if (!disconnectPending_[source].load(std::memory_order_acquire)) continue;
        sourceClocks_[source].initialized = false;
        sourceClocks_[source].connected = false;
        sourceClocks_[source].lastSourceSequence = 0;
    }
    collectMidiInputs(context.blockStart, context.sampleRate);
}

void MidiRuntime::processSourceTransitions(const MidiBlockContext& context) noexcept {
    const bool routeChanged = routeChangePending_.exchange(false, std::memory_order_acq_rel);
    const bool panicRequested = panicAllPending_.exchange(false, std::memory_order_acq_rel);
    const std::uint32_t route = activeTrackSlot_.load(std::memory_order_acquire);
    if (routeChanged)
        releaseRoutedInputMidi(context.graph, route, context.blockStart,
            context.timelineStart, context.loopPass, context.loop,
            context.playing, context.sampleRate);
    if (panicRequested)
        panicExternalMidi(context.graph, context.blockStart, context.timelineStart,
            context.loopPass, context.loop, context.playing, context.sampleRate);
    for (std::uint32_t source = 0; source < kMidiSourceCapacity; ++source) {
        const bool disconnect = disconnectPending_[source].exchange(
            false, std::memory_order_acq_rel);
        const bool panic = panicPending_[source].exchange(false, std::memory_order_acq_rel);
        const bool terminalFallback = terminalPending_[source].exchange(
            false, std::memory_order_acq_rel);
        MidiSourceClock& sourceClock = sourceClocks_[source];
        const bool hadTerminal = sourceClock.terminalSeen || terminalFallback;
        const MidiSourceTerminationReason reason = terminalFallback
            ? terminalReason_[source].load(std::memory_order_relaxed)
            : (disconnect && sourceClock.terminationReason == MidiSourceTerminationReason::none
                ? MidiSourceTerminationReason::disconnected
                : sourceClock.terminationReason);
        if (terminalFallback) {
            sourceClock.terminalSeen = true;
            sourceClock.terminationReason = reason;
            sourceClock.connected = false;
        }
        if (disconnect || panic)
            releaseSourceMidi(source, -1, context.graph, true, true, disconnect,
                context.blockStart, context.blockStart, context.timelineStart, context.loopPass,
                context.loop, context.playing, context.sampleRate, 0);
        if (panic && !disconnect)
            resetSourceControlState(source, context.graph, 0);
        if (terminalFallback || (disconnect && !hadTerminal)) {
            sourceClock.terminalSeen = true;
            sourceClock.terminationReason = reason;
            sourceClock.connected = false;
            const auto [timeline, pass] = transportAtFrame(
                context.blockStart, context.timelineStart, context.loopPass,
                context.loop, context.playing, context.blockStart);
            take_.recordSourceTerminal(source, reason, context.blockStart, timeline,
                                 pass, context.sampleRate);
        }
    }
}

void MidiRuntime::clearGraphPerformance(Graph* graph) noexcept {
    if (graph == nullptr) return;
    graph->performanceEvents.clear();
    graph->monitorPerformanceEvents.clear();
}

std::vector<PerformanceEvent>& MidiRuntime::performanceEvents(Graph& graph) noexcept {
    return monitorTarget_ ? graph.monitorPerformanceEvents : graph.performanceEvents;
}

bool MidiRuntime::keyboardTailActive() const noexcept {
    return keyboardTailActive_;
}

bool MidiRuntime::hasWetStateForGraph(const Graph& graph,
                                      const Graph& candidate) const noexcept {
    for (std::size_t slot = 0; slot < wetStateDirty_.size(); ++slot)
        if (wetStateDirty_[slot] &&
            (graph.liveWetTrackSlots[slot] || candidate.liveWetTrackSlots[slot]))
            return true;
    return false;
}

std::optional<std::uint64_t> MidiRuntime::nextMidiEventAfter(
    std::size_t cursor, std::uint64_t currentFrame) const noexcept {
    const std::size_t next = pendingEventStart_ + cursor;
    if (next >= pendingEvents_.size() || pendingEvents_[next].frame <= currentFrame)
        return std::nullopt;
    return pendingEvents_[next].frame;
}

void MidiRuntime::finishBlock(const MidiBlockContext& context,
                              std::size_t consumedMidiEvents) noexcept {
    if (take_.readyForFinish(sourceClocks_)) {
        const auto [timeline, pass] = transportAtFrame(
            take_.stopFrame(), context.timelineStart, context.loopPass,
            context.loop, context.playing, context.blockStart);
        take_.finishIfReady(timeline, pass, context.sampleRate);
    }
    pendingEventStart_ += consumedMidiEvents;
    if (pendingEventStart_ == pendingEvents_.size()) {
        pendingEvents_.clear();
        pendingEventStart_ = 0;
    }
}

MidiStatsSnapshot MidiRuntime::stats() const noexcept {
    return {
        appliedEvents_.load(std::memory_order_relaxed),
        lastAppliedFrame_.load(std::memory_order_relaxed),
        inputEvents_.load(std::memory_order_relaxed),
        rejectedEvents_.load(std::memory_order_relaxed),
        droppedEvents_.load(std::memory_order_relaxed),
        lateEvents_.load(std::memory_order_relaxed),
        panicReleases_.load(std::memory_order_relaxed),
        activeNoteCount_.load(std::memory_order_relaxed),
        monitorBlocks_.load(std::memory_order_relaxed),
        take_.capturedEventCount(),
        take_.droppedEventCount(),
        take_.captureActive()};
}


void MidiRuntime::drainInterruptedTake(const MidiBlockContext& context) noexcept {
    collectMidiInputs(context.blockStart, context.sampleRate);
    for (std::size_t cursor = pendingEventStart_; cursor < pendingEvents_.size(); ++cursor) {
        QueuedMidiEvent event = pendingEvents_[cursor];
        if (event.frame < context.blockStart ||
            event.kind == MidiInputKind::captureLoss ||
            event.kind == MidiInputKind::sourceTerminated) {
            if (event.frame > context.blockStart) event.frame = context.blockStart;
            dispatchMidiEvent(event, nullptr, false, context.blockStart,
                context.timelineStart, context.loopPass, context.loop,
                context.playing, context.sampleRate);
        } else if (event.frame > context.blockStart &&
                   event.kind != MidiInputKind::watermark) {
            take_.noteCaptureDrop(take_.activeId(), 1, true);
        }
    }
    pendingEvents_.clear();
    pendingEventStart_ = 0;
    newPendingEvents_.clear();
    pendingMerge_.clear();
    rawEvents_.clear();

    for (std::uint32_t source = 0; source < kMidiSourceCapacity; ++source) {
        const std::uint64_t dropped =
            droppedPending_[source].exchange(0, std::memory_order_acq_rel);
        if (dropped != 0)
            take_.noteCaptureDrop(take_.activeId(), dropped,
                !droppedUnknown_[source].exchange(false, std::memory_order_acq_rel));
        if (disconnectPending_[source].load(std::memory_order_acquire)) continue;
        const bool terminal = terminalPending_[source].exchange(
            false, std::memory_order_acq_rel);
        const bool disconnect = disconnectPending_[source].exchange(
            false, std::memory_order_acq_rel);
        const bool panic = panicPending_[source].exchange(false, std::memory_order_acq_rel);
        MidiSourceClock& clock = sourceClocks_[source];
        const bool hadTerminal = clock.terminalSeen || terminal;
        const MidiSourceTerminationReason reason = terminal
            ? terminalReason_[source].load(std::memory_order_relaxed)
            : (disconnect && clock.terminationReason == MidiSourceTerminationReason::none
                ? MidiSourceTerminationReason::disconnected : clock.terminationReason);
        if (terminal || disconnect || panic)
            releaseSourceMidi(source, -1, nullptr, false, false, disconnect,
                context.blockStart, context.blockStart, context.timelineStart, context.loopPass,
                context.loop, context.playing, context.sampleRate, 0);
        if (terminal || (disconnect && !hadTerminal)) {
            clock.terminalSeen = true;
            clock.terminationReason = reason;
            clock.connected = false;
            take_.recordSourceTerminal(source, reason, context.blockStart,
                context.timelineStart, context.loopPass, context.sampleRate);
        }
        clock.connected = false;
        clock.initialized = false;
        clock.lastSourceSequence = 0;
        clock.sustainDown.fill(false);
    }
    RawMidiEvent discarded;
    while (inputQueue_.pop(discarded)) {}
    ordinaryQueued_.store(0, std::memory_order_release);
    routeChangePending_.store(false, std::memory_order_release);
    panicAllPending_.store(false, std::memory_order_release);
    clearTokens(context.graph);
}

} // namespace divisi::live_detail
