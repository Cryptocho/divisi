#pragma once

#include <divisi/engine.hpp>
#include <divisi/audition.hpp>
#include <divisi/midi.hpp>
#include <divisi/pipewire.hpp>
#include <divisi/live_audio_capture.hpp>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

inline constexpr std::uint64_t liveFrameNow = ~std::uint64_t{0};
inline constexpr std::uint32_t liveKeyboardSourceSlot = 63;

/// Compile policy for immutable project snapshots. `assetOwner` retains all PCM
/// referenced by `assets` for the lifetime of active and retired graphs.
struct LiveCompileOptions {
    EngineConfig engine{};
    std::vector<std::string> soloTrackIds;
    std::vector<std::string> mutedTrackIds;
    bool includeReferenceTracks{false};
    std::vector<AudioAssetView> assets;
    std::shared_ptr<const void> assetOwner;
    /// Default refuses unresolved external devices; this explicit Live-only
    /// choice permits playback only from validated, current frozen PCM.
    ExternalDevicePolicy externalDevicePolicy{ExternalDevicePolicy::rejectUnresolved};
};

struct LiveCommittedSnapshot {
    std::shared_ptr<const Project> project;
    std::string branch;
    std::string revision;
    LiveCompileOptions compileOptions;
};

struct LiveParameterTarget {
    std::string branch;
    ParameterAddress address;
};

enum class LiveGesturePhase : std::uint8_t { begin, change, cancel, end };

/// `generation` is issued by the project service per target. `frame` is a
/// monotonic output-frame timestamp, or liveFrameNow for the next audio boundary.
struct LiveParameterGesture {
    LiveParameterTarget target;
    std::uint64_t generation{};
    double value{};
    std::uint64_t frame{liveFrameNow};
};

/// Studio-only preview for a track's actual post-chain fader, independent of
/// device parameters and pan. Identity is captured at begin; all later phases
/// must use the same project/branch/revision and per-track generation.
struct LiveTrackFaderGesture {
    std::string projectId;
    std::string branch;
    std::string revision;
    std::string trackId;
    std::uint64_t generation{};
    double value{};
    std::uint64_t frame{liveFrameNow};
};

struct LiveTransportSnapshot {
    enum class State : std::uint8_t { stopped, playing, paused } state{State::stopped};
    std::uint64_t timelineFrame{};
    std::uint64_t monotonicFrame{};
    std::optional<LoopRegion> loop;
    std::uint64_t loopPass{};
    std::uint32_t sampleRate{};
    std::uint64_t transportGeneration{};
    bool seekPending{};
    bool graphPending{};
};

struct LiveGraphStatus {
    bool compiling{};
    std::uint64_t request{};
    std::uint64_t activeRequest{};
    std::string requestedProjectId;
    std::string activeProjectId;
    std::string requestedBranch;
    std::string requestedRevision;
    std::string activeBranch;
    std::string activeRevision;
    std::string error;
    bool renderingOriginalSources{};
    std::uint32_t delayCompensationFrames{};
};

struct LiveModulationSourceSnapshot {
    std::string sourceDeviceId;
    std::string sourcePort{"out"};
    double value{}; // observed source output, normally normalized to [0,1]
};

struct LiveParameterSnapshot {
    LiveParameterTarget target;
    std::uint64_t generation{};
    double baseValue{};
    double effectiveValue{};
    bool manualGestureActive{};
    std::vector<LiveModulationSourceSnapshot> modulationSources;
};

struct LiveTrackMeter {
    std::string trackId;
    float peakLeft{};
    float peakRight{};
    float rmsLeft{};
    float rmsRight{};
};

struct LiveTapSnapshot {
    std::string nodeId;
    std::uint64_t firstFrame{};
    std::vector<Stereo> samples;
    std::uint32_t delayCompensationFrames{};
};

enum class LiveTakeCaptureKind : std::uint8_t {
    startBoundary, midi, stopBoundary, overflow, sourceTerminal
};

