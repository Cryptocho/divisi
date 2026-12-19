#pragma once

#include "live_graph.hpp"

#include <divisi/live.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace divisi::live_detail {

inline constexpr std::size_t kMidiSourceCapacity = kMidiSourceSlotCount;
inline constexpr std::size_t kMidiPendingCapacity = 4096;
inline constexpr std::size_t kMidiCriticalCapacity = 512;
inline constexpr std::size_t kMidiActiveNoteCapacity = 2048;
inline constexpr std::size_t kMidiKeyQueueCapacity =
    kMidiSourceCapacity * 16U * 128U;
inline constexpr std::size_t kTakeCaptureCapacity = 8192;
inline constexpr std::size_t kTakeCaptureReserved = 8;
inline constexpr std::size_t kTransportHistoryCapacity = 128;

struct QueuedMidiEvent {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t token{};
    std::uint32_t sourceSlot{};
    MidiInputKind kind{MidiInputKind::noteOn};
    std::uint8_t channel{};
    std::uint8_t data1{};
    std::uint8_t data2{};
    std::uint32_t routeSlot{std::numeric_limits<std::uint32_t>::max()};
    std::uint64_t keyboardGeneration{};
    std::uint64_t droppedEvents{};
    std::uint64_t lossStartFrame{};
    std::uint64_t lossEndFrame{};
    std::uint64_t lossFirstSequence{};
    std::uint64_t lossLastSequence{};
    MidiCaptureLossReason lossReason{};
    MidiSourceTerminationReason terminationReason{};
    bool droppedEventsExact{true};
    std::uint64_t sourceSequence{};
};

struct RawMidiEvent {
    MidiInputEvent event{};
    std::uint64_t order{};
    std::uint32_t routeSlot{std::numeric_limits<std::uint32_t>::max()};
    std::uint64_t keyboardGeneration{};
    bool ordinaryQueueItem{};
};

struct MidiSourceClock {
    std::uint64_t sourceAnchor{};
    std::uint64_t monotonicAnchor{};
    std::uint64_t lastSourceSequence{};
    std::uint32_t sourceClockId{};
    std::uint32_t sourceSampleRate{};
    std::uint32_t outputSampleRate{};
    std::uint64_t watermarkFrame{};
    bool initialized{};
    bool connected{};
    bool terminalSeen{};
    MidiSourceTerminationReason terminationReason{};
    std::array<bool, 16> sustainDown{};
    std::array<std::uint32_t, 16> sustainTrackSlot{};
};

struct MidiChannelControls {
    std::array<std::uint8_t, 128> ccValues{};
    std::array<std::uint8_t, 128> ccSources{};
    std::array<std::uint64_t, 2> touchedCC{};
    std::uint64_t pitchBendSequence{};
    std::uint64_t resetSequence{};
    std::uint64_t replaySequence{};
    std::uint16_t pitchBend{8192};
    std::uint8_t pitchBendSource{};
    bool pitchBendTouched{};
    bool mainDirty{};
    bool monitorDirty{};
};

struct MidiSourceChannelControls {
    std::array<std::uint8_t, 128> ccValues{};
    std::array<std::uint64_t, 128> ccSequences{};
    std::array<std::uint64_t, 2> touchedCC{};
    std::uint32_t trackSlot{std::numeric_limits<std::uint32_t>::max()};
    std::uint16_t pitchBend{8192};
    std::uint64_t pitchBendSequence{};
    bool pitchBendTouched{};
};

struct MidiNotePairQueue {
    std::int32_t head{-1};
    std::int32_t tail{-1};
};

struct MidiActiveNote {
    std::int32_t next{-1};
    std::uint64_t token{};
    std::uint64_t sequence{};
    std::uint32_t sourceSlot{};
    std::uint32_t trackSlot{std::numeric_limits<std::uint32_t>::max()};
    std::uint8_t channel{};
    std::uint8_t pitch{};
    std::uint8_t velocity{};
    bool active{};
};

enum class TakeCommandKind : std::uint8_t { begin, end };
struct TakeCommand {
    TakeCommandKind kind{TakeCommandKind::begin};
    std::uint64_t takeId{};
};

