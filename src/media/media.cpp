#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <divisi/media.hpp>

#include <sndfile.h>

#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <system_error>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

namespace divisi {
namespace {

MediaError make_error(MediaError::Code code, std::string message) {
    return MediaError{code, std::move(message)};
}

std::string sndfile_message(SNDFILE* file, const std::filesystem::path& path) {
    const char* detail = sf_strerror(file);
    std::string message = path.string();
    message += ": ";
    message += detail != nullptr ? detail : "unknown libsndfile error";
    return message;
}

bool valid_sample_rate(std::uint32_t rate) {
    return rate > 0 && rate <= static_cast<std::uint32_t>(std::numeric_limits<int>::max());
}

int wav_subtype(WavEncoding encoding) {
    switch (encoding) {
    case WavEncoding::pcm16: return SF_FORMAT_PCM_16;
    case WavEncoding::pcm24: return SF_FORMAT_PCM_24;
    case WavEncoding::pcm32: return SF_FORMAT_PCM_32;
    case WavEncoding::float32: return SF_FORMAT_FLOAT;
    }
    return 0;
}

bool is_integer_encoding(WavEncoding encoding) {
    return encoding != WavEncoding::float32;
}

std::atomic<std::uint64_t> temporaryFileSequence{0};

std::filesystem::path temporary_sibling_path(const std::filesystem::path& target) {
    const std::filesystem::path parent =
        target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    const std::string name = target.filename().string() + ".divisi-tmp-" +
                             std::to_string(static_cast<long long>(::getpid())) + "-" +
                             std::to_string(temporaryFileSequence.fetch_add(
                                 1, std::memory_order_relaxed));
    return parent / name;
}

MediaResult<void> remove_temporary_file(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "could not remove temporary render '" +
                                              path.string() + "': " + error.message()));
    }
    return {};
}

} // namespace

