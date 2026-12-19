#include <divisi/live.hpp>
#include <divisi/catalog.hpp>
#include <divisi/timeline_clock.hpp>
#include <divisi/live_audio_capture.hpp>
#include <divisi/freeze.hpp>

#include "live_graph.hpp"
#include "midi_runtime.hpp"

#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <utility>
#include <nlohmann/json.hpp>

namespace divisi {
using namespace live_detail;
namespace {

constexpr std::size_t kTapCapacity = 256;
constexpr std::size_t kRetireCapacity = 1024;
constexpr std::size_t kFaultHistoryCapacity = 32;
constexpr std::size_t kActiveFaultDrainBudgetPerEngine = 32;
constexpr std::size_t kPendingEventCapacity = 4096;
constexpr std::uint32_t kTapCaptureMaxDurationMs = 5'000;
constexpr std::size_t kTapCaptureMaxFrames = 262'144;
constexpr std::uint32_t kTapCapturePageLimit = 4'096;
constexpr std::uint32_t kMaxTapFrames = 8192;
constexpr std::size_t kCallbackHistoryCapacity = 16;
constexpr std::uint64_t kNoFrame = std::numeric_limits<std::uint64_t>::max();

[[nodiscard]] std::uint64_t hashText(std::string_view text) noexcept {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : text) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash == 0 ? 1 : hash;
}

[[nodiscard]] std::string targetKey(const LiveParameterTarget& target) {
    std::string key;
    key.reserve(target.branch.size() + target.address.deviceId.size() + target.address.key.size() + 2);
    key.append(target.branch);
    key.push_back('\n');
    key.append(target.address.deviceId);
    key.push_back('\n');
    key.append(target.address.key);
    return key;
}

[[nodiscard]] std::uint64_t branchHash(std::string_view branch) noexcept {
    return hashText(branch);
}
[[nodiscard]] bool isMidiInstrumentDevice(const Device& device) noexcept {
    return device.kind == "synth" || device.kind == "sampler" || device.kind == "drums";
}

[[nodiscard]] bool sameMidiControlTargetIdentity(const Project& oldProject,
                                                 const Project& newProject,
                                                 std::string_view trackId) noexcept {
    const Track* oldTrack = findTrack(oldProject, trackId);
    const Track* newTrack = findTrack(newProject, trackId);
    if (oldTrack == nullptr || newTrack == nullptr ||
        oldTrack->id != newTrack->id || oldTrack->kind != newTrack->kind)
        return false;
    std::size_t oldIndex = 0;
    std::size_t newIndex = 0;
    const auto nextInstrument = [](const Project& project, const Track& track,
                                   std::size_t& index) noexcept -> const Device* {
        while (index < track.deviceIds.size()) {
            const Device* device = findDevice(project, track.deviceIds[index++]);
            if (device != nullptr && isMidiInstrumentDevice(*device)) return device;
        }
        return nullptr;
    };
    for (;;) {
        const Device* oldDevice = nextInstrument(oldProject, *oldTrack, oldIndex);
        const Device* newDevice = nextInstrument(newProject, *newTrack, newIndex);
        if (oldDevice == nullptr || newDevice == nullptr)
            return oldDevice == newDevice;
        if (oldDevice->id != newDevice->id || oldDevice->kind != newDevice->kind)
            return false;
    }
}

struct ParameterValueChange {
    ParameterAddress address;
    double value{};
    bool trackFader{};
};

[[nodiscard]] const ParamSpec* findParameterSpec(std::string_view kind,
                                                std::string_view key) noexcept {
    return catalog_parameter(kind, key);
}
[[nodiscard]] bool parameterRequiresGraphRebuild(std::string_view kind,
                                                 std::string_view key) noexcept {
    if (kind == "limiter" && key == "lookahead_frames") return true;
    const ParamSpec* spec = findParameterSpec(kind, key);
    return spec == nullptr || spec->requiresRebuild || spec->readOnly;
}

[[nodiscard]] bool sameCompileOptions(const LiveCompileOptions& a,
                                      const LiveCompileOptions& b) noexcept {
    if (a.engine.sampleRate != b.engine.sampleRate || a.engine.maxFrames != b.engine.maxFrames ||
        a.engine.seed != b.engine.seed || a.engine.controlEventCapacity != b.engine.controlEventCapacity ||
        a.engine.performanceEventCapacity != b.engine.performanceEventCapacity ||
        a.soloTrackIds != b.soloTrackIds || a.mutedTrackIds != b.mutedTrackIds ||
        a.includeReferenceTracks != b.includeReferenceTracks ||
        a.externalDevicePolicy != b.externalDevicePolicy || a.assets.size() != b.assets.size())
        return false;
    for (std::size_t i = 0; i < a.assets.size(); ++i) {
        const AudioAssetView& x = a.assets[i];
        const AudioAssetView& y = b.assets[i];
        if (x.assetId != y.assetId || x.samples != y.samples || x.frames != y.frames ||
            x.sampleRate != y.sampleRate) return false;
    }
    return true;
}
[[nodiscard]] nlohmann::json audioTopology(const Project& project) {
    nlohmann::json shape = toJson(project);
    for (const char* key : {"name", "revision_id", "parent_revision_id"}) shape.erase(key);
    if (shape.contains("tracks") && shape["tracks"].is_array())
        for (auto& track : shape["tracks"])
            if (track.is_object()) track.erase("fader_db");
    if (shape.contains("devices") && shape["devices"].is_array())
        for (auto& device : shape["devices"])
            if (device.is_object()) device.erase("parameters");
    return shape;
}

[[nodiscard]] std::uint64_t audioTopologyHash(const Project& project) {
    return hashText(audioTopology(project).dump());
}
[[nodiscard]] std::uint64_t audioContextHash(const LiveCommittedSnapshot& snapshot) {
    std::uint64_t hash = audioTopologyHash(*snapshot.project);
    const auto combine = [&hash](std::uint64_t value) noexcept {
        hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6U) + (hash >> 2U);
    };
    const LiveCompileOptions& options = snapshot.compileOptions;
    combine(std::bit_cast<std::uint64_t>(options.engine.sampleRate));
    combine(options.engine.maxFrames);
    combine(options.engine.seed);
    combine(options.engine.controlEventCapacity);
    combine(options.engine.performanceEventCapacity);
    combine(options.includeReferenceTracks ? 1U : 0U);
    combine(static_cast<std::uint64_t>(options.externalDevicePolicy));
    for (const std::string& id : options.soloTrackIds) combine(hashText(id));
    for (const std::string& id : options.mutedTrackIds) combine(hashText(id));
    for (const AudioAssetView& asset : options.assets) {
        combine(hashText(asset.assetId));
        combine(reinterpret_cast<std::uintptr_t>(asset.samples));
        combine(asset.frames);
        combine(asset.sampleRate);
    }
    return hash;
}

[[nodiscard]] bool parameterOnlyDiff(const LiveCommittedSnapshot& previous,
                                     const LiveCommittedSnapshot& next,
                                     std::vector<ParameterValueChange>& changes,
                                     std::uint64_t& topologyHash) {
    if (previous.branch != next.branch || !previous.project || !next.project ||
        !sameCompileOptions(previous.compileOptions, next.compileOptions)) return false;
    nlohmann::json before = toJson(*previous.project);
    nlohmann::json after = toJson(*next.project);
    for (const char* key : {"name", "revision_id", "parent_revision_id"}) {
        before.erase(key);
        after.erase(key);
    }
    if (!before.contains("devices") || !after.contains("devices") ||
        !before["devices"].is_array() || !after["devices"].is_array() ||
        before["devices"].size() != after["devices"].size()) return false;
    for (std::size_t i = 0; i < before["devices"].size(); ++i) {
        auto& oldDevice = before["devices"][i];
        auto& newDevice = after["devices"][i];
        if (oldDevice.value("id", std::string{}) != newDevice.value("id", std::string{}) ||
            oldDevice.value("kind", std::string{}) != newDevice.value("kind", std::string{}))
            return false;
        if (!oldDevice.contains("parameters") || !newDevice.contains("parameters") ||
            !oldDevice["parameters"].is_object() || !newDevice["parameters"].is_object())
            return false;
        const auto& oldParams = oldDevice["parameters"];
        const auto& newParams = newDevice["parameters"];
        if (oldParams.size() != newParams.size()) return false;
        const std::string deviceId = oldDevice["id"].get<std::string>();
        const std::string kind = oldDevice["kind"].get<std::string>();
        for (auto it = oldParams.begin(); it != oldParams.end(); ++it) {
            if (!newParams.contains(it.key()) || !it.value().is_number() ||
                !newParams[it.key()].is_number()) return false;
            const double oldValue = it.value().get<double>();
            const double newValue = newParams[it.key()].get<double>();
            if (oldValue == newValue) continue;
            if (parameterRequiresGraphRebuild(kind, it.key())) return false;
            changes.push_back({ParameterAddress{deviceId, it.key()}, newValue});
        }
        oldDevice.erase("parameters");
        newDevice.erase("parameters");
    }
    if (!before.contains("tracks") || !after.contains("tracks") ||
        !before["tracks"].is_array() || !after["tracks"].is_array() ||
        before["tracks"].size() != after["tracks"].size()) return false;
    for (std::size_t i = 0; i < before["tracks"].size(); ++i) {
        auto& oldTrack = before["tracks"][i];
        auto& newTrack = after["tracks"][i];
        if (!oldTrack.is_object() || !newTrack.is_object() ||
            oldTrack.value("id", std::string{}) != newTrack.value("id", std::string{}) ||
            !oldTrack.contains("fader_db") || !newTrack.contains("fader_db") ||
            !oldTrack["fader_db"].is_number() || !newTrack["fader_db"].is_number())
            return false;
        const double oldFaderDb = oldTrack["fader_db"].get<double>();
        const double newFaderDb = newTrack["fader_db"].get<double>();
        if (oldFaderDb != newFaderDb) {
            const std::string trackId = oldTrack["id"].get<std::string>();
            changes.push_back({
                ParameterAddress{trackId, "fader_db"}, newFaderDb, true});
        }
        oldTrack.erase("fader_db");
        newTrack.erase("fader_db");
    }
    if (before != after) return false;
    topologyHash = audioContextHash(next);
    return true;
}

constexpr std::size_t kMaxSourcesPerParameter = 16;

struct TargetRecord {
    std::string key;
    LiveParameterTarget target;
    std::uint64_t branchId{};
    std::vector<std::unique_ptr<SourceValueRecord>> sources;
    std::array<std::atomic<SourceValueRecord*>, kMaxSourcesPerParameter> activeSources{};
    std::atomic<std::uint32_t> activeSourceCount{};
    std::atomic<std::uint64_t> generation{};
    std::atomic<std::uint64_t> gestureProjectHash{};
    std::atomic<std::uint64_t> gestureRevisionHash{};
    std::atomic<std::uint64_t> valueEpoch{};
    std::atomic<bool> gestureActive{};
    std::atomic<bool> registered{};
    std::atomic<bool> visible{};
    std::atomic<bool> trackFaderTarget{};
    std::atomic<bool> hasManualValue{};
    std::atomic<double> manualValue{};
    std::atomic<double> baseValue{};
    std::atomic<double> effectiveValue{};
    std::atomic<bool> acceptsLiveWrites{true};
};

struct MeterRecord {
    std::string trackId;
    std::atomic<float> peakLeft{};
    std::atomic<float> peakRight{};
    std::atomic<float> rmsLeft{};
    std::atomic<float> rmsRight{};
};

struct ParameterEvent {
    std::uint32_t target{};
    std::uint64_t generation{};
    std::uint64_t frame{liveFrameNow};
    double value{};
    LiveGesturePhase phase{LiveGesturePhase::change};
    bool manual{};
    std::uint64_t order{};
    bool baseUpdate{};
    std::uint64_t request{};
    std::uint64_t topologyHash{};
    std::uint32_t batchCount{};
    std::uint64_t valueEpoch{};
    std::uint64_t projectHash{};
    std::uint64_t logicalBranchHash{};
    std::uint64_t revisionHash{};
    std::uint64_t committedRevisionHash{};
    bool trackFader{};
    bool commitHandoff{};
};

[[nodiscard]] bool parameterEventBefore(const ParameterEvent& a,
                                        const ParameterEvent& b) noexcept {
    if (a.frame != b.frame) return a.frame < b.frame;
    if (a.manual != b.manual) return a.manual;
    return a.order < b.order;
}

struct CommitBatchState {
    std::uint64_t request{};
    std::uint32_t remaining{};
    bool failed{};
    bool active{};
};
enum class TransportCommandType : std::uint8_t { play, pause, stop };
struct TransportCommand {
    TransportCommandType type{TransportCommandType::pause};
    bool preserveTails{};
    std::uint64_t sequence{};
    std::uint64_t restartEpoch{};
};
struct MusicalLoopIntent {
    MusicalTime start;
    MusicalTime end;
    LoopMode mode{LoopMode::restartFromPreRoll};
};
template <std::size_t Capacity>
class RetireQueue final {
public:
    [[nodiscard]] std::size_t available() const noexcept {
        const std::size_t written = write_.load(std::memory_order_relaxed);
        const std::size_t read = read_.load(std::memory_order_acquire);
        const std::size_t used = written - read;
        return used >= Capacity ? 0 : Capacity - used;
    }
    [[nodiscard]] bool has_space() const noexcept { return available() != 0; }
    [[nodiscard]] bool push(Graph* graph) noexcept {
        const std::size_t written = write_.load(std::memory_order_relaxed);
        const std::size_t read = read_.load(std::memory_order_acquire);
        if (written - read >= Capacity) return false;
        values_[written % Capacity] = graph;
        write_.store(written + 1, std::memory_order_release);
        return true;
    }
    [[nodiscard]] bool pop(Graph*& graph) noexcept {
        const std::size_t read = read_.load(std::memory_order_relaxed);
        const std::size_t written = write_.load(std::memory_order_acquire);
        if (read == written) return false;
        graph = values_[read % Capacity];
        read_.store(read + 1, std::memory_order_release);
        return true;
    }
private:
    alignas(64) std::array<Graph*, Capacity> values_{};
    alignas(64) std::atomic<std::size_t> write_{};
    alignas(64) std::atomic<std::size_t> read_{};
};

struct BuildRequest {
    std::uint64_t id{};
    std::shared_ptr<const LiveCommittedSnapshot> source;
    std::optional<LoopRegion> loop;
    std::optional<MusicalLoopIntent> musicalLoop;
    std::optional<std::uint64_t> seekFrame;
    std::optional<LiveTransportSnapshot::State> stateAfterAdoption;
    bool forceCompile{};
    std::uint64_t transportSequenceAtBuild{};
    std::uint64_t restartEpochAtBuild{};
    std::vector<std::string> probeSources;
};
struct GraphRequestInfo {
    std::string projectId;
    std::string branch;
    std::string revision;
    std::vector<LiveProbeDescriptor> probes;
    std::optional<LoopRegion> loop;
};
struct CapturedOverrideValue {
    std::uint32_t target{};
    std::uint64_t generation{};
    double value{};
};
class TapCaptureOwner {
private:
    struct Capture {
        std::uint64_t id{};
        std::string projectId;
        std::string branch;
        std::uint64_t branchId{};
        std::string revision;
        std::string sourceId;
        std::uint32_t sampleRate{};
        std::atomic<std::uint32_t> delayCompensationFrames{};
        std::uint64_t requestedFrames{};
        std::atomic<std::uint64_t> compileRequest{};
        std::atomic<std::uint64_t> versionRequest{};
        std::uint64_t graphRequest{};    // audio-thread-only
        std::vector<ProbeSample> samples;
        std::unique_ptr<CapturedOverrideValue[]> overrides;
        std::size_t overrideCapacity{};
        std::atomic<std::size_t> overrideCount{};
        std::atomic<LiveTapCaptureState> state{LiveTapCaptureState::preparing};
        std::atomic<LiveTapCaptureEndReason> endReason{LiveTapCaptureEndReason::none};
        std::atomic<ProbeValueKind> kind{ProbeValueKind::stereo};
        std::atomic<std::uint64_t> capturedFrames{};
        std::atomic<std::uint64_t> lostFrames{};
        std::atomic<std::uint64_t> droppedFrames{};
        std::atomic<std::uint64_t> firstTimelineFrame{};
        std::atomic<std::uint64_t> firstMonotonicFrame{};
        std::atomic<std::uint64_t> lastTimelineFrame{};
        std::atomic<std::uint64_t> lastMonotonicFrame{};
        std::atomic<std::uint64_t> loopPassStart{};
        std::atomic<std::uint64_t> loopPassEnd{};
        std::atomic<bool> truncated{};
        std::atomic<bool> cancelRequested{};
        std::uint64_t lastBlockSequence{}; // audio-thread-only
        std::uint64_t lastProbeDropped{};  // audio-thread-only
        bool captureStarted{};             // audio-thread-only
        bool subscribedMain{};             // audio-thread-only
        bool subscribedMonitor{};          // audio-thread-only
        bool selectedMonitor{};            // audio-thread-only
    };

public:
    [[nodiscard]] static bool validRequest(const LiveTapCaptureRequest& request) noexcept {
        return !request.sourceId.empty() && !request.expectedProjectId.empty() &&
            !request.expectedBranch.empty() && !request.expectedRevision.empty() &&
            request.durationMs != 0 && request.durationMs <= kTapCaptureMaxDurationMs;
    }

    template <class Prepare>
    [[nodiscard]] bool begin(const LiveTapCaptureRequest& request,
                             std::uint32_t sampleRate, std::uint32_t delayCompensationFrames,
                             std::uint64_t activeRequest, bool predeclared,
                             Prepare&& prepare, std::uint64_t& captureId) {
        captureId = 0;
        const std::uint64_t requestedFrames =
            (static_cast<std::uint64_t>(sampleRate) * request.durationMs + 999U) / 1000U;
        if (requestedFrames == 0) return false;
        const std::size_t storedFrames = static_cast<std::size_t>(
            std::min<std::uint64_t>(requestedFrames, kTapCaptureMaxFrames));

        std::unique_ptr<Capture> capture;
        try {
            capture = std::make_unique<Capture>();
            capture->projectId = request.expectedProjectId;
            capture->branch = request.expectedBranch;
            capture->branchId = branchHash(request.expectedBranch);
            capture->revision = request.expectedRevision;
            capture->sourceId = request.sourceId;
            capture->sampleRate = sampleRate;
            capture->delayCompensationFrames.store(
                delayCompensationFrames, std::memory_order_relaxed);
            capture->requestedFrames = requestedFrames;
            capture->samples.resize(storedFrames);
            capture->overrides = std::make_unique<CapturedOverrideValue[]>(kTargetCapacity);
            capture->overrideCapacity = kTargetCapacity;
            capture->truncated.store(requestedFrames > storedFrames,
                                     std::memory_order_relaxed);
        } catch (...) {
            return false;
        }

        // Serialize snapshot identity checks with publication; prepare takes workerMutex.
        std::lock_guard lock(mutex_);
        if (capture_ != nullptr || active_.load(std::memory_order_acquire) != nullptr)
            return false;
        const std::optional<std::uint64_t> compileRequest = prepare();
        if (!compileRequest) return false;
        capture->compileRequest.store(predeclared ? 0 : *compileRequest,
                                      std::memory_order_relaxed);
        capture->versionRequest.store(predeclared ? activeRequest : *compileRequest,
                                      std::memory_order_relaxed);
        capture->id = ++nextId_;
        captureId = capture->id;
        capture_ = std::move(capture);
        active_.store(capture_.get(), std::memory_order_release);
        return true;
    }

    void compileFailed(std::uint64_t request, LiveTapCaptureEndReason reason) noexcept {
        compileFailureReason_.store(reason, std::memory_order_relaxed);
        compileFailureRequest_.store(request, std::memory_order_release);
    }

    template <class Action>
    decltype(auto) withLifecycleLock(Action&& action) {
        std::lock_guard lock(mutex_);
        return std::forward<Action>(action)();
    }

    void revisionChangedLocked(bool projectChanged) noexcept {
        if (Capture* capture = active_.load(std::memory_order_acquire)) {
            requestRevisionCancellation(*capture, projectChanged);
        }
    }

private:
    static void requestRevisionCancellation(Capture& capture, bool projectChanged) noexcept {
        capture.endReason.store(
            projectChanged ? LiveTapCaptureEndReason::projectChanged
                           : LiveTapCaptureEndReason::revisionChanged,
            std::memory_order_release);
        capture.cancelRequested.store(true, std::memory_order_release);
    }

public:
    [[nodiscard]] bool cancel(std::uint64_t captureId) noexcept {
        std::lock_guard lock(mutex_);
        if (capture_ == nullptr || capture_->id != captureId) return false;
        if (active_.load(std::memory_order_acquire) == capture_.get()) {
            capture_->endReason.store(LiveTapCaptureEndReason::cancelled,
                                      std::memory_order_release);
            capture_->cancelRequested.store(true, std::memory_order_release);
        }
        return true;
    }

    template <class RemoveProbe>
    [[nodiscard]] bool release(std::uint64_t captureId, RemoveProbe&& removeProbe) {
        std::lock_guard lock(mutex_);
        if (capture_ == nullptr || capture_->id != captureId ||
            active_.load(std::memory_order_acquire) == capture_.get()) return false;
        const LiveTapCaptureState state = capture_->state.load(std::memory_order_acquire);
        if (state == LiveTapCaptureState::preparing || state == LiveTapCaptureState::capturing)
            return false;
        removeProbe(capture_->sourceId);
        capture_.reset();
        return true;
    }

    template <class GraphStatusProvider, class AppendOverrides>
    [[nodiscard]] bool read(std::uint64_t captureId, std::uint64_t offset,
                            std::uint32_t limit, LiveTapCapturePage& page,
                            GraphStatusProvider&& graphStatus,
                            AppendOverrides&& appendOverrides) const {
        if (limit == 0) return false;
        std::lock_guard lock(mutex_);
        if (capture_ == nullptr || capture_->id != captureId) return false;
        const LiveGraphStatus graph = graphStatus();
        if (graph.activeProjectId != capture_->projectId ||
            graph.activeBranch != capture_->branch ||
            graph.activeRevision != capture_->revision) {
            requestRevisionCancellation(*capture_,
                graph.activeProjectId != capture_->projectId);
            return false;
        }
        const Capture& capture = *capture_;
        const std::uint64_t captured = capture.capturedFrames.load(std::memory_order_acquire);
        if (offset > captured) return false;
        const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            std::min(limit, kTapCapturePageLimit), captured - offset));
        page = LiveTapCapturePage{};
        page.samples.assign(capture.samples.begin() + static_cast<std::ptrdiff_t>(offset),
                            capture.samples.begin() +
                                static_cast<std::ptrdiff_t>(offset + count));
        page.nextOffset = offset + count;
        LiveTapCaptureStatus& status = page.status;
        status.captureId = capture.id;
        status.state = capture.state.load(std::memory_order_acquire);
        status.endReason = capture.endReason.load(std::memory_order_acquire);
        if (capture.cancelRequested.load(std::memory_order_acquire) &&
            (status.state == LiveTapCaptureState::preparing ||
             status.state == LiveTapCaptureState::capturing)) {
            status.state = status.endReason == LiveTapCaptureEndReason::compileFailed ||
                           status.endReason == LiveTapCaptureEndReason::unsupportedSource ||
                           status.endReason == LiveTapCaptureEndReason::sourceUnavailable
                ? LiveTapCaptureState::failed : LiveTapCaptureState::cancelled;
        }
        status.projectId = capture.projectId;
        status.branch = capture.branch;
        status.revision = capture.revision;
        status.sourceId = capture.sourceId;
        status.kind = capture.kind.load(std::memory_order_relaxed);
        status.sampleRate = capture.sampleRate;
        status.firstTimelineFrame = capture.firstTimelineFrame.load(std::memory_order_relaxed);
        status.firstMonotonicFrame =
            capture.firstMonotonicFrame.load(std::memory_order_relaxed);
        status.lastTimelineFrame = capture.lastTimelineFrame.load(std::memory_order_relaxed);
        status.lastMonotonicFrame = capture.lastMonotonicFrame.load(std::memory_order_relaxed);
        status.loopPassStart = capture.loopPassStart.load(std::memory_order_relaxed);
        status.loopPassEnd = capture.loopPassEnd.load(std::memory_order_relaxed);
        status.requestedFrames = capture.requestedFrames;
        status.capturedFrames = captured;
        status.lostFrames = capture.lostFrames.load(std::memory_order_relaxed);
        status.droppedFrames = capture.droppedFrames.load(std::memory_order_relaxed);
        status.truncated = capture.truncated.load(std::memory_order_relaxed);
        if (status.state == LiveTapCaptureState::failed)
            status.error = graph.error.empty() ? "live probe capture failed" : graph.error;
        appendOverrides(capture.overrides.get(),
                        capture.overrideCount.load(std::memory_order_acquire),
                        status.activeOverrides);
        status.delayCompensationFrames =
            capture.delayCompensationFrames.load(std::memory_order_acquire);
        return true;
    }

    void refresh(Graph* graph,
                 const std::atomic<std::uint64_t>& activeRequest) noexcept {
        (void)validate(graph, activeRequest);
    }