/// Ordered control-side copy of realtime MIDI and take boundaries. MIDI frames
/// are absolute monotonic output frames; persisted intervals are half-open.
struct LiveTakeCaptureEvent {
    LiveTakeCaptureKind captureKind{LiveTakeCaptureKind::midi};
    MidiInputKind midiKind{MidiInputKind::noteOn};
    std::uint64_t takeId{};
    std::uint64_t monotonicFrame{};
    std::uint64_t timelineFrame{};
    std::uint64_t loopPass{};
    std::uint64_t token{};    ///< Nonzero note-instance identity, shared by its note-off.
    std::uint64_t sequence{}; ///< Monotonic event order, including same-sample events.
    std::uint64_t droppedEvents{};
    std::uint64_t lossStartFrame{};
    std::uint64_t lossEndFrame{};
    std::uint64_t lossFirstSequence{};
    std::uint64_t lossLastSequence{};
    std::uint32_t sourceSlot{};
    std::uint32_t sampleRate{};
    std::uint8_t channel{};
    std::uint8_t pitch{};
    std::uint8_t velocity{};
    MidiCaptureLossReason lossReason{};
    MidiSourceTerminationReason terminationReason{};
    bool droppedEventsExact{true};
    bool interrupted{};
    bool partial{};
    bool sourceTerminal{};
    std::uint8_t controller{}; ///< CC number; zero for pitch bend.
    std::uint16_t value{};     ///< 7-bit CC value or raw unsigned 14-bit pitch bend.
};

/// A control-thread copy of an Engine DSP diagnostic. `deviceId` remains valid
/// after its compiled graph is retired; monitor distinguishes the paused engine.
struct LiveFaultRecord {
    std::string deviceId;
    std::uint8_t code{};
    bool monitor{};
    std::uint64_t graphRequest{};
    std::uint64_t sequence{};
};

/// Bounded recent history and cumulative fault/overflow counters.
struct LiveFaultDiagnostics {
    std::uint64_t total{};
    std::uint64_t mainQueueOverflows{};
    std::uint64_t monitorQueueOverflows{};
    std::uint64_t historyOverflows{};
    std::uint64_t diagnosticDrops{};
    std::vector<LiveFaultRecord> recent;
};

struct LiveStats {
    std::uint64_t renderedCallbacks{};
    std::uint64_t renderedFrames{};
    std::uint64_t rejectedAgentEvents{};
    std::uint64_t droppedManualEvents{};
    std::uint64_t graphAdoptions{};
    std::uint64_t renderFailures{};
    std::uint64_t parameterEventsApplied{};
    std::uint64_t lastParameterAppliedMonotonicFrame{};
    std::uint64_t midiInputAppliedEvents{};
    std::uint64_t lastMidiAppliedMonotonicFrame{};
    std::uint64_t midiInputEvents{};
    std::uint64_t midiInputRejectedEvents{};
    std::uint64_t midiInputDroppedEvents{};
    std::uint64_t midiLateEvents{};
    std::uint64_t midiPanicReleases{};
    std::uint64_t midiActiveNotes{};
    std::uint64_t midiMonitorBlocks{};
    std::uint64_t metronomeClicks{};
    std::uint64_t takeCapturedEvents{};
    std::uint64_t takeDroppedEvents{};
    bool takeCaptureActive{};
    PipeWireStats pipewire{};
};

/// Trusted Studio-only audition handoff. Member order in `audio` is authoritative
/// (Original/A/B are 0/1/2); this ID never grants project or transport authority.
struct LiveAuditionGroup {
    std::string groupId;
    std::shared_ptr<const AuditionGroup> audio;
};

struct LiveAuditionStatus {
    std::string groupId;
    AuditionReport report{};
    std::uint64_t reportSequence{};
};

enum class LiveTapCaptureState : std::uint8_t {
    preparing, capturing, complete, cancelled, failed
};

