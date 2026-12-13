#include <divisi/observation.hpp>

#include <divisi/engine.hpp>
#include <divisi/media.hpp>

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

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace divisi {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kRenderBlockFrames = 512;
constexpr std::uint64_t kMaximumStartSeconds = 600;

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

struct TempoSegment {
    long double beat{};
    long double second{};
    double bpm{120.0};
};

class ObservationTempoMap {
public:
    explicit ObservationTempoMap(const Project& project) {
        auto points = project.tempoMap;
        if (points.empty()) points.push_back({MusicalTime{0, 1}, 120.0, {}});
        std::stable_sort(points.begin(), points.end(), [](const TempoPoint& left, const TempoPoint& right) {
            return left.at < right.at;
        });
        long double second = 0.0L;
        long double previousBeat = beatValue(points.front().at);
        double previousBpm = points.front().bpm;
        segments_.push_back({previousBeat, second, previousBpm});
        for (std::size_t index = 1; index < points.size(); ++index) {
            const long double beat = beatValue(points[index].at);
            if (beat <= previousBeat || !std::isfinite(points[index].bpm) || points[index].bpm <= 0.0) {
                throw std::invalid_argument("tempo map has invalid positions or BPM");
            }
            second += (beat - previousBeat) * (60.0L / previousBpm);
            previousBeat = beat;
            previousBpm = points[index].bpm;
            segments_.push_back({beat, second, previousBpm});
        }
        if (segments_.front().beat > 0.0L) {
            segments_.insert(segments_.begin(), {0.0L, 0.0L, segments_.front().bpm});
        } else if (segments_.front().beat < 0.0L) {
            const long double offset = -segments_.front().beat * (60.0L / segments_.front().bpm);
            for (auto& segment : segments_) segment.second += offset;
        }
    }

    [[nodiscard]] long double beatAtFrame(std::uint64_t frame, std::uint32_t sampleRate) const {
        if (sampleRate == 0) return 0.0L;
        const long double seconds = static_cast<long double>(frame) / sampleRate;
        const auto it = std::upper_bound(segments_.begin(), segments_.end(), seconds,
            [](long double value, const TempoSegment& segment) { return value < segment.second; });
        const TempoSegment& segment = it == segments_.begin() ? segments_.front() : *(it - 1);
        return segment.beat + (seconds - segment.second) * (segment.bpm / 60.0L);
    }

    [[nodiscard]] std::uint64_t frameAtBeat(long double beat, std::uint32_t sampleRate) const {
        const auto it = std::upper_bound(segments_.begin(), segments_.end(), beat,
            [](long double value, const TempoSegment& segment) { return value < segment.beat; });
        const TempoSegment& segment = it == segments_.begin() ? segments_.front() : *(it - 1);
        const long double seconds = segment.second + (beat - segment.beat) * (60.0L / segment.bpm);
        const long double frames = seconds * sampleRate;
        if (!std::isfinite(static_cast<double>(frames)) || frames < 0.0L ||
            frames > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
            return 0;
        }
        return static_cast<std::uint64_t>(std::floor(frames + 0.5L));
    }

private:
    std::vector<TempoSegment> segments_;
};

[[nodiscard]] std::string errorText(const MediaError& error) {
    return error.message.empty() ? "media operation failed" : error.message;
}


} // namespace

struct IndependentObservationProvider::Impl {
    enum class State { queued, running, completed, failed, cancelled };

