#include <divisi/live.hpp>
#include <divisi/effects.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <nlohmann/json.hpp>

namespace divisi {
namespace {

constexpr std::size_t kTargetCapacity = 4096;
constexpr std::size_t kMeterCapacity = 1024;
constexpr std::size_t kTapCapacity = 256;
constexpr std::size_t kQueueCapacity = 2048;
constexpr std::size_t kRetireCapacity = 1024;
constexpr std::size_t kPendingEventCapacity = 4096;
constexpr std::uint32_t kMaxTapFrames = 8192;
constexpr std::uint64_t kNoFrame = std::numeric_limits<std::uint64_t>::max();

// Bounded multi-producer/single-consumer (or single-producer/single-consumer)
// queue. The sequence protocol keeps all callback operations lock-free.
template <class T, std::size_t Capacity>
class BoundedQueue final {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0);
    struct Cell {
        std::atomic<std::size_t> sequence{};
        T value{};
    };

public:
    BoundedQueue() {
        for (std::size_t i = 0; i < Capacity; ++i)
            cells_[i].sequence.store(i, std::memory_order_relaxed);
    }
    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    [[nodiscard]] bool push(const T& value) noexcept {
        std::size_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[position & (Capacity - 1)];
            const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) -
                                             static_cast<std::intptr_t>(position);
            if (difference == 0) {
                if (enqueue_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                    cell.value = value;
                    cell.sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_.load(std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] bool pop(T& value) noexcept {
        std::size_t position = dequeue_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[position & (Capacity - 1)];
            const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) -
                                             static_cast<std::intptr_t>(position + 1);
            if (difference == 0) {
                if (dequeue_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                    value = cell.value;
                    cell.sequence.store(position + Capacity, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = dequeue_.load(std::memory_order_relaxed);
            }
        }
    }
    [[nodiscard]] std::size_t available() const noexcept {
        const std::size_t written = enqueue_.load(std::memory_order_acquire);
        const std::size_t read = dequeue_.load(std::memory_order_acquire);
        const std::size_t used = written - read;
        return used >= Capacity ? 0 : Capacity - used;
    }
    [[nodiscard]] bool has_space() const noexcept { return available() != 0; }

private:
    alignas(64) std::array<Cell, Capacity> cells_{};
    alignas(64) std::atomic<std::size_t> enqueue_{};
    alignas(64) std::atomic<std::size_t> dequeue_{};
};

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

[[nodiscard]] std::uint64_t advancedTimeline(std::uint64_t frame, std::uint64_t amount,
                                             const std::optional<LoopRegion>& loop) noexcept {
    if (!loop) return frame + amount;
    if (frame < loop->startFrame) {
        const std::uint64_t untilStart = loop->startFrame - frame;
        if (amount < untilStart) return frame + amount;
        amount -= untilStart;
        frame = loop->startFrame;
    }
    const std::uint64_t length = loop->endFrame - loop->startFrame;
    if (length == 0) return frame + amount;
    if (frame >= loop->endFrame) frame = loop->startFrame + (frame - loop->startFrame) % length;
    const std::uint64_t offset = frame - loop->startFrame;
    return loop->startFrame + (offset + amount) % length;
}
struct ParameterValueChange {
    ParameterAddress address;
    double value{};
};

[[nodiscard]] const ParamSpec* findParameterSpec(std::string_view kind,
                                                std::string_view key) noexcept {
    if (kind == "synth") {
        for (const ParamSpec& spec : synthParameterSpecs())
            if (spec.key == key) return &spec;
        return nullptr;
    }
    for (const EffectDescriptor& descriptor : effect_catalog()) {
        if (descriptor.deviceKind != kind) continue;
        for (const ParamSpec& spec : effect_parameters(descriptor.kind))
            if (spec.key == key) return &spec;
        return nullptr;
    }
    return nullptr;
}

[[nodiscard]] bool parameterRequiresGraphRebuild(std::string_view kind,
                                                 std::string_view key) noexcept {
    const ParamSpec* spec = findParameterSpec(kind, key);
    return spec == nullptr || spec->requiresRebuild || spec->readOnly;
}

[[nodiscard]] bool sameCompileOptions(const LiveCompileOptions& a,
                                      const LiveCompileOptions& b) noexcept {
    if (a.engine.sampleRate != b.engine.sampleRate || a.engine.maxFrames != b.engine.maxFrames ||
        a.engine.seed != b.engine.seed || a.engine.controlEventCapacity != b.engine.controlEventCapacity ||
        a.soloTrackIds != b.soloTrackIds || a.mutedTrackIds != b.mutedTrackIds ||
        a.includeReferenceTracks != b.includeReferenceTracks || a.assets.size() != b.assets.size())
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
    combine(options.includeReferenceTracks ? 1U : 0U);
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
    if (before != after) return false;
    topologyHash = audioContextHash(next);
    return true;
}

struct SourceValueRecord {
    std::string sourceDeviceId;
    std::atomic<double> value{};
};

constexpr std::size_t kMaxSourcesPerParameter = 16;

struct TargetRecord {
    std::string key;
    LiveParameterTarget target;
    std::uint64_t branchId{};
    std::vector<std::unique_ptr<SourceValueRecord>> sources;
    std::array<std::atomic<SourceValueRecord*>, kMaxSourcesPerParameter> activeSources{};
    std::atomic<std::uint32_t> activeSourceCount{};
    std::atomic<std::uint64_t> generation{};
    std::atomic<std::uint64_t> valueEpoch{};
    std::atomic<bool> gestureActive{};
    std::atomic<bool> registered{};
    std::atomic<bool> hasManualValue{};
    std::atomic<double> manualValue{};
    std::atomic<double> baseValue{};
    std::atomic<double> effectiveValue{};
};

struct MeterRecord {
    std::string trackId;
    std::atomic<float> peakLeft{};
    std::atomic<float> peakRight{};
    std::atomic<float> rmsLeft{};
    std::atomic<float> rmsRight{};
};

struct TapRecord {
    std::string nodeId;
    std::uint32_t capacity{};
    std::unique_ptr<std::atomic<float>[]> left;
    std::unique_ptr<std::atomic<float>[]> right;
    std::atomic<std::uint64_t> sequence{};
    std::atomic<std::uint64_t> firstFrame{};
    std::atomic<std::uint32_t> frames{};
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
};

struct CommitBatchState {
    std::uint64_t request{};
    std::uint32_t remaining{};
    bool failed{};
    bool active{};
};
struct Graph;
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

enum class TransportCommandType : std::uint8_t { play, pause, stop };
struct TransportCommand {
    TransportCommandType type{TransportCommandType::pause};
    bool preserveTails{};
    std::uint64_t sequence{};
    std::uint64_t restartEpoch{};
};

struct ParameterBinding {
    std::uint32_t target{};
    ParameterHandle handle{};
    std::vector<SourceValueRecord*> modulationSources;
};
struct MeterBinding {
    std::uint32_t meter{};
    TapHandle tap{};
};
struct TapBinding {
    TapRecord* record{};
    TapHandle tap{};
};

struct Graph {
    std::unique_ptr<Engine> engine;
    std::shared_ptr<const LiveCommittedSnapshot> source;
    std::string branch;
    std::string revision;
    std::uint64_t branchId{};
    std::uint64_t topologyHash{};
    std::uint64_t request{};
    std::uint64_t transportSequenceAtBuild{};
    std::uint64_t restartEpochAtBuild{};
    std::uint64_t adoptAt{};
    std::uint64_t targetTimeline{};
    std::optional<LiveTransportSnapshot::State> stateAfterAdoption;
    bool anchorTransport{};
    bool clearsRestart{};
    std::vector<std::uint32_t> targetSlots;
    std::vector<ParameterBinding> parameters;
    std::vector<MeterBinding> meters;
    std::vector<TapBinding> taps;
    std::vector<float> scratchLeft;
    std::vector<float> scratchRight;
};

struct BuildRequest {
    std::uint64_t id{};
    std::shared_ptr<const LiveCommittedSnapshot> source;
    std::optional<LoopRegion> loop;
    std::optional<std::uint64_t> seekFrame;
    std::optional<LiveTransportSnapshot::State> stateAfterAdoption;
    bool forceCompile{};
    std::uint64_t transportSequenceAtBuild{};
    std::uint64_t restartEpochAtBuild{};
};
} // namespace

struct LiveRuntime::Impl {
    LiveRuntime* owner{};
    PipeWireOutput pipewire;

