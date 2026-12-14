#pragma once

#include <divisi/model.hpp>
#include <divisi/types.hpp>

#include <cstdint>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

struct EngineConfig {
    double sampleRate{48000.0}; // Engine clock/DSP require an integral Hz rate.
    std::uint32_t maxFrames{1024};
    std::uint64_t seed{0xD1A1515EEDULL};
    std::uint32_t controlEventCapacity{4096};
    std::uint32_t performanceEventCapacity{256};
    std::uint32_t faultEventCapacity{64};
};

/// Immutable decoded PCM supplied by Media. The caller retains `samples` until
/// every Engine compiled with this view has been destroyed. Samples are Stereo
/// frames (AoS), and are never copied or modified by the engine.
struct AudioAssetView {
    std::string_view assetId;
    const Stereo* samples{};
    std::uint64_t frames{};
    std::uint32_t sampleRate{};
};

struct EngineCompileOptions {
    /// Solo these tracks while retaining their detector dependencies. Empty = no solo.
    std::span<const std::string_view> soloTrackIds{};
    /// Mute audio output from these tracks, but continue processing sidechain sends.
    std::span<const std::string_view> mutedTrackIds{};
    /// Reference tracks are excluded from the master render unless explicitly enabled.
    bool includeReferenceTracks{false};
    /// Non-owning immutable decoded assets, indexed by Asset::id.
    std::span<const AudioAssetView> assets{};
    /// Internal sources to preallocate for sample-exact observation. IDs are copied
    /// during compile; an unsupported requested source makes compilation fail.
    /// Predeclared probes start unsubscribed and capture only after subscribe_probe().
    std::span<const std::string_view> probeSources{};
};

enum class LoopMode : std::uint8_t {
    /// Restore a prepared exact checkpoint at loop start; no callback preroll.
    restartFromPreRoll,
    /// Release held notes on wrap, preserve effect tails, then continue at loop start.
    carryEffectTails,
};

struct LoopRegion {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{}; // half-open; must be greater than startFrame
    LoopMode mode{LoopMode::restartFromPreRoll};
};

struct ParameterHandle {
    std::uint32_t value{~std::uint32_t{0}};
    [[nodiscard]] explicit operator bool() const noexcept { return value != ~std::uint32_t{0}; }
};

struct TapHandle {
    std::uint32_t value{~std::uint32_t{0}};
    [[nodiscard]] explicit operator bool() const noexcept { return value != ~std::uint32_t{0}; }
};
struct TrackHandle {
    std::uint32_t value{~std::uint32_t{0}};
    [[nodiscard]] explicit operator bool() const noexcept { return value != ~std::uint32_t{0}; }
};
struct DeviceHandle {
    std::uint32_t value{~std::uint32_t{0}};
    [[nodiscard]] explicit operator bool() const noexcept { return value != ~std::uint32_t{0}; }
};

struct ProbeHandle {
    std::uint32_t value{~std::uint32_t{0}};
    [[nodiscard]] explicit operator bool() const noexcept { return value != ~std::uint32_t{0}; }
};

enum class ProbeValueKind : std::uint8_t { stereo, scalar };
enum class ProbeSampleStatus : std::uint8_t {
    available,
    invalidHandle,
    unsubscribed,
    unavailable,
    stale,
};

struct ProbeSample {
    std::uint64_t timelineFrame{};
    std::uint64_t monotonicFrame{};
    Stereo stereo{}; // used when ProbeBlockView::kind == stereo
    float value{};   // scalar units are source-specific (e.g. normalized envelope, dB attenuation)
    std::uint64_t voiceToken{};
    std::uint8_t channel{};
    std::uint8_t pitch{};
    bool active{true}; // inactive voice slot is a valid silent sample, not an unsupported source
    // Tone oscillator/sub/filter audio taps are current-frame, pre-envelope-advance;
    // per-voice envelope values are post-envelope-advance.
};

struct ProbeBlockView {
    std::string_view sourceId;
    ProbeValueKind kind{ProbeValueKind::stereo};
    std::span<const ProbeSample> samples{};
    std::uint64_t firstTimelineFrame{};
    std::uint64_t firstMonotonicFrame{};
    std::uint32_t frameCount{};
    std::uint64_t blockSequence{};
    std::uint64_t droppedFrames{};
    bool subscribed{};
};