    struct Job {
        std::string id;
        std::string owner;
        std::string method;
        std::string projectId;
        Project snapshot;
        std::filesystem::path root;
        Json params;
        State state{State::queued};
        double progress{};
        Clock::time_point updated{Clock::now()};
        std::filesystem::path artifact;
        Json result;
        std::string errorCode;
        std::string errorMessage;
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
            options.maximumImageDimension < 320 || options.maximumImagePixels < 320ULL * 200ULL) {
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

    void pruneExpiredLocked(std::vector<std::filesystem::path>& removed) {
        const auto now = Clock::now();
        for (auto it = jobs.begin(); it != jobs.end();) {
            const auto& job = it->second;
            const bool terminal = job->state == State::completed || job->state == State::failed ||
                                  job->state == State::cancelled;
            if (terminal && now - job->updated >= options.artifactLifetime) {
                if (!job->artifact.empty()) removed.push_back(job->artifact);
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
            if (found == jobs.end() || found->second->owner != ownerKey(client) ||
                found->second->projectId != snapshot.id ||
                found->second->root.lexically_normal() != root.lexically_normal()) {
                error = failure("NOT_FOUND", "observation job is unavailable or expired");
            } else {
                result = found->second;
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        return result;
    }

    [[nodiscard]] Json jobStatus(const std::shared_ptr<Job>& job) {
        std::lock_guard lock(mutex);
        Json response{{"job_id", job->id}, {"observation_id", job->id},
                      {"state", stateText(job->state)}, {"progress", job->progress}};
        if (job->state == State::completed) response["result"] = job->result;
        if (job->state == State::failed) {
            response["error"] = {{"code", job->errorCode}, {"message", job->errorMessage}};
        }
        if (job->state == State::cancelled) response["cancelled"] = true;
        return response;
    }

    [[nodiscard]] Json submit(std::string_view method, const Json& params,
                              const Project& snapshot, const std::filesystem::path& root,
                              const ClientContext& client) {
        if (!allowed(client)) {
            return failure("FORBIDDEN", "observation permission and a client scope are required");
        }
        if (!params.is_object()) return failure("INVALID_PARAMS", "observation parameters must be an object");

        const bool statusRequest = method == "observation.status" || method == "status";
        const bool getRequest = method == "observation.get" || method == "get";
        const bool cancelRequest = method == "observation.cancel" || method == "cancel";
        if (statusRequest || getRequest || cancelRequest) {
            Json error;
            auto job = findJob(params, client, snapshot, root, error);
            if (!job) return error;
            if (statusRequest) return jobStatus(job);
            if (getRequest) {
                std::lock_guard lock(mutex);
                if (job->state != State::completed) {
                    return failure("NOT_READY", "observation artifact is not complete");
                }
                return Json{{"job_id", job->id}, {"observation_id", job->id},
                            {"result", job->result}};
            }
            Project releasedSnapshot;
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
                }
                return Json{{"job_id", job->id}, {"observation_id", job->id},
                            {"cancelled", true}, {"state", stateText(job->state)}};
            }
            return Json{{"job_id", job->id}, {"observation_id", job->id},
                        {"cancelled", false}, {"state", stateText(job->state)}};
        }

        if (method != "listen" && method != "observe") {
            return failure("UNSUPPORTED_METHOD", "observation method is not implemented");
        }
        if (snapshot.tracks.size() > 4096 || snapshot.devices.size() > 16'384 ||
            snapshot.clips.size() > 200'000 || snapshot.patterns.size() > 100'000 ||
            snapshot.assets.size() > 4096) {
            return failure("RESOURCE_LIMIT", "project exceeds the bounded observation graph limits");
        }
        std::size_t noteCount = 0;
        for (const auto& pattern : snapshot.patterns) {
            if (pattern.notes.size() > 1'000'000 - noteCount) {
                return failure("RESOURCE_LIMIT", "project exceeds the bounded observation note limit");
            }
            noteCount += pattern.notes.size();
        }
        if (method == "listen") {
            if (auto error = validateListen(params, snapshot); error.has_value()) return *error;
        } else {
            if (auto error = validateObserve(params, snapshot); error.has_value()) return *error;
        }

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
                      "gain_db", "format", "track_id", "track_ids", "solo", "bus_id", "device_id",
                      "stage", "tap_id", "include_reference", "branch", "revision"});
        } else {
            copyKeys({"view", "width", "height", "start_beat", "duration_beats", "branch", "revision"});
        }
        auto preparedJob = std::make_shared<Job>();
        preparedJob->owner = ownerKey(client);
        preparedJob->method = std::string(method);
        preparedJob->projectId = snapshot.id;
        preparedJob->snapshot = snapshot;
        preparedJob->root = root.lexically_normal();
        preparedJob->params = std::move(capturedParams);
        preparedJob->updated = Clock::now();

