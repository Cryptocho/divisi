#include <divisi/observation.hpp>
#include <divisi/analysis.hpp>
#include <divisi/authorized_jobs.hpp>
#include <divisi/observation_views.hpp>
#include <divisi/external.hpp>

#include <divisi/engine.hpp>
#include <divisi/freeze.hpp>
#include <divisi/media.hpp>
#include <divisi/timeline_clock.hpp>

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/evp.h>

namespace divisi {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kRenderBlockFrames = 512;
constexpr std::uint64_t kMaximumStartSeconds = 600;
struct OfflineFaultCheck {
    bool faulted{};
    bool queueOverflow{};
    std::uint8_t code{};
};

[[nodiscard]] OfflineFaultCheck drainOfflineFaults(
    Engine& engine, std::uint64_t& dropsSeen) noexcept {
    OfflineFaultCheck result;
    EngineFault fault;
    while (engine.consume_fault(fault)) {
        if (!result.faulted) result.code = fault.code;
        result.faulted = true;
    }
    const std::uint64_t dropped = engine.dropped_faults();
    result.queueOverflow = dropped > dropsSeen;
    dropsSeen = dropped;
    return result;
}

[[nodiscard]] std::string offlineFaultMessage(const OfflineFaultCheck& fault) {
    std::string message = "offline DSP fault detected";
    if (fault.code != 0)
        message += " (code " + std::to_string(static_cast<unsigned>(fault.code)) + ")";
    if (fault.queueOverflow) message += " (fault queue overflow)";
    return message;
}

[[nodiscard]] Json failure(std::string code, std::string message) {
    return Json{{"error", {{"code", std::move(code)}, {"message", std::move(message)}}}};
}

[[nodiscard]] bool hasObservePermission(const ClientContext& client) {
    return client.trustedUser || client.permissions.contains(Permission::observe);
}

[[nodiscard]] std::string ownerKey(const ClientContext& client) {
    if (client.trustedUser && client.clientId.empty()) return "trusted:<in-process>";
    return std::string(client.trustedUser ? "trusted:" : "scoped:") + client.clientId;
}

[[nodiscard]] bool isWithin(const std::filesystem::path& parent,
                            const std::filesystem::path& child) {
    auto p = parent.begin();
    auto c = child.begin();
    for (; p != parent.end(); ++p, ++c) {
        if (c == child.end() || *p != *c) return false;
    }
    return true;
}
void rejectObservationCacheAssets(const Project& project, const std::filesystem::path& root) {
    std::error_code error;
    const auto canonicalRoot = std::filesystem::canonical(root, error);
    if (error) return; // The media loader reports an inaccessible root with its normal diagnostic.
    error.clear();
    const auto cache = std::filesystem::canonical(canonicalRoot / ".observation-cache", error);
    const bool cacheExists = !error;
    for (const auto& asset : project.assets) {
        const std::filesystem::path uri(asset.uri);
        for (const auto& component : uri) {
            if (component == ".observation-cache") {
                throw std::runtime_error("project assets may not reference private observation artifacts");
            }
        }
        error.clear();
        const auto resolved = std::filesystem::canonical(uri.is_absolute() ? uri : canonicalRoot / uri, error);
        if (!error && cacheExists && isWithin(cache, resolved)) {
            throw std::runtime_error("project assets may not reference private observation artifacts");
        }
    }
}

[[nodiscard]] std::string randomPrefix() {
    std::array<std::uint32_t, 4> words{};
    try {
        std::random_device random;
        for (auto& word : words) word = random();
    } catch (...) {
        const auto stamp = static_cast<std::uint64_t>(Clock::now().time_since_epoch().count());
        words = {static_cast<std::uint32_t>(stamp), static_cast<std::uint32_t>(stamp >> 32),
                 static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&words)),
                 static_cast<std::uint32_t>(::getpid())};
    }
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (const auto word : words) out << std::setw(8) << word;
    return out.str();
}

[[nodiscard]] std::optional<double> number(const Json& json, std::string_view key) {
    const auto found = json.find(std::string(key));
    if (found == json.end() || !found->is_number()) return std::nullopt;
    const double value = found->get<double>();
    if (!std::isfinite(value)) return std::nullopt;
    return value;
}

[[nodiscard]] std::optional<std::uint64_t> unsignedInteger(const Json& json,
                                                           std::string_view key) {
    const auto found = json.find(std::string(key));
    if (found == json.end()) return std::nullopt;
    if (found->is_number_unsigned()) return found->get<std::uint64_t>();
    if (found->is_number_integer()) {
        const auto value = found->get<std::int64_t>();
        if (value >= 0) return static_cast<std::uint64_t>(value);
    }
    return std::nullopt;
}

[[nodiscard]] bool boolean(const Json& json, std::string_view key, bool fallback) {
    const auto found = json.find(std::string(key));
    return found != json.end() && found->is_boolean() ? found->get<bool>() : fallback;
}

[[nodiscard]] std::string stringValue(const Json& json, std::string_view key,
                                      std::string fallback = {}) {
    const auto found = json.find(std::string(key));
    return found != json.end() && found->is_string() ? found->get<std::string>() : std::move(fallback);
}

[[nodiscard]] WavEncoding parseEncoding(std::string_view format) {
    if (format == "pcm16") return WavEncoding::pcm16;
    if (format == "pcm24") return WavEncoding::pcm24;
    if (format == "pcm32") return WavEncoding::pcm32;
    if (format == "float32") return WavEncoding::float32;
    throw std::invalid_argument("format must be float32, pcm16, pcm24, or pcm32");
}

[[nodiscard]] long double beatValue(const MusicalTime& time) noexcept {
    if (time.denominator == 0) return 0.0L;
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

[[nodiscard]] Json musicalRange(const TimelineClock& clock, std::uint64_t startFrame,
                                std::uint64_t endFrame) {
    if (!clock.time_at_frame(startFrame) || !clock.time_at_frame(endFrame)) {
        throw std::overflow_error("observation frame range cannot be represented on the project timeline");
    }
    const auto start = clock.at_frame(startFrame);
    const auto end = clock.at_frame(endFrame);
    const auto startBar = clock.bar_at_qn(start.qn);
    const auto endBar = clock.bar_at_qn(end.qn);
    const auto position = [](const TimelineClock::Position& time,
                             const TimelineClock::BarPosition& bar) {
        return Json{{"qn", static_cast<double>(time.qn)}, {"bar", bar.bar}, {"beat", bar.beat},
                    {"fraction", static_cast<double>(bar.fraction)}, {"bpm", time.bpm}};
    };
    return Json{{"space", "quarter_notes"}, {"sample_rate", clock.sample_rate()},
                {"frame_start", startFrame}, {"frame_end", endFrame},
                {"start", position(start, startBar)}, {"end", position(end, endBar)}};
}


[[nodiscard]] std::string errorText(const MediaError& error) {
    return error.message.empty() ? "media operation failed" : error.message;
}


struct FileDigest {
    std::string sha256;
    std::uint64_t bytes{};
    std::uint64_t device{};
    std::uint64_t inode{};
};

[[nodiscard]] FileDigest digestArtifact(const std::filesystem::path& path) {
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) throw std::runtime_error("could not securely open observation artifact");
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0) {
        ::close(descriptor);
        throw std::runtime_error("observation artifact is not a regular file");
    }
    EVP_MD_CTX* rawContext = EVP_MD_CTX_new();
    if (!rawContext || EVP_DigestInit_ex(rawContext, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(rawContext);
        ::close(descriptor);
        throw std::runtime_error("could not initialize artifact digest");
    }
    std::array<unsigned char, 32> digest{};
    std::array<unsigned char, 64 * 1024> buffer{};
    std::uint64_t bytes = 0;
    bool ok = true;
    for (;;) {
        const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        bytes += static_cast<std::uint64_t>(count);
        if (EVP_DigestUpdate(rawContext, buffer.data(), static_cast<std::size_t>(count)) != 1) {
            ok = false;
            break;
        }
    }
    unsigned int digestSize = 0;
    if (ok && EVP_DigestFinal_ex(rawContext, digest.data(), &digestSize) != 1) ok = false;
    struct stat after {};
    if (::fstat(descriptor, &after) != 0 || before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino || before.st_size != after.st_size ||
        bytes != static_cast<std::uint64_t>(before.st_size)) ok = false;
    EVP_MD_CTX_free(rawContext);
    ::close(descriptor);
    if (!ok || digestSize != digest.size()) throw std::runtime_error("could not hash stable observation artifact");
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (const unsigned char byte : digest) {
        result.push_back(hex[byte >> 4U]);
        result.push_back(hex[byte & 0x0fU]);
    }
    return {std::move(result), bytes, static_cast<std::uint64_t>(before.st_dev),
            static_cast<std::uint64_t>(before.st_ino)};
}

[[nodiscard]] std::string base64(std::span<const std::uint8_t> bytes) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const std::uint32_t a = bytes[index];
        const std::uint32_t b = index + 1 < bytes.size() ? bytes[index + 1] : 0U;
        const std::uint32_t c = index + 2 < bytes.size() ? bytes[index + 2] : 0U;
        const std::uint32_t triple = (a << 16U) | (b << 8U) | c;
        output.push_back(alphabet[(triple >> 18U) & 0x3fU]);
        output.push_back(alphabet[(triple >> 12U) & 0x3fU]);
        output.push_back(index + 1 < bytes.size() ? alphabet[(triple >> 6U) & 0x3fU] : '=');
        output.push_back(index + 2 < bytes.size() ? alphabet[triple & 0x3fU] : '=');
    }
    return output;
}
struct OriginalSourcesChoice {
    bool required{};
    std::string reason;
};

[[nodiscard]] OriginalSourcesChoice chooseOriginalSources(
    const Project& project, std::uint32_t sampleRate, std::uint64_t renderSeed,
    std::optional<std::uint64_t> exclusiveEnd, std::string_view forcedReason) {
    OriginalSourcesChoice choice;
    choice.required = requiresOriginalFreezeSources(
        project, sampleRate, renderSeed, exclusiveEnd, !forcedReason.empty());
    if (!choice.required) return choice;

    const auto appendReason = [&choice](std::string_view reason) {
        if (reason.empty()) return;
        if (!choice.reason.empty()) choice.reason.push_back(';');
        choice.reason.append(reason);
    };
    for (const Track& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const TrackFreeze& binding = *track.preFaderFreeze;
        if (binding.sampleRate != sampleRate) appendReason("sample_rate_mismatch");
        if (binding.seed != renderSeed) appendReason("render_seed_mismatch");
        if (exclusiveEnd && *exclusiveEnd < binding.programEndFrame) {
            appendReason("finite_end_before_frozen_program_end");
        }
    }
    appendReason(forcedReason);
    if (choice.reason.empty()) appendReason("frozen_source_render_required");
    return choice;
}

