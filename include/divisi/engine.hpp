#pragma once

#include <divisi/model.hpp>
#include <divisi/types.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace divisi {

struct EngineConfig {
    double sampleRate{48000.0};
    std::uint32_t maxFrames{1024};
    std::uint64_t seed{0xD1A1515EEDULL};
    std::uint32_t controlEventCapacity{4096};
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

    ~Engine();
    Engine(Engine&&) noexcept;
    Engine& operator=(Engine&&) noexcept;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// Writes the next `frames` planar float samples. Returns false for invalid
    /// pointers or frames > config.maxFrames; invalid calls do not advance time.
    [[nodiscard]] bool render(float* left, float* right, std::uint32_t frames) noexcept;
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

    /// Resolve track or device ID. Returned latest-block view remains valid until
    /// the next render(), reset() or seek(); invalid handles return an empty span.
    [[nodiscard]] TapHandle find_tap(std::string_view nodeId) const noexcept;
    [[nodiscard]] std::span<const Stereo> tap_buffer(TapHandle handle) const noexcept;

private:
    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
