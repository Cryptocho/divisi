#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <divisi/media.hpp>

#include <sndfile.h>
#include <openssl/evp.h>

#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <exception>
#include <string>
#include <set>
#include <utility>
#include <system_error>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <stdio.h>
#include <linux/openat2.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

bool is_lower_sha256(std::string_view hash) {
    if (hash.size() != 64) return false;
    for (const char digit : hash) {
        if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'))) {
            return false;
        }
    }
    return true;
}

MediaResult<std::string> sha256_file_descriptor(int fd, std::string_view assetId) {
    EVP_MD_CTX* rawContext = EVP_MD_CTX_new();
    if (rawContext == nullptr) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "OpenSSL could not allocate a SHA-256 context"));
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        rawContext, &EVP_MD_CTX_free);
    if (EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "OpenSSL could not initialize SHA-256"));
    }

    std::array<unsigned char, 65'536> buffer{};
    off_t offset = 0;
    for (;;) {
        const ssize_t count = ::pread(fd, buffer.data(), buffer.size(), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            return std::unexpected(make_error(
                MediaError::Code::io_error,
                "asset '" + std::string(assetId) + "' read failed during SHA-256 verification"));
        }
        if (count == 0) break;
        if (EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) != 1) {
            return std::unexpected(make_error(MediaError::Code::io_error,
                                              "OpenSSL failed while updating SHA-256"));
        }
        if (offset > std::numeric_limits<off_t>::max() - static_cast<off_t>(count)) {
            return std::unexpected(make_error(MediaError::Code::frame_limit,
                                              "asset is too large for positioned reads"));
        }
        offset += static_cast<off_t>(count);
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestSize = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digestSize) != 1 ||
        digestSize != 32) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          "OpenSSL failed to finalize SHA-256"));
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned int i = 0; i < digestSize; ++i) {
        result.push_back(digits[digest[i] >> 4]);
        result.push_back(digits[digest[i] & 0x0f]);
    }
    return result;
}

class ScopedFileDescriptor {
public:
    explicit ScopedFileDescriptor(int fd) noexcept : fd_(fd) {}
    ~ScopedFileDescriptor() { if (fd_ >= 0) ::close(fd_); }
    ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
    ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_;
};

MediaResult<int> open_asset_descriptor(const std::filesystem::path& canonicalRoot,
                                       const std::filesystem::path& canonicalFile,
                                       bool insideProject, std::string_view assetId) {
    int fd = -1;
    if (insideProject) {
        const int rootFd = ::open(canonicalRoot.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (rootFd < 0) {
            return std::unexpected(make_error(MediaError::Code::io_error,
                                              "could not open canonical project root"));
        }
        const std::filesystem::path relative = canonicalFile.lexically_relative(canonicalRoot);
        if (relative.empty() || relative.is_absolute()) {
            ::close(rootFd);
            return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                              "asset path is not beneath canonical project root"));
        }
        for (const auto& component : relative) {
            if (component == "..") {
                ::close(rootFd);
                return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                                  "asset path escapes canonical project root"));
            }
        }
#if defined(SYS_openat2)
        struct open_how how {};
        how.flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
        how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;
        do {
            fd = static_cast<int>(::syscall(SYS_openat2, rootFd, relative.c_str(),
                                            &how, sizeof(how)));
        } while (fd < 0 && errno == EINTR);
#else
        errno = ENOSYS;