MediaResult<AudioBuffer> decode_audio_file(const std::filesystem::path& path,
                                           const DecodeOptions& options) {
    if (path.empty()) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "audio file path is empty"));
    }
    if (options.maxFrames == 0) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "decode maxFrames must be greater than zero"));
    }

    SF_INFO info{};
    SNDFILE* raw = sf_open(path.c_str(), SFM_READ, &info);
    if (raw == nullptr) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          sndfile_message(nullptr, path)));
    }
    struct FileCloser {
        void operator()(SNDFILE* file) const noexcept { if (file != nullptr) sf_close(file); }
    };
    std::unique_ptr<SNDFILE, FileCloser> file(raw);

    if (info.frames < 0 || info.samplerate <= 0 || info.channels < 1 || info.channels > 2) {
        return std::unexpected(make_error(
            MediaError::Code::unsupported_format,
            "only files with a valid sample rate and one or two channels are supported"));
    }
    const auto sourceRate = static_cast<std::uint32_t>(info.samplerate);
    const auto sourceTotal = static_cast<std::uint64_t>(info.frames);
    const std::uint64_t sourceEnd = options.sourceEndFrame.value_or(sourceTotal);
    if (options.sourceStartFrame > sourceEnd || sourceEnd > sourceTotal) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "source trim must be within the file and use [start,end)"));
    }
    const std::uint64_t sourceFrames = sourceEnd - options.sourceStartFrame;
    if (sourceFrames > options.maxFrames) {
        return std::unexpected(make_error(MediaError::Code::frame_limit,
                                          "trimmed source exceeds decode maxFrames"));
    }
    const std::uint32_t outputRate = options.targetSampleRate == 0
                                         ? sourceRate : options.targetSampleRate;
    if (!valid_sample_rate(outputRate)) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "target sample rate must be positive and representable"));
    }

    std::uint64_t outputFrames = sourceFrames;
    if (outputRate != sourceRate && sourceFrames != 0) {
        const long double scaled = static_cast<long double>(sourceFrames) * outputRate / sourceRate;
        if (scaled > static_cast<long double>(std::numeric_limits<std::uint64_t>::max()) - 0.5L) {
            return std::unexpected(make_error(MediaError::Code::frame_limit,
                                              "resampled audio frame count overflows"));
        }
        outputFrames = static_cast<std::uint64_t>(std::floor(scaled + 0.5L));
        if (outputFrames == 0) outputFrames = 1;
    }
    if (outputFrames > options.maxFrames || outputFrames > std::vector<Stereo>{}.max_size()) {
        return std::unexpected(make_error(MediaError::Code::frame_limit,
                                          "decoded audio exceeds decode maxFrames"));
    }

    AudioBuffer result;
    result.sampleRate = outputRate;
    result.sourceSampleRate = sourceRate;
    result.sourceChannels = static_cast<std::uint16_t>(info.channels);
    result.sourceFrames = sourceTotal;
    if (sourceFrames == 0) return result;
    if (sf_seek(file.get(), static_cast<sf_count_t>(options.sourceStartFrame), SEEK_SET) < 0) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          sndfile_message(file.get(), path)));
    }

    std::vector<Stereo> source(static_cast<std::size_t>(sourceFrames));
    constexpr std::size_t chunkFrames = 4096;
    std::array<float, chunkFrames * 2> interleaved{};
    std::uint64_t offset = 0;
    while (offset < sourceFrames) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(sourceFrames - offset, chunkFrames));
        const sf_count_t got = sf_readf_float(file.get(), interleaved.data(),
                                              static_cast<sf_count_t>(count));
        if (got != static_cast<sf_count_t>(count)) {
            return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                              sndfile_message(file.get(), path)));
        }
        for (std::size_t frame = 0; frame < count; ++frame) {
            const float left = interleaved[frame * static_cast<std::size_t>(info.channels)];
            const float right = info.channels == 1 ? left : interleaved[frame * 2 + 1];
            if (!std::isfinite(left) || !std::isfinite(right)) {
                return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                                  "audio file contains a non-finite sample"));
            }
            source[static_cast<std::size_t>(offset) + frame] = Stereo{left, right};
        }
        offset += count;
    }
    Stereo trailingSample{};
    const bool hasTrailingSample = sourceEnd < sourceTotal;
    if (hasTrailingSample && outputRate != sourceRate) {
        std::array<float, 2> trailing{};
        if (sf_readf_float(file.get(), trailing.data(), 1) != 1) {
            return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                              sndfile_message(file.get(), path)));
        }
        trailingSample.l = trailing[0];
        trailingSample.r = info.channels == 1 ? trailing[0] : trailing[1];
        if (!std::isfinite(trailingSample.l) || !std::isfinite(trailingSample.r)) {
            return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                              "audio file contains a non-finite sample"));
        }
    }

    if (outputRate == sourceRate) {
        result.samples = std::move(source);
        return result;
    }

    result.samples.resize(static_cast<std::size_t>(outputFrames));
    const std::uint64_t lastAvailable = sourceFrames - 1 + (hasTrailingSample ? 1 : 0);
    const auto sampleAt = [&](std::uint64_t frame) {
        return frame < sourceFrames ? source[static_cast<std::size_t>(frame)] : trailingSample;
    };
    for (std::uint64_t out = 0; out < outputFrames; ++out) {
        const long double sourcePosition =
            static_cast<long double>(out) * sourceRate / outputRate;
        const auto first = std::min(static_cast<std::uint64_t>(sourcePosition), lastAvailable);
        const auto second = std::min(first + 1, lastAvailable);
        const float fraction = static_cast<float>(sourcePosition - std::floor(sourcePosition));
        const Stereo a = sampleAt(first);
        const Stereo b = sampleAt(second);
        result.samples[static_cast<std::size_t>(out)] = Stereo{
            a.l + (b.l - a.l) * fraction,
            a.r + (b.r - a.r) * fraction,
        };
    }
    return result;
}