    std::array<TargetRecord, kTargetCapacity> targets{};
    std::atomic<std::size_t> targetCount{};
    std::unordered_map<std::string, std::uint32_t> targetLookup;
    std::array<MeterRecord, kMeterCapacity> meters{};
    std::atomic<std::size_t> meterCount{};
    std::unordered_map<std::string, std::uint32_t> meterLookup;
    std::vector<std::unique_ptr<TapRecord>> tapRecords;
    std::unordered_map<std::string, TapRecord*> tapLookup;
    mutable std::mutex registryMutex;

    BoundedQueue<ParameterEvent, kQueueCapacity> manualQueue;
    BoundedQueue<ParameterEvent, kQueueCapacity> agentQueue;
    BoundedQueue<ParameterEvent, kQueueCapacity> baseParameterQueue;
    BoundedQueue<TransportCommand, 64> transportQueue;
    BoundedQueue<Graph*, 8> readyQueue; // worker -> render callback
    RetireQueue<kRetireCapacity> retiredQueue; // render callback -> worker
    std::vector<ParameterEvent> pendingEvents;
    Graph* activeGraph{};        // render thread only
    Graph* stagedGraph{};        // render thread only
    std::array<CommitBatchState, 32> commitBatches{};

    mutable std::mutex workerMutex;
    std::condition_variable workerWake;
    std::thread worker;
    bool workerExit{};
    std::optional<BuildRequest> queuedBuild;
    std::unordered_map<std::uint64_t, std::shared_ptr<const LiveCommittedSnapshot>> requestSnapshots;
    std::shared_ptr<const LiveCommittedSnapshot> latestSnapshot;
    std::optional<LoopRegion> desiredLoop;
    std::uint64_t nextRequest{};
    std::atomic<std::uint64_t> desiredRequest{};
    std::atomic<std::uint64_t> activeRequest{};
    std::atomic<std::uint64_t> activeBranchId{};
    std::atomic<std::uint64_t> requestedBranchId{};
    std::atomic<std::uint64_t> activeTopologyHash{};
    std::atomic<std::uint64_t> failedRequest{};
    std::atomic<bool> compiling{};
    mutable std::mutex statusMutex;
    std::unordered_map<std::uint64_t, std::pair<std::string, std::string>> requestNames;
    std::string lastError;