private:
    [[nodiscard]] Capture* validate(
        Graph* graph, const std::atomic<std::uint64_t>& activeRequest) noexcept {
        Capture* capture = active_.load(std::memory_order_acquire);
        if (capture == nullptr) return nullptr;
        if (capture->cancelRequested.load(std::memory_order_acquire)) {
            const LiveTapCaptureEndReason reason =
                capture->endReason.load(std::memory_order_acquire);
            const bool failed = reason == LiveTapCaptureEndReason::unsupportedSource ||
                reason == LiveTapCaptureEndReason::compileFailed ||
                reason == LiveTapCaptureEndReason::sourceUnavailable;
            finish(graph, *capture,
                failed ? LiveTapCaptureState::failed : LiveTapCaptureState::cancelled,
                reason == LiveTapCaptureEndReason::none
                    ? LiveTapCaptureEndReason::cancelled : reason);
            return nullptr;
        }
        if (graph == nullptr) return capture;
        if (graph->source->project->id != capture->projectId) {
            finish(graph, *capture, LiveTapCaptureState::cancelled,
                   LiveTapCaptureEndReason::projectChanged);
            return nullptr;
        }
        if (graph->branch != capture->branch) {
            finish(graph, *capture, LiveTapCaptureState::cancelled,
                   LiveTapCaptureEndReason::revisionChanged);
            return nullptr;
        }
        const std::uint64_t compileRequest =
            capture->compileRequest.load(std::memory_order_acquire);
        if (compileRequest != 0 &&
            compileFailureRequest_.load(std::memory_order_acquire) == compileRequest) {
            finish(graph, *capture, LiveTapCaptureState::failed,
                   compileFailureReason_.load(std::memory_order_acquire));
            return nullptr;
        }
        const std::uint64_t versionRequest =
            capture->versionRequest.load(std::memory_order_acquire);
        const std::uint64_t activeVersion = activeRequest.load(std::memory_order_acquire);
        if (activeVersion != versionRequest) {
            if (activeVersion < versionRequest) return nullptr;
            finish(graph, *capture, LiveTapCaptureState::cancelled,
                   LiveTapCaptureEndReason::revisionChanged);
            return nullptr;
        }
        if (capture->captureStarted && capture->graphRequest != graph->request) {
            finish(graph, *capture, LiveTapCaptureState::cancelled,
                   LiveTapCaptureEndReason::revisionChanged);
            return nullptr;
        }
        return capture;
    }

public:
    [[nodiscard]] ProbeBinding* prepare(
        Graph& graph, bool monitorEngine,
        const std::atomic<std::uint64_t>& activeRequest) noexcept {
        Capture* capture = validate(&graph, activeRequest);
        if (capture == nullptr) return nullptr;
        ProbeBinding* binding = findBinding(graph, capture->sourceId);
        if (binding == nullptr) return nullptr;
        capture->kind.store(binding->kind, std::memory_order_relaxed);
        if (capture->captureStarted && capture->graphRequest != graph.request) {
            finish(&graph, *capture, LiveTapCaptureState::cancelled,
                   LiveTapCaptureEndReason::revisionChanged);
            return nullptr;
        }
        if ((capture->subscribedMain && monitorEngine) ||
            (capture->subscribedMonitor && !monitorEngine)) {
            capture->lastBlockSequence = 0;
            capture->lastProbeDropped = 0;
        }
        if (capture->subscribedMain && monitorEngine) {
            (void)graph.engine->unsubscribe_probe(binding->handle);
            capture->subscribedMain = false;
        }
        if (capture->subscribedMonitor && !monitorEngine) {
            (void)graph.monitorEngine->unsubscribe_probe(binding->monitorHandle);
            capture->subscribedMonitor = false;
        }
        if (monitorEngine && !capture->subscribedMonitor) {
            if (!graph.monitorEngine->subscribe_probe(binding->monitorHandle)) {
                finish(&graph, *capture, LiveTapCaptureState::failed,
                       LiveTapCaptureEndReason::sourceUnavailable);
                return nullptr;
            }
            capture->subscribedMonitor = true;
        } else if (!monitorEngine && !capture->subscribedMain) {
            if (!graph.engine->subscribe_probe(binding->handle)) {
                finish(&graph, *capture, LiveTapCaptureState::failed,
                       LiveTapCaptureEndReason::sourceUnavailable);
                return nullptr;
            }
            capture->subscribedMain = true;
        }
        capture->selectedMonitor = monitorEngine;
        if (!capture->captureStarted) {
            capture->graphRequest = graph.request;
            capture->delayCompensationFrames.store(
                graph.delayCompensationFrames, std::memory_order_relaxed);
        }
        return binding;
    }

    void captureBlock(Graph& graph, ProbeBinding& binding, bool monitorEngine,
                      std::uint64_t monotonicStart, std::uint64_t timelineStart,
                      std::uint64_t loopPassStart, bool playing, std::uint32_t frames,
                      const std::atomic<std::uint64_t>& activeRequest,
                      const std::array<TargetRecord, kTargetCapacity>& targets,
                      const std::atomic<std::size_t>& targetCount) noexcept {
        Capture* capture = validate(&graph, activeRequest);
        if (capture == nullptr) return;
        Engine& engine = monitorEngine ? *graph.monitorEngine : *graph.engine;
        const ProbeHandle handle = monitorEngine ? binding.monitorHandle : binding.handle;
        const ProbeBlockView view = engine.probe_buffer(handle);
        if (!view.subscribed || view.samples.empty() ||
            (capture->lastBlockSequence != 0 &&
             view.blockSequence == capture->lastBlockSequence)) return;
        if (capture->lastBlockSequence != 0 &&
            view.blockSequence > capture->lastBlockSequence + 1U) {
            capture->lostFrames.fetch_add(
                (view.blockSequence - capture->lastBlockSequence - 1U) *
                    std::max<std::uint32_t>(view.frameCount, 1U),
                std::memory_order_relaxed);
        }
        capture->lastBlockSequence = view.blockSequence;
        if (view.droppedFrames > capture->lastProbeDropped)
            capture->droppedFrames.fetch_add(view.droppedFrames - capture->lastProbeDropped,
                                             std::memory_order_relaxed);
        capture->lastProbeDropped = view.droppedFrames;
        capture->kind.store(view.kind, std::memory_order_relaxed);
        const std::uint64_t captured = capture->capturedFrames.load(std::memory_order_relaxed);
        const std::uint64_t remaining = captured < capture->requestedFrames
            ? capture->requestedFrames - captured : 0;
        const std::size_t storageRemaining = captured < capture->samples.size()
            ? capture->samples.size() - static_cast<std::size_t>(captured) : 0;
        const std::size_t count = std::min<std::size_t>(
            view.samples.size(), std::min<std::uint64_t>(remaining, storageRemaining));
        if (count == 0) {
            const bool sampleLimit = captured < capture->requestedFrames;
            finish(&graph, *capture, LiveTapCaptureState::complete,
                sampleLimit ? LiveTapCaptureEndReason::sampleLimit :
                              LiveTapCaptureEndReason::durationReached);
            return;
        }
        const std::uint64_t passEnd = loopPassStart +
            (playing ? loopWrapCount(timelineStart, frames, graph.loop) : 0U);
        if (!capture->captureStarted) {
            capture->graphRequest = graph.request;
            capture->loopPassStart.store(loopPassStart, std::memory_order_relaxed);
            snapshotOverrides(*capture, targets,
                              targetCount.load(std::memory_order_acquire));
        }
        for (std::size_t i = 0; i < count; ++i) {
            ProbeSample sample = view.samples[i];
            sample.monotonicFrame = monotonicStart + i;
            if (!playing) sample.timelineFrame = timelineStart;
            capture->samples[static_cast<std::size_t>(captured) + i] = sample;
        }
        if (!capture->captureStarted) {
            const ProbeSample& first = capture->samples[static_cast<std::size_t>(captured)];
            capture->firstTimelineFrame.store(first.timelineFrame, std::memory_order_relaxed);
            capture->firstMonotonicFrame.store(first.monotonicFrame, std::memory_order_relaxed);
            capture->captureStarted = true;
            capture->state.store(LiveTapCaptureState::capturing, std::memory_order_release);
        }
        const ProbeSample& last = capture->samples[static_cast<std::size_t>(captured) + count - 1U];
        capture->lastTimelineFrame.store(last.timelineFrame, std::memory_order_relaxed);
        capture->lastMonotonicFrame.store(last.monotonicFrame, std::memory_order_relaxed);
        capture->loopPassEnd.store(passEnd, std::memory_order_relaxed);
        capture->capturedFrames.store(captured + count, std::memory_order_release);
        if (view.frameCount > view.samples.size())
            capture->lostFrames.fetch_add(view.frameCount - view.samples.size(),
                                          std::memory_order_relaxed);
        if (captured + count >= capture->requestedFrames) {
            finish(&graph, *capture, LiveTapCaptureState::complete,
                   LiveTapCaptureEndReason::durationReached);
        } else if (captured + count >= capture->samples.size()) {
            finish(&graph, *capture, LiveTapCaptureState::complete,
                   LiveTapCaptureEndReason::sampleLimit);
        }
    }

private:
    static void snapshotOverrides(
        Capture& capture, const std::array<TargetRecord, kTargetCapacity>& targets,
        std::size_t count) noexcept {
        std::size_t write = 0;
        for (std::size_t i = 0; i < count && write < capture.overrideCapacity; ++i) {
            const TargetRecord& target = targets[i];
            if (!target.registered.load(std::memory_order_acquire) ||
                target.branchId != capture.branchId ||
                target.trackFaderTarget.load(std::memory_order_acquire) ||
                !target.hasManualValue.load(std::memory_order_acquire)) continue;
            capture.overrides[write++] = {
                static_cast<std::uint32_t>(i),
                target.generation.load(std::memory_order_acquire),
                target.manualValue.load(std::memory_order_relaxed)};
        }
        capture.overrideCount.store(write, std::memory_order_release);
    }

    [[nodiscard]] static ProbeBinding* findBinding(Graph& graph,
                                                   std::string_view sourceId) noexcept {
        for (ProbeBinding& binding : graph.probes)
            if (binding.sourceId == sourceId) return &binding;
        return nullptr;
    }

    void finish(Graph* graph, Capture& capture, LiveTapCaptureState state,
                LiveTapCaptureEndReason reason) noexcept {
        if (graph != nullptr && capture.graphRequest == graph->request) {
            if (ProbeBinding* binding = findBinding(*graph, capture.sourceId)) {
                if (capture.subscribedMain)
                    (void)graph->engine->unsubscribe_probe(binding->handle);
                if (capture.subscribedMonitor)
                    (void)graph->monitorEngine->unsubscribe_probe(binding->monitorHandle);
            }
        }
        const std::uint64_t captured = capture.capturedFrames.load(std::memory_order_relaxed);
        if (captured < capture.requestedFrames || reason == LiveTapCaptureEndReason::sampleLimit ||
            state != LiveTapCaptureState::complete)
            capture.truncated.store(true, std::memory_order_relaxed);
        capture.endReason.store(reason, std::memory_order_relaxed);
        capture.state.store(state, std::memory_order_release);
        Capture* expected = &capture;
        (void)active_.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    mutable std::mutex mutex_;
    std::unique_ptr<Capture> capture_;
    std::atomic<Capture*> active_{};
    std::atomic<std::uint64_t> compileFailureRequest_{};
    std::atomic<LiveTapCaptureEndReason> compileFailureReason_{
        LiveTapCaptureEndReason::compileFailed};
    std::uint64_t nextId_{};
};
} // namespace

struct LiveRuntime::Impl {
    LiveRuntime* owner{};
    PipeWireOutput pipewire;
    LiveAudioCapture audioCapture;
    mutable std::mutex auditionMutex;
    std::vector<std::unique_ptr<AuditionMonitor>> auditionOwners;
    std::atomic<AuditionMonitor*> activeAudition{};
    std::atomic<bool> auditionProcessActive{};
    std::atomic<bool> auditionPaused{};
    std::string auditionGroupId;
    std::string auditionProjectId;
    std::atomic<std::uint64_t> auditionReportSequence{};
    std::atomic<bool> auditionReportRequested{};
    std::atomic<bool> auditionReportTransportPlaying{};
    std::atomic<bool> auditionReportAudible{};
    std::atomic<bool> auditionReportMatching{};
    std::atomic<bool> auditionReportRepeating{};
    std::atomic<std::int32_t> auditionReportSelectedMember{-1};
    std::atomic<std::uint32_t> auditionReportSampleRate{};
    std::atomic<std::uint64_t> auditionReportCursor{};
    std::atomic<float> auditionReportAppliedGain{1.0F};
    std::atomic<float> auditionReportMatchGain{1.0F};
    std::atomic<float> auditionReportCandidatePeak{};
    std::atomic<float> auditionReportPeakAfterGain{};
    std::atomic<float> auditionReportAdditionalHeadroomDb{};
    std::atomic<float> auditionReportRemainingHeadroomDb{};
    std::atomic<float> auditionReportFadeProgress{1.0F};

    std::array<TargetRecord, kTargetCapacity> targets{};
    std::atomic<std::size_t> targetCount{};
    std::unordered_map<std::string, std::uint32_t> targetLookup;
    std::array<MeterRecord, kMeterCapacity> meters{};
    std::atomic<std::size_t> meterCount{};
    std::unordered_map<std::string, std::uint32_t> meterLookup;
    std::vector<std::unique_ptr<TapRecord>> tapRecords;
    std::unordered_map<std::string, TapRecord*> tapLookup;
    std::atomic<bool> metronomeEnabled{};
    mutable std::mutex registryMutex;

    BoundedQueue<ParameterEvent, kQueueCapacity> manualQueue;
    BoundedQueue<ParameterEvent, kQueueCapacity> agentQueue;
    BoundedQueue<ParameterEvent, kQueueCapacity> baseParameterQueue;
    MidiRuntime midi;
    std::uint64_t loopPass{};
    std::uint32_t metronomeRemaining{};
    float metronomeAmplitude{};
    std::uint32_t metronomeNoise{0x13579bdfU};
    BoundedQueue<TransportCommand, 64> transportQueue;
    BoundedQueue<Graph*, 8> readyQueue; // worker -> render callback
    RetireQueue<kRetireCapacity> retiredQueue; // render callback -> worker
    std::vector<ParameterEvent> pendingEvents;
    std::vector<ParameterEvent> newPendingEvents;
    std::vector<ParameterEvent> pendingMerge;
    std::size_t pendingEventStart{};
    Graph* activeGraph{};        // render thread only
    Graph* stagedGraph{};        // render thread only
    std::atomic<Graph*> activeGraphForCompile{};
    std::array<CommitBatchState, 32> commitBatches{};

    mutable std::mutex workerMutex;
    mutable std::mutex faultMutex;
    LiveFaultDiagnostics faultDiagnosticSnapshot;
    std::condition_variable workerWake;
    std::jthread worker;
    std::optional<BuildRequest> queuedBuild;
    std::unordered_map<std::uint64_t, std::shared_ptr<const LiveCommittedSnapshot>> requestSnapshots;
    std::vector<std::string> requestedProbeSources;
    std::shared_ptr<const LiveCommittedSnapshot> latestSnapshot;
    std::optional<LoopRegion> desiredLoop;
    std::optional<MusicalLoopIntent> desiredMusicalLoop;
    std::uint64_t nextRequest{};
    std::atomic<std::uint64_t> desiredRequest{};
    std::atomic<std::uint64_t> activeRequest{};
    std::atomic<std::uint64_t> activeBranchId{};
    std::atomic<std::uint64_t> activeProjectHash{};
    std::atomic<std::uint64_t> activeRevisionHash{};
    std::atomic<std::uint64_t> latestProjectHash{};
    std::atomic<std::uint64_t> latestBranchHash{};
    std::atomic<std::uint64_t> latestRevisionHash{};
    std::atomic<std::uint64_t> requestedBranchId{};
    std::atomic<std::uint64_t> activeTopologyHash{};
    std::atomic<std::uint32_t> activeGraphSampleRate{};
    std::atomic<std::uint32_t> activeGraphDelayCompensationFrames{};
    std::atomic<bool> activeGraphRenderingOriginalSources{};
    std::atomic<std::uint64_t> failedRequest{};
    std::atomic<bool> compiling{};
    std::atomic<bool> reprepareDeferredGraph{};
    std::uint64_t deferredRefreshRequest{}; // render-thread only
    std::uint32_t livePdcDrainFrames{}; // render-thread only
    mutable std::mutex statusMutex;
    std::unordered_map<std::uint64_t, GraphRequestInfo> requestNames;
    std::string lastError;
    TapCaptureOwner tapCapture;

    std::atomic<LiveTransportSnapshot::State> transportState{LiveTransportSnapshot::State::stopped};
    std::atomic<std::uint64_t> transportSequence{};
    std::atomic<std::uint64_t> transportGeneration{};
    std::atomic<std::uint64_t> publishedTimeline{};
    std::atomic<std::uint64_t> publishedMonotonic{};
    std::atomic<std::uint64_t> publishedLoopPass{};
    std::atomic<std::uint64_t> transportAnchor{};
    std::atomic<std::uint64_t> publishedLoopStart{};
    std::atomic<std::uint64_t> publishedLoopEnd{};
    std::atomic<std::uint8_t> publishedLoopMode{};
    std::atomic<bool> publishedLoopEnabled{};
    std::atomic<bool> restartRequired{};
    std::atomic<std::uint64_t> restartEpoch{};
    std::atomic<std::uint64_t> transportCommandSequence{};
    std::atomic<std::uint64_t> pendingSeekRequest{};
    std::atomic<std::uint64_t> pendingSeekFrame{};
    std::atomic<std::uint64_t> pendingSeekRestartEpoch{};
    std::atomic<std::uint64_t> playAfterSeekRequest{};
    std::atomic<std::uint64_t> playAfterSeekSequence{};
    std::atomic<bool> playAfterPreparedSeek{};
    std::atomic<std::uint64_t> lastBlockFrames{128};
    std::array<std::atomic<std::uint32_t>, kCallbackHistoryCapacity> callbackFrameHistory{};
    std::atomic<std::uint64_t> callbackHistoryWrites{};
    std::atomic<bool> tailRendering{};
    std::atomic<std::uint64_t> tailFramesLeft{};
    std::uint64_t pendingParameterApplications{};

    std::atomic<std::uint64_t> renderedCallbacks{};
    std::atomic<std::uint64_t> renderedFrames{};
    std::atomic<std::uint64_t> rejectedAgentEvents{};
    std::atomic<std::uint64_t> droppedManualEvents{};
    std::atomic<std::uint64_t> eventSequence{};
    std::atomic<std::uint64_t> graphAdoptions{};
    std::atomic<std::uint64_t> renderFailures{};
    std::atomic<std::uint64_t> parameterEventsApplied{};
    std::atomic<std::uint64_t> lastParameterAppliedMonotonicFrame{};
    std::atomic<std::uint64_t> metronomeClicks{};
    std::atomic<std::uint32_t> liveSampleRate{};
    std::atomic<std::uint32_t> requestedRuntimeSampleRate{};
    std::atomic<std::uint32_t> pendingRuntimeSampleRate{};

    explicit Impl(LiveRuntime* instance) : owner(instance) {
        pendingEvents.reserve(kPendingEventCapacity);
        newPendingEvents.reserve(kPendingEventCapacity);
        pendingMerge.reserve(kPendingEventCapacity);
        faultDiagnosticSnapshot.recent.reserve(kFaultHistoryCapacity);
        worker = std::jthread([this](const std::stop_token& stopToken) { workerLoop(stopToken); });
    }

    ~Impl() {
        audioCapture.interrupt(AudioTakeReason::outputUnavailable);
        pipewire.stop();
        try {
            (void)audioCapture.drain();
        } catch (...) {
        }
        {
            std::lock_guard lock(workerMutex);
            worker.request_stop();
        }
        workerWake.notify_all();
        if (worker.joinable()) worker.join();
        Graph* graph = nullptr;
        while (readyQueue.pop(graph)) {
            collectGraphFaults(*graph);
            delete graph;
        }
        while (retiredQueue.pop(graph)) {
            collectGraphFaults(*graph);
            delete graph;
        }
        if (stagedGraph != nullptr) collectGraphFaults(*stagedGraph);
        if (activeGraph != nullptr) collectGraphFaults(*activeGraph);
        delete stagedGraph;
        delete activeGraph;
    }

    [[nodiscard]] std::uint32_t findTarget(const LiveParameterTarget& target,
                                           bool create, bool visible = true) noexcept {
        if (target.branch.empty() || target.address.deviceId.empty() || target.address.key.empty())
            return std::numeric_limits<std::uint32_t>::max();
        try {
            const std::string key = targetKey(target);
            std::lock_guard lock(registryMutex);
            if (const auto it = targetLookup.find(key); it != targetLookup.end()) {
                if (visible) targets[it->second].visible.store(true, std::memory_order_release);
                return it->second;
            }
            const std::size_t count = targetCount.load(std::memory_order_relaxed);
            if (!create || count >= kTargetCapacity) return std::numeric_limits<std::uint32_t>::max();
            const std::uint32_t index = static_cast<std::uint32_t>(count);
            TargetRecord& record = targets[index];
            record.key = key;
            record.target = target;
            record.branchId = branchHash(target.branch);
            record.visible.store(visible, std::memory_order_relaxed);
            targetLookup.emplace(record.key, index);
            targetCount.store(count + 1, std::memory_order_release);
            return index;
        } catch (...) {
            return std::numeric_limits<std::uint32_t>::max();
        }
    }

    [[nodiscard]] SourceValueRecord* findSourceValue(std::uint32_t targetSlot,
                                                     std::string_view sourceId,
                                                     std::string_view sourcePort) noexcept {
        if (targetSlot >= targetCount.load(std::memory_order_acquire)) return nullptr;
        try {
            std::lock_guard lock(registryMutex);
            TargetRecord& target = targets[targetSlot];
            for (const auto& source : target.sources)
                if (source->sourceDeviceId == sourceId && source->sourcePort == sourcePort)
                    return source.get();
            if (target.sources.size() >= kMaxSourcesPerParameter) return nullptr;
            auto source = std::make_unique<SourceValueRecord>();
            source->sourceDeviceId = sourceId;
            source->sourcePort = sourcePort;
            SourceValueRecord* raw = source.get();
            target.sources.push_back(std::move(source));
            return raw;
        } catch (...) {
            return nullptr;
        }
    }


    [[nodiscard]] std::uint32_t findMeter(std::string_view trackId, bool create) noexcept {
        try {
            std::string key(trackId);
            std::lock_guard lock(registryMutex);
            if (const auto it = meterLookup.find(key); it != meterLookup.end()) return it->second;
            const std::size_t count = meterCount.load(std::memory_order_relaxed);
            if (!create || count >= kMeterCapacity) return std::numeric_limits<std::uint32_t>::max();
            const std::uint32_t index = static_cast<std::uint32_t>(count);
            meters[index].trackId = key;
            meterLookup.emplace(std::move(key), index);
            meterCount.store(count + 1, std::memory_order_release);
            return index;
        } catch (...) {
            return std::numeric_limits<std::uint32_t>::max();
        }
    }

    [[nodiscard]] TapRecord* findTapRecord(std::string_view nodeId, std::uint32_t maxFrames,
                                           bool create) noexcept {
        try {
            std::string key(nodeId);
            std::lock_guard lock(registryMutex);
            if (const auto it = tapLookup.find(key); it != tapLookup.end()) return it->second;
            if (!create || tapLookup.size() >= kTapCapacity || maxFrames == 0 || maxFrames > kMaxTapFrames)
                return nullptr;
            auto record = std::make_unique<TapRecord>();
            record->nodeId = key;
            record->capacity = maxFrames;
            record->left = std::make_unique<std::atomic<float>[]>(maxFrames);
            record->right = std::make_unique<std::atomic<float>[]>(maxFrames);
            for (std::uint32_t i = 0; i < maxFrames; ++i) {
                record->left[i].store(0.0F, std::memory_order_relaxed);
                record->right[i].store(0.0F, std::memory_order_relaxed);
            }
            TapRecord* raw = record.get();
            tapRecords.push_back(std::move(record));
            tapLookup.emplace(std::move(key), raw);
            return raw;
        } catch (...) {
            return nullptr;
        }
    }

    [[nodiscard]] LiveTransportSnapshot transportSnapshot() const noexcept {
        LiveTransportSnapshot result;
        result.state = transportState.load(std::memory_order_acquire);
        for (;;) {
            const std::uint64_t before = transportSequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            result.timelineFrame = publishedTimeline.load(std::memory_order_relaxed);
            result.monotonicFrame = publishedMonotonic.load(std::memory_order_relaxed);
            result.loopPass = publishedLoopPass.load(std::memory_order_relaxed);
            result.sampleRate = activeGraphSampleRate.load(std::memory_order_relaxed);
            if (publishedLoopEnabled.load(std::memory_order_relaxed)) {
                result.loop = LoopRegion{
                    publishedLoopStart.load(std::memory_order_relaxed),
                    publishedLoopEnd.load(std::memory_order_relaxed),
                    static_cast<LoopMode>(publishedLoopMode.load(std::memory_order_relaxed))};
            } else {
                result.loop.reset();
            }
            result.transportGeneration = transportGeneration.load(std::memory_order_relaxed);
            result.seekPending = pendingSeekRequest.load(std::memory_order_relaxed) != 0;
            result.graphPending = compiling.load(std::memory_order_relaxed) ||
                desiredRequest.load(std::memory_order_relaxed) !=
                    activeRequest.load(std::memory_order_relaxed);
            const std::uint64_t after = transportSequence.load(std::memory_order_acquire);
            if (before == after) break;
        }
        return result;
    }