MediaResult<DecodedAssets> load_project_assets(
    const Project& project, const std::filesystem::path& projectRoot,
    const AssetLoadOptions& options) {
    if (!projectRoot.is_absolute() || options.maxFramesPerAsset == 0 ||
        options.maxTotalFrames == 0) {
        return std::unexpected(make_error(
            MediaError::Code::invalid_argument,
            "asset loading requires an absolute project root and positive frame limits"));
    }
    std::error_code filesystemError;
    const std::filesystem::path canonicalRoot =
        std::filesystem::canonical(projectRoot, filesystemError);
    if (filesystemError ||
        !std::filesystem::is_directory(canonicalRoot, filesystemError) || filesystemError) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "project root is not an accessible directory"));
    }
    const auto isWithinRoot = [&canonicalRoot](const std::filesystem::path& candidate) {
        auto rootPart = canonicalRoot.begin();
        auto pathPart = candidate.begin();
        for (; rootPart != canonicalRoot.end(); ++rootPart, ++pathPart) {
            if (pathPart == candidate.end() || *rootPart != *pathPart) return false;
        }
        return true;
    };

    DecodedAssets result;
    result.reserve(project.assets.size());
    std::uint64_t totalFrames = 0;
    for (const Asset& asset : project.assets) {
        if (asset.id.empty() || asset.uri.empty() || result.contains(asset.id)) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "project assets require unique non-empty IDs and non-empty filesystem URIs"));
        }
        const std::filesystem::path uriPath(asset.uri);
        if (!options.allowExternalAssets) {
            for (const auto& component : uriPath) {
                if (component == "..") {
                    return std::unexpected(make_error(
                        MediaError::Code::invalid_argument,
                        "asset '" + asset.id + "' URI may not traverse with '..'"));
                }
            }
        }
        const std::filesystem::path requestedPath =
            uriPath.is_absolute() ? uriPath : canonicalRoot / uriPath;
        const std::filesystem::path filePath =
            std::filesystem::canonical(requestedPath, filesystemError);
        if (filesystemError) {
            return std::unexpected(make_error(
                MediaError::Code::io_error,
                "asset '" + asset.id + "' could not be resolved to an existing file"));
        }
        if (!options.allowExternalAssets && !isWithinRoot(filePath)) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "asset '" + asset.id + "' resolves outside the canonical project root"));
        }
        DecodeOptions decodeOptions;
        decodeOptions.targetSampleRate = options.targetSampleRate;
        decodeOptions.maxFrames = options.maxFramesPerAsset;
        auto decoded = decode_audio_file(filePath, decodeOptions);
        if (!decoded) {
            MediaError error = decoded.error();
            error.message = "asset '" + asset.id + "': " + error.message;
            return std::unexpected(std::move(error));
        }
        if ((asset.sampleRate != 0 && asset.sampleRate != decoded->sourceSampleRate) ||
            (asset.channels != 0 && asset.channels != decoded->sourceChannels) ||
            (asset.frames != 0 && asset.frames != decoded->sourceFrames)) {
            return std::unexpected(make_error(
                MediaError::Code::corrupt_file,
                "asset '" + asset.id + "' metadata does not match the decoded file"));
        }
        const auto frames = static_cast<std::uint64_t>(decoded->samples.size());
        if (frames > options.maxTotalFrames - totalFrames) {
            return std::unexpected(make_error(MediaError::Code::frame_limit,
                                              "decoded assets exceed maxTotalFrames"));
        }
        totalFrames += frames;
        result.emplace(asset.id, std::move(*decoded));
    }
    return result;
}

std::vector<AudioAssetView> make_audio_asset_views(const DecodedAssets& assets) {
    std::vector<AudioAssetView> result;
    result.reserve(assets.size());
    for (const auto& [id, audio] : assets) {
        result.push_back(AudioAssetView{
            id, audio.samples.data(), static_cast<std::uint64_t>(audio.samples.size()),
            audio.sampleRate});
    }
    std::sort(result.begin(), result.end(),
              [](const AudioAssetView& left, const AudioAssetView& right) {
                  return left.assetId < right.assetId;
              });
    return result;
}

/* new-creation descriptor ownership is retained until close() so exclusive
   creation cannot race an sf_open(SFM_WRITE) truncation of a pre-existing path. */
struct WavWriter::Impl {
    SNDFILE* file{};
    int fd{-1};
    std::uint64_t maxFrames{};
    std::uint32_t sampleRate{};
    bool integerEncoding{};
    bool closed{};
    AudioStats stats{};
    double sumSquares{};

    ~Impl() {
        if (file != nullptr) {
            sf_close(file);
            file = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

WavWriter::WavWriter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WavWriter::~WavWriter() = default;
WavWriter::WavWriter(WavWriter&&) noexcept = default;
WavWriter& WavWriter::operator=(WavWriter&&) noexcept = default;

MediaResult<WavWriter> WavWriter::open(const std::filesystem::path& path,
                                        const WavOptions& options) {
    if (path.empty() || !valid_sample_rate(options.sampleRate)) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "WAV path and sample rate must be valid"));
    }
    SF_INFO info{};
    info.samplerate = static_cast<int>(options.sampleRate);
    info.channels = 2;
    info.format = SF_FORMAT_WAV | wav_subtype(options.encoding);
    if (!sf_format_check(&info)) {
        return std::unexpected(make_error(MediaError::Code::unsupported_format,
                                          "requested WAV encoding is unsupported by libsndfile"));
    }