    std::atomic<LiveTransportSnapshot::State> transportState{LiveTransportSnapshot::State::stopped};
    std::atomic<std::uint64_t> transportSequence{};
    std::atomic<std::uint64_t> publishedTimeline{};
    std::atomic<std::uint64_t> publishedMonotonic{};
    std::atomic<std::uint64_t> transportAnchor{};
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
    std::atomic<bool> tailRendering{};
    std::atomic<std::uint64_t> tailFramesLeft{};

    std::atomic<std::uint64_t> renderedCallbacks{};
    std::atomic<std::uint64_t> renderedFrames{};
    std::atomic<std::uint64_t> rejectedAgentEvents{};
    std::atomic<std::uint64_t> droppedManualEvents{};
    std::atomic<std::uint64_t> eventSequence{};
    std::atomic<std::uint64_t> graphAdoptions{};
    std::atomic<std::uint64_t> renderFailures{};

    explicit Impl(LiveRuntime* instance) : owner(instance) {
        pendingEvents.reserve(kPendingEventCapacity);
        worker = std::thread([this] { workerLoop(); });
    }

    ~Impl() {
        pipewire.stop();
        {
            std::lock_guard lock(workerMutex);
            workerExit = true;
        }
        workerWake.notify_all();
        if (worker.joinable()) worker.join();
        Graph* graph = nullptr;
        while (readyQueue.pop(graph)) delete graph;
        while (retiredQueue.pop(graph)) delete graph;
        delete stagedGraph;
        delete activeGraph;
    }

    [[nodiscard]] std::uint32_t findTarget(const LiveParameterTarget& target,
                                           bool create) noexcept {
        if (target.branch.empty() || target.address.deviceId.empty() || target.address.key.empty())
            return std::numeric_limits<std::uint32_t>::max();
        try {
            const std::string key = targetKey(target);
            std::lock_guard lock(registryMutex);
            if (const auto it = targetLookup.find(key); it != targetLookup.end()) return it->second;
            const std::size_t count = targetCount.load(std::memory_order_relaxed);
            if (!create || count >= kTargetCapacity) return std::numeric_limits<std::uint32_t>::max();
            const std::uint32_t index = static_cast<std::uint32_t>(count);
            TargetRecord& record = targets[index];
            record.key = key;
            record.target = target;
            record.branchId = branchHash(target.branch);
            targetLookup.emplace(record.key, index);
            targetCount.store(count + 1, std::memory_order_release);
            return index;
        } catch (...) {
            return std::numeric_limits<std::uint32_t>::max();
        }
    }

