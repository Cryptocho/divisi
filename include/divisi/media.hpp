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

/// Interleaved stereo audio; `sampleRate` describes `samples` and source metadata
/// preserves original frame/rate indexing even when a derived buffer is resampled.
struct AudioBuffer {
    std::uint32_t sampleRate{0};
    std::vector<Stereo> samples;
    /// Original file metadata, before source trimming or rate conversion.
    std::uint32_t sourceSampleRate{0};
    std::uint16_t sourceChannels{0};
    std::uint64_t sourceFrames{0};
    std::uint64_t sourceStartFrame{0};
    /// Exclusive original source frame end after trimming.
    std::uint64_t sourceEndFrame{0};
};

struct DecodeOptions {
    /// Inclusive source-frame start and exclusive source-frame end.
    std::uint64_t sourceStartFrame{0};
    std::optional<std::uint64_t> sourceEndFrame{};
    /// Zero preserves the file's rate; nonzero explicitly resamples decoded output.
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
        sink_error,
    } code{Code::io_error};
    std::string message;
};

template <class T>
using MediaResult = std::expected<T, MediaError>;
struct AssetLoadOptions {
    /// Zero preserves each asset's original rate and frame indexing; nonzero is explicit resampling.
    std::uint32_t targetSampleRate{0};
    std::uint64_t maxFramesPerAsset{50'000'000};
    std::uint64_t maxTotalFrames{100'000'000};
    /// Only set after the caller has explicitly authorized external asset access.
    bool allowExternalAssets{false};
};

using DecodedAssets = std::unordered_map<std::string, AudioBuffer>;

/// Render view for the eligible non-reference graph. `project` is populated only
/// when reference tracks need graph projection; dependency/provenance lists are
/// always present and avoid loading unrelated stale assets.
struct NonReferenceAudioProjection {
    std::optional<Project> project;
    std::vector<Asset> assets;
    std::vector<std::string> deviceIds;
};

[[nodiscard]] NonReferenceAudioProjection
make_non_reference_audio_projection(const Project& project);

/// Decode a selected asset set under the same root/path/hash/security checks as
/// project loading. Useful when rendering a graph projection.
[[nodiscard]] MediaResult<DecodedAssets> load_project_assets(
    std::span<const Asset> assets, const std::filesystem::path& projectRoot,
    const AssetLoadOptions& options = {});

/// Resolve each Asset.uri against an existing absolute project root, decode it,
/// and index by stable Asset::id. Non-empty contentHash must be Journal's bare
/// lowercase 64-hex SHA-256 and is verified before decode; empty legacy hashes
/// remain unverified. Escaping paths/symlinks are denied unless external access
/// is explicitly authorized.
[[nodiscard]] MediaResult<DecodedAssets> load_project_assets(
    const Project& project, const std::filesystem::path& projectRoot,
    const AssetLoadOptions& options = {});

/// Views use each buffer's current sample rate; project loading defaults to the
/// original source rate so sample-frame clip/pad offsets remain source-relative.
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

struct WaveformBucket {
    std::uint64_t startFrame{0};
    std::uint64_t frames{0};
    float minLeft{0.0F};
    float maxLeft{0.0F};
    float minRight{0.0F};
    float maxRight{0.0F};
};

struct WaveformLevel {
    std::uint64_t framesPerBucket{0};
    std::vector<WaveformBucket> buckets;
};

struct WaveformPyramid {
    std::vector<WaveformLevel> levels;
};

/// Build CPU waveform extrema levels. Level zero uses baseFramesPerBucket;
/// higher levels merge adjacent buckets. Empty input produces no levels.
[[nodiscard]] MediaResult<WaveformPyramid> make_waveform_pyramid(
    std::span<const Stereo> samples, std::uint32_t baseFramesPerBucket = 256,
    std::uint32_t maxLevels = 0);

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

/// Tail treatment after the selected [startFrame,endFrame) has been rendered.
enum class TailMode { none, fixed, threshold };