struct TransportFrameStamp {
    std::uint64_t monotonicStart{};
    std::uint64_t monotonicEnd{};
    std::uint64_t timelineStart{};
    std::uint64_t loopPass{};
    std::optional<LoopRegion> loop;
    bool playing{};
};

struct MidiBlockContext {
    Graph* graph{};
    std::uint64_t blockStart{};
    std::uint64_t timelineStart{};
    std::uint64_t loopPass{};
    std::optional<LoopRegion> loop;
    bool playing{};
    bool monitor{};
    std::uint32_t sampleRate{};
};

struct MidiStatsSnapshot {
    std::uint64_t inputAppliedEvents{};
    std::uint64_t lastAppliedMonotonicFrame{};
    std::uint64_t inputEvents{};
    std::uint64_t rejectedEvents{};
    std::uint64_t droppedEvents{};
    std::uint64_t lateEvents{};
    std::uint64_t panicReleases{};
    std::uint64_t activeNotes{};
    std::uint64_t monitorBlocks{};
    std::uint64_t takeCapturedEvents{};
    std::uint64_t takeDroppedEvents{};
    bool takeCaptureActive{};
};

class MidiRuntime;

class MidiTakeCaptureOwner final {
    friend class MidiRuntime;
public:
    [[nodiscard]] bool begin(std::uint64_t takeId, std::uint32_t route,
                             bool routeAllowed) noexcept;
    [[nodiscard]] bool end(std::uint64_t takeId) noexcept;
    void requestStop(std::uint64_t frame) noexcept;
    [[nodiscard]] bool requested() const noexcept;
    [[nodiscard]] bool requestedForOtherTrack(std::uint32_t trackSlot) const noexcept;
    [[nodiscard]] std::uint32_t requestedTrackSlot() const noexcept;
    [[nodiscard]] std::uint64_t activeId() const noexcept;
    [[nodiscard]] std::uint64_t stopFrame() const noexcept;
    [[nodiscard]] std::uint64_t capturedEventCount() const noexcept;
    [[nodiscard]] std::uint64_t droppedEventCount() const noexcept;
    [[nodiscard]] bool captureActive() const noexcept;
    [[nodiscard]] bool poll(LiveTakeCaptureEvent& event) noexcept;
    void noteCaptureDrop(std::uint64_t takeId, std::uint64_t dropped = 1,
                         bool exact = true) noexcept;
    void recordOverflow(const QueuedMidiEvent& queued,
                        std::uint64_t timelineFrame,
                        std::uint64_t eventLoopPass,
                        std::uint32_t sampleRate) noexcept;
    void recordSourceTerminal(std::uint32_t sourceSlot,
                              MidiSourceTerminationReason reason,
                              std::uint64_t frame,
                              std::uint64_t timelineFrame,
                              std::uint64_t eventLoopPass,
                              std::uint32_t sampleRate) noexcept;
    void recordMidi(const QueuedMidiEvent& event, std::uint64_t token,
                    std::uint64_t timelineFrame,
                    std::uint64_t eventLoopPass,
                    std::uint32_t sampleRate) noexcept;
    [[nodiscard]] bool popCommand(TakeCommand& command) noexcept;
    [[nodiscard]] bool beginCommandNeedsTimeline(
        const TakeCommand& command) const noexcept;
    void processCommand(const TakeCommand& command,
                        std::uint64_t blockStart,
                        std::uint64_t timelineFrame,
                        std::uint64_t loopPass,
                        std::uint32_t sampleRate) noexcept;
    [[nodiscard]] bool readyForFinish(
        const std::array<MidiSourceClock, kMidiSourceCapacity>& sources) const noexcept;
    void finishIfReady(std::uint64_t timelineFrame, std::uint64_t loopPass,
                       std::uint32_t sampleRate) noexcept;
    [[nodiscard]] bool beginInterruptedTake(
        std::uint64_t takeId, const MidiBlockContext& context) noexcept;
    [[nodiscard]] bool finishInterruptedTake(
        std::uint64_t takeId, const MidiBlockContext& context,
        std::uint64_t timelineFrame, std::uint64_t loopPass) noexcept;
private:
    void accumulatePendingLoss(const LiveTakeCaptureEvent& loss) noexcept;
    [[nodiscard]] bool push(const LiveTakeCaptureEvent& event) noexcept;
    [[nodiscard]] bool flushOverflow(std::uint64_t frame,
                                     std::uint64_t timelineFrame,
                                     std::uint64_t eventLoopPass,
                                     std::uint32_t sampleRate,
                                     std::size_t minimumAvailable = 3U) noexcept;

