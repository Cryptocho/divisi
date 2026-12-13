#pragma once

#include <divisi/engine.hpp>
#include <divisi/pipewire.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

inline constexpr std::uint64_t liveFrameNow = ~std::uint64_t{0};

/// Compile policy for immutable project snapshots. `assetOwner` retains all PCM
/// referenced by `assets` for the lifetime of active and retired graphs.
struct LiveCompileOptions {
    EngineConfig engine{};
    std::vector<std::string> soloTrackIds;
    std::vector<std::string> mutedTrackIds;
    bool includeReferenceTracks{false};
    std::vector<AudioAssetView> assets;
    std::shared_ptr<const void> assetOwner;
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

struct LiveTransportSnapshot {
    enum class State : std::uint8_t { stopped, playing, paused } state{State::stopped};
    std::uint64_t timelineFrame{};
    std::uint64_t monotonicFrame{};
    std::optional<LoopRegion> loop;
};

struct LiveGraphStatus {
    bool compiling{};
    std::uint64_t request{};
    std::uint64_t activeRequest{};
    std::string requestedBranch;
    std::string requestedRevision;
    std::string activeBranch;
    std::string activeRevision;
    std::string error;
};

struct LiveModulationSourceSnapshot {
    std::string sourceDeviceId;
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
};

struct LiveStats {
    std::uint64_t renderedCallbacks{};
    std::uint64_t renderedFrames{};
    std::uint64_t rejectedAgentEvents{};
    std::uint64_t droppedManualEvents{};
    std::uint64_t graphAdoptions{};
    std::uint64_t renderFailures{};
    PipeWireStats pipewire{};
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
    virtual bool submit_agent_parameter(const LiveParameterGesture& event) noexcept = 0;
    /// Install a strictly newer per-target epoch and reject all older queued Agent writes.
    virtual bool invalidate_agent_target(const LiveParameterTarget& target,
                                         std::uint64_t generation) noexcept = 0;
};

/// Native PipeWire-backed real-time playback with the same standalone process()
/// path used by tests. Graph compile/pre-roll happens on a worker; adoption and
/// retirement happen at block boundaries without locks or destruction in audio.
class LiveRuntime final : public LiveSink {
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
    bool submit_agent_parameter(const LiveParameterGesture& event) noexcept override;
    bool invalidate_agent_target(const LiveParameterTarget& target,
                                 std::uint64_t generation) noexcept override;
    [[nodiscard]] std::uint64_t target_generation(const LiveParameterTarget& target) const noexcept;

    /// Transport calls enqueue bounded commands; seek and loop preparation are
    /// asynchronous graph work and become active at a safe block boundary.
    bool play() noexcept;
    bool pause() noexcept;
    bool stop(bool preserveEffectTails = true) noexcept;
    /// Seek reconstructs notes, automation, modulation and FX state on the worker
    /// and publishes it at a safe block boundary.
    bool seek(std::uint64_t timelineFrame) noexcept;
    bool set_loop(LoopRegion loop) noexcept;
    bool clear_loop() noexcept;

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
    [[nodiscard]] std::string pipewire_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