enum class LiveTapCaptureEndReason : std::uint8_t {
    none, durationReached, sampleLimit, cancelled, projectChanged,
    revisionChanged, unsupportedSource, compileFailed, sourceUnavailable
};

struct LiveProbeDescriptor {
    std::string sourceId;
    ProbeValueKind kind{ProbeValueKind::stereo};
};

/// Capture begins at the next available audio boundary; callers cannot seek Live.
struct LiveTapCaptureRequest {
    std::string sourceId;
    std::string expectedProjectId;
    std::string expectedBranch;
    std::string expectedRevision;
    std::uint32_t durationMs{1000}; // bounded to 1..5000 ms
};

struct LiveCapturedOverride {
    LiveParameterTarget target;
    std::uint64_t generation{};
    double value{};
};
struct LiveTapContext {
    LiveGraphStatus graph;
    LiveTransportSnapshot transport;
    std::vector<LiveCapturedOverride> activeOverrides;
};

struct LiveTapCaptureStatus {
    std::uint64_t captureId{};
    LiveTapCaptureState state{LiveTapCaptureState::preparing};
    LiveTapCaptureEndReason endReason{LiveTapCaptureEndReason::none};
    std::string projectId;
    std::string branch;
    std::string revision;
    std::string sourceId;
    std::string error;
    ProbeValueKind kind{ProbeValueKind::stereo};
    std::uint32_t sampleRate{};
    std::uint64_t firstTimelineFrame{};
    std::uint64_t firstMonotonicFrame{};
    std::uint64_t lastTimelineFrame{};
    std::uint64_t lastMonotonicFrame{};
    std::uint64_t loopPassStart{};
    std::uint64_t loopPassEnd{};
    std::uint64_t requestedFrames{};
    std::uint64_t capturedFrames{};
    std::uint64_t lostFrames{};
    std::uint64_t droppedFrames{};
    bool truncated{};
    std::vector<LiveCapturedOverride> activeOverrides;
    std::uint32_t delayCompensationFrames{};
};

struct LiveTapCapturePage {
    LiveTapCaptureStatus status;
    std::uint64_t nextOffset{};
    std::vector<ProbeSample> samples;
};

/// Typed, opt-in control-side observation seam. Session may receive this
/// separately from LiveSink; methods never run on the realtime callback.
class LiveInspector {
public:
    virtual ~LiveInspector() = default;
    [[nodiscard]] virtual LiveGraphStatus active_live_graph_status() const = 0;
    [[nodiscard]] virtual LiveTapContext active_live_tap_context() const = 0;
    [[nodiscard]] virtual std::vector<LiveProbeDescriptor> live_probe_descriptors() const = 0;
    virtual bool begin_live_tap_capture(const LiveTapCaptureRequest& request,
                                        std::uint64_t& captureId) = 0;
    [[nodiscard]] virtual bool read_live_tap_capture(std::uint64_t captureId,
        std::uint64_t offset, std::uint32_t limit, LiveTapCapturePage& page) const = 0;
    virtual bool cancel_live_tap_capture(std::uint64_t captureId) noexcept = 0;
    virtual bool release_live_tap_capture(std::uint64_t captureId) noexcept = 0;
};