    BoundedQueue<TakeCommand, 64> commands_;
    BoundedQueue<LiveTakeCaptureEvent, kTakeCaptureCapacity> events_;
    std::uint64_t activeId_{};
    std::uint64_t startFrame_{};
    std::uint32_t trackSlot_{std::numeric_limits<std::uint32_t>::max()};
    std::uint64_t stopFrame_{};
    bool stopPending_{};
    std::uint64_t pendingDropped_{};
    std::uint64_t droppedForCurrent_{};
    bool partial_{};
    bool sourceTerminal_{};
    bool droppedExact_{true};
    MidiCaptureLossReason pendingLossReason_{};
    std::uint64_t pendingLossStartFrame_{};
    std::uint64_t pendingLossEndFrame_{};
    std::uint64_t pendingLossFirstSequence_{};
    std::uint64_t pendingLossLastSequence_{};
    bool pendingLossExact_{true};
    MidiSourceTerminationReason terminationReason_{MidiSourceTerminationReason::none};
    std::atomic<std::uint64_t> capturedEvents_{};
    std::atomic<std::uint64_t> droppedEvents_{};
    std::atomic<std::uint64_t> overflowPending_{};
    std::atomic<std::uint64_t> overflowTakeId_{};
    std::atomic<bool> captureActive_{};
    std::uint64_t captureSequence_{};
    std::atomic<std::uint64_t> requestedId_{};
    std::atomic<std::uint32_t> requestedTrackSlot_{
        std::numeric_limits<std::uint32_t>::max()};
    std::atomic<bool> stopRequested_{};
};

class MidiRuntime final {
public:
    MidiRuntime();

    [[nodiscard]] std::uint32_t findTrackSlot(std::string_view trackId,
                                               bool create) noexcept;
    [[nodiscard]] std::uint32_t activeTrackSlot() const noexcept;
    [[nodiscard]] std::size_t trackCount() const noexcept;
    [[nodiscard]] bool monitorTarget() const noexcept;
    [[nodiscard]] bool routeAllowed(std::uint32_t trackSlot) const noexcept;
    [[nodiscard]] bool takeRequested() const noexcept;
    [[nodiscard]] bool takeRequestedForOtherTrack(std::uint32_t trackSlot) const noexcept;
    [[nodiscard]] std::uint64_t keyboardGeneration() const noexcept;
    [[nodiscard]] std::uint64_t nextKeyboardSequence() noexcept;
    void setActiveTrackSlot(std::uint32_t trackSlot) noexcept;
    void updateRouteAllowed(const Graph& graph) noexcept;
    void setMonitorEnabled(bool enabled) noexcept;
    [[nodiscard]] bool monitorEnabled() const noexcept;
    void noteMonitorBlock() noexcept;
    void noteAppliedEvents(std::size_t count, std::uint64_t frame) noexcept;
    void noteRejectedInput() noexcept;
    void noteDroppedPerformanceEvents(std::size_t count) noexcept;
    [[nodiscard]] bool consumePerformanceDropPending() noexcept;
    [[nodiscard]] bool enqueueMidiInput(const MidiInputEvent& event,
                                        std::uint32_t routeSlot,
                                        std::uint64_t keyGeneration,
                                        bool keyboard,
                                        bool callbackOrigin = false) noexcept;
    [[nodiscard]] bool releaseKeyboardNotes() noexcept;
    [[nodiscard]] bool disconnectSource(std::uint32_t sourceSlot) noexcept;