/// Latched DSP fault reported without callback-side string formatting.
struct EngineFault {
    DeviceHandle device{};
    std::uint8_t code{}; // numeric EffectFaultCode, zero is never queued
};

/// Process-wide Engine::Impl graph lifecycle totals, including failed compile
/// attempts and retained loop checkpoint graphs. Moves do not affect these counts.
struct EngineGraphLifecycleSnapshot {
    std::uint64_t liveGraphs{};
    std::uint64_t totalCreated{};
    std::uint64_t totalDestroyed{};
};

enum class PerformanceEventKind : std::uint8_t {
    noteOn,
    noteOff,
    sustain,
    allNotesOff,
    controlChange,
    pitchBend,
};


/// A sample-offset event for one render block. `token` is a caller-assigned
/// identity in [1,2^63), paired unchanged across note-on/off; Engine sets the
/// high bit internally for live voices, while arrangement tokens stay in the low-bit namespace.
/// Same-offset controls/off precede on; `sequence` preserves ordering within that priority.
/// Sustain `controlValue` and note-on `velocity` are normalized [0,1].
struct PerformanceEvent {
    std::uint32_t frameOffset{};
    TrackHandle track{};
    std::uint64_t token{};
    std::uint64_t sequence{}; // deterministic same-offset ordering; identity is `token`
    PerformanceEventKind kind{PerformanceEventKind::noteOn};
    std::uint8_t channel{}; // MIDI 1.0 channel, 0..15
    std::uint8_t pitch{};   // MIDI key, 0..127
    float velocity{};
    float controlValue{};
    std::uint8_t controller{}; // 7-bit MIDI CC number; zero for pitch bend
    std::uint16_t value{}; // 7-bit CC value or raw 14-bit pitch bend
};


/// One fully expanded Pattern/Clip note, including clipped repetitions.
struct ScheduledNote {
    std::string trackId;
    std::string clipId;
    std::string patternId;
    std::string noteId;
    std::uint64_t repetition{};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{}; // half-open
    long double startQuarter{};
    long double endQuarter{};
    std::uint64_t token{};
    std::uint8_t channel{};
    std::uint8_t pitch{};
    double cents{};
    double velocity{};
};
/// One fully expanded Pattern/Clip channel control, ordered by frame then source
/// point order. `value` is 7-bit for CC or unsigned 14-bit for pitch bend.
struct ScheduledMidiControl {
    std::string trackId;
    std::uint64_t frame{};
    long double quarter{};
    MidiControlKind kind{MidiControlKind::controlChange};
    std::uint8_t channel{};
    std::uint8_t controller{}; // zero for pitch bend
    std::uint16_t value{};
};


/// Non-owning compiled schedule view; all spans remain valid for Engine lifetime.
struct EngineScheduleView {
    std::span<const ScheduledNote> notes{};
    std::span<const TempoPoint> tempoMap{};
    std::span<const TimeSignaturePoint> timeSignatures{};
    std::span<const ScheduledMidiControl> midiControls{};
};
/// Immutable, value-owned topology/configuration snapshot for control-thread
/// compatibility planning. It contains no PCM pointers or mutable voice state.
struct EnginePerformanceStateAssetMetadata {
    std::string id;
    std::string contentHash;
    std::uint32_t sampleRate{};
    std::uint64_t frames{};
};
struct EnginePerformanceStateDeviceMetadata {
    std::size_t trackIndex{};
    std::size_t deviceIndex{};
    Device model;
    std::vector<EnginePerformanceStateAssetMetadata> assets;
};
struct EnginePerformanceStateTrackMetadata {
    Track model;
    bool hasSmallStateEffect{};
    bool hasUnsupportedStatefulEffect{};
    bool smallStateTransferEligible{};
};
struct EnginePerformanceStateMetadata {
    std::uint64_t graphIdentity{};
    std::uint32_t sampleRate{};
    std::uint64_t seed{};
    std::vector<std::string> trackIds; // Runtime track order; device trackIndex refers here.
    std::vector<TrackKind> trackKinds; // Parallel to trackIds; used to reject identity/type changes.
    std::vector<EnginePerformanceStateTrackMetadata> tracks;
    std::vector<TempoPoint> tempoMap;
    std::vector<TimeSignaturePoint> timeSignatureMap;
    std::vector<EnginePerformanceStateDeviceMetadata> devices; // Runtime device order.
};