#endif
        const int openError = errno;
        ::close(rootFd);
        if (fd < 0) {
            return std::unexpected(make_error(
                MediaError::Code::io_error,
                "asset '" + std::string(assetId) +
                    "' could not be securely opened beneath the project root: " +
                    std::strerror(openError)));
        }
    } else {
        do {
            fd = ::open(canonicalFile.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            const int openError = errno;
            return std::unexpected(make_error(
                MediaError::Code::io_error,
                "asset '" + std::string(assetId) + "' could not be opened: " +
                    std::strerror(openError)));
        }
    }
    struct stat metadata {};
    if (::fstat(fd, &metadata) != 0) {
        const int statError = errno;
        ::close(fd);
        return std::unexpected(make_error(
            MediaError::Code::io_error,
            "asset '" + std::string(assetId) + "' metadata read failed: " +
                std::strerror(statError)));
    }
    if (!S_ISREG(metadata.st_mode)) {
        ::close(fd);
        return std::unexpected(make_error(MediaError::Code::unsupported_format,
                                          "asset '" + std::string(assetId) +
                                              "' is not a regular file"));
    }
    return fd;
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

class TemporaryPathGuard {
public:
    explicit TemporaryPathGuard(const std::filesystem::path& path) noexcept : path_(path) {}
    ~TemporaryPathGuard() {
        if (!active_) return;
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    void activate() noexcept { active_ = true; }
    void release() noexcept { active_ = false; }

private:
    const std::filesystem::path& path_;
    bool active_{false};
};

} // namespace

namespace {
MediaResult<AudioBuffer> decode_sndfile(SNDFILE* file, const SF_INFO& info,
                                         const std::filesystem::path& path,
                                         const DecodeOptions& options) {
    if (options.maxFrames == 0) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "decode maxFrames must be greater than zero"));
    }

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
    result.sourceStartFrame = options.sourceStartFrame;
    result.sourceEndFrame = sourceEnd;
    if (sourceFrames == 0) return result;
    if (sf_seek(file, static_cast<sf_count_t>(options.sourceStartFrame), SEEK_SET) < 0) {
        return std::unexpected(make_error(MediaError::Code::io_error,
                                          sndfile_message(file, path)));
    }

    std::vector<Stereo> source(static_cast<std::size_t>(sourceFrames));
    constexpr std::size_t chunkFrames = 4096;
    std::array<float, chunkFrames * 2> interleaved{};
    std::uint64_t offset = 0;
    while (offset < sourceFrames) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(sourceFrames - offset, chunkFrames));
        const sf_count_t got = sf_readf_float(file, interleaved.data(),
                                              static_cast<sf_count_t>(count));
        if (got != static_cast<sf_count_t>(count)) {
            return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                              sndfile_message(file, path)));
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
        if (sf_readf_float(file, trailing.data(), 1) != 1) {
            return std::unexpected(make_error(MediaError::Code::corrupt_file,
                                              sndfile_message(file, path)));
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
} // namespace

MediaResult<AudioBuffer> decode_audio_file(const std::filesystem::path& path,
                                           const DecodeOptions& options) {
    if (path.empty()) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "audio file path is empty"));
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
    return decode_sndfile(file.get(), info, path, options);
}
NonReferenceAudioProjection
make_non_reference_audio_projection(const Project& source) {
    const bool hasReferences = std::any_of(source.tracks.begin(), source.tracks.end(),
        [](const Track& track) { return track.kind == TrackKind::reference; });
    std::optional<Project> projected;
    if (hasReferences) projected.emplace(source);

    std::set<std::string, std::less<>> referenceTrackIds;
    std::set<std::string, std::less<>> referenceDeviceIds;
    std::set<std::string, std::less<>> retainedDeviceIds;
    std::set<std::string, std::less<>> retainedAssetIds;
    for (const Track& track : source.tracks) {
        if (track.kind == TrackKind::reference) {
            referenceTrackIds.insert(track.id);
            referenceDeviceIds.insert(track.deviceIds.begin(), track.deviceIds.end());
        } else {
            retainedDeviceIds.insert(track.deviceIds.begin(), track.deviceIds.end());
        }
    }
    for (const Clip& clip : source.clips) {
        const Track* track = findTrack(source, clip.trackId);
        if (track != nullptr && track->kind != TrackKind::reference && !clip.assetId.empty()) {
            retainedAssetIds.insert(clip.assetId);
        }
    }
    for (const Device& device : source.devices) {
        if (!retainedDeviceIds.contains(device.id)) continue;
        retainedAssetIds.insert(device.assetIds.begin(), device.assetIds.end());
        for (const SamplePad& pad : device.pads) {
            if (!pad.assetId.empty()) retainedAssetIds.insert(pad.assetId);
        }
    }
    for (const Track& track : source.tracks) {
        if (track.kind != TrackKind::reference && track.preFaderFreeze &&
            !track.preFaderFreeze->assetId.empty()) {
            retainedAssetIds.insert(track.preFaderFreeze->assetId);
        }
    }

    if (projected) {
        for (Track& track : projected->tracks) {
            if (track.kind == TrackKind::reference) {
                track.deviceIds.clear();
                track.solo = false;
            }
        }
        projected->clips.erase(std::remove_if(projected->clips.begin(), projected->clips.end(),
            [&referenceTrackIds](const Clip& clip) {
                return referenceTrackIds.contains(clip.trackId);
            }), projected->clips.end());
        projected->devices.erase(std::remove_if(projected->devices.begin(), projected->devices.end(),
            [&referenceDeviceIds](const Device& device) {
                return referenceDeviceIds.contains(device.id);
            }), projected->devices.end());
        projected->automation.erase(std::remove_if(projected->automation.begin(), projected->automation.end(),
            [&referenceDeviceIds](const Automation& automation) {
                return referenceDeviceIds.contains(automation.target.deviceId);
            }), projected->automation.end());
        projected->modulations.erase(std::remove_if(projected->modulations.begin(), projected->modulations.end(),
            [&referenceDeviceIds](const Modulation& modulation) {
                return referenceDeviceIds.contains(modulation.target.deviceId);
            }), projected->modulations.end());
    }

    std::vector<Asset> assets;
    for (const Asset& asset : source.assets) {
        if (retainedAssetIds.contains(asset.id)) assets.push_back(asset);
    }
    return NonReferenceAudioProjection{
        std::move(projected), std::move(assets),
        std::vector<std::string>(retainedDeviceIds.begin(), retainedDeviceIds.end())};
}