[[nodiscard]] bool soloChangesFrozenSourceInputs(
    const Project& project, std::span<const std::string> soloTrackIds) {
    for (const Track& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const FreezeDependencyClosure closure = deriveFreezeDependencyClosure(project, track.id);
        if (!closure.supported) return !soloTrackIds.empty();
        for (const std::string& soloTrackId : soloTrackIds) {
            if (soloTrackId != track.id &&
                std::find(closure.sourceTrackIds.begin(), closure.sourceTrackIds.end(),
                          soloTrackId) != closure.sourceTrackIds.end()) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool isInternalSourceTap(const Project& project, std::string_view tapId) {
    if (tapId.ends_with("/dry")) return true;
    const std::size_t slash = tapId.find('/');
    const std::string_view nodeId = tapId.substr(0, slash);
    return std::any_of(project.devices.begin(), project.devices.end(),
        [nodeId](const Device& device) { return device.id == nodeId; });
}
} // namespace

struct IndependentObservationProvider::Impl {
    enum class State { queued, running, completed, failed, cancelled };

    struct Artifact {
        std::string id;
        std::filesystem::path path;
        std::string mimeType;
        std::string sha256;
        std::uint64_t bytes{};
        std::uint64_t device{};
        std::uint64_t inode{};
        Json metadata = Json::object();
    };

    struct Job {
        std::string id;
        std::string groupId;
        std::string idempotencyMapKey;
        std::string idempotencyFingerprint;
        Json submissionResponse;
        std::string owner;
        std::string method;
        std::string projectId;
        Project snapshot;
        std::vector<Project> memberSnapshots;
        std::vector<Json> memberSpecs;
        std::vector<std::string> memberObservationIds;
        std::filesystem::path root;
        Json params;
        State state{State::queued};
        double progress{};
        Clock::time_point updated{Clock::now()};
        Clock::time_point deadline{};
        std::filesystem::path artifact;
        std::vector<Artifact> artifacts;
        std::size_t activeReaders{};
        std::shared_ptr<const AuditionGroup> audition;
        bool auditionRequested{};
        std::shared_ptr<const JobAuthority> authority;
        bool authorityRequired{};
        bool sessionRenderPermission{};
        bool sessionExecutePermission{};
        bool sessionBranchWritePermission{};
        bool timedOut{};
        bool pressureWaitCounted{};
        bool pressureParked{};
        bool published{};
        bool workerActive{};
        Json result;
        std::string errorCode;
        std::string errorMessage;
        Json errorData = Json::object();
        bool revoked{};
        std::stop_source stopSource;
    };
    struct ProbeCapture {
        std::string id;
        ProbeValueKind kind{ProbeValueKind::stereo};
        ProbeHandle handle{};
        std::uint64_t count{};
        std::uint64_t droppedFrames{};
        double leftPeak{};
        double rightPeak{};
        double leftSquareSum{};
        double rightSquareSum{};
        double scalarMin{std::numeric_limits<double>::infinity()};
        double scalarMax{-std::numeric_limits<double>::infinity()};
        double scalarSum{};
        double scalarSquareSum{};
        std::vector<ProbeSample> preview;
        std::vector<ProbeSample> envelopePoints;
    };

    struct RenderedWindow {
        DecodedAssets decodedAssets;
        std::vector<AudioAssetView> assetViews;
        std::unique_ptr<Engine> engine;
        std::vector<Stereo> pcm;
        std::vector<ProbeCapture> probes;
        bool scalarPrimary{};
        std::optional<std::size_t> primaryProbeIndex;
        std::uint32_t sampleRate{};
        std::uint64_t startFrame{};
        std::uint64_t endFrame{};
        std::uint32_t delayCompensationFrames{};
        bool renderingOriginalSources{};
        std::string originalSourcesReason;
    };


    struct SignalSelection {
        std::string kind;
        std::string tapId;
        std::string probeId;
        std::vector<std::string> soloTrackIds;
        bool probe{};
    };

    explicit Impl(ObservationProviderOptions supplied) : options(supplied), idPrefix(randomPrefix()) {
        if (options.workerCount == 0 || options.workerCount > 8 || options.maxQueuedJobs == 0 ||
            options.maxQueuedJobs > 256 || options.maxRetainedJobs == 0 ||
            options.maxRetainedJobs > 1024 || options.artifactLifetime <= std::chrono::seconds::zero() ||
            options.minimumSampleRate == 0 || options.minimumSampleRate > options.maximumSampleRate ||
            options.maximumDurationSeconds <= 0.0 || options.maximumDurationSeconds > 30.0 ||
            !std::isfinite(options.maximumDurationSeconds) ||
            options.maxFramesPerAsset == 0 || options.maxTotalAssetFrames == 0 ||
            options.maximumImageDimension < 320 || options.maximumImagePixels < 320ULL * 200ULL ||
            options.maximumJobRuntime <= std::chrono::seconds::zero() ||
            options.maximumProbeSources == 0 || options.maximumProbeSources > 16 ||
            options.maximumProbePreviewPoints > 512 || options.maximumTapAudioBytes == 0 ||
            options.maximumTapAudioBytes > 128ULL * 1024ULL * 1024ULL ||
            options.maximumArtifactBytes == 0 || options.maximumArtifactBytes > 1024ULL * 1024ULL * 1024ULL) {
            throw std::invalid_argument("observation provider limits are invalid");
        }
        options.maximumImageDimension = std::min<std::uint32_t>(options.maximumImageDimension, 4096);
        options.maximumImagePixels = std::min<std::uint64_t>(options.maximumImagePixels, 16'000'000);
        try {
            for (std::size_t index = 0; index < options.workerCount; ++index) {
                workers.emplace_back([this] { workerLoop(); });
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                shuttingDown = true;
            }
            condition.notify_all();
            for (auto& worker : workers) {
                if (worker.joinable()) worker.join();
            }
            throw;
        }
    }

    ~Impl() { shutdown(); }

    [[nodiscard]] std::string stateText(State state) const {
        switch (state) {
        case State::queued: return "queued";
        case State::running: return "running";
        case State::completed: return "completed";
        case State::failed: return "failed";
        case State::cancelled: return "cancelled";
        }
        return "failed";
    }

    void shutdown() noexcept {
        std::call_once(shutdownOnce, [this] {
            {
                std::lock_guard lock(mutex);
                shuttingDown = true;
                for (auto& [id, job] : jobs) {
                    (void)id;
                    job->stopSource.request_stop();
                }
            }
            condition.notify_all();
            for (auto& worker : workers) {
                if (worker.joinable()) worker.join();
            }
            workers.clear();
        });
    }

    [[nodiscard]] std::string nextId() {
        const std::uint64_t sequence = nextSequence.fetch_add(1, std::memory_order_relaxed);
        std::ostringstream out;
        out << "obs-" << idPrefix << '-' << std::hex << sequence;
        return out.str();
    }
    [[nodiscard]] std::string nextGroupId() {
        const std::uint64_t sequence = nextSequence.fetch_add(1, std::memory_order_relaxed);
        std::ostringstream out;
        out << "group-" << idPrefix << '-' << std::hex << sequence;
        return out.str();
    }

    [[nodiscard]] bool allowed(const ClientContext& client) const {
        return hasObservePermission(client) && (client.trustedUser || !client.clientId.empty());
    }

    [[nodiscard]] std::filesystem::path prepareArtifactRoot(const std::filesystem::path& suppliedRoot) {
        if (suppliedRoot.empty() || !suppliedRoot.is_absolute()) {
            throw std::runtime_error("project root is not an absolute repository path");
        }
        std::error_code error;
        const auto root = std::filesystem::canonical(suppliedRoot, error);
        if (error || !std::filesystem::is_directory(root, error) || error) {
            throw std::runtime_error("project root is not an accessible directory");
        }
        const auto cache = root / ".observation-cache";
        const auto status = std::filesystem::symlink_status(cache, error);
        if (!error && status.type() != std::filesystem::file_type::not_found) {
            if (std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
                throw std::runtime_error("observation cache path is not a private directory");
            }
        } else {
            error.clear();
            if (!std::filesystem::create_directory(cache, error) && error) {
                error.clear();
                const auto concurrentStatus = std::filesystem::symlink_status(cache, error);
                if (error || std::filesystem::is_symlink(concurrentStatus) ||
                    !std::filesystem::is_directory(concurrentStatus)) {
                    throw std::runtime_error("could not create a safe observation cache directory");
                }
            }
        }
        error.clear();
        std::filesystem::permissions(cache, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, error);
        if (error) throw std::runtime_error("could not secure the observation cache directory");
        const auto canonicalCache = std::filesystem::canonical(cache, error);
        if (error || !isWithin(root, canonicalCache)) {
            throw std::runtime_error("observation cache escaped the repository root");
        }
        return canonicalCache;
    }

    void removeArtifact(const std::filesystem::path& path) noexcept {
        if (path.empty()) return;
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    [[nodiscard]] std::string nextArtifactId() {
        const std::uint64_t sequence = nextArtifactSequence.fetch_add(1, std::memory_order_relaxed);
        std::ostringstream out;
        out << "art-" << idPrefix << '-' << std::hex << sequence;
        return out.str();
    }

    [[nodiscard]] std::string registerArtifact(const std::shared_ptr<Job>& job,
                                               const std::filesystem::path& path,
                                               std::string mimeType, Json metadata = Json::object()) {
        const FileDigest digest = digestArtifact(path);
        std::uint64_t existingBytes = 0;
        for (const auto& item : job->artifacts) {
            if (item.bytes > options.maximumArtifactBytes - existingBytes) {
                throw std::runtime_error("observation artifacts exceed the configured total byte limit");
            }
            existingBytes += item.bytes;
        }
        if (digest.bytes > options.maximumArtifactBytes - existingBytes) {
            throw std::runtime_error("observation artifacts exceed the configured total byte limit");
        }
        Artifact artifact;
        artifact.id = nextArtifactId();
        artifact.path = path;
        artifact.mimeType = std::move(mimeType);
        artifact.sha256 = digest.sha256;
        artifact.bytes = digest.bytes;
        artifact.device = digest.device;
        artifact.inode = digest.inode;
        artifact.metadata = std::move(metadata);
        if (job->artifact.empty()) job->artifact = path;
        job->artifacts.push_back(std::move(artifact));
        return job->artifacts.back().id;
    }
    void collectArtifactPaths(const Job& job, std::vector<std::filesystem::path>& removed) const {
        if (!job.artifact.empty()) removed.push_back(job.artifact);
        for (const auto& artifact : job.artifacts) {
            if (!artifact.path.empty() && artifact.path != job.artifact) removed.push_back(artifact.path);
        }
    }
    void eraseIdempotencyLocked(const Job& job) {
        if (job.idempotencyMapKey.empty()) return;
        const auto found = idempotencyJobs.find(job.idempotencyMapKey);
        if (found != idempotencyJobs.end() && found->second == job.id) idempotencyJobs.erase(found);
    }

    void pruneExpiredLocked(std::vector<std::filesystem::path>& removed) {
        const auto now = Clock::now();
        for (auto it = jobs.begin(); it != jobs.end();) {
            const auto& job = it->second;
            const bool terminal = job->state == State::completed || job->state == State::failed ||
                                  job->state == State::cancelled;
            if (terminal && !job->workerActive && job->activeReaders == 0 &&
                now - job->updated >= options.artifactLifetime) {
                collectArtifactPaths(*job, removed);
                eraseIdempotencyLocked(*job);
                it = jobs.erase(it);
            } else {
                ++it;
            }
        }
    }

    [[nodiscard]] std::shared_ptr<Job> findJob(const Json& params, const ClientContext& client,
                                                const Project& snapshot,
                                                const std::filesystem::path& root,
                                                Json& error) {
        std::string id = stringValue(params, "observation_id");
        if (id.empty()) id = stringValue(params, "job_id");
        if (id.empty()) id = stringValue(params, "task_id");
        if (id.empty()) {
            error = failure("INVALID_PARAMS", "observation_id, job_id, or task_id is required");
            return {};
        }
        std::vector<std::filesystem::path> removed;
        std::shared_ptr<Job> result;
        {
            std::lock_guard lock(mutex);
            pruneExpiredLocked(removed);
            const auto found = jobs.find(id);
            const bool unavailable = found == jobs.end() ||
                found->second->owner != ownerKey(client) ||
                found->second->projectId != snapshot.id ||
                found->second->root.lexically_normal() != root.lexically_normal() ||
                (found != jobs.end() && !authorizedJobAccess(*found->second, client));
            if (unavailable) {
                error = failure("NOT_FOUND", "observation job is unavailable or expired");
            } else {
                result = found->second;
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        return result;
    }
    [[nodiscard]] bool modalityAllowed(const ClientContext& client, std::string_view mimeType) const {
        if (client.trustedUser) return true;
        if (mimeType == "audio/wav") return client.audioMediaAllowed;
        if (mimeType == "image/png") return client.imageMediaAllowed;
        return false;
    }

    [[nodiscard]] bool inlineAllowed(const ClientContext& client, std::string_view mimeType) const {
        return modalityAllowed(client, mimeType) &&
               (client.trustedUser || client.inlineMediaAllowed);
    }

    [[nodiscard]] bool localReferenceAllowed(const ClientContext& client,
                                             std::string_view mimeType) const {
        return modalityAllowed(client, mimeType) &&
               (client.trustedUser || client.localFileRefsAllowed);
    }

    [[nodiscard]] bool deliverable(const ClientContext& client, std::string_view mimeType) const {
        return inlineAllowed(client, mimeType) || localReferenceAllowed(client, mimeType);
    }

    void exposeArtifactReferences(const Job& job, Json& value,
                                  const ClientContext& client) const {
        if (value.is_array()) {
            for (auto& item : value) exposeArtifactReferences(job, item, client);
            return;
        }
        if (!value.is_object()) return;
        if (value.contains("artifact_id") && value.at("artifact_id").is_string()) {
            const std::string id = value.at("artifact_id").get<std::string>();
            const auto artifact = std::find_if(job.artifacts.begin(), job.artifacts.end(),
                [&id](const Artifact& item) { return item.id == id; });
            if (artifact == job.artifacts.end() || !deliverable(client, artifact->mimeType)) {
                value.erase("path");
                value.erase("artifact_id");
            } else {
                if (localReferenceAllowed(client, artifact->mimeType)) value["path"] = artifact->path.string();
                else value.erase("path");
            }
        } else {
            value.erase("path");
        }
        for (auto it = value.begin(); it != value.end(); ++it) {
            exposeArtifactReferences(job, it.value(), client);
        }
    }

    [[nodiscard]] Json exposedResult(const Job& job, const ClientContext& client) const {
        Json result = job.result;
        exposeArtifactReferences(job, result, client);
        return result;
    }

    [[nodiscard]] bool requestedMediaAllowed(std::string_view method, const Json& params,
                                             const ClientContext& client) const {
        const bool audio = method == "listen" ||
            ((method == "analyze" || method == "compare") &&
             arrayContains(params, "outputs", "audio"));
        const bool image = method == "observe" ||
            ((method == "analyze" || method == "compare") &&
             params.contains("views") && !params.at("views").empty());
        return (!audio || deliverable(client, "audio/wav")) &&
               (!image || deliverable(client, "image/png"));
    }

    [[nodiscard]] Json jobStatus(const std::shared_ptr<Job>& job, const ClientContext& client) {

        std::lock_guard lock(mutex);
        Json response{{"job_id", job->id}, {"observation_id", job->id},
                      {"state", stateText(job->state)}, {"progress", job->progress}};
        if (!job->groupId.empty()) {
            response["group_id"] = job->groupId;
            response["member_observation_ids"] = job->memberObservationIds;
        }
        response["pressure_limited"] = job->pressureWaitCounted;
        if (job->state == State::completed) response["result"] = exposedResult(*job, client);
        if (job->state == State::failed) {
            response["error"] = {{"code", job->errorCode}, {"message", job->errorMessage}};
            if (job->errorData.is_object()) response["error"].update(job->errorData);
        }
        if (job->state == State::cancelled) response["cancelled"] = true;
        return response;
    }
    [[nodiscard]] bool authorizedJobAccess(const Job& job, const ClientContext& client) const {
        if (!job.authorityRequired) return true;
        if (!client.jobAuthority || client.jobAuthority != job.authority ||
            client.jobAuthority->revoked()) return false;
        if (job.method == "render") {
            return client.trustedUser || client.permissions.contains(Permission::render);
        }
        if (job.method == "execute") {
            return client.trustedUser || client.permissions.contains(Permission::execute);
        }
        return false;
    }

    void releaseArtifactReader(const std::shared_ptr<Job>& job) noexcept {
        std::vector<std::filesystem::path> removed;
        try {
            std::lock_guard lock(mutex);
            if (job->activeReaders > 0) --job->activeReaders;
            if (job->activeReaders == 0 && (job->revoked || job->state == State::cancelled)) {
                removed = takeArtifactPaths(*job);
            }
        } catch (...) {
            return;
        }
        for (const auto& path : removed) removeArtifact(path);
    }

    [[nodiscard]] Json mediaChunk(const Json& params, const ClientContext& client,
                                  const Project& snapshot, const std::filesystem::path& root) {
        if (params.size() != 4 || !params.contains("job_id") ||
            !params.contains("artifact_id") || !params.contains("offset") ||
            !params.contains("max_bytes")) {
            return failure("INVALID_PARAMS", "media.chunk requires only job_id, artifact_id, offset, and max_bytes");
        }
        const std::string artifactId = stringValue(params, "artifact_id");
        const auto offset = unsignedInteger(params, "offset");
        const auto maximum = unsignedInteger(params, "max_bytes");
        if (artifactId.empty() || !offset || !maximum || *maximum == 0 || *maximum > 512ULL * 1024ULL) {
            return failure("INVALID_PARAMS", "media.chunk offset/max_bytes are out of range");
        }
        Json error;
        auto job = findJob(params, client, snapshot, root, error);
        if (!job) return error;
        Artifact artifact;
        {
            std::lock_guard lock(mutex);
            if (job->revoked || job->state != State::completed || !authorizedJobAccess(*job, client)) {
                return failure("NOT_FOUND", "observation artifact is unavailable");
            }
            const auto found = std::find_if(job->artifacts.begin(), job->artifacts.end(),
                [&artifactId](const Artifact& item) { return item.id == artifactId; });
            if (found == job->artifacts.end()) return failure("NOT_FOUND", "observation artifact is unavailable");
            if (found->mimeType != "audio/wav" && found->mimeType != "image/png") {
                return failure("UNSUPPORTED_MEDIA", "artifact MIME type is not streamable");
            }
            if (!inlineAllowed(client, found->mimeType)) {
                return failure("FORBIDDEN", "inline media delivery was not negotiated for this client");
            }
            artifact = *found;
            if (*offset > artifact.bytes) return failure("INVALID_PARAMS", "media.chunk offset exceeds artifact size");
            if (artifact.mimeType != "audio/wav" && artifact.mimeType != "image/png") {
                return failure("UNSUPPORTED_MEDIA", "artifact MIME type is not streamable");
            }
            ++job->activeReaders;
        }
        struct ReaderLease {
            Impl* provider;
            std::shared_ptr<Job> job;
            ~ReaderLease() { provider->releaseArtifactReader(job); }
        } lease{this, job};

        const std::uint64_t remaining = artifact.bytes - *offset;
        const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(*maximum, remaining));
        std::vector<std::uint8_t> bytes(count);
        const int descriptor = ::open(artifact.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor < 0) return failure("ARTIFACT_UNAVAILABLE", "observation artifact is no longer available");
        struct stat before {};
        bool stable = ::fstat(descriptor, &before) == 0 && S_ISREG(before.st_mode) &&
            before.st_size >= 0 && static_cast<std::uint64_t>(before.st_size) == artifact.bytes &&
            static_cast<std::uint64_t>(before.st_dev) == artifact.device &&
            static_cast<std::uint64_t>(before.st_ino) == artifact.inode &&
            *offset <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
        std::size_t readBytes = 0;
        while (stable && readBytes < count) {
            const off_t position = static_cast<off_t>(*offset + readBytes);
            const ssize_t result = ::pread(descriptor, bytes.data() + readBytes, count - readBytes, position);
            if (result < 0 && errno == EINTR) continue;
            if (result <= 0) {
                stable = false;
                break;
            }
            readBytes += static_cast<std::size_t>(result);
        }
        struct stat after {};
        if (::fstat(descriptor, &after) != 0 || before.st_dev != after.st_dev ||
            before.st_ino != after.st_ino || before.st_size != after.st_size) stable = false;
        ::close(descriptor);
        bool available = false;
        {
            std::lock_guard lock(mutex);
            available = job->state == State::completed && !job->revoked &&
                        authorizedJobAccess(*job, client) && inlineAllowed(client, artifact.mimeType);
        }
        if (!stable || readBytes != count || !available) {
            return failure("ARTIFACT_UNAVAILABLE", "observation artifact is unavailable or changed");
        }
        const std::uint64_t nextOffset = *offset + count;
        return Json{{"job_id", job->id}, {"artifact_id", artifact.id}, {"offset", *offset},
                    {"chunk_bytes", count}, {"total_bytes", artifact.bytes},
                    {"mime_type", artifact.mimeType}, {"sha256", artifact.sha256},
                    {"data_base64", base64(bytes)}, {"done", nextOffset == artifact.bytes},
                    {"next_offset", nextOffset}};
    }

    [[nodiscard]] Json submit(std::string_view method, const Json& params,
                              const Project& snapshot, const std::filesystem::path& root,
                              const ClientContext& client) {
        const bool authorizedCapability = client.jobAuthority && !client.jobAuthority->revoked() &&
            (client.trustedUser || client.permissions.contains(Permission::render) ||
             client.permissions.contains(Permission::execute));
        if (!allowed(client) && !authorizedCapability) {
            return failure("FORBIDDEN", "observation permission or an authorized job capability is required");
        }
        if (!params.is_object()) return failure("INVALID_PARAMS", "observation parameters must be an object");
        if (method == "media.chunk") return mediaChunk(params, client, snapshot, root);
        const bool statusRequest = method == "observation.status" || method == "status";
        const bool getRequest = method == "observation.get" || method == "get";
        const bool cancelRequest = method == "observation.cancel" || method == "cancel";
        if (statusRequest || getRequest || cancelRequest) {
            Json error;
            auto job = findJob(params, client, snapshot, root, error);
            if (!job) return error;
            if (statusRequest) return jobStatus(job, client);
            if (getRequest) {
                std::lock_guard lock(mutex);
                if (job->state != State::completed) {
                    return failure("NOT_READY", "observation artifact is not complete");
                }
                return Json{{"job_id", job->id}, {"observation_id", job->id},
                            {"result", exposedResult(*job, client)}};
            }
            Project releasedSnapshot;
            std::vector<Project> releasedMembers;
            Json response;
            {
                std::lock_guard lock(mutex);
                if (job->state == State::queued || job->state == State::running) {
                    job->stopSource.request_stop();
                    if (job->state == State::queued) {
                        const auto queued = std::find(queue.begin(), queue.end(), job);
                        if (queued != queue.end()) queue.erase(queued);
                        job->state = State::cancelled;
                        job->result = Json::object();
                        job->updated = Clock::now();
                        releasedSnapshot = std::move(job->snapshot);
                        releasedMembers = std::move(job->memberSnapshots);
                    }
                    response = Json{{"job_id", job->id}, {"observation_id", job->id},
                                    {"cancelled", true}, {"state", stateText(job->state)}};
                } else {
                    response = Json{{"job_id", job->id}, {"observation_id", job->id},
                                    {"cancelled", false}, {"state", stateText(job->state)}};
                }
            }
            condition.notify_all();
            return response;
        }

        return enqueueJob(method, params, std::span<const Project>(&snapshot, 1), root, client, false);
    }

    [[nodiscard]] Json enqueueJob(std::string_view method, const Json& params,
                                  std::span<const Project> snapshots,
                                  const std::filesystem::path& root,
                                  const ClientContext& client, bool grouped) {
        const bool observationRequest = method == "listen" || method == "observe" ||
                                       method == "analyze" || method == "compare";
        if (observationRequest && !allowed(client)) {
            return failure("FORBIDDEN", "observation permission and a client scope are required");
        }
        if (method != "listen" && method != "observe" && method != "analyze" &&
            method != "compare" && method != "render" && method != "execute") {
            return failure("UNSUPPORTED_METHOD", "observation method is not implemented");
        }
        if (!params.is_object() || snapshots.empty()) {
            return failure("INVALID_PARAMS", "observation parameters and authorized snapshots are required");
        }
        if ((method == "compare") != grouped || (grouped && snapshots.size() < 2) ||
            (!grouped && snapshots.size() != 1)) {
            return failure("INVALID_PARAMS", "compare requires a separately authorized member group");
        }
        const bool requiresIdempotencyKey = method == "analyze" || method == "compare" ||
                                            method == "render" || method == "execute";
        std::string idempotencyMapKey;
        std::string idempotencyFingerprint;
        if (requiresIdempotencyKey) {
            const std::string key = stringValue(params, "idempotency_key");
            if (key.empty() || key.size() > 128 || !params.contains("idempotency_key") ||
                !params.at("idempotency_key").is_string()) {
                return failure("INVALID_PARAMS", "this observation method requires a bounded idempotency_key");
            }
            idempotencyFingerprint = params.dump();
            if (idempotencyFingerprint.size() > 4ULL * 1024ULL * 1024ULL) {
                return failure("RESOURCE_LIMIT", "idempotent observation parameters exceed the bounded request size");
            }
            idempotencyFingerprint += "\n" + snapshots.front().id + "\n" + root.lexically_normal().string();
            for (const auto& project : snapshots) idempotencyFingerprint += "\n" + project.revisionId;
            const std::string owner = ownerKey(client);
            idempotencyMapKey = std::to_string(owner.size()) + ":" + owner + ":" + key;
        }

        if (method == "render" || method == "execute") {
            const bool sessionAllowed = method == "render"
                ? (client.trustedUser || client.permissions.contains(Permission::render))
                : (client.trustedUser || client.permissions.contains(Permission::execute));
            if (!sessionAllowed || !client.jobAuthority || client.jobAuthority->revoked()) {
                return failure("FORBIDDEN", "authorized job permission and grant are required");
            }
            if ((method == "render" && !client.jobAuthority->exportAllowed()) ||
                (method == "execute" && !client.jobAuthority->scriptAllowed())) {
                return failure("FORBIDDEN", "authorized job grant does not permit this operation");
            }
        }

        for (const Project& project : snapshots) {
            if (project.tracks.size() > 4096 || project.devices.size() > 16'384 ||
                project.clips.size() > 200'000 || project.patterns.size() > 100'000 ||
                project.assets.size() > 4096) {
                return failure("RESOURCE_LIMIT", "project exceeds the bounded observation graph limits");
            }
            std::size_t noteCount = 0;
            for (const auto& pattern : project.patterns) {
                if (pattern.notes.size() > 1'000'000 - noteCount) {
                    return failure("RESOURCE_LIMIT", "project exceeds the bounded observation note limit");
                }
                noteCount += pattern.notes.size();
            }
            if (project.id != snapshots.front().id) {
                return failure("INVALID_PARAMS", "compare members must belong to the same project");
            }
        }

        if (method == "listen") {
            if (auto error = validateListen(params, snapshots.front()); error.has_value()) return *error;
        } else if (method == "observe") {
            if (auto error = validateObserve(params, snapshots.front()); error.has_value()) return *error;
        } else if (method == "analyze") {
            if (auto error = validateAnalyze(params, snapshots.front(), client.trustedUser); error.has_value()) return *error;
            if (params.contains("revision") &&
                stringValue(params, "revision") != snapshots.front().revisionId) {
                return failure("INVALID_PARAMS", "requested revision does not match the authorized snapshot");
            }
        } else if (method == "compare") {
            if (auto error = validateCompare(params, snapshots, client.trustedUser); error.has_value()) return *error;
        }
        if (!requestedMediaAllowed(method, params, client)) {
            return failure("FORBIDDEN", "requested media modality or delivery representation was not negotiated");
        }

        auto preparedJob = std::make_shared<Job>();
        preparedJob->owner = ownerKey(client);
        preparedJob->method = std::string(method);
        preparedJob->auditionRequested = grouped && boolean(params, "audition_group", false);
        preparedJob->projectId = snapshots.front().id;
        if (grouped) {
            preparedJob->memberSnapshots.assign(snapshots.begin(), snapshots.end());
            preparedJob->memberSpecs = params.value("members", Json::array()).get<std::vector<Json>>();
            preparedJob->groupId = nextGroupId();
            preparedJob->memberObservationIds.reserve(snapshots.size());
            for (std::size_t index = 0; index < snapshots.size(); ++index) {
                preparedJob->memberObservationIds.push_back(nextId());
            }
        } else {
            preparedJob->snapshot = snapshots.front();
        }
        preparedJob->root = root.lexically_normal();
        preparedJob->params = params;
        preparedJob->idempotencyMapKey = idempotencyMapKey;
        preparedJob->idempotencyFingerprint = idempotencyFingerprint;
        if (method == "listen" || method == "observe") {
            Json capturedParams = Json::object();
            const auto copyKeys = [&params, &capturedParams](std::initializer_list<std::string_view> keys) {
                for (const auto key : keys) {
                    if (params.contains(std::string(key))) {
                        capturedParams[std::string(key)] = params.at(std::string(key));
                    }
                }
            };
            if (method == "listen") {
                copyKeys({"signal", "sample_rate", "duration_seconds", "start_seconds", "start_frame",
                          "gain_db", "format", "channel", "track_id", "track_ids", "solo", "bus_id",
                          "device_id", "stage", "tap_id", "include_reference", "branch", "revision"});
            } else {
                copyKeys({"view", "width", "height", "start_beat", "duration_beats",
                          "sample_rate", "branch", "revision"});
            }
            preparedJob->params = std::move(capturedParams);
        }
        if (method == "render" || method == "execute") preparedJob->params.erase("idempotency_key");
        preparedJob->authorityRequired = method == "render" || method == "execute";
        preparedJob->authority = preparedJob->authorityRequired ? client.jobAuthority : nullptr;
        preparedJob->sessionRenderPermission = client.trustedUser || client.permissions.contains(Permission::render);
        preparedJob->sessionExecutePermission = client.trustedUser || client.permissions.contains(Permission::execute);
        preparedJob->sessionBranchWritePermission = client.trustedUser ||
            client.permissions.contains(Permission::writeBranch) ||
            client.permissions.contains(Permission::writeMain);
        preparedJob->updated = Clock::now();
        preparedJob->deadline = preparedJob->updated + options.maximumJobRuntime;

        std::vector<std::filesystem::path> removed;
        std::shared_ptr<Job> job;
        Json rejection;
        bool replay = false;
        {
            std::lock_guard lock(mutex);
            if (shuttingDown) {
                rejection = failure("UNAVAILABLE", "observation provider is stopped");
            } else {
                pruneExpiredLocked(removed);
                if (!idempotencyMapKey.empty()) {
                    const auto keyed = idempotencyJobs.find(idempotencyMapKey);
                    if (keyed != idempotencyJobs.end()) {
                        const auto existing = jobs.find(keyed->second);
                        if (existing != jobs.end()) {
                            if (existing->second->owner == ownerKey(client) &&
                                existing->second->method == method &&
                                existing->second->idempotencyFingerprint == idempotencyFingerprint) {
                                job = existing->second;
                                replay = true;
                            } else {
                                rejection = failure("IDEMPOTENCY_KEY_REUSED",
                                    "idempotency_key was already used for a different authorized request");
                            }
                        } else {
                            idempotencyJobs.erase(keyed);
                        }
                    }
                }
                if (rejection.is_null() && !replay && queue.size() >= options.maxQueuedJobs) {
                    rejection = failure("BUSY", "observation queue is full");
                }
                if (rejection.is_null() && !replay && jobs.size() >= options.maxRetainedJobs) {
                    auto victim = jobs.end();
                    for (auto it = jobs.begin(); it != jobs.end(); ++it) {
                        const auto state = it->second->state;
                        if (!it->second->workerActive && it->second->activeReaders == 0 &&
                            (state == State::completed || state == State::failed || state == State::cancelled)) {
                            if (victim == jobs.end() || it->second->updated < victim->second->updated) victim = it;
                        }
                    }
                    if (victim == jobs.end()) {
                        rejection = failure("BUSY", "all retained observation slots are active");
                    } else {
                        collectArtifactPaths(*victim->second, removed);
                        eraseIdempotencyLocked(*victim->second);
                        jobs.erase(victim);
                    }
                }
                if (rejection.is_null() && !replay) {
                    preparedJob->id = nextId();
                    Json accepted{{"accepted", true}, {"job_id", preparedJob->id},
                                  {"observation_id", preparedJob->id},
                                  {"state", "queued"}, {"progress", 0.0}};
                    if (grouped) {
                        accepted["group_id"] = preparedJob->groupId;
                        accepted["member_observation_ids"] = preparedJob->memberObservationIds;
                    } else {
                        accepted["revision"] = snapshots.front().revisionId;
                    }
                    preparedJob->submissionResponse = std::move(accepted);
                    job = preparedJob;
                    jobs.emplace(job->id, job);
                    queue.push_back(job);
                    if (!idempotencyMapKey.empty()) idempotencyJobs[idempotencyMapKey] = job->id;
                }
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        if (!rejection.is_null()) return rejection;
        if (replay) return job->submissionResponse;
        condition.notify_one();
        return job->submissionResponse;
    }

    [[nodiscard]] Json submitGroup(std::string_view method, const Json& params,
                                   std::span<const Project> snapshots,
                                   const std::filesystem::path& root,
                                   const ClientContext& client) {
        if (!allowed(client)) return failure("FORBIDDEN", "compare requires observation permission");
        if (method != "compare") return failure("UNSUPPORTED_METHOD", "only compare accepts a project group");
        return enqueueJob(method, params, snapshots, root, client, true);
    }
    [[nodiscard]] std::optional<Json> validateListen(const Json& params, const Project& project) const {
        if (!objectHasOnlyKeys(params, {"signal", "track_id", "track_ids", "solo", "bus_id",
                "device_id", "tap_id", "stage", "start_frame", "start_seconds", "duration_seconds",
                "sample_rate", "gain_db", "format", "include_reference", "channel", "branch", "revision"})) {
            return failure("INVALID_PARAMS", "listen contains an unknown key or is not an object");
        }
        if (params.contains("signal") && !params.at("signal").is_string()) {
            return failure("INVALID_PARAMS", "signal must be a string");
        }
        const std::string signal = stringValue(params, "signal", "master");
        if (signal != "master" && signal != "track" && signal != "tracks" && signal != "solo" &&
            signal != "bus" && signal != "device" && signal != "tap") {
            return failure("INVALID_PARAMS", "signal must be master, track, tracks, solo, bus, device, or tap");
        }
        for (const std::string_view key : {"track_id", "bus_id", "device_id", "tap_id", "stage", "branch", "revision"}) {
            if (params.contains(std::string(key)) &&
                (!params.at(std::string(key)).is_string() || params.at(std::string(key)).get<std::string>().empty())) {
                return failure("INVALID_PARAMS", std::string(key) + " must be a non-empty string");
            }
        }
        if (params.contains("revision") && stringValue(params, "revision") != project.revisionId) {
            return failure("INVALID_PARAMS", "requested revision does not match the authorized snapshot");
        }
        if (params.contains("solo") && !params.at("solo").is_boolean()) {
            return failure("INVALID_PARAMS", "solo must be boolean");
        }
        if (params.contains("include_reference") && !params.at("include_reference").is_boolean()) {
            return failure("INVALID_PARAMS", "include_reference must be boolean");
        }
        const auto sampleRate = unsignedInteger(params, "sample_rate");
        if (params.contains("sample_rate") && !sampleRate) {
            return failure("INVALID_PARAMS", "sample_rate must be a positive integer");
        }
        if (sampleRate && (*sampleRate < options.minimumSampleRate ||
                           *sampleRate > options.maximumSampleRate)) {
            return failure("INVALID_PARAMS", "sample_rate is outside the configured safe range");
        }
        const double duration = number(params, "duration_seconds").value_or(5.0);
        if ((params.contains("duration_seconds") && !number(params, "duration_seconds")) ||
            duration <= 0.0 || duration > options.maximumDurationSeconds) {
            return failure("INVALID_PARAMS", "duration_seconds is outside the configured limit");
        }
        if (const auto start = number(params, "start_seconds"); start &&
            (*start < 0.0 || *start > static_cast<double>(kMaximumStartSeconds))) {
            return failure("INVALID_PARAMS", "start_seconds is outside the configured limit");
        }
        if (params.contains("start_seconds") && !number(params, "start_seconds")) {
            return failure("INVALID_PARAMS", "start_seconds must be a finite number");
        }
        if (params.contains("start_frame") && !unsignedInteger(params, "start_frame")) {
            return failure("INVALID_PARAMS", "start_frame must be a non-negative integer");
        }
        if (params.contains("start_frame") && params.contains("start_seconds")) {
            return failure("INVALID_PARAMS", "use either start_frame or start_seconds, not both");
        }
        const std::uint32_t effectiveRate = sampleRate ? static_cast<std::uint32_t>(*sampleRate) :
            std::clamp(project.sampleRate, options.minimumSampleRate, options.maximumSampleRate);
        const auto maximumStartFrame = static_cast<std::uint64_t>(effectiveRate) * kMaximumStartSeconds;
        if (unsignedInteger(params, "start_frame").value_or(0) > maximumStartFrame) {
            return failure("INVALID_PARAMS", "start_frame is outside the configured limit");
        }
        const auto gain = number(params, "gain_db");
        if (params.contains("gain_db") && !gain) return failure("INVALID_PARAMS", "gain_db must be finite");
        if (gain && (*gain < -60.0 || *gain > 12.0)) {
            return failure("INVALID_PARAMS", "gain_db must be within -60..12 dB");
        }
        if (params.contains("format") && !params.at("format").is_string()) {
            return failure("INVALID_PARAMS", "format must be a string");
        }
        try {
            (void)parseEncoding(stringValue(params, "format", "float32"));
        } catch (const std::exception& error) {
            return failure("INVALID_PARAMS", error.what());
        }
        if (params.contains("channel") && !params.at("channel").is_string()) {
            return failure("INVALID_PARAMS", "channel must be a string");
        }
        const std::string channel = stringValue(params, "channel", "stereo");
        if (channel != "stereo" && channel != "left" && channel != "right" &&
            channel != "mid" && channel != "side" && channel != "mono") {
            return failure("INVALID_PARAMS", "channel must be stereo, left, right, mid, side, or mono");
        }

        const bool trackId = params.contains("track_id");
        const bool trackIds = params.contains("track_ids");
        const bool busId = params.contains("bus_id");
        const bool deviceId = params.contains("device_id");
        const bool tapId = params.contains("tap_id");
        const bool hasStage = params.contains("stage");
        const bool hasSolo = params.contains("solo");
        const auto noOtherSelector = [&](bool track, bool tracks, bool bus, bool device, bool tap,
                                         bool solo, bool stage) {
            return trackId == track && trackIds == tracks && busId == bus &&
                   deviceId == device && tapId == tap && (!hasSolo || solo) && (!hasStage || stage);
        };
        if (signal == "master") {
            if (!noOtherSelector(false, false, false, false, false, false, false)) {
                return failure("INVALID_PARAMS", "master signal does not accept track, bus, device, tap, solo, or stage selectors");
            }
        } else if (signal == "track") {
            if (!noOtherSelector(true, false, false, false, false, true, false)) {
                return failure("INVALID_PARAMS", "track signal requires only track_id and optional solo");
            }
            const Track* track = findTrack(project, stringValue(params, "track_id"));
            if (!track || track->kind == TrackKind::bus || track->kind == TrackKind::master ||
                (track->kind == TrackKind::reference && !boolean(params, "include_reference", false))) {
                return failure("INVALID_PARAMS", "track_id must identify an audible project track");
            }
        } else if (signal == "tracks" || signal == "solo") {
            if (!noOtherSelector(false, true, false, false, false, true, false) ||
                (hasSolo && !boolean(params, "solo", false))) {
                return failure("INVALID_PARAMS", "tracks/solo signal requires track_ids and cannot disable solo");
            }
            const auto found = params.find("track_ids");
            if (found == params.end() || !found->is_array() || found->empty() || found->size() > 64) {
                return failure("INVALID_PARAMS", "track_ids must contain 1..64 track IDs");
            }
            std::set<std::string, std::less<>> unique;
            for (const auto& item : *found) {
                if (!item.is_string()) return failure("INVALID_PARAMS", "track_ids entries must be strings");
                const std::string id = item.get<std::string>();
                const Track* track = findTrack(project, id);
                if (!track || !unique.insert(id).second || track->kind == TrackKind::bus ||
                    track->kind == TrackKind::master ||
                    (track->kind == TrackKind::reference && !boolean(params, "include_reference", false))) {
                    return failure("INVALID_PARAMS", "track_ids must identify unique audible project tracks");
                }
            }
        } else if (signal == "bus") {
            if (!noOtherSelector(false, false, true, false, false, true, false)) {
                return failure("INVALID_PARAMS", "bus signal requires only bus_id and optional solo");
            }
            const Track* track = findTrack(project, stringValue(params, "bus_id"));
            if (!track || track->kind != TrackKind::bus) {
                return failure("INVALID_PARAMS", "bus_id must identify a bus track");
            }
        } else if (signal == "device") {
            if (!noOtherSelector(false, false, false, true, false, true, true)) {
                return failure("INVALID_PARAMS", "device signal requires device_id, optional stage, and optional solo");
            }
            if (!findDevice(project, stringValue(params, "device_id"))) {
                return failure("INVALID_PARAMS", "device_id must identify a project device");
            }
            if (!boolean(params, "include_reference", false) &&
                isReferenceSourceId(project, stringValue(params, "device_id"))) {
                return failure("INVALID_PARAMS", "reference device selectors require include_reference=true");
            }
            const std::string stage = stringValue(params, "stage", "after");
            if (stage != "before" && stage != "after") {
                return failure("UNSUPPORTED_TAP", "device stage must be before or after");
            }
        } else {
            if (!noOtherSelector(false, false, false, false, true, false, true)) {
                return failure("INVALID_PARAMS", "tap signal requires only tap_id and optional stage");
            }
            const std::string id = stringValue(params, "tap_id");
            const bool isDevice = findDevice(project, id) != nullptr;
            const bool exists = id == "master" || findTrack(project, id) != nullptr || isDevice;
            if (!exists) return failure("INVALID_PARAMS", "tap_id must identify master, a track, or a device");
            if (!boolean(params, "include_reference", false) && isReferenceSourceId(project, id)) {
                return failure("INVALID_PARAMS", "reference tap selectors require include_reference=true");
            }
            const std::string stage = stringValue(params, "stage", "after");
            if (stage != "before" && stage != "after") {
                return failure("UNSUPPORTED_TAP", "tap stage must be before or after");
            }
            if (stage == "before" && !isDevice) {
                return failure("INVALID_PARAMS", "stage before is only valid for a device tap");
            }
        }
        if (params.contains("branch") && stringValue(params, "branch").empty()) {
            return failure("INVALID_PARAMS", "branch must be a non-empty string");
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Json> validateObserve(const Json& params, const Project& project) const {
        if (!objectHasOnlyKeys(params, {"view", "width", "height", "start_beat", "duration_beats",
                                        "sample_rate", "branch", "revision"})) {
            return failure("INVALID_PARAMS", "observe contains an unknown key or is not an object");
        }
        if (params.contains("view") && !params.at("view").is_string()) {
            return failure("INVALID_PARAMS", "view must be a string");
        }
        const std::string view = stringValue(params, "view", "arrangement");
        if (view != "arrangement") {
            return failure("UNSUPPORTED_VIEW", "observe supports only arrangement; use analyze views for PCM views");
        }
        const auto width = unsignedInteger(params, "width").value_or(1280);
        const auto height = unsignedInteger(params, "height").value_or(720);
        if (width < 320 || height < 200 || width > options.maximumImageDimension ||
            height > options.maximumImageDimension || width > options.maximumImagePixels / height) {
            return failure("INVALID_PARAMS", "image dimensions exceed the configured safe range");
        }
        if ((params.contains("width") && !unsignedInteger(params, "width")) ||
            (params.contains("height") && !unsignedInteger(params, "height"))) {
            return failure("INVALID_PARAMS", "width and height must be positive integers");
        }
        const auto start = number(params, "start_beat");
        if (params.contains("start_beat") && (!start || *start < 0.0)) {
            return failure("INVALID_PARAMS", "start_beat must be finite and non-negative");
        }
        const auto duration = number(params, "duration_beats");
        if (params.contains("duration_beats") && (!duration || *duration <= 0.0 || *duration > 1024.0)) {
            return failure("INVALID_PARAMS", "duration_beats must be finite and within 0..1024");
        }
        const auto requestedRate = unsignedInteger(params, "sample_rate");
        if (params.contains("sample_rate") &&
            (!requestedRate || *requestedRate > std::numeric_limits<std::uint32_t>::max() ||
             *requestedRate < options.minimumSampleRate ||
             *requestedRate > options.maximumSampleRate)) {
            return failure("INVALID_PARAMS", "sample_rate is outside the configured safe range");
        }
        for (const std::string_view key : {"branch", "revision"}) {
            if (params.contains(std::string(key)) &&
                (!params.at(std::string(key)).is_string() || params.at(std::string(key)).get<std::string>().empty())) {
                return failure("INVALID_PARAMS", std::string(key) + " must be a non-empty string");
            }
        }
        if (params.contains("revision") && stringValue(params, "revision") != project.revisionId) {
            return failure("INVALID_PARAMS", "requested revision does not match the authorized snapshot");
        }
        return std::nullopt;
    }

    [[nodiscard]] bool objectHasOnlyKeys(const Json& object,
                                        std::initializer_list<std::string_view> keys) const {
        if (!object.is_object()) return false;
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (std::find(keys.begin(), keys.end(), it.key()) == keys.end()) return false;
        }
        return true;
    }

    [[nodiscard]] std::optional<Json> validateAnalyze(const Json& params,
                                                       const Project& project, bool trusted) const {
        if (!objectHasOnlyKeys(params, {"idempotency_key", "branch", "revision", "seed",
                "start_frame", "end_frame", "signal", "channel", "sample_rate", "gain_db",
                "format", "include_reference", "outputs", "views", "taps", "tap_preview_points",
                "analysis", "width", "height"})) {
            return failure("INVALID_PARAMS", "analyze contains an unknown key or is not an object");
        }
        if ((!trusted && !clientBranchAllowed(params, project)) ||
            (params.contains("branch") && !clientBranchAllowed(params, project))) {
            return failure("FORBIDDEN", "analyze requires an authorized project branch");
        }
        const auto start = unsignedInteger(params, "start_frame");
        const auto end = unsignedInteger(params, "end_frame");
        if (!start || !end || *end <= *start) {
            return failure("INVALID_PARAMS", "analyze requires a non-empty half-open start_frame/end_frame window");
        }
        const auto requestedRate = unsignedInteger(params, "sample_rate");
        if (params.contains("sample_rate") && !requestedRate) {
            return failure("INVALID_PARAMS", "sample_rate must be an unsigned integer");
        }
        const std::uint32_t sampleRate = requestedRate
            ? static_cast<std::uint32_t>(*requestedRate)
            : std::clamp(project.sampleRate, options.minimumSampleRate, options.maximumSampleRate);
        if ((requestedRate && (*requestedRate > std::numeric_limits<std::uint32_t>::max())) ||
            sampleRate < options.minimumSampleRate || sampleRate > options.maximumSampleRate) {
            return failure("INVALID_PARAMS", "sample_rate is outside the configured range");
        }
        if (params.contains("seed") && !unsignedInteger(params, "seed")) {
            return failure("INVALID_PARAMS", "seed must be an unsigned 64-bit integer");
        }
        const std::uint64_t maxFrames = static_cast<std::uint64_t>(
            std::ceil(options.maximumDurationSeconds * static_cast<double>(sampleRate)));
        if (*end - *start > maxFrames ||
            *start > static_cast<std::uint64_t>(sampleRate) * kMaximumStartSeconds) {
            return failure("INVALID_PARAMS", "analyze frame window exceeds configured duration/start limits");
        }
        if (!params.contains("signal") || !params.at("signal").is_object()) {
            return failure("INVALID_PARAMS", "analyze requires a tagged signal object");
        }
        const Json& signal = params.at("signal");
        const std::string kind = stringValue(signal, "kind");
        if (kind.empty()) return failure("INVALID_PARAMS", "signal.kind is required");
        if (!objectHasOnlyKeys(signal, {"kind", "track_id", "track_ids", "bus_id", "device_id",
                                        "probe_id", "stage", "solo"})) {
            return failure("INVALID_PARAMS", "signal contains an unknown selector");
        }
        if (kind == "master") {
            if (signal.size() != 1) return failure("INVALID_PARAMS", "master signal accepts only kind");
        } else if (kind == "track") {
            const bool singleTrack = signal.contains("track_id");
            const bool multipleTracks = signal.contains("track_ids");
            if (singleTrack == multipleTracks || signal.size() != 3 ||
                !signal.contains("solo") || !signal.at("solo").is_boolean()) {
                return failure("INVALID_PARAMS", "track signal requires one track selector and explicit solo boolean");
            }
            if (singleTrack) {
                const std::string id = stringValue(signal, "track_id");
                const Track* track = findTrack(project, id);
                if (!track || track->kind == TrackKind::bus || track->kind == TrackKind::master ||
                    (track->kind == TrackKind::reference && !boolean(params, "include_reference", false))) {
                    return failure("INVALID_PARAMS", "track_id must identify an audible project track");
                }
            } else {
                const auto tracks = signal.find("track_ids");
                if (!boolean(signal, "solo", false) || tracks == signal.end() || !tracks->is_array() ||
                    tracks->empty() || tracks->size() > 64) {
                    return failure("INVALID_PARAMS", "multi-track signal requires solo:true and 1..64 track_ids");
                }
                std::set<std::string, std::less<>> unique;
                for (const auto& item : *tracks) {
                    if (!item.is_string()) return failure("INVALID_PARAMS", "track_ids entries must be strings");
                    const std::string id = item.get<std::string>();
                    const Track* track = findTrack(project, id);
                    if (!track || !unique.insert(id).second || track->kind == TrackKind::bus ||
                        track->kind == TrackKind::master ||
                        (track->kind == TrackKind::reference && !boolean(params, "include_reference", false))) {
                        return failure("INVALID_PARAMS", "track_ids must identify unique audible project tracks");
                    }
                }
            }
        } else if (kind == "bus") {
            const std::string id = stringValue(signal, "bus_id");
            const Track* bus = findTrack(project, id);
            if (!bus || bus->kind != TrackKind::bus || signal.size() != 3 ||
                !signal.contains("solo") || !signal.at("solo").is_boolean()) {
                return failure("INVALID_PARAMS", "bus signal requires a bus_id and explicit solo boolean");
            }
        } else if (kind == "device") {
            const std::string id = stringValue(signal, "device_id");
            const std::string stage = stringValue(signal, "stage");
            if (!findDevice(project, id) || signal.size() != 4 ||
                (stage != "before" && stage != "after") ||
                !signal.contains("solo") || !signal.at("solo").is_boolean()) {
                return failure("INVALID_PARAMS", "device signal requires device_id, stage, and explicit solo boolean");
            }
        } else if (kind == "probe") {
            const std::string id = stringValue(signal, "probe_id");
            if (id.empty() || id.size() > 256 || signal.size() != 2) {
                return failure("INVALID_PARAMS", "probe signal requires a bounded Graph probe_id");
            }
        } else {
            return failure("INVALID_PARAMS", "signal.kind must be master, track, bus, device, or probe");
        }

        if (params.contains("channel")) {
            const std::string channel = stringValue(params, "channel");
            if (!params.at("channel").is_string() ||
                (channel != "stereo" && channel != "left" && channel != "right" &&
                 channel != "mid" && channel != "side")) {
                return failure("INVALID_PARAMS", "channel must be stereo, left, right, mid, or side");
            }
        }
        const auto gain = number(params, "gain_db");
        if (params.contains("gain_db") && !gain) return failure("INVALID_PARAMS", "gain_db must be finite");
        if (gain && (*gain < -60.0 || *gain > 12.0)) {
            return failure("INVALID_PARAMS", "gain_db must be within -60..12 dB");
        }
        if (params.contains("format")) {
            if (!params.at("format").is_string()) return failure("INVALID_PARAMS", "format must be a string");
            try {
                (void)parseEncoding(stringValue(params, "format"));
            } catch (const std::exception& error) {
                return failure("INVALID_PARAMS", error.what());
            }
        }
        if (params.contains("include_reference") && !params.at("include_reference").is_boolean()) {
            return failure("INVALID_PARAMS", "include_reference must be boolean");
        }
        if (!boolean(params, "include_reference", false)) {
            const std::string selectorKind = stringValue(params.at("signal"), "kind");
            if ((selectorKind == "device" &&
                 isReferenceSourceId(project, stringValue(params.at("signal"), "device_id"))) ||
                (selectorKind == "probe" &&
                 isReferenceSourceId(project, stringValue(params.at("signal"), "probe_id")))) {
                return failure("INVALID_PARAMS", "reference signal selectors require include_reference=true");
            }
            if (params.contains("taps") && params.at("taps").is_array()) {
                for (const Json& tap : params.at("taps")) {
                    if (tap.is_string() && isReferenceSourceId(project, tap.get<std::string>())) {
                        return failure("INVALID_PARAMS", "reference probe selectors require include_reference=true");
                    }
                }
            }
        }

        const auto validateNames = [](const Json& array, std::initializer_list<std::string_view> allowed,
                                      std::string_view field) -> std::optional<Json> {
            if (!array.is_array()) return failure("INVALID_PARAMS", std::string(field) + " must be an array");
            std::set<std::string, std::less<>> unique;
            for (const auto& item : array) {
                if (!item.is_string()) return failure("INVALID_PARAMS", std::string(field) + " entries must be strings");
                const std::string value = item.get<std::string>();
                if (std::find(allowed.begin(), allowed.end(), value) == allowed.end() ||
                    !unique.insert(value).second) {
                    return failure("INVALID_PARAMS", std::string(field) + " contains an unsupported or duplicate value");
                }
            }
            return std::nullopt;
        };
        if (params.contains("outputs")) {
            if (auto error = validateNames(params.at("outputs"),
                    {"audio", "metrics", "routing", "envelope", "midi", "automation"}, "outputs")) return error;
        }
        if (params.contains("views")) {
            if (auto error = validateNames(params.at("views"),
                    {"waveform", "spectrum", "spectrogram", "phase", "piano_roll",
                     "automation", "device_chain", "mixer"}, "views")) return error;
        }
        const auto tapPreview = unsignedInteger(params, "tap_preview_points").value_or(0);
        if (params.contains("tap_preview_points") && !unsignedInteger(params, "tap_preview_points")) {
            return failure("INVALID_PARAMS", "tap_preview_points must be an unsigned integer");
        }
        if (tapPreview > options.maximumProbePreviewPoints) {
            return failure("INVALID_PARAMS", "tap_preview_points exceeds the configured cap");
        }
        if (params.contains("taps")) {
            const auto& taps = params.at("taps");
            if (!taps.is_array() || taps.size() > options.maximumProbeSources) {
                return failure("INVALID_PARAMS", "taps must be an array within the configured probe cap");
            }
            std::set<std::string, std::less<>> unique;
            for (const auto& tap : taps) {
                if (!tap.is_string()) return failure("INVALID_PARAMS", "taps entries must be Graph probe IDs");
                const std::string id = tap.get<std::string>();
                if (id.empty() || id.size() > 256 || !unique.insert(id).second) {
                    return failure("INVALID_PARAMS", "taps contains an empty, overlong, or duplicate probe ID");
                }
            }
        }
        if (params.contains("analysis")) {
            const auto& analysisOptions = params.at("analysis");
            if (!objectHasOnlyKeys(analysisOptions, {"fft_size", "fft_hop_size", "level_window_ms"})) {
                return failure("INVALID_PARAMS", "analysis settings contain an unknown key");
            }
            const auto fftSize = unsignedInteger(analysisOptions, "fft_size");
            const auto fftHop = unsignedInteger(analysisOptions, "fft_hop_size");
            const auto levelWindow = unsignedInteger(analysisOptions, "level_window_ms");
            if ((analysisOptions.contains("fft_size") && (!fftSize || *fftSize < 256 || *fftSize > 32768 ||
                 (*fftSize & (*fftSize - 1)) != 0)) ||
                (analysisOptions.contains("fft_hop_size") && (!fftHop || *fftHop == 0 || *fftHop > 32768)) ||
                (analysisOptions.contains("level_window_ms") && (!levelWindow || *levelWindow == 0 ||
                 *levelWindow > 10'000))) {
                return failure("INVALID_PARAMS", "analysis settings are outside the safe numeric range");
            }
            if (fftHop.value_or(512) > fftSize.value_or(2048)) {
                return failure("INVALID_PARAMS", "fft_hop_size may not exceed fft_size");
            }
        }
        if (arrayContains(params, "views", "spectrum") ||
            arrayContains(params, "views", "spectrogram")) {
            const Json settings = params.value("analysis", Json::object());
            const std::uint64_t fftSize = unsignedInteger(settings, "fft_size").value_or(2048);
            const std::uint64_t fftHop = unsignedInteger(settings, "fft_hop_size").value_or(512);
            const std::uint64_t frames = 1 + (*end - *start - 1) / fftHop;
            const std::uint64_t bins = fftSize / 2 + 1;
            if (frames > views::maximumSpectrumFrames ||
                bins > views::maximumSpectrumValues ||
                frames > views::maximumSpectrumValues / bins) {
                return failure("RESOURCE_LIMIT",
                    "spectrum views support at most 8192 STFT frames and 8388608 matrix values");
            }
        }
        const auto width = unsignedInteger(params, "width").value_or(1280);
        const auto height = unsignedInteger(params, "height").value_or(720);
        if ((params.contains("width") && !unsignedInteger(params, "width")) ||
            (params.contains("height") && !unsignedInteger(params, "height")) ||
            width < 320 || height < 200 || width > options.maximumImageDimension ||
            height > options.maximumImageDimension || width > options.maximumImagePixels / height) {
            return failure("INVALID_PARAMS", "image dimensions exceed the configured safe range");
        }
        if (params.contains("branch") && !params.at("branch").is_string()) {
            return failure("INVALID_PARAMS", "branch must be a string");
        }
        if (params.contains("revision") && !params.at("revision").is_string()) {
            return failure("INVALID_PARAMS", "revision must be a string");
        }
        return std::nullopt;
    }

    [[nodiscard]] bool clientBranchAllowed(const Json& params, const Project&) const {
        if (!params.contains("branch") || !params.at("branch").is_string() ||
            params.at("branch").get<std::string>().empty()) {
            return false;
        }
        return true;
    }

    [[nodiscard]] std::optional<Json> validateCompare(const Json& params,
                                                       std::span<const Project> snapshots, bool trusted) const {
        if (!objectHasOnlyKeys(params, {"idempotency_key", "members", "seed", "start_frame", "end_frame",
                "signal", "channel", "sample_rate", "gain_db", "format", "include_reference", "outputs",
                "views", "taps", "tap_preview_points", "analysis", "width", "height", "match",
                "difference", "audition_group"})) {
            return failure("INVALID_PARAMS", "compare contains an unknown key or is not an object");
        }
        const auto members = params.find("members");
        if (members == params.end() || !members->is_array() || members->size() != snapshots.size() ||
            snapshots.size() < 2 || snapshots.size() > 3) {
            return failure("INVALID_PARAMS", "compare requires 2..3 separately authorized members");
        }
        std::set<std::string, std::less<>> memberIds;
        for (std::size_t index = 0; index < snapshots.size(); ++index) {
            const Json& member = members->at(index);
            if (!objectHasOnlyKeys(member, {"member_id", "branch", "revision", "preview", "base_revision",
                                            "transaction_id", "committed"}) ||
                !member.contains("member_id") || !member.at("member_id").is_string() ||
                !member.contains("branch") || !member.at("branch").is_string() ||
                !member.contains("preview") || !member.at("preview").is_boolean() ||
                !member.contains("committed") || !member.at("committed").is_boolean()) {
                return failure("INVALID_PARAMS", "compare member provenance was not Session-normalized");
            }
            const std::string memberId = member.at("member_id").get<std::string>();
            const std::string branch = member.at("branch").get<std::string>();
            const bool preview = member.at("preview").get<bool>();
            const bool committed = member.at("committed").get<bool>();
            if (memberId.empty() || !memberIds.insert(memberId).second || branch.empty() ||
                committed == preview) {
                return failure("INVALID_PARAMS", "compare member identity or committed/preview state is invalid");
            }
            if (preview) {
                const std::string baseRevision = stringValue(member, "base_revision");
                if (baseRevision.empty() || !member.contains("base_revision") ||
                    !member.at("base_revision").is_string() ||
                    !member.contains("transaction_id") || !member.at("transaction_id").is_string() ||
                    member.at("transaction_id").get<std::string>().empty() ||
                    (member.contains("revision") &&
                     (!member.at("revision").is_string() ||
                      member.at("revision").get<std::string>() != baseRevision)) ||
                    snapshots[index].revisionId != baseRevision) {
                    return failure("INVALID_PARAMS", "preview member must be pinned to its base revision and transaction");
                }
            } else if (!member.contains("revision") || !member.at("revision").is_string() ||
                       member.contains("base_revision") || member.contains("transaction_id") ||
                       snapshots[index].revisionId != member.at("revision").get<std::string>()) {
                return failure("INVALID_PARAMS", "committed member revision does not match its authorized snapshot");
            }
        }

        Json analyzeParams = params;
        analyzeParams.erase("members");
        analyzeParams.erase("match");
        analyzeParams.erase("difference");
        analyzeParams.erase("audition_group");
        if (!analyzeParams.contains("branch")) {
            analyzeParams["branch"] = members->at(0).at("branch");
        }
        if (auto error = validateAnalyze(analyzeParams, snapshots.front(), false)) return error;

        if (params.contains("audition_group") && !params.at("audition_group").is_boolean()) {
            return failure("INVALID_PARAMS", "audition_group must be boolean");
        }
        if (boolean(params, "audition_group", false) && !trusted) {
            return failure("FORBIDDEN", "audition_group is only available to trusted Studio");
        }
        if (params.contains("match")) {
            const Json& match = params.at("match");
            if (!objectHasOnlyKeys(match, {"enabled", "true_peak_ceiling_dbtp",
                                           "silence_gate_lufs", "minimum_window_ms"}) ||
                !match.contains("enabled") || !match.at("enabled").is_boolean()) {
                return failure("INVALID_PARAMS", "match requires a boolean enabled setting");
            }
            for (const std::string_view key : {"true_peak_ceiling_dbtp", "silence_gate_lufs"}) {
                if (match.contains(std::string(key)) && !number(match, key)) {
                    return failure("INVALID_PARAMS", "match threshold values must be finite numbers");
                }
            }
            const auto window = unsignedInteger(match, "minimum_window_ms");
            if (match.contains("minimum_window_ms") && (!window || *window == 0 || *window > 10'000)) {
                return failure("INVALID_PARAMS", "match minimum_window_ms is outside the safe range");
            }
        }
        if (params.contains("difference")) {
            const Json& difference = params.at("difference");
            if (!objectHasOnlyKeys(difference, {"reference_index", "candidate_index", "reference_start_frame",
                    "candidate_start_frame", "frame_count", "candidate_gain", "sign"}) ||
                !unsignedInteger(difference, "reference_index") ||
                !unsignedInteger(difference, "candidate_index") ||
                !unsignedInteger(difference, "reference_start_frame") ||
                !unsignedInteger(difference, "candidate_start_frame") ||
                !unsignedInteger(difference, "frame_count") || !number(difference, "candidate_gain") ||
                !difference.contains("sign") || !difference.at("sign").is_string()) {
                return failure("INVALID_PARAMS", "difference requires explicit indices, offsets, count, gain, and sign");
            }
            const auto reference = unsignedInteger(difference, "reference_index").value();
            const auto candidate = unsignedInteger(difference, "candidate_index").value();
            const auto frameCount = unsignedInteger(difference, "frame_count").value();
            const double candidateGain = number(difference, "candidate_gain").value();
            const std::uint64_t windowStart = unsignedInteger(params, "start_frame").value_or(0);
            const std::uint64_t windowEnd = unsignedInteger(params, "end_frame").value_or(0);
            const auto refStart = unsignedInteger(difference, "reference_start_frame").value();
            const auto candStart = unsignedInteger(difference, "candidate_start_frame").value();
            const std::string sign = stringValue(difference, "sign");
            if (reference >= snapshots.size() || candidate >= snapshots.size() || reference == candidate ||
                frameCount == 0 || candidateGain < 0.0 || candidateGain > 4.0 ||
                refStart < windowStart || candStart < windowStart ||
                refStart > windowEnd || candStart > windowEnd ||
                frameCount > windowEnd - refStart || frameCount > windowEnd - candStart ||
                (sign != "reference_minus_candidate" && sign != "candidate_minus_reference")) {
                return failure("INVALID_PARAMS", "difference offsets, count, indices, gain, or sign are invalid");
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] SignalSelection chooseSignal(const Json& params, const Project& project) const {
        const Json& signal = params.at("signal");
        SignalSelection selected;
        selected.kind = stringValue(signal, "kind");
        if (selected.kind == "master") {
            selected.tapId = "master";
        } else if (selected.kind == "track") {
            if (signal.contains("track_ids")) {
                selected.tapId = "master";
                for (const auto& id : signal.at("track_ids")) {
                    selected.soloTrackIds.push_back(id.get<std::string>());
                }
            } else {
                selected.tapId = stringValue(signal, "track_id");
                if (boolean(signal, "solo", false)) selected.soloTrackIds.push_back(selected.tapId);
            }
        } else if (selected.kind == "bus") {
            selected.tapId = stringValue(signal, "bus_id");
            if (boolean(signal, "solo", false)) selected.soloTrackIds.push_back(selected.tapId);
        } else if (selected.kind == "device") {
            const std::string deviceId = stringValue(signal, "device_id");
            selected.tapId = stringValue(signal, "stage") == "before" ? deviceId + "/dry" : deviceId;
            if (boolean(signal, "solo", false)) {
                for (const auto& track : project.tracks) {
                    if (std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) != track.deviceIds.end()) {
                        selected.soloTrackIds.push_back(track.id);
                        break;
                    }
                }
            }
        } else if (selected.kind == "probe") {
            selected.probe = true;
            selected.probeId = stringValue(signal, "probe_id");
        }
        return selected;
    }
    [[nodiscard]] bool isReferenceSourceId(const Project& project, std::string_view id) const {
        const std::size_t slash = id.find('/');
        const std::string_view base = id.substr(0, slash);
        const Track* track = findTrack(project, base);
        if (track != nullptr && track->kind == TrackKind::reference) return true;
        for (const Track& candidate : project.tracks) {
            if (candidate.kind == TrackKind::reference &&
                std::find(candidate.deviceIds.begin(), candidate.deviceIds.end(), base) !=
                    candidate.deviceIds.end()) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool selectsReferenceSource(const Project& project,
                                               const SignalSelection& selected,
                                               const Json& params) const {
        if (isReferenceSourceId(project, selected.tapId) ||
            (selected.probe && isReferenceSourceId(project, selected.probeId))) return true;
        for (const std::string& id : selected.soloTrackIds) {
            if (isReferenceSourceId(project, id)) return true;
        }
        if (params.contains("taps")) {
            for (const Json& item : params.at("taps")) {
                if (item.is_string() && isReferenceSourceId(project, item.get<std::string>())) return true;
            }
        }
        return false;
    }
    void validateSourceSnapshot(const Project& project) const {
        const ValidationResult validation = validate(project);
        if (validation.ok()) return;
        const ValidationIssue& issue = validation.issues.front();
        throw std::runtime_error("offline graph compile failed: " + issue.path + ": " + issue.message);
    }

    [[nodiscard]] std::vector<std::uint64_t> previewOffsets(std::uint64_t frameCount,
                                                             std::size_t requested) const {
        const std::size_t count = std::min<std::uint64_t>(requested, frameCount);
        std::vector<std::uint64_t> offsets;
        offsets.reserve(count);
        if (count == 0) return offsets;
        if (count == 1) {
            offsets.push_back(0);
            return offsets;
        }
        for (std::size_t index = 0; index < count; ++index) {
            offsets.push_back(static_cast<std::uint64_t>(
                (static_cast<long double>(index) * static_cast<long double>(frameCount - 1)) /
                static_cast<long double>(count - 1)));
        }
        return offsets;
    }
    [[nodiscard]] bool isEnvelopeProbe(const Project& project, std::string_view id) const {
        if (id.ends_with("/envelope") || id.ends_with("/envelope2")) return true;
        if (id.ends_with("/out") && id.size() > 4) {
            const std::string deviceId(id.substr(0, id.size() - 4));
            const Device* device = findDevice(project, deviceId);
            return device && device->kind == "envelope";
        }
        return false;
    }

    template <class Sample>
    [[nodiscard]] Json probeSampleJson(const Sample& sample, ProbeValueKind kind,
                                       std::string_view sourceId) const {
        Json value = kind == ProbeValueKind::stereo
            ? Json::array({sample.stereo.l, sample.stereo.r}) : Json(sample.value);
        Json result{{"timeline_frame", sample.timelineFrame},
                    {"monotonic_frame", sample.monotonicFrame},
                    {"value", std::move(value)}};
        if (sourceId.find("/voice/") != std::string_view::npos) {
            result["voice_token"] = sample.voiceToken;
            result["channel"] = sample.channel;
            result["pitch"] = sample.pitch;
            result["active"] = sample.active;
            if constexpr (requires { sample.phase; }) result["phase"] = sample.phase;
        }
        return result;
    }

    [[nodiscard]] Json probeCaptureJson(const ProbeCapture& capture,
                                        std::uint32_t sampleRate, std::uint64_t startFrame,
                                        std::uint64_t endFrame,
                                        std::uint32_t delayCompensationFrames,
                                        bool renderingOriginalSources,
                                        std::string_view originalSourcesReason) const {
        Json summary;
        if (capture.kind == ProbeValueKind::stereo) {
            const double divisor = static_cast<double>(std::max<std::uint64_t>(1, capture.count));
            summary = {{"left_peak", capture.leftPeak}, {"right_peak", capture.rightPeak},
                       {"left_rms", std::sqrt(capture.leftSquareSum / divisor)},
                       {"right_rms", std::sqrt(capture.rightSquareSum / divisor)}};
        } else if (capture.count != 0) {
            const double divisor = static_cast<double>(capture.count);
            summary = {{"minimum", capture.scalarMin}, {"maximum", capture.scalarMax},
                       {"mean", capture.scalarSum / divisor},
                       {"rms", std::sqrt(capture.scalarSquareSum / divisor)}};
        } else {
            summary = Json::object();
        }
        Json result{{"probe_id", capture.id},
                    {"kind", capture.kind == ProbeValueKind::stereo ? "stereo" : "scalar"},
                    {"sample_rate", sampleRate}, {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", capture.count}, {"dropped_frames", capture.droppedFrames},
                    {"gain_applied", false}, {"summary", std::move(summary)}};
        result["delay_compensation_frames"] = delayCompensationFrames;
        result["rendering_original_sources"] = renderingOriginalSources;
        result["original_sources_reason"] = originalSourcesReason.empty()
            ? Json(nullptr) : Json(originalSourcesReason);
        if (!capture.preview.empty()) {
            Json preview = Json::array();
            for (const auto& sample : capture.preview) {
                preview.push_back(probeSampleJson(sample, capture.kind, capture.id));
            }
            result["sample_preview"] = std::move(preview);
        }
        return result;
    }
    [[nodiscard]] Json envelopeOutput(const Project& project, const RenderedWindow& rendered) const {
        Json probes = Json::array();
        for (const auto& capture : rendered.probes) {
            if (capture.kind != ProbeValueKind::scalar || !isEnvelopeProbe(project, capture.id)) continue;
            Json points = Json::array();
            for (const auto& sample : capture.envelopePoints) {
                points.push_back({{"frame", sample.timelineFrame}, {"timeline_frame", sample.timelineFrame},
                                  {"monotonic_frame", sample.monotonicFrame}, {"value", sample.value}});
            }
            probes.push_back({{"probe_id", capture.id}, {"unit", "normalized"},
                              {"algorithm_version", "graph-probe-v1"},
                              {"delay_compensation_frames", rendered.delayCompensationFrames},
                              {"rendering_original_sources", rendered.renderingOriginalSources},
                              {"original_sources_reason", rendered.originalSourcesReason.empty()
                                  ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                              {"points", std::move(points)}, {"gain_applied", false},
                              {"dropped_frames", capture.droppedFrames}});
        }
        if (probes.empty()) {
            throw std::runtime_error("outputs.envelope requires a requested supported scalar envelope probe");
        }
        return Json{{"probes", std::move(probes)}};
    }
    [[nodiscard]] RenderedWindow renderWindow(const std::shared_ptr<Job>& job,
                                              const Project& project, const Json& params,
                                              std::uint32_t sampleRate, std::uint64_t startFrame,
                                              std::uint64_t endFrame,
                                              std::uint64_t totalAssetFrameLimit) {
        const std::uint64_t frameCount = endFrame - startFrame;
        if (frameCount == 0 || frameCount > options.maximumDurationSeconds * sampleRate ||
            frameCount > options.maximumTapAudioBytes / sizeof(Stereo)) {
            throw std::runtime_error("analysis window exceeds the bounded frame or PCM limit");
        }
        if (!cooperate(job)) throw std::runtime_error("cancelled");
        RenderedWindow rendered;
        rendered.sampleRate = sampleRate;
        rendered.startFrame = startFrame;
        rendered.endFrame = endFrame;
        rendered.pcm.resize(static_cast<std::size_t>(frameCount));
        const SignalSelection selected = chooseSignal(params, project);

        rejectObservationCacheAssets(project, job->root);
        validateSourceSnapshot(project);
        const bool includeReferences = boolean(params, "include_reference", false);
        std::optional<NonReferenceAudioProjection> projection;
        if (!includeReferences && !selectsReferenceSource(project, selected, params)) {
            projection = make_non_reference_audio_projection(project);
        }
        const Project& renderProject = projection && projection->project
            ? *projection->project : project;
        const AssetLoadOptions assetOptions{
             0U, options.maxFramesPerAsset, totalAssetFrameLimit, false};
        auto decoded = projection
            ? load_project_assets(std::span<const Asset>(projection->assets), job->root, assetOptions)
            : load_project_assets(project, job->root, assetOptions);
        if (!decoded) throw std::runtime_error("asset preparation failed: " + errorText(decoded.error()));
        rendered.decodedAssets = std::move(*decoded);
        rendered.assetViews = make_audio_asset_views(rendered.decodedAssets);
        if (!cooperate(job)) throw std::runtime_error("cancelled");

        std::vector<std::string> probeIds;
        std::set<std::string, std::less<>> uniqueProbeIds;
        if (selected.probe) {
            probeIds.push_back(selected.probeId);
            uniqueProbeIds.insert(selected.probeId);
        }
        if (params.contains("taps")) {
            for (const auto& item : params.at("taps")) {
                const std::string id = item.get<std::string>();
                if (uniqueProbeIds.insert(id).second) probeIds.push_back(id);
            }
        }
        if (probeIds.size() > options.maximumProbeSources) {
            throw std::runtime_error("requested Graph probe count exceeds the configured limit");
        }
        std::vector<std::string_view> soloViews;
        soloViews.reserve(selected.soloTrackIds.size());
        for (const auto& id : selected.soloTrackIds) soloViews.emplace_back(id);
        std::vector<std::string_view> probeViews;
        probeViews.reserve(probeIds.size());
        for (const auto& id : probeIds) probeViews.emplace_back(id);
        EngineCompileOptions compileOptions;
        compileOptions.soloTrackIds = soloViews;
        compileOptions.includeReferenceTracks = includeReferences;
        compileOptions.assets = rendered.assetViews;
        compileOptions.probeSources = probeViews;
        EngineConfig config;
        config.sampleRate = static_cast<double>(sampleRate);
        config.maxFrames = kRenderBlockFrames;
        config.seed = unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        std::string forcedOriginalReason;
        if (soloChangesFrozenSourceInputs(project, selected.soloTrackIds)) {
            forcedOriginalReason = "solo_changes_frozen_source_inputs";
        }
        if (selected.probe || !probeIds.empty() || isInternalSourceTap(project, selected.tapId)) {
            if (!forcedOriginalReason.empty()) forcedOriginalReason.push_back(';');
            forcedOriginalReason += "internal_source_observation";
        }
        const OriginalSourcesChoice originalSources = chooseOriginalSources(
            project, sampleRate, config.seed, endFrame, forcedOriginalReason);
        compileOptions.renderOriginalSources = originalSources.required;
        rendered.renderingOriginalSources = originalSources.required;
        rendered.originalSourcesReason = originalSources.reason;
        std::string compileError;
        rendered.engine = Engine::compile(renderProject, config, compileOptions, &compileError);
        if (!rendered.engine) throw std::runtime_error("offline graph compile failed: " + compileError);
        rendered.delayCompensationFrames = rendered.engine->latency_frames();
        if (!cooperate(job)) throw std::runtime_error("cancelled");

        const auto offsets = previewOffsets(frameCount,
            static_cast<std::size_t>(unsignedInteger(params, "tap_preview_points").value_or(0)));
        const bool wantsEnvelope = params.contains("outputs") && params.at("outputs").is_array() &&
            std::any_of(params.at("outputs").begin(), params.at("outputs").end(),
                [](const Json& item) { return item.is_string() && item.get<std::string>() == "envelope"; });
        const auto envelopeOffsets = wantsEnvelope ? previewOffsets(frameCount, 512) :
            std::vector<std::uint64_t>{};
        rendered.probes.reserve(probeIds.size());
        for (const auto& id : probeIds) {
            if (!rendered.engine->probe_supported(id)) {
                throw std::runtime_error("requested Graph probe is unsupported: " + id);
            }
            const ProbeHandle handle = rendered.engine->find_probe(id);
            if (!handle || !rendered.engine->subscribe_probe(handle)) {
                throw std::runtime_error("could not subscribe to requested Graph probe: " + id);
            }
            ProbeCapture capture;
            capture.id = id;
            capture.handle = handle;
            const ProbeBlockView initial = rendered.engine->probe_buffer(handle);
            capture.kind = initial.kind;
            capture.preview.reserve(offsets.size());
            if (capture.kind == ProbeValueKind::scalar && isEnvelopeProbe(project, id)) {
                capture.envelopePoints.reserve(envelopeOffsets.size());
            }
            if (selected.probe && id == selected.probeId) {
                rendered.primaryProbeIndex = rendered.probes.size();
                rendered.scalarPrimary = capture.kind == ProbeValueKind::scalar;
            }
            rendered.probes.push_back(std::move(capture));
        }
        if (!selected.probe) {
            const TapHandle tap = rendered.engine->find_tap(selected.tapId);
            if (!tap) throw std::runtime_error("requested engine tap is unavailable: " + selected.tapId);
        }

        if (!rendered.engine->prepare_playback(0, endFrame)) {
            throw std::runtime_error("offline engine playback preparation failed");
        }
        std::vector<float> left(kRenderBlockFrames);
        std::vector<float> right(kRenderBlockFrames);
        std::uint64_t faultDropsSeen{};
        std::uint64_t remaining = startFrame;
        std::uint64_t prerollRendered = 0;
        while (remaining > 0) {
            if (!cooperate(job)) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, kRenderBlockFrames));
            const bool renderedBlock = rendered.engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*rendered.engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline preroll render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            // Pre-roll is outside the requested window; consume each probe block
            // so Engine does not count it as dropped when the next block arrives.
            for (const auto& capture : rendered.probes) {
                static_cast<void>(rendered.engine->probe_buffer(capture.handle));
            }
            remaining -= frames;
            prerollRendered += frames;
            if ((prerollRendered % (kRenderBlockFrames * 64ULL)) < kRenderBlockFrames || remaining == 0) {
                updateProgress(job, 0.05 + 0.15 * static_cast<double>(prerollRendered) /
                    static_cast<double>(std::max<std::uint64_t>(1, startFrame)));
            }
        }

        const std::string channel = stringValue(params, "channel", "stereo");
        const double gain = std::pow(10.0, number(params, "gain_db").value_or(0.0) / 20.0);
        const TapHandle selectedTap = selected.probe ? TapHandle{} : rendered.engine->find_tap(selected.tapId);
        std::uint64_t renderedFrames = 0;
        while (renderedFrames < frameCount) {
            if (!cooperate(job)) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                frameCount - renderedFrames, kRenderBlockFrames));
            const bool renderedBlock = rendered.engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*rendered.engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline engine render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            std::vector<ProbeBlockView> probeBlocks;
            probeBlocks.reserve(rendered.probes.size());
            for (auto& capture : rendered.probes) {
                const ProbeBlockView block = rendered.engine->probe_buffer(capture.handle);
                if (!block.subscribed || block.samples.size() != frames ||
                    block.kind != capture.kind || block.droppedFrames != 0) {
                    throw std::runtime_error("offline Graph probe did not provide a complete sample block");
                }
                capture.droppedFrames += block.droppedFrames;
                for (std::size_t index = 0; index < block.samples.size(); ++index) {
                    const ProbeSample& sample = block.samples[index];
                    if (capture.preview.size() < offsets.size() &&
                        offsets[capture.preview.size()] == renderedFrames + index) {
                        capture.preview.push_back(sample);
                    }
                    if (capture.envelopePoints.size() < envelopeOffsets.size() &&
                        !envelopeOffsets.empty() &&
                        envelopeOffsets[capture.envelopePoints.size()] == renderedFrames + index) {
                        capture.envelopePoints.push_back(sample);
                    }
                    if (capture.kind == ProbeValueKind::stereo) {
                        const double l = std::abs(static_cast<double>(sample.stereo.l));
                        const double r = std::abs(static_cast<double>(sample.stereo.r));
                        if (!std::isfinite(l) || !std::isfinite(r)) {
                            throw std::runtime_error("Graph probe produced non-finite stereo samples");
                        }
                        capture.leftPeak = std::max(capture.leftPeak, l);
                        capture.rightPeak = std::max(capture.rightPeak, r);
                        capture.leftSquareSum += l * l;
                        capture.rightSquareSum += r * r;
                    } else {
                        const double value = sample.value;
                        if (!std::isfinite(value)) throw std::runtime_error("Graph probe produced non-finite scalar samples");
                        capture.scalarMin = std::min(capture.scalarMin, value);
                        capture.scalarMax = std::max(capture.scalarMax, value);
                        capture.scalarSum += value;
                        capture.scalarSquareSum += value * value;
                    }
                    ++capture.count;
                }
                probeBlocks.push_back(block);
            }

            const auto primaryProbeBlock = rendered.primaryProbeIndex
                ? probeBlocks[*rendered.primaryProbeIndex] : ProbeBlockView{};
            std::span<const Stereo> tapFrames;
            if (!selected.probe && selected.tapId != "master") {
                tapFrames = rendered.engine->tap_buffer(selectedTap);
                if (tapFrames.size() != frames) {
                    throw std::runtime_error("engine tap did not provide the requested sample block");
                }
            }
            for (std::uint32_t index = 0; index < frames; ++index) {
                Stereo source{};
                if (selected.probe) {
                    if (primaryProbeBlock.kind == ProbeValueKind::scalar) continue;
                    source = primaryProbeBlock.samples[index].stereo;
                } else if (selected.tapId == "master") {
                    source = {left[index], right[index]};
                } else {
                    source = tapFrames[index];
                }
                Stereo converted{};
                if (channel == "left") converted = {source.l, source.l};
                else if (channel == "right") converted = {source.r, source.r};
                else if (channel == "mid") {
                    const float mid = (source.l + source.r) * 0.5F;
                    converted = {mid, mid};
                } else if (channel == "side") {
                    const float side = (source.l - source.r) * 0.5F;
                    converted = {side, side};
                } else converted = source;
                const double l = static_cast<double>(converted.l) * gain;
                const double r = static_cast<double>(converted.r) * gain;
                if (!std::isfinite(l) || !std::isfinite(r)) {
                    throw std::runtime_error("offline signal produced non-finite PCM");
                }
                rendered.pcm[static_cast<std::size_t>(renderedFrames + index)] =
                    {static_cast<float>(l), static_cast<float>(r)};
            }
            renderedFrames += frames;
            updateProgress(job, 0.2 + 0.72 * static_cast<double>(renderedFrames) /
                static_cast<double>(frameCount));
        }
        return rendered;
    }
    [[nodiscard]] Json channelMetricsJson(const analysis::ChannelMetrics& value,
                                         std::string name) const {
        return Json{{"channel", std::move(name)}, {"peak", value.peak}, {"peak_dbfs", value.peakDbfs},
                    {"rms", value.rms}, {"rms_dbfs", value.rmsDbfs},
                    {"true_peak", value.truePeak}, {"true_peak_dbtp", value.truePeakDbtp}};
    }

    [[nodiscard]] Json analysisJson(const analysis::Analysis& value,
                                    std::uint64_t windowStartFrame) const {
        Json result{{"sample_rate", value.sampleRate}, {"frame_count", value.frameCount},
                    {"peak", value.peak}, {"peak_dbfs", value.peakDbfs},
                    {"rms", value.rms}, {"rms_dbfs", value.rmsDbfs},
                    {"true_peak", value.truePeak}, {"true_peak_dbtp", value.truePeakDbtp},
                    {"integrated_lufs", value.integratedLufs ? Json(*value.integratedLufs) : Json(nullptr)},
                    {"left_right_correlation", value.leftRightCorrelation
                        ? Json(*value.leftRightCorrelation) : Json(nullptr)},
                    {"mid_rms", value.midRms}, {"side_rms", value.sideRms},
                    {"side_to_mid_db", value.sideToMidDb}};
        result["channels"] = Json::array({channelMetricsJson(value.channels[0], "left"),
                                           channelMetricsJson(value.channels[1], "right")});
        Json bands = Json::array();
        for (const auto& band : value.bands) {
            bands.push_back({{"low_hz", band.lowHz}, {"high_hz", band.highHz},
                             {"left_power", band.leftPower}, {"right_power", band.rightPower},
                             {"left_dbfs", band.leftDbfs}, {"right_dbfs", band.rightDbfs}});
        }
        result["bands"] = std::move(bands);
        Json levels = Json::array();
        for (const auto& point : value.levels) {
            levels.push_back({{"start_frame", windowStartFrame + point.startFrame},
                              {"end_frame", windowStartFrame + point.endFrame},
                              {"offset_start_frame", point.startFrame},
                              {"offset_end_frame", point.endFrame},
                              {"peak_dbfs", point.peakDbfs}, {"rms_dbfs", point.rmsDbfs},
                              {"crest_factor_db", point.crestFactorDb}});
        }
        result["levels"] = std::move(levels);
        const auto loudnessJson = [windowStartFrame](
            const std::vector<analysis::LoudnessPoint>& points) {
            Json output = Json::array();
            for (const auto& point : points) {
                output.push_back({{"start_frame", windowStartFrame + point.startFrame},
                                  {"end_frame", windowStartFrame + point.endFrame},
                                  {"offset_start_frame", point.startFrame},
                                  {"offset_end_frame", point.endFrame},
                                  {"lufs", point.lufs}});
            }
            return output;
        };
        result["momentary_loudness"] = loudnessJson(value.momentaryLoudness);
        result["short_term_loudness"] = loudnessJson(value.shortTermLoudness);
        return result;
    }

    [[nodiscard]] analysis::AnalysisOptions makeAnalysisOptions(
        const Json& params, std::uint64_t frameCount, bool requireFullSpectrum,
        std::stop_token stopToken) const {
        analysis::AnalysisOptions result;
        result.stopToken = std::move(stopToken);
        if (params.contains("analysis")) {
            const Json& supplied = params.at("analysis");
            if (const auto value = unsignedInteger(supplied, "fft_size")) {
                result.fftSize = static_cast<std::uint32_t>(*value);
            }
            if (const auto value = unsignedInteger(supplied, "fft_hop_size")) {
                result.fftHopSize = static_cast<std::uint32_t>(*value);
            }
            if (const auto value = unsignedInteger(supplied, "level_window_ms")) {
                result.levelWindowMs = static_cast<std::uint32_t>(*value);
            }
        }
        result.includeSpectrum = true;
        if (requireFullSpectrum) {
            const std::uint64_t frames = frameCount == 0 ? 0 :
                1 + (frameCount - 1) / result.fftHopSize;
            const std::uint64_t bins = static_cast<std::uint64_t>(result.fftSize) / 2 + 1;
            if (frames > views::maximumSpectrumFrames ||
                bins > views::maximumSpectrumValues ||
                frames > views::maximumSpectrumValues / bins) {
                throw std::runtime_error("requested spectrum exceeds the bounded observation view limit");
            }
            result.maxSpectrumFrames = static_cast<std::size_t>(frames);
        }
        return result;
    }

    [[nodiscard]] analysis::Analysis analyzeWindow(const std::shared_ptr<Job>& job,
                                                   const Json& params,
                                                   std::span<const Stereo> pcm,
                                                   std::uint32_t sampleRate,
                                                   bool requireFullSpectrum) {
        const auto options = makeAnalysisOptions(params, pcm.size(), requireFullSpectrum,
                                                 job->stopSource.get_token());
        if (!cooperate(job)) throw std::runtime_error("cancelled");
        auto result = analysis::analyze(analysis::AudioView{pcm, sampleRate}, options);
        if (!result) {
            if (result.error().code == analysis::Error::Code::cancelled) {
                throw std::runtime_error("cancelled");
            }
            throw std::runtime_error("offline analysis failed: " + result.error().message);
        }
        return std::move(*result);
    }

    [[nodiscard]] bool arrayContains(const Json& object, std::string_view key,
                                     std::string_view value, std::string_view defaultValue = {}) const {
        if (!object.contains(std::string(key))) return defaultValue == value;
        if (!object.at(std::string(key)).is_array()) return false;
        return std::any_of(object.at(std::string(key)).begin(), object.at(std::string(key)).end(),
            [value](const Json& item) { return item.is_string() && item.get<std::string>() == value; });
    }

    [[nodiscard]] std::string signalPoint(const Json& params) const {
        if (!params.contains("signal") || !params.at("signal").is_object()) return "master";
        const Json& signal = params.at("signal");
        const std::string kind = stringValue(signal, "kind");
        if (kind == "track") {
            return signal.contains("track_ids") ? "master" : stringValue(signal, "track_id");
        }
        if (kind == "bus") return stringValue(signal, "bus_id");
        if (kind == "device") {
            const std::string id = stringValue(signal, "device_id");
            return stringValue(signal, "stage") == "before" ? id + "/dry" : id;
        }
        if (kind == "probe") return stringValue(signal, "probe_id");
        return "master";
    }

    [[nodiscard]] Json routingOutput(const Project& project) const {
        Json nodes = Json::array();
        Json edges = Json::array();
        bool truncated = false;
        std::string masterId = "master";
        for (const auto& track : project.tracks) {
            if (track.kind == TrackKind::master) {
                masterId = track.id;
                break;
            }
        }
        const auto node = [&nodes, &truncated](Json value) {
            if (nodes.size() >= 20'000) {
                truncated = true;
                return;
            }
            nodes.push_back(std::move(value));
        };
        const auto edge = [&edges, &truncated](std::string from, std::string to,
                                               std::string kind, double gain, bool preFader) {
            if (edges.size() >= 65'536) {
                truncated = true;
                return;
            }
            edges.push_back({{"from_id", std::move(from)}, {"to_id", std::move(to)},
                             {"kind", std::move(kind)}, {"gain", gain},
                             {"pre_fader", preFader}});
        };
        for (const auto& track : project.tracks) {
            std::string kind = "instrument";
            if (track.kind == TrackKind::audio) kind = "audio";
            else if (track.kind == TrackKind::bus) kind = "bus";
            else if (track.kind == TrackKind::master) kind = "master";
            else if (track.kind == TrackKind::reference) kind = "reference";
            node({{"id", track.id}, {"kind", kind}, {"enabled", track.enabled},
                  {"muted", track.muted}, {"solo", track.solo}});
            const std::string target = track.outputId.empty() ? masterId : track.outputId;
            if (track.kind != TrackKind::master) {
                if (track.deviceIds.empty()) {
                    edge(track.id, target, "audio", 1.0, true);
                } else {
                    edge(track.id, track.deviceIds.front(), "audio", 1.0, true);
                    for (std::size_t index = 0; index + 1 < track.deviceIds.size(); ++index) {
                        edge(track.deviceIds[index], track.deviceIds[index + 1], "audio", 1.0, true);
                    }
                    edge(track.deviceIds.back(), target, "audio", 1.0, false);
                }
            } else if (!track.outputId.empty()) {
                edge(track.id, track.outputId, "audio", 1.0, false);
            }
            for (const auto& send : track.sends) {
                edge(track.id, send.targetTrackId, send.sidechain ? "sidechain" : "audio",
                     send.gain, send.preFader);
            }
        }
        for (const auto& device : project.devices) {
            node({{"id", device.id}, {"kind", device.kind}, {"enabled", true},
                  {"muted", false}, {"solo", false}});
            if (!device.sidechainTrackId.empty()) {
                edge(device.sidechainTrackId, device.id, "sidechain", 1.0, device.sidechainPreFader);
            }
        }
        for (const auto& output : project.outputs) {
            node({{"id", output.id}, {"kind", "output"}, {"enabled", true},
                  {"muted", false}, {"solo", false}, {"channels", output.channels}});
        }
        return Json{{"master_track_id", masterId}, {"nodes", std::move(nodes)},
                    {"edges", std::move(edges)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json midiOutput(const Engine& engine, std::uint64_t startFrame,
                                  std::uint64_t endFrame) const {
        Json notes = Json::array();
        bool truncated = false;
        constexpr std::size_t maximumNotes = 100'000;
        const EngineScheduleView schedule = engine.schedule();
        for (const auto& note : schedule.notes) {
            if (note.endFrame <= startFrame || note.startFrame >= endFrame) continue;
            if (notes.size() >= maximumNotes) {
                truncated = true;
                break;
            }
            notes.push_back({{"track_id", note.trackId}, {"clip_id", note.clipId},
                             {"pattern_id", note.patternId}, {"note_id", note.noteId},
                             {"repetition", note.repetition}, {"start_frame", note.startFrame},
                             {"end_frame", note.endFrame},
                             {"start_quarter", static_cast<double>(note.startQuarter)},
                             {"end_quarter", static_cast<double>(note.endQuarter)},
                             {"token", note.token}, {"channel", note.channel}, {"pitch", note.pitch},
                             {"cents", note.cents}, {"velocity", note.velocity}});
        }
        return Json{{"notes", std::move(notes)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json automationOutput(const Project& project, const Engine& engine,
                                        std::uint64_t startFrame, std::uint64_t endFrame) const {
        Json lanes = Json::array();
        bool truncated = false;
        constexpr std::size_t maximumPoints = 100'000;
        std::size_t retained = 0;
        for (const auto& automation : project.automation) {
            Json points = Json::array();
            for (const auto& point : automation.points) {
                const std::uint64_t frame = engine.frame_at(point.at);
                if (frame < startFrame || frame >= endFrame) continue;
                if (retained >= maximumPoints) {
                    truncated = true;
                    break;
                }
                points.push_back({{"frame", frame}, {"quarter", static_cast<double>(beatValue(point.at))},
                                  {"value", point.value}});
                ++retained;
            }
            lanes.push_back({{"automation_id", automation.id},
                             {"target", formatParameterAddress(automation.target)},
                             {"interpolation", automation.interpolation}, {"points", std::move(points)}});
            if (truncated) break;
        }
        return Json{{"lanes", std::move(lanes)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json scalarMetricsJson(const ProbeCapture& capture) const {
        const double divisor = static_cast<double>(std::max<std::uint64_t>(1, capture.count));
        return Json{{"kind", "scalar"}, {"probe_id", capture.id}, {"sample_count", capture.count},
                    {"minimum", capture.scalarMin}, {"maximum", capture.scalarMax},
                    {"mean", capture.scalarSum / divisor},
                    {"rms", std::sqrt(capture.scalarSquareSum / divisor)},
                    {"gain_applied", false}};
    }
    [[nodiscard]] Json writeWavArtifact(const std::shared_ptr<Job>& job,
                                        std::span<const Stereo> pcm,
                                        std::uint32_t sampleRate, WavEncoding encoding,
                                        std::string_view format, std::uint64_t startFrame,
                                        std::uint64_t endFrame,
                                        std::uint32_t delayCompensationFrames,
                                        bool renderingOriginalSources,
                                        std::string_view originalSourcesReason) {
        const auto path = artifactPath(job, ".wav");
        auto opened = WavWriter::open(path, WavOptions{sampleRate, encoding, pcm.size(), false});
        if (!opened) throw std::runtime_error("could not create WAV artifact: " + errorText(opened.error()));
        WavWriter writer = std::move(*opened);
        auto wrote = writer.write(pcm);
        if (!wrote) throw std::runtime_error("WAV artifact write failed: " + errorText(wrote.error()));
        auto closed = writer.close();
        if (!closed) throw std::runtime_error("WAV artifact finalize failed: " + errorText(closed.error()));
        const std::string artifactId = registerArtifact(job, path, "audio/wav",
            Json{{"format", format}, {"sample_rate", sampleRate},
                 {"delay_compensation_frames", delayCompensationFrames},
                 {"rendering_original_sources", renderingOriginalSources},
                 {"original_sources_reason", originalSourcesReason.empty()
                    ? Json(nullptr) : Json(originalSourcesReason)}});
        const Artifact& artifact = job->artifacts.back();
        return Json{{"artifact_id", artifactId}, {"mime_type", "audio/wav"},
                    {"bytes", artifact.bytes}, {"sha256", artifact.sha256},
                    {"format", format}, {"sample_rate", sampleRate},
                    {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", pcm.size()},
                    {"delay_compensation_frames", delayCompensationFrames},
                    {"rendering_original_sources", renderingOriginalSources},
                    {"original_sources_reason", originalSourcesReason.empty()
                        ? Json(nullptr) : Json(originalSourcesReason)}};
    }

    [[nodiscard]] Json renderViewArtifacts(const std::shared_ptr<Job>& job,
                                            const Project& project, const Json& params,
                                            const RenderedWindow& rendered,
                                            const analysis::Analysis& analysisResult,
                                            std::string_view signal) {
        Json viewsResult = Json::array();
        const std::uint32_t width = static_cast<std::uint32_t>(unsignedInteger(params, "width").value_or(1280));
        const std::uint32_t height = static_cast<std::uint32_t>(unsignedInteger(params, "height").value_or(720));
        const std::string channel = stringValue(params, "channel", "stereo");
        for (const auto& viewValue : params.at("views")) {
            if (!cooperate(job)) throw std::runtime_error("cancelled");
            const std::string viewName = viewValue.get<std::string>();
            views::Request request;
            request.view = viewName;
            request.width = width;
            request.height = height;
            request.sampleRate = rendered.sampleRate;
            request.startFrame = rendered.startFrame;
            request.endFrame = rendered.endFrame;
            request.signal = signal;
            request.channel = channel;
            request.pcm = rendered.pcm;
            request.analysis = &analysisResult;
            request.engine = rendered.engine.get();
            request.stopToken = job->stopSource.get_token();
            auto image = views::render(project, request);
            if (!image) throw std::runtime_error("offline view rendering failed: " + image.error().message);
            const auto path = artifactPath(job, ".png");
            writeArtifactBytes(path, image->png);
            const std::string artifactId = registerArtifact(job, path, "image/png",
                Json{{"view", viewName}, {"width", width}, {"height", height},
                     {"delay_compensation_frames", rendered.delayCompensationFrames},
                     {"rendering_original_sources", rendered.renderingOriginalSources},
                     {"original_sources_reason", rendered.originalSourcesReason.empty()
                        ? Json(nullptr) : Json(rendered.originalSourcesReason)}});
            const Artifact& artifact = job->artifacts.back();
            Json descriptor{{"view", viewName}, {"artifact_id", artifactId},
                            {"mime_type", "image/png"}, {"bytes", artifact.bytes},
                            {"sha256", artifact.sha256}, {"width", width}, {"height", height},
                            {"delay_compensation_frames", rendered.delayCompensationFrames},
                            {"rendering_original_sources", rendered.renderingOriginalSources},
                            {"original_sources_reason", rendered.originalSourcesReason.empty()
                                ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                            {"coordinate_transform", image->coordinateTransform},
                            {"hotspots", image->hotspots}};
            viewsResult.push_back(descriptor);
        }
        return viewsResult;
    }

    [[nodiscard]] Json renderAnalyze(const std::shared_ptr<Job>& job) {
        const Project& project = job->snapshot;
        const Json& params = job->params;
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        const std::uint64_t startFrame = unsignedInteger(params, "start_frame").value();
        const std::uint64_t endFrame = unsignedInteger(params, "end_frame").value();
        const std::uint64_t frameCount = endFrame - startFrame;
        const std::uint64_t effectiveSeed =
            unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        RenderedWindow rendered = renderWindow(job, project, params, sampleRate, startFrame,
                                               endFrame, options.maxTotalAssetFrames);
        const bool wantMetrics = arrayContains(params, "outputs", "metrics", "metrics");
        const bool wantAudio = arrayContains(params, "outputs", "audio");
        const bool hasViews = params.contains("views") && !params.at("views").empty();
        if (rendered.scalarPrimary && (wantAudio || hasViews)) {
            throw std::runtime_error("scalar Graph probes are data-only and cannot produce audio or PCM views");
        }
        std::optional<analysis::Analysis> analysisResult;
        if (!rendered.scalarPrimary && (wantMetrics || hasViews)) {
            const bool needSpectrum = arrayContains(params, "views", "spectrum") ||
                                      arrayContains(params, "views", "spectrogram");
            analysisResult = analyzeWindow(job, params, rendered.pcm, sampleRate, needSpectrum);
        }

        TimelineClock analysisClock(project, sampleRate);
        Json result{{"observation_id", job->id}, {"job_id", job->id},
                    {"project_id", project.id},
                    {"revision", project.revisionId}, {"render_mode", "offline"},
                    {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                    {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", frameCount}, {"pre_roll_frames", startFrame},
                    {"signal", params.at("signal")}, {"signal_point", signalPoint(params)},
                    {"channel", stringValue(params, "channel", "stereo")},
                    {"channel_layout", stringValue(params, "channel", "stereo") == "stereo" ? "stereo" : "dual_mono"},
                    {"channels", 2}, {"gain_db", number(params, "gain_db").value_or(0.0)},
                    {"delay_compensation_frames", rendered.delayCompensationFrames},
                    {"rendering_original_sources", rendered.renderingOriginalSources},
                    {"original_sources_reason", rendered.originalSourcesReason.empty()
                        ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                    {"listening_claim", false}};
        result["musical_range"] = musicalRange(analysisClock, startFrame, endFrame);
        const std::string branch = stringValue(params, "branch");
        if (!branch.empty()) result["branch"] = branch;
        if (!project.revisionId.empty()) result["candidate_revision"] = project.revisionId;
        if (!rendered.scalarPrimary && analysisResult) {
            result["analysis_settings"] = {{"version", "divisi-analysis-v1"},
                {"fft_size", analysisResult->spectrum.fftSize},
                {"fft_hop_size", analysisResult->spectrum.hopSize},
                {"level_window_ms", params.contains("analysis")
                    ? unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100) : 100}};
            if (wantMetrics) result["metrics"] = analysisJson(*analysisResult, startFrame);
        } else if (rendered.scalarPrimary && wantMetrics && rendered.primaryProbeIndex) {
            result["metrics"] = scalarMetricsJson(rendered.probes[*rendered.primaryProbeIndex]);
            result["analysis_settings"] = {{"version", "graph-probe-v1"}};
        }

        Json outputs = Json::object();
        if (arrayContains(params, "outputs", "routing")) outputs["routing"] = routingOutput(project);
        if (arrayContains(params, "outputs", "envelope")) outputs["envelope"] = envelopeOutput(project, rendered);
        if (arrayContains(params, "outputs", "midi")) {
            outputs["midi"] = midiOutput(*rendered.engine, startFrame, endFrame);
        }
        if (arrayContains(params, "outputs", "automation")) {
            outputs["automation"] = automationOutput(project, *rendered.engine, startFrame, endFrame);
        }
        result["outputs"] = std::move(outputs);

        Json artifacts = Json::array();
        if (wantAudio) {
            if (!cooperate(job)) throw std::runtime_error("cancelled");
            const std::string format = stringValue(params, "format", "float32");
            const WavEncoding encoding = parseEncoding(format);
            artifacts.push_back(writeWavArtifact(job, rendered.pcm, sampleRate, encoding,
                format, startFrame, endFrame, rendered.delayCompensationFrames,
                rendered.renderingOriginalSources, rendered.originalSourcesReason));
        }
        Json viewsResult = Json::array();
        if (hasViews) {
            if (!analysisResult) throw std::runtime_error("PCM views require stereo analysis");
            viewsResult = renderViewArtifacts(job, project, params, rendered, *analysisResult,
                                              signalPoint(params));
            for (const auto& view : viewsResult) artifacts.push_back(view);
        }
        result["views"] = std::move(viewsResult);
        result["artifacts"] = std::move(artifacts);
        Json taps = Json::array();
        for (const auto& capture : rendered.probes) {
            taps.push_back(probeCaptureJson(capture, sampleRate, startFrame, endFrame,
                rendered.delayCompensationFrames, rendered.renderingOriginalSources,
                rendered.originalSourcesReason));
        }
        result["taps"] = std::move(taps);
        Json activity = Json::object();
        if (wantMetrics || arrayContains(params, "outputs", "routing") ||
            arrayContains(params, "outputs", "envelope") || arrayContains(params, "outputs", "midi") ||
            arrayContains(params, "outputs", "automation") || !rendered.probes.empty()) {
            activity["metrics"] = "metrics_only";
        }
        if (wantAudio) activity["audio"] = "generated";
        if (hasViews) activity["image"] = "generated";
        if (!rendered.probes.empty()) activity["taps"] = "metrics_only";
        result["modality_activity"] = std::move(activity);
        result["heard"] = false;
        updateProgress(job, 0.98);
        return result;
    }
    [[nodiscard]] Json renderCompare(const std::shared_ptr<Job>& job) {
        const Json& params = job->params;
        const std::size_t memberCount = job->memberSnapshots.size();
        const std::uint32_t sampleRate = chosenSampleRate(params, job->memberSnapshots.front());
        const std::uint64_t startFrame = unsignedInteger(params, "start_frame").value();
        const std::uint64_t endFrame = unsignedInteger(params, "end_frame").value();
        const std::uint64_t frameCount = endFrame - startFrame;
        const std::uint64_t effectiveSeed =
            unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        if (frameCount > options.maximumTapAudioBytes / (sizeof(Stereo) * memberCount)) {
            throw std::runtime_error("compare PCM group exceeds the configured bounded byte limit");
        }
        const bool wantMetrics = arrayContains(params, "outputs", "metrics", "metrics");
        const bool wantAudio = arrayContains(params, "outputs", "audio");
        const bool hasViews = params.contains("views") && !params.at("views").empty();
        const bool hasMatch = params.contains("match");
        const bool matchEnabled = hasMatch && boolean(params.at("match"), "enabled", false);
        const bool wantDifference = params.contains("difference");
        const bool wantAudition = boolean(params, "audition_group", false);
        const bool needAnalysis = matchEnabled || wantMetrics || hasViews;
        const std::uint64_t perMemberAssetLimit =
            std::max<std::uint64_t>(1, options.maxTotalAssetFrames / memberCount);

        std::vector<RenderedWindow> rendered;
        rendered.reserve(memberCount);
        std::optional<bool> scalarGroup;
        for (std::size_t index = 0; index < memberCount; ++index) {
            if (!cooperate(job)) throw std::runtime_error("cancelled");
            try {
                rendered.push_back(renderWindow(job, job->memberSnapshots[index], params,
                    sampleRate, startFrame, endFrame, perMemberAssetLimit));
            } catch (const std::exception& error) {
                const ExternalDependencyDiagnostic dependency =
                    inspectExternalDependencyDiagnostic(job->memberSnapshots[index], error.what());
                if (dependency.unresolved) {
                    job->errorCode = "UNRESOLVED_DEPENDENCY";
                    job->errorData = {
                        {"affected_device_ids", dependency.affected.deviceIds},
                        {"affected_track_ids", dependency.affected.trackIds},
                    };
                }
                throw;
            }
            if (!scalarGroup) scalarGroup = rendered.back().scalarPrimary;
            else if (*scalarGroup != rendered.back().scalarPrimary) {
                throw std::runtime_error("compare members do not expose the same signal value kind");
            }
        }
        const bool scalarPrimary = scalarGroup.value_or(false);
        if (scalarPrimary && (wantAudio || hasViews || matchEnabled || wantDifference || wantAudition)) {
            throw std::runtime_error("scalar Graph probes support data-only compare, not audio/views/match/difference/audition");
        }

        std::vector<analysis::Analysis> matchAnalyses;
        if (matchEnabled && !scalarPrimary) matchAnalyses.reserve(memberCount);
        Json members = Json::array();
        bool structuredMetrics = wantMetrics;
        for (std::size_t index = 0; index < memberCount; ++index) {
            const Project& project = job->memberSnapshots[index];
            const Json& memberSpec = job->memberSpecs[index];
            RenderedWindow& window = rendered[index];
            const std::string memberId = stringValue(memberSpec, "member_id");
            const std::string branch = stringValue(memberSpec, "branch");
            const bool preview = boolean(memberSpec, "preview", false);
            const std::string revision = preview ? stringValue(memberSpec, "base_revision") :
                                                  stringValue(memberSpec, "revision");
            std::optional<analysis::Analysis> analysisResult;
            TimelineClock memberClock(project, sampleRate);
            if (!scalarPrimary && needAnalysis) {
                const bool needSpectrum = hasViews &&
                    (arrayContains(params, "views", "spectrum") ||
                     arrayContains(params, "views", "spectrogram"));
                analysisResult = analyzeWindow(job, params, window.pcm, sampleRate, needSpectrum);
            }

            Json member{{"member_id", memberId},
                        {"observation_id", job->memberObservationIds[index]},
                        {"project_id", project.id}, {"branch", branch}, {"revision", revision},
                        {"preview", preview}, {"committed", boolean(memberSpec, "committed", !preview)},
                        {"render_mode", "offline"}, {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                        {"frame_start", startFrame}, {"frame_end", endFrame},
                        {"frame_count", frameCount}, {"pre_roll_frames", startFrame},
                        {"signal", params.at("signal")}, {"signal_point", signalPoint(params)},
                        {"channel", stringValue(params, "channel", "stereo")},
                        {"channel_layout", stringValue(params, "channel", "stereo") == "stereo" ? "stereo" : "dual_mono"},
                        {"channels", 2}, {"gain_db", number(params, "gain_db").value_or(0.0)},
                        {"delay_compensation_frames", window.delayCompensationFrames},
                        {"rendering_original_sources", window.renderingOriginalSources},
                        {"original_sources_reason", window.originalSourcesReason.empty()
                            ? Json(nullptr) : Json(window.originalSourcesReason)},
                        {"listening_claim", false}};
            member["musical_range"] = musicalRange(memberClock, startFrame, endFrame);
            if (preview) {
                member["base_revision"] = stringValue(memberSpec, "base_revision");
                member["transaction_id"] = stringValue(memberSpec, "transaction_id");
            }
            if (!revision.empty()) member["candidate_revision"] = revision;

            if (analysisResult) {
                member["analysis_settings"] = {{"version", "divisi-analysis-v1"},
                    {"fft_size", analysisResult->spectrum.fftSize},
                    {"fft_hop_size", analysisResult->spectrum.hopSize},
                    {"level_window_ms", params.contains("analysis")
                        ? unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100) : 100}};
                if (wantMetrics) member["metrics"] = analysisJson(*analysisResult, startFrame);
            } else if (scalarPrimary && wantMetrics && window.primaryProbeIndex) {
                member["metrics"] = scalarMetricsJson(window.probes[*window.primaryProbeIndex]);
                member["analysis_settings"] = {{"version", "graph-probe-v1"}};
            }

            Json outputs = Json::object();
            if (arrayContains(params, "outputs", "routing")) {
                outputs["routing"] = routingOutput(project);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "envelope")) {
                outputs["envelope"] = envelopeOutput(project, window);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "midi")) {
                outputs["midi"] = midiOutput(*window.engine, startFrame, endFrame);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "automation")) {
                outputs["automation"] = automationOutput(project, *window.engine, startFrame, endFrame);
                structuredMetrics = true;
            }
            member["outputs"] = std::move(outputs);

            Json artifacts = Json::array();
            if (wantAudio) {
                if (!cooperate(job)) throw std::runtime_error("cancelled");
                const std::string format = stringValue(params, "format", "float32");
                Json audio = writeWavArtifact(job, window.pcm, sampleRate,
                    parseEncoding(format), format, startFrame, endFrame,
                    window.delayCompensationFrames, window.renderingOriginalSources,
                    window.originalSourcesReason);
                audio["member_id"] = memberId;
                artifacts.push_back(audio);
            }
            Json viewsResult = Json::array();
            if (hasViews) {
                if (!analysisResult) throw std::runtime_error("PCM views require stereo analysis");
                viewsResult = renderViewArtifacts(job, project, params, window,
                                                   *analysisResult, signalPoint(params));
                for (auto& view : viewsResult) {
                    view["member_id"] = memberId;
                    artifacts.push_back(view);
                }
            }
            member["views"] = std::move(viewsResult);
            member["artifacts"] = std::move(artifacts);
            Json taps = Json::array();
            for (const auto& capture : window.probes) {
                taps.push_back(probeCaptureJson(capture, sampleRate, startFrame, endFrame,
                    window.delayCompensationFrames, window.renderingOriginalSources,
                    window.originalSourcesReason));
            }
            member["taps"] = std::move(taps);
            members.push_back(std::move(member));

            if (matchEnabled && analysisResult) {
                analysisResult->spectrum = {};
                matchAnalyses.push_back(std::move(*analysisResult));
            }
            updateProgress(job, 0.18 + 0.68 * static_cast<double>(index + 1) /
                static_cast<double>(memberCount));
        }

        Json matchResult;
        std::vector<float> matchGains(memberCount, 1.0F);
        if (hasMatch) {
            if (!matchEnabled) {
                Json coefficients = Json::array();
                for (const auto& spec : job->memberSpecs) {
                    coefficients.push_back({{"member_id", stringValue(spec, "member_id")},
                                            {"gain", 1.0}, {"gain_db", 0.0}});
                }
                matchResult = {{"enabled", false}, {"disable_reason", "disabled_by_request"},
                               {"coefficients", std::move(coefficients)}};
            } else {
                analysis::MatchOptions optionsForMatch;
                const Json& request = params.at("match");
                optionsForMatch.truePeakCeilingDbtp =
                    number(request, "true_peak_ceiling_dbtp").value_or(-1.0);
                optionsForMatch.silenceGateLufs =
                    number(request, "silence_gate_lufs").value_or(-70.0);
                optionsForMatch.minimumWindowMs = static_cast<std::uint32_t>(
                    unsignedInteger(request, "minimum_window_ms").value_or(400));
                auto plan = analysis::common_monitor_match(
                    std::span<const analysis::Analysis>(matchAnalyses.data(), matchAnalyses.size()),
                    optionsForMatch);
                if (!plan) throw std::runtime_error("common monitor match failed: " + plan.error().message);
                const auto disableReason = [](analysis::MatchDisableReason reason) -> std::string {
                    switch (reason) {
                    case analysis::MatchDisableReason::none: return "none";
                    case analysis::MatchDisableReason::invalid_input: return "invalid_input";
                    case analysis::MatchDisableReason::too_short: return "too_short";
                    case analysis::MatchDisableReason::silence_or_below_gate: return "silence_or_below_gate";
                    case analysis::MatchDisableReason::invalid_loudness: return "invalid_loudness";
                    }
                    return "invalid_input";
                };
                Json coefficients = Json::array();
                for (std::size_t index = 0; index < plan->inputs.size(); ++index) {
                    const auto& input = plan->inputs[index];
                    matchGains[index] = static_cast<float>(input.gain);
                    coefficients.push_back({{"member_id", stringValue(job->memberSpecs[index], "member_id")},
                        {"input_lufs", input.inputLufs}, {"input_true_peak_dbtp", input.inputTruePeakDbtp},
                        {"gain", input.gain}, {"gain_db", input.gainDb}});
                }
                matchResult = {{"enabled", plan->enabled},
                    {"disable_reason", disableReason(plan->disableReason)}, {"reason", plan->reason},
                    {"target_lufs", plan->targetLufs},
                    {"true_peak_ceiling_dbtp", plan->truePeakCeilingDbtp},
                    {"coefficients", std::move(coefficients)}};
            }
        }

        Json differenceResult;
        if (wantDifference) {
            const Json& request = params.at("difference");
            const std::size_t referenceIndex = static_cast<std::size_t>(
                unsignedInteger(request, "reference_index").value());
            const std::size_t candidateIndex = static_cast<std::size_t>(
                unsignedInteger(request, "candidate_index").value());
            const std::uint64_t referenceStart = unsignedInteger(request, "reference_start_frame").value();
            const std::uint64_t candidateStart = unsignedInteger(request, "candidate_start_frame").value();
            analysis::DifferenceOptions diffOptions;
            diffOptions.referenceStartFrame = referenceStart - startFrame;
            diffOptions.candidateStartFrame = candidateStart - startFrame;
            diffOptions.frameCount = unsignedInteger(request, "frame_count").value();
            diffOptions.candidateGain = number(request, "candidate_gain").value();
            diffOptions.sign = stringValue(request, "sign") == "candidate_minus_reference"
                ? analysis::DifferenceSign::candidateMinusReference
                : analysis::DifferenceSign::referenceMinusCandidate;
            diffOptions.stopToken = job->stopSource.get_token();
            if (params.contains("analysis")) {
                diffOptions.windowMs = static_cast<std::uint32_t>(
                    unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100));
            }
            auto difference = analysis::aligned_difference(
                analysis::AudioView{rendered[referenceIndex].pcm, sampleRate},
                analysis::AudioView{rendered[candidateIndex].pcm, sampleRate}, diffOptions);
            if (!difference) {
                if (difference.error().code == analysis::Error::Code::cancelled) {
                    throw std::runtime_error("cancelled");
                }
                throw std::runtime_error("aligned difference failed: " + difference.error().message);
            }
            Json levels = Json::array();
            for (const auto& point : difference->timeSeries) {
                levels.push_back({{"offset_frame", point.startFrame},
                    {"start_frame", referenceStart + point.startFrame},
                    {"end_frame", referenceStart + point.endFrame},
                    {"peak_dbfs", point.peakDbfs}, {"rms_dbfs", point.rmsDbfs}});
            }
            differenceResult = {{"reference_index", referenceIndex}, {"candidate_index", candidateIndex},
                {"reference_start_frame", referenceStart}, {"candidate_start_frame", candidateStart},
                {"frame_count", difference->frameCount}, {"candidate_gain", difference->candidateGain},
                {"sign", stringValue(request, "sign")}, {"peak", difference->peak},
                {"peak_dbfs", difference->peakDbfs}, {"rms", difference->rms},
                {"rms_dbfs", difference->rmsDbfs}, {"time_series", std::move(levels)}};
        }

        if (wantAudition) {
            std::vector<AuditionMember> auditionMembers;
            auditionMembers.reserve(memberCount);
            for (std::size_t index = 0; index < memberCount; ++index) {
                AuditionMember member;
                member.samples = std::move(rendered[index].pcm);
                member.matchGain = matchGains[index];
                auditionMembers.push_back(std::move(member));
            }
            auto audition = make_audition_group(sampleRate, std::move(auditionMembers));
            if (!audition) throw std::runtime_error("could not retain comparison audition group: " + audition.error().message);
            job->audition = std::move(*audition);
        }

        Json result{{"group_id", job->groupId}, {"job_id", job->id},
                    {"observation_id", job->id}, {"project_id", job->projectId},
                    {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                    {"members", std::move(members)}, {"heard", false}};
        if (hasMatch) result["match"] = std::move(matchResult);
        if (wantDifference) result["difference"] = std::move(differenceResult);
        if (wantAudition) result["audition_group_available"] = true;
        Json activity = Json::object();
        if (structuredMetrics || wantMetrics || std::any_of(rendered.begin(), rendered.end(),
            [](const RenderedWindow& member) { return !member.probes.empty(); })) {
            activity["metrics"] = "metrics_only";
        }
        if (wantAudio) activity["audio"] = "generated";
        if (hasViews) activity["image"] = "generated";
        if (std::any_of(rendered.begin(), rendered.end(),
            [](const RenderedWindow& member) { return !member.probes.empty(); })) {
            activity["taps"] = "metrics_only";
        }
        result["modality_activity"] = std::move(activity);
        updateProgress(job, 0.98);
        return result;
    }
    [[nodiscard]] Json runAuthorizedJob(const std::shared_ptr<Job>& job) {
        const auto progress = [this, job](const AuthorizedJobProgress& value) {
            if (!cooperate(job)) return;
            const double fraction = value.total == 0 ? 0.0 :
                std::clamp(static_cast<double>(value.completed) / static_cast<double>(value.total), 0.0, 1.0);
            updateProgress(job, 0.05 + 0.9 * fraction);
        };
        if (job->method == "render") {
            const AuthorizedJobResult outcome = runAuthorizedRenderJob(
                job->snapshot, job->root, job->authority, job->sessionRenderPermission,
                job->params, job->stopSource.get_token(), progress);
            if (outcome.published) job->published = true;
            if (!outcome.ok()) {
                job->errorCode = outcome.code.empty() ? "AUTHORIZED_RENDER_FAILED" : outcome.code;
                job->errorMessage = outcome.message.empty() ? "authorized render failed" : outcome.message;
                if (job->errorCode == "UNRESOLVED_DEPENDENCY" && outcome.result.is_object()) {
                    for (const auto key : {"affected_device_ids", "affected_track_ids"}) {
                        if (outcome.result.contains(key)) job->errorData[key] = outcome.result.at(key);
                    }
                }
                throw std::runtime_error(job->errorMessage);
            }
            Json result = outcome.result;
            result["published"] = outcome.published;
            return result;
        }
        const AuthorizedJobResult outcome = runAuthorizedScriptProposalJob(
            job->snapshot, job->authority, job->sessionExecutePermission,
            job->sessionBranchWritePermission, job->params, job->stopSource.get_token(), progress);
        if (!outcome.ok()) {
            job->errorCode = outcome.code.empty() ? "AUTHORIZED_EXECUTE_FAILED" : outcome.code;
            job->errorMessage = outcome.message.empty() ? "authorized script proposal failed" : outcome.message;
            throw std::runtime_error(job->errorMessage);
        }
        Json result = outcome.result;
        result["published"] = false;
        return result;
    }

    [[nodiscard]] Json dispatch(const std::shared_ptr<Job>& job) {
        if (job->method == "listen") return renderListen(job);
        if (job->method == "observe") return renderObserve(job);
        if (job->method == "analyze") return renderAnalyze(job);
        if (job->method == "compare") return renderCompare(job);
        if (job->method == "render" || job->method == "execute") return runAuthorizedJob(job);
        throw std::runtime_error("unsupported observation worker method");
    }
    [[nodiscard]] bool cooperate(const std::shared_ptr<Job>& job) {
        std::unique_lock lock(mutex);
        for (;;) {
            if (job->authorityRequired && (!job->authority || job->authority->revoked())) {
                job->stopSource.request_stop();
            }
            if (Clock::now() >= job->deadline && !job->stopSource.stop_requested()) {
                job->timedOut = true;
                job->stopSource.request_stop();
            }
            if (shuttingDown || job->stopSource.stop_requested()) return false;
            if (!realtimePressure) {
                if (job->pressureParked) {
                    job->pressureParked = false;
                    if (pressureWaiters > 0) --pressureWaiters;
                }
                return true;
            }
            if (pressureOwner.empty()) pressureOwner = job->id;
            if (pressureOwner == job->id) {
                if (job->pressureParked) {
                    job->pressureParked = false;
                    if (pressureWaiters > 0) --pressureWaiters;
                }
                return true;
            }
            if (!job->pressureParked) {
                job->pressureParked = true;
                ++pressureWaiters;
                ++pressureWaits;
                if (!job->pressureWaitCounted) {
                    job->pressureWaitCounted = true;
                    ++pressureLimitedJobs;
                }
            }
            condition.wait_until(lock, std::min(job->deadline, Clock::now() + std::chrono::milliseconds{100}),
                [this, &job] {
                return shuttingDown || job->stopSource.stop_requested() || !realtimePressure ||
                       pressureOwner.empty() || pressureOwner == job->id ||
                       (job->authorityRequired && (!job->authority || job->authority->revoked()));
            });
        }
    }

    void releaseActive(const std::shared_ptr<Job>& job) noexcept {
        std::vector<std::filesystem::path> removed;
        {
            std::lock_guard lock(mutex);
            job->workerActive = false;
            if (job->pressureParked) {
                job->pressureParked = false;
                if (pressureWaiters > 0) --pressureWaiters;
            }
            if (activeJobCount > 0) --activeJobCount;
            if (pressureOwner == job->id) pressureOwner.clear();
            std::erase_if(activeJobs, [&job](const std::weak_ptr<Job>& item) {
                const auto active = item.lock();
                return !active || active == job;
            });
            if (job->revoked && job->activeReaders == 0) {
                try {
                    removed = takeArtifactPaths(*job);
                } catch (...) {
                    // Keep the terminal job inaccessible; expiry can retry cleanup.
                }
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        condition.notify_all();
    }

    void setRealtimePressure(bool pressured) noexcept {
        {
            std::lock_guard lock(mutex);
            if (realtimePressure == pressured) return;
            realtimePressure = pressured;
            pressureOwner.clear();
            if (realtimePressure) {
                std::erase_if(activeJobs, [](const std::weak_ptr<Job>& item) { return item.expired(); });
                for (const auto& item : activeJobs) {
                    if (const auto active = item.lock(); active && !active->stopSource.stop_requested()) {
                        pressureOwner = active->id;
                        break;
                    }
                }
            }
        }
        condition.notify_all();
    }

    [[nodiscard]] ObservationProviderStats stats() {
        std::lock_guard lock(mutex);
        return ObservationProviderStats{realtimePressure, options.workerCount,
            realtimePressure ? std::size_t{1} : options.workerCount, queue.size(),
            activeJobCount, activeJobCount >= pressureWaiters ? activeJobCount - pressureWaiters : 0,
            pressureWaiters, pressureWaits, pressureLimitedJobs};
    }

    [[nodiscard]] std::vector<std::filesystem::path> takeArtifactPaths(Job& job) {
        std::vector<std::filesystem::path> paths;
        collectArtifactPaths(job, paths);
        job.artifact.clear();
        job.artifacts.clear();
        job.audition.reset();
        return paths;
    }
    void revokeClient(std::string_view clientId) {
        if (clientId.empty()) return;
        const std::string owner = "scoped:" + std::string(clientId);
        const std::string trustedOwner = "trusted:" + std::string(clientId);
        std::vector<std::filesystem::path> removed;
        std::vector<Project> releasedSnapshots;
        {
            std::lock_guard lock(mutex);
            for (auto& [id, job] : jobs) {
                (void)id;
                if ((job->owner != owner && job->owner != trustedOwner) || job->revoked ||
                    (job->method != "listen" && job->method != "observe" &&
                     job->method != "analyze" && job->method != "compare")) {
                    continue;
                }
                const bool workerOwnsArtifacts = job->workerActive;
                job->revoked = true;
                job->stopSource.request_stop();
                if (job->state == State::queued) {
                    const auto queued = std::find(queue.begin(), queue.end(), job);
                    if (queued != queue.end()) queue.erase(queued);
                    releasedSnapshots.push_back(std::move(job->snapshot));
                    for (auto& member : job->memberSnapshots) releasedSnapshots.push_back(std::move(member));
                    job->memberSnapshots.clear();
                }
                job->state = State::cancelled;
                job->result = Json::object();
                job->errorCode.clear();
                job->errorMessage.clear();
                job->updated = Clock::now();
                eraseIdempotencyLocked(*job);
                // A live worker owns its artifact vector and audition until it observes
                // cancellation and performs its normal completion cleanup.
                if (!workerOwnsArtifacts) {
                    job->audition.reset();
                    if (job->activeReaders == 0) {
                        auto paths = takeArtifactPaths(*job);
                        removed.insert(removed.end(), paths.begin(), paths.end());
                    }
                }
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        condition.notify_all();
    }
    void workerLoop() {
        for (;;) {
            std::shared_ptr<Job> job;
            Project releasedSnapshot;
            std::vector<Project> releasedMembers;
            std::vector<std::filesystem::path> expiredArtifacts;
            {
                std::unique_lock lock(mutex);
                condition.wait_for(lock, std::chrono::seconds(1),
                                   [this] { return shuttingDown || !queue.empty(); });
                if (shuttingDown && queue.empty()) return;
                if (queue.empty()) {
                    pruneExpiredLocked(expiredArtifacts);
                    lock.unlock();
                    for (const auto& path : expiredArtifacts) removeArtifact(path);
                    continue;
                }
                if (realtimePressure && !pressureOwner.empty() && !shuttingDown) {
                    condition.wait(lock, [this] {
                        return shuttingDown || !realtimePressure || pressureOwner.empty();
                    });
                    if (queue.empty()) continue;
                }
                job = std::move(queue.front());
                queue.pop_front();
                if (job->stopSource.stop_requested() || shuttingDown) {
                    job->state = State::cancelled;
                    job->updated = Clock::now();
                    releasedSnapshot = std::move(job->snapshot);
                    releasedMembers = std::move(job->memberSnapshots);
                    continue;
                }
                if (realtimePressure && pressureOwner.empty()) pressureOwner = job->id;
                job->state = State::running;
                job->workerActive = true;
                job->progress = 0.01;
                job->updated = Clock::now();
                ++activeJobCount;
                activeJobs.emplace_back(job);
            }
            try {
                if (!cooperate(job)) throw std::runtime_error("cancelled");
                Json result = dispatch(job);
                releasedSnapshot = std::move(job->snapshot);
                releasedMembers = std::move(job->memberSnapshots);
                std::vector<std::filesystem::path> rejectedArtifacts;
                {
                    std::lock_guard lock(mutex);
                    if (job->stopSource.stop_requested() && !job->published) {
                        rejectedArtifacts = takeArtifactPaths(*job);
                        job->state = job->timedOut ? State::failed : State::cancelled;
                        job->result = Json::object();
                        if (job->timedOut) {
                            job->errorCode = "TIMEOUT";
                            job->errorMessage = "observation job exceeded its runtime limit";
                        }
                    } else {
                        job->result = std::move(result);
                        job->state = State::completed;
                        job->progress = 1.0;
                    }
                    job->updated = Clock::now();
                }
                for (const auto& path : rejectedArtifacts) removeArtifact(path);
                releaseActive(job);
            } catch (const std::exception& error) {
                ExternalDependencyDiagnostic dependency =
                    inspectExternalDependencyDiagnostic(job->snapshot, error.what());
                if (dependency.affected.empty()) {
                    for (const Project& member : job->memberSnapshots) {
                        ExternalDependencyDiagnostic memberDependency =
                            inspectExternalDependencyDiagnostic(member, error.what());
                        if (!memberDependency.affected.empty()) {
                            dependency = std::move(memberDependency);
                            break;
                        }
                        if (!dependency.unresolved && memberDependency.unresolved)
                            dependency = std::move(memberDependency);
                    }
                }
                const bool externalDependencyFailure = dependency.unresolved ||
                    job->errorCode == "UNRESOLVED_DEPENDENCY";
                releasedSnapshot = std::move(job->snapshot);
                releasedMembers = std::move(job->memberSnapshots);
                std::vector<std::filesystem::path> rejectedArtifacts;
                {
                    std::lock_guard lock(mutex);
                    rejectedArtifacts = takeArtifactPaths(*job);
                    if (job->timedOut) {
                        job->state = State::failed;
                        job->errorCode = "TIMEOUT";
                        job->errorMessage = "observation job exceeded its runtime limit";
                    } else if (job->stopSource.stop_requested()) {
                        job->state = State::cancelled;
                    } else {
                        job->state = State::failed;
                        job->errorCode = job->errorCode.empty()
                            ? (externalDependencyFailure ? "UNRESOLVED_DEPENDENCY" : "OBSERVATION_FAILED")
                            : job->errorCode;
                        if (job->errorMessage.empty()) job->errorMessage = error.what();
                        if (job->errorData.empty() && externalDependencyFailure) {
                            job->errorData = {
                                {"affected_device_ids", dependency.affected.deviceIds},
                                {"affected_track_ids", dependency.affected.trackIds},
                            };
                        }
                    }
                    job->updated = Clock::now();
                }
                for (const auto& path : rejectedArtifacts) removeArtifact(path);
                releaseActive(job);
            } catch (...) {
                releasedSnapshot = std::move(job->snapshot);
                releasedMembers = std::move(job->memberSnapshots);
                std::vector<std::filesystem::path> rejectedArtifacts;
                {
                    std::lock_guard lock(mutex);
                    rejectedArtifacts = takeArtifactPaths(*job);
                    job->state = job->timedOut ? State::failed :
                        (job->stopSource.stop_requested() ? State::cancelled : State::failed);
                    if (job->timedOut) {
                        job->errorCode = "TIMEOUT";
                        job->errorMessage = "observation job exceeded its runtime limit";
                    } else {
                        if (job->errorCode.empty()) job->errorCode = "OBSERVATION_FAILED";
                        if (job->errorMessage.empty()) job->errorMessage = "unknown observation worker error";
                    }
                    job->updated = Clock::now();
                }
                for (const auto& path : rejectedArtifacts) removeArtifact(path);
                releaseActive(job);
            }
        }
    }

    void updateProgress(const std::shared_ptr<Job>& job, double progress) {
        if (!cooperate(job)) return;
        std::lock_guard lock(mutex);
        if (job->state == State::running) {
            job->progress = std::clamp(progress, job->progress, 0.99);
            job->updated = Clock::now();
        }
    }

    [[nodiscard]] Json provenance(const Job& job, std::uint32_t sampleRate,
                                  std::uint64_t startFrame, std::uint64_t endFrame,
                                  std::string signalPoint, std::string mediaMode,
                                  double gainDb,
                                  std::optional<std::uint32_t> delayCompensationFrames,
                                  bool renderingOriginalSources,
                                  std::string_view originalSourcesReason) const {
        Json value{{"observation_id", job.id}, {"project_id", job.snapshot.id},
                   {"revision", job.snapshot.revisionId},
                   {"branch", stringValue(job.params, "branch")},
                   {"sample_rate", sampleRate}, {"frame_start", startFrame},
                   {"frame_end", endFrame}, {"signal_point", std::move(signalPoint)},
                   {"channels", 2}, {"channel_layout", "stereo"},
                   {"delay_compensation_frames", delayCompensationFrames
                        ? Json(*delayCompensationFrames) : Json(nullptr)},
                   {"gain_db", gainDb},
                   {"render_mode", "offline"}, {"media_mode", std::move(mediaMode)}};
        value["rendering_original_sources"] = renderingOriginalSources;
        value["original_sources_reason"] = originalSourcesReason.empty()
            ? Json(nullptr) : Json(originalSourcesReason);
        if (!job.snapshot.revisionId.empty()) value["candidate_revision"] = job.snapshot.revisionId;
        return value;
    }

    [[nodiscard]] std::uint32_t chosenSampleRate(const Json& params, const Project& project) const {
        if (const auto sampleRate = unsignedInteger(params, "sample_rate")) {
            return static_cast<std::uint32_t>(*sampleRate);
        }
        return std::clamp(project.sampleRate, options.minimumSampleRate, options.maximumSampleRate);
    }

    [[nodiscard]] std::filesystem::path artifactPath(const std::shared_ptr<Job>& job,
                                                      std::string_view extension) {
        const auto root = prepareArtifactRoot(job->root);
        const std::uint64_t sequence = nextArtifactSequence.fetch_add(1, std::memory_order_relaxed);
        const auto path = root / (job->id + '-' + std::to_string(sequence) + std::string(extension));
        job->artifact = path;
        return path;
    }

    void writeArtifactBytes(const std::filesystem::path& path,
                            std::span<const std::uint8_t> bytes) {
        const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (descriptor < 0) throw std::runtime_error("could not create observation artifact exclusively");
        std::size_t written = 0;
        while (written < bytes.size()) {
            const ssize_t count = ::write(descriptor, bytes.data() + written, bytes.size() - written);
            if (count < 0) {
                if (errno == EINTR) continue;
                ::close(descriptor);
                removeArtifact(path);
                throw std::runtime_error("could not write observation artifact");
            }
            if (count == 0) {
                ::close(descriptor);
                removeArtifact(path);
                throw std::runtime_error("observation artifact write made no progress");
            }
            written += static_cast<std::size_t>(count);
        }
        if (::fsync(descriptor) != 0) {
            ::close(descriptor);
            removeArtifact(path);
            throw std::runtime_error("could not flush observation artifact");
        }
        ::close(descriptor);
    }

    [[nodiscard]] Json renderListen(const std::shared_ptr<Job>& job) {
        const Project& project = job->snapshot;
        const Json& params = job->params;
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        const double duration = number(params, "duration_seconds").value_or(5.0);
        const auto frameCount = static_cast<std::uint64_t>(std::llround(duration * sampleRate));
        if (frameCount == 0 || frameCount > static_cast<std::uint64_t>(options.maximumDurationSeconds * sampleRate)) {
            throw std::invalid_argument("listen duration exceeds the configured frame limit");
        }
        std::uint64_t startFrame = unsignedInteger(params, "start_frame").value_or(0);
        if (!params.contains("start_frame")) {
            const double startSeconds = number(params, "start_seconds").value_or(0.0);
            startFrame = static_cast<std::uint64_t>(std::llround(startSeconds * sampleRate));
        }
        if (startFrame > sampleRate * kMaximumStartSeconds ||
            frameCount > std::numeric_limits<std::uint64_t>::max() - startFrame) {
            throw std::invalid_argument("listen frame range exceeds the configured safe limit");
        }
        const std::uint64_t endFrame = startFrame + frameCount;
        TimelineClock listenClock(project, sampleRate);
        const Json listenRange = musicalRange(listenClock, startFrame, endFrame);
        const double gainDb = number(params, "gain_db").value_or(0.0);
        const double gain = std::pow(10.0, gainDb / 20.0);
        const std::string format = stringValue(params, "format", "float32");
        const WavEncoding encoding = parseEncoding(format);
        const std::string signal = stringValue(params, "signal", "master");
        std::vector<std::string> soloIds;
        std::string tapId = "master";

        if (signal == "track") {
            tapId = stringValue(params, "track_id");
            if (boolean(params, "solo", true)) soloIds.push_back(tapId);
        } else if (signal == "tracks" || signal == "solo") {
            tapId = "master";
            for (const auto& item : params.at("track_ids")) soloIds.push_back(item.get<std::string>());
        } else if (signal == "bus") {
            tapId = stringValue(params, "bus_id");
            if (boolean(params, "solo", false)) soloIds.push_back(tapId);
        } else if (signal == "device") {
            const std::string deviceId = stringValue(params, "device_id");
            tapId = stringValue(params, "stage", "after") == "before" ? deviceId + "/dry" : deviceId;
            if (boolean(params, "solo", false)) {
                for (const auto& track : project.tracks) {
                    if (std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) != track.deviceIds.end()) {
                        soloIds.push_back(track.id);
                        break;
                    }
                }
            }
        } else if (signal == "tap") {
            const std::string selectedTap = stringValue(params, "tap_id");
            tapId = stringValue(params, "stage", "after") == "before" ? selectedTap + "/dry" : selectedTap;
        }

        rejectObservationCacheAssets(project, job->root);
        validateSourceSnapshot(project);
        const bool includeReferences = boolean(params, "include_reference", false);
        const bool explicitReference = isReferenceSourceId(project, tapId) ||
            std::any_of(soloIds.begin(), soloIds.end(), [this, &project](const std::string& id) {
                return isReferenceSourceId(project, id);
            });
        std::optional<NonReferenceAudioProjection> projection;
        if (!includeReferences && !explicitReference) {
            projection = make_non_reference_audio_projection(project);
        }
        const Project& renderProject = projection && projection->project
            ? *projection->project : project;
        const AssetLoadOptions assetOptions{
            0U, options.maxFramesPerAsset, options.maxTotalAssetFrames, false};
        auto decoded = projection
            ? load_project_assets(std::span<const Asset>(projection->assets), job->root, assetOptions)
            : load_project_assets(project, job->root, assetOptions);
        if (!decoded) throw std::runtime_error("asset preparation failed: " + errorText(decoded.error()));
        auto assets = make_audio_asset_views(*decoded);
        std::vector<std::string_view> soloViews;
        soloViews.reserve(soloIds.size());
        for (const auto& id : soloIds) soloViews.emplace_back(id);
        EngineCompileOptions compileOptions;
        compileOptions.soloTrackIds = soloViews;
        compileOptions.includeReferenceTracks = includeReferences;
        compileOptions.assets = assets;
        updateProgress(job, 0.08);

        EngineConfig config;
        config.sampleRate = static_cast<double>(sampleRate);
        config.maxFrames = kRenderBlockFrames;
        std::string forcedOriginalReason;
        if (soloChangesFrozenSourceInputs(project, soloIds)) {
            forcedOriginalReason = "solo_changes_frozen_source_inputs";
        }
        if (isInternalSourceTap(project, tapId)) {
            if (!forcedOriginalReason.empty()) forcedOriginalReason.push_back(';');
            forcedOriginalReason += "internal_source_observation";
        }
        const OriginalSourcesChoice originalSources = chooseOriginalSources(
            project, sampleRate, config.seed, endFrame, forcedOriginalReason);
        compileOptions.renderOriginalSources = originalSources.required;
        std::string compileError;
        auto engine = Engine::compile(renderProject, config, compileOptions, &compileError);
        if (!engine) throw std::runtime_error("offline graph compile failed: " + compileError);
        const std::uint32_t delayCompensationFrames = engine->latency_frames();
        const TapHandle tap = engine->find_tap(tapId);
        if (!tap) throw std::runtime_error("requested engine tap is unavailable: " + tapId);

        const auto path = artifactPath(job, ".wav");
        auto writerResult = WavWriter::open(path, WavOptions{sampleRate, encoding, frameCount, false});
        if (!writerResult) throw std::runtime_error("could not create WAV artifact: " + errorText(writerResult.error()));
        WavWriter writer = std::move(*writerResult);

        if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
        if (!engine->clear_loop()) throw std::runtime_error("offline engine could not clear its loop");
        if (!engine->prepare_playback(0, endFrame)) {
            throw std::runtime_error("offline engine playback preparation failed");
        }
        std::vector<float> left(kRenderBlockFrames);
        std::vector<float> right(kRenderBlockFrames);
        std::uint64_t faultDropsSeen{};
        std::uint64_t remaining = startFrame;
        std::uint64_t processed = 0;
        while (remaining > 0) {
            if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, kRenderBlockFrames));
            const bool renderedBlock = engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline preroll render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            remaining -= frames;
            processed += frames;
            updateProgress(job, 0.1 + 0.2 * static_cast<double>(processed) / std::max<std::uint64_t>(1, startFrame));
        }

        const std::string channel = stringValue(params, "channel", "stereo");
        std::uint64_t rendered = 0;
        while (rendered < frameCount) {
            if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(frameCount - rendered,
                                                                                    kRenderBlockFrames));
            const bool renderedBlock = engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            const auto tapFrames = engine->tap_buffer(tap);
            if (tapFrames.size() != frames) throw std::runtime_error("engine tap did not provide the requested block");
            std::array<Stereo, kRenderBlockFrames> output{};
            for (std::uint32_t index = 0; index < frames; ++index) {
                const Stereo source = tapFrames[index];
                Stereo converted{};
                if (channel == "left") converted = {source.l, source.l};
                else if (channel == "right") converted = {source.r, source.r};
                else if (channel == "mid" || channel == "mono") {
                    const float mid = (source.l + source.r) * 0.5F;
                    converted = {mid, mid};
                } else if (channel == "side") {
                    const float side = (source.l - source.r) * 0.5F;
                    converted = {side, side};
                } else converted = source;
                const double l = static_cast<double>(converted.l) * gain;
                const double r = static_cast<double>(converted.r) * gain;
                if (!std::isfinite(l) || !std::isfinite(r)) throw std::runtime_error("engine tap produced non-finite audio");
                output[index] = {static_cast<float>(l), static_cast<float>(r)};
            }
            auto wrote = writer.write(std::span<const Stereo>(output.data(), frames));
            if (!wrote) throw std::runtime_error("WAV write failed: " + errorText(wrote.error()));
            rendered += frames;
            updateProgress(job, 0.3 + 0.65 * static_cast<double>(rendered) / frameCount);
        }
        auto closed = writer.close();
        if (!closed) throw std::runtime_error("WAV finalize failed: " + errorText(closed.error()));
        const AudioStats audioStats = writer.stats();
        const double peak = audioStats.peak;
        const double rms = audioStats.rms;
        std::error_code sizeError;
        const auto bytes = std::filesystem::file_size(path, sizeError);
        if (sizeError) throw std::runtime_error("could not inspect WAV artifact size");
        const std::string artifactId = registerArtifact(job, path, "audio/wav",
            Json{{"format", format}, {"sample_rate", sampleRate},
                 {"delay_compensation_frames", delayCompensationFrames},
                 {"rendering_original_sources", originalSources.required},
                 {"original_sources_reason", originalSources.reason.empty()
                    ? Json(nullptr) : Json(originalSources.reason)}});
        const Artifact& artifact = job->artifacts.back();
        Json result = provenance(*job, sampleRate, startFrame, endFrame, tapId,
                                 "audio/wav", gainDb, delayCompensationFrames,
                                 originalSources.required, originalSources.reason);
        result["musical_range"] = listenRange;
        result["channel"] = channel;
        result["channel_layout"] = channel == "stereo" ? "stereo" : "dual_mono";
        result["pre_roll_frames"] = startFrame;
        result["frame_count"] = frameCount;
        result["format"] = format;
        result["level"] = {{"peak", peak}, {"rms", rms}, {"peak_dbfs", peak > 0.0 ? 20.0 * std::log10(peak) : -120.0},
                            {"rms_dbfs", rms > 0.0 ? 20.0 * std::log10(rms) : -120.0}};
        result["media"] = {{"path", path.string()}, {"artifact_id", artifactId},
                           {"mime_type", "audio/wav"}, {"bytes", bytes},
                           {"sha256", artifact.sha256},
                           {"delay_compensation_frames", delayCompensationFrames},
                           {"rendering_original_sources", originalSources.required},
                           {"original_sources_reason", originalSources.reason.empty()
                                ? Json(nullptr) : Json(originalSources.reason)},
                           {"retained_until_seconds", options.artifactLifetime.count()}};
        result["selected_tracks"] = soloIds;
        result["listening_claim"] = false;
        updateProgress(job, 0.98);
        return result;
    }

    [[nodiscard]] std::string trackColor(const Track& track, std::size_t index) const {
        if (track.color && track.color->size() == 7 && track.color->front() == '#') return *track.color;
        static constexpr std::array<std::string_view, 8> colors{
            "#e59f45", "#61b8a8", "#8577d1", "#db6e70", "#5d9bd1", "#a7b45b", "#d57eb6", "#7bb6d5"};
        return std::string(colors[index % colors.size()]);
    }

    static void setSource(cairo_t* cairo, std::string_view hex, double alpha = 1.0) {
        auto channel = [&](std::size_t offset) {
            const auto digit = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return 0;
            };
            return static_cast<double>(digit(hex[offset]) * 16 + digit(hex[offset + 1])) / 255.0;
        };
        if (hex.size() != 7 || hex.front() != '#') {
            cairo_set_source_rgba(cairo, 0.5, 0.5, 0.5, alpha);
        } else {
            cairo_set_source_rgba(cairo, channel(1), channel(3), channel(5), alpha);
        }
    }

    static void drawText(cairo_t* cairo, std::string_view text, double x, double y,
                         double width, double height, std::string_view color = "#e5e7eb") {
        PangoLayout* layout = pango_cairo_create_layout(cairo);
        PangoFontDescription* font = pango_font_description_from_string("Sans 10");
        pango_layout_set_font_description(layout, font);
        pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
        pango_layout_set_width(layout, static_cast<int>(std::max(0.0, width) * PANGO_SCALE));
        pango_layout_set_height(layout, static_cast<int>(std::max(0.0, height) * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        setSource(cairo, color);
        cairo_move_to(cairo, x, y);
        pango_cairo_show_layout(cairo, layout);
        pango_font_description_free(font);
        g_object_unref(layout);
    }

    [[nodiscard]] Json renderObserve(const std::shared_ptr<Job>& job) {
        const Project& project = job->snapshot;
        const Json& params = job->params;
        const int width = static_cast<int>(unsignedInteger(params, "width").value_or(1280));
        const int height = static_cast<int>(unsignedInteger(params, "height").value_or(720));
        std::vector<const Track*> tracks;
        tracks.reserve(project.tracks.size());
        for (const auto& track : project.tracks) tracks.push_back(&track);
        std::stable_sort(tracks.begin(), tracks.end(), [](const Track* a, const Track* b) {
            if (a->order != b->order) return a->order < b->order;
            return a->id < b->id;
        });
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        TimelineClock tempo(project, sampleRate);
        TimelineClock projectClock(project, project.sampleRate);
        long double endBeat = 16.0L;
        for (const auto& clip : project.clips) {
            long double start = beatValue(clip.start);
            long double end = start + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                start = projectClock.at_frame(clip.absoluteFrameAnchor).qn;
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                if (duration > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
                    throw std::overflow_error("absolute clip range exceeds the project frame domain");
                }
                end = projectClock.at_frame(clip.absoluteFrameAnchor + duration).qn;
            }
            endBeat = std::max(endBeat, end);
        }
        const long double startBeat = number(params, "start_beat").value_or(0.0);
        const long double durationBeats = number(params, "duration_beats").value_or(
            static_cast<double>(std::clamp(endBeat - startBeat, 4.0L, 128.0L)));
        const long double visibleEnd = startBeat + durationBeats;
        const double left = 170.0;
        const double right = static_cast<double>(width) - 24.0;
        const double top = 56.0;
        const double bottom = static_cast<double>(height) - 28.0;
        const double laneHeight = tracks.empty() ? bottom - top : (bottom - top) / static_cast<double>(tracks.size());
        const double pixelsPerBeat = (right - left) / static_cast<double>(durationBeats);
        const std::uint64_t frameStart = tempo.frame_at_qn(startBeat);
        const std::uint64_t frameEnd = tempo.frame_at_qn(visibleEnd);
        if (frameEnd <= frameStart) throw std::invalid_argument("observation window is not representable at the selected sample rate");

        const auto path = artifactPath(job, ".png");
        const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (descriptor < 0) throw std::runtime_error("could not create PNG artifact exclusively");
        ::close(descriptor);
        updateProgress(job, 0.15);
        cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
        if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(surface);
            throw std::runtime_error("Cairo could not allocate the arrangement image");
        }
        cairo_t* cairo = cairo_create(surface);
        cairo_set_source_rgb(cairo, 0.10, 0.11, 0.13);
        cairo_paint(cairo);
        cairo_rectangle(cairo, left, top, right - left, bottom - top);
        cairo_set_source_rgb(cairo, 0.13, 0.15, 0.18);
        cairo_fill(cairo);
        drawText(cairo, project.name, 24, 18, width - 48, 24, "#f2d6a2");
        drawText(cairo, "Arrangement · revision " + project.revisionId, 24, 36, width - 48, 18, "#9aa4b2");

        for (std::size_t index = 0; index < tracks.size(); ++index) {
            const double y = top + static_cast<double>(index) * laneHeight;
            cairo_set_source_rgb(cairo, index % 2 == 0 ? 0.15 : 0.17,
                                 index % 2 == 0 ? 0.17 : 0.19,
                                 index % 2 == 0 ? 0.20 : 0.22);
            cairo_rectangle(cairo, left, y, right - left, laneHeight);
            cairo_fill(cairo);
            drawText(cairo, tracks[index]->name.empty() ? tracks[index]->id : tracks[index]->name,
                     16, y + std::max(1.0, laneHeight / 2.0 - 7.0), left - 24,
                     std::min(20.0, laneHeight), tracks[index]->enabled ? "#d8dee8" : "#727985");
        }
        const auto firstMeter = tempo.bar_at_qn(startBeat);
        const long double beatLength = 4.0L / firstMeter.denominator;
        long double gridQn = firstMeter.barStart +
            std::ceil((startBeat - firstMeter.barStart) / beatLength) * beatLength;
        gridQn = std::min(gridQn, firstMeter.barEnd);
        Json meterGrid = Json::array();
        while (gridQn < visibleEnd) {
            const auto position = tempo.bar_at_qn(gridQn);
            const bool accent = position.beat == 1;
            const double x = left + static_cast<double>(gridQn - startBeat) * pixelsPerBeat;
            cairo_set_source_rgba(cairo, accent ? 0.62 : 0.40, accent ? 0.65 : 0.43,
                                  accent ? 0.70 : 0.46, accent ? 0.42 : 0.18);
            cairo_set_line_width(cairo, accent ? 1.0 : 0.6);
            cairo_move_to(cairo, x, top);
            cairo_line_to(cairo, x, bottom);
            cairo_stroke(cairo);
            if (accent) drawText(cairo, std::to_string(position.bar), x + 3, 39, 40, 14, "#a7b0bc");
            if (meterGrid.size() >= 16'384) {
                throw std::length_error("arrangement meter grid exceeds the rendering limit");
            }
            meterGrid.push_back({{"qn", static_cast<double>(gridQn)},
                                 {"frame", tempo.frame_at_qn(gridQn)},
                                 {"bar", position.bar}, {"beat", position.beat},
                                 {"numerator", position.numerator},
                                 {"denominator", position.denominator},
                                 {"accent", accent}, {"x", x}});
            long double nextQn = std::min(gridQn + 4.0L / position.denominator, position.barEnd);
            // barEnd already truncates this beat at the next meter change.
            if (!(nextQn > gridQn)) throw std::logic_error("meter grid did not advance");
            gridQn = nextQn;
        }
        std::map<std::string, std::size_t, std::less<>> rowByTrack;
        for (std::size_t index = 0; index < tracks.size(); ++index) rowByTrack.emplace(tracks[index]->id, index);
        for (const auto& clip : project.clips) {
            const auto row = rowByTrack.find(clip.trackId);
            if (row == rowByTrack.end()) continue;
            long double clipStart = beatValue(clip.start);
            long double clipEnd = clipStart + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                clipStart = projectClock.at_frame(clip.absoluteFrameAnchor).qn;
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                if (duration > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
                    throw std::overflow_error("absolute clip range exceeds the project frame domain");
                }
                clipEnd = projectClock.at_frame(clip.absoluteFrameAnchor + duration).qn;
            }
            if (clipEnd <= startBeat || clipStart >= visibleEnd) continue;
            const long double clippedStart = std::max(clipStart, startBeat);
            const long double clippedEnd = std::min(clipEnd, visibleEnd);
            const double x = left + static_cast<double>(clippedStart - startBeat) * pixelsPerBeat;
            const double clipWidth = std::max(2.0, static_cast<double>(clippedEnd - clippedStart) * pixelsPerBeat);
            const double rowY = top + static_cast<double>(row->second) * laneHeight;
            const double clipHeight = std::max(5.0, std::min(22.0, laneHeight - 8.0));
            const double y = rowY + std::max(3.0, (laneHeight - clipHeight) / 2.0);
            setSource(cairo, trackColor(*tracks[row->second], row->second), 0.95);
            cairo_rectangle(cairo, x, y, clipWidth, clipHeight);
            cairo_fill(cairo);
            std::string label = clip.id;
            if (!clip.patternId.empty()) {
                const auto pattern = std::find_if(project.patterns.begin(), project.patterns.end(),
                    [&](const Pattern& value) { return value.id == clip.patternId; });
                if (pattern != project.patterns.end() && !pattern->name.empty()) label = pattern->name;
            } else if (!clip.assetId.empty()) label = clip.assetId;
            drawText(cairo, label, x + 4, y + 2, clipWidth - 8, clipHeight - 4, "#101318");
        }
        updateProgress(job, 0.78);
        cairo_destroy(cairo);
        const cairo_status_t pngStatus = cairo_surface_write_to_png(surface, path.c_str());
        cairo_surface_destroy(surface);
        if (pngStatus != CAIRO_STATUS_SUCCESS) throw std::runtime_error("Cairo failed to write the arrangement PNG");
        std::error_code sizeError;
        const auto bytes = std::filesystem::file_size(path, sizeError);
        if (sizeError || bytes < 8) throw std::runtime_error("arrangement PNG artifact is empty");
        Json lanes = Json::array();
        for (std::size_t index = 0; index < tracks.size(); ++index) {
            lanes.push_back({{"track_id", tracks[index]->id}, {"y", top + static_cast<double>(index) * laneHeight},
                             {"height", laneHeight}});
        }
        const std::string artifactId = registerArtifact(job, path, "image/png",
            Json{{"view", "arrangement"}, {"width", width}, {"height", height},
                 {"delay_compensation_frames", nullptr},
                 {"rendering_original_sources", false}, {"original_sources_reason", nullptr}});
        const Artifact& artifact = job->artifacts.back();
        Json result = provenance(*job, sampleRate, frameStart, frameEnd, "arrangement",
                                 "image/png", 0.0, std::nullopt, false, {});
        result["musical_range"] = musicalRange(tempo, frameStart, frameEnd);
        result["view"] = "arrangement";
        result["media"] = {{"path", path.string()}, {"artifact_id", artifactId},
                           {"mime_type", "image/png"}, {"bytes", bytes},
                           {"sha256", artifact.sha256}, {"width", width}, {"height", height},
                           {"delay_compensation_frames", nullptr},
                           {"rendering_original_sources", false},
                           {"original_sources_reason", nullptr},
                           {"retained_until_seconds", options.artifactLifetime.count()}};
        result["coordinate_transform"] = {{"space", "quarter_notes"},
                                           {"sample_rate", sampleRate},
                                           {"frame_start", frameStart}, {"frame_end", frameEnd},
                                           {"start", static_cast<double>(startBeat)},
                                           {"end", static_cast<double>(visibleEnd)},
                                           {"x_origin", left}, {"pixels_per_quarter", pixelsPerBeat},
                                           {"meter_grid", std::move(meterGrid)},
                                           {"lanes", std::move(lanes)}};
        result["listening_claim"] = false;
        updateProgress(job, 0.98);
        return result;
    }

    ObservationProviderOptions options;
    const std::string idPrefix;
    std::atomic<std::uint64_t> nextSequence{0};
    std::atomic<std::uint64_t> nextArtifactSequence{0};
    std::mutex mutex;
    std::condition_variable condition;
    bool shuttingDown{false};
    bool realtimePressure{false};
    std::string pressureOwner;
    std::size_t activeJobCount{};
    std::size_t pressureWaiters{};
    std::uint64_t pressureWaits{};
    std::uint64_t pressureLimitedJobs{};
    std::vector<std::weak_ptr<Job>> activeJobs;
    std::deque<std::shared_ptr<Job>> queue;
    std::unordered_map<std::string, std::shared_ptr<Job>> jobs;
    std::unordered_map<std::string, std::string> idempotencyJobs;
    std::vector<std::thread> workers;
    std::once_flag shutdownOnce;
};

IndependentObservationProvider::IndependentObservationProvider(ObservationProviderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

IndependentObservationProvider::~IndependentObservationProvider() = default;

void IndependentObservationProvider::shutdown() noexcept {
    if (impl_) impl_->shutdown();
}

void IndependentObservationProvider::revokeClient(std::string_view clientId) {
    if (impl_) impl_->revokeClient(clientId);
}

nlohmann::json IndependentObservationProvider::submit(
    std::string_view method, const nlohmann::json& params,
    const Project& immutableSnapshot, const std::filesystem::path& projectRoot,
    const ClientContext& client) {
    if (!impl_) return failure("UNAVAILABLE", "observation provider is stopped");
    try {
        return impl_->submit(method, params, immutableSnapshot, projectRoot, client);
    } catch (const std::exception& error) {
        return failure("INVALID_PARAMS", error.what());
    } catch (...) {
        return failure("INTERNAL_ERROR", "observation request failed");
    }
}

nlohmann::json IndependentObservationProvider::submitGroup(
    std::string_view method, const nlohmann::json& params,
    std::span<const Project> immutableSnapshots,
    const std::filesystem::path& projectRoot, const ClientContext& client) {
    if (!impl_) return failure("UNAVAILABLE", "observation provider is stopped");
    try {
        return impl_->submitGroup(method, params, immutableSnapshots, projectRoot, client);
    } catch (const std::exception& error) {
        return failure("INVALID_PARAMS", error.what());
    } catch (...) {
        return failure("INTERNAL_ERROR", "observation group request failed");
    }
}

void IndependentObservationProvider::setRealtimePressure(bool pressured) noexcept {
    if (impl_) impl_->setRealtimePressure(pressured);
}

ObservationProviderStats IndependentObservationProvider::stats() const noexcept {
    if (impl_) return impl_->stats();
    return {};
}

std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
IndependentObservationProvider::auditionGroup(std::string_view jobId, const ClientContext& client,
                                               const std::filesystem::path& projectRoot) const {
    if (!impl_ || !client.trustedUser) {
        return std::unexpected(ObservationAccessError{"FORBIDDEN", "trusted in-process access is required"});
    }
    std::error_code rootError;
    const auto canonicalRoot = std::filesystem::canonical(projectRoot, rootError);
    if (rootError) {
        return std::unexpected(ObservationAccessError{"NOT_FOUND", "audition group is unavailable"});
    }
    std::vector<std::filesystem::path> removed;
    std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError> result =
        std::unexpected(ObservationAccessError{"NOT_FOUND", "audition group is unavailable"});
    {
        std::lock_guard lock(impl_->mutex);
        impl_->pruneExpiredLocked(removed);
        const auto found = impl_->jobs.find(std::string(jobId));
        if (found != impl_->jobs.end() && found->second->owner == ownerKey(client) &&
            found->second->method == "compare" &&
            found->second->auditionRequested &&
            found->second->root.lexically_normal() == canonicalRoot.lexically_normal()) {
            if (found->second->state != Impl::State::completed) {
                result = std::unexpected(ObservationAccessError{"NOT_READY", "audition group is not complete"});
            } else if (found->second->audition) {
                result = found->second->audition;
            }
        }
    }
    for (const auto& path : removed) impl_->removeArtifact(path);
    return result;
}

} // namespace divisi