        std::vector<std::filesystem::path> removed;
        std::shared_ptr<Job> job;
        Json rejection;
        {
            std::lock_guard lock(mutex);
            if (shuttingDown) {
                rejection = failure("UNAVAILABLE", "observation provider is stopped");
            } else {
                pruneExpiredLocked(removed);
                if (queue.size() >= options.maxQueuedJobs) {
                    rejection = failure("BUSY", "observation queue is full");
                } else if (jobs.size() >= options.maxRetainedJobs) {
                    auto victim = jobs.end();
                    for (auto it = jobs.begin(); it != jobs.end(); ++it) {
                        const auto state = it->second->state;
                        if (state == State::completed || state == State::failed || state == State::cancelled) {
                            if (victim == jobs.end() || it->second->updated < victim->second->updated) victim = it;
                        }
                    }
                    if (victim == jobs.end()) {
                        rejection = failure("BUSY", "all retained observation slots are active");
                    } else {
                        if (!victim->second->artifact.empty()) removed.push_back(victim->second->artifact);
                        jobs.erase(victim);
                    }
                }
                if (rejection.is_null()) {
                    preparedJob->id = nextId();
                    job = preparedJob;
                    jobs.emplace(job->id, job);
                    queue.push_back(job);
                }
            }
        }
        for (const auto& path : removed) removeArtifact(path);
        if (!rejection.is_null()) return rejection;
        condition.notify_one();
        return Json{{"accepted", true}, {"job_id", job->id}, {"observation_id", job->id},
                    {"state", "queued"}, {"progress", 0.0},
                    {"revision", snapshot.revisionId}};
    }

    [[nodiscard]] std::optional<Json> validateListen(const Json& params, const Project& project) const {
        if (params.contains("signal") && !params.at("signal").is_string()) {
            return failure("INVALID_PARAMS", "signal must be a string");
        }
        const std::string signal = stringValue(params, "signal", "master");
        if (signal != "master" && signal != "track" && signal != "tracks" && signal != "solo" &&
            signal != "bus" && signal != "device" && signal != "tap") {
            return failure("INVALID_PARAMS", "signal must be master, track, tracks, solo, bus, device, or tap");
        }
        for (const std::string_view key : {"track_id", "bus_id", "device_id", "tap_id", "stage"}) {
            if (params.contains(std::string(key)) && !params.at(std::string(key)).is_string()) {
                return failure("INVALID_PARAMS", std::string(key) + " must be a string");
            }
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
        const std::string format = stringValue(params, "format", "float32");
        try {
            (void)parseEncoding(format);
        } catch (const std::exception& error) {
            return failure("INVALID_PARAMS", error.what());
        }
        if (signal == "track") {
            const auto id = stringValue(params, "track_id");
            const Track* track = findTrack(project, id);
            if (id.empty() || track == nullptr) return failure("INVALID_PARAMS", "track_id must identify a project track");
        } else if (signal == "tracks" || signal == "solo") {
            const auto found = params.find("track_ids");
            if (found == params.end() || !found->is_array() || found->empty() || found->size() > 64) {
                return failure("INVALID_PARAMS", "track_ids must contain 1..64 track IDs");
            }
            std::set<std::string, std::less<>> unique;
            for (const auto& item : *found) {
                if (!item.is_string()) return failure("INVALID_PARAMS", "track_ids entries must be strings");
                const auto id = item.get<std::string>();
                if (!findTrack(project, id) || !unique.insert(id).second) {
                    return failure("INVALID_PARAMS", "track_ids must identify unique project tracks");
                }
            }
        } else if (signal == "bus") {
            const auto id = stringValue(params, "bus_id");
            const Track* track = findTrack(project, id);
            if (!track || track->kind != TrackKind::bus) return failure("INVALID_PARAMS", "bus_id must identify a bus track");
        } else if (signal == "device") {
            const auto id = stringValue(params, "device_id");
            const Device* device = findDevice(project, id);
            if (!device) return failure("INVALID_PARAMS", "device_id must identify a project device");
            const std::string stage = stringValue(params, "stage", "after");
            if (stage != "after") return failure("UNSUPPORTED_TAP", "only the device post-processing tap is available");
        } else if (signal == "tap") {
            const auto id = stringValue(params, "tap_id");
            bool exists = id == "master" || findTrack(project, id) != nullptr || findDevice(project, id) != nullptr;
            if (id.empty() || !exists) return failure("INVALID_PARAMS", "tap_id must identify master, a track, or a device");
            if (stringValue(params, "stage", "after") != "after") {
                return failure("UNSUPPORTED_TAP", "only post-processing engine taps are available");
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Json> validateObserve(const Json& params, const Project&) const {
        if (params.contains("view") && !params.at("view").is_string()) {
            return failure("INVALID_PARAMS", "view must be a string");
        }
        const std::string view = stringValue(params, "view", "arrangement");
        const auto width = unsignedInteger(params, "width").value_or(1280);
        const auto height = unsignedInteger(params, "height").value_or(720);
        if (width < 320 || height < 200 || width > options.maximumImageDimension ||
            height > options.maximumImageDimension || width > options.maximumImagePixels / height) {
            return failure("INVALID_PARAMS", "image dimensions exceed the configured safe range");
        }
        if (params.contains("width") && !unsignedInteger(params, "width")) {
            return failure("INVALID_PARAMS", "width must be a positive integer");
        }
        if (params.contains("height") && !unsignedInteger(params, "height")) {
            return failure("INVALID_PARAMS", "height must be a positive integer");
        }
        const auto start = number(params, "start_beat");
        if (params.contains("start_beat") && (!start || *start < 0.0)) {
            return failure("INVALID_PARAMS", "start_beat must be finite and non-negative");
        }
        const auto duration = number(params, "duration_beats");
        if (params.contains("duration_beats") && (!duration || *duration <= 0.0 || *duration > 1024.0)) {
            return failure("INVALID_PARAMS", "duration_beats must be finite and within 0..1024");
        }
        return std::nullopt;
    }

    void workerLoop() {
        for (;;) {
            std::shared_ptr<Job> job;
            Project releasedSnapshot;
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
                job = std::move(queue.front());
                queue.pop_front();
                if (job->stopSource.stop_requested() || shuttingDown) {
                    job->state = State::cancelled;
                    job->updated = Clock::now();
                    releasedSnapshot = std::move(job->snapshot);
                    continue;
                }
                job->state = State::running;
                job->progress = 0.01;
                job->updated = Clock::now();
            }
            try {
                Json result = job->method == "listen" ? renderListen(job) : renderObserve(job);
                releasedSnapshot = std::move(job->snapshot);
                std::filesystem::path rejectedArtifact;
                {
                    std::lock_guard lock(mutex);
                    if (job->stopSource.stop_requested()) {
                        rejectedArtifact = std::move(job->artifact);
                        job->artifact.clear();
                        job->state = State::cancelled;
                        job->result = Json::object();
                    } else {
                        job->result = std::move(result);
                        job->state = State::completed;
                        job->progress = 1.0;
                    }
                    job->updated = Clock::now();
                }
                removeArtifact(rejectedArtifact);
            } catch (const std::exception& error) {
                releasedSnapshot = std::move(job->snapshot);
                std::filesystem::path rejectedArtifact;
                {
                    std::lock_guard lock(mutex);
                    rejectedArtifact = std::move(job->artifact);
                    job->artifact.clear();
                    if (job->stopSource.stop_requested()) {
                        job->state = State::cancelled;
                    } else {
                        job->state = State::failed;
                        job->errorCode = "OBSERVATION_FAILED";
                        job->errorMessage = error.what();
                    }
                    job->updated = Clock::now();
                }
                removeArtifact(rejectedArtifact);
            } catch (...) {
                releasedSnapshot = std::move(job->snapshot);
                std::filesystem::path rejectedArtifact;
                {
                    std::lock_guard lock(mutex);
                    rejectedArtifact = std::move(job->artifact);
                    job->artifact.clear();
                    job->state = job->stopSource.stop_requested() ? State::cancelled : State::failed;
                    job->errorCode = "OBSERVATION_FAILED";
                    job->errorMessage = "unknown observation worker error";
                    job->updated = Clock::now();
                }
                removeArtifact(rejectedArtifact);
            }
        }
    }

    void updateProgress(const std::shared_ptr<Job>& job, double progress) {
        std::lock_guard lock(mutex);
        if (job->state == State::running) {
            job->progress = std::clamp(progress, job->progress, 0.99);
            job->updated = Clock::now();
        }
    }

    [[nodiscard]] Json provenance(const Job& job, std::uint32_t sampleRate,
                                  std::uint64_t startFrame, std::uint64_t endFrame,
                                  std::string signalPoint, std::string mediaMode,
                                  double gainDb) const {
        Json value{{"observation_id", job.id}, {"project_id", job.snapshot.id},
                   {"revision", job.snapshot.revisionId},
                   {"branch", stringValue(job.params, "branch")},
                   {"sample_rate", sampleRate}, {"frame_start", startFrame},
                   {"frame_end", endFrame}, {"signal_point", std::move(signalPoint)},
                   {"channels", 2}, {"channel_layout", "stereo"},
                   {"delay_compensation_frames", 0}, {"gain_db", gainDb},
                   {"render_mode", "offline"}, {"media_mode", std::move(mediaMode)}};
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
        const auto path = root / (job->id + std::string(extension));
        job->artifact = path;
        return path;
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
            if (boolean(params, "solo", false)) {
                // Select upstream audio sources so the core engine's forward solo propagation
                // retains the requested bus input while detector dependencies remain active.
                std::unordered_map<std::string, std::vector<std::string>> incoming;
                for (const auto& source : project.tracks) {
                    if (!source.outputId.empty()) incoming[source.outputId].push_back(source.id);
                    for (const auto& send : source.sends) {
                        if (!send.sidechain) incoming[send.targetTrackId].push_back(source.id);
                    }
                }
                std::set<std::string, std::less<>> visited;
                std::vector<std::string> pending{tapId};
                while (!pending.empty()) {
                    std::string target = std::move(pending.back());
                    pending.pop_back();
                    if (!visited.insert(target).second) continue;
                    if (const auto found = incoming.find(target); found != incoming.end()) {
                        for (const auto& sourceId : found->second) pending.push_back(sourceId);
                    } else if (findTrack(project, target)) {
                        soloIds.push_back(target);
                    }
                }
                if (soloIds.empty()) soloIds.push_back(tapId);
            }
        } else if (signal == "device") {
            tapId = stringValue(params, "device_id");
            if (boolean(params, "solo", false)) {
                const Device* device = findDevice(project, tapId);
                for (const auto& track : project.tracks) {
                    if (std::find(track.deviceIds.begin(), track.deviceIds.end(), tapId) != track.deviceIds.end()) {
                        soloIds.push_back(track.id);
                        (void)device;
                        break;
                    }
                }
            }
        } else if (signal == "tap") {
            tapId = stringValue(params, "tap_id");
        }

        rejectObservationCacheAssets(project, job->root);
        auto decoded = load_project_assets(project, job->root,
            AssetLoadOptions{sampleRate, options.maxFramesPerAsset, options.maxTotalAssetFrames, false});
        if (!decoded) throw std::runtime_error("asset preparation failed: " + errorText(decoded.error()));
        auto assets = make_audio_asset_views(*decoded);
        std::vector<std::string_view> soloViews;
        soloViews.reserve(soloIds.size());
        for (const auto& id : soloIds) soloViews.emplace_back(id);
        EngineCompileOptions compileOptions;
        compileOptions.soloTrackIds = soloViews;
        compileOptions.includeReferenceTracks = boolean(params, "include_reference", false);
        compileOptions.assets = assets;
        updateProgress(job, 0.08);

        EngineConfig config;
        config.sampleRate = static_cast<double>(sampleRate);
        config.maxFrames = kRenderBlockFrames;
        std::string compileError;
        auto engine = Engine::compile(project, config, compileOptions, &compileError);
        if (!engine) throw std::runtime_error("offline graph compile failed: " + compileError);
        const TapHandle tap = engine->find_tap(tapId);
        if (!tap) throw std::runtime_error("requested engine tap is unavailable: " + tapId);

        const auto path = artifactPath(job, ".wav");
        auto writerResult = WavWriter::open(path, WavOptions{sampleRate, encoding, frameCount, false});
        if (!writerResult) throw std::runtime_error("could not create WAV artifact: " + errorText(writerResult.error()));
        WavWriter writer = std::move(*writerResult);

        if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
        engine->clear_loop();
        if (!engine->reset()) throw std::runtime_error("offline engine reset failed");
        std::vector<float> left(kRenderBlockFrames);
        std::vector<float> right(kRenderBlockFrames);
        std::uint64_t remaining = startFrame;
        std::uint64_t processed = 0;
        while (remaining > 0) {
            if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, kRenderBlockFrames));
            if (!engine->render(left.data(), right.data(), frames)) throw std::runtime_error("offline preroll render failed");
            remaining -= frames;
            processed += frames;
            updateProgress(job, 0.1 + 0.2 * static_cast<double>(processed) / std::max<std::uint64_t>(1, startFrame));
        }

        std::uint64_t rendered = 0;
        while (rendered < frameCount) {
            if (job->stopSource.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(frameCount - rendered,
                                                                                    kRenderBlockFrames));
            if (!engine->render(left.data(), right.data(), frames)) throw std::runtime_error("offline render failed");
            const auto tapFrames = engine->tap_buffer(tap);
            if (tapFrames.size() != frames) throw std::runtime_error("engine tap did not provide the requested block");
            std::array<Stereo, kRenderBlockFrames> output{};
            for (std::uint32_t index = 0; index < frames; ++index) {
                const double l = static_cast<double>(tapFrames[index].l) * gain;
                const double r = static_cast<double>(tapFrames[index].r) * gain;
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
        Json result = provenance(*job, sampleRate, startFrame, endFrame, tapId, "audio/wav", gainDb);
        result["pre_roll_frames"] = startFrame;
        result["frame_count"] = frameCount;
        result["format"] = format;
        result["level"] = {{"peak", peak}, {"rms", rms}, {"peak_dbfs", peak > 0.0 ? 20.0 * std::log10(peak) : -120.0},
                            {"rms_dbfs", rms > 0.0 ? 20.0 * std::log10(rms) : -120.0}};
        result["media"] = {{"path", path.string()}, {"mime_type", "audio/wav"},
                           {"bytes", bytes}, {"retained_until_seconds", options.artifactLifetime.count()}};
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
        const std::uint32_t sampleRate = std::clamp(project.sampleRate,
                                                    options.minimumSampleRate, options.maximumSampleRate);
        ObservationTempoMap tempo(project);
        long double endBeat = 16.0L;
        for (const auto& clip : project.clips) {
            long double start = beatValue(clip.start);
            long double end = start + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                start = tempo.beatAtFrame(clip.absoluteFrameAnchor, sampleRate);
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                end = tempo.beatAtFrame(clip.absoluteFrameAnchor + duration, sampleRate);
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
        const std::uint64_t frameStart = tempo.frameAtBeat(startBeat, sampleRate);
        const std::uint64_t frameEnd = tempo.frameAtBeat(visibleEnd, sampleRate);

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
        const int firstBeat = static_cast<int>(std::floor(startBeat));
        const int lastBeat = static_cast<int>(std::ceil(visibleEnd));
        for (int beat = firstBeat; beat <= lastBeat; ++beat) {
            const double x = left + (static_cast<double>(beat) - static_cast<double>(startBeat)) * pixelsPerBeat;
            if (x < left || x > right) continue;
            const bool bar = beat % 4 == 0;
            cairo_set_source_rgba(cairo, bar ? 0.62 : 0.40, bar ? 0.65 : 0.43, bar ? 0.70 : 0.46,
                                  bar ? 0.42 : 0.18);
            cairo_set_line_width(cairo, bar ? 1.0 : 0.6);
            cairo_move_to(cairo, x, top);
            cairo_line_to(cairo, x, bottom);
            cairo_stroke(cairo);
            if (bar) drawText(cairo, std::to_string(beat / 4 + 1), x + 3, 39, 40, 14, "#a7b0bc");
        }
        std::map<std::string, std::size_t, std::less<>> rowByTrack;
        for (std::size_t index = 0; index < tracks.size(); ++index) rowByTrack.emplace(tracks[index]->id, index);
        for (const auto& clip : project.clips) {
            const auto row = rowByTrack.find(clip.trackId);
            if (row == rowByTrack.end()) continue;
            long double clipStart = beatValue(clip.start);
            long double clipEnd = clipStart + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                clipStart = tempo.beatAtFrame(clip.absoluteFrameAnchor, sampleRate);
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                clipEnd = tempo.beatAtFrame(clip.absoluteFrameAnchor + duration, sampleRate);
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
        Json result = provenance(*job, sampleRate, frameStart, frameEnd, "arrangement", "image/png", 0.0);
        result["view"] = "arrangement";
        result["media"] = {{"path", path.string()}, {"mime_type", "image/png"},
                           {"bytes", bytes}, {"width", width}, {"height", height},
                           {"retained_until_seconds", options.artifactLifetime.count()}};
        result["coordinate_transform"] = {{"space", "quarter_notes"}, {"start", static_cast<double>(startBeat)},
                                           {"end", static_cast<double>(visibleEnd)},
                                           {"x_origin", left}, {"pixels_per_quarter", pixelsPerBeat},
                                           {"lanes", std::move(lanes)}};
        result["listening_claim"] = false;
        updateProgress(job, 0.98);
        return result;
    }

    ObservationProviderOptions options;
    const std::string idPrefix;
    std::atomic<std::uint64_t> nextSequence{0};
    std::mutex mutex;
    std::condition_variable condition;
    bool shuttingDown{false};
    std::deque<std::shared_ptr<Job>> queue;
    std::unordered_map<std::string, std::shared_ptr<Job>> jobs;
    std::vector<std::thread> workers;
    std::once_flag shutdownOnce;
};

IndependentObservationProvider::IndependentObservationProvider(ObservationProviderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

IndependentObservationProvider::~IndependentObservationProvider() = default;

void IndependentObservationProvider::shutdown() noexcept {
    if (impl_) impl_->shutdown();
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

} // namespace divisi