MediaResult<DecodedAssets> load_project_assets(
    std::span<const Asset> assets, const std::filesystem::path& projectRoot,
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
    result.reserve(assets.size());
    std::uint64_t totalFrames = 0;
    for (const Asset& asset : assets) {
        if (asset.id.empty() || asset.uri.empty() || result.contains(asset.id)) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "project assets require unique non-empty IDs and non-empty filesystem URIs"));
        }
        if (!asset.contentHash.empty() && !is_lower_sha256(asset.contentHash)) {
            return std::unexpected(make_error(
                MediaError::Code::corrupt_file,
                "asset '" + asset.id + "' has an invalid SHA-256 identity"));
        }
        const std::filesystem::path uriPath(asset.uri);
        if (!options.allowExternalAssets && !asset.contentHash.empty() &&
            uriPath != std::filesystem::path("assets") / asset.contentHash) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "managed asset '" + asset.id + "' URI must be assets/<sha256>"));
        }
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
        const bool insideProject = isWithinRoot(filePath);
        if (!options.allowExternalAssets && !insideProject) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "asset '" + asset.id + "' resolves outside the canonical project root"));
        }
        auto descriptor = open_asset_descriptor(canonicalRoot, filePath, insideProject, asset.id);
        if (!descriptor) return std::unexpected(descriptor.error());
        ScopedFileDescriptor assetFile(*descriptor);
        if (!asset.contentHash.empty()) {
            auto actualHash = sha256_file_descriptor(assetFile.get(), asset.id);
            if (!actualHash) return std::unexpected(actualHash.error());
            if (*actualHash != asset.contentHash) {
                return std::unexpected(make_error(
                    MediaError::Code::corrupt_file,
                    "asset '" + asset.id + "' failed SHA-256 verification"));
            }
        }

        SF_INFO info{};
        SNDFILE* rawAudio = sf_open_fd(assetFile.get(), SFM_READ, &info, SF_FALSE);
        if (rawAudio == nullptr) {
            return std::unexpected(make_error(
                MediaError::Code::io_error,
                "asset '" + asset.id + "' could not be decoded: " +
                    sndfile_message(nullptr, filePath)));
        }
        struct AssetSndFileCloser {
            void operator()(SNDFILE* file) const noexcept {
                if (file != nullptr) sf_close(file);
            }
        };
        std::unique_ptr<SNDFILE, AssetSndFileCloser> sndfile(rawAudio);
        DecodeOptions decodeOptions;
        decodeOptions.targetSampleRate = options.targetSampleRate;
        decodeOptions.maxFrames = options.maxFramesPerAsset;
        auto decoded = decode_sndfile(sndfile.get(), info, filePath, decodeOptions);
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
MediaResult<DecodedAssets> load_project_assets(
    const Project& project, const std::filesystem::path& projectRoot,
    const AssetLoadOptions& options) {
    return load_project_assets(std::span<const Asset>(project.assets), projectRoot, options);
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
    if (options.encoding == WavEncoding::float32) {
        const int peakCommand = sf_command(raw, SFC_SET_ADD_PEAK_CHUNK, nullptr, SF_FALSE);
        if (peakCommand != SF_FALSE || sf_error(raw) != SF_ERR_NO_ERROR) {
            const std::string message =
                "libsndfile could not disable the non-deterministic WAV PEAK chunk";
            sf_close(raw);
            if (fd >= 0) {
                ::close(fd);
                std::error_code removeError;
                std::filesystem::remove(path, removeError);
            }
            return std::unexpected(make_error(MediaError::Code::io_error, message));
        }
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

namespace {

MediaResult<std::uint64_t> offline_output_bound(const OfflineRenderOptions& options) {
    if (options.startFrame > options.endFrame) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "offline render range must use [start,end)"));
    }
    const std::uint64_t selectedFrames = options.endFrame - options.startFrame;
    std::uint64_t tailFrames = 0;
    switch (options.tail.mode) {
    case TailMode::none:
        break;
    case TailMode::fixed:
        if (options.tail.minimumFrames != 0 ||
            (options.tail.maxFrames != 0 &&
             options.tail.fixedFrames > options.tail.maxFrames)) {
            return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                              "fixed tail bounds are invalid"));
        }
        tailFrames = options.tail.fixedFrames;
        break;
    case TailMode::threshold: {
        const std::uint64_t minimumFrames =
            options.tail.minimumFrames != 0 ? options.tail.minimumFrames
                                            : options.tail.fixedFrames;
        if ((options.tail.minimumFrames != 0 && options.tail.fixedFrames != 0 &&
             options.tail.minimumFrames != options.tail.fixedFrames) ||
            !std::isfinite(options.tail.thresholdDbfs) ||
            options.tail.thresholdDbfs < -200.0 || options.tail.thresholdDbfs > 0.0 ||
            options.tail.maxFrames == 0 || options.tail.quietFrames == 0 ||
            minimumFrames > options.tail.maxFrames) {
            return std::unexpected(make_error(
                MediaError::Code::invalid_argument,
                "threshold tail requires valid min/max, quiet-frame and dBFS bounds"));
        }
        tailFrames = options.tail.maxFrames;
        break;
    }
    default:
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "unknown offline tail mode"));
    }
    if (tailFrames > std::numeric_limits<std::uint64_t>::max() - selectedFrames) {
        return std::unexpected(make_error(MediaError::Code::frame_limit,
                                          "offline render frame bound overflows"));
    }
    return selectedFrames + tailFrames;
}

} // namespace

