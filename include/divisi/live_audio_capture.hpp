#pragma once

#include <divisi/audio_take.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {
namespace detail { class LiveAudioCaptureTestAccess; }

enum class LiveAudioCaptureState : std::uint8_t {
    idle,
    connecting,
    waitingForTransport,
    recording,
    stopping,
    complete,
    interrupted,
    failed
};
enum class LiveAudioCaptureWait : std::uint8_t { none, source, transport };

/// A route's channels are zero-based physical indices on the selected source.
struct LiveAudioCaptureRoute {
    std::string trackId;
    std::uint32_t leftSourceChannel{};
    std::optional<std::uint32_t> rightSourceChannel;
};

/// One explicit, finite live audio recording command. The controller derives the
/// minimum physical-channel union and remaps these routes to recorder input planes.
/// `take.routes` must be empty; all other identity/range/clock fields are frozen.
struct LiveAudioCaptureRequest {
    AudioTakeRequest take;
    std::vector<LiveAudioCaptureRoute> routes;
    std::uint64_t graphRequest{};
    /// A source that stops delivering blocks is interrupted after this bounded silence.
    std::chrono::milliseconds callbackTimeout{750};
    std::chrono::milliseconds sourcePrimeTimeout{10'000};
};

struct LiveAudioCaptureStatus {
    LiveAudioCaptureState state{LiveAudioCaptureState::idle};
    LiveAudioCaptureWait waitingFor{LiveAudioCaptureWait::none};
    AudioInputState inputState{AudioInputState::stopped};
    AudioTakeReason reason{AudioTakeReason::none};
    std::uint64_t graphRequest{};
    std::uint32_t outputClockId{};
    std::uint32_t inputClockId{};
    bool commonClockObserved{};
    bool sourcePrimed{};
    bool transportObserved{};
    std::uint64_t inputCallbacks{};
    std::uint64_t inputFrames{};
    std::string message;
    AudioTakeReport take;
};

/// Explicit local PipeWire input capture coordinated with real Live output anchors.
/// No input is enumerated/opened before begin(), and all persisted frames are limited
/// to the AudioTakeRequest's half-open project-frame interval.
class LiveAudioCapture final {
public:
    LiveAudioCapture();
    ~LiveAudioCapture();
    LiveAudioCapture(const LiveAudioCapture&) = delete;
    LiveAudioCapture& operator=(const LiveAudioCapture&) = delete;
    LiveAudioCapture(LiveAudioCapture&&) = delete;
    LiveAudioCapture& operator=(LiveAudioCapture&&) = delete;

    /// Starts one explicitly selected source and prepares private take storage.
    /// `project` and `storage` must remain alive until drain() returns.
    [[nodiscard]] bool begin(const LiveAudioCaptureRequest& request,
                             const Project& project,
                             AudioTakeStorage& storage,
                             std::string& error);

    /// Requests an exclusive end boundary. The default is the latest confirmed input
    /// project frame after the single configured placement-delay compensation.
    [[nodiscard]] bool stop(std::optional<std::uint64_t> stopFrame = std::nullopt) noexcept;
    /// Immediately rejects new input and preserves a recoverable partial take.
    void interrupt(AudioTakeReason reason = AudioTakeReason::cancelled) noexcept;

    [[nodiscard]] LiveAudioCaptureStatus poll() const;
    /// Quiesces source/output callback references, joins the bounded watcher, and
    /// drains the recorder worker. Never call from an audio callback.
    [[nodiscard]] AudioTakeReport drain();

    [[nodiscard]] static std::vector<AudioTakeReport> recover(
        AudioTakeStorage& storage, std::string_view projectId, std::string& error);

    /// Called exactly once per actual native output callback. This method is RT-safe:
    /// it publishes only valid real graph anchors, never starts/stops streams, and
    /// never allocates, locks, logs, or blocks.
    void on_output(const AudioCycle& cycle,
                   std::uint64_t timelineStart,
                   std::uint32_t frames,
                   std::uint64_t graphRequest,
                   bool playing,
                   bool loopActive,
                   bool audition,
                   bool graphValid,
                   bool renderSucceeded) noexcept;

private:
    [[nodiscard]] bool begin_internal(const LiveAudioCaptureRequest& request,
                                      const Project& project,
                                      AudioTakeStorage& storage,
                                      std::string& error,
                                      bool startNativeInput);
    friend class detail::LiveAudioCaptureTestAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace detail {
/// Deterministic unit-test seam. Integration tests must exercise the real PipeWire
/// input and native output callbacks instead of this synthetic input entry point.
class LiveAudioCaptureTestAccess final {
public:
    static bool begin(LiveAudioCapture& capture,
                      const LiveAudioCaptureRequest& request,
                      const Project& project,
                      AudioTakeStorage& storage,
                      std::string& error);
    static bool input(LiveAudioCapture& capture, const AudioInputBlock& block) noexcept;
    /// Holds the same output-reader reference as an entered callback, for a
    /// deterministic stop/interleaving regression.
    static bool hold_output_reader(LiveAudioCapture& capture) noexcept;
    static void process_output_for_held_reader(
        LiveAudioCapture& capture, const AudioCycle& cycle,
        std::uint64_t timelineStart, std::uint32_t frames,
        std::uint64_t graphRequest, bool playing, bool loopActive,
        bool audition, bool graphValid, bool renderSucceeded) noexcept;
    static void release_output_reader(LiveAudioCapture& capture) noexcept;
    static bool output_sealed(const LiveAudioCapture& capture) noexcept;
    static bool stop_boundary_valid(const LiveAudioCapture& capture) noexcept;
};
} // namespace detail

} // namespace divisi