struct TailOptions {
    TailMode mode{TailMode::none};
    /// Exact tail length for fixed mode; legacy threshold minimum if minimumFrames is zero.
    std::uint64_t fixedFrames{0};
    /// Peak threshold in dBFS for threshold mode, checked against master output.
    double thresholdDbfs{-60.0};
    /// Hard tail limit for threshold mode.
    std::uint64_t maxFrames{0};
    /// Consecutive master samples whose absolute peak is under threshold.
    std::uint64_t quietFrames{4'800};
    /// Minimum frame count before a threshold tail may stop (zero allows early cutoff).
    std::uint64_t minimumFrames{0};
};
/// Offline render uses absolute project frames [startFrame,endFrame). It prepares
/// a finite [0,endFrame) input fence before blockwise, cancellable pre-roll from zero.
struct OfflineRenderOptions {
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    std::uint32_t blockFrames{512};
    bool captureSamples{false};
    std::vector<std::string> captureTaps;
    std::uint64_t maxCaptureFrames{50'000'000};
    std::stop_token stopToken{};
    /// Tap IDs delivered blockwise to `OfflineRenderCallbacks::onBlock`; not retained.
    std::vector<std::string> streamTaps;
    TailOptions tail{};
};


struct OfflineTapBlock {
    std::string_view id;
    std::span<const Stereo> samples;
};

struct OfflineBlockView {
    /// Monotonic frame offset starting at selection frame zero and continuing through tail.
    std::uint64_t outputFrame{0};
    /// Project frame represented by this block; held at endFrame during the tail.
    std::uint64_t projectFrame{0};
    bool tail{false};
    std::span<const Stereo> master;
    std::span<const OfflineTapBlock> taps;
};

struct OfflineProgress {
    std::uint64_t preRollFrames{0};
    std::uint64_t renderedFrames{0};
    /// Expected output bound; threshold tails use their maxFrames bound.
    std::uint64_t totalFrames{0};
    bool tail{false};
};

using OfflineBlockSink = MediaResult<void> (*)(void*, const OfflineBlockView&);
using OfflineProgressSink = void (*)(void*, const OfflineProgress&);

struct OfflineRenderCallbacks {
    void* context{nullptr};
    OfflineBlockSink onBlock{nullptr};
    OfflineProgressSink onProgress{nullptr};
};

/// Stats span selected output plus tail; captured buffers exclude pre-roll.
struct OfflineRenderResult {
    AudioStats stats;
    std::uint64_t preRollFrames{0};
    bool cancelled{false};
    std::vector<Stereo> samples;
    std::unordered_map<std::string, std::vector<Stereo>> taps;
    std::uint64_t selectedFrames{0};
    std::uint64_t tailFrames{0};
    bool tailLimitReached{false};
    AudioStats tailStats{};
    /// Intrinsic graph delay already compensated in rendered PCM and taps.
    std::uint32_t delayCompensationFrames{0};
};

/// Render through the shared Graph Engine. Cancellation is checked between blocks;
/// finite [0,endFrame) fencing precedes cancellable pre-roll to startFrame.
/// onBlock sees aligned master/taps for selected/tail output, not pre-roll.
/// Block spans expire on callback return; caller-owned sink files must be staged
/// and discarded on errors/cancellation. Progress includes discarded pre-roll.
[[nodiscard]] MediaResult<OfflineRenderResult> render_offline(
    Engine& engine, const OfflineRenderOptions& options,
    WavWriter* masterWriter = nullptr,
    const OfflineRenderCallbacks& callbacks = {});
/// Publishes through a unique sibling temporary only after successful close and
/// a non-cancelled render; existing target paths are never replaced.
/// Only this master target is published atomically; callback-owned outputs require staging.
[[nodiscard]] MediaResult<OfflineRenderResult> render_to_wav(
    Engine& engine, const OfflineRenderOptions& options,
    const std::filesystem::path& path,
    WavEncoding encoding = WavEncoding::float32,
    const OfflineRenderCallbacks& callbacks = {});

} // namespace divisi