MediaResult<OfflineRenderResult> render_offline(
    Engine& engine, const OfflineRenderOptions& options, WavWriter* masterWriter,
    const OfflineRenderCallbacks& callbacks) {
    auto outputBoundResult = offline_output_bound(options);
    if (!outputBoundResult) return std::unexpected(outputBoundResult.error());
    const std::uint64_t outputBound = *outputBoundResult;
    const std::uint64_t selectedBound = options.endFrame - options.startFrame;
    if (options.blockFrames == 0 || engine.max_frames() == 0 || engine.sample_rate() == 0) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "offline render block and Engine settings are invalid"));
    }
    if (!options.streamTaps.empty() && callbacks.onBlock == nullptr) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "streamTaps require an OfflineBlockSink callback"));
    }
    if ((options.captureSamples || !options.captureTaps.empty()) &&
        (options.maxCaptureFrames == 0 || outputBound > options.maxCaptureFrames ||
         outputBound > std::vector<Stereo>{}.max_size())) {
        return std::unexpected(make_error(MediaError::Code::frame_limit,
                                          "offline capture exceeds maxCaptureFrames"));
    }
    if (masterWriter != nullptr && masterWriter->sample_rate() != engine.sample_rate()) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "WAV and Engine sample rates do not match"));
    }

    struct TapRequest {
        std::string_view id;
        TapHandle handle;
        bool capture{};
        bool stream{};
        std::vector<Stereo>* capturedSamples{};
    };
    std::vector<TapRequest> tapRequests;
    tapRequests.reserve(options.captureTaps.size() + options.streamTaps.size());
    const auto addTapRequest = [&](std::string_view id, bool capture, bool stream)
        -> MediaResult<void> {
        if (id.empty()) {
            return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                              "tap IDs must not be empty"));
        }
        const auto found = std::find_if(
            tapRequests.begin(), tapRequests.end(),
            [id](const TapRequest& request) { return request.id == id; });
        if (found != tapRequests.end()) {
            found->capture = found->capture || capture;
            found->stream = found->stream || stream;
            return {};
        }
        const TapHandle handle = engine.find_tap(id);
        if (!handle) {
            return std::unexpected(make_error(
                MediaError::Code::unknown_tap,
                "unknown engine tap: " + std::string(id) +
                    " (a precompiled frozen graph may require original-source recompilation for this source tap)"));
        }
        tapRequests.push_back(TapRequest{id, handle, capture, stream});
        return {};
    };
    for (std::size_t i = 0; i < options.captureTaps.size(); ++i) {
        for (std::size_t prior = 0; prior < i; ++prior) {
            if (options.captureTaps[i] == options.captureTaps[prior]) {
                return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                                  "capture tap IDs must be unique"));
            }
        }
        auto added = addTapRequest(options.captureTaps[i], true, false);
        if (!added) return std::unexpected(added.error());
    }
    for (std::size_t i = 0; i < options.streamTaps.size(); ++i) {
        for (std::size_t prior = 0; prior < i; ++prior) {
            if (options.streamTaps[i] == options.streamTaps[prior]) {
                return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                                  "stream tap IDs must be unique"));
            }
        }
        auto added = addTapRequest(options.streamTaps[i], false, true);
        if (!added) return std::unexpected(added.error());
    }
    std::vector<std::size_t> streamedRequestIndices;
    streamedRequestIndices.reserve(options.streamTaps.size());
    for (const std::string& id : options.streamTaps) {
        const auto found = std::find_if(
            tapRequests.begin(), tapRequests.end(),
            [&id](const TapRequest& request) { return request.id == id; });
        streamedRequestIndices.push_back(
            static_cast<std::size_t>(found - tapRequests.begin()));
    }

    OfflineRenderResult result;
    result.delayCompensationFrames = engine.latency_frames();

    if (options.captureSamples) {
        result.samples.reserve(static_cast<std::size_t>(outputBound));
    }
    for (TapRequest& request : tapRequests) {
        if (!request.capture) continue;
        auto [it, inserted] = result.taps.try_emplace(std::string(request.id));
        (void)inserted;
        it->second.reserve(static_cast<std::size_t>(outputBound));
        request.capturedSamples = &it->second;
    }
    if (options.stopToken.stop_requested()) {
        result.cancelled = true;
        return result;
    }
    std::uint64_t faultDropsSeen = engine.dropped_faults();
    const auto drainFaults = [&]() -> std::optional<MediaError> {
        bool hasFault = false;
        std::uint8_t code = 0;
        EngineFault fault;
        while (engine.consume_fault(fault)) {
            if (!hasFault) {
                hasFault = true;
                code = fault.code;
            }
        }
        const std::uint64_t dropped = engine.dropped_faults();
        const bool queueOverflow = dropped > faultDropsSeen;
        faultDropsSeen = dropped;
        if (!hasFault && !queueOverflow) return {};
        std::string message = "offline Engine reported a DSP fault";
        if (hasFault && code != 0)
            message += " (code " + std::to_string(static_cast<unsigned>(code)) + ")";
        if (queueOverflow) message += " (fault queue overflow)";
        return make_error(MediaError::Code::graph_error, std::move(message));
    };
    if (auto fault = drainFaults()) return std::unexpected(std::move(*fault));


    if (!engine.clear_loop()) {
        return std::unexpected(make_error(
            MediaError::Code::graph_error,
            "Engine could not safely clear its loop before offline render; a precompiled frozen graph may require original-source recompilation"));
    }
    if (options.endFrame == 0) {
        if (!engine.reset()) {
            return std::unexpected(make_error(MediaError::Code::graph_error,
                                              "Engine reset failed before empty offline render"));
        }
        // There is no non-empty [0,E) fence to prepare. An empty selection
        // admits no arrangement input, including any reset-time lookahead.
        engine.stop(false);
    } else if (!engine.prepare_playback(0, options.endFrame)) {
        return std::unexpected(make_error(
            MediaError::Code::graph_error,
            "Engine failed to prepare the finite offline fence; the precompiled graph may require original-source recompilation for this frozen-program range"));
    }

    const std::uint32_t blockFrames = std::min(options.blockFrames, engine.max_frames());
    std::vector<float> left(blockFrames);
    std::vector<float> right(blockFrames);
    std::vector<Stereo> interleaved(blockFrames);
    std::vector<std::span<const Stereo>> tapViews(tapRequests.size());
    std::vector<OfflineTapBlock> streamedTaps;
    streamedTaps.reserve(options.streamTaps.size());
    double sumSquares = 0.0;
    double tailSumSquares = 0.0;
    std::uint64_t quietFrames = 0;
    bool thresholdReached = false;
    const double tailThreshold =
        options.tail.mode == TailMode::threshold
            ? std::pow(10.0, options.tail.thresholdDbfs / 20.0) : 0.0;
    const std::uint64_t minimumTailFrames =
        options.tail.minimumFrames != 0 ? options.tail.minimumFrames
                                        : options.tail.fixedFrames;

    const auto notifyProgress = [&](bool inTail) -> MediaResult<void> {
        if (callbacks.onProgress == nullptr) return {};
        const OfflineProgress progress{result.preRollFrames, result.stats.frames,
                                       outputBound, inTail};
        try {
            callbacks.onProgress(callbacks.context, progress);
        } catch (const std::exception& exception) {
            return std::unexpected(make_error(
                MediaError::Code::sink_error,
                std::string("offline progress callback threw: ") + exception.what()));
        } catch (...) {
            return std::unexpected(make_error(MediaError::Code::sink_error,
                                              "offline progress callback threw"));
        }
        return {};
    };

    enum class BlockKind { preRoll, selected, tail };
    const auto renderBlock = [&](std::uint32_t count, BlockKind kind)
        -> MediaResult<std::uint32_t> {
        const bool rendered = engine.render(left.data(), right.data(), count);
        auto fault = drainFaults();
        if (!rendered) {
            return std::unexpected(make_error(MediaError::Code::graph_error,
                                              "Engine rejected an offline render block"));
        }
        if (fault) return std::unexpected(std::move(*fault));
        if (kind == BlockKind::preRoll) {
            for (std::uint32_t frame = 0; frame < count; ++frame) {
                if (!std::isfinite(left[frame]) || !std::isfinite(right[frame])) {
                    return std::unexpected(make_error(
                        MediaError::Code::graph_error,
                        "Engine produced a non-finite pre-roll sample"));
                }
            }
            result.preRollFrames += count;
            auto progress = notifyProgress(false);
            if (!progress) return std::unexpected(progress.error());
            return count;
        }

        std::uint32_t visibleFrames = count;
        if (kind == BlockKind::tail && options.tail.mode == TailMode::threshold) {
            for (std::uint32_t frame = 0; frame < count; ++frame) {
                const double peak = std::max(std::abs(static_cast<double>(left[frame])),
                                             std::abs(static_cast<double>(right[frame])));
                quietFrames = peak <= tailThreshold ? quietFrames + 1 : 0;
                if (quietFrames >= options.tail.quietFrames &&
                    result.tailFrames + frame + 1 >= minimumTailFrames) {
                    visibleFrames = frame + 1;
                    thresholdReached = true;
                    break;
                }
            }
        }
        for (std::uint32_t frame = 0; frame < count; ++frame) {
            if (!std::isfinite(left[frame]) || !std::isfinite(right[frame])) {
                return std::unexpected(make_error(
                    MediaError::Code::graph_error,
                    kind == BlockKind::tail
                        ? "Engine produced a non-finite tail sample"
                        : "Engine produced a non-finite output sample"));
            }
        }
        for (std::uint32_t frame = 0; frame < visibleFrames; ++frame) {
            const Stereo sample{left[frame], right[frame]};
            interleaved[frame] = sample;
            const double l = sample.l;
            const double r = sample.r;
            sumSquares += l * l + r * r;
            result.stats.peak = std::max(result.stats.peak,
                                         std::max(std::abs(l), std::abs(r)));
            if (kind == BlockKind::tail) {
                tailSumSquares += l * l + r * r;
                result.tailStats.peak = std::max(result.tailStats.peak,
                                                 std::max(std::abs(l), std::abs(r)));
            }
        }
        const std::span<const Stereo> block(interleaved.data(), visibleFrames);
        if (masterWriter != nullptr) {
            auto written = masterWriter->write(block);
            if (!written) return std::unexpected(written.error());
        }

        streamedTaps.clear();
        for (std::size_t index = 0; index < tapRequests.size(); ++index) {
            const TapRequest& request = tapRequests[index];
            if (!request.capture && !request.stream) continue;
            const std::span<const Stereo> tap = engine.tap_buffer(request.handle);
            if (tap.size() != count) {
                return std::unexpected(make_error(
                    MediaError::Code::graph_error,
                    "Engine tap did not provide a complete current-block view: " +
                        std::string(request.id)));
            }
            for (std::uint32_t frame = 0; frame < visibleFrames; ++frame) {
                if (!std::isfinite(tap[frame].l) || !std::isfinite(tap[frame].r)) {
                    return std::unexpected(make_error(
                        MediaError::Code::graph_error,
                        "Engine tap produced a non-finite sample: " +
                            std::string(request.id)));
                }
            }
            tapViews[index] = tap.first(visibleFrames);
            if (request.capture) {
                request.capturedSamples->insert(
                    request.capturedSamples->end(), tap.begin(),
                    tap.begin() + visibleFrames);
            }
        }
        for (const std::size_t index : streamedRequestIndices) {
            streamedTaps.push_back(
                OfflineTapBlock{tapRequests[index].id, tapViews[index]});
        }

        if (options.captureSamples) {
            result.samples.insert(result.samples.end(), block.begin(), block.end());
        }
        const std::uint64_t outputFrame = result.stats.frames;
        const std::uint64_t projectFrame =
            kind == BlockKind::tail ? options.endFrame
                                    : options.startFrame + result.selectedFrames;
        if (kind == BlockKind::selected) {
            result.selectedFrames += visibleFrames;
        } else {
            result.tailFrames += visibleFrames;
            result.tailStats.frames = result.tailFrames;
        }
        result.stats.frames += visibleFrames;
        if (result.stats.frames != 0) {
            result.stats.rms = std::sqrt(sumSquares / (2.0 * result.stats.frames));
        }
        if (result.tailStats.frames != 0) {
            result.tailStats.rms =
                std::sqrt(tailSumSquares / (2.0 * result.tailStats.frames));
        }

        if (callbacks.onBlock != nullptr) {
            const OfflineBlockView view{outputFrame, projectFrame,
                                        kind == BlockKind::tail, block, streamedTaps};
            try {
                auto consumed = callbacks.onBlock(callbacks.context, view);
                if (!consumed) return std::unexpected(consumed.error());
            } catch (const std::exception& exception) {
                return std::unexpected(make_error(
                    MediaError::Code::sink_error,
                    std::string("offline block sink threw: ") + exception.what()));
            } catch (...) {
                return std::unexpected(make_error(MediaError::Code::sink_error,
                                                  "offline block sink threw"));
            }
        }
        auto progress = notifyProgress(kind == BlockKind::tail);
        if (!progress) return std::unexpected(progress.error());
        return visibleFrames;
    };

    std::uint64_t preRollRemaining = options.startFrame;
    while (preRollRemaining > 0) {
        if (options.stopToken.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(preRollRemaining, blockFrames));
        auto rendered = renderBlock(count, BlockKind::preRoll);
        if (!rendered) return std::unexpected(rendered.error());
        preRollRemaining -= *rendered;
    }

    std::uint64_t selectedRemaining = selectedBound;
    while (selectedRemaining > 0) {
        if (options.stopToken.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(selectedRemaining, blockFrames));
        auto rendered = renderBlock(count, BlockKind::selected);
        if (!rendered) return std::unexpected(rendered.error());
        selectedRemaining -= *rendered;
    }
    if (options.stopToken.stop_requested()) {
        result.cancelled = true;
        return result;
    }

    if (outputBound > selectedBound) {
        engine.stop(true);
        std::uint64_t tailRemaining = outputBound - selectedBound;
        while (tailRemaining > 0 && !thresholdReached) {
            if (options.stopToken.stop_requested()) {
                result.cancelled = true;
                return result;
            }
            const auto count = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(tailRemaining, blockFrames));
            auto rendered = renderBlock(count, BlockKind::tail);
            if (!rendered) return std::unexpected(rendered.error());
            if (*rendered == 0) {
                return std::unexpected(make_error(MediaError::Code::graph_error,
                                                  "tail renderer made no frame progress"));
            }
            tailRemaining -= *rendered;
        }
        if (options.tail.mode == TailMode::threshold && !thresholdReached &&
            result.tailFrames == options.tail.maxFrames) {
            result.tailLimitReached = true;
        }
    }
    if (options.stopToken.stop_requested()) result.cancelled = true;
    return result;
}

