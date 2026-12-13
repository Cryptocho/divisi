#pragma once

#include <divisi/engine.hpp>
#include <divisi/model.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace divisi {

/// Interleaved stereo audio. `sampleRate` describes samples; source metadata is
/// retained separately. Rate conversion uses deterministic linear interpolation.
struct AudioBuffer {
    std::uint32_t sampleRate{0};
    std::vector<Stereo> samples;
    /// Original file metadata, before source trimming or rate conversion.
    std::uint32_t sourceSampleRate{0};
    std::uint16_t sourceChannels{0};
    std::uint64_t sourceFrames{0};
};

struct DecodeOptions {
    /// Inclusive source-frame start and exclusive source-frame end.
    std::uint64_t sourceStartFrame{0};
    std::optional<std::uint64_t> sourceEndFrame{};
    /// Zero preserves the file's rate; otherwise resample to this rate.
    std::uint32_t targetSampleRate{0};
    /// Bound both retained source data and output frames. A zero limit is invalid.
    std::uint64_t maxFrames{50'000'000};
};


struct MediaError {
    enum class Code {
        invalid_argument,
        unsupported_format,
        io_error,
        corrupt_file,
        frame_limit,
        write_limit,
        already_exists,
        cancelled,
        graph_error,
        unknown_tap,
    } code{Code::io_error};
    std::string message;
};

template <class T>
using MediaResult = std::expected<T, MediaError>;
struct AssetLoadOptions {
    /// Zero preserves each asset's native rate; otherwise resample all to this rate.
    std::uint32_t targetSampleRate{0};
    std::uint64_t maxFramesPerAsset{50'000'000};
    std::uint64_t maxTotalFrames{100'000'000};
    /// Only set after the caller has explicitly authorized external asset access.
    bool allowExternalAssets{false};
};

using DecodedAssets = std::unordered_map<std::string, AudioBuffer>;

/// Resolve each Asset.uri against an existing absolute project root, decode it,
/// and index by stable Asset::id. Paths escaping the canonical root are denied
/// unless `allowExternalAssets` is explicitly enabled.
[[nodiscard]] MediaResult<DecodedAssets> load_project_assets(
    const Project& project, const std::filesystem::path& projectRoot,
    const AssetLoadOptions& options = {});

/// Views keep the asset ID and sample pointers; do not mutate or destroy `assets`
/// until every Engine compiled with the returned views has been destroyed.
[[nodiscard]] std::vector<AudioAssetView> make_audio_asset_views(
    const DecodedAssets& assets);

/// Decode PCM/float audio through libsndfile. Mono is duplicated to stereo;
/// stereo is preserved; files with more than two channels are rejected rather
/// than being downmixed with an ambiguous channel-layout assumption. Trimming
/// uses source frames in [start,end); rate conversion uses linear interpolation.
[[nodiscard]] MediaResult<AudioBuffer> decode_audio_file(
    const std::filesystem::path& path, const DecodeOptions& options = {});

enum class WavEncoding { pcm16, pcm24, pcm32, float32 };

struct WavOptions {
    std::uint32_t sampleRate{48'000};
    WavEncoding encoding{WavEncoding::float32};
    /// Hard upper bound; writes beyond it fail without extending the file.
    std::uint64_t maxFrames{0};
    /// Exclusive-create output by default; true explicitly permits truncation.
    bool overwrite{false};
};

struct AudioStats {
    std::uint64_t frames{0};
    double rms{0.0};
    double peak{0.0};
};

/// Streaming, bounded stereo WAV writer. It owns its file and is deliberately
/// not usable from a realtime callback. Call close() to observe finalization errors.
class WavWriter {
public:
    WavWriter() noexcept = default;
    ~WavWriter();
    WavWriter(WavWriter&&) noexcept;
    WavWriter& operator=(WavWriter&&) noexcept;
    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    [[nodiscard]] static MediaResult<WavWriter> open(
        const std::filesystem::path& path, const WavOptions& options);
    [[nodiscard]] MediaResult<void> write(std::span<const Stereo> frames);
    [[nodiscard]] MediaResult<void> close();
    [[nodiscard]] std::uint64_t frames_written() const noexcept;
    [[nodiscard]] const AudioStats& stats() const noexcept;
    [[nodiscard]] std::uint32_t sample_rate() const noexcept;

private:
    struct Impl;
    explicit WavWriter(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

/// Convenience bounded one-shot WAV export; default output is stereo float32.
[[nodiscard]] MediaResult<AudioStats> write_wav(
    const std::filesystem::path& path, std::span<const Stereo> samples,
    std::uint32_t sampleRate = 48'000,
    WavEncoding encoding = WavEncoding::float32);

/// Offline render window uses absolute project frames [startFrame,endFrame).
/// The driver reconstructs exact state from frame zero and renders/discards
/// pre-roll in bounded blocks; it clears any Engine loop for this linear range.
struct OfflineRenderOptions {
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    std::uint32_t blockFrames{512};
    bool captureSamples{false};
    std::vector<std::string> captureTaps;
    std::uint64_t maxCaptureFrames{50'000'000};
    std::stop_token stopToken{};
};

struct OfflineRenderResult {
    AudioStats stats;
    std::uint64_t preRollFrames{0};
    bool cancelled{false};
    std::vector<Stereo> samples;
    std::unordered_map<std::string, std::vector<Stereo>> taps;
};

/// Render without duplicating Graph scheduling/DSP. Cancellation is checked
/// between bounded Engine blocks; a cancelled render returns valid partial stats.
[[nodiscard]] MediaResult<OfflineRenderResult> render_offline(
    Engine& engine, const OfflineRenderOptions& options,
    WavWriter* writer = nullptr);
/// Writes to a unique sibling temporary and atomically publishes without replace
/// only after a successful close and non-cancelled render.
[[nodiscard]] MediaResult<OfflineRenderResult> render_to_wav(
    Engine& engine, const OfflineRenderOptions& options,
    const std::filesystem::path& path,
    WavEncoding encoding = WavEncoding::float32);

} // namespace divisi