    auto impl = std::make_unique<Impl>();
    int fd = -1;
    SNDFILE* raw = nullptr;
    if (options.overwrite) {
        raw = sf_open(path.c_str(), SFM_WRITE, &info);
    } else {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0) {
            const int openError = errno;
            const auto code = openError == EEXIST ? MediaError::Code::already_exists
                                                   : MediaError::Code::io_error;
            return std::unexpected(make_error(
                code, path.string() + ": " + std::strerror(openError)));
        }
        raw = sf_open_fd(fd, SFM_WRITE, &info, SF_FALSE);
        if (raw == nullptr) {
            const std::string message = sndfile_message(nullptr, path);
            ::close(fd);
            std::error_code removeError;
            std::filesystem::remove(path, removeError);
            return std::unexpected(make_error(MediaError::Code::io_error, message));
        }
    }
    if (raw == nullptr) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          sndfile_message(nullptr, path)));
    }
    impl->file = raw;
    impl->fd = fd;
    impl->maxFrames = options.maxFrames;
    impl->sampleRate = options.sampleRate;
    impl->integerEncoding = is_integer_encoding(options.encoding);
    return WavWriter(std::move(impl));
}

MediaResult<void> WavWriter::write(std::span<const Stereo> frames) {
    if (!impl_ || impl_->file == nullptr || impl_->closed) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "WAV writer is not open"));
    }
    if (frames.size() > impl_->maxFrames - std::min(impl_->maxFrames, impl_->stats.frames)) {
        return std::unexpected(make_error(MediaError::Code::write_limit,
                                          "WAV write exceeds the configured frame limit"));
    }

    constexpr std::size_t chunkFrames = 4096;
    std::array<float, chunkFrames * 2> interleaved{};
    std::size_t offset = 0;
    while (offset < frames.size()) {
        const std::size_t count = std::min(frames.size() - offset, chunkFrames);
        for (std::size_t i = 0; i < count; ++i) {
            float left = frames[offset + i].l;
            float right = frames[offset + i].r;
            if (!std::isfinite(left) || !std::isfinite(right)) {
                return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                                  "WAV samples must be finite"));
            }
            if (impl_->integerEncoding) {
                left = std::clamp(left, -1.0F, 1.0F);
                right = std::clamp(right, -1.0F, 1.0F);
            }
            interleaved[i * 2] = left;
            interleaved[i * 2 + 1] = right;
        }

        std::size_t written = 0;
        while (written < count) {
            const sf_count_t result = sf_writef_float(
                impl_->file, interleaved.data() + written * 2,
                static_cast<sf_count_t>(count - written));
            if (result <= 0) {
                return std::unexpected(make_error(MediaError::Code::io_error,
                                                  "libsndfile failed while writing WAV frames"));
            }
            for (sf_count_t i = 0; i < result; ++i) {
                const double left = interleaved[(written + static_cast<std::size_t>(i)) * 2];
                const double right = interleaved[(written + static_cast<std::size_t>(i)) * 2 + 1];
                impl_->sumSquares += left * left + right * right;
                impl_->stats.peak = std::max(impl_->stats.peak,
                                             std::max(std::abs(left), std::abs(right)));
            }
            written += static_cast<std::size_t>(result);
            impl_->stats.frames += static_cast<std::uint64_t>(result);
        }
        offset += count;
    }
    impl_->stats.rms = impl_->stats.frames == 0
                           ? 0.0
                           : std::sqrt(impl_->sumSquares / (2.0 * impl_->stats.frames));
    return {};
}

MediaResult<void> WavWriter::close() {
    if (!impl_ || impl_->closed) return {};
    impl_->closed = true;
    bool failed = false;
    SNDFILE* file = std::exchange(impl_->file, nullptr);
    if (file != nullptr && sf_close(file) != 0) failed = true;
    const int fd = std::exchange(impl_->fd, -1);
    if (fd >= 0 && ::close(fd) != 0) failed = true;
    if (failed) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "failed to finalize WAV file"));
    }
    return {};
}

std::uint64_t WavWriter::frames_written() const noexcept {
    return impl_ ? impl_->stats.frames : 0;
}

const AudioStats& WavWriter::stats() const noexcept {
    static const AudioStats empty{};
    return impl_ ? impl_->stats : empty;
}