/// Session-facing live sink. Publication only queues immutable snapshots for a
/// worker; it never compiles a graph on the caller. Gesture calls are bounded,
/// thread-safe queue writes and never enter the project journal.
class LiveSink {
public:
    virtual ~LiveSink() = default;
    virtual bool publish_committed_snapshot(LiveCommittedSnapshot snapshot) = 0;
    virtual bool parameter_gesture_begin(const LiveParameterGesture& gesture) noexcept = 0;
    virtual bool parameter_gesture_change(const LiveParameterGesture& gesture) noexcept = 0;
    virtual bool parameter_gesture_cancel(const LiveParameterGesture& gesture) noexcept = 0;
    virtual bool parameter_gesture_end(const LiveParameterGesture& gesture) noexcept = 0;
    /// End a gesture whose final value was committed; Live may keep the preview
    /// until the matching snapshot has been applied.
    virtual bool parameter_gesture_end_committed(
        const LiveParameterGesture& gesture) noexcept {
        return parameter_gesture_end(gesture);
    }
    virtual bool track_fader_gesture_begin(const LiveTrackFaderGesture&) noexcept {
        return false;
    }
    virtual bool track_fader_gesture_change(const LiveTrackFaderGesture&) noexcept {
        return false;
    }
    virtual bool track_fader_gesture_cancel(const LiveTrackFaderGesture&) noexcept {
        return false;
    }
    virtual bool track_fader_gesture_end(const LiveTrackFaderGesture&) noexcept {
        return false;
    }
    virtual bool submit_agent_parameter(const LiveParameterGesture& event) noexcept = 0;
    /// Install a strictly newer per-target epoch and reject all older queued Agent writes.
    virtual bool invalidate_agent_target(const LiveParameterTarget& target,
                                         std::uint64_t generation) noexcept = 0;
};

/// Native PipeWire-backed real-time playback with the same standalone process()
/// path used by tests. Graph compile/pre-roll happens on a worker; adoption and
/// retirement happen at block boundaries without locks or destruction in audio.
class LiveRuntime final : public LiveSink, public LiveInspector {
public:
    LiveRuntime();
    ~LiveRuntime() override;
    LiveRuntime(const LiveRuntime&) = delete;
    LiveRuntime& operator=(const LiveRuntime&) = delete;

    bool publish_committed_snapshot(LiveCommittedSnapshot snapshot) override;
    void cancel_pending_compile() noexcept;

    bool parameter_gesture_begin(const LiveParameterGesture& gesture) noexcept override;
    bool parameter_gesture_change(const LiveParameterGesture& gesture) noexcept override;
    bool parameter_gesture_cancel(const LiveParameterGesture& gesture) noexcept override;
    bool parameter_gesture_end(const LiveParameterGesture& gesture) noexcept override;
    bool parameter_gesture_end_committed(
        const LiveParameterGesture& gesture) noexcept override;
    bool track_fader_gesture_begin(const LiveTrackFaderGesture& gesture) noexcept override;
    bool track_fader_gesture_change(const LiveTrackFaderGesture& gesture) noexcept override;
    bool track_fader_gesture_cancel(const LiveTrackFaderGesture& gesture) noexcept override;
    bool track_fader_gesture_end(const LiveTrackFaderGesture& gesture) noexcept override;
    bool submit_agent_parameter(const LiveParameterGesture& event) noexcept override;
    bool invalidate_agent_target(const LiveParameterTarget& target,
                                 std::uint64_t generation) noexcept override;
    [[nodiscard]] std::uint64_t target_generation(const LiveParameterTarget& target) const noexcept;

    /// Live MIDI input is sample-timed and bounded. Source timestamps are mapped
    /// from PipeWire's sample clock; the callback form can be passed to MidiInput.
    bool set_active_input_track(std::string_view trackId);
    bool submit_midi_input(const MidiInputEvent& event) noexcept;
    /// Studio keyboard audition uses reserved source slot 63 and Live's own sample clock.
    bool submit_keyboard_note(std::string_view trackId, std::uint8_t pitch,
                              std::uint8_t velocity, bool pressed) noexcept;
    bool release_keyboard_notes() noexcept;
    static bool midi_input_callback(void* context, const MidiInputEvent& event) noexcept;
    bool disconnect_midi_source(std::uint32_t sourceSlot) noexcept;
    bool set_midi_monitor_enabled(bool enabled) noexcept;
    bool set_metronome_enabled(bool enabled) noexcept;

