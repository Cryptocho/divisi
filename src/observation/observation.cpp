#include <divisi/observation.hpp>
#include <divisi/authorized_jobs.hpp>
#include <divisi/observation_views.hpp>
#include <divisi/external.hpp>
#include <divisi/media.hpp>

#include <nlohmann/json.hpp>

#include "observation_internal.hpp"
#include "rendering.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <filesystem>
#include <iomanip>
#include <limits>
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
using observation::detail::arrayContains;
using observation::detail::boolean;
using observation::detail::isReferenceSourceId;
using observation::detail::isWithin;
using observation::detail::kMaximumStartSeconds;
using observation::detail::number;
using observation::detail::parseEncoding;
using observation::detail::stringValue;
using observation::detail::unsignedInteger;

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

    struct RenderBridgeAdapter final : observation::detail::RenderBridge {
        Impl& owner;
        const std::shared_ptr<Job>& job;

        RenderBridgeAdapter(Impl& owner, const std::shared_ptr<Job>& job)
            : owner(owner), job(job) {}

        [[nodiscard]] bool cooperate() override { return owner.cooperate(job); }
        void progress(double value) override { owner.updateProgress(job, value); }
        [[nodiscard]] std::filesystem::path allocatePath(std::string_view extension) override {
            return owner.artifactPath(job, extension);
        }
        void writeBytes(const std::filesystem::path& path,
                        std::span<const std::uint8_t> bytes) override {
            owner.writeArtifactBytes(path, bytes);
        }
        [[nodiscard]] observation::detail::ArtifactDescriptor registerFile(
            const std::filesystem::path& path, std::string_view mimeType, Json metadata) override {
            const std::string id = owner.registerArtifact(job, path, std::string(mimeType),
                                                          std::move(metadata));
            const Artifact& artifact = job->artifacts.back();
            return {id, artifact.bytes, artifact.sha256};
        }
    };

    [[nodiscard]] Json runOfflineJob(const std::shared_ptr<Job>& job) {
        RenderBridgeAdapter bridge(*this, job);
        const observation::detail::RenderInput input{
            job->method, job->id, job->groupId, job->projectId, job->snapshot,
            std::span<const Project>(job->memberSnapshots),
            std::span<const Json>(job->memberSpecs),
            std::span<const std::string>(job->memberObservationIds),
            job->root, job->params, job->stopSource.get_token()};
        observation::detail::RenderResult rendered =
            observation::detail::renderOffline(input, options, bridge);
        job->audition = std::move(rendered.audition);
        return std::move(rendered.value);
    }

    [[nodiscard]] Json dispatch(const std::shared_ptr<Job>& job) {
        if (job->method == "listen" || job->method == "observe" ||
            job->method == "analyze" || job->method == "compare") {
            return runOfflineJob(job);
        }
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

    void handleWorkerFailure(const std::shared_ptr<Job>& job, const std::exception& error,
                             const observation::detail::RenderError* renderError = nullptr) {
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

        Project releasedSnapshot = std::move(job->snapshot);
        std::vector<Project> releasedMembers = std::move(job->memberSnapshots);
        std::vector<std::filesystem::path> rejectedArtifacts;
        {
            std::lock_guard lock(mutex);
            rejectedArtifacts = takeArtifactPaths(*job);
            if (renderError && !job->revoked) {
                job->errorCode = renderError->code();
                job->errorData = renderError->data();
            }
            const bool externalDependencyFailure = dependency.unresolved ||
                job->errorCode == "UNRESOLVED_DEPENDENCY";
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
            } catch (const observation::detail::RenderError& error) {
                handleWorkerFailure(job, error, &error);
            } catch (const std::exception& error) {
                handleWorkerFailure(job, error);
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