std::uint32_t WavWriter::sample_rate() const noexcept {
    return impl_ ? impl_->sampleRate : 0;
}

MediaResult<OfflineRenderResult> render_offline(
    Engine& engine, const OfflineRenderOptions& options, WavWriter* writer) {
    if (options.startFrame > options.endFrame || options.blockFrames == 0 ||
        engine.max_frames() == 0 || engine.sample_rate() == 0) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "offline render range and block settings are invalid"));
    }
    const std::uint64_t outputFrames = options.endFrame - options.startFrame;
    if (options.captureSamples || !options.captureTaps.empty()) {
        if (options.maxCaptureFrames == 0 || outputFrames > options.maxCaptureFrames ||
            outputFrames > std::vector<Stereo>{}.max_size()) {
            return std::unexpected(make_error(MediaError::Code::frame_limit,
                                              "offline capture exceeds maxCaptureFrames"));
        }
    }
    if (writer != nullptr && writer->sample_rate() != engine.sample_rate()) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "WAV and Engine sample rates do not match"));
    }

    std::vector<std::pair<std::string, TapHandle>> tapHandles;
    tapHandles.reserve(options.captureTaps.size());
    for (const std::string& id : options.captureTaps) {
        if (id.empty() ||
            std::find_if(tapHandles.begin(), tapHandles.end(),
                         [&id](const auto& entry) { return entry.first == id; }) !=
                tapHandles.end()) {
            return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                              "tap IDs must be non-empty and unique"));
        }
        const TapHandle handle = engine.find_tap(id);
        if (!handle) {
            return std::unexpected(make_error(MediaError::Code::unknown_tap,
                                              "unknown engine tap: " + id));
        }
        tapHandles.emplace_back(id, handle);
    }

    OfflineRenderResult result;
    if (options.captureSamples) result.samples.reserve(static_cast<std::size_t>(outputFrames));
    for (const auto& [id, handle] : tapHandles) {
        (void)handle;
        auto [it, inserted] = result.taps.try_emplace(id);
        (void)inserted;
        it->second.reserve(static_cast<std::size_t>(outputFrames));
    }
    if (options.stopToken.stop_requested()) {
        result.cancelled = true;
        return result;
    }

    engine.clear_loop();
    if (!engine.reset()) {
        return std::unexpected(make_error(MediaError::Code::graph_error,
                                          "Engine reset failed before offline render"));
    }

    const std::uint32_t blockFrames = std::min(options.blockFrames, engine.max_frames());
    std::vector<float> left(blockFrames);
    std::vector<float> right(blockFrames);
    std::vector<Stereo> interleaved(blockFrames);
    double sumSquares = 0.0;

    auto render_block = [&](std::uint32_t count, bool selected) -> MediaResult<void> {
        if (!engine.render(left.data(), right.data(), count)) {
            return std::unexpected(make_error(MediaError::Code::graph_error,
                                              "Engine rejected an offline render block"));
        }
        if (!selected) {
            for (std::uint32_t frame = 0; frame < count; ++frame) {
                if (!std::isfinite(left[frame]) || !std::isfinite(right[frame])) {
                    return std::unexpected(make_error(
                        MediaError::Code::graph_error,
                        "Engine produced a non-finite pre-roll sample"));
                }
            }
            result.preRollFrames += count;
            return {};
        }
        for (std::uint32_t frame = 0; frame < count; ++frame) {
            if (!std::isfinite(left[frame]) || !std::isfinite(right[frame])) {
                return std::unexpected(make_error(MediaError::Code::graph_error,
                                                  "Engine produced a non-finite output sample"));
            }
            const Stereo sample{left[frame], right[frame]};
            interleaved[frame] = sample;
            const double l = sample.l;
            const double r = sample.r;
            sumSquares += l * l + r * r;
            result.stats.peak = std::max(result.stats.peak,
                                         std::max(std::abs(l), std::abs(r)));
        }
        result.stats.frames += count;

        const std::span<const Stereo> block(interleaved.data(), count);
        if (writer != nullptr) {
            auto written = writer->write(block);
            if (!written) return std::unexpected(written.error());
        }
        if (options.captureSamples) {
            result.samples.insert(result.samples.end(), block.begin(), block.end());
        }
        for (const auto& [id, handle] : tapHandles) {
            const std::span<const Stereo> tap = engine.tap_buffer(handle);
            if (tap.size() != count) {
                return std::unexpected(make_error(
                    MediaError::Code::graph_error,
                    "Engine tap did not provide a complete current-block view: " + id));
            }
            for (const Stereo& sample : tap) {
                if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) {
                    return std::unexpected(make_error(MediaError::Code::graph_error,
                                                      "Engine tap produced a non-finite sample"));
                }
            }
            auto& captured = result.taps.at(id);
            captured.insert(captured.end(), tap.begin(), tap.end());
        }
        result.stats.rms = std::sqrt(sumSquares / (2.0 * result.stats.frames));
        return {};
    };

    std::uint64_t remaining = options.startFrame;
    while (remaining > 0) {
        if (options.stopToken.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining, blockFrames));
        auto rendered = render_block(count, false);
        if (!rendered) return std::unexpected(rendered.error());
        remaining -= count;
    }

    remaining = outputFrames;
    while (remaining > 0) {
        if (options.stopToken.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining, blockFrames));
        auto rendered = render_block(count, true);
        if (!rendered) return std::unexpected(rendered.error());
        remaining -= count;
    }
    if (options.stopToken.stop_requested()) result.cancelled = true;
    return result;
}