    [[nodiscard]] bool queueBuildLocked(
        std::optional<std::uint64_t> seekFrame,
        std::optional<LiveTransportSnapshot::State> afterState,
        bool forceCompile = false) {
        if (!latestSnapshot) return false;
        bool inheritedSeek = false;
        if (!seekFrame) {
            const std::uint64_t pendingSeek = pendingSeekRequest.load(std::memory_order_acquire);
            if (pendingSeek != 0) {
                seekFrame = pendingSeekFrame.load(std::memory_order_acquire);
                forceCompile = true;
                inheritedSeek = true;
            }
        }
        const std::uint64_t id = ++nextRequest;
        const std::uint64_t requestTransportSequence =
            transportCommandSequence.load(std::memory_order_acquire);
        const std::uint64_t requestRestartEpoch = restartEpoch.load(std::memory_order_acquire);
        BuildRequest request{id, latestSnapshot, desiredLoop, desiredMusicalLoop, seekFrame,
                             afterState, forceCompile, requestTransportSequence,
                             requestRestartEpoch, requestedProbeSources};
        queuedBuild = std::move(request);
        if (seekFrame) {
            transportGeneration.fetch_add(1, std::memory_order_relaxed);
            pendingSeekRestartEpoch.store(requestRestartEpoch, std::memory_order_release);
            pendingSeekFrame.store(*seekFrame, std::memory_order_release);
            pendingSeekRequest.store(id, std::memory_order_release);
            if (playAfterPreparedSeek.load(std::memory_order_acquire))
                playAfterSeekRequest.store(id, std::memory_order_release);
        } else {
            pendingSeekRequest.store(0, std::memory_order_release);
            pendingSeekFrame.store(0, std::memory_order_relaxed);
            pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
            if (!inheritedSeek) playAfterPreparedSeek.store(false, std::memory_order_release);
        }
        requestSnapshots[id] = latestSnapshot;
        while (requestSnapshots.size() > 32) {
            auto oldest = requestSnapshots.begin();
            if (oldest->first == activeRequest.load(std::memory_order_acquire) || oldest->first == id) {
                ++oldest;
                if (oldest == requestSnapshots.end()) break;
            }
            requestSnapshots.erase(oldest);
        }
        desiredRequest.store(id, std::memory_order_release);
        requestedBranchId.store(branchHash(latestSnapshot->branch), std::memory_order_release);
        failedRequest.store(0, std::memory_order_release);
        compiling.store(true, std::memory_order_release);
        {
            std::lock_guard statusLock(statusMutex);
            GraphRequestInfo info;
            info.projectId = latestSnapshot->project->id;
            info.branch = latestSnapshot->branch;
            info.revision = latestSnapshot->revision;
            info.loop = desiredLoop;
            if (const auto active = requestNames.find(
                    activeRequest.load(std::memory_order_acquire)); active != requestNames.end())
                info.probes = active->second.probes;
            requestNames[id] = std::move(info);
            lastError.clear();
            while (requestNames.size() > 16) {
                auto oldest = requestNames.begin();
                if (oldest->first == activeRequest.load(std::memory_order_acquire) || oldest->first == id) {
                    ++oldest;
                    if (oldest == requestNames.end()) break;
                }
                requestNames.erase(oldest);
            }
        }
        workerWake.notify_one();
        return true;
    }

    [[nodiscard]] bool queueBuild(std::optional<std::uint64_t> seekFrame = std::nullopt,
                                 std::optional<LiveTransportSnapshot::State> afterState = std::nullopt) {
        std::lock_guard lock(workerMutex);
        return queueBuildLocked(seekFrame, afterState);
    }