    /// Trusted Studio-only monitor; candidate indices 0/1/2 share one PCM window
    /// and do not seize, seek, pause, or otherwise alter the main transport.
    bool start_audition(LiveAuditionGroup group, std::uint64_t startFrame = 0,
                        std::size_t member = 0, bool repeat = true,
                        std::uint32_t crossfadeMs = 5);
    bool select_audition_member(std::size_t member) noexcept;
    bool select_next_audition_member() noexcept;
    bool set_audition_matching(bool enabled) noexcept;
    bool set_audition_repeat(bool enabled) noexcept;
    bool set_audition_paused(bool paused) noexcept;
    bool stop_audition() noexcept;
    [[nodiscard]] LiveAuditionStatus audition_status() const;

    /// Take markers are acknowledged at the next audio boundary. Capture items
    /// are delivered FIFO; clean stopBoundary follows all MIDI strictly before its frame.
    bool begin_take(std::uint64_t takeId) noexcept;
    bool end_take(std::uint64_t takeId) noexcept;
    /// After all MIDI input callbacks and the PipeWire output callback are stopped,
    /// finalize an interrupted take without rendering another block. The terminal
    /// stopBoundary uses the last published exclusive monotonic frame; it is marked
    /// partial/interrupted and is never a clean-commit signal. False means no matching
    /// pending/active take or the reserved terminal record could not be queued.
    bool finalize_interrupted_take(std::uint64_t takeId) noexcept;
    [[nodiscard]] bool poll_take_capture(LiveTakeCaptureEvent& event) noexcept;

    [[nodiscard]] std::vector<LiveProbeDescriptor> live_probe_descriptors() const override;
    [[nodiscard]] LiveGraphStatus active_live_graph_status() const override;
    [[nodiscard]] LiveTapContext active_live_tap_context() const override;
    bool begin_live_tap_capture(const LiveTapCaptureRequest& request,
                                std::uint64_t& captureId) override;
    [[nodiscard]] bool read_live_tap_capture(std::uint64_t captureId,
        std::uint64_t offset, std::uint32_t limit, LiveTapCapturePage& page) const override;
    bool cancel_live_tap_capture(std::uint64_t captureId) noexcept override;
    bool release_live_tap_capture(std::uint64_t captureId) noexcept override;

    /// Transport calls enqueue bounded commands; seek and loop preparation are
    /// asynchronous graph work and become active at a safe block boundary.
    bool play() noexcept;
    bool pause() noexcept;
    bool stop(bool preserveEffectTails = true) noexcept;
    /// Seek reconstructs notes, automation, modulation and FX state on the worker
    /// and publishes it at a safe block boundary.
    bool seek(std::uint64_t timelineFrame) noexcept;
    bool set_loop(LoopRegion loop) noexcept;
    /// Keep musical endpoints when tempo or output sample rate changes.
    bool set_musical_loop(const MusicalTime& start, const MusicalTime& end,
                          LoopMode mode = LoopMode::restartFromPreRoll) noexcept;
    bool clear_loop() noexcept;
    [[nodiscard]] LiveAudioCapture& audio_capture() noexcept;

    /// Start/stop the native device stream. Missing PipeWire is reported as false;
    /// standalone processing and offline-safe operation remain available.
    bool start_pipewire(PipeWireConfig config = {});
    void stop_pipewire() noexcept;

    /// Render callback entry point, also used directly by isolated tests.
    [[nodiscard]] bool process(float* left, float* right, std::uint32_t frames,
                               std::uint32_t sampleRate) noexcept;

    [[nodiscard]] LiveTransportSnapshot transport() const noexcept;
    [[nodiscard]] LiveGraphStatus graph_status() const;
    [[nodiscard]] std::vector<LiveParameterSnapshot> parameter_snapshots() const;
    [[nodiscard]] std::vector<LiveTrackMeter> track_meters() const;
    [[nodiscard]] std::optional<LiveTapSnapshot> tap_snapshot(std::string_view nodeId) const;
    [[nodiscard]] LiveStats stats() const noexcept;
    /// Control-side copy of recent main/monitor DSP faults and queue overflows.
    [[nodiscard]] LiveFaultDiagnostics fault_diagnostics() const;
    [[nodiscard]] std::string pipewire_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