MediaResult<OfflineRenderResult> render_to_wav(
    Engine& engine, const OfflineRenderOptions& options,
    const std::filesystem::path& path, WavEncoding encoding) {
    if (path.empty() || path.filename().empty() || options.startFrame > options.endFrame) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "WAV path and offline render range must be valid"));
    }

    const std::uint64_t outputFrames = options.endFrame - options.startFrame;
    std::filesystem::path temporaryPath;
    std::optional<WavWriter> writer;
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        temporaryPath = temporary_sibling_path(path);
        auto opened = WavWriter::open(
            temporaryPath, WavOptions{engine.sample_rate(), encoding, outputFrames, false});
        if (opened) {
            writer.emplace(std::move(*opened));
            break;
        }
        if (opened.error().code != MediaError::Code::already_exists) {
            return std::unexpected(opened.error());
        }
    }
    if (!writer) {
        return std::unexpected(make_error(MediaError::Code::already_exists,
                                          "could not reserve a unique temporary WAV path"));
    }

    auto rendered = render_offline(engine, options, &*writer);
    auto closed = writer->close();
    if (!rendered) {
        MediaError error = rendered.error();
        auto removed = remove_temporary_file(temporaryPath);
        if (!removed) error.message += "; " + removed.error().message;
        return std::unexpected(std::move(error));
    }
    if (!closed) {
        MediaError error = closed.error();
        auto removed = remove_temporary_file(temporaryPath);
        if (!removed) error.message += "; " + removed.error().message;
        return std::unexpected(std::move(error));
    }
    rendered->stats = writer->stats();
    if (options.stopToken.stop_requested()) rendered->cancelled = true;
    if (rendered->cancelled) {
        auto removed = remove_temporary_file(temporaryPath);
        if (!removed) return std::unexpected(removed.error());
        return rendered;
    }

    if (::renameat2(AT_FDCWD, temporaryPath.c_str(), AT_FDCWD, path.c_str(),
                    RENAME_NOREPLACE) != 0) {
        const int publishError = errno;
        const auto code = publishError == EEXIST || publishError == ENOTEMPTY ||
                                  publishError == EISDIR
                              ? MediaError::Code::already_exists
                              : MediaError::Code::io_error;
        MediaError error = make_error(
            code, path.string() + ": atomic no-replace publication failed: " +
                      std::strerror(publishError));
        auto removed = remove_temporary_file(temporaryPath);
        if (!removed) error.message += "; " + removed.error().message;
        return std::unexpected(std::move(error));
    }
    return rendered;
}

MediaResult<AudioStats> write_wav(const std::filesystem::path& path,
                                  std::span<const Stereo> samples,
                                  std::uint32_t sampleRate,
                                  WavEncoding encoding) {
    auto opened = WavWriter::open(path, WavOptions{sampleRate, encoding, samples.size()});
    if (!opened) return std::unexpected(opened.error());
    WavWriter writer = std::move(*opened);
    auto written = writer.write(samples);
    if (!written) {
        const MediaError& error = written.error();
        auto closeError = writer.close();
        (void)closeError;
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
        return std::unexpected(error);
    }
    auto closed = writer.close();
    if (!closed) return std::unexpected(closed.error());
    return writer.stats();
}

} // namespace divisi