    [[nodiscard]] bool publish(LiveCommittedSnapshot snapshot) {
        if (!snapshot.project || snapshot.branch.empty() || snapshot.revision.empty()) return false;
        const std::uint32_t outputRate = liveSampleRate.load(std::memory_order_acquire);
        snapshot.compileOptions.engine.sampleRate =
            outputRate != 0 ? static_cast<double>(outputRate)
                            : static_cast<double>(snapshot.project->sampleRate);
        snapshot.compileOptions.engine.performanceEventCapacity = std::max(
            snapshot.compileOptions.engine.performanceEventCapacity,
            static_cast<std::uint32_t>(kMidiCriticalCapacity));
        auto stored = std::make_shared<const LiveCommittedSnapshot>(std::move(snapshot));
        bool projectChanged = false;
        bool sampleRateChanged = false;
        bool logicalRevisionChanged = false;
        bool queued = false;
        tapCapture.withLifecycleLock([&] {
            std::lock_guard lock(workerMutex);
            projectChanged = latestSnapshot != nullptr &&
                latestSnapshot->project->id != stored->project->id;
            sampleRateChanged = latestSnapshot != nullptr &&
                latestSnapshot->compileOptions.engine.sampleRate !=
                    stored->compileOptions.engine.sampleRate;
            logicalRevisionChanged = latestSnapshot != nullptr &&
                (latestSnapshot->branch != stored->branch ||
                 latestSnapshot->revision != stored->revision);
            if (projectChanged || sampleRateChanged || logicalRevisionChanged)
                tapCapture.revisionChangedLocked(projectChanged);
            latestSnapshot = std::move(stored);
            latestProjectHash.store(hashText(latestSnapshot->project->id), std::memory_order_release);
            latestBranchHash.store(branchHash(latestSnapshot->branch), std::memory_order_release);
            latestRevisionHash.store(hashText(latestSnapshot->revision), std::memory_order_release);
            queued = queueBuildLocked(std::nullopt, std::nullopt);
        });
        if (projectChanged || sampleRateChanged) stopAuditionForProjectChange();
        return queued;
    }
    [[nodiscard]] bool startAudition(LiveAuditionGroup group, std::uint64_t startFrame,
                                     std::size_t member, bool repeat,
                                     std::uint32_t crossfadeMs) {
        if (group.groupId.empty() || !group.audio || group.audio->member_count() == 0 ||
            group.audio->member_count() > 3 || member >= group.audio->member_count()) return false;
        const std::uint32_t sampleRate = activeGraphSampleRate.load(std::memory_order_acquire);
        if (sampleRate == 0 || group.audio->sample_rate() != sampleRate) return false;
        std::unique_lock workerLock(workerMutex);
        if (!latestSnapshot ||
            activeRequest.load(std::memory_order_acquire) !=
                desiredRequest.load(std::memory_order_acquire)) return false;
        const std::string projectId = latestSnapshot->project->id;
        std::lock_guard auditionLock(auditionMutex);
        AuditionMonitor* current = activeAudition.load(std::memory_order_acquire);
        if (current != nullptr && current->sample_rate() != sampleRate &&
            auditionProcessActive.load(std::memory_order_acquire)) {
            (void)current->stop();
            return false;
        }
        AuditionMonitor* monitor = current != nullptr && current->sample_rate() == sampleRate
            ? current : getOrCreateAuditionMonitorLocked(sampleRate);
        if (monitor == nullptr) return false;
        (void)monitor->reclaim_retired();
        if (!monitor->start(group.audio, startFrame, member, repeat, crossfadeMs)) return false;
        activeAudition.store(monitor, std::memory_order_release);
        auditionGroupId = std::move(group.groupId);
        auditionProjectId = projectId;
        auditionPaused.store(false, std::memory_order_release);
        auditionProcessActive.store(true, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool selectAuditionMember(std::size_t member) noexcept {
        if (member > 2) return false;
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        const bool accepted = monitor->select_member(member);
        if (accepted) auditionProcessActive.store(true, std::memory_order_release);
        return accepted;
    }

    [[nodiscard]] bool selectNextAuditionMember() noexcept {
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        const bool accepted = monitor->select_next();
        if (accepted) auditionProcessActive.store(true, std::memory_order_release);
        return accepted;
    }

    [[nodiscard]] bool setAuditionMatching(bool enabled) noexcept {
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        const bool accepted = monitor->set_matching(enabled);
        if (accepted) auditionProcessActive.store(true, std::memory_order_release);
        return accepted;
    }

    [[nodiscard]] bool setAuditionRepeat(bool enabled) noexcept {
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        const bool accepted = monitor->set_repeat(enabled);
        if (accepted) auditionProcessActive.store(true, std::memory_order_release);
        return accepted;
    }

    [[nodiscard]] bool setAuditionPaused(bool paused) noexcept {
        if (activeAudition.load(std::memory_order_acquire) == nullptr) return false;
        auditionPaused.store(paused, std::memory_order_release);
        auditionProcessActive.store(true, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool stopAudition() noexcept {
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        const bool accepted = monitor->stop();
        if (accepted) {
            auditionPaused.store(false, std::memory_order_release);
            auditionProcessActive.store(true, std::memory_order_release);
        }
        return accepted;
    }

    void stopAuditionForProjectChange() noexcept {
        std::lock_guard lock(auditionMutex);
        if (AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire))
            (void)monitor->stop();
        auditionPaused.store(false, std::memory_order_release);
        auditionGroupId.clear();
        auditionProjectId.clear();
        if (activeAudition.load(std::memory_order_acquire) != nullptr)
            auditionProcessActive.store(true, std::memory_order_release);
    }
    [[nodiscard]] LiveAuditionStatus auditionStatus() const {
        std::lock_guard lock(auditionMutex);
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor != nullptr) (void)monitor->reclaim_retired();
        LiveAuditionStatus status;
        status.groupId = auditionGroupId;
        for (;;) {
            const std::uint64_t before = auditionReportSequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            status.report = readAuditionReport();
            const std::uint64_t after = auditionReportSequence.load(std::memory_order_acquire);
            if (before == after) {
                status.reportSequence = after / 2U;
                break;
            }
        }
        if (monitor != nullptr) (void)monitor->reclaim_retired();
        return status;
    }


    [[nodiscard]] bool scheduleSeek(std::uint64_t frame,
                                    std::optional<LiveTransportSnapshot::State> afterState) {
        std::lock_guard lock(workerMutex);
        return queueBuildLocked(frame, afterState, true);
    }
    [[nodiscard]] bool tryParameterOnly(const BuildRequest& request) noexcept {
        if (request.forceCompile || request.seekFrame || request.stateAfterAdoption) return false;
        try {
            const std::uint64_t previousRequest = activeRequest.load(std::memory_order_acquire);
            if (previousRequest == 0) return false;
            std::shared_ptr<const LiveCommittedSnapshot> previous;
            {
                std::lock_guard lock(workerMutex);
                const auto it = requestSnapshots.find(previousRequest);
                if (it == requestSnapshots.end()) return false;
                previous = it->second;
            }
            std::vector<ParameterValueChange> changes;
            std::uint64_t contextHash{};
            if (!parameterOnlyDiff(*previous, *request.source, changes, contextHash))
                return false;
            const std::uint64_t activeContextHash =
                contextHash ^ (activeGraphRenderingOriginalSources.load(
                    std::memory_order_acquire)
                    ? hashText("live.renderOriginalSources") : 0U);
            const std::uint64_t expectedTopologyHash =
                activeTopologyHash.load(std::memory_order_acquire);
            if (activeContextHash != expectedTopologyHash) return false;
            if (activeRequest.load(std::memory_order_acquire) != previousRequest) return false;
            if (request.id != desiredRequest.load(std::memory_order_acquire)) return true;
            if (changes.empty()) {
                std::uint64_t expected = previousRequest;
                if (!activeRequest.compare_exchange_strong(expected, request.id,
                        std::memory_order_acq_rel, std::memory_order_acquire)) return false;
                const std::uint64_t branchId = branchHash(request.source->branch);
                activeBranchId.store(branchId, std::memory_order_release);
                activeProjectHash.store(hashText(request.source->project->id),
                                        std::memory_order_release);
                activeRevisionHash.store(hashText(request.source->revision),
                                         std::memory_order_release);
                compiling.store(false, std::memory_order_release);
                return true;
            }
            if (changes.size() > kQueueCapacity || changes.size() > std::numeric_limits<std::uint32_t>::max())
                return false;
            const std::uint32_t batchCount = static_cast<std::uint32_t>(changes.size());
            std::vector<ParameterEvent> events;
            events.reserve(changes.size());
            for (const ParameterValueChange& change : changes) {
                LiveParameterTarget target{request.source->branch, change.address};
                const std::uint32_t slot = findTarget(target, true, !change.trackFader);
                if (slot == std::numeric_limits<std::uint32_t>::max()) return false;
                const TargetRecord& targetRecord = targets[slot];
                if (targetRecord.gestureActive.load(std::memory_order_acquire) &&
                    (!targetRecord.hasManualValue.load(std::memory_order_acquire) ||
                     targetRecord.manualValue.load(std::memory_order_relaxed) != change.value))
                    return false;
                ParameterEvent event;
                event.target = slot;
                event.generation = targets[slot].generation.load(std::memory_order_acquire);
                event.frame = liveFrameNow;
                event.value = change.value;
                event.order = eventSequence.fetch_add(1, std::memory_order_relaxed);
                event.baseUpdate = true;
                event.request = request.id;
                event.topologyHash = expectedTopologyHash;
                event.batchCount = batchCount;
                event.projectHash = hashText(request.source->project->id);
                event.logicalBranchHash = branchHash(request.source->branch);
                event.revisionHash = hashText(request.source->revision);
                event.trackFader = change.trackFader;
                events.push_back(event);
            }
            if (baseParameterQueue.available() < events.size()) return false;
            if (request.id != desiredRequest.load(std::memory_order_acquire) ||
                expectedTopologyHash != activeTopologyHash.load(std::memory_order_acquire) ||
                activeContextHash != activeTopologyHash.load(std::memory_order_acquire))
                return true;
            for (const ParameterEvent& event : events) {
                if (!baseParameterQueue.push(event)) {
                    reportCompileFailure(request.id, "live parameter update queue is full");
                    return true;
                }
            }
            compiling.store(false, std::memory_order_release);
            return true;
        } catch (...) {
            return false;
        }
    }
    void retainEngineFault(Graph& graph, Engine& engine, bool monitor,
                           const EngineFault& fault) noexcept {
        const std::string_view stableId = engine.device_id(fault.device);
        std::string deviceId;
        bool deviceIdCopied = true;
        try {
            deviceId.assign(stableId);
        } catch (...) {
            deviceIdCopied = false;
        }
        try {
            std::lock_guard lock(faultMutex);
            const std::uint64_t sequence = ++faultDiagnosticSnapshot.total;
            if (!deviceIdCopied) {
                ++faultDiagnosticSnapshot.diagnosticDrops;
                return;
            }
            if (faultDiagnosticSnapshot.recent.size() == kFaultHistoryCapacity) {
                faultDiagnosticSnapshot.recent.erase(
                    faultDiagnosticSnapshot.recent.begin());
                ++faultDiagnosticSnapshot.historyOverflows;
            }
            try {
                faultDiagnosticSnapshot.recent.push_back(LiveFaultRecord{
                    std::move(deviceId), fault.code, monitor, graph.request, sequence});
            } catch (...) {
                ++faultDiagnosticSnapshot.diagnosticDrops;
            }
        } catch (...) {
        }
    }

    void collectEngineFaults(Graph& graph, Engine& engine, bool monitor,
                             std::uint64_t& dropsSeen,
                             std::size_t recordBudget) noexcept {
        const auto collectDrops = [&] {
            const std::uint64_t dropped = engine.dropped_faults();
            if (dropped <= dropsSeen) return;
            const std::uint64_t delta = dropped - dropsSeen;
            dropsSeen = dropped;
            try {
                std::lock_guard lock(faultMutex);
                auto& total = monitor
                    ? faultDiagnosticSnapshot.monitorQueueOverflows
                    : faultDiagnosticSnapshot.mainQueueOverflows;
                total += delta;
            } catch (...) {
            }
        };
        collectDrops();
        EngineFault fault;
        while (recordBudget != 0 && engine.consume_fault(fault)) {
            --recordBudget;
            retainEngineFault(graph, engine, monitor, fault);
        }
        collectDrops();
    }

    void collectGraphFaults(
        Graph& graph,
        std::size_t recordsPerEngine = std::numeric_limits<std::size_t>::max()) noexcept {
        if (graph.engine)
            collectEngineFaults(graph, *graph.engine, false, graph.mainFaultDropsSeen,
                                recordsPerEngine);
        if (graph.monitorEngine)
            collectEngineFaults(graph, *graph.monitorEngine, true,
                                graph.monitorFaultDropsSeen, recordsPerEngine);
    }

    void drainActiveFaults() noexcept {
        // Limit each active Engine independently so a fault storm cannot starve
        // queued graph changes. Retired graphs are drained fully before deletion.
        Graph* graph = activeGraphForCompile.load(std::memory_order_acquire);
        if (graph != nullptr)
            collectGraphFaults(*graph, kActiveFaultDrainBudgetPerEngine);
    }

    [[nodiscard]] LiveFaultDiagnostics faultDiagnostics() const {
        std::lock_guard lock(faultMutex);
        return faultDiagnosticSnapshot;
    }



    void queuePendingRuntimeRateLocked() noexcept {
        const std::uint32_t rate =
            pendingRuntimeSampleRate.exchange(0, std::memory_order_acq_rel);
        if (rate == 0 || !latestSnapshot) return;
        if (latestSnapshot->compileOptions.engine.sampleRate == static_cast<double>(rate))
            return;
        try {
            LiveCommittedSnapshot updated = *latestSnapshot;
            updated.compileOptions.engine.sampleRate = static_cast<double>(rate);
            latestSnapshot =
                std::make_shared<const LiveCommittedSnapshot>(std::move(updated));
            (void)queueBuildLocked(std::nullopt, std::nullopt, true);
        } catch (...) {
            try {
                std::lock_guard statusLock(statusMutex);
                lastError = "could not queue live output sample-rate graph";
            } catch (...) {
            }
        }
    }

    void workerLoop(const std::stop_token& stopToken) noexcept {
        for (;;) {
            BuildRequest request;
            bool haveRequest = false;
            {
                std::unique_lock lock(workerMutex);
                workerWake.wait_for(lock, std::chrono::milliseconds(5), [this, &stopToken] {
                    return stopToken.stop_requested() || queuedBuild.has_value() ||
                        pendingRuntimeSampleRate.load(std::memory_order_acquire) != 0 ||
                        reprepareDeferredGraph.load(std::memory_order_acquire);
                });
                if (stopToken.stop_requested()) break;
                queuePendingRuntimeRateLocked();
                const bool refreshRequested =
                    reprepareDeferredGraph.exchange(false, std::memory_order_acq_rel);
                if (refreshRequested && !queuedBuild)
                    (void)queueBuildLocked(std::nullopt, std::nullopt, true);
                if (queuedBuild) {
                    request = std::move(*queuedBuild);
                    queuedBuild.reset();
                    haveRequest = true;
                }
            }
            drainActiveFaults();
            drainRetired();
            if (stopToken.stop_requested()) break;
            if (!haveRequest) continue;
            const std::uint64_t requestId = request.id;
            if (requestId != desiredRequest.load(std::memory_order_acquire)) continue;
            try {
                if (!request.forceCompile && tryParameterOnly(request)) continue;
                compileRequest(std::move(request), stopToken);
            } catch (...) {
                reportCompileFailure(requestId, "live graph worker allocation/processing failure");
            }
        }
        drainActiveFaults();
        drainRetired();
    }

    void drainRetired() noexcept {
        Graph* graph = nullptr;
        while (retiredQueue.pop(graph)) {
            collectGraphFaults(*graph);
            delete graph;
        }
    }
    [[nodiscard]] static bool hasWetDelayOrReverb(const Device& device) noexcept {
        if (device.kind != "delay" && device.kind != "reverb") return false;
        const auto wet = device.parameters.find("wet");
        return wet == device.parameters.end() || wet->second > 0.0;
    }

    void buildLiveWetTrackSlots(Graph& graph) {
        const Project& project = *graph.source->project;
        graph.liveWetTrackSlots.fill(false);
        graph.liveWetTailMonitors.clear();
        std::unordered_map<std::string_view, std::size_t> trackIndices;
        std::unordered_map<std::string_view, const Device*> devices;
        trackIndices.reserve(project.tracks.size());
        devices.reserve(project.devices.size());
        std::size_t masterTrack = std::numeric_limits<std::size_t>::max();
        for (std::size_t i = 0; i < project.tracks.size(); ++i) {
            trackIndices.emplace(project.tracks[i].id, i);
            if (project.tracks[i].kind == TrackKind::master) masterTrack = i;
        }
        for (const Device& device : project.devices) devices.emplace(device.id, &device);

        double minimumTempo = 120.0;
        if (!project.tempoMap.empty()) {
            minimumTempo = std::numeric_limits<double>::infinity();
            for (const TempoPoint& point : project.tempoMap)
                if (std::isfinite(point.bpm) && point.bpm > 0.0)
                    minimumTempo = std::min(minimumTempo, point.bpm);
            if (!std::isfinite(minimumTempo)) minimumTempo = 120.0;
        }
        const std::uint64_t sampleRate =
            std::max<std::uint32_t>(graph.engine->sample_rate(), 1U);
        const auto addSaturated = [](std::uint64_t lhs, std::uint64_t rhs) noexcept {
            return lhs > std::numeric_limits<std::uint64_t>::max() - rhs
                ? std::numeric_limits<std::uint64_t>::max() : lhs + rhs;
        };
        const auto value = [](const Device& device, std::string_view key, double fallback) {
            const auto found = device.parameters.find(std::string(key));
            return found == device.parameters.end() || !std::isfinite(found->second)
                ? fallback : found->second;
        };
        const auto timing = [&](const Device& device) {
            double periodMs = 50.0;
            double feedback = 0.70;
            if (device.kind == "delay") {
                periodMs = value(device, "sync", 0.0) >= 0.5
                    ? 60'000.0 * value(device, "division_beats", 1.0) / minimumTempo
                    : value(device, "time_ms", 500.0);
                periodMs = std::clamp(periodMs, 1.0, 8'000.0);
                feedback = std::clamp(value(device, "feedback", 0.35), 0.0, 0.95);
            } else {
                const double room = std::clamp(value(device, "room_size", 0.72), 0.0, 1.0);
                feedback = std::clamp(0.70 + 0.27 * room, 0.0, 0.97);
            }
            const std::uint64_t period = std::max<std::uint64_t>(
                1U, static_cast<std::uint64_t>(std::ceil(sampleRate * periodMs / 1000.0)));
            const double repeats = feedback > 0.0
                ? std::ceil(std::log(1.0e-7) / std::log(feedback)) : 1.0;
            const std::uint64_t count =
                std::max<std::uint64_t>(1U, static_cast<std::uint64_t>(repeats));
            const std::uint64_t tail = count >
                    std::numeric_limits<std::uint64_t>::max() / period
                ? std::numeric_limits<std::uint64_t>::max() : period * count;
            return std::pair{period, tail};
        };

        using RouteStep = std::pair<std::size_t, std::uint64_t>;
        std::vector<std::uint64_t> longestPath(project.tracks.size());
        std::vector<bool> reached(project.tracks.size());
        std::vector<RouteStep> pending;
        pending.reserve(project.tracks.size());
        for (std::size_t sourceIndex = 0; sourceIndex < project.tracks.size(); ++sourceIndex) {
            const std::uint32_t sourceSlot =
                midi.findTrackSlot(project.tracks[sourceIndex].id, false);
            if (sourceSlot >= graph.liveWetTrackSlots.size()) continue;
            std::fill(reached.begin(), reached.end(), false);
            pending.clear();
            WetTailMonitor monitor;
            monitor.trackSlot = sourceSlot;
            pending.emplace_back(sourceIndex, 0);
            reached[sourceIndex] = true;
            longestPath[sourceIndex] = 0;
            while (!pending.empty()) {
                const auto [index, incomingTail] = pending.back();
                pending.pop_back();
                if (incomingTail != longestPath[index]) continue;
                std::uint64_t pathTail = incomingTail;
                const Track& track = project.tracks[index];
                for (const std::string& deviceId : track.deviceIds) {
                    const auto found = devices.find(deviceId);
                    if (found == devices.end()) continue;
                    const Device& device = *found->second;
                    if (hasWetDelayOrReverb(device)) {
                        graph.liveWetTrackSlots[sourceSlot] = true;
                        const auto [period, tail] = timing(device);
                        monitor.quietFramesRequired =
                            std::max(monitor.quietFramesRequired, period);
                        pathTail = addSaturated(pathTail, tail);
                        monitor.maximumTailFrames =
                            std::max(monitor.maximumTailFrames, pathTail);
                        WetTailTap tap;
                        tap.inputTap = graph.engine->find_tap(device.id + "/dry");
                        tap.effectTap = graph.engine->find_tap(device.id);
                        tap.wetParameter = graph.engine->find_parameter(device.id, "wet");
                        tap.timeParameter = graph.engine->find_parameter(device.id, "time_ms");
                        tap.feedbackParameter = graph.engine->find_parameter(device.id, "feedback");
                        tap.syncParameter = graph.engine->find_parameter(device.id, "sync");
                        tap.divisionParameter =
                            graph.engine->find_parameter(device.id, "division_beats");
                        tap.roomSizeParameter = graph.engine->find_parameter(device.id, "room_size");
                        tap.monitorInputTap =
                            graph.monitorEngine->find_tap(device.id + "/dry");
                        tap.monitorEffectTap = graph.monitorEngine->find_tap(device.id);
                        tap.monitorWetParameter =
                            graph.monitorEngine->find_parameter(device.id, "wet");
                        tap.monitorTimeParameter =
                            graph.monitorEngine->find_parameter(device.id, "time_ms");
                        tap.monitorFeedbackParameter =
                            graph.monitorEngine->find_parameter(device.id, "feedback");
                        tap.monitorSyncParameter =
                            graph.monitorEngine->find_parameter(device.id, "sync");
                        tap.monitorDivisionParameter =
                            graph.monitorEngine->find_parameter(device.id, "division_beats");
                        tap.monitorRoomSizeParameter =
                            graph.monitorEngine->find_parameter(device.id, "room_size");
                        tap.minimumTempoBpm = minimumTempo;
                        tap.periodFrames = period;
                        tap.tailFrames = tail;
                        tap.delay = device.kind == "delay";
                        if (tap.inputTap && tap.effectTap && tap.wetParameter &&
                            tap.monitorInputTap && tap.monitorEffectTap &&
                            tap.monitorWetParameter) {
                            monitor.taps.push_back(tap);
                        } else {
                            monitor.tapsComplete = false;
                        }
                    }
                    for (const SamplePad& pad : device.pads) {
                        if (pad.outputTrackId.empty()) continue;
                        const auto target = trackIndices.find(pad.outputTrackId);
                        if (target != trackIndices.end() &&
                            (!reached[target->second] || pathTail > longestPath[target->second])) {
                            reached[target->second] = true;
                            longestPath[target->second] = pathTail;
                            pending.emplace_back(target->second, pathTail);
                        }
                    }
                }
                const auto pushRoute = [&](std::string_view targetId) {
                    const auto target = trackIndices.find(targetId);
                    if (target == trackIndices.end()) return;
                    const std::size_t next = target->second;
                    if (!reached[next] || pathTail > longestPath[next]) {
                        reached[next] = true;
                        longestPath[next] = pathTail;
                        pending.emplace_back(next, pathTail);
                    }
                };
                if (track.kind != TrackKind::master) {
                    if (track.outputId.empty()) {
                        if (masterTrack != std::numeric_limits<std::size_t>::max())
                            pushRoute(project.tracks[masterTrack].id);
                    } else {
                        pushRoute(track.outputId);
                    }
                }
                for (const Send& send : track.sends)
                    if (!send.sidechain) pushRoute(send.targetTrackId);
            }
            if (graph.liveWetTrackSlots[sourceSlot]) {
                monitor.quietFramesRequired =
                    std::max<std::uint64_t>(monitor.quietFramesRequired, 1U);
                monitor.maximumTailFrames =
                    std::max(monitor.maximumTailFrames, monitor.quietFramesRequired);
                graph.liveWetTailMonitors.push_back(std::move(monitor));
            }
        }
    }
    // Engine max_frames is a work limit, not the live callback cycle.
    [[nodiscard]] std::uint64_t callbackBoundaryQuantum() const noexcept {
        const std::uint64_t fallback =
            std::max<std::uint64_t>(1U, lastBlockFrames.load(std::memory_order_relaxed));
        std::array<std::uint32_t, kCallbackHistoryCapacity> history{};
        std::size_t count = 0;
        bool stable = false;
        for (unsigned int attempt = 0; attempt < 2; ++attempt) {
            const std::uint64_t writes = callbackHistoryWrites.load(std::memory_order_acquire);
            count = static_cast<std::size_t>(
                std::min<std::uint64_t>(writes, kCallbackHistoryCapacity));
            if (count == 0) return fallback;
            const std::uint64_t first = writes - count;
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t index = static_cast<std::size_t>(
                    (first + i) % kCallbackHistoryCapacity);
                history[i] = callbackFrameHistory[index].load(std::memory_order_relaxed);
            }
            if (callbackHistoryWrites.load(std::memory_order_acquire) == writes) {
                stable = true;
                break;
            }
        }
        if (stable) {
            for (std::size_t period = 1; period * 2U <= count; ++period) {
                bool repeats = true;
                for (std::size_t i = period; i < count; ++i) {
                    if (history[i] != history[i - period]) {
                        repeats = false;
                        break;
                    }
                }
                if (!repeats) continue;
                std::uint64_t cycleFrames = 0;
                for (std::size_t i = count - period; i < count; ++i)
                    cycleFrames += history[i];
                if (cycleFrames != 0) return cycleFrames;
            }
        }
        const auto gcd = [](std::uint32_t lhs, std::uint32_t rhs) noexcept {
            while (rhs != 0) {
                const std::uint32_t remainder = lhs % rhs;
                lhs = rhs;
                rhs = remainder;
            }
            return lhs;
        };
        std::uint32_t quantum = history[0];
        for (std::size_t i = 1; i < count; ++i)
            quantum = gcd(quantum, history[i]);
        return quantum == 0 ? fallback : quantum;
    }


    void compileRequest(BuildRequest request, const std::stop_token& stopToken) {
        auto graph = std::make_unique<Graph>();
        graph->source = request.source;
        graph->branch = request.source->branch;
        graph->revision = request.source->revision;
        graph->branchId = branchHash(graph->branch);
        graph->projectHash = hashText(request.source->project->id);
        graph->revisionHash = hashText(graph->revision);
        graph->topologyHash = audioContextHash(*request.source);
        graph->request = request.id;
        graph->transportSequenceAtBuild = request.transportSequenceAtBuild;
        graph->restartEpochAtBuild = request.restartEpochAtBuild;
        graph->explicitSeek = request.seekFrame.has_value();
        const LiveCompileOptions& config = request.source->compileOptions;
        std::uint32_t buildRate = 0;
        if (std::isfinite(config.engine.sampleRate) &&
            config.engine.sampleRate >= 1.0 &&
            config.engine.sampleRate <=
                static_cast<double>(std::numeric_limits<std::uint32_t>::max()) &&
            std::floor(config.engine.sampleRate) == config.engine.sampleRate)
            buildRate = static_cast<std::uint32_t>(config.engine.sampleRate);
        std::optional<std::uint64_t> loopExclusiveEnd;
        if (request.loop) loopExclusiveEnd = request.loop->endFrame;
        if (request.musicalLoop && buildRate != 0) {
            try {
                const TimelineClock requestedClock(*request.source->project, buildRate);
                loopExclusiveEnd = requestedClock.frame_at(request.musicalLoop->end);
            } catch (...) {
                reportCompileFailure(request.id, "could not project the musical loop for frozen-source policy");
                return;
            }
        }
        const bool hasLiveLoop = request.loop.has_value() || request.musicalLoop.has_value();
        graph->renderingOriginalSources = buildRate != 0 &&
            requiresOriginalFreezeSources(*request.source->project, buildRate,
                config.engine.seed, loopExclusiveEnd, hasLiveLoop);
        if (graph->renderingOriginalSources)
            graph->topologyHash ^= hashText("live.renderOriginalSources");
        std::vector<std::string_view> soloViews;
        std::vector<std::string_view> mutedViews;
        std::vector<std::string> assetIds;
        std::vector<AudioAssetView> assetViews;
        std::vector<std::string_view> probeViews;
        std::string error;
        try {
            soloViews.reserve(config.soloTrackIds.size());
            mutedViews.reserve(config.mutedTrackIds.size());
            assetIds.reserve(config.assets.size());
            assetViews.reserve(config.assets.size());
            probeViews.reserve(request.probeSources.size());
            for (const std::string& id : config.soloTrackIds) soloViews.emplace_back(id);
            for (const std::string& id : config.mutedTrackIds) mutedViews.emplace_back(id);
            for (const std::string& id : request.probeSources) probeViews.emplace_back(id);
            for (const AudioAssetView& asset : config.assets) assetIds.emplace_back(asset.assetId);
            for (std::size_t i = 0; i < config.assets.size(); ++i) {
                const AudioAssetView& asset = config.assets[i];
                assetViews.push_back({assetIds[i], asset.samples, asset.frames, asset.sampleRate});
            }
            EngineCompileOptions options;
            options.soloTrackIds = soloViews;
            options.mutedTrackIds = mutedViews;
            options.includeReferenceTracks = config.includeReferenceTracks;
            options.assets = assetViews;
            options.probeSources = probeViews;
            options.externalDevicePolicy = config.externalDevicePolicy;
            options.renderOriginalSources = graph->renderingOriginalSources;
            EngineCompileOptions monitorOptions = options;
            monitorOptions.monitorOnly = true;
            monitorOptions.renderOriginalSources = graph->renderingOriginalSources;
            graph->engine = Engine::compile(*request.source->project, config.engine, options, &error);
            std::string monitorError;
            graph->monitorEngine = Engine::compile(
                *request.source->project, config.engine, monitorOptions, &monitorError);
            if (!graph->monitorEngine)
                error = monitorError.empty() ? "paused monitor engine compilation failed" :
                                                std::move(monitorError);
        } catch (const std::exception& exception) {
            error = exception.what();
        } catch (...) {
            error = "unknown live graph compilation failure";
        }
        if (!graph->engine || !graph->monitorEngine) {
            reportCompileFailure(request.id, error.empty() ? "live graph compilation failed" : std::move(error));
            return;
        }
        graph->delayCompensationFrames = graph->engine->latency_frames();
        graph->monitorDelayCompensationFrames = graph->monitorEngine->latency_frames();
        try {
            graph->performanceStateMetadata = graph->engine->performance_state_metadata();
            graph->monitorPerformanceStateMetadata =
                graph->monitorEngine->performance_state_metadata();
        } catch (...) {
            reportCompileFailure(request.id, "live performance metadata allocation failed");
            return;
        }
        // activeRequest is a logical head and may advance without replacing the physical Graph.
        // The worker retains any retired source until this compile pass returns; adoption
        // revalidates transferSourceRequest against the actual activeGraph->request.
        Graph* transferSource = activeGraphForCompile.load(std::memory_order_acquire);
        graph->supportsLiveStateTransfer = graph->delayCompensationFrames == 0 &&
            graph->monitorDelayCompensationFrames == 0 && !graph->renderingOriginalSources &&
            std::none_of(graph->source->project->tracks.begin(), graph->source->project->tracks.end(),
                         [](const Track& track) { return track.preFaderFreeze.has_value(); });
        if (transferSource != nullptr && !request.seekFrame &&
            transferSource->source->project->id == graph->source->project->id &&
            transferSource->branch == graph->branch &&
            transferSource->engine->sample_rate() == graph->engine->sample_rate() &&
            transferSource->supportsLiveStateTransfer && graph->supportsLiveStateTransfer) {
            const bool mainPrepared =
                graph->engine->prepare_live_performance_state_transfer_from(
                    transferSource->performanceStateMetadata);
            const bool monitorPrepared =
                graph->monitorEngine->prepare_live_performance_state_transfer_from(
                    transferSource->monitorPerformanceStateMetadata);
            graph->transferPrepared = mainPrepared && monitorPrepared;
            if (graph->transferPrepared)
                graph->transferSourceRequest = transferSource->request;
        }
        const std::uint32_t maxFrames = graph->engine->max_frames();
        graph->scratchLeft.resize(maxFrames);
        graph->scratchRight.resize(maxFrames);
        graph->auditionMix.resize(maxFrames);
        graph->metronomeTicks.resize(maxFrames);
        try {
            graph->clock = std::make_unique<TimelineClock>(
                *graph->source->project, graph->engine->sample_rate());
            graph->loop = request.loop;
            if (request.musicalLoop) {
                const std::uint64_t loopStart = graph->clock->frame_at(request.musicalLoop->start);
                const std::uint64_t loopEnd = graph->clock->frame_at(request.musicalLoop->end);
                if (loopEnd <= loopStart) {
                    reportCompileFailure(request.id, "musical loop is empty at the compiled sample rate");
                    return;
                }
                graph->loop = LoopRegion{loopStart, loopEnd, request.musicalLoop->mode};
            }
            graph->probes.reserve(request.probeSources.size());
            for (const std::string& sourceId : request.probeSources) {
                if (!graph->engine->probe_supported(sourceId) ||
                    !graph->monitorEngine->probe_supported(sourceId)) {
                    reportCompileFailure(request.id, "unsupported live probe source: " + sourceId);
                    return;
                }
                const ProbeHandle handle = graph->engine->find_probe(sourceId);
                const ProbeHandle monitorHandle = graph->monitorEngine->find_probe(sourceId);
                if (!handle || !monitorHandle) {
                    reportCompileFailure(request.id, "compiled graph is missing a requested probe");
                    return;
                }
                const ProbeValueKind kind = graph->engine->probe_buffer(handle).kind;
                graph->probes.push_back({sourceId, handle, monitorHandle, kind});
            }
            graph->performanceEvents.reserve(config.engine.performanceEventCapacity);
            graph->monitorPerformanceEvents.reserve(config.engine.performanceEventCapacity);
            for (const Track& track : request.source->project->tracks)
                (void)midi.findTrackSlot(track.id, true);
            const std::size_t trackSlots = midi.trackCount();
            graph->inputTrackHandles.resize(trackSlots);
            graph->monitorInputTrackHandles.resize(trackSlots);
            graph->liveMidiInputAllowed.assign(trackSlots, false);
            graph->pausedLiveChannels.assign(trackSlots, 0);
            const bool canRetainLiveControls = transferSource != nullptr &&
                graph->transferPrepared &&
                graph->transferSourceRequest == transferSource->request;
            for (const Track& track : request.source->project->tracks) {
                const std::uint32_t trackSlot = midi.findTrackSlot(track.id, false);
                const TrackHandle mainTrack = graph->engine->find_track(track.id);
                const TrackHandle monitorTrack = graph->monitorEngine->find_track(track.id);
                if (trackSlot < graph->inputTrackHandles.size()) {
                    graph->inputTrackHandles[trackSlot] = mainTrack;
                    graph->monitorInputTrackHandles[trackSlot] = monitorTrack;
                    graph->liveMidiInputAllowed[trackSlot] = mainTrack && monitorTrack &&
                        graph->engine->accepts_live_performance(mainTrack) &&
                        graph->monitorEngine->accepts_live_performance(monitorTrack);
                    graph->liveMidiControlStateCompatible[trackSlot] =
                        canRetainLiveControls && sameMidiControlTargetIdentity(
                            *transferSource->source->project, *graph->source->project, track.id);
                }
                LiveParameterTarget faderTarget{
                    graph->branch, ParameterAddress{track.id, "fader_db"}};
                const std::uint32_t faderSlot = findTarget(faderTarget, true, false);
                if (faderSlot == std::numeric_limits<std::uint32_t>::max() ||
                    !mainTrack || !monitorTrack) {
                    reportCompileFailure(request.id,
                        "compiled graph is missing a track fader target");
                    return;
                }
                targets[faderSlot].trackFaderTarget.store(true, std::memory_order_release);
                graph->targetSlots.push_back(faderSlot);
                graph->faders.push_back({faderSlot, mainTrack, monitorTrack,
                                         track.faderDb, track.faderDb});
            }
            buildLiveWetTrackSlots(*graph);
            for (const Device& device : request.source->project->devices) {
                for (const auto& [key, ignored] : device.parameters) {
                    (void)ignored;
                    LiveParameterTarget target{graph->branch, ParameterAddress{device.id, key}};
                    const std::uint32_t slot = findTarget(target, true, true);
                    const ParameterHandle handle = graph->engine->find_parameter(device.id, key);
                    const ParameterHandle monitorHandle =
                        graph->monitorEngine->find_parameter(device.id, key);
                    if (slot != std::numeric_limits<std::uint32_t>::max() && handle) {
                        if (!monitorHandle) {
                            reportCompileFailure(request.id,
                                "paused monitor engine is missing a parameter handle");
                            return;
                        }
                        graph->targetSlots.push_back(slot);
                        graph->parameters.push_back({slot, handle, {}});
                        graph->parameters.back().liveWriteAllowed =
                            graph->engine->accepts_live_parameter_writes(handle) &&
                            graph->monitorEngine->accepts_live_parameter_writes(monitorHandle);
                        graph->parameters.back().monitorHandle = monitorHandle;
                        graph->parameters.back().mainBaseValue =
                            graph->engine->parameter_base_value(handle);
                        graph->parameters.back().monitorBaseValue =
                            graph->monitorEngine->parameter_base_value(monitorHandle);
                    }
                }
                for (const ParamSpec& spec : catalog_parameters(device.kind)) {
                    const std::string key(spec.key);
                    if (device.parameters.contains(key)) continue;
                    LiveParameterTarget target{graph->branch, ParameterAddress{device.id, key}};
                    const std::uint32_t slot = findTarget(target, true, false);
                    const ParameterHandle handle = graph->engine->find_parameter(device.id, key);
                    const ParameterHandle monitorHandle =
                        graph->monitorEngine->find_parameter(device.id, key);
                    if (slot != std::numeric_limits<std::uint32_t>::max() && handle) {
                        if (!monitorHandle) {
                            reportCompileFailure(request.id,
                                "paused monitor engine is missing a catalog handle");
                            return;
                        }
                        graph->targetSlots.push_back(slot);
                        graph->parameters.push_back({slot, handle, {}});
                        graph->parameters.back().liveWriteAllowed =
                            graph->engine->accepts_live_parameter_writes(handle) &&
                            graph->monitorEngine->accepts_live_parameter_writes(monitorHandle);
                        graph->parameters.back().monitorHandle = monitorHandle;
                        graph->parameters.back().mainBaseValue =
                            graph->engine->parameter_base_value(handle);
                        graph->parameters.back().monitorBaseValue =
                            graph->monitorEngine->parameter_base_value(monitorHandle);
                    }
                }
            }
            for (const Modulation& modulation : request.source->project->modulations) {
                LiveParameterTarget target{graph->branch, modulation.target};
                const std::uint32_t slot = findTarget(target, true);
                if (slot == std::numeric_limits<std::uint32_t>::max()) continue;
                const auto binding = std::find_if(graph->parameters.begin(), graph->parameters.end(),
                    [slot](const ParameterBinding& item) { return item.target == slot; });
                if (binding == graph->parameters.end()) continue;
                SourceValueRecord* source = findSourceValue(
                    slot, modulation.sourceDeviceId, modulation.sourcePort);
                if (source == nullptr) {
                    reportCompileFailure(request.id, "too many modulation sources for live readout");
                    return;
                }
                binding->modulationSources.push_back(source);
            }
            for (const Track& track : request.source->project->tracks) {
                const TapHandle tap = graph->engine->find_tap(track.id);
                const TapHandle monitorTap = graph->monitorEngine->find_tap(track.id);
                if (tap && monitorTap) {
                    const std::uint32_t meter = findMeter(track.id, true);
                    if (track.kind == TrackKind::master) graph->masterMeter = meter;
                    if (meter != std::numeric_limits<std::uint32_t>::max()) {
                        graph->activeMeterSlots[meter] = true;
                        graph->meters.push_back({meter, tap, monitorTap});
                    }
                    if (TapRecord* record = findTapRecord(track.id, maxFrames, true))
                        graph->taps.push_back({record, tap, monitorTap});
                }
            }
            for (const Device& device : request.source->project->devices) {
                const TapHandle tap = graph->engine->find_tap(device.id);
                const TapHandle monitorTap = graph->monitorEngine->find_tap(device.id);
                if (tap && monitorTap)
                    if (TapRecord* record = findTapRecord(device.id, maxFrames, true))
                        graph->taps.push_back({record, tap, monitorTap});
            }
        } catch (...) {
            reportCompileFailure(request.id, "live graph snapshot allocation failed");
            return;
        }

        if (graph->loop && !graph->engine->setLoopInterruptible(*graph->loop, stopToken)) {
            if (!stopToken.stop_requested())
                reportCompileFailure(request.id, "could not prepare loop pre-roll checkpoint");
            return;
        }
        const LiveTransportSnapshot origin = transportSnapshot();
        const std::uint32_t outputRate = graph->engine->sample_rate();
        const auto rebaseFrame = [sourceRate = origin.sampleRate, outputRate](
                                     std::uint64_t frame) noexcept {
            if (sourceRate == 0 || sourceRate == outputRate)
                return std::optional<std::uint64_t>{frame};
            return TimelineClock::scale_frame(frame, sourceRate, outputRate);
        };
        const auto rebasedOrigin = rebaseFrame(origin.timelineFrame);
        const auto rebasedAnchor = rebaseFrame(
            transportAnchor.load(std::memory_order_acquire));
        const auto rebasedSeek = request.seekFrame
            ? rebaseFrame(*request.seekFrame) : std::optional<std::uint64_t>{};
        if (!rebasedOrigin || !rebasedAnchor ||
            (request.seekFrame && !rebasedSeek)) {
            reportCompileFailure(request.id, "live transport frame overflow during sample-rate change");
            return;
        }
        const bool playingAtOrigin = origin.state == LiveTransportSnapshot::State::playing;
        bool anchorTransport = request.seekFrame.has_value();
        bool clearsRestart = request.seekFrame.has_value();
        const bool restartFromStop = !request.seekFrame &&
            restartRequired.load(std::memory_order_acquire);
        const std::uint64_t quantum = callbackBoundaryQuantum();
        const std::uint64_t minimumLead = std::max<std::uint64_t>(maxFrames, quantum);
        const std::uint64_t lead =
            (minimumLead / quantum + (minimumLead % quantum != 0 ? 1U : 0U)) * quantum;
        std::uint64_t target = *rebasedOrigin;
        std::uint64_t targetLoopPass = origin.loopPass;
        if (request.seekFrame) {
            target = *rebasedSeek;
            targetLoopPass = 0;
        } else if (restartFromStop) {
            target = graph->loop ? graph->loop->startFrame : *rebasedAnchor;
            targetLoopPass = 0;
            anchorTransport = true;
            clearsRestart = true;
        } else if (playingAtOrigin) {
            target = advancedTimeline(*rebasedOrigin, lead, graph->loop);
            targetLoopPass += loopWrapCount(*rebasedOrigin, lead, graph->loop);
        }
        std::uint64_t adoptAt = origin.monotonicFrame + (playingAtOrigin ? lead : 1U);
        if (!graph->engine->seekInterruptible(target, stopToken)) {
            if (!stopToken.stop_requested())
                reportCompileFailure(request.id, "live graph pre-roll seek failed");
            return;
        }

        if (!request.seekFrame) {
            const std::uint64_t representedOrigin = adoptAt;
            bool prepared = false;
            for (unsigned int attempt = 0; attempt < 16; ++attempt) {
                if (stopToken.stop_requested() ||
                    request.id != desiredRequest.load(std::memory_order_acquire)) return;
                const LiveTransportSnapshot now = transportSnapshot();
                if (now.state != LiveTransportSnapshot::State::playing) {
                    const auto rebasedNow = rebaseFrame(now.timelineFrame);
                    if (!rebasedNow) {
                        reportCompileFailure(request.id,
                            "paused transport frame overflow during sample-rate change");
                        return;
                    }
                    const bool restartNow = restartRequired.load(std::memory_order_acquire);
                    const std::uint64_t pausedTarget = restartNow
                        ? (graph->loop ? graph->loop->startFrame : *rebasedAnchor)
                        : *rebasedNow;
                    if (!graph->engine->seekInterruptible(pausedTarget, stopToken)) {
                        if (!stopToken.stop_requested())
                            reportCompileFailure(request.id, "live graph paused-state pre-roll failed");
                        return;
                    }
                    target = pausedTarget;
                    targetLoopPass = restartNow ? 0 : now.loopPass;
                    if (restartNow) {
                        anchorTransport = true;
                        clearsRestart = true;
                    }
                    adoptAt = now.monotonicFrame + 1U;
                    prepared = true;
                    break;
                }
                const std::uint64_t desiredGlobal = now.monotonicFrame + lead;
                const std::uint64_t representedGlobal =
                    representedOrigin + graph->engine->monotonic_frame_position();
                if (representedGlobal >= desiredGlobal) {
                    target = graph->engine->frame_position();
                    targetLoopPass = origin.loopPass + loopWrapCount(
                        *rebasedOrigin, representedGlobal - origin.monotonicFrame, graph->loop);
                    adoptAt = representedGlobal;
                    prepared = true;
                    break;
                }
                std::uint64_t advance = desiredGlobal - representedGlobal;
                while (advance != 0) {
                    if (stopToken.stop_requested() ||
                        request.id != desiredRequest.load(std::memory_order_acquire)) return;
                    const std::uint32_t amount = static_cast<std::uint32_t>(
                        std::min<std::uint64_t>(advance, maxFrames));
                    if (!graph->engine->render(graph->scratchLeft.data(),
                                               graph->scratchRight.data(), amount)) {
                        reportCompileFailure(request.id, "live graph incremental pre-roll failed");
                        return;
                    }
                    advance -= amount;
                }
                target = graph->engine->frame_position();
                adoptAt = representedOrigin + graph->engine->monotonic_frame_position();
                targetLoopPass = origin.loopPass + loopWrapCount(
                    *rebasedOrigin, adoptAt - origin.monotonicFrame, graph->loop);
            }
            if (!prepared) {
                const LiveTransportSnapshot now = transportSnapshot();
                if (now.state == LiveTransportSnapshot::State::playing &&
                    representedOrigin + graph->engine->monotonic_frame_position() >= now.monotonicFrame) {
                    target = graph->engine->frame_position();
                    adoptAt = representedOrigin + graph->engine->monotonic_frame_position();
                    targetLoopPass = origin.loopPass + loopWrapCount(
                        *rebasedOrigin, adoptAt - origin.monotonicFrame, graph->loop);
                } else {
                    reportCompileFailure(request.id, "live graph could not catch the active timeline");
                    return;
                }
            }
        }
        graph->targetTimeline = target;
        graph->targetLoopPass = targetLoopPass;
        graph->adoptAt = adoptAt;
        graph->anchorTransport = anchorTransport;
        graph->clearsRestart = clearsRestart;
        graph->stateAfterAdoption = request.stateAfterAdoption;

        try {
            std::vector<LiveProbeDescriptor> descriptors;
            descriptors.reserve(graph->probes.size());
            for (const ProbeBinding& binding : graph->probes)
                descriptors.push_back({binding.sourceId, binding.kind});
            std::lock_guard lock(statusMutex);
            if (auto it = requestNames.find(request.id); it != requestNames.end())
                it->second.probes = std::move(descriptors);
        } catch (...) {
            reportCompileFailure(request.id, "live probe descriptor allocation failed");
            return;
        }
        if (stopToken.stop_requested() ||
            request.id != desiredRequest.load(std::memory_order_acquire)) return;
        Graph* raw = graph.release();
        if (!readyQueue.push(raw)) {
            delete raw;
            reportCompileFailure(request.id, "live graph ready queue is full");
            return;
        }
        compiling.store(false, std::memory_order_release);
    }

    void reportCompileFailure(std::uint64_t request, std::string error) noexcept {
        std::uint64_t pending = request;
        if (pendingSeekRequest.compare_exchange_strong(
                pending, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            pendingSeekFrame.store(0, std::memory_order_relaxed);
            pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
            if (playAfterSeekRequest.load(std::memory_order_acquire) == request)
                playAfterPreparedSeek.store(false, std::memory_order_release);
        }
        const auto captureFailureReason = error.find("unsupported") != std::string::npos
            ? LiveTapCaptureEndReason::unsupportedSource
            : LiveTapCaptureEndReason::compileFailed;
        tapCapture.compileFailed(request, captureFailureReason);
        if (request == desiredRequest.load(std::memory_order_acquire)) {
            requestedBranchId.store(activeBranchId.load(std::memory_order_acquire), std::memory_order_release);
            failedRequest.store(request, std::memory_order_release);
            std::lock_guard lock(statusMutex);
            lastError = std::move(error);
            compiling.store(false, std::memory_order_release);
        }
    }

    [[nodiscard]] bool retireFromCallback(Graph* graph) noexcept {
        return graph == nullptr || retiredQueue.push(graph);
    }

    void collectReadyGraphs() noexcept {
        Graph* graph = nullptr;
        for (unsigned int i = 0; i < 8; ++i) {
            // Never dequeue ownership unless there is room to retire it should it
            // be stale or superseded; this bounds the callback without losing graphs.
            if (!retiredQueue.has_space() || !readyQueue.pop(graph)) break;
            if (graph->request != desiredRequest.load(std::memory_order_acquire)) {
                (void)retireFromCallback(graph);
                continue;
            }
            if (stagedGraph != nullptr) (void)retireFromCallback(std::exchange(stagedGraph, nullptr));
            stagedGraph = graph;
        }
    }

    void publishMeter(std::uint32_t meter, std::span<const Stereo> samples) noexcept {
        if (meter >= meterCount.load(std::memory_order_acquire)) return;
        float peakLeft = 0.0F;
        float peakRight = 0.0F;
        long double sumLeft = 0.0L;
        long double sumRight = 0.0L;
        for (const Stereo sample : samples) {
            peakLeft = std::max(peakLeft, std::abs(sample.l));
            peakRight = std::max(peakRight, std::abs(sample.r));
            sumLeft += static_cast<long double>(sample.l) * sample.l;
            sumRight += static_cast<long double>(sample.r) * sample.r;
        }
        const float divisor = samples.empty() ? 1.0F : static_cast<float>(samples.size());
        meters[meter].peakLeft.store(peakLeft, std::memory_order_relaxed);
        meters[meter].peakRight.store(peakRight, std::memory_order_relaxed);
        meters[meter].rmsLeft.store(std::sqrt(static_cast<float>(sumLeft) / divisor), std::memory_order_relaxed);
        meters[meter].rmsRight.store(std::sqrt(static_cast<float>(sumRight) / divisor), std::memory_order_relaxed);
    }

    void publishTap(TapRecord& record, std::span<const Stereo> samples,
                    std::uint64_t firstFrame, std::uint32_t delayCompensationFrames) noexcept {
        (void)record.sequence.fetch_add(1, std::memory_order_acq_rel);
        const std::uint32_t count = static_cast<std::uint32_t>(
            std::min<std::size_t>(samples.size(), record.capacity));
        record.firstFrame.store(firstFrame, std::memory_order_relaxed);
        record.delayCompensationFrames.store(delayCompensationFrames,
                                             std::memory_order_relaxed);
        for (std::uint32_t i = 0; i < count; ++i) {
            record.left[i].store(samples[i].l, std::memory_order_relaxed);
            record.right[i].store(samples[i].r, std::memory_order_relaxed);
        }
        record.frames.store(count, std::memory_order_relaxed);
        record.valid.store(true, std::memory_order_relaxed);
        record.sequence.fetch_add(1, std::memory_order_release);
    }

    void invalidateTap(TapRecord& record) noexcept {
        (void)record.sequence.fetch_add(1, std::memory_order_acq_rel);
        record.frames.store(0, std::memory_order_relaxed);
        record.valid.store(false, std::memory_order_relaxed);
        record.sequence.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] ParameterBinding* findBinding(
        Graph& graph, std::uint32_t target) noexcept {
        for (ParameterBinding& binding : graph.parameters)
            if (binding.target == target) return &binding;
        return nullptr;
    }

    [[nodiscard]] FaderBinding* findFaderBinding(
        Graph& graph, std::uint32_t target) noexcept {
        for (FaderBinding& binding : graph.faders)
            if (binding.target == target) return &binding;
        return nullptr;
    }

    [[nodiscard]] CommitBatchState* commitBatch(std::uint64_t request,
                                               std::uint32_t count,
                                               bool create) noexcept {
        for (CommitBatchState& batch : commitBatches)
            if (batch.active && batch.request == request) return &batch;
        if (!create) return nullptr;
        for (CommitBatchState& batch : commitBatches) {
            if (batch.active) continue;
            batch.request = request;
            batch.remaining = count;
            batch.failed = false;
            batch.active = true;
            return &batch;
        }
        return nullptr;
    }

    void completeBaseEvent(const ParameterEvent& event, bool success) noexcept {
        if (!event.baseUpdate) return;
        CommitBatchState* batch = commitBatch(event.request, event.batchCount, false);
        if (batch == nullptr) {
            if (event.request == desiredRequest.load(std::memory_order_acquire))
                failedRequest.store(event.request, std::memory_order_release);
            return;
        }
        if (!success) batch->failed = true;
        if (batch->remaining != 0) --batch->remaining;
        if (batch->remaining != 0) return;
        if (event.request == desiredRequest.load(std::memory_order_acquire)) {
            if (batch->failed ||
                event.topologyHash != activeTopologyHash.load(std::memory_order_acquire)) {
                failedRequest.store(event.request, std::memory_order_release);
            } else if (event.request > activeRequest.load(std::memory_order_acquire)) {
                activeProjectHash.store(event.projectHash, std::memory_order_release);
                activeBranchId.store(event.logicalBranchHash, std::memory_order_release);
                activeRevisionHash.store(event.revisionHash, std::memory_order_release);
                activeRequest.store(event.request, std::memory_order_release);
            }
        }
        *batch = {};
    }

    void collectQueueEvents(BoundedQueue<ParameterEvent, kQueueCapacity>& queue,
                            bool manual, std::uint64_t currentFrame) noexcept {
        ParameterEvent event;
        for (std::size_t count = 0; count < kQueueCapacity && queue.pop(event); ++count) {
            event.manual = manual;
            if (event.frame == liveFrameNow || event.frame == kNoFrame) event.frame = currentFrame;
            if (event.baseUpdate && commitBatch(event.request, event.batchCount, true) == nullptr) {
                completeBaseEvent(event, false);
                continue;
            }
            if (pendingEvents.size() - pendingEventStart + newPendingEvents.size() >=
                kPendingEventCapacity) {
                if (event.baseUpdate) completeBaseEvent(event, false);
                else if (manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            newPendingEvents.push_back(event);
        }
    }

    void collectQueuedEvents(std::uint64_t currentFrame) noexcept {
        newPendingEvents.clear();
        collectQueueEvents(manualQueue, true, currentFrame);
        collectQueueEvents(agentQueue, false, currentFrame);
        collectQueueEvents(baseParameterQueue, false, currentFrame);
        if (newPendingEvents.empty()) return;
        std::sort(newPendingEvents.begin(), newPendingEvents.end(), parameterEventBefore);
        pendingMerge.clear();
        std::merge(pendingEvents.begin() +
                       static_cast<std::ptrdiff_t>(pendingEventStart),
                   pendingEvents.end(), newPendingEvents.begin(),
                   newPendingEvents.end(), std::back_inserter(pendingMerge),
                   parameterEventBefore);
        pendingEvents.swap(pendingMerge);
        pendingMerge.clear();
        newPendingEvents.clear();
        pendingEventStart = 0;
    }

    [[nodiscard]] static bool releaseOverride(Engine& engine, ParameterHandle handle,
                                              std::uint64_t frame) noexcept {
        return engine.enqueue_release_override(handle, frame);
    }

    void applyDueEvents(std::uint64_t currentFrame, std::uint64_t blockEnd) noexcept {
        std::size_t dueEnd = pendingEventStart;
        while (dueEnd < pendingEvents.size() &&
               pendingEvents[dueEnd].frame <= currentFrame)
            ++dueEnd;
        if (dueEnd == pendingEventStart) return;

        newPendingEvents.clear();
        const auto deferUntilBlockEnd = [&](ParameterEvent pending) noexcept {
            pending.frame = blockEnd;
            newPendingEvents.push_back(pending);
        };
        for (std::size_t i = pendingEventStart; i < dueEnd; ++i) {
            ParameterEvent pending = pendingEvents[i];
            if (pending.target >= targetCount.load(std::memory_order_acquire)) {
                completeBaseEvent(pending, false);
                continue;
            }
            TargetRecord& target = targets[pending.target];
            const std::uint64_t desired = desiredRequest.load(std::memory_order_acquire);
            if (pending.baseUpdate &&
                (pending.request != desired ||
                 pending.topologyHash != activeTopologyHash.load(std::memory_order_acquire))) {
                completeBaseEvent(pending, false);
                continue;
            }
            const bool currentGeneration =
                target.generation.load(std::memory_order_acquire) == pending.generation;
            const bool gestureActive = target.gestureActive.load(std::memory_order_acquire);
            if (!currentGeneration && !pending.baseUpdate) {
                if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                completeBaseEvent(pending, false);
                continue;
            }
            if (pending.manual && pending.commitHandoff && !pending.trackFader &&
                pending.phase == LiveGesturePhase::end) {
                // Only a committed edit owns a handoff request; no-op/cancel
                // releases must not wait behind an unrelated staged graph.
                const std::uint64_t requested =
                    desiredRequest.load(std::memory_order_acquire);
                const bool failed =
                    failedRequest.load(std::memory_order_acquire) == requested;
                if (!failed &&
                    activeRequest.load(std::memory_order_acquire) != requested) {
                    deferUntilBlockEnd(pending);
                    continue;
                }
            }
            if (!pending.manual && !pending.baseUpdate &&
                target.valueEpoch.load(std::memory_order_acquire) != pending.valueEpoch) {
                rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (!pending.manual && gestureActive) {
                if (pending.baseUpdate) {
                    deferUntilBlockEnd(pending);
                } else {
                    rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            if (activeGraph == nullptr || target.branchId != activeGraph->branchId) {
                const std::uint64_t requested = requestedBranchId.load(std::memory_order_acquire);
                if (target.branchId == requested) {
                    deferUntilBlockEnd(pending);
                } else if (pending.manual) {
                    droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                } else {
                    rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                }
                continue;
            }
            if (pending.trackFader) {
                FaderBinding* binding = findFaderBinding(*activeGraph, pending.target);
                const bool originalGraph =
                    pending.projectHash == activeProjectHash.load(std::memory_order_acquire) &&
                    pending.logicalBranchHash == activeBranchId.load(std::memory_order_acquire) &&
                    pending.revisionHash == activeRevisionHash.load(std::memory_order_acquire);
                const bool committedGraph = pending.phase == LiveGesturePhase::end &&
                    pending.projectHash == activeProjectHash.load(std::memory_order_acquire) &&
                    pending.logicalBranchHash == activeBranchId.load(std::memory_order_acquire) &&
                    pending.committedRevisionHash != 0 &&
                    pending.committedRevisionHash ==
                        activeRevisionHash.load(std::memory_order_acquire) &&
                    binding != nullptr && binding->mainBaseDb == pending.value;
                const bool baseUpdateContext = pending.baseUpdate &&
                    pending.request == desiredRequest.load(std::memory_order_acquire) &&
                    pending.topologyHash ==
                        activeTopologyHash.load(std::memory_order_acquire) &&
                    pending.projectHash == activeProjectHash.load(std::memory_order_acquire) &&
                    pending.logicalBranchHash ==
                        activeBranchId.load(std::memory_order_acquire);
                if (binding == nullptr ||
                    (!originalGraph && !committedGraph && !baseUpdateContext)) {
                    if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                    continue;
                }
                const std::uint64_t frame = midi.monitorTarget()
                    ? activeGraph->monitorEngine->monotonic_frame_position()
                    : activeGraph->engine->monotonic_frame_position();
                bool accepted = false;
                if (pending.baseUpdate) {
                    accepted = midi.monitorTarget()
                        ? activeGraph->monitorEngine->enqueue_track_fader_commit(
                            binding->monitorHandle, frame, pending.value)
                        : activeGraph->engine->enqueue_track_fader_commit(
                            binding->handle, frame, pending.value);
                } else if (pending.phase == LiveGesturePhase::cancel) {
                    accepted = midi.monitorTarget()
                        ? activeGraph->monitorEngine->enqueue_track_fader_cancel(
                            binding->monitorHandle, frame)
                        : activeGraph->engine->enqueue_track_fader_cancel(binding->handle, frame);
                } else if (pending.phase == LiveGesturePhase::end) {
                    accepted = midi.monitorTarget()
                        ? activeGraph->monitorEngine->enqueue_track_fader_commit(
                            binding->monitorHandle, frame, pending.value)
                        : activeGraph->engine->enqueue_track_fader_commit(
                            binding->handle, frame, pending.value);
                } else {
                    accepted = midi.monitorTarget()
                        ? activeGraph->monitorEngine->enqueue_track_fader_preview(
                            binding->monitorHandle, frame, pending.value)
                        : activeGraph->engine->enqueue_track_fader_preview(
                            binding->handle, frame, pending.value);
                }
                if (!accepted) {
                    if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                    continue;
                }
                bool& overrideActive = midi.monitorTarget()
                    ? binding->monitorOverrideActive : binding->mainOverrideActive;
                double& overrideValue = midi.monitorTarget()
                    ? binding->monitorOverrideDb : binding->mainOverrideDb;
                double& baseValue = midi.monitorTarget()
                    ? binding->monitorBaseDb : binding->mainBaseDb;
                if (pending.baseUpdate || pending.phase == LiveGesturePhase::end) {
                    baseValue = pending.value;
                    overrideActive = false;
                } else if (pending.phase == LiveGesturePhase::cancel) {
                    overrideActive = false;
                } else {
                    overrideActive = true;
                    overrideValue = pending.value;
                }
                target.baseValue.store(baseValue, std::memory_order_relaxed);
                target.effectiveValue.store(
                    overrideActive ? overrideValue : baseValue, std::memory_order_relaxed);
                ++pendingParameterApplications;
                if (pending.baseUpdate) completeBaseEvent(pending, true);
                continue;
            }
            ParameterBinding* binding = findBinding(*activeGraph, pending.target);
            if (binding != nullptr && !binding->liveWriteAllowed) {
                if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else if (!pending.baseUpdate)
                    rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                target.hasManualValue.store(false, std::memory_order_release);
                target.gestureActive.store(false, std::memory_order_release);
                completeBaseEvent(pending, false);
                continue;
            }
            const ParameterHandle handle = binding == nullptr ? ParameterHandle{} :
                (midi.monitorTarget() ? binding->monitorHandle : binding->handle);
            if (!handle) {
                if (!pending.baseUpdate &&
                    target.branchId == requestedBranchId.load(std::memory_order_acquire) &&
                    activeRequest.load(std::memory_order_acquire) != desired &&
                    failedRequest.load(std::memory_order_acquire) != desired) {
                    deferUntilBlockEnd(pending);
                } else {
                    if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                }
                continue;
            }
            Engine& parameterEngine = midi.monitorTarget()
                ? *activeGraph->monitorEngine : *activeGraph->engine;
            const std::uint64_t engineFrame = parameterEngine.monotonic_frame_position();
            const bool accepted = pending.baseUpdate
                ? parameterEngine.enqueue_base_parameter(handle, engineFrame, pending.value)
                : ((pending.phase == LiveGesturePhase::cancel ||
                    pending.phase == LiveGesturePhase::end)
                    ? releaseOverride(parameterEngine, handle, engineFrame)
                    : parameterEngine.enqueue_parameter(handle, engineFrame, pending.value));
            if (!accepted) {
                if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                completeBaseEvent(pending, false);
                continue;
            }
            bool& overrideActive = midi.monitorTarget()
                ? binding->monitorOverrideActive : binding->mainOverrideActive;
            double& overrideValue = midi.monitorTarget()
                ? binding->monitorOverrideValue : binding->mainOverrideValue;
            double& baseValue = midi.monitorTarget()
                ? binding->monitorBaseValue : binding->mainBaseValue;
            if (pending.baseUpdate) {
                baseValue = pending.value;
                overrideActive = false;
            } else if (pending.phase == LiveGesturePhase::cancel ||
                       pending.phase == LiveGesturePhase::end) {
                overrideActive = false;
            } else {
                overrideActive = true;
                overrideValue = pending.value;
            }
            ++pendingParameterApplications;
            if (pending.baseUpdate) {
                target.valueEpoch.fetch_add(1, std::memory_order_acq_rel);
                target.hasManualValue.store(false, std::memory_order_release);
                completeBaseEvent(pending, true);
            } else if (pending.manual) {
                if (pending.phase == LiveGesturePhase::cancel ||
                    pending.phase == LiveGesturePhase::end) {
                    target.hasManualValue.store(false, std::memory_order_release);
                } else {
                    target.manualValue.store(pending.value, std::memory_order_relaxed);
                    target.hasManualValue.store(true, std::memory_order_release);
                }
            }
        }
        pendingEventStart = dueEnd;
        if (newPendingEvents.empty()) {
            if (pendingEventStart == pendingEvents.size()) {
                pendingEvents.clear();
                pendingEventStart = 0;
            }
            return;
        }

        std::sort(newPendingEvents.begin(), newPendingEvents.end(),
                  parameterEventBefore);
        pendingMerge.clear();
        std::merge(pendingEvents.begin() + static_cast<std::ptrdiff_t>(pendingEventStart),
                   pendingEvents.end(), newPendingEvents.begin(),
                   newPendingEvents.end(), std::back_inserter(pendingMerge),
                   parameterEventBefore);
        pendingEvents.swap(pendingMerge);
        pendingMerge.clear();
        newPendingEvents.clear();
        pendingEventStart = 0;
    }

    [[nodiscard]] std::uint32_t nextSegmentLength(std::uint64_t currentFrame,
                                                 std::uint32_t remaining,
                                                 std::size_t midiCursor) const noexcept {
        std::uint64_t next = currentFrame + remaining;
        if (pendingEventStart < pendingEvents.size()) {
            const std::uint64_t eventFrame = pendingEvents[pendingEventStart].frame;
            if (eventFrame > currentFrame && eventFrame < next) next = eventFrame;
        }
        if (const auto midiFrame = midi.nextMidiEventAfter(midiCursor, currentFrame);
            midiFrame && *midiFrame < next)
            next = *midiFrame;
        return static_cast<std::uint32_t>(next - currentFrame);
    }

    void updateSnapshots(Graph& graph, bool monitorEngine = false) noexcept {
        Engine& engine = monitorEngine ? *graph.monitorEngine : *graph.engine;
        for (const ParameterBinding& binding : graph.parameters) {
            if (binding.target >= targetCount.load(std::memory_order_acquire)) continue;
            const ParameterHandle handle = monitorEngine ? binding.monitorHandle : binding.handle;
            if (!handle) continue;
            TargetRecord& target = targets[binding.target];
            target.baseValue.store(engine.parameter_base_value(handle), std::memory_order_relaxed);
            target.effectiveValue.store(engine.parameter_target(handle), std::memory_order_relaxed);
            for (SourceValueRecord* source : binding.modulationSources)
                if (source != nullptr)
                    source->value.store(engine.modulation_source_value(
                        source->sourceDeviceId, source->sourcePort), std::memory_order_relaxed);
        }
    }
    void synchronizeParameters(Graph& graph, bool fromMonitor) noexcept {
        Engine& destination = fromMonitor ? *graph.engine : *graph.monitorEngine;
        for (ParameterBinding& binding : graph.parameters) {
            if (binding.target >= targetCount.load(std::memory_order_acquire)) continue;
            const ParameterHandle destinationHandle =
                fromMonitor ? binding.handle : binding.monitorHandle;
            if (!destinationHandle) continue;
            double& destinationBase =
                fromMonitor ? binding.mainBaseValue : binding.monitorBaseValue;
            const double sourceBase =
                fromMonitor ? binding.monitorBaseValue : binding.mainBaseValue;
            bool& destinationOverrideActive =
                fromMonitor ? binding.mainOverrideActive : binding.monitorOverrideActive;
            double& destinationOverrideValue =
                fromMonitor ? binding.mainOverrideValue : binding.monitorOverrideValue;
            const bool sourceOverrideActive =
                fromMonitor ? binding.monitorOverrideActive : binding.mainOverrideActive;
            const double sourceOverrideValue =
                fromMonitor ? binding.monitorOverrideValue : binding.mainOverrideValue;
            const std::uint64_t frame = destination.monotonic_frame_position();
            if (destinationBase != sourceBase &&
                destination.enqueue_base_parameter(destinationHandle, frame, sourceBase)) {
                destinationBase = sourceBase;
                destinationOverrideActive = false;
            }
            const TargetRecord& target = targets[binding.target];
            const bool manualOverride = target.hasManualValue.load(std::memory_order_acquire);
            const double manualValue = target.manualValue.load(std::memory_order_relaxed);
            const bool pendingManualGesture =
                target.gestureActive.load(std::memory_order_acquire);
            const bool useManualValue = manualOverride &&
                (!sourceOverrideActive || sourceOverrideValue == manualValue ||
                 pendingManualGesture);
            const bool desiredOverrideActive = useManualValue || sourceOverrideActive;
            const double desiredOverrideValue =
                useManualValue ? manualValue : sourceOverrideValue;
            if (desiredOverrideActive) {
                if ((!destinationOverrideActive ||
                     destinationOverrideValue != desiredOverrideValue) &&
                    destination.enqueue_parameter(destinationHandle, frame,
                                                  desiredOverrideValue)) {
                    destinationOverrideActive = true;
                    destinationOverrideValue = desiredOverrideValue;
                }
            } else if (destinationOverrideActive &&
                       releaseOverride(destination, destinationHandle, frame)) {
                destinationOverrideActive = false;
            }
        }
        for (FaderBinding& binding : graph.faders) {
            if (binding.target >= targetCount.load(std::memory_order_acquire)) continue;
            const TrackHandle destinationTrack =
                fromMonitor ? binding.handle : binding.monitorHandle;
            if (!destinationTrack) continue;
            double& destinationBase =
                fromMonitor ? binding.mainBaseDb : binding.monitorBaseDb;
            const double sourceBase =
                fromMonitor ? binding.monitorBaseDb : binding.mainBaseDb;
            bool& destinationOverrideActive =
                fromMonitor ? binding.mainOverrideActive : binding.monitorOverrideActive;
            double& destinationOverrideValue =
                fromMonitor ? binding.mainOverrideDb : binding.monitorOverrideDb;
            const bool sourceOverrideActive =
                fromMonitor ? binding.monitorOverrideActive : binding.mainOverrideActive;
            const double sourceOverrideValue =
                fromMonitor ? binding.monitorOverrideDb : binding.mainOverrideDb;
            const std::uint64_t frame = destination.monotonic_frame_position();
            if (destinationBase != sourceBase &&
                destination.enqueue_track_fader_commit(destinationTrack, frame, sourceBase)) {
                destinationBase = sourceBase;
                destinationOverrideActive = false;
            }
            const TargetRecord& target = targets[binding.target];
            const bool manualOverride = target.hasManualValue.load(std::memory_order_acquire);
            const double manualValue = target.manualValue.load(std::memory_order_relaxed);
            const bool pendingManualGesture =
                target.gestureActive.load(std::memory_order_acquire);
            const bool useManualValue = manualOverride &&
                (!sourceOverrideActive || sourceOverrideValue == manualValue ||
                 pendingManualGesture);
            const bool desiredOverrideActive = useManualValue || sourceOverrideActive;
            const double desiredOverrideValue =
                useManualValue ? manualValue : sourceOverrideValue;
            if (desiredOverrideActive) {
                if ((!destinationOverrideActive ||
                     destinationOverrideValue != desiredOverrideValue) &&
                    destination.enqueue_track_fader_preview(
                        destinationTrack, frame, desiredOverrideValue)) {
                    destinationOverrideActive = true;
                    destinationOverrideValue = desiredOverrideValue;
                }
            } else if (destinationOverrideActive &&
                       destination.enqueue_track_fader_cancel(destinationTrack, frame)) {
                destinationOverrideActive = false;
            }
        }
    }
    [[nodiscard]] AuditionMonitor* getOrCreateAuditionMonitorLocked(
        std::uint32_t sampleRate) noexcept {
        for (const auto& monitor : auditionOwners)
            if (monitor->sample_rate() == sampleRate) return monitor.get();
        if (auditionOwners.size() >= 8) return nullptr;
        try {
            auto monitor = std::make_unique<AuditionMonitor>(sampleRate);
            if (!monitor->valid()) return nullptr;
            AuditionMonitor* raw = monitor.get();
            auditionOwners.push_back(std::move(monitor));
            return raw;
        } catch (...) {
            return nullptr;
        }
    }

    void publishAuditionReport(const AuditionReport& report) noexcept {
        auditionReportSequence.fetch_add(1, std::memory_order_acq_rel);
        auditionReportRequested.store(report.requested, std::memory_order_relaxed);
        auditionReportTransportPlaying.store(report.transportPlaying, std::memory_order_relaxed);
        auditionReportAudible.store(report.audible, std::memory_order_relaxed);
        auditionReportMatching.store(report.matchingEnabled, std::memory_order_relaxed);
        auditionReportRepeating.store(report.repeating, std::memory_order_relaxed);
        auditionReportSelectedMember.store(report.selectedMember, std::memory_order_relaxed);
        auditionReportSampleRate.store(report.sampleRate, std::memory_order_relaxed);
        auditionReportCursor.store(report.cursor, std::memory_order_relaxed);
        auditionReportAppliedGain.store(report.appliedGain, std::memory_order_relaxed);
        auditionReportMatchGain.store(report.matchGain, std::memory_order_relaxed);
        auditionReportCandidatePeak.store(report.candidatePeak, std::memory_order_relaxed);
        auditionReportPeakAfterGain.store(report.peakAfterGain, std::memory_order_relaxed);
        auditionReportAdditionalHeadroomDb.store(report.additionalHeadroomDb, std::memory_order_relaxed);
        auditionReportRemainingHeadroomDb.store(report.remainingHeadroomDb, std::memory_order_relaxed);
        auditionReportFadeProgress.store(report.fadeProgress, std::memory_order_relaxed);
        auditionReportSequence.fetch_add(1, std::memory_order_release);
        if (!report.requested && report.fadeProgress >= 1.0F)
            auditionProcessActive.store(false, std::memory_order_release);
    }

    [[nodiscard]] AuditionReport readAuditionReport() const noexcept {
        AuditionReport report;
        for (;;) {
            const std::uint64_t before = auditionReportSequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            report.requested = auditionReportRequested.load(std::memory_order_relaxed);
            report.transportPlaying =
                auditionReportTransportPlaying.load(std::memory_order_relaxed);
            report.audible = auditionReportAudible.load(std::memory_order_relaxed);
            report.matchingEnabled = auditionReportMatching.load(std::memory_order_relaxed);
            report.repeating = auditionReportRepeating.load(std::memory_order_relaxed);
            report.selectedMember =
                auditionReportSelectedMember.load(std::memory_order_relaxed);
            report.sampleRate = auditionReportSampleRate.load(std::memory_order_relaxed);
            report.cursor = auditionReportCursor.load(std::memory_order_relaxed);
            report.appliedGain = auditionReportAppliedGain.load(std::memory_order_relaxed);
            report.matchGain = auditionReportMatchGain.load(std::memory_order_relaxed);
            report.candidatePeak = auditionReportCandidatePeak.load(std::memory_order_relaxed);
            report.peakAfterGain = auditionReportPeakAfterGain.load(std::memory_order_relaxed);
            report.additionalHeadroomDb =
                auditionReportAdditionalHeadroomDb.load(std::memory_order_relaxed);
            report.remainingHeadroomDb =
                auditionReportRemainingHeadroomDb.load(std::memory_order_relaxed);
            report.fadeProgress = auditionReportFadeProgress.load(std::memory_order_relaxed);
            if (before == auditionReportSequence.load(std::memory_order_acquire)) return report;
        }
    }

    [[nodiscard]] bool applyAudition(Graph* graph, float* left, float* right,
                                     std::uint32_t frames) noexcept {
        if (!auditionProcessActive.load(std::memory_order_acquire) || graph == nullptr ||
            frames > graph->auditionMix.size()) return false;
        AuditionMonitor* monitor = activeAudition.load(std::memory_order_acquire);
        if (monitor == nullptr) return false;
        for (std::uint32_t i = 0; i < frames; ++i)
            graph->auditionMix[i] = {left[i], right[i]};
        const AuditionTransport auditionTransport = auditionPaused.load(std::memory_order_acquire)
            ? AuditionTransport::paused : AuditionTransport::playing;
        const AuditionReport report = monitor->process(
            std::span<Stereo>(graph->auditionMix.data(), frames), auditionTransport);
        for (std::uint32_t i = 0; i < frames; ++i) {
            left[i] = graph->auditionMix[i].l;
            right[i] = graph->auditionMix[i].r;
        }
        if (report.requested || report.fadeProgress < 1.0F) {
            for (const MeterBinding& binding : graph->meters)
                if (binding.meter != graph->masterMeter)
                    publishMeter(binding.meter, std::span<const Stereo>{});
        }
        publishAuditionReport(report);
        return true;
    }
    [[nodiscard]] ProbeBinding* prepareTapCapture(Graph& graph,
                                                  bool monitorEngine) noexcept {
        return tapCapture.prepare(
            graph, monitorEngine, activeRequest);
    }

    void captureProbeBlock(Graph& graph, ProbeBinding& binding, bool monitorEngine,
                           std::uint64_t monotonicStart, std::uint64_t timelineStart,
                           std::uint64_t loopPassStart, bool playing,
                           std::uint32_t frames) noexcept {
        tapCapture.captureBlock(
            graph, binding, monitorEngine, monotonicStart, timelineStart, loopPassStart,
            playing, frames, activeRequest, targets, targetCount);
    }
    void requestDeferredGraphRefresh(std::uint64_t request) noexcept {
        if (deferredRefreshRequest == request) return;
        deferredRefreshRequest = request;
        reprepareDeferredGraph.store(true, std::memory_order_release);
    }

    void adoptGraphIfReady(std::uint64_t currentFrame) noexcept {
        collectReadyGraphs();
        if (stagedGraph == nullptr) return;
        if (stagedGraph->request != desiredRequest.load(std::memory_order_acquire)) {
            if (!retiredQueue.has_space()) return;
            if (retireFromCallback(std::exchange(stagedGraph, nullptr))) return;
            return;
        }
        if (activeGraph != nullptr && !retiredQueue.has_space()) return;
        const auto state = transportState.load(std::memory_order_acquire);
        const bool playing = state == LiveTransportSnapshot::State::playing;
        if (activeGraph != nullptr && playing && currentFrame < stagedGraph->adoptAt) return;
        if (activeGraph != nullptr) {
            const bool projectChanged =
                activeGraph->source->project->id != stagedGraph->source->project->id;
            const bool branchChanged = activeGraph->branch != stagedGraph->branch;
            const bool sampleRateChanged =
                activeGraph->engine->sample_rate() != stagedGraph->engine->sample_rate();
            const bool discontinuity = projectChanged || branchChanged || sampleRateChanged ||
                stagedGraph->explicitSeek;
            if (tailRendering.load(std::memory_order_acquire) && !discontinuity) return;
            if (discontinuity) {
                activeGraph->engine->stop(false);
                activeGraph->monitorEngine->stop(false);
                clearMidiTokens();
            } else {
                midi.stopDeletedTrackMidi(*activeGraph, *stagedGraph, currentFrame,
                    activeGraph->engine->frame_position(), loopPass, activeGraph->loop,
                    playing, activeGraph->engine->sample_rate());
                const bool canTransferState = activeGraph->supportsLiveStateTransfer &&
                    stagedGraph->supportsLiveStateTransfer;
                if (canTransferState) {
                    if (!stagedGraph->transferPrepared ||
                        stagedGraph->transferSourceRequest != activeGraph->request) {
                        requestDeferredGraphRefresh(stagedGraph->request);
                        return;
                    }
                }
                if (midi.hasWetStateForGraph(*activeGraph, *stagedGraph)) return;
                if (canTransferState) {
                    const bool mainCompatible =
                        stagedGraph->engine->can_apply_live_performance_state_transfer_from(
                            *activeGraph->engine);
                    const bool monitorCompatible =
                        stagedGraph->monitorEngine->can_apply_live_performance_state_transfer_from(
                            *activeGraph->monitorEngine);
                    if (!mainCompatible || !monitorCompatible) return;
                } else if (livePdcDrainFrames != 0 ||
                           (!playing && midi.keyboardTailActive()) ||
                           midi.hasActiveGraphPerformance(*activeGraph, playing)) {
                    // PDC/frozen graphs cannot copy DSP state. Keep the old graph running
                    // until live input, release envelopes and delayed samples have drained.
                    // Refresh an expired pre-roll only after this gate, not on every block.
                    return;
                }
                bool timelineStale = false;
                if (!stagedGraph->anchorTransport) {
                    if (playing) {
                        timelineStale = currentFrame > stagedGraph->adoptAt;
                    } else {
                        timelineStale =
                            stagedGraph->targetTimeline != activeGraph->engine->frame_position() ||
                            stagedGraph->targetLoopPass != loopPass;
                    }
                }
                if (timelineStale) {
                    requestDeferredGraphRefresh(stagedGraph->request);
                    return;
                }
                if (canTransferState) {
                    const bool mainApplied =
                        stagedGraph->engine->apply_live_performance_state_transfer_from(
                            *activeGraph->engine);
                    const bool monitorApplied =
                        stagedGraph->monitorEngine->apply_live_performance_state_transfer_from(
                            *activeGraph->monitorEngine);
                    if (!mainApplied || !monitorApplied) {
                        requestDeferredGraphRefresh(stagedGraph->request);
                        return;
                    }
                }
                midi.clearUntransferableMidiControlState(*stagedGraph);
            }
        } else {
            clearMidiTokens();
        }
        Graph* previous = std::exchange(activeGraph, stagedGraph);
        stagedGraph = nullptr;
        if (previous != nullptr)
            for (const TapBinding& binding : previous->taps)
                if (binding.record != nullptr) invalidateTap(*binding.record);
        deferredRefreshRequest = 0;
        pendingParameterApplications = 0;
        activeGraphForCompile.store(activeGraph, std::memory_order_release);
        activeBranchId.store(activeGraph->branchId, std::memory_order_release);
        activeProjectHash.store(activeGraph->projectHash, std::memory_order_release);
        activeRevisionHash.store(activeGraph->revisionHash, std::memory_order_release);
        activeRequest.store(activeGraph->request, std::memory_order_release);
        activeTopologyHash.store(activeGraph->topologyHash, std::memory_order_release);
        activeGraphSampleRate.store(activeGraph->engine->sample_rate(), std::memory_order_release);
        activeGraphDelayCompensationFrames.store(
            activeGraph->delayCompensationFrames, std::memory_order_release);
        activeGraphRenderingOriginalSources.store(
            activeGraph->renderingOriginalSources, std::memory_order_release);
        if (activeGraph->loop) {
            publishedLoopStart.store(activeGraph->loop->startFrame, std::memory_order_relaxed);
            publishedLoopEnd.store(activeGraph->loop->endFrame, std::memory_order_relaxed);
            publishedLoopMode.store(static_cast<std::uint8_t>(activeGraph->loop->mode),
                                     std::memory_order_relaxed);
            publishedLoopEnabled.store(true, std::memory_order_relaxed);
        } else {
            publishedLoopEnabled.store(false, std::memory_order_relaxed);
            publishedLoopStart.store(0, std::memory_order_relaxed);
            publishedLoopEnd.store(0, std::memory_order_relaxed);
            publishedLoopMode.store(0, std::memory_order_relaxed);
        }
        transportGeneration.fetch_add(1, std::memory_order_relaxed);
        publishedTimeline.store(activeGraph->engine->frame_position(), std::memory_order_relaxed);
        if (activeGraph->anchorTransport) {
            transportAnchor.store(activeGraph->targetTimeline, std::memory_order_release);
            loopPass = activeGraph->targetLoopPass;
            publishedLoopPass.store(loopPass, std::memory_order_relaxed);
        } else if (previous != nullptr &&
                   previous->engine->sample_rate() != activeGraph->engine->sample_rate()) {
            const auto rebasedAnchor = TimelineClock::scale_frame(
                transportAnchor.load(std::memory_order_acquire),
                previous->engine->sample_rate(), activeGraph->engine->sample_rate());
            if (rebasedAnchor)
                transportAnchor.store(*rebasedAnchor, std::memory_order_release);
        }
        if (activeGraph->clearsRestart &&
            activeGraph->restartEpochAtBuild == restartEpoch.load(std::memory_order_acquire))
            restartRequired.store(false, std::memory_order_release);
        if (activeGraph->stateAfterAdoption &&
            activeGraph->transportSequenceAtBuild ==
                transportCommandSequence.load(std::memory_order_acquire))
            transportState.store(*activeGraph->stateAfterAdoption, std::memory_order_release);
        std::uint64_t pendingSeek = activeGraph->request;
        if (pendingSeekRequest.compare_exchange_strong(
                pendingSeek, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            pendingSeekFrame.store(0, std::memory_order_relaxed);
            pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
            const bool playAfter = playAfterPreparedSeek.exchange(false, std::memory_order_acq_rel) &&
                playAfterSeekRequest.load(std::memory_order_acquire) == activeGraph->request &&
                playAfterSeekSequence.load(std::memory_order_acquire) ==
                    transportCommandSequence.load(std::memory_order_acquire);
            if (playAfter) transportState.store(LiveTransportSnapshot::State::playing,
                                                std::memory_order_release);
        }
        tailRendering.store(false, std::memory_order_release);
        tailFramesLeft.store(0, std::memory_order_relaxed);
        const std::size_t count = targetCount.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < count; ++i) {
            targets[i].registered.store(false, std::memory_order_release);
            targets[i].activeSourceCount.store(0, std::memory_order_release);
            targets[i].acceptsLiveWrites.store(false, std::memory_order_relaxed);
        }
        midi.updateRouteAllowed(*activeGraph);
        for (const std::uint32_t slot : activeGraph->targetSlots)
            if (slot < count) targets[slot].registered.store(true, std::memory_order_release);
        for (ParameterBinding& binding : activeGraph->parameters) {
            if (binding.target >= count) continue;
            TargetRecord& target = targets[binding.target];
            const std::uint32_t sources = static_cast<std::uint32_t>(
                std::min<std::size_t>(binding.modulationSources.size(), kMaxSourcesPerParameter));
            for (std::uint32_t i = 0; i < sources; ++i)
                target.activeSources[i].store(binding.modulationSources[i], std::memory_order_relaxed);
            target.activeSourceCount.store(sources, std::memory_order_release);
            target.acceptsLiveWrites.store(binding.liveWriteAllowed, std::memory_order_release);
            if (!binding.liveWriteAllowed) {
                target.hasManualValue.store(false, std::memory_order_release);
                target.gestureActive.store(false, std::memory_order_release);
                continue;
            }
            if (!target.hasManualValue.load(std::memory_order_acquire)) continue;
            const double value = target.manualValue.load(std::memory_order_relaxed);
            const std::uint64_t mainFrame = activeGraph->engine->monotonic_frame_position();
            if (activeGraph->engine->enqueue_parameter(binding.handle, mainFrame, value)) {
                binding.mainOverrideActive = true;
                binding.mainOverrideValue = value;
            }
            const std::uint64_t monitorFrame =
                activeGraph->monitorEngine->monotonic_frame_position();
            if (activeGraph->monitorEngine->enqueue_parameter(
                    binding.monitorHandle, monitorFrame, value)) {
                binding.monitorOverrideActive = true;
                binding.monitorOverrideValue = value;
            }
        }
        for (FaderBinding& binding : activeGraph->faders) {
            if (binding.target >= count) continue;
            TargetRecord& target = targets[binding.target];
            target.acceptsLiveWrites.store(true, std::memory_order_release);
            target.baseValue.store(binding.mainBaseDb, std::memory_order_relaxed);
            const bool matchingGesture =
                target.gestureProjectHash.load(std::memory_order_acquire) ==
                    activeGraph->projectHash &&
                target.gestureRevisionHash.load(std::memory_order_acquire) ==
                    activeGraph->revisionHash;
            if (target.gestureActive.load(std::memory_order_acquire) && !matchingGesture) {
                target.hasManualValue.store(false, std::memory_order_release);
                target.gestureActive.store(false, std::memory_order_release);
            }
            if (!matchingGesture ||
                !target.hasManualValue.load(std::memory_order_acquire)) continue;
            const double value = target.manualValue.load(std::memory_order_relaxed);
            const std::uint64_t mainFrame = activeGraph->engine->monotonic_frame_position();
            if (activeGraph->engine->enqueue_track_fader_preview(
                    binding.handle, mainFrame, value)) {
                binding.mainOverrideActive = true;
                binding.mainOverrideDb = value;
            }
            const std::uint64_t monitorFrame =
                activeGraph->monitorEngine->monotonic_frame_position();
            if (activeGraph->monitorEngine->enqueue_track_fader_preview(
                    binding.monitorHandle, monitorFrame, value)) {
                binding.monitorOverrideActive = true;
                binding.monitorOverrideDb = value;
            }
        }
        updateSnapshots(*activeGraph);
        graphAdoptions.fetch_add(1, std::memory_order_relaxed);
        (void)retireFromCallback(previous);
    }

    void clearMidiTokens() noexcept {
        livePdcDrainFrames = 0;
        midi.clearTokens(activeGraph);
    }

    void recoverDroppedLivePerformance(Graph& graph) noexcept {
        const std::size_t trackCount = std::min(
            graph.inputTrackHandles.size(), graph.monitorInputTrackHandles.size());
        for (std::size_t slot = 0; slot < trackCount; ++slot) {
            const TrackHandle mainHandle = graph.inputTrackHandles[slot];
            const TrackHandle monitorHandle = graph.monitorInputTrackHandles[slot];
            if (mainHandle)
                (void)graph.engine->release_live_performance_for_track(mainHandle);
            if (monitorHandle)
                (void)graph.monitorEngine->release_live_performance_for_track(monitorHandle);
        }
        midi.clearTokens(&graph);
        midi.clearGraphPerformance(&graph);
    }

    [[nodiscard]] bool processTransportCommands(std::uint64_t blockStart) noexcept {
        bool stopped = false;
        TransportCommand command;
        while (transportQueue.pop(command)) {
            switch (command.type) {
            case TransportCommandType::play:
                transportState.store(LiveTransportSnapshot::State::playing, std::memory_order_release);
                tailRendering.store(false, std::memory_order_release);
                break;
            case TransportCommandType::pause:
                transportState.store(LiveTransportSnapshot::State::paused, std::memory_order_release);
                tailRendering.store(false, std::memory_order_release);
                break;
            case TransportCommandType::stop:
                stopped = true;
                transportState.store(LiveTransportSnapshot::State::stopped, std::memory_order_release);
                restartRequired.store(true, std::memory_order_release);
                if (pendingSeekRestartEpoch.load(std::memory_order_acquire) != command.restartEpoch) {
                    pendingSeekRequest.store(0, std::memory_order_release);
                    pendingSeekFrame.store(0, std::memory_order_relaxed);
                    pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
                }
                if (!(playAfterPreparedSeek.load(std::memory_order_acquire) &&
                      playAfterSeekSequence.load(std::memory_order_acquire) > command.sequence))
                    playAfterPreparedSeek.store(false, std::memory_order_release);
                tailRendering.store(command.preserveTails, std::memory_order_release);
                tailFramesLeft.store(command.preserveTails && activeGraph != nullptr
                    ? static_cast<std::uint64_t>(activeGraph->engine->sample_rate()) * 2U : 0U,
                    std::memory_order_relaxed);
                if (activeGraph != nullptr) {
                    activeGraph->engine->stop(command.preserveTails);
                    activeGraph->monitorEngine->stop(false);
                }
                clearMidiTokens();
                midi.requestTakeStop(blockStart);
                break;
            }
        }
        return stopped;
    }

    [[nodiscard]] std::size_t buildMetronomeTicks(
        const Graph& graph, std::uint64_t timelineStart, std::uint32_t frames,
        std::optional<LoopRegion> loop, std::span<MetronomeTick> ticks) const noexcept {
        if (graph.clock == nullptr) return 0;
        std::size_t count = 0;
        std::uint32_t offset = 0;
        while (offset < frames && count < ticks.size()) {
            const std::uint64_t timeline = advancedTimeline(timelineStart, offset, loop);
            std::uint32_t segmentFrames = frames - offset;
            if (loop && loop->endFrame > loop->startFrame) {
                const std::uint64_t segmentRemaining = timeline < loop->startFrame
                    ? loop->startFrame - timeline
                    : loop->endFrame - timeline;
                segmentFrames = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(segmentFrames, segmentRemaining));
            }
            if (segmentFrames == 0) {
                ++offset;
                continue;
            }
            const std::uint64_t segmentEnd =
                timeline > std::numeric_limits<std::uint64_t>::max() - segmentFrames
                    ? std::numeric_limits<std::uint64_t>::max()
                    : timeline + segmentFrames;
            auto beat = graph.clock->next_beat(timeline);
            while (beat && beat->frame < segmentEnd && count < ticks.size()) {
                ticks[count++] = {
                    static_cast<std::uint32_t>(offset + beat->frame - timeline),
                    beat->accent};
                if (beat->frame == std::numeric_limits<std::uint64_t>::max()) break;
                beat = graph.clock->next_beat(beat->frame + 1U);
            }
            offset += segmentFrames;
        }
        return count;
    }
    void mixMetronome(float* left, float* right, std::uint32_t frames,
                      std::span<const MetronomeTick> ticks,
                      std::uint32_t sampleRate) noexcept {
        std::size_t nextTick = 0;
        const std::uint32_t pulseFrames = std::max<std::uint32_t>(1, sampleRate / 40U);
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            if (nextTick < ticks.size() && ticks[nextTick].frameOffset == frame) {
                metronomeRemaining = pulseFrames;
                metronomeAmplitude = ticks[nextTick].accent ? 0.48F : 0.29F;
                metronomeClicks.fetch_add(1, std::memory_order_relaxed);
                ++nextTick;
            }
            if (metronomeRemaining == 0) continue;
            metronomeNoise ^= metronomeNoise << 13U;
            metronomeNoise ^= metronomeNoise >> 17U;
            metronomeNoise ^= metronomeNoise << 5U;
            const float noise = static_cast<float>(metronomeNoise & 0xffffU) / 32768.0F - 1.0F;
            const float envelope = static_cast<float>(metronomeRemaining) /
                                   static_cast<float>(pulseFrames);
            const float sample = noise * metronomeAmplitude * envelope;
            left[frame] += sample;
            right[frame] += sample * 0.97F;
            --metronomeRemaining;
        }
    }

    [[nodiscard]] bool process(float* left, float* right, std::uint32_t frames,
                               std::uint32_t sampleRate,
                               const AudioCycle* outputCycle = nullptr) noexcept {
        if (left == nullptr || right == nullptr || sampleRate == 0) return false;
        std::fill_n(left, frames, 0.0F);
        std::fill_n(right, frames, 0.0F);
        liveSampleRate.store(sampleRate, std::memory_order_release);
        if (requestedRuntimeSampleRate.exchange(sampleRate, std::memory_order_acq_rel) !=
            sampleRate) {
            pendingRuntimeSampleRate.store(sampleRate, std::memory_order_release);
        }
        if (frames == 0) {
            if (outputCycle != nullptr) {
                Graph* graph = activeGraph;
                audioCapture.on_output(*outputCycle,
                    graph != nullptr ? graph->engine->frame_position()
                                     : publishedTimeline.load(std::memory_order_relaxed),
                    0, activeRequest.load(std::memory_order_acquire),
                    transportState.load(std::memory_order_acquire) ==
                        LiveTransportSnapshot::State::playing,
                    graph != nullptr && graph->loop.has_value(),
                    auditionProcessActive.load(std::memory_order_acquire),
                    false, true);
            }
            return true;
        }
        const std::size_t currentMeterCount = meterCount.load(std::memory_order_acquire);
        const std::uint64_t blockStart = publishedMonotonic.load(std::memory_order_acquire);
        const std::uint64_t blockEnd = blockStart + frames;
        transportSequence.fetch_add(1, std::memory_order_acq_rel);
        lastBlockFrames.store(frames, std::memory_order_relaxed);
        const std::uint64_t historyWrite =
            callbackHistoryWrites.load(std::memory_order_relaxed);
        callbackFrameHistory[historyWrite % kCallbackHistoryCapacity].store(
            frames, std::memory_order_relaxed);
        callbackHistoryWrites.store(historyWrite + 1U, std::memory_order_release);
        const auto previousState = transportState.load(std::memory_order_acquire);
        const bool transportStopped = processTransportCommands(blockStart);
        adoptGraphIfReady(blockStart);
        tapCapture.refresh(activeGraph, activeRequest);
        const auto state = transportState.load(std::memory_order_acquire);
        const bool playing = state == LiveTransportSnapshot::State::playing;
        const bool monitor = midi.monitorEnabled();
        const bool enteringPause = previousState == LiveTransportSnapshot::State::playing &&
            state == LiveTransportSnapshot::State::paused;
        const bool resuming = previousState != LiveTransportSnapshot::State::playing && playing;
        const bool validGraph = activeGraph != nullptr &&
            activeGraph->engine->sample_rate() == sampleRate &&
            activeGraph->monitorEngine->sample_rate() == sampleRate &&
            frames <= activeGraph->engine->max_frames() &&
            frames <= activeGraph->monitorEngine->max_frames();
        const bool auditionMetersIsolated =
            auditionProcessActive.load(std::memory_order_acquire);
        const std::uint64_t timelineStart = activeGraph != nullptr
            ? activeGraph->engine->frame_position()
            : publishedTimeline.load(std::memory_order_relaxed);
        const std::uint64_t blockLoopPass = loopPass;
        const std::optional<LoopRegion> loop = activeGraph != nullptr
            ? activeGraph->loop : std::optional<LoopRegion>{};
        const MidiBlockContext midiContext{
            activeGraph, blockStart, timelineStart, blockLoopPass,
            loop, playing, monitor, sampleRate};
        midi.rememberTransportBlock(blockStart, blockEnd, timelineStart,
                                    blockLoopPass, loop, playing);
        midi.clearGraphPerformance(activeGraph);
        midi.prepareBlock(midiContext, transportStopped);
        if (enteringPause && activeGraph != nullptr)
            midi.capturePausedLiveChannels(*activeGraph);
        midi.processSourceTransitions(midiContext);
        if (validGraph && enteringPause) {
            activeGraph->monitorEngine->stop(false);
            midi.markControlStateDirtyForTarget(true);
            synchronizeParameters(*activeGraph, false);
            (void)midi.replayActiveMidiNotes(*activeGraph, true, monitor);
        }
        if (validGraph && resuming) {
            synchronizeParameters(*activeGraph, true);
            activeGraph->monitorEngine->stop(false);
            midi.markControlStateDirtyForTarget(true);
            if (midi.appendPausedArrangementAllNotesOff(*activeGraph)) {
                std::fill(activeGraph->pausedLiveChannels.begin(),
                          activeGraph->pausedLiveChannels.end(), 0);
                (void)midi.replayActiveMidiNotes(*activeGraph, false, monitor);
            }
        }

        collectQueuedEvents(blockStart);
        bool rendered = true;
        bool blockHadAudioRender = false;
        std::size_t metronomeTickCount = 0;
        std::size_t midiCursor = 0;
        if (validGraph) {
            auto& performanceEvents = midi.performanceEvents(*activeGraph);
            std::uint32_t offset = 0;
            while (offset < frames) {
                const std::uint64_t cursor = blockStart + offset;
                if (offset != 0) {
                    collectQueuedEvents(cursor);
                    performanceEvents.clear();
                }
                applyDueEvents(cursor, blockEnd);
                midi.applyPendingMidi(cursor, midiCursor, activeGraph, monitor,
                    blockStart, timelineStart, blockLoopPass, loop, playing, sampleRate);
                const std::uint32_t amount =
                    nextSegmentLength(cursor, frames - offset, midiCursor);
                if (amount == 0) continue;

                const bool tailActive = state == LiveTransportSnapshot::State::stopped &&
                    tailRendering.load(std::memory_order_acquire) &&
                    tailFramesLeft.load(std::memory_order_relaxed) != 0;
                const bool keyboardVoiceActive = midi.hasActiveKeyboardMidiNotes();
                const bool keyboardTailActive = midi.keyboardTailActive();
                const bool tapMonitorEngine = !playing && !tailActive;
                ProbeBinding* captureBinding =
                    prepareTapCapture(*activeGraph, tapMonitorEngine);
                const std::uint64_t loopPassSegmentStart = loopPass;
                const bool shouldRender = playing || monitor || tailActive ||
                    keyboardVoiceActive || keyboardTailActive || midi.hasPendingWetLiveState() ||
                    captureBinding != nullptr || pendingParameterApplications != 0 ||
                    livePdcDrainFrames != 0 || !performanceEvents.empty();
                const std::uint32_t liveDelay = tapMonitorEngine
                    ? activeGraph->monitorDelayCompensationFrames
                    : activeGraph->delayCompensationFrames;
                Engine& performanceEngine = playing
                    ? *activeGraph->engine : *activeGraph->monitorEngine;
                const bool performanceEventsAccepted = performanceEvents.empty() ||
                    performanceEngine.has_performance_event_space(performanceEvents);
                const std::span<const PerformanceEvent> eventSpan =
                    performanceEventsAccepted
                        ? std::span<const PerformanceEvent>(performanceEvents)
                        : std::span<const PerformanceEvent>{};
                const bool livePdcInput = liveDelay != 0 &&
                    (!eventSpan.empty() ||
                     (livePdcDrainFrames != 0 &&
                      midi.hasActiveGraphPerformance(*activeGraph, playing)));
                const std::uint64_t timelineSegmentStart = activeGraph->engine->frame_position();
                const std::size_t appliedMidiCount =
                    performanceEventsAccepted ? performanceEvents.size() : 0;
                if (shouldRender) {
                    if (playing) {
                        rendered = activeGraph->engine->render(
                            left + offset, right + offset, amount, eventSpan);
                    } else if (tailActive) {
                        rendered = activeGraph->engine->render_monitor(
                            left + offset, right + offset, amount,
                            std::span<const PerformanceEvent>{});
                        if (rendered) {
                            rendered = activeGraph->monitorEngine->render_monitor(
                                activeGraph->scratchLeft.data(), activeGraph->scratchRight.data(),
                                amount, eventSpan);
                            if (rendered) {
                                for (std::uint32_t i = 0; i < amount; ++i) {
                                    left[offset + i] += activeGraph->scratchLeft[i];
                                    right[offset + i] += activeGraph->scratchRight[i];
                                }
                            }
                        }
                    } else {
                        rendered = activeGraph->monitorEngine->render_monitor(
                            left + offset, right + offset, amount, eventSpan);
                    }
                    if (!playing && (monitor || appliedMidiCount != 0))
                        midi.noteMonitorBlock();
                    const bool appendOverflow = midi.consumePerformanceDropPending();
                    const bool rejectedPerformanceBatch =
                        !performanceEventsAccepted && !performanceEvents.empty();
                    if (rejectedPerformanceBatch)
                        midi.noteDroppedPerformanceEvents(performanceEvents.size());
                    if (appendOverflow || rejectedPerformanceBatch)
                        recoverDroppedLivePerformance(*activeGraph);
                    if (!rendered) break;
                    blockHadAudioRender = true;
                    if (livePdcInput) {
                        livePdcDrainFrames = liveDelay;
                    } else {
                        livePdcDrainFrames -= std::min(livePdcDrainFrames, amount);
                    }
                    if (!playing && midi.keyboardTailActive())
                        midi.updateKeyboardAuditionTail(left + offset, right + offset,
                                                       amount, sampleRate);
                    if (pendingParameterApplications != 0) {
                        parameterEventsApplied.fetch_add(pendingParameterApplications,
                                                         std::memory_order_relaxed);
                        lastParameterAppliedMonotonicFrame.store(cursor, std::memory_order_relaxed);
                        pendingParameterApplications = 0;
                    }
                    if (appliedMidiCount != 0) {
                        midi.noteAppliedEvents(appliedMidiCount, cursor);
                    }
                    if (captureBinding != nullptr)
                        captureProbeBlock(*activeGraph, *captureBinding, tapMonitorEngine,
                            cursor, timelineSegmentStart, loopPassSegmentStart, playing, amount);
                    if (playing)
                        loopPass += loopWrapCount(timelineSegmentStart, amount, loop);
                    Engine& tapEngine = tapMonitorEngine
                        ? *activeGraph->monitorEngine : *activeGraph->engine;
                    const bool wetTailMonitorEngine = !playing;
                    Engine& wetTailEngine = wetTailMonitorEngine
                        ? *activeGraph->monitorEngine : *activeGraph->engine;
                    midi.updateWetLiveTailState(*activeGraph, wetTailEngine,
                        wetTailMonitorEngine, amount, playing);
                    for (const MeterBinding& binding : activeGraph->meters) {
                        const TapHandle tap = tapMonitorEngine ? binding.monitorTap : binding.tap;
                        if (tap && !auditionMetersIsolated &&
                            !auditionProcessActive.load(std::memory_order_acquire))
                            publishMeter(binding.meter, tapEngine.tap_buffer(tap));
                    }
                    for (const TapBinding& binding : activeGraph->taps) {
                        const TapHandle tap = tapMonitorEngine ? binding.monitorTap : binding.tap;
                        if (binding.record != nullptr && tap)
                            publishTap(*binding.record, tapEngine.tap_buffer(tap),
                                       timelineSegmentStart,
                                       activeGraph->delayCompensationFrames);
                    }
                    if (tailActive) {
                        std::uint64_t remaining = tailFramesLeft.load(std::memory_order_relaxed);
                        remaining = remaining > amount ? remaining - amount : 0;
                        tailFramesLeft.store(remaining, std::memory_order_relaxed);
                        if (remaining == 0) tailRendering.store(false, std::memory_order_release);
                    }
                }
                performanceEvents.clear();
                offset += amount;
            }
            if (midi.consumePerformanceDropPending())
                recoverDroppedLivePerformance(*activeGraph);
            if (rendered) {
                publishedTimeline.store(activeGraph->engine->frame_position(), std::memory_order_relaxed);
                publishedLoopPass.store(loopPass, std::memory_order_relaxed);
                updateSnapshots(*activeGraph, !playing);
            }
        } else {
            if (activeGraph != nullptr) renderFailures.fetch_add(1, std::memory_order_relaxed);
            collectQueuedEvents(blockStart);
            midi.applyPendingMidi(blockEnd - 1U, midiCursor, nullptr, false,
                blockStart, timelineStart, blockLoopPass, loop, playing, sampleRate);
            if (activeGraph != nullptr && midi.consumePerformanceDropPending())
                recoverDroppedLivePerformance(*activeGraph);
        }
        if (!metronomeEnabled.load(std::memory_order_acquire) || !playing) {
            metronomeRemaining = 0;
        } else if (rendered && validGraph) {
            metronomeTickCount = buildMetronomeTicks(
                *activeGraph, timelineStart, frames, loop, activeGraph->metronomeTicks);
            mixMetronome(left, right, frames,
                std::span<const MetronomeTick>(
                    activeGraph->metronomeTicks.data(), metronomeTickCount),
                sampleRate);
        }
        const bool auditionProcessed = rendered &&
            applyAudition(activeGraph, left, right, frames);
        if (rendered && activeGraph != nullptr &&
            activeGraph->masterMeter != std::numeric_limits<std::uint32_t>::max() &&
            frames <= activeGraph->auditionMix.size()) {
            if (!auditionProcessed)
                for (std::uint32_t i = 0; i < frames; ++i)
                    activeGraph->auditionMix[i] = {left[i], right[i]};
            publishMeter(activeGraph->masterMeter,
                std::span<const Stereo>(activeGraph->auditionMix.data(), frames));
        }
        const bool hideUnderlyingMeters = auditionMetersIsolated ||
            auditionProcessed || auditionProcessActive.load(std::memory_order_acquire);
        const bool publishedMaster = rendered && activeGraph != nullptr &&
            activeGraph->masterMeter != std::numeric_limits<std::uint32_t>::max() &&
            frames <= activeGraph->auditionMix.size();
        for (std::size_t i = 0; i < currentMeterCount; ++i) {
            const bool isMaster = activeGraph != nullptr &&
                i == activeGraph->masterMeter;
            if ((hideUnderlyingMeters && !isMaster) ||
                (!blockHadAudioRender && !(isMaster && publishedMaster)) ||
                (activeGraph == nullptr || i >= activeGraph->activeMeterSlots.size() ||
                 !activeGraph->activeMeterSlots[i]))
                publishMeter(static_cast<std::uint32_t>(i), std::span<const Stereo>{});
        }
        midi.finishBlock(midiContext, midiCursor);
        if (!rendered) {
            std::fill_n(left, frames, 0.0F);
            std::fill_n(right, frames, 0.0F);
            renderFailures.fetch_add(1, std::memory_order_relaxed);
            for (std::size_t i = 0; i < currentMeterCount; ++i)
                publishMeter(static_cast<std::uint32_t>(i), std::span<const Stereo>{});
        }
        publishedLoopPass.store(loopPass, std::memory_order_relaxed);
        publishedMonotonic.store(blockEnd, std::memory_order_relaxed);
        transportSequence.fetch_add(1, std::memory_order_release);
        renderedCallbacks.fetch_add(1, std::memory_order_relaxed);
        renderedFrames.fetch_add(frames, std::memory_order_relaxed);
        if (outputCycle != nullptr) {
            audioCapture.on_output(
                *outputCycle, timelineStart, frames,
                activeRequest.load(std::memory_order_acquire),
                playing, loop.has_value(),
                auditionMetersIsolated || auditionProcessed ||
                    auditionProcessActive.load(std::memory_order_acquire),
                validGraph, rendered);
        }
        return rendered;
    }

    [[nodiscard]] bool validParameterValue(const LiveParameterTarget& target,
                                           double value) const noexcept {
        if (!std::isfinite(value)) return false;
        try {
            std::shared_ptr<const LiveCommittedSnapshot> snapshot;
            {
                std::lock_guard lock(workerMutex);
                snapshot = latestSnapshot;
            }
            if (!snapshot || snapshot->branch != target.branch) return false;
            const Device* device = findDevice(*snapshot->project, target.address.deviceId);
            if (device == nullptr) return false;
            const ParamSpec* spec = findParameterSpec(device->kind, target.address.key);
            if (parameterRequiresGraphRebuild(device->kind, target.address.key) ||
                value < spec->min || value > spec->max) return false;
            if (spec->valueType != ParamValueType::continuous && std::floor(value) != value) return false;
            return true;
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] bool queueGesture(const LiveParameterGesture& gesture,
                                    LiveGesturePhase phase,
                                    bool commitHandoff = false) noexcept {
        if (!validParameterValue(gesture.target, gesture.value)) return false;
        const std::uint32_t slot = findTarget(gesture.target, true);
        if (slot == std::numeric_limits<std::uint32_t>::max() || !std::isfinite(gesture.value)) return false;
        TargetRecord& target = targets[slot];
        if (!target.acceptsLiveWrites.load(std::memory_order_acquire)) return false;
        const std::uint64_t generation = target.generation.load(std::memory_order_acquire);
        if (phase == LiveGesturePhase::begin) {
            if (gesture.generation < generation) return false;
            if (gesture.generation > generation)
                target.generation.store(gesture.generation, std::memory_order_release);
            bool expected = false;
            if (!target.gestureActive.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;
        } else {
            if (gesture.generation != generation || !target.gestureActive.load(std::memory_order_acquire)) return false;
        }
        ParameterEvent event{slot, gesture.generation, gesture.frame, gesture.value, phase, true,
                             eventSequence.fetch_add(1, std::memory_order_relaxed)};
        event.commitHandoff = commitHandoff;
        if (!manualQueue.push(event)) {
            droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
            if (phase == LiveGesturePhase::begin) target.gestureActive.store(false, std::memory_order_release);
            return false;
        }
        if (phase == LiveGesturePhase::cancel || phase == LiveGesturePhase::end) {
            target.hasManualValue.store(false, std::memory_order_release);
        } else {
            target.manualValue.store(gesture.value, std::memory_order_relaxed);
            target.hasManualValue.store(true, std::memory_order_release);
        }
        if (phase == LiveGesturePhase::end || phase == LiveGesturePhase::cancel)
            target.gestureActive.store(false, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool latestSnapshotHasFaderValue(
        const LiveTrackFaderGesture& gesture) const noexcept {
        try {
            std::shared_ptr<const LiveCommittedSnapshot> snapshot;
            {
                std::lock_guard lock(workerMutex);
                snapshot = latestSnapshot;
            }
            if (!snapshot || !snapshot->project ||
                snapshot->project->id != gesture.projectId ||
                snapshot->branch != gesture.branch) return false;
            for (const Track& track : snapshot->project->tracks)
                if (track.id == gesture.trackId) return track.faderDb == gesture.value;
        } catch (...) {
        }
        return false;
    }

    [[nodiscard]] bool queueTrackFaderGesture(
        const LiveTrackFaderGesture& gesture, LiveGesturePhase phase) noexcept {
        if (gesture.projectId.empty() || gesture.branch.empty() ||
            gesture.revision.empty() || gesture.trackId.empty() ||
            gesture.generation == 0 || !std::isfinite(gesture.value)) return false;
        const std::uint64_t projectHash = hashText(gesture.projectId);
        const std::uint64_t branchId = branchHash(gesture.branch);
        const std::uint64_t revisionHash = hashText(gesture.revision);
        const bool activeProjectMatches =
            activeProjectHash.load(std::memory_order_acquire) == projectHash;
        const bool activeBranchMatches =
            activeBranchId.load(std::memory_order_acquire) == branchId;
        const bool activeRevisionMatches =
            activeRevisionHash.load(std::memory_order_acquire) == revisionHash;
        const bool latestMatches =
            latestProjectHash.load(std::memory_order_acquire) == projectHash &&
            latestBranchHash.load(std::memory_order_acquire) == branchId &&
            latestRevisionHash.load(std::memory_order_acquire) == revisionHash;
        if (phase == LiveGesturePhase::begin) {
            if (!activeProjectMatches || !activeBranchMatches ||
                !activeRevisionMatches || !latestMatches) return false;
        } else if (!activeProjectMatches || !activeBranchMatches) {
            return false;
        }

        const LiveParameterTarget targetKey{
            gesture.branch, ParameterAddress{gesture.trackId, "fader_db"}};
        const std::uint32_t slot = findTarget(targetKey, true, false);
        if (slot == std::numeric_limits<std::uint32_t>::max()) return false;
        TargetRecord& target = targets[slot];
        if (!target.registered.load(std::memory_order_acquire) ||
            !target.acceptsLiveWrites.load(std::memory_order_acquire)) return false;
        const std::uint64_t currentGeneration =
            target.generation.load(std::memory_order_acquire);
        if (phase == LiveGesturePhase::cancel &&
            gesture.generation == currentGeneration &&
            !target.gestureActive.load(std::memory_order_acquire) &&
            target.gestureProjectHash.load(std::memory_order_acquire) == projectHash &&
            target.gestureRevisionHash.load(std::memory_order_acquire) == revisionHash &&
            activeProjectHash.load(std::memory_order_acquire) == projectHash &&
            activeBranchId.load(std::memory_order_acquire) == branchId)
            return true;
        if (phase == LiveGesturePhase::end &&
            gesture.generation == currentGeneration &&
            !target.gestureActive.load(std::memory_order_acquire) &&
            activeRevisionHash.load(std::memory_order_acquire) ==
                latestRevisionHash.load(std::memory_order_acquire) &&
            activeProjectHash.load(std::memory_order_acquire) == projectHash &&
            activeBranchId.load(std::memory_order_acquire) == branchId &&
            latestSnapshotHasFaderValue(gesture))
            return true;
        if (phase == LiveGesturePhase::begin) {
            if (gesture.generation < currentGeneration) return false;
            const bool alreadyActive = target.gestureActive.load(std::memory_order_acquire);
            if (alreadyActive) return false;
            target.gestureProjectHash.store(projectHash, std::memory_order_relaxed);
            target.gestureRevisionHash.store(revisionHash, std::memory_order_relaxed);
            if (gesture.generation > currentGeneration)
                target.generation.store(gesture.generation, std::memory_order_release);
            bool expected = false;
            if (!target.gestureActive.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel)) return false;
            if (activeProjectHash.load(std::memory_order_acquire) != projectHash ||
                activeBranchId.load(std::memory_order_acquire) != branchId ||
                activeRevisionHash.load(std::memory_order_acquire) != revisionHash) {
                target.gestureActive.store(false, std::memory_order_release);
                return false;
            }
        } else {
            if (gesture.generation != currentGeneration ||
                !target.gestureActive.load(std::memory_order_acquire) ||
                target.gestureProjectHash.load(std::memory_order_acquire) != projectHash ||
                target.gestureRevisionHash.load(std::memory_order_acquire) != revisionHash)
                return false;
            if (phase == LiveGesturePhase::change && !latestMatches) return false;
            if (phase == LiveGesturePhase::end && !activeRevisionMatches) {
                if (!latestSnapshotHasFaderValue(gesture) ||
                    latestRevisionHash.load(std::memory_order_acquire) == 0) return false;
            }
        }

        std::uint64_t committedRevisionHash = 0;
        if (phase == LiveGesturePhase::end) {
            if (latestSnapshotHasFaderValue(gesture)) {
                committedRevisionHash =
                    latestRevisionHash.load(std::memory_order_acquire);
            } else if (!activeRevisionMatches) {
                return false;
            }
        }
        const double oldManualValue = target.manualValue.load(std::memory_order_relaxed);
        const bool oldHasManual = target.hasManualValue.load(std::memory_order_acquire);
        if (phase == LiveGesturePhase::cancel || phase == LiveGesturePhase::end) {
            target.hasManualValue.store(false, std::memory_order_release);
        } else {
            target.manualValue.store(gesture.value, std::memory_order_relaxed);
            target.hasManualValue.store(true, std::memory_order_release);
        }
        ParameterEvent event;
        event.target = slot;
        event.generation = gesture.generation;
        event.frame = gesture.frame;
        event.value = gesture.value;
        event.phase = phase;
        event.manual = true;
        event.order = eventSequence.fetch_add(1, std::memory_order_relaxed);
        event.projectHash = projectHash;
        event.logicalBranchHash = branchId;
        event.revisionHash = revisionHash;
        event.committedRevisionHash = committedRevisionHash;
        event.trackFader = true;
        if (!manualQueue.push(event)) {
            target.manualValue.store(oldManualValue, std::memory_order_relaxed);
            target.hasManualValue.store(oldHasManual, std::memory_order_release);
            if (phase == LiveGesturePhase::begin)
                target.gestureActive.store(false, std::memory_order_release);
            droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (phase == LiveGesturePhase::cancel || phase == LiveGesturePhase::end)
            target.gestureActive.store(false, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool submitAgent(const LiveParameterGesture& event) noexcept {
        if (!validParameterValue(event.target, event.value)) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const std::uint32_t slot = findTarget(event.target, true);
        if (slot == std::numeric_limits<std::uint32_t>::max()) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        TargetRecord& target = targets[slot];
        if (!target.acceptsLiveWrites.load(std::memory_order_acquire)) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (event.generation != target.generation.load(std::memory_order_acquire) ||
            target.gestureActive.load(std::memory_order_acquire)) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ParameterEvent queued{slot, event.generation, event.frame, event.value,
                              LiveGesturePhase::change, false,
                              eventSequence.fetch_add(1, std::memory_order_relaxed)};
        queued.valueEpoch = target.valueEpoch.load(std::memory_order_acquire);
        if (!agentQueue.push(queued)) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    [[nodiscard]] bool invalidate(const LiveParameterTarget& target, std::uint64_t generation) noexcept {
        const std::uint32_t slot = findTarget(target, true);
        if (slot == std::numeric_limits<std::uint32_t>::max()) return false;
        TargetRecord& record = targets[slot];
        std::uint64_t current = record.generation.load(std::memory_order_acquire);
        while (generation > current) {
            if (record.generation.compare_exchange_weak(current, generation,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                record.gestureActive.store(false, std::memory_order_release);
                record.hasManualValue.store(false, std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::uint64_t generation(const LiveParameterTarget& target) const noexcept {
        const std::uint32_t slot = const_cast<Impl*>(this)->findTarget(target, false);
        if (slot == std::numeric_limits<std::uint32_t>::max()) return 0;
        return targets[slot].generation.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool transportCommand(TransportCommand command) noexcept {
        return transportQueue.push(command);
    }

    [[nodiscard]] bool enqueueMidiInput(const MidiInputEvent& event,
                                        std::uint32_t routeSlot,
                                        std::uint64_t keyGeneration,
                                        bool keyboard,
                                        bool callbackOrigin = false) noexcept {
        return midi.enqueueMidiInput(event, routeSlot, keyGeneration,
                                     keyboard, callbackOrigin);
    }

    [[nodiscard]] bool submitMidiInput(const MidiInputEvent& event,
                                       bool callbackOrigin = false) noexcept {
        return enqueueMidiInput(event, midi.activeTrackSlot(), 0, false,
                                callbackOrigin);
    }

    [[nodiscard]] bool submitKeyboardNote(std::string_view trackId, std::uint8_t pitch,
                                          std::uint8_t velocity, bool pressed) noexcept {
        if (trackId.empty() || pitch > 127 || velocity > 127 || (pressed && velocity == 0))
            return false;
        try {
            std::shared_ptr<const LiveCommittedSnapshot> snapshot;
            {
                std::lock_guard lock(workerMutex);
                snapshot = latestSnapshot;
            }
            if (!snapshot) return false;
            const Track* track = findTrack(*snapshot->project, trackId);
            if (track == nullptr || track->kind != TrackKind::instrument) return false;
            const std::uint32_t route = midi.findTrackSlot(trackId, true);
            if (route == std::numeric_limits<std::uint32_t>::max() ||
                !midi.routeAllowed(route) || midi.takeRequestedForOtherTrack(route))
                return false;
            const std::uint64_t frame = publishedMonotonic.load(std::memory_order_acquire);
            MidiInputEvent event;
            event.cycleStartFrame = frame;
            event.sourceFrame = frame;
            event.sourceSequence = midi.nextKeyboardSequence();
            event.frameOffset = 0;
            const std::uint32_t outputRate = liveSampleRate.load(std::memory_order_acquire);
            event.sourceSampleRate = outputRate != 0 ? outputRate : snapshot->project->sampleRate;
            event.sourceClockId = std::numeric_limits<std::uint32_t>::max();
            event.sourceSlot = liveKeyboardSourceSlot;
            event.kind = pressed ? MidiInputKind::noteOn : MidiInputKind::noteOff;
            event.channel = 0;
            event.data1 = pitch;
            event.data2 = pressed ? velocity : 0;
            return enqueueMidiInput(event, route, midi.keyboardGeneration(), true);
        } catch (...) {
            midi.noteRejectedInput();
            return false;
        }
    }

    [[nodiscard]] bool releaseKeyboardNotes() noexcept {
        return midi.releaseKeyboardNotes();
    }

    [[nodiscard]] bool setActiveInputTrack(std::string_view trackId) {
        if (trackId.empty() || midi.takeRequested()) return false;
        std::shared_ptr<const LiveCommittedSnapshot> snapshot;
        {
            std::lock_guard lock(workerMutex);
            snapshot = latestSnapshot;
        }
        if (!snapshot) return false;
        const Track* track = findTrack(*snapshot->project, trackId);
        if (track == nullptr || track->kind != TrackKind::instrument) return false;
        const std::uint32_t slot = midi.findTrackSlot(trackId, true);
        if (slot == std::numeric_limits<std::uint32_t>::max() ||
            !midi.routeAllowed(slot)) return false;
        midi.setActiveTrackSlot(slot);
        return true;
    }

    [[nodiscard]] bool disconnectMidiSource(std::uint32_t sourceSlot) noexcept {
        return midi.disconnectSource(sourceSlot);
    }

    [[nodiscard]] bool beginTake(std::uint64_t takeId) noexcept {
        return midi.beginTake(takeId);
    }

    [[nodiscard]] bool endTake(std::uint64_t takeId) noexcept {
        return midi.endTake(takeId);
    }

    [[nodiscard]] bool finalizeInterruptedTake(std::uint64_t takeId) noexcept {
        if (takeId == 0) return false;
        std::uint64_t endFrame = 0;
        std::uint64_t timelineFrame = 0;
        std::uint64_t endLoopPass = 0;
        LiveTransportSnapshot::State state = LiveTransportSnapshot::State::stopped;
        for (;;) {
            const std::uint64_t before = transportSequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            endFrame = publishedMonotonic.load(std::memory_order_relaxed);
            timelineFrame = publishedTimeline.load(std::memory_order_relaxed);
            endLoopPass = publishedLoopPass.load(std::memory_order_relaxed);
            state = transportState.load(std::memory_order_relaxed);
            const std::uint64_t after = transportSequence.load(std::memory_order_acquire);
            if (before == after) break;
        }
        const std::optional<LoopRegion> loop = activeGraph != nullptr
            ? activeGraph->loop : std::optional<LoopRegion>{};
        const std::uint32_t sampleRate = liveSampleRate.load(std::memory_order_acquire);
        const MidiBlockContext context{
            activeGraph, endFrame, timelineFrame, endLoopPass, loop,
            state == LiveTransportSnapshot::State::playing, false, sampleRate};
        if (!midi.beginInterruptedTake(takeId, context)) return false;
        midi.drainInterruptedTake(context);
        livePdcDrainFrames = 0;
        if (activeGraph != nullptr) {
            midi.clearGraphPerformance(activeGraph);
            activeGraph->engine->stop(false);
            activeGraph->monitorEngine->stop(false);
        }
        return midi.finishInterruptedTake(takeId, context);
    }

    [[nodiscard]] bool pollTakeCapture(LiveTakeCaptureEvent& event) noexcept {
        return midi.pollTakeCapture(event);
    }

    [[nodiscard]] std::optional<LiveTapSnapshot> tapSnapshot(std::string_view nodeId) const {
        TapRecord* record = nullptr;
        {
            std::lock_guard lock(registryMutex);
            const auto it = tapLookup.find(std::string(nodeId));
            if (it == tapLookup.end()) return std::nullopt;
            record = it->second;
        }
        for (unsigned int attempt = 0; attempt < 3; ++attempt) {
            const std::uint64_t before = record->sequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0U) continue;
            if (!record->valid.load(std::memory_order_relaxed)) {
                if (record->sequence.load(std::memory_order_acquire) == before)
                    return std::nullopt;
                continue;
            }
            const std::uint32_t count = record->frames.load(std::memory_order_relaxed);
            LiveTapSnapshot snapshot;
            snapshot.nodeId = record->nodeId;
            snapshot.firstFrame = record->firstFrame.load(std::memory_order_relaxed);
            snapshot.delayCompensationFrames =
                record->delayCompensationFrames.load(std::memory_order_relaxed);
            snapshot.samples.resize(count);
            for (std::uint32_t i = 0; i < count; ++i)
                snapshot.samples[i] = {record->left[i].load(std::memory_order_relaxed),
                                       record->right[i].load(std::memory_order_relaxed)};
            if (record->sequence.load(std::memory_order_acquire) == before) return snapshot;
        }
        return std::nullopt;
    }

    [[nodiscard]] LiveGraphStatus graphStatus() const {
        LiveGraphStatus result;
        result.compiling = compiling.load(std::memory_order_acquire);
        result.request = desiredRequest.load(std::memory_order_acquire);
        result.activeRequest = activeRequest.load(std::memory_order_acquire);
        result.delayCompensationFrames =
            activeGraphDelayCompensationFrames.load(std::memory_order_acquire);
        result.renderingOriginalSources =
            activeGraphRenderingOriginalSources.load(std::memory_order_acquire);
        std::lock_guard lock(statusMutex);
        if (const auto it = requestNames.find(result.request); it != requestNames.end()) {
            result.requestedProjectId = it->second.projectId;
            result.requestedBranch = it->second.branch;
            result.requestedRevision = it->second.revision;
        }
        if (const auto it = requestNames.find(result.activeRequest); it != requestNames.end()) {
            result.activeProjectId = it->second.projectId;
            result.activeBranch = it->second.branch;
            result.activeRevision = it->second.revision;
        }
        result.error = lastError;
        if (result.error.empty() && failedRequest.load(std::memory_order_acquire) == result.request)
            result.error = "live committed parameter update was rejected";
        return result;
    }
    [[nodiscard]] std::vector<LiveProbeDescriptor> probeDescriptors() const {
        const std::uint64_t active = activeRequest.load(std::memory_order_acquire);
        std::lock_guard lock(statusMutex);
        if (const auto it = requestNames.find(active); it != requestNames.end())
            return it->second.probes;
        return {};
    }
    [[nodiscard]] LiveTapContext activeLiveTapContext() const {
        LiveTapContext context;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const std::uint64_t before = activeRequest.load(std::memory_order_acquire);
            context.graph = graphStatus();
            context.transport = transportSnapshot();
            const std::uint64_t after = activeRequest.load(std::memory_order_acquire);
            if (before == after && context.graph.activeRequest == after) break;
        }
        {
            std::lock_guard statusLock(statusMutex);
            if (const auto active = requestNames.find(context.graph.activeRequest);
                active != requestNames.end())
                context.transport.loop = active->second.loop;
        }
        const std::uint64_t branch = branchHash(context.graph.activeBranch);
        std::lock_guard lock(registryMutex);
        const std::size_t count = targetCount.load(std::memory_order_acquire);
        context.activeOverrides.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const TargetRecord& target = targets[i];
            if (!target.registered.load(std::memory_order_acquire) ||
                target.branchId != branch ||
                target.trackFaderTarget.load(std::memory_order_acquire) ||
                !target.hasManualValue.load(std::memory_order_acquire)) continue;
            context.activeOverrides.push_back({target.target,
                target.generation.load(std::memory_order_acquire),
                target.manualValue.load(std::memory_order_relaxed)});
        }
        return context;
    }
    [[nodiscard]] bool beginLiveTapCapture(const LiveTapCaptureRequest& request,
                                           std::uint64_t& captureId) {
        captureId = 0;
        if (!TapCaptureOwner::validRequest(request)) return false;
        const LiveGraphStatus status = graphStatus();
        if (status.compiling || status.activeRequest == 0 ||
            status.activeRequest != status.request ||
            status.activeProjectId != request.expectedProjectId ||
            status.activeBranch != request.expectedBranch ||
            status.activeRevision != request.expectedRevision) return false;
        const std::uint32_t sampleRate = activeGraphSampleRate.load(std::memory_order_acquire);
        if (sampleRate == 0) return false;
        const std::vector<LiveProbeDescriptor> descriptors = probeDescriptors();
        const bool predeclared = std::any_of(descriptors.begin(), descriptors.end(),
            [&](const LiveProbeDescriptor& descriptor) {
                return descriptor.sourceId == request.sourceId;
            });
        return tapCapture.begin(
            request, sampleRate,
            activeGraphDelayCompensationFrames.load(std::memory_order_acquire),
            status.activeRequest, predeclared, [&]() -> std::optional<std::uint64_t> {
                std::lock_guard workerLock(workerMutex);
                if (!latestSnapshot || latestSnapshot->project->id != request.expectedProjectId ||
                    latestSnapshot->branch != request.expectedBranch ||
                    latestSnapshot->revision != request.expectedRevision ||
                    activeRequest.load(std::memory_order_acquire) != status.activeRequest ||
                    desiredRequest.load(std::memory_order_acquire) != status.activeRequest ||
                    compiling.load(std::memory_order_acquire)) return std::nullopt;
                const bool sourceAlreadyRequested = std::find(
                    requestedProbeSources.begin(), requestedProbeSources.end(), request.sourceId) !=
                    requestedProbeSources.end();
                if (!sourceAlreadyRequested) requestedProbeSources.push_back(request.sourceId);
                if (!predeclared && !queueBuildLocked(std::nullopt, std::nullopt, true)) {
                    if (!sourceAlreadyRequested)
                        requestedProbeSources.erase(std::remove(requestedProbeSources.begin(),
                            requestedProbeSources.end(), request.sourceId),
                            requestedProbeSources.end());
                    return std::nullopt;
                }
                return predeclared ? status.activeRequest
                                   : desiredRequest.load(std::memory_order_acquire);
            }, captureId);
    }
    [[nodiscard]] bool cancelLiveTapCapture(std::uint64_t captureId) noexcept {
        return tapCapture.cancel(captureId);
    }

    [[nodiscard]] bool releaseLiveTapCapture(std::uint64_t captureId) noexcept {
        return tapCapture.release(captureId, [&](const std::string& sourceId) {
            std::lock_guard workerLock(workerMutex);
            requestedProbeSources.erase(std::remove(requestedProbeSources.begin(),
                requestedProbeSources.end(), sourceId), requestedProbeSources.end());
        });
    }

    [[nodiscard]] bool readLiveTapCapture(std::uint64_t captureId, std::uint64_t offset,
                                          std::uint32_t limit,
                                          LiveTapCapturePage& page) const {
        return tapCapture.read(
            captureId, offset, limit, page, [this] { return graphStatus(); },
            [this](const CapturedOverrideValue* overrides, std::size_t overrideCount,
                   auto& activeOverrides) {
                std::lock_guard registryLock(registryMutex);
                const std::size_t targetsAvailable = targetCount.load(std::memory_order_acquire);
                for (std::size_t i = 0; i < overrideCount; ++i) {
                    const CapturedOverrideValue& value = overrides[i];
                    if (value.target >= targetsAvailable) continue;
                    activeOverrides.push_back(
                        {targets[value.target].target, value.generation, value.value});
                }
            });
    }


    [[nodiscard]] std::vector<LiveParameterSnapshot> parameterSnapshots() const {
        std::vector<LiveParameterSnapshot> result;
        std::lock_guard lock(registryMutex);
        const std::size_t count = targetCount.load(std::memory_order_acquire);
        std::size_t visibleCount = 0;
        for (std::size_t i = 0; i < count; ++i)
            if (targets[i].registered.load(std::memory_order_acquire) &&
                targets[i].visible.load(std::memory_order_acquire)) ++visibleCount;
        result.reserve(visibleCount);
        for (std::size_t i = 0; i < count; ++i) {
            const TargetRecord& target = targets[i];
            if (!target.registered.load(std::memory_order_acquire) ||
                !target.visible.load(std::memory_order_acquire)) continue;
            LiveParameterSnapshot snapshot;
            snapshot.target = target.target;
            snapshot.generation = target.generation.load(std::memory_order_acquire);
            snapshot.baseValue = target.baseValue.load(std::memory_order_relaxed);
            snapshot.effectiveValue = target.effectiveValue.load(std::memory_order_relaxed);
            snapshot.manualGestureActive = target.gestureActive.load(std::memory_order_acquire);
            const std::uint32_t sourceCount = std::min<std::uint32_t>(
                target.activeSourceCount.load(std::memory_order_acquire),
                static_cast<std::uint32_t>(kMaxSourcesPerParameter));
            snapshot.modulationSources.reserve(sourceCount);
            for (std::uint32_t sourceIndex = 0; sourceIndex < sourceCount; ++sourceIndex) {
                SourceValueRecord* source = target.activeSources[sourceIndex].load(std::memory_order_relaxed);
                if (source != nullptr)
                    snapshot.modulationSources.push_back({source->sourceDeviceId, source->sourcePort,
                        source->value.load(std::memory_order_relaxed)});
            }
            result.push_back(std::move(snapshot));
        }
        return result;
    }

    [[nodiscard]] std::vector<LiveTrackMeter> trackMeters() const {
        std::vector<LiveTrackMeter> result;
        std::lock_guard lock(registryMutex);
        const std::size_t count = meterCount.load(std::memory_order_acquire);
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const MeterRecord& meter = meters[i];
            result.push_back({meter.trackId,
                meter.peakLeft.load(std::memory_order_relaxed),
                meter.peakRight.load(std::memory_order_relaxed),
                meter.rmsLeft.load(std::memory_order_relaxed),
                meter.rmsRight.load(std::memory_order_relaxed)});
        }
        return result;
    }
};

LiveRuntime::LiveRuntime() : impl_(std::make_unique<Impl>(this)) {}
LiveRuntime::~LiveRuntime() = default;

bool LiveRuntime::publish_committed_snapshot(LiveCommittedSnapshot snapshot) {
    return impl_->publish(std::move(snapshot));
}

void LiveRuntime::cancel_pending_compile() noexcept {
    std::lock_guard lock(impl_->workerMutex);
    const std::uint64_t id = ++impl_->nextRequest;
    impl_->desiredRequest.store(id, std::memory_order_release);
    impl_->failedRequest.store(id, std::memory_order_release);
    impl_->requestedBranchId.store(impl_->activeBranchId.load(std::memory_order_acquire),
                                   std::memory_order_release);
    impl_->queuedBuild.reset();
    impl_->pendingSeekRequest.store(0, std::memory_order_release);
    impl_->pendingSeekFrame.store(0, std::memory_order_relaxed);
    impl_->pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
    impl_->playAfterPreparedSeek.store(false, std::memory_order_release);
    impl_->compiling.store(false, std::memory_order_release);
}

bool LiveRuntime::parameter_gesture_begin(const LiveParameterGesture& gesture) noexcept {
    return impl_->queueGesture(gesture, LiveGesturePhase::begin);
}
bool LiveRuntime::parameter_gesture_change(const LiveParameterGesture& gesture) noexcept {
    return impl_->queueGesture(gesture, LiveGesturePhase::change);
}
bool LiveRuntime::parameter_gesture_cancel(const LiveParameterGesture& gesture) noexcept {
    return impl_->queueGesture(gesture, LiveGesturePhase::cancel);
}
bool LiveRuntime::parameter_gesture_end(const LiveParameterGesture& gesture) noexcept {
    return impl_->queueGesture(gesture, LiveGesturePhase::end);
}
bool LiveRuntime::parameter_gesture_end_committed(
    const LiveParameterGesture& gesture) noexcept {
    return impl_->queueGesture(gesture, LiveGesturePhase::end, true);
}
bool LiveRuntime::track_fader_gesture_begin(
    const LiveTrackFaderGesture& gesture) noexcept {
    return impl_->queueTrackFaderGesture(gesture, LiveGesturePhase::begin);
}
bool LiveRuntime::track_fader_gesture_change(
    const LiveTrackFaderGesture& gesture) noexcept {
    return impl_->queueTrackFaderGesture(gesture, LiveGesturePhase::change);
}
bool LiveRuntime::track_fader_gesture_cancel(
    const LiveTrackFaderGesture& gesture) noexcept {
    return impl_->queueTrackFaderGesture(gesture, LiveGesturePhase::cancel);
}
bool LiveRuntime::track_fader_gesture_end(
    const LiveTrackFaderGesture& gesture) noexcept {
    return impl_->queueTrackFaderGesture(gesture, LiveGesturePhase::end);
}
bool LiveRuntime::submit_agent_parameter(const LiveParameterGesture& event) noexcept {
    return impl_->submitAgent(event);
}
bool LiveRuntime::invalidate_agent_target(const LiveParameterTarget& target,
                                          std::uint64_t generation) noexcept {
    return impl_->invalidate(target, generation);
}
std::uint64_t LiveRuntime::target_generation(const LiveParameterTarget& target) const noexcept {
    return impl_->generation(target);
}

bool LiveRuntime::set_active_input_track(std::string_view trackId) {
    return impl_->setActiveInputTrack(trackId);
}
bool LiveRuntime::submit_midi_input(const MidiInputEvent& event) noexcept {
    return impl_->submitMidiInput(event);
}
bool LiveRuntime::submit_keyboard_note(std::string_view trackId, std::uint8_t pitch,
                                      std::uint8_t velocity, bool pressed) noexcept {
    return impl_->submitKeyboardNote(trackId, pitch, velocity, pressed);
}
bool LiveRuntime::release_keyboard_notes() noexcept {
    return impl_->releaseKeyboardNotes();
}
bool LiveRuntime::midi_input_callback(void* context, const MidiInputEvent& event) noexcept {
    return context != nullptr &&
        static_cast<LiveRuntime*>(context)->impl_->submitMidiInput(event, true);
}
bool LiveRuntime::disconnect_midi_source(std::uint32_t sourceSlot) noexcept {
    return impl_->disconnectMidiSource(sourceSlot);
}
bool LiveRuntime::set_midi_monitor_enabled(bool enabled) noexcept {
    impl_->midi.setMonitorEnabled(enabled);
    return true;
}
bool LiveRuntime::set_metronome_enabled(bool enabled) noexcept {
    impl_->metronomeEnabled.store(enabled, std::memory_order_release);
    return true;
}

bool LiveRuntime::start_audition(LiveAuditionGroup group, std::uint64_t startFrame,
                                 std::size_t member, bool repeat,
                                 std::uint32_t crossfadeMs) {
    return impl_->startAudition(std::move(group), startFrame, member, repeat, crossfadeMs);
}
bool LiveRuntime::select_audition_member(std::size_t member) noexcept {
    return impl_->selectAuditionMember(member);
}
bool LiveRuntime::select_next_audition_member() noexcept {
    return impl_->selectNextAuditionMember();
}
bool LiveRuntime::set_audition_matching(bool enabled) noexcept {
    return impl_->setAuditionMatching(enabled);
}
bool LiveRuntime::set_audition_repeat(bool enabled) noexcept {
    return impl_->setAuditionRepeat(enabled);
}
bool LiveRuntime::set_audition_paused(bool paused) noexcept {
    return impl_->setAuditionPaused(paused);
}
bool LiveRuntime::stop_audition() noexcept { return impl_->stopAudition(); }
LiveAuditionStatus LiveRuntime::audition_status() const { return impl_->auditionStatus(); }
bool LiveRuntime::begin_take(std::uint64_t takeId) noexcept {
    return impl_->beginTake(takeId);
}
bool LiveRuntime::end_take(std::uint64_t takeId) noexcept {
    return impl_->endTake(takeId);
}
bool LiveRuntime::finalize_interrupted_take(std::uint64_t takeId) noexcept {
    return impl_->finalizeInterruptedTake(takeId);
}
bool LiveRuntime::poll_take_capture(LiveTakeCaptureEvent& event) noexcept {
    return impl_->pollTakeCapture(event);
}

bool LiveRuntime::play() noexcept {
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
    impl_->transportGeneration.fetch_add(1, std::memory_order_acq_rel);
    const auto state = impl_->transportState.load(std::memory_order_acquire);
    if (state != LiveTransportSnapshot::State::playing ||
        impl_->restartRequired.load(std::memory_order_acquire)) {
        const auto armPreparedSeek = [&](std::uint64_t request) noexcept {
            if (request == 0) return false;
            impl_->playAfterSeekRequest.store(request, std::memory_order_release);
            impl_->playAfterSeekSequence.store(commandSequence, std::memory_order_release);
            impl_->playAfterPreparedSeek.store(true, std::memory_order_release);
            const std::uint64_t pending = impl_->pendingSeekRequest.load(std::memory_order_acquire);
            if (pending != 0) {
                if (pending != request)
                    impl_->playAfterSeekRequest.store(pending, std::memory_order_release);
                return true;
            }
            impl_->playAfterPreparedSeek.store(false, std::memory_order_release);
            return impl_->transportState.load(std::memory_order_acquire) ==
                LiveTransportSnapshot::State::playing;
        };
        if (state != LiveTransportSnapshot::State::playing &&
            armPreparedSeek(impl_->pendingSeekRequest.load(std::memory_order_acquire)))
            return true;
        if (impl_->restartRequired.load(std::memory_order_acquire)) {
            const LiveTransportSnapshot snapshot = impl_->transportSnapshot();
            const std::uint64_t restartFrame = snapshot.loop
                ? snapshot.loop->startFrame
                : impl_->transportAnchor.load(std::memory_order_acquire);
            if (!impl_->scheduleSeek(restartFrame, std::nullopt)) return false;
            if (armPreparedSeek(impl_->pendingSeekRequest.load(std::memory_order_acquire)))
                return true;
        }
    }
    return impl_->transportCommand({TransportCommandType::play, false, commandSequence,
                                    impl_->restartEpoch.load(std::memory_order_acquire)});
}
bool LiveRuntime::pause() noexcept {
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
    impl_->transportGeneration.fetch_add(1, std::memory_order_acq_rel);
    impl_->playAfterPreparedSeek.store(false, std::memory_order_release);
    return impl_->transportCommand({TransportCommandType::pause, false, commandSequence,
                                    impl_->restartEpoch.load(std::memory_order_acquire)});
}
bool LiveRuntime::stop(bool preserveEffectTails) noexcept {
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
    impl_->transportGeneration.fetch_add(1, std::memory_order_acq_rel);
    const std::uint64_t restartEpoch =
        impl_->restartEpoch.fetch_add(1, std::memory_order_acq_rel) + 1U;
    impl_->restartRequired.store(true, std::memory_order_release);
    impl_->pendingSeekRequest.store(0, std::memory_order_release);
    impl_->pendingSeekFrame.store(0, std::memory_order_relaxed);
    impl_->pendingSeekRestartEpoch.store(0, std::memory_order_relaxed);
    impl_->playAfterPreparedSeek.store(false, std::memory_order_release);
    return impl_->transportCommand(
        {TransportCommandType::stop, preserveEffectTails, commandSequence, restartEpoch});
}
bool LiveRuntime::seek(std::uint64_t timelineFrame) noexcept {
    if (impl_->midi.takeRequested()) return false;
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
    impl_->transportGeneration.fetch_add(1, std::memory_order_acq_rel);
    if (impl_->playAfterPreparedSeek.load(std::memory_order_acquire))
        impl_->playAfterSeekSequence.store(commandSequence, std::memory_order_release);
    return impl_->scheduleSeek(timelineFrame, std::nullopt);
}
bool LiveRuntime::set_loop(LoopRegion loop) noexcept {
    if (loop.endFrame <= loop.startFrame || loop.mode > LoopMode::carryEffectTails ||
        impl_->midi.takeRequested()) return false;
    std::lock_guard lock(impl_->workerMutex);
    if (!impl_->latestSnapshot) return false;
    const auto oldLoop = impl_->desiredLoop;
    const auto oldMusicalLoop = impl_->desiredMusicalLoop;
    impl_->desiredLoop = loop;
    impl_->desiredMusicalLoop.reset();
    try {
        if (impl_->queueBuildLocked(std::nullopt, std::nullopt, true)) return true;
    } catch (...) {
    }
    impl_->desiredLoop = oldLoop;
    impl_->desiredMusicalLoop = oldMusicalLoop;
    return false;
}
bool LiveRuntime::set_musical_loop(const MusicalTime& start, const MusicalTime& end,
                                   LoopMode mode) noexcept {
    if (mode > LoopMode::carryEffectTails ||
        impl_->midi.takeRequested()) return false;
    std::lock_guard lock(impl_->workerMutex);
    if (!impl_->latestSnapshot) return false;
    try {
        std::uint32_t rate = impl_->liveSampleRate.load(std::memory_order_acquire);
        if (rate == 0) rate = impl_->latestSnapshot->project->sampleRate;
        TimelineClock clock(*impl_->latestSnapshot->project, rate);
        const std::uint64_t loopStart = clock.frame_at(start);
        const std::uint64_t loopEnd = clock.frame_at(end);
        if (loopEnd <= loopStart) return false;
        const auto oldLoop = impl_->desiredLoop;
        const auto oldMusicalLoop = impl_->desiredMusicalLoop;
        impl_->desiredLoop = LoopRegion{loopStart, loopEnd, mode};
        impl_->desiredMusicalLoop = MusicalLoopIntent{start, end, mode};
        try {
            if (impl_->queueBuildLocked(std::nullopt, std::nullopt, true)) return true;
        } catch (...) {
        }
        impl_->desiredLoop = oldLoop;
        impl_->desiredMusicalLoop = oldMusicalLoop;
    } catch (...) {
    }
    return false;
}
bool LiveRuntime::clear_loop() noexcept {
    if (impl_->midi.takeRequested()) return false;
    std::lock_guard lock(impl_->workerMutex);
    if (!impl_->latestSnapshot) return false;
    const auto oldLoop = impl_->desiredLoop;
    const auto oldMusicalLoop = impl_->desiredMusicalLoop;
    impl_->desiredLoop.reset();
    impl_->desiredMusicalLoop.reset();
    try {
        if (impl_->queueBuildLocked(std::nullopt, std::nullopt, true)) return true;
    } catch (...) {
    }
    impl_->desiredLoop = oldLoop;
    impl_->desiredMusicalLoop = oldMusicalLoop;
    return false;
}

bool LiveRuntime::start_pipewire(PipeWireConfig config) {
    if (config.sample_rate == 0) config.sample_rate = 48'000;
    return impl_->pipewire.start_timed(config,
        [](void* context, float* left, float* right, std::uint32_t frames,
           std::uint32_t sampleRate, const AudioCycle& cycle) noexcept {
            auto* live = static_cast<LiveRuntime*>(context);
            return live->impl_->process(left, right, frames, sampleRate, &cycle);
        }, this);
}
void LiveRuntime::stop_pipewire() noexcept {
    impl_->audioCapture.interrupt(AudioTakeReason::outputUnavailable);
    impl_->pipewire.stop();
    try {
        (void)impl_->audioCapture.drain();
    } catch (...) {
    }
}


bool LiveRuntime::process(float* left, float* right, std::uint32_t frames,
                          std::uint32_t sampleRate) noexcept {
    return impl_->process(left, right, frames, sampleRate);
}
LiveAudioCapture& LiveRuntime::audio_capture() noexcept { return impl_->audioCapture; }

LiveTransportSnapshot LiveRuntime::transport() const noexcept { return impl_->transportSnapshot(); }
LiveGraphStatus LiveRuntime::graph_status() const { return impl_->graphStatus(); }
LiveGraphStatus LiveRuntime::active_live_graph_status() const {
    return impl_->graphStatus();
}
LiveTapContext LiveRuntime::active_live_tap_context() const {
    return impl_->activeLiveTapContext();
}
std::vector<LiveProbeDescriptor> LiveRuntime::live_probe_descriptors() const {
    return impl_->probeDescriptors();
}
bool LiveRuntime::begin_live_tap_capture(const LiveTapCaptureRequest& request,
                                         std::uint64_t& captureId) {
    return impl_->beginLiveTapCapture(request, captureId);
}
bool LiveRuntime::read_live_tap_capture(std::uint64_t captureId, std::uint64_t offset,
                                        std::uint32_t limit, LiveTapCapturePage& page) const {
    return impl_->readLiveTapCapture(captureId, offset, limit, page);
}
bool LiveRuntime::cancel_live_tap_capture(std::uint64_t captureId) noexcept {
    return impl_->cancelLiveTapCapture(captureId);
}
bool LiveRuntime::release_live_tap_capture(std::uint64_t captureId) noexcept {
    return impl_->releaseLiveTapCapture(captureId);
}
std::vector<LiveParameterSnapshot> LiveRuntime::parameter_snapshots() const {
    return impl_->parameterSnapshots();
}
std::vector<LiveTrackMeter> LiveRuntime::track_meters() const { return impl_->trackMeters(); }
std::optional<LiveTapSnapshot> LiveRuntime::tap_snapshot(std::string_view nodeId) const {
    return impl_->tapSnapshot(nodeId);
}
LiveStats LiveRuntime::stats() const noexcept {
    LiveStats result;
    const live_detail::MidiStatsSnapshot midiStats = impl_->midi.stats();
    result.renderedCallbacks = impl_->renderedCallbacks.load(std::memory_order_relaxed);
    result.renderedFrames = impl_->renderedFrames.load(std::memory_order_relaxed);
    result.rejectedAgentEvents = impl_->rejectedAgentEvents.load(std::memory_order_relaxed);
    result.droppedManualEvents = impl_->droppedManualEvents.load(std::memory_order_relaxed);
    result.graphAdoptions = impl_->graphAdoptions.load(std::memory_order_relaxed);
    result.renderFailures = impl_->renderFailures.load(std::memory_order_relaxed);
    result.parameterEventsApplied = impl_->parameterEventsApplied.load(std::memory_order_relaxed);
    result.lastParameterAppliedMonotonicFrame =
        impl_->lastParameterAppliedMonotonicFrame.load(std::memory_order_relaxed);
    result.midiInputAppliedEvents = midiStats.inputAppliedEvents;
    result.lastMidiAppliedMonotonicFrame = midiStats.lastAppliedMonotonicFrame;
    result.midiInputEvents = midiStats.inputEvents;
    result.midiInputRejectedEvents = midiStats.rejectedEvents;
    result.midiInputDroppedEvents = midiStats.droppedEvents;
    result.midiLateEvents = midiStats.lateEvents;
    result.midiPanicReleases = midiStats.panicReleases;
    result.midiActiveNotes = midiStats.activeNotes;
    result.midiMonitorBlocks = midiStats.monitorBlocks;
    result.metronomeClicks = impl_->metronomeClicks.load(std::memory_order_relaxed);
    result.takeCapturedEvents = midiStats.takeCapturedEvents;
    result.takeDroppedEvents = midiStats.takeDroppedEvents;
    result.takeCaptureActive = midiStats.takeCaptureActive;
    result.pipewire = impl_->pipewire.stats();
    return result;
}
LiveFaultDiagnostics LiveRuntime::fault_diagnostics() const {
    return impl_->faultDiagnostics();
}
std::string LiveRuntime::pipewire_error() const { return impl_->pipewire.last_error(); }

} // namespace divisi