    [[nodiscard]] bool beginTake(std::uint64_t takeId) noexcept;
    [[nodiscard]] bool endTake(std::uint64_t takeId) noexcept;
    void requestTakeStop(std::uint64_t frame) noexcept;
    [[nodiscard]] bool pollTakeCapture(LiveTakeCaptureEvent& event) noexcept;
    [[nodiscard]] bool beginInterruptedTake(std::uint64_t takeId,
                                             const MidiBlockContext& context) noexcept;
    void drainInterruptedTake(const MidiBlockContext& context) noexcept;
    [[nodiscard]] bool finishInterruptedTake(std::uint64_t takeId,
                                              const MidiBlockContext& context) noexcept;

    void setMonitorTarget(bool playing) noexcept;
    void rememberTransportBlock(std::uint64_t monotonicStart,
                                std::uint64_t monotonicEnd,
                                std::uint64_t timelineStart,
                                std::uint64_t blockLoopPass,
                                std::optional<LoopRegion> loop,
                                bool playing) noexcept;
    void prepareBlock(const MidiBlockContext& context,
                      bool transportStopped) noexcept;
    void processSourceTransitions(const MidiBlockContext& context) noexcept;
    void capturePausedLiveChannels(Graph& graph) noexcept;
    void markControlStateDirtyForTarget(bool targetMonitor) noexcept;
    [[nodiscard]] bool replayActiveMidiNotes(Graph& graph, bool targetMonitor,
                                             bool includeExternal) noexcept;
    [[nodiscard]] bool appendPausedArrangementAllNotesOff(Graph& graph) noexcept;
    void clearGraphPerformance(Graph* graph) noexcept;
    [[nodiscard]] std::vector<PerformanceEvent>& performanceEvents(Graph& graph) noexcept;
    [[nodiscard]] bool hasActiveKeyboardMidiNotes() const noexcept;
    [[nodiscard]] bool keyboardTailActive() const noexcept;
    [[nodiscard]] bool hasActiveGraphPerformance(const Graph& graph,
                                                 bool playing) const noexcept;
    [[nodiscard]] bool hasPendingWetLiveState() const noexcept;
    [[nodiscard]] bool hasWetStateForGraph(const Graph& graph,
                                           const Graph& candidate) const noexcept;
    void updateWetLiveTailState(Graph& graph, Engine& engine, bool monitorEngine,
                                std::uint32_t frames, bool playing) noexcept;
    void updateKeyboardAuditionTail(const float* left, const float* right,
                                   std::uint32_t frames,
                                   std::uint32_t sampleRate) noexcept;
    void clearTokens(Graph* graph) noexcept;
    void stopDeletedTrackMidi(Graph& graph, const Graph& candidate,
                              std::uint64_t frame,
                              std::uint64_t timelineStart,
                              std::uint64_t blockLoopPass,
                              std::optional<LoopRegion> loop, bool playing,
                              std::uint32_t sampleRate) noexcept;
    void clearUntransferableMidiControlState(const Graph& candidate) noexcept;
    [[nodiscard]] std::optional<std::uint64_t> nextMidiEventAfter(
        std::size_t cursor, std::uint64_t currentFrame) const noexcept;
    void applyPendingMidi(std::uint64_t currentFrame, std::size_t& cursor,
                          Graph* graph, bool monitor, std::uint64_t blockStart,
                          std::uint64_t timelineStart,
                          std::uint64_t blockLoopPass,
                          std::optional<LoopRegion> loop, bool playing,
                          std::uint32_t sampleRate) noexcept;
    void finishBlock(const MidiBlockContext& context,
                     std::size_t consumedMidiEvents) noexcept;
    [[nodiscard]] MidiStatsSnapshot stats() const noexcept;

private:
    [[nodiscard]] static std::size_t midiKeyIndex(std::uint32_t sourceSlot,
                                                  std::uint8_t channel,
                                                  std::uint8_t pitch) noexcept;
    [[nodiscard]] std::uint64_t allocateMidiToken() noexcept;
    [[nodiscard]] TrackHandle inputTrack(const Graph& graph,
                                         std::uint32_t slot) const noexcept;
    [[nodiscard]] bool appendPerformance(Graph& graph, std::uint32_t trackSlot,
                                         PerformanceEventKind kind,
                                         std::uint64_t token,
                                         std::uint64_t sequence,
                                         std::uint8_t channel,
                                         std::uint8_t pitch,
                                         std::uint8_t velocity,
                                         float controlValue,
                                         std::uint32_t sourceSlot,
                                         std::uint8_t controller = 0,
                                         std::uint16_t value = 0,
                                         bool internalControlReset = false) noexcept;
    [[nodiscard]] bool appendControlPerformance(Graph& graph,
                                               std::uint32_t trackSlot,
                                               std::uint8_t channel,
                                               PerformanceEventKind kind,
                                               std::uint8_t controller,
                                               std::uint16_t value,
                                               std::uint32_t sourceSlot,
                                               std::uint64_t sequence,
                                               bool internalControlReset = false) noexcept;
    [[nodiscard]] bool hasPerformanceSpace(const Graph& graph,
                                          std::size_t count) const noexcept;
    void resetSourceControlState(std::uint32_t sourceSlot, Graph* graph,
                                 std::uint64_t triggeringSequence) noexcept;
    void resetTrackControlState(std::uint32_t trackSlot, Graph* graph,
                                std::uint32_t sourceSlot) noexcept;
    [[nodiscard]] bool hasLiveInputStateForTrack(std::uint32_t trackSlot,
                                                 const Graph& graph,
                                                 bool playing) const noexcept;
    void armKeyboardAuditionTail() noexcept;
    [[nodiscard]] std::int32_t allocateActiveMidiNote() noexcept;
    void removeActiveMidiNote(std::int32_t index) noexcept;
    [[nodiscard]] std::int32_t popActiveMidiNote(std::uint32_t sourceSlot,
                                                 std::uint8_t channel,
                                                 std::uint8_t pitch) noexcept;
    void releaseSourceMidi(std::uint32_t sourceSlot, int channelFilter,
                           Graph* graph, bool forceGraph, bool captureNoteOffs,
                           bool disconnect, std::uint64_t frame,
                           std::uint64_t monotonicNow,
                           std::uint64_t timelineStart,
                           std::uint64_t blockLoopPass,
                           std::optional<LoopRegion> loop, bool playing,
                           std::uint32_t sampleRate,
                           std::uint64_t resetControlSequence) noexcept;
    void releaseRoutedInputMidi(Graph* graph, std::uint32_t route,
                                std::uint64_t frame,
                                std::uint64_t timelineStart,
                                std::uint64_t blockLoopPass,
                                std::optional<LoopRegion> loop, bool playing,
                                std::uint32_t sampleRate) noexcept;
    void panicExternalMidi(Graph* graph, std::uint64_t frame,
                           std::uint64_t timelineStart,
                           std::uint64_t blockLoopPass,
                           std::optional<LoopRegion> loop, bool playing,
                           std::uint32_t sampleRate) noexcept;
    void dispatchMidiEvent(const QueuedMidiEvent& queued, Graph* graph,
                           bool monitor, std::uint64_t blockStart,
                           std::uint64_t timelineStart,
                           std::uint64_t blockLoopPass,
                           std::optional<LoopRegion> loop, bool playing,
                           std::uint32_t sampleRate) noexcept;
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> transportAtFrame(
        std::uint64_t frame, std::uint64_t fallbackTimeline,
        std::uint64_t fallbackLoopPass,
        std::optional<LoopRegion> fallbackLoop, bool fallbackPlaying,
        std::uint64_t monotonicNow) noexcept;
    [[nodiscard]] std::uint64_t mapSourceFrame(const MidiInputEvent& event,
                                               MidiSourceClock& clock,
                                               std::uint64_t blockStart,
                                               std::uint32_t outputRate) noexcept;
    void collectMidiInputs(std::uint64_t blockStart,
                           std::uint32_t outputRate) noexcept;
    void storeLossFallback(std::uint32_t sourceSlot, std::uint64_t dropped,
                           bool exact) noexcept;
    [[nodiscard]] static bool controlTouched(const MidiChannelControls& state,
                                             std::uint8_t controller) noexcept;
    static void setControlTouched(MidiChannelControls& state,
                                  std::uint8_t controller, bool touched) noexcept;
    [[nodiscard]] static bool sourceControlTouched(
        const MidiSourceChannelControls& state,
        std::uint8_t controller) noexcept;
    static void setSourceControlTouched(MidiSourceChannelControls& state,
                                        std::uint8_t controller,
                                        bool touched) noexcept;
    void markControlTarget(MidiChannelControls& state, bool targetMonitor) noexcept;
    static void resetChannelCache(MidiChannelControls& state, bool targetMonitor,
                                  bool otherTargetDirty) noexcept;