/// Compiled, isolated execution state. Construction/compile, seek and graph
/// preparation are control-thread operations. render() is bounded, planar and
/// performs no allocation, locking, I/O or shared ownership operations.
class Engine final {
public:
    [[nodiscard]] static std::unique_ptr<Engine> compile(
        const Project& project,
        EngineConfig config = {},
        const EngineCompileOptions& options = {},
        std::string* error = nullptr);

    /// Consistent process-wide Impl graph counters; never read/updated in render().
    [[nodiscard]] static EngineGraphLifecycleSnapshot
    process_graph_lifecycle_snapshot() noexcept;

    ~Engine();
    Engine(Engine&&) noexcept;
    Engine& operator=(Engine&&) noexcept;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// Writes the next `frames` planar float samples. Invalid calls do not advance time.
    [[nodiscard]] bool render(float* left, float* right, std::uint32_t frames) noexcept;
    /// Same as render(), with at most performanceEventCapacity block-relative events.
    /// Events must have frameOffset < frames; invalid/oversized blocks are rejected intact.
    [[nodiscard]] bool render(float* left, float* right, std::uint32_t frames,
                              std::span<const PerformanceEvent> events) noexcept;
    /// Render current voices/effects without dispatching scheduled events or advancing
    /// arrangement time. This Engine instance renders every active voice it contains:
    /// use a separately compiled instance, never passed to render(), for live-only
    /// paused monitoring. After stop(true), call this on the arrangement instance to
    /// render its intentional released-voice/effect tails.
    [[nodiscard]] bool render_monitor(float* left, float* right, std::uint32_t frames,
                                      std::span<const PerformanceEvent> events = {}) noexcept;
    [[nodiscard]] bool reset() noexcept;
    /// Exact state reconstruction from frame zero; may be expensive for distant seeks.
    [[nodiscard]] bool seek(std::uint64_t absoluteFrame) noexcept;
    /// Control-thread operation: prepares an exact checkpoint off-callback.
    [[nodiscard]] bool set_loop(LoopRegion loop) noexcept;
    /// Stop scheduling notes/clips and release voices; effects may tail if true.
    void stop(bool preserveEffectTails = true) noexcept;
    void clear_loop() noexcept;

    /// Timeline frame (wraps at loop boundaries); exact project sample position.
    [[nodiscard]] std::uint64_t frame_position() const noexcept;
    /// Monotonic output frame for live controls; never rewinds on seek, reset or loop wraps.
    [[nodiscard]] std::uint64_t monotonic_frame_position() const noexcept;
    [[nodiscard]] std::uint32_t sample_rate() const noexcept;
    [[nodiscard]] std::uint32_t max_frames() const noexcept;
    /// Map a rational quarter-note position through the compiled tempo map.
    [[nodiscard]] std::uint64_t frame_at(const MusicalTime& time) const;
    /// Resolve stable track ID to an instance-local handle off the audio callback.
    [[nodiscard]] TrackHandle find_track(std::string_view trackId) const noexcept;
    /// Release high-bit live-performance voices, sustain, and channel controls on this track.
    /// Call at a graph-adoption boundary; does not render or advance either clock.
    [[nodiscard]] bool release_live_performance_for_track(TrackHandle track) noexcept;
    /// True at a quiescent block boundary for held/sustained live input or any
    /// still-active high-bit live voice, including a released tail.
    [[nodiscard]] bool has_live_performance_for_track(TrackHandle track) const noexcept;
    [[nodiscard]] DeviceHandle find_device(std::string_view deviceId) const noexcept;
    [[nodiscard]] std::string_view device_id(DeviceHandle handle) const noexcept;
    /// Drain one preallocated callback-to-control diagnostic record.
    [[nodiscard]] bool consume_fault(EngineFault& fault) noexcept;
    [[nodiscard]] std::uint64_t dropped_faults() const noexcept;
    /// Count live note-on events dropped at the fixed active-token capacity.
    [[nodiscard]] std::uint64_t dropped_performance_starts() const noexcept;
    /// Canonical expanded arrangement schedule and its timing maps, valid for Engine lifetime.
    [[nodiscard]] EngineScheduleView schedule() const noexcept;
    /// Control-thread immutable compatibility snapshot; contains no PCM pointers or mutable DSP state.
    [[nodiscard]] EnginePerformanceStateMetadata performance_state_metadata() const;
    /// Prepare a candidate-side per-track/device transfer plan from pinned value metadata.
    /// Control-thread only; may allocate. Does not inspect a mutable source Engine.
    [[nodiscard]] bool prepare_live_performance_state_transfer_from(
        const EnginePerformanceStateMetadata& source);
    /// Read-only block-boundary preflight. False means the candidate is untouched;
    /// an idle mono/legato node does not block unrelated voices.
    [[nodiscard]] bool can_apply_live_performance_state_transfer_from(
        const Engine& source) const noexcept;
    /// Apply a prepared transfer at the block boundary while `source` is quiescent.
    /// Copies high-bit live Synth voices/tokens/sustain and only proven-identical,
    /// isolated track-local Envelope/Filter state. Arrangement preroll, other FX,
    /// target parameters and clocks stay unchanged. Same source/frame retry is a no-op.
    [[nodiscard]] bool apply_live_performance_state_transfer_from(
        const Engine& source) noexcept;