    [[nodiscard]] SourceValueRecord* findSourceValue(std::uint32_t targetSlot,
                                                     std::string_view sourceId) noexcept {
        if (targetSlot >= targetCount.load(std::memory_order_acquire)) return nullptr;
        try {
            std::lock_guard lock(registryMutex);
            TargetRecord& target = targets[targetSlot];
            for (const auto& source : target.sources)
                if (source->sourceDeviceId == sourceId) return source.get();
            if (target.sources.size() >= kMaxSourcesPerParameter) return nullptr;
            auto source = std::make_unique<SourceValueRecord>();
            source->sourceDeviceId = sourceId;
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
            const std::uint64_t after = transportSequence.load(std::memory_order_acquire);
            if (before == after) break;
        }
        {
            std::lock_guard lock(workerMutex);
            result.loop = desiredLoop;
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
        BuildRequest request{id, latestSnapshot, desiredLoop, seekFrame, afterState, forceCompile,
                             requestTransportSequence, requestRestartEpoch};
        queuedBuild = std::move(request);
        if (seekFrame) {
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
            requestNames[id] = {latestSnapshot->branch, latestSnapshot->revision};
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
        auto stored = std::make_shared<const LiveCommittedSnapshot>(std::move(snapshot));
        std::lock_guard lock(workerMutex);
        latestSnapshot = std::move(stored);
        if (!queueBuildLocked(std::nullopt, std::nullopt)) return false;
        return true;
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
            if (!parameterOnlyDiff(*previous, *request.source, changes, contextHash) ||
                contextHash != activeTopologyHash.load(std::memory_order_acquire)) return false;
            if (activeRequest.load(std::memory_order_acquire) != previousRequest) return false;
            if (request.id != desiredRequest.load(std::memory_order_acquire)) return true;
            if (changes.empty()) {
                std::uint64_t expected = previousRequest;
                if (!activeRequest.compare_exchange_strong(expected, request.id,
                        std::memory_order_acq_rel, std::memory_order_acquire)) return false;
                activeBranchId.store(branchHash(request.source->branch), std::memory_order_release);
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
                const std::uint32_t slot = findTarget(target, true);
                if (slot == std::numeric_limits<std::uint32_t>::max() ||
                    targets[slot].gestureActive.load(std::memory_order_acquire)) return false;
                ParameterEvent event;
                event.target = slot;
                event.generation = targets[slot].generation.load(std::memory_order_acquire);
                event.frame = liveFrameNow;
                event.value = change.value;
                event.order = eventSequence.fetch_add(1, std::memory_order_relaxed);
                event.baseUpdate = true;
                event.request = request.id;
                event.topologyHash = contextHash;
                event.batchCount = batchCount;
                events.push_back(event);
            }
            if (baseParameterQueue.available() < events.size()) return false;
            if (request.id != desiredRequest.load(std::memory_order_acquire) ||
                contextHash != activeTopologyHash.load(std::memory_order_acquire)) return true;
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


    void workerLoop() noexcept {
        for (;;) {
            BuildRequest request;
            bool haveRequest = false;
            {
                std::unique_lock lock(workerMutex);
                workerWake.wait_for(lock, std::chrono::milliseconds(5), [this] {
                    return workerExit || queuedBuild.has_value();
                });
                if (workerExit) break;
                if (queuedBuild) {
                    request = std::move(*queuedBuild);
                    queuedBuild.reset();
                    haveRequest = true;
                }
            }
            drainRetired();
            if (!haveRequest) continue;
            const std::uint64_t requestId = request.id;
            if (requestId != desiredRequest.load(std::memory_order_acquire)) continue;
            try {
                if (!request.forceCompile && tryParameterOnly(request)) continue;
                compileRequest(std::move(request));
            } catch (...) {
                reportCompileFailure(requestId, "live graph worker allocation/processing failure");
            }
        }
        drainRetired();
    }

    void drainRetired() noexcept {
        Graph* graph = nullptr;
        while (retiredQueue.pop(graph)) delete graph;
    }

    void compileRequest(BuildRequest request) {
        auto graph = std::make_unique<Graph>();
        graph->source = request.source;
        graph->branch = request.source->branch;
        graph->revision = request.source->revision;
        graph->branchId = branchHash(graph->branch);
        graph->topologyHash = audioContextHash(*request.source);
        graph->request = request.id;
        graph->transportSequenceAtBuild = request.transportSequenceAtBuild;
        graph->restartEpochAtBuild = request.restartEpochAtBuild;
        const LiveCompileOptions& config = request.source->compileOptions;
        std::vector<std::string_view> soloViews;
        std::vector<std::string_view> mutedViews;
        std::vector<std::string> assetIds;
        std::vector<AudioAssetView> assetViews;
        std::string error;
        try {
            soloViews.reserve(config.soloTrackIds.size());
            mutedViews.reserve(config.mutedTrackIds.size());
            assetIds.reserve(config.assets.size());
            assetViews.reserve(config.assets.size());
            for (const std::string& id : config.soloTrackIds) soloViews.emplace_back(id);
            for (const std::string& id : config.mutedTrackIds) mutedViews.emplace_back(id);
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
            graph->engine = Engine::compile(*request.source->project, config.engine, options, &error);
        } catch (const std::exception& exception) {
            error = exception.what();
        } catch (...) {
            error = "unknown live graph compilation failure";
        }
        if (!graph->engine) {
            reportCompileFailure(request.id, error.empty() ? "live graph compilation failed" : std::move(error));
            return;
        }
        const std::uint32_t maxFrames = graph->engine->max_frames();
        graph->scratchLeft.resize(maxFrames);
        graph->scratchRight.resize(maxFrames);
        try {
            for (const Device& device : request.source->project->devices) {
                for (const auto& [key, ignored] : device.parameters) {
                    (void)ignored;
                    LiveParameterTarget target{graph->branch, ParameterAddress{device.id, key}};
                    const std::uint32_t slot = findTarget(target, true);
                    const ParameterHandle handle = graph->engine->find_parameter(device.id, key);
                    if (slot == std::numeric_limits<std::uint32_t>::max()) continue;
                    if (handle) {
                        graph->targetSlots.push_back(slot);
                        graph->parameters.push_back({slot, handle, {}});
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
                SourceValueRecord* source = findSourceValue(slot, modulation.sourceDeviceId);
                if (source == nullptr) {
                    reportCompileFailure(request.id, "too many modulation sources for live readout");
                    return;
                }
                binding->modulationSources.push_back(source);
            }
            for (const Track& track : request.source->project->tracks) {
                const TapHandle tap = graph->engine->find_tap(track.id);
                if (tap) {
                    const std::uint32_t meter = findMeter(track.id, true);
                    if (meter != std::numeric_limits<std::uint32_t>::max())
                        graph->meters.push_back({meter, tap});
                    if (TapRecord* record = findTapRecord(track.id, maxFrames, true))
                        graph->taps.push_back({record, tap});
                }
            }
            for (const Device& device : request.source->project->devices) {
                if (const TapHandle tap = graph->engine->find_tap(device.id)) {
                    if (TapRecord* record = findTapRecord(device.id, maxFrames, true))
                        graph->taps.push_back({record, tap});
                }
            }
        } catch (...) {
            reportCompileFailure(request.id, "live graph snapshot allocation failed");
            return;
        }

        if (request.loop && !graph->engine->set_loop(*request.loop)) {
            reportCompileFailure(request.id, "could not prepare loop pre-roll checkpoint");
            return;
        }
        const LiveTransportSnapshot origin = transportSnapshot();
        const bool playingAtOrigin = origin.state == LiveTransportSnapshot::State::playing;
        bool anchorTransport = request.seekFrame.has_value();
        bool clearsRestart = request.seekFrame.has_value();
        const bool restartFromStop = !request.seekFrame &&
            restartRequired.load(std::memory_order_acquire);
        const std::uint64_t lead = std::max<std::uint64_t>(
            maxFrames, lastBlockFrames.load(std::memory_order_relaxed));
        std::uint64_t target = origin.timelineFrame;
        if (request.seekFrame) {
            target = *request.seekFrame;
        } else if (restartFromStop) {
            target = request.loop ? request.loop->startFrame : transportAnchor.load(std::memory_order_acquire);
            anchorTransport = true;
            clearsRestart = true;
        } else if (playingAtOrigin) {
            target = advancedTimeline(origin.timelineFrame, lead, request.loop);
        }
        std::uint64_t adoptAt = origin.monotonicFrame + (playingAtOrigin ? lead : 1U);
        if (!graph->engine->seek(target)) {
            reportCompileFailure(request.id, "live graph pre-roll seek failed");
            return;
        }

        if (!request.seekFrame) {
            const std::uint64_t representedOrigin = adoptAt;
            bool prepared = false;
            for (unsigned int attempt = 0; attempt < 16; ++attempt) {
                if (request.id != desiredRequest.load(std::memory_order_acquire)) return;
                const LiveTransportSnapshot now = transportSnapshot();
                if (now.state != LiveTransportSnapshot::State::playing) {
                    const bool restartNow = restartRequired.load(std::memory_order_acquire);
                    const std::uint64_t pausedTarget = restartNow
                        ? (request.loop ? request.loop->startFrame
                                        : transportAnchor.load(std::memory_order_acquire))
                        : now.timelineFrame;
                    if (!graph->engine->seek(pausedTarget)) {
                        reportCompileFailure(request.id, "live graph paused-state pre-roll failed");
                        return;
                    }
                    target = pausedTarget;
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
                    adoptAt = representedGlobal;
                    prepared = true;
                    break;
                }
                std::uint64_t advance = desiredGlobal - representedGlobal;
                while (advance != 0) {
                    if (request.id != desiredRequest.load(std::memory_order_acquire)) return;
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
            }
            if (!prepared) {
                const LiveTransportSnapshot now = transportSnapshot();
                if (now.state == LiveTransportSnapshot::State::playing &&
                    representedOrigin + graph->engine->monotonic_frame_position() >= now.monotonicFrame) {
                    target = graph->engine->frame_position();
                    adoptAt = representedOrigin + graph->engine->monotonic_frame_position();
                } else {
                    reportCompileFailure(request.id, "live graph could not catch the active timeline");
                    return;
                }
            }
        }
        graph->targetTimeline = target;
        graph->adoptAt = adoptAt;
        graph->anchorTransport = anchorTransport;
        graph->clearsRestart = clearsRestart;
        graph->stateAfterAdoption = request.stateAfterAdoption;

        if (request.id != desiredRequest.load(std::memory_order_acquire)) return;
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
                    std::uint64_t firstFrame) noexcept {
        const std::uint64_t sequence = record.sequence.fetch_add(1, std::memory_order_acq_rel) + 1;
        (void)sequence;
        const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(samples.size(), record.capacity));
        record.firstFrame.store(firstFrame, std::memory_order_relaxed);
        for (std::uint32_t i = 0; i < count; ++i) {
            record.left[i].store(samples[i].l, std::memory_order_relaxed);
            record.right[i].store(samples[i].r, std::memory_order_relaxed);
        }
        record.frames.store(count, std::memory_order_relaxed);
        record.sequence.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] ParameterHandle findBinding(const Graph& graph, std::uint32_t target) const noexcept {
        for (const ParameterBinding& binding : graph.parameters)
            if (binding.target == target) return binding.handle;
        return {};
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
            if (batch->failed || event.topologyHash != activeTopologyHash.load(std::memory_order_acquire))
                failedRequest.store(event.request, std::memory_order_release);
            else if (event.request > activeRequest.load(std::memory_order_acquire))
                activeRequest.store(event.request, std::memory_order_release);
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
            if (pendingEvents.size() >= kPendingEventCapacity) {
                if (event.baseUpdate) completeBaseEvent(event, false);
                else if (manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            pendingEvents.push_back(event);
        }
    }

    void collectQueuedEvents(std::uint64_t currentFrame) noexcept {
        collectQueueEvents(manualQueue, true, currentFrame);
        collectQueueEvents(agentQueue, false, currentFrame);
        collectQueueEvents(baseParameterQueue, false, currentFrame);
        std::sort(pendingEvents.begin(), pendingEvents.end(), [](const ParameterEvent& a,
                                                                 const ParameterEvent& b) noexcept {
            if (a.frame != b.frame) return a.frame < b.frame;
            if (a.manual != b.manual) return a.manual;
            return a.order < b.order;
        });
    }

    [[nodiscard]] static bool releaseOverride(Engine& engine, ParameterHandle handle,
                                              std::uint64_t frame) noexcept {
        return engine.enqueue_release_override(handle, frame);
    }

    void applyDueEvents(std::uint64_t currentFrame, std::uint64_t blockEnd) noexcept {
        std::size_t write = 0;
        for (std::size_t i = 0; i < pendingEvents.size(); ++i) {
            ParameterEvent pending = pendingEvents[i];
            if (pending.frame > currentFrame) {
                pendingEvents[write++] = pending;
                continue;
            }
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
            if (!currentGeneration) {
                if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                completeBaseEvent(pending, false);
                continue;
            }
            if (!pending.manual && !pending.baseUpdate &&
                target.valueEpoch.load(std::memory_order_acquire) != pending.valueEpoch) {
                rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (!pending.manual && gestureActive) {
                if (pending.baseUpdate) {
                    pending.frame = blockEnd;
                    pendingEvents[write++] = pending;
                } else {
                    rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            if (activeGraph == nullptr || target.branchId != activeGraph->branchId) {
                const std::uint64_t requested = requestedBranchId.load(std::memory_order_acquire);
                if (target.branchId == requested) {
                    pending.frame = blockEnd;
                    pendingEvents[write++] = pending;
                } else if (pending.manual) {
                    droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                } else {
                    rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                }
                continue;
            }
            const ParameterHandle handle = findBinding(*activeGraph, pending.target);
            if (!handle) {
                if (!pending.baseUpdate &&
                    target.branchId == requestedBranchId.load(std::memory_order_acquire) &&
                    activeRequest.load(std::memory_order_acquire) != desired &&
                    failedRequest.load(std::memory_order_acquire) != desired) {
                    pending.frame = blockEnd;
                    pendingEvents[write++] = pending;
                } else {
                    if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                    else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                    completeBaseEvent(pending, false);
                }
                continue;
            }
            const std::uint64_t engineFrame = activeGraph->engine->monotonic_frame_position();
            const bool accepted = pending.baseUpdate
                ? activeGraph->engine->enqueue_base_parameter(handle, engineFrame, pending.value)
                : (pending.phase == LiveGesturePhase::cancel
                    ? releaseOverride(*activeGraph->engine, handle, engineFrame)
                    : activeGraph->engine->enqueue_parameter(handle, engineFrame, pending.value));
            if (!accepted) {
                if (pending.manual) droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
                else if (!pending.baseUpdate) rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
                completeBaseEvent(pending, false);
                continue;
            }
            if (pending.baseUpdate) {
                target.valueEpoch.fetch_add(1, std::memory_order_acq_rel);
                target.hasManualValue.store(false, std::memory_order_release);
                completeBaseEvent(pending, true);
            } else if (pending.manual) {
                if (pending.phase == LiveGesturePhase::cancel) {
                    target.hasManualValue.store(false, std::memory_order_release);
                } else {
                    target.manualValue.store(pending.value, std::memory_order_relaxed);
                    target.hasManualValue.store(true, std::memory_order_release);
                }
            }
        }
        pendingEvents.resize(write);
    }

    [[nodiscard]] std::uint32_t nextSegmentLength(std::uint64_t currentFrame,
                                                 std::uint32_t remaining) const noexcept {
        std::uint64_t next = currentFrame + remaining;
        for (const ParameterEvent& event : pendingEvents)
            if (event.frame > currentFrame && event.frame < next) next = event.frame;
        return static_cast<std::uint32_t>(next - currentFrame);
    }

    void updateSnapshots(Graph& graph) noexcept {
        for (const ParameterBinding& binding : graph.parameters) {
            if (binding.target >= targetCount.load(std::memory_order_acquire)) continue;
            TargetRecord& target = targets[binding.target];
            target.baseValue.store(graph.engine->parameter_base_value(binding.handle), std::memory_order_relaxed);
            target.effectiveValue.store(graph.engine->parameter_target(binding.handle), std::memory_order_relaxed);
            for (SourceValueRecord* source : binding.modulationSources)
                if (source != nullptr)
                    source->value.store(graph.engine->modulation_source_value(source->sourceDeviceId),
                                        std::memory_order_relaxed);
        }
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
        if (activeGraph != nullptr && currentFrame < stagedGraph->adoptAt &&
            transportState.load(std::memory_order_acquire) == LiveTransportSnapshot::State::playing)
            return;
        Graph* previous = std::exchange(activeGraph, stagedGraph);
        stagedGraph = nullptr;
        activeRequest.store(activeGraph->request, std::memory_order_release);
        activeBranchId.store(activeGraph->branchId, std::memory_order_release);
        activeTopologyHash.store(activeGraph->topologyHash, std::memory_order_release);
        publishedTimeline.store(activeGraph->engine->frame_position(), std::memory_order_relaxed);
        if (activeGraph->anchorTransport)
            transportAnchor.store(activeGraph->targetTimeline, std::memory_order_release);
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
        }
        for (const std::uint32_t slot : activeGraph->targetSlots)
            if (slot < count) targets[slot].registered.store(true, std::memory_order_release);
        for (const ParameterBinding& binding : activeGraph->parameters) {
            if (binding.target >= count) continue;
            TargetRecord& target = targets[binding.target];
            const std::uint32_t sources = static_cast<std::uint32_t>(
                std::min<std::size_t>(binding.modulationSources.size(), kMaxSourcesPerParameter));
            for (std::uint32_t i = 0; i < sources; ++i)
                target.activeSources[i].store(binding.modulationSources[i], std::memory_order_relaxed);
            target.activeSourceCount.store(sources, std::memory_order_release);
            if (!target.gestureActive.load(std::memory_order_acquire)) {
                target.hasManualValue.store(false, std::memory_order_release);
                continue;
            }
            if (!target.hasManualValue.load(std::memory_order_acquire)) continue;
            const auto localFrame = activeGraph->engine->monotonic_frame_position();
            (void)activeGraph->engine->enqueue_parameter(binding.handle, localFrame,
                target.manualValue.load(std::memory_order_relaxed));
        }
        updateSnapshots(*activeGraph);
        graphAdoptions.fetch_add(1, std::memory_order_relaxed);
        (void)retireFromCallback(previous);
    }

    void processTransportCommands() noexcept {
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
                if (activeGraph != nullptr) activeGraph->engine->stop(command.preserveTails);
            }
        }
    }

    [[nodiscard]] bool process(float* left, float* right, std::uint32_t frames,
                               std::uint32_t sampleRate) noexcept {
        if (left == nullptr || right == nullptr) return false;
        std::fill_n(left, frames, 0.0F);
        std::fill_n(right, frames, 0.0F);
        if (frames == 0) return true;
        const std::uint64_t blockStart = publishedMonotonic.load(std::memory_order_acquire);
        const std::uint64_t blockEnd = blockStart + frames;
        transportSequence.fetch_add(1, std::memory_order_acq_rel);
        lastBlockFrames.store(frames, std::memory_order_relaxed);
        processTransportCommands();
        adoptGraphIfReady(blockStart);
        const auto state = transportState.load(std::memory_order_acquire);
        bool rendered = true;
        const bool validGraph = activeGraph != nullptr &&
            activeGraph->engine->sample_rate() == sampleRate &&
            frames <= activeGraph->engine->max_frames();
        if (validGraph && state == LiveTransportSnapshot::State::playing) {
            collectQueuedEvents(blockStart);
            std::uint32_t offset = 0;
            while (offset < frames) {
                const std::uint64_t cursor = blockStart + offset;
                if (offset != 0) collectQueuedEvents(cursor);
                applyDueEvents(cursor, blockEnd);
                const std::uint32_t amount = nextSegmentLength(cursor, frames - offset);
                if (amount == 0) continue;
                const std::uint64_t timelineStart = activeGraph->engine->frame_position();
                rendered = activeGraph->engine->render(left + offset, right + offset, amount);
                if (!rendered) break;
                for (const MeterBinding& binding : activeGraph->meters)
                    publishMeter(binding.meter, activeGraph->engine->tap_buffer(binding.tap));
                for (const TapBinding& binding : activeGraph->taps)
                    if (binding.record != nullptr)
                        publishTap(*binding.record, activeGraph->engine->tap_buffer(binding.tap), timelineStart);
                offset += amount;
            }
            if (rendered) {
                publishedTimeline.store(activeGraph->engine->frame_position(), std::memory_order_relaxed);
                updateSnapshots(*activeGraph);
            }
        } else if (validGraph && state == LiveTransportSnapshot::State::stopped &&
                   tailRendering.load(std::memory_order_acquire) &&
                   tailFramesLeft.load(std::memory_order_relaxed) != 0) {
            // Stop releases notes on the callback; bounded tail rendering preserves FX
            // memory for a short, deterministic safety window without holding transport.
            rendered = activeGraph->engine->render(left, right, frames);
            std::uint64_t remaining = tailFramesLeft.load(std::memory_order_relaxed);
            remaining = remaining > frames ? remaining - frames : 0;
            tailFramesLeft.store(remaining, std::memory_order_relaxed);
            if (remaining == 0) {
                tailRendering.store(false, std::memory_order_release);
                std::fill_n(left, frames, 0.0F);
                std::fill_n(right, frames, 0.0F);
            }
        } else {
            // Queue previews while paused/stopped; their per-target generation is
            // checked again on the first block that can render them.
            collectQueuedEvents(blockStart);
            if (validGraph) applyDueEvents(blockStart, blockEnd);
            if (activeGraph != nullptr && !validGraph)
                renderFailures.fetch_add(1, std::memory_order_relaxed);
        }
        if (!rendered) {
            std::fill_n(left, frames, 0.0F);
            std::fill_n(right, frames, 0.0F);
            renderFailures.fetch_add(1, std::memory_order_relaxed);
        }
        publishedMonotonic.store(blockEnd, std::memory_order_relaxed);
        transportSequence.fetch_add(1, std::memory_order_release);
        renderedCallbacks.fetch_add(1, std::memory_order_relaxed);
        renderedFrames.fetch_add(frames, std::memory_order_relaxed);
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
            if (device == nullptr || !device->parameters.contains(target.address.key)) return false;
            const ParamSpec* spec = findParameterSpec(device->kind, target.address.key);
            if (spec == nullptr || spec->readOnly || value < spec->min || value > spec->max) return false;
            if (spec->valueType != ParamValueType::continuous && std::floor(value) != value) return false;
            return true;
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] bool queueGesture(const LiveParameterGesture& gesture,
                                    LiveGesturePhase phase) noexcept {
        if (!validParameterValue(gesture.target, gesture.value)) return false;
        const std::uint32_t slot = findTarget(gesture.target, true);
        if (slot == std::numeric_limits<std::uint32_t>::max() || !std::isfinite(gesture.value)) return false;
        TargetRecord& target = targets[slot];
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
        if (!manualQueue.push(event)) {
            droppedManualEvents.fetch_add(1, std::memory_order_relaxed);
            if (phase == LiveGesturePhase::begin) target.gestureActive.store(false, std::memory_order_release);
            return false;
        }
        if (phase == LiveGesturePhase::cancel) {
            target.hasManualValue.store(false, std::memory_order_release);
        } else {
            target.manualValue.store(gesture.value, std::memory_order_relaxed);
            target.hasManualValue.store(true, std::memory_order_release);
        }
        if (phase == LiveGesturePhase::end || phase == LiveGesturePhase::cancel)
            target.gestureActive.store(false, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool submitAgent(const LiveParameterGesture& event) noexcept {
        const std::uint32_t slot = findTarget(event.target, true);
        if (slot == std::numeric_limits<std::uint32_t>::max() ||
            !validParameterValue(event.target, event.value)) {
            rejectedAgentEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        TargetRecord& target = targets[slot];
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
            const std::uint32_t count = record->frames.load(std::memory_order_relaxed);
            LiveTapSnapshot snapshot;
            snapshot.nodeId = record->nodeId;
            snapshot.firstFrame = record->firstFrame.load(std::memory_order_relaxed);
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
        std::lock_guard lock(statusMutex);
        if (const auto it = requestNames.find(result.request); it != requestNames.end()) {
            result.requestedBranch = it->second.first;
            result.requestedRevision = it->second.second;
        }
        if (const auto it = requestNames.find(result.activeRequest); it != requestNames.end()) {
            result.activeBranch = it->second.first;
            result.activeRevision = it->second.second;
        }
        result.error = lastError;
        if (result.error.empty() && failedRequest.load(std::memory_order_acquire) == result.request)
            result.error = "live committed parameter update was rejected";
        return result;
    }

    [[nodiscard]] std::vector<LiveParameterSnapshot> parameterSnapshots() const {
        std::vector<LiveParameterSnapshot> result;
        std::lock_guard lock(registryMutex);
        const std::size_t count = targetCount.load(std::memory_order_acquire);
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const TargetRecord& target = targets[i];
            if (!target.registered.load(std::memory_order_acquire)) continue;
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
                    snapshot.modulationSources.push_back({source->sourceDeviceId,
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

bool LiveRuntime::play() noexcept {
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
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
    impl_->playAfterPreparedSeek.store(false, std::memory_order_release);
    return impl_->transportCommand({TransportCommandType::pause, false, commandSequence,
                                    impl_->restartEpoch.load(std::memory_order_acquire)});
}
bool LiveRuntime::stop(bool preserveEffectTails) noexcept {
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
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
    const std::uint64_t commandSequence =
        impl_->transportCommandSequence.fetch_add(1, std::memory_order_acq_rel) + 1U;
    if (impl_->playAfterPreparedSeek.load(std::memory_order_acquire))
        impl_->playAfterSeekSequence.store(commandSequence, std::memory_order_release);
    return impl_->scheduleSeek(timelineFrame, std::nullopt);
}
bool LiveRuntime::set_loop(LoopRegion loop) noexcept {
    if (loop.endFrame <= loop.startFrame) return false;
    std::lock_guard lock(impl_->workerMutex);
    impl_->desiredLoop = loop;
    return impl_->queueBuildLocked(std::nullopt, std::nullopt, true);
}
bool LiveRuntime::clear_loop() noexcept {
    std::lock_guard lock(impl_->workerMutex);
    impl_->desiredLoop.reset();
    return impl_->queueBuildLocked(std::nullopt, std::nullopt, true);
}

bool LiveRuntime::start_pipewire(PipeWireConfig config) {
    if (config.sample_rate == 0) config.sample_rate = 48'000;
    return impl_->pipewire.start(config,
        [](void* context, float* left, float* right, std::uint32_t frames,
           std::uint32_t sampleRate) noexcept {
            auto* live = static_cast<LiveRuntime*>(context);
            return live->process(left, right, frames, sampleRate);
        }, this);
}
void LiveRuntime::stop_pipewire() noexcept { impl_->pipewire.stop(); }

bool LiveRuntime::process(float* left, float* right, std::uint32_t frames,
                          std::uint32_t sampleRate) noexcept {
    return impl_->process(left, right, frames, sampleRate);
}

LiveTransportSnapshot LiveRuntime::transport() const noexcept { return impl_->transportSnapshot(); }
LiveGraphStatus LiveRuntime::graph_status() const { return impl_->graphStatus(); }
std::vector<LiveParameterSnapshot> LiveRuntime::parameter_snapshots() const {
    return impl_->parameterSnapshots();
}
std::vector<LiveTrackMeter> LiveRuntime::track_meters() const { return impl_->trackMeters(); }
std::optional<LiveTapSnapshot> LiveRuntime::tap_snapshot(std::string_view nodeId) const {
    return impl_->tapSnapshot(nodeId);
}
LiveStats LiveRuntime::stats() const noexcept {
    LiveStats result;
    result.renderedCallbacks = impl_->renderedCallbacks.load(std::memory_order_relaxed);
    result.renderedFrames = impl_->renderedFrames.load(std::memory_order_relaxed);
    result.rejectedAgentEvents = impl_->rejectedAgentEvents.load(std::memory_order_relaxed);
    result.droppedManualEvents = impl_->droppedManualEvents.load(std::memory_order_relaxed);
    result.graphAdoptions = impl_->graphAdoptions.load(std::memory_order_relaxed);
    result.renderFailures = impl_->renderFailures.load(std::memory_order_relaxed);
    result.pipewire = impl_->pipewire.stats();
    return result;
}
std::string LiveRuntime::pipewire_error() const { return impl_->pipewire.last_error(); }

} // namespace divisi