MediaResult<OfflineRenderResult> render_to_wav(
    Engine& engine, const OfflineRenderOptions& options,
    const std::filesystem::path& path, WavEncoding encoding,
    const OfflineRenderCallbacks& callbacks) {
    if (path.empty() || path.filename().empty()) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "WAV path must be valid"));
    }
    auto outputBoundResult = offline_output_bound(options);
    if (!outputBoundResult) return std::unexpected(outputBoundResult.error());
    const std::uint64_t outputBound = *outputBoundResult;

    std::filesystem::path temporaryPath;
    TemporaryPathGuard temporaryGuard(temporaryPath);
    std::optional<WavWriter> writer;
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        temporaryPath = temporary_sibling_path(path);
        auto opened = WavWriter::open(
            temporaryPath, WavOptions{engine.sample_rate(), encoding, outputBound, false});
        if (opened) {
            writer.emplace(std::move(*opened));
            temporaryGuard.activate();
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

    auto rendered = render_offline(engine, options, &*writer, callbacks);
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
    temporaryGuard.release();
    return rendered;
}

MediaResult<WaveformPyramid> make_waveform_pyramid(
    std::span<const Stereo> samples, std::uint32_t baseFramesPerBucket,
    std::uint32_t maxLevels) {
    if (baseFramesPerBucket == 0) {
        return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                          "waveform base bucket size must be positive"));
    }
    WaveformPyramid pyramid;
    if (samples.empty()) return pyramid;

    WaveformLevel base;
    base.framesPerBucket = baseFramesPerBucket;
    const std::uint64_t totalFrames = static_cast<std::uint64_t>(samples.size());
    const std::uint64_t bucketCount =
        totalFrames / baseFramesPerBucket + (totalFrames % baseFramesPerBucket != 0);
    if (bucketCount > base.buckets.max_size()) {
        return std::unexpected(make_error(MediaError::Code::frame_limit,
                                          "waveform bucket count exceeds container limits"));
    }
    base.buckets.reserve(static_cast<std::size_t>(bucketCount));
    for (std::uint64_t start = 0; start < totalFrames;) {
        const std::uint64_t count =
            std::min<std::uint64_t>(baseFramesPerBucket, totalFrames - start);
        const Stereo first = samples[static_cast<std::size_t>(start)];
        if (!std::isfinite(first.l) || !std::isfinite(first.r)) {
            return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                              "waveform input contains a non-finite sample"));
        }
        WaveformBucket bucket{start, count, first.l, first.l, first.r, first.r};
        for (std::uint64_t frame = 1; frame < count; ++frame) {
            const Stereo sample = samples[static_cast<std::size_t>(start + frame)];
            if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) {
                return std::unexpected(make_error(MediaError::Code::invalid_argument,
                                                  "waveform input contains a non-finite sample"));
            }
            bucket.minLeft = std::min(bucket.minLeft, sample.l);
            bucket.maxLeft = std::max(bucket.maxLeft, sample.l);
            bucket.minRight = std::min(bucket.minRight, sample.r);
            bucket.maxRight = std::max(bucket.maxRight, sample.r);
        }
        base.buckets.push_back(bucket);
        start += count;
    }
    pyramid.levels.push_back(std::move(base));

    while (pyramid.levels.back().buckets.size() > 1 &&
           (maxLevels == 0 || pyramid.levels.size() < maxLevels)) {
        const WaveformLevel& previous = pyramid.levels.back();
        WaveformLevel next;
        next.framesPerBucket =
            previous.framesPerBucket > std::numeric_limits<std::uint64_t>::max() / 2
                ? std::numeric_limits<std::uint64_t>::max()
                : previous.framesPerBucket * 2;
        next.buckets.reserve((previous.buckets.size() + 1) / 2);
        for (std::size_t index = 0; index < previous.buckets.size(); index += 2) {
            WaveformBucket merged = previous.buckets[index];
            if (index + 1 < previous.buckets.size()) {
                const WaveformBucket& right = previous.buckets[index + 1];
                merged.frames += right.frames;
                merged.minLeft = std::min(merged.minLeft, right.minLeft);
                merged.maxLeft = std::max(merged.maxLeft, right.maxLeft);
                merged.minRight = std::min(merged.minRight, right.minRight);
                merged.maxRight = std::max(merged.maxRight, right.maxRight);
            }
            next.buckets.push_back(merged);
        }
        pyramid.levels.push_back(std::move(next));
    }
    return pyramid;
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