    std::mutex trackMutex_;
    std::array<std::string, kMidiTrackCapacity> trackIds_{};
    std::atomic<std::size_t> trackCount_{};
    std::unordered_map<std::string, std::uint32_t> trackLookup_;
    std::atomic<std::uint32_t> activeTrackSlot_{
        std::numeric_limits<std::uint32_t>::max()};
    std::atomic<bool> routeChangePending_{};
    std::atomic<bool> panicAllPending_{};
    std::atomic<bool> monitorEnabled_{true};
    BoundedQueue<RawMidiEvent, kQueueCapacity> inputQueue_;
    std::atomic<std::size_t> ordinaryQueued_{};
    std::array<std::atomic<std::uint64_t>, kMidiSourceCapacity> droppedPending_{};
    std::array<std::atomic<bool>, kMidiSourceCapacity> droppedUnknown_{};
    std::array<std::atomic<bool>, kMidiSourceCapacity> terminalPending_{};
    std::array<std::atomic<MidiSourceTerminationReason>, kMidiSourceCapacity>
        terminalReason_{};
    std::vector<RawMidiEvent> rawEvents_;
    std::vector<QueuedMidiEvent> pendingEvents_;
    std::vector<QueuedMidiEvent> newPendingEvents_;
    std::vector<QueuedMidiEvent> pendingMerge_;
    std::size_t pendingEventStart_{};
    std::array<MidiSourceClock, kMidiSourceCapacity> sourceClocks_{};
    std::array<std::array<MidiSourceChannelControls, 16>, kMidiSourceCapacity>
        sourceControls_{};
    std::array<std::array<MidiChannelControls, 16>, kMidiTrackCapacity>
        trackControls_{};
    std::array<std::atomic<bool>, kMidiSourceCapacity> panicPending_{};
    std::array<std::atomic<bool>, kMidiSourceCapacity> disconnectPending_{};
    std::unique_ptr<MidiNotePairQueue[]> noteQueues_;
    std::array<MidiActiveNote, kMidiActiveNoteCapacity> activeNotes_{};
    std::uint64_t nextToken_{1};
    bool monitorTarget_{};
    std::atomic<std::uint64_t> appliedEvents_{};
    std::atomic<std::uint64_t> lastAppliedFrame_{};
    std::atomic<std::uint64_t> eventSequence_{};
    bool performanceDropPending_{};
    std::atomic<std::uint64_t> inputEvents_{};
    std::atomic<std::uint64_t> rejectedEvents_{};
    std::atomic<std::uint64_t> droppedEvents_{};
    std::atomic<std::uint64_t> lateEvents_{};
    std::atomic<std::uint64_t> panicReleases_{};
    std::atomic<std::uint64_t> activeNoteCount_{};
    std::atomic<std::uint64_t> monitorBlocks_{};
    std::array<std::atomic<bool>, kMidiTrackCapacity> routeAllowed_{};
    std::atomic<std::uint64_t> keyboardGeneration_{1};
    std::atomic<std::uint64_t> keyboardSequence_{1};
    std::array<bool, kMidiTrackCapacity> wetStateDirty_{};
    std::array<std::uint64_t, kMidiTrackCapacity> wetQuietFrames_{};
    std::array<std::uint64_t, kMidiTrackCapacity> wetElapsedFrames_{};
    std::array<bool, kMidiTrackCapacity> wetTailClockStarted_{};
    bool keyboardTailActive_{};
    std::uint64_t keyboardSilentFrames_{};

    MidiTakeCaptureOwner take_;

    std::array<TransportFrameStamp, kTransportHistoryCapacity> transportHistory_{};
    std::size_t transportHistoryWrite_{};
};

} // namespace divisi::live_detail