    /// Resolve stable device ID + local parameter key outside the callback.
    [[nodiscard]] ParameterHandle find_parameter(std::string_view deviceId,
                                                std::string_view key) const noexcept;
    /// Queue a sample-timed live change in monotonic output-frame time. Single
    /// producer / render consumer; arbitrary timestamps are sorted in a fixed
    /// capacity pending buffer so far-future events do not block earlier controls.
    [[nodiscard]] bool enqueue_parameter(ParameterHandle handle, std::uint64_t frame,
                                         double value) noexcept;
    /// Clear a live gesture override at a monotonic output frame; automation resumes
    /// on that sample. Older queued values for this handle are invalidated.
    [[nodiscard]] bool enqueue_release_override(ParameterHandle handle,
                                                std::uint64_t monotonicFrame) noexcept;
    /// Update the durable runtime base at the output frame and release any gesture
    /// override. Automation/modulation still take precedence where they are active.
    [[nodiscard]] bool enqueue_base_parameter(ParameterHandle handle,
                                              std::uint64_t monotonicFrame,
                                              double value) noexcept;
    /// Latest unsmoothed target after automation/modulation, and latest source
    /// follower level (0..1), for test/inspection outside render().
    [[nodiscard]] double parameter_target(ParameterHandle handle) const noexcept;
    [[nodiscard]] double parameter_base_value(ParameterHandle handle) const noexcept;
    [[nodiscard]] double modulation_source_value(std::string_view sourceDeviceId) const noexcept;
    [[nodiscard]] double modulation_source_value(std::string_view sourceDeviceId,
                                                 std::string_view sourcePort) const noexcept;

    /// Resolve track or device ID. Returned latest-block view remains valid until
    /// the next render(), reset() or seek(); invalid handles return an empty span.
    /// Tap aliases: track ID = post-fader; `<trackId>/dry` = before first FX;
    /// `<trackId>/pre` = post-chain/pre-fader; device ID = post-device;
    /// `<deviceId>/dry` = device input; `master` = master post-fader.
    [[nodiscard]] TapHandle find_tap(std::string_view nodeId) const noexcept;
    [[nodiscard]] std::span<const Stereo> tap_buffer(TapHandle handle) const noexcept;

    /// Internal sample probes. Predeclare source IDs in compile options; unsupported
    /// paths are queryable with probe_supported() and rejected at compile, not zeroed.
    /// Subscriptions are numeric, allocation-free, and take effect at block boundaries.
    [[nodiscard]] bool probe_supported(std::string_view sourceId) const noexcept;
    [[nodiscard]] ProbeHandle find_probe(std::string_view sourceId) const noexcept;
    [[nodiscard]] bool subscribe_probe(ProbeHandle handle) noexcept;
    [[nodiscard]] bool unsubscribe_probe(ProbeHandle handle) noexcept;
    /// Last captured block; spans remain valid until next render/reset/seek.
    /// Read/copy after render returns on the owning thread, never concurrently with render.
    [[nodiscard]] ProbeBlockView probe_buffer(ProbeHandle handle) const noexcept;
    /// Copy one exact sample from the latest captured block by monotonic frame.
    /// stale means the requested frame is no longer in the last block.
    [[nodiscard]] ProbeSampleStatus probe_sample(ProbeHandle handle,
                                                 std::uint64_t monotonicFrame,
                                                 ProbeSample& sample) const noexcept;

private:
    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
