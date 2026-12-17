#include "session_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/catalog.hpp>
#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/live.hpp>
#include <divisi/freeze.hpp>
#include <divisi/external.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <exception>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <atomic>
#include <string_view>
#include <chrono>

namespace divisi {
namespace {

struct GestureParameterSpec {
    std::string unit;
    double minimum{};
    double maximum{};
    std::string valueType;
    double defaultValue{};
};

[[nodiscard]] std::optional<GestureParameterSpec> parameterSpec(
    const Project& project, const ParameterAddress& target) {
    const auto* device = findDevice(project, target.deviceId);
    if (!device) return std::nullopt;
    for (const auto& kind : deviceCatalog()) {
        if (kind.value("kind", std::string{}) != device->kind) continue;
        for (const auto& parameter : kind.value("parameters", nlohmann::json::array())) {
            if (parameter.value("key", std::string{}) == target.key) {
                return GestureParameterSpec{
                    parameter.value("unit", std::string{}),
                    parameter.value("min", 0.0),
                    parameter.value("max", 0.0),
                    parameter.value("value_type", std::string{"continuous"}),
                    parameter.value("default", 0.0),
                };
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<double> resolvedParameterValue(
    const Project& project, const ParameterAddress& target) {
    if (const auto* stored = findParameter(project, target)) return *stored;
    if (const auto* device = findDevice(project, target.deviceId);
        device && device->kind == "synth") {
        const auto parentKey = legacy_synth_parent_key(target.key);
        if (!parentKey.empty()) {
            const ParameterAddress parent{target.deviceId, std::string(parentKey)};
            if (const auto* value = findParameter(project, parent)) return *value;
        }
    }
    const auto spec = parameterSpec(project, target);
    if (!spec) return std::nullopt;
    return spec->defaultValue;
}

[[nodiscard]] bool validValue(std::string_view valueType, double minimum,
                              double maximum, double value) noexcept {
    if (!std::isfinite(value) || value < minimum || value > maximum) return false;
    if ((valueType == "discrete" || valueType == "toggle") && std::floor(value) != value) return false;
    return valueType != "toggle" || value == 0.0 || value == 1.0;
}

[[nodiscard]] bool validGestureValue(const GestureParameterSpec& spec, double value) noexcept {
    return validValue(spec.valueType, spec.minimum, spec.maximum, value);
}

constexpr std::size_t kMaximumGestureAutomationSamples = 4096;
constexpr std::int64_t kGestureTimeDenominator = 1'000'000'000;
constexpr std::int64_t kMaximumGestureWholeQuarterNotes =
    std::numeric_limits<std::int64_t>::max() / kGestureTimeDenominator;

[[nodiscard]] std::optional<MusicalTime> gestureTime(double quarterNotes) {
    if (!std::isfinite(quarterNotes) || quarterNotes < 0.0 ||
        quarterNotes > static_cast<double>(kMaximumGestureWholeQuarterNotes)) return std::nullopt;
    return MusicalTime(static_cast<std::int64_t>(std::llround(
        quarterNotes * static_cast<double>(kGestureTimeDenominator))),
        kGestureTimeDenominator);
}

[[nodiscard]] std::optional<std::uint64_t> gestureFrame(
    double quarterNotes, const TimelineClock& clock) noexcept {
    if (!std::isfinite(quarterNotes) || quarterNotes < 0.0) return std::nullopt;
    return clock.frame_at_qn_rt(static_cast<long double>(quarterNotes));
}
[[nodiscard]] std::optional<std::uint64_t> gestureFrame(
    const MusicalTime& time, const TimelineClock& clock) noexcept {
    try {
        return clock.frame_at(time);
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<MusicalTime> gestureTimeAtFrame(
    std::uint64_t frame, const TimelineClock& clock) noexcept {
    try {
        return clock.time_at_frame(frame);
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<double> automationValueAtFrame(
    const Automation& lane, std::uint64_t frame, const TimelineClock& clock) {
    if (lane.points.empty()) return std::nullopt;
    std::vector<std::uint64_t> frames;
    frames.reserve(lane.points.size());
    for (const auto& point : lane.points) {
        const auto pointFrame = gestureFrame(point.at, clock);
        if (!pointFrame) return std::nullopt;
        frames.push_back(*pointFrame);
    }
    if (frame < frames.front() || frame > frames.back()) return std::nullopt;
    if (frame == frames.back()) return lane.points.back().value;
    std::size_t leftIndex = 0;
    std::size_t rightIndex = frames.size();
    for (std::size_t i = 1; i < frames.size(); ++i) {
        if (frames[i] > frame) {
            rightIndex = i;
            break;
        }
        leftIndex = i;
    }
    if (lane.interpolation == "step" || rightIndex == frames.size() ||
        frames[rightIndex] <= frames[leftIndex]) return lane.points[leftIndex].value;
    const double alpha = static_cast<double>(frame - frames[leftIndex]) /
        static_cast<double>(frames[rightIndex] - frames[leftIndex]);
    return lane.points[leftIndex].value +
        (lane.points[rightIndex].value - lane.points[leftIndex].value) * alpha;
}

[[nodiscard]] std::optional<AutomationPoint> automationPointAtFrame(
    const Automation& original, std::uint64_t frame, double value,
    const TimelineClock& clock) {
    const auto at = gestureTimeAtFrame(frame, clock);
    if (!at) return std::nullopt;
    JsonExtensions extensions;
    for (const auto& point : original.points) {
        const auto pointFrame = gestureFrame(point.at, clock);
        if (pointFrame && *pointFrame == frame) {
            extensions = point.extensions;
            break;
        }
    }
    return AutomationPoint{*at, value, std::move(extensions)};
}

[[nodiscard]] bool sameAutomation(const Automation& left, const Automation& right) {
    if (left.id != right.id || left.target != right.target ||
        left.interpolation != right.interpolation ||
        left.extensions.rawValues != right.extensions.rawValues ||
        left.points.size() != right.points.size()) return false;
    for (std::size_t i = 0; i < left.points.size(); ++i) {
        const auto& a = left.points[i];
        const auto& b = right.points[i];
        if (!(a.at == b.at) || a.value != b.value ||
            a.extensions.rawValues != b.extensions.rawValues) return false;
    }
    return true;
}

[[nodiscard]] bool sameClockMaps(const Project& project, const TimelineClock& clock) noexcept {
    const auto& tempo = clock.tempo_map();
    if (project.tempoMap.size() != tempo.size()) return false;
    for (std::size_t i = 0; i < tempo.size(); ++i) {
        if (!(project.tempoMap[i].at == tempo[i].at) ||
            project.tempoMap[i].bpm != tempo[i].bpm) return false;
    }
    const auto& meter = clock.meter_map();
    if (project.timeSignatureMap.size() != meter.size()) return false;
    for (std::size_t i = 0; i < meter.size(); ++i) {
        if (!(project.timeSignatureMap[i].at == meter[i].at) ||
            project.timeSignatureMap[i].numerator != meter[i].numerator ||
            project.timeSignatureMap[i].denominator != meter[i].denominator) return false;
    }
    return true;
}

[[nodiscard]] bool liveClockRateMatches(
    LiveInspector* inspector, std::uint32_t sampleRate) noexcept {
    if (!inspector) return true;
    try {
        const auto context = inspector->active_live_tap_context();
        return context.transport.sampleRate == sampleRate;
    } catch (...) {
        return false;
    }
}


[[nodiscard]] SessionResult failure(std::string code, std::string message) {
    SessionResult result;
    result.code = std::move(code);
    result.message = std::move(message);
    return result;
}

[[nodiscard]] std::string exceptionMessage(const std::exception& error) {
    return error.what();
}

[[nodiscard]] std::string freshProjectId() {
    static std::atomic_uint64_t sequence{0};
    const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return "project-" + std::to_string(timestamp) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

} // namespace

nlohmann::json ObservationProvider::submitGroup(
    std::string_view method, const nlohmann::json& params,
    std::span<const Project> immutableSnapshots,
    const std::filesystem::path& projectRoot,
    const ClientContext& client) {
    (void)method;
    (void)params;
    (void)immutableSnapshots;
    (void)projectRoot;
    (void)client;
    return {{"error", {{"code", "CAPABILITY_MISSING"},
                       {"message", "group observations are not supported"}}}};
}

std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
ObservationProvider::auditionGroup(std::string_view jobId, const ClientContext& client,
                                  const std::filesystem::path& projectRoot) const {
    (void)jobId;
    (void)client;
    (void)projectRoot;
    return std::unexpected(ObservationAccessError{
        "CAPABILITY_MISSING", "audition groups are not supported by this provider"});
}
void ObservationProvider::revokeClient(std::string_view clientId) {
    (void)clientId;
}

Session::Impl::Impl(Repository repo, SessionOptions sessionOptions)
    : repository(std::make_unique<Repository>(std::move(repo))),
      options(std::move(sessionOptions)),
      initialLivePublicationActivated(!options.deferInitialLivePublication),
      ownerThread(std::this_thread::get_id()) {
    const auto metadata = repository->projectMetadata();
    activeBranch = metadata.defaultBranch.empty() ? "main" : metadata.defaultBranch;
    const auto branches = repository->branches();
    if (!options.preferredBranch.empty() && !options.preferredProjectId.empty() &&
        options.preferredProjectId == metadata.projectId) {
        const auto preferred = std::find_if(branches.begin(), branches.end(),
            [&](const BranchInfo& branch) { return branch.name == options.preferredBranch; });
        if (preferred != branches.end()) activeBranch = preferred->name;
    }
    for (const auto& branch : branches) {
        std::vector<RevisionInfo> ancestry;
        auto current = branch.headRevision;
        while (!current.empty()) {
            try {
                const auto revision = repository->revision(current);
                ancestry.push_back(revision);
                current = revision.parents.empty() ? std::string{} : revision.parents.front();
            } catch (...) {
                // Read metadata only; malformed ancestry cannot force snapshot materialization on open.
                break;
            }
        }
        std::reverse(ancestry.begin(), ancestry.end());
        auto& undo = undoStacks[branch.name];
        auto& redo = redoStacks[branch.name];
        for (const auto& revision : ancestry) {
            if (revision.branch != branch.name) continue;
            if (revision.historyAction == "edit") {
                if (revision.parents.empty()) continue;
                undo.push_back(revision.id);
                redo.clear();
            } else if (revision.historyAction == "undo") {
                const auto target = std::find(undo.begin(), undo.end(), revision.historyTarget);
                if (target != undo.end()) {
                    undo.erase(target);
                    redo.push_back(revision.historyTarget);
                }
            } else if (revision.historyAction == "redo") {
                const auto target = std::find(redo.begin(), redo.end(), revision.historyTarget);
                if (target != redo.end()) {
                    redo.erase(target);
                    undo.push_back(revision.historyTarget);
                }
            }
        }
    }
}

Session::Impl::~Impl() {
    if (!options.liveInspector) return;
    for (const auto& [tapId, capture] : tapCaptures) {
        (void)tapId;
        options.liveInspector->cancel_live_tap_capture(capture.liveCaptureId);
        options.liveInspector->release_live_tap_capture(capture.liveCaptureId);
    }
}

void Session::Impl::requireOwnerThread() const {
    if (std::this_thread::get_id() != ownerThread) {
        throw std::runtime_error("Session must be used on its owning control thread");
    }
}

bool Session::Impl::permitted(const ClientContext& client, Permission permission) const {
    return !revokedClients.contains(client.clientId) &&
           (client.trustedUser || client.permissions.contains(permission));
}

bool Session::Impl::canRead(const ClientContext& client, std::string_view branch) const {
    if (revokedClients.contains(client.clientId)) return false;
    if (client.trustedUser) return true;
    if (!client.permissions.contains(Permission::readProject) &&
        !client.permissions.contains(Permission::writeBranch) &&
        !client.permissions.contains(Permission::writeMain) &&
        !client.permissions.contains(Permission::createBranch)) return false;
    if (client.readableBranches.contains(branch)) return true;
    const auto owner = branchOwners.find(branch);
    return owner != branchOwners.end() && owner->second == client.clientId;
}

bool Session::Impl::canReadRevision(const ClientContext& client,
                                    std::string_view targetRevision) const {
    if (revokedClients.contains(client.clientId)) return false;
    if (client.trustedUser) return true;
    for (const auto& branch : repository->branches()) {
        if (!canRead(client, branch.name)) continue;
        auto current = branch.headRevision;
        std::set<std::string, std::less<>> visited;
        while (!current.empty() && visited.insert(current).second) {
            if (current == targetRevision) return true;
            try {
                const auto info = repository->revision(current);
                current = info.parents.empty() ? std::string{} : info.parents.front();
            } catch (...) {
                // A broken first-parent edge must not broaden a client's readable scope.
                break;
            }
        }
    }
    return false;
}

bool Session::Impl::branchContainsRevision(std::string_view branch,
                                           std::string_view targetRevision) const {
    std::string current;
    try {
        current = repository->head(branch).headRevision;
    } catch (...) {
        return false;
    }
    std::set<std::string, std::less<>> visited;
    while (!current.empty() && visited.insert(current).second) {
        if (current == targetRevision) return true;
        try {
            const auto info = repository->revision(current);
            current = info.parents.empty() ? std::string{} : info.parents.front();
        } catch (...) {
            return false;
        }
    }
    return false;
}

bool Session::Impl::canReadRevisionFromBranch(const ClientContext& client,
                                              std::string_view branch,
                                              std::string_view targetRevision) const {
    if (revokedClients.contains(client.clientId)) return false;
    if (!client.trustedUser) {
        return canRead(client, branch) && branchContainsRevision(branch, targetRevision);
    }
    std::string head;
    try {
        head = repository->head(branch).headRevision;
    } catch (...) {
        return false;
    }
    std::vector<std::string> pending{std::move(head)};
    std::set<std::string, std::less<>> visited;
    while (!pending.empty()) {
        auto current = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (current == targetRevision) return true;
        try {
            const auto info = repository->revision(current);
            pending.insert(pending.end(), info.parents.begin(), info.parents.end());
        } catch (...) {
            // Broken history edges cannot authorize a revision.
        }
    }
    return false;
}

bool Session::Impl::canWrite(const ClientContext& client, std::string_view branch) const {
    if (revokedClients.contains(client.clientId)) return false;
    if (client.liveEditScope) {
        const auto& scope = *client.liveEditScope;
        if (scope.branch.empty() || scope.trackId.empty() ||
            scope.trackId.find('/') != std::string::npos ||
            scope.branch != branch || scope.operations.empty() ||
            scope.deviceId.has_value() != scope.parameterId.has_value() ||
            scope.startQn.has_value() != scope.endQn.has_value() ||
            (scope.deviceId &&
             (scope.deviceId->empty() || scope.parameterId->empty() ||
              scope.deviceId->find('/') != std::string::npos ||
              scope.parameterId->find('/') != std::string::npos)) ||
            (scope.startQn &&
             (scope.startQn->denominator <= 0 || scope.endQn->denominator <= 0 ||
              scope.startQn->numerator < 0 || scope.endQn->numerator < 0 ||
              *scope.startQn >= *scope.endQn))) return false;
        for (const auto operation : scope.operations) {
            switch (operation) {
            case LiveEditOperation::parameterSet:
            case LiveEditOperation::automationPoints:
            case LiveEditOperation::trackNotes:
                break;
            default:
                return false;
            }
        }
        if (branch == "main") {
            return client.permissions.contains(Permission::writeMain) &&
                   !client.permissions.contains(Permission::writeBranch) &&
                   scope.mainWriteOptIn && scope.confirmedMainWrite;
        }
        return client.permissions.contains(Permission::writeBranch) &&
               !client.permissions.contains(Permission::writeMain) &&
               !scope.mainWriteOptIn && !scope.confirmedMainWrite;
    }
    if (client.trustedUser) return true;
    if (branch == "main") {
        return client.permissions.contains(Permission::writeMain) &&
               (client.writableBranches.empty() || client.writableBranches.contains("main"));
    }
    if (client.writableBranches.contains(branch) &&
        client.permissions.contains(Permission::writeBranch)) return true;
    const auto owner = branchOwners.find(branch);
    return owner != branchOwners.end() && owner->second == client.clientId &&
           (client.permissions.contains(Permission::writeBranch) ||
            client.permissions.contains(Permission::createBranch));
}

bool Session::Impl::canMerge(const ClientContext& client, std::string_view branch) const {
    if (revokedClients.contains(client.clientId)) return false;
    if (client.trustedUser) return true;
    return client.permissions.contains(Permission::merge) &&
           client.mergeTargets.contains(branch);
}

std::string Session::Impl::resolveBranch(std::string_view branch,
                                         const ClientContext& client) const {
    if (!branch.empty()) return std::string(branch);
    if (!client.trustedUser) throw std::runtime_error("a branch must be specified for an untrusted client");
    return activeBranch;
}

Project Session::Impl::loadAuthorized(const ClientContext& client,
                                      std::string_view branch,
                                      std::string_view revision) const {
    if (!canRead(client, branch)) throw std::runtime_error("permission denied for branch read");
    if (!revision.empty()) {
        if (!canReadRevisionFromBranch(client, branch, revision)) {
            throw std::runtime_error("permission denied for branch revision read");
        }
        return repository->loadRevision(revision);
    }
    return repository->loadRevision(repository->head(branch).headRevision);
}

std::shared_ptr<const DecodedAssets> Session::Impl::loadAssets(
    const Project& project, std::string* error) {
    std::string key;
    const auto append = [&key](std::string_view part) {
        key += std::to_string(part.size());
        key += ':';
        key.append(part);
        key += '|';
    };
    append(repository->root().generic_string());
    bool cacheable = true;
    for (const auto& asset : project.assets) {
        append(asset.id);
        append(asset.contentHash);
        append(asset.uri);
        append(std::to_string(asset.sampleRate));
        append(std::to_string(asset.channels));
        append(std::to_string(asset.frames));
        if (asset.contentHash.empty() || asset.uri != "assets/" + asset.contentHash) {
            cacheable = false;
        } else {
            try {
                if (!repository->verifyAsset(asset.contentHash)) cacheable = false;
            } catch (...) {
                cacheable = false;
            }
        }
    }
    if (cacheable) {
        if (const auto found = decodedAssetCache.find(key); found != decodedAssetCache.end()) {
            if (auto cached = found->second.lock()) return cached;
        }
    }
    auto decoded = load_project_assets(project, repository->root());
    if (!decoded) {
        if (error) *error = decoded.error().message;
        return {};
    }
    auto owned = std::make_shared<const DecodedAssets>(std::move(*decoded));
    if (cacheable) decodedAssetCache[key] = owned;
    return owned;
}

std::optional<std::string> Session::Impl::compile(const Project& project) {
    if (options.compileCandidate) {
        try {
            return options.compileCandidate(project);
        } catch (const std::exception& error) {
            return exceptionMessage(error);
        } catch (...) {
            return std::string("candidate compiler threw an unknown exception");
        }
    }
    std::string assetError;
    const auto decoded = loadAssets(project, &assetError);
    if (!decoded) return std::string("project asset loading failed: ") + assetError;
    const auto views = make_audio_asset_views(*decoded);
    EngineCompileOptions options;
    options.assets = views;
    EngineConfig engineConfig;
    engineConfig.sampleRate = static_cast<double>(project.sampleRate);
    std::string error;
    auto compiled = Engine::compile(project, engineConfig, options, &error);
    if (!compiled) return error.empty() ? std::optional<std::string>("engine compilation failed")
                                        : std::optional<std::string>(std::move(error));
    return std::nullopt;
}

std::string Session::Impl::newId(std::string_view prefix) {
    const auto metadata = repository->projectMetadata();
    return std::string(prefix) + "-" + metadata.projectId + "-" + std::to_string(nextId++);
}

std::string Session::Impl::author(const ClientContext& client) const {
    if (!client.clientId.empty()) return client.clientId;
    return client.trustedUser ? "user" : "client";
}

void Session::Impl::queueEvent(SessionEvent event) {
    pendingEvents.push_back(std::move(event));
}

void Session::Impl::notifyPending() {
    requireOwnerThread();
    std::vector<SessionEvent> events;
    std::vector<SessionObserver> sinks;
    {
        std::lock_guard lock(mutex);
        events.swap(pendingEvents);
        sinks.reserve(observers.size());
        for (const auto& [id, observer] : observers) {
            (void)id;
            sinks.push_back(observer);
        }
    }
    for (const auto& event : events) {
        for (const auto& observer : sinks) {
            try {
                if (observer) observer(event);
            } catch (...) {
                // Observer failures cannot roll back a durable project operation.
            }
        }
    }
}

bool Session::Impl::publish(std::string_view branch, std::string_view revision,
                            const Project& project, bool allowDeferredActivation,
                            std::string* failureCode, std::string* failureMessage) {
    const auto fail = [&](std::string code, std::string message) {
        if (failureCode) *failureCode = code;
        if (failureMessage) *failureMessage = message;
        try {
            queueEvent({SessionEventKind::requestFailed, {}, std::string(branch),
                        std::string(revision), {}, {}, 0, std::move(code), std::move(message)});
        } catch (...) {
            // Reporting failure must not turn an already durable edit into an exception.
        }
        return false;
    };
    if (!options.live) {
        return allowDeferredActivation
            ? fail("CAPABILITY_MISSING", "no Live sink is installed") : true;
    }
    if (branch != activeBranch) {
        return allowDeferredActivation
            ? fail("STALE", "active branch changed before Live handoff") : true;
    }
    if (options.deferInitialLivePublication && !initialLivePublicationActivated &&
        !allowDeferredActivation) return true;

    std::string assetError;
    std::shared_ptr<const DecodedAssets> decoded;
    try {
        decoded = loadAssets(project, &assetError);
    } catch (const std::exception& error) {
        return fail("ASSET_LOAD_FAILED", error.what());
    } catch (...) {
        return fail("ASSET_LOAD_FAILED", "asset loading failed with an unknown exception");
    }
    if (!decoded) {
        return fail("ASSET_LOAD_FAILED", assetError.empty()
            ? "project assets could not be resolved" : std::move(assetError));
    }
    try {
        auto immutable = std::make_shared<const Project>(project);
        LiveCommittedSnapshot snapshot;
        snapshot.project = std::move(immutable);
        snapshot.branch = std::string(branch);
        snapshot.revision = std::string(revision);
        snapshot.compileOptions.assets = make_audio_asset_views(*decoded);
        snapshot.compileOptions.engine.sampleRate = static_cast<double>(project.sampleRate);
        snapshot.compileOptions.assetOwner = decoded;
        if (!options.live->publish_committed_snapshot(std::move(snapshot))) {
            return fail("LIVE_PUBLISH_REJECTED",
                "Live sink rejected the committed snapshot; durable history is unchanged");
        }
    } catch (const std::exception& error) {
        return fail("LIVE_PUBLISH_FAILED", error.what());
    } catch (...) {
        return fail("LIVE_PUBLISH_FAILED", "Live sink failed with an unknown exception");
    }
    return true;
}

std::pair<std::string, std::uint64_t> Session::Impl::generationFor(
    std::string_view branch, const ParameterAddress& target) const {
    const auto address = formatParameterAddress(target);
    const auto found = generations.find({std::string(branch), address});
    return {address, found == generations.end() ? 0 : found->second};
}

bool Session::Impl::generationsMatch(const StagedTransaction& transaction,
                                     std::string* conflictTarget) const {
    for (const auto& [address, observed] : transaction.generations) {
        const auto found = generations.find({transaction.branch, address});
        const auto current = found == generations.end() ? 0 : found->second;
        if (current != observed) {
            if (conflictTarget) *conflictTarget = address;
            return false;
        }
    }
    for (const auto& deviceId : transaction.dependencyDevices) {
        const auto prefix = deviceId + "/";
        for (const auto& [key, current] : generations) {
            if (key.first != transaction.branch || !std::string_view(key.second).starts_with(prefix)) continue;
            const auto recorded = std::find_if(transaction.generations.begin(), transaction.generations.end(),
                [&](const auto& entry) { return entry.first == key.second; });
            const auto observed = recorded == transaction.generations.end() ? 0 : recorded->second;
            if (current != observed) {
                if (conflictTarget) *conflictTarget = key.second;
                return false;
            }
        }
    }
    return true;
}

SessionResult Session::Impl::commitCandidate(const ClientContext& client,
                                             std::string_view branch,
                                             std::string_view expectedHead,
                                             Project candidate,
                                             const Project& before,
                                             std::string label,
                                             std::vector<std::string> additionalParents,
                                             bool recordUndo,
                                             bool allowMerge,
                                             std::string_view completingGesture,
                                             std::string historyAction,
                                             std::string historyTarget,
                                             VerifiedMutationCapability capability) {
    if (!canWrite(client, branch) && !(allowMerge && canMerge(client, branch))) {
        return failure("PERMISSION_DENIED", "client cannot write or merge into this branch");
    }
    if (!(client.trustedUser && client.externalRecoveryAllowed)) {
        const ExternalDependencyIds dependencyChange =
            inspectDestructiveExternalDependencyChanges(before, candidate);
        if (!dependencyChange.deviceIds.empty()) {
            std::string message =
                "unresolved external dependencies prevent destructive removal; an explicit trusted host recovery grant is required";
            for (const std::string& deviceId : dependencyChange.deviceIds) {
                message += " device_id=" + deviceId;
            }
            for (const std::string& trackId : dependencyChange.trackIds) {
                message += " track_id=" + trackId;
            }
            auto result = failure("UNRESOLVED_DEPENDENCY", std::move(message));
            result.branch = std::string(branch);
            result.revisionId = std::string(expectedHead);
            if (!dependencyChange.deviceIds.empty()) result.deviceId = dependencyChange.deviceIds.front();
            if (!dependencyChange.trackIds.empty()) result.trackId = dependencyChange.trackIds.front();
            return result;
        }
    }
    const bool verifiedMerge = allowMerge && !additionalParents.empty() &&
        verifiedProtectedHistoryMerge(*repository, before, candidate, additionalParents);
    if (capability != VerifiedMutationCapability::verifiedFreeze &&
        capability != VerifiedMutationCapability::verifiedHistory && !verifiedMerge) {
        if (const auto conflict = frozenSourceMutationConflict(before, candidate)) {
            auto result = failure("FROZEN_SOURCE_LOCKED",
                                  "track " + *conflict +
                                      " has a pre-fader freeze; explicitly unfreeze it before changing its source closure");
            result.branch = std::string(branch);
            result.revisionId = std::string(expectedHead);
            return result;
        }
    }
    if (capability != VerifiedMutationCapability::verifiedRecording &&
        capability != VerifiedMutationCapability::verifiedHistory && !verifiedMerge) {
        if (const auto conflict = playbackMaskMutationConflict(before, candidate)) {
            auto result = failure("PLAYBACK_MASK_LOCKED", *conflict);
            result.branch = std::string(branch);
            result.revisionId = std::string(expectedHead);
            return result;
        }
    }
    std::optional<LiveEditChange> scopedChange;
    if (client.liveEditScope) {
        if (allowMerge) {
            return failure("PERMISSION_DENIED", "live-edit scopes cannot commit merge candidates");
        }
        const auto validation = validateLiveEditCandidate(
            *client.liveEditScope, branch, before, candidate);
        if (!validation.allowed || !validation.change) {
            return failure("PERMISSION_DENIED",
                           validation.reason.empty()
                               ? "candidate is outside the granted live-edit scope"
                               : validation.reason);
        }
        scopedChange = validation.change;
    }
    const auto head = repository->head(branch);
    if (head.headRevision != expectedHead) {
        auto result = failure("STALE_REVISION", "branch head changed before commit");
        result.branch = std::string(branch);
        result.revisionId = head.headRevision;
        return result;
    }
    const auto controlValidation = validate(candidate);
    if (!controlValidation.ok()) {
        auto result = failure("INVALID_EDIT", "candidate failed project validation");
        result.branch = std::string(branch);
        return result;
    }
    if (const auto conflict = timelineLeaseConflict(branch, before, candidate)) {
        auto result = failure("HUMAN_OVERRIDE", *conflict);
        result.branch = std::string(branch);
        result.revisionId = head.headRevision;
        return result;
    }
    if (const auto compileError = compile(candidate)) {
        const ExternalDependencyDiagnostic externalDiagnostic =
            inspectExternalDependencyDiagnostic(candidate, *compileError);
        const bool externalUnresolved = externalDiagnostic.unresolved;
        const bool unresolved = externalUnresolved ||
            compileError->find("asset loading failed") != std::string::npos ||
            compileError->starts_with("unsupported_device_algorithm_version:");
        std::string diagnostic = *compileError;
        if (externalUnresolved && !externalDiagnostic.affected.empty()) {
            diagnostic += " (affected external dependencies:";
            for (const std::string& deviceId : externalDiagnostic.affected.deviceIds) {
                const auto track = std::find_if(externalDiagnostic.affected.trackIds.begin(),
                    externalDiagnostic.affected.trackIds.end(), [&](const std::string& trackId) {
                        const Track* value = findTrack(candidate, trackId);
                        return value != nullptr &&
                            std::find(value->deviceIds.begin(), value->deviceIds.end(), deviceId) !=
                                value->deviceIds.end();
                    });
                if (track == externalDiagnostic.affected.trackIds.end()) {
                    diagnostic += " device '" + deviceId + "' (unattached)";
                } else {
                    diagnostic += " device '" + deviceId + "' on track '" + *track + "'";
                }
            }
            diagnostic += ")";
        }
        auto result = failure(unresolved ? "UNRESOLVED_DEPENDENCY" : "INVALID_EDIT",
            "candidate failed engine compilation: " +
                std::move(diagnostic));
        result.branch = std::string(branch);
        return result;
    }

    const auto touchedTargets = semanticallyChangedTargets(before, candidate);
    std::vector<std::string> conflictingGestures;
    for (const auto& [token, gesture] : gestures) {
        if (gesture.branch != branch || token == completingGesture) continue;
        const auto previousValue = resolvedParameterValue(before, gesture.target);
        const auto candidateValue = resolvedParameterValue(candidate, gesture.target);
        if (touchedTargets.contains(gesture.target) ||
            !previousValue || *previousValue != gesture.startValue ||
            !candidateValue || *candidateValue != gesture.startValue) {
            conflictingGestures.push_back(token);
        }
    }

    if (!conflictingGestures.empty() && !client.trustedUser) {
        const auto& gesture = gestures.at(conflictingGestures.front());
        auto result = failure("HUMAN_OVERRIDE",
                              "remote edit conflicts with an active human gesture; the branch was not changed");
        result.branch = std::string(branch);
        result.revisionId = std::string(expectedHead);
        result.target = gesture.formattedTarget;
        result.gestureToken = gesture.token;
        result.generation = gesture.generation;
        return result;
    }
    for (const auto& token : conflictingGestures) {
        const auto active = gestures.find(token);
        if (active == gestures.end()) continue;
        const auto gesture = active->second;
        const auto previousValue = resolvedParameterValue(before, gesture.target);
        const double restoreValue = previousValue.value_or(gesture.startValue);
        if (options.live && !options.live->parameter_gesture_cancel(
                LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                     restoreValue, liveFrameNow})) {
            auto result = failure("HUMAN_OVERRIDE",
                                  "target conflict could not be cleared in Live; retry or cancel the gesture");
            result.branch = std::string(branch);
            result.revisionId = std::string(expectedHead);
            result.gestureToken = gesture.token;
            result.generation = gesture.generation;
            return result;
        }
        queueEvent({SessionEventKind::gestureCancelled, client.clientId, gesture.branch,
                    std::string(expectedHead), {}, gesture.formattedTarget, gesture.generation,
                    "HUMAN_OVERRIDE", "gesture was cancelled before its target changed"});
        gestures.erase(active);
    }

    candidate.revisionId.clear();
    candidate.parentRevisionId = std::string(expectedHead);
    const auto committed = repository->commit(branch, expectedHead, std::move(candidate),
        CommitInfo{author(client), std::move(label), std::move(additionalParents),
                   std::move(historyAction), std::move(historyTarget)});
    for (auto& [token, gesture] : gestures) {
        (void)token;
        if (gesture.branch == branch) gesture.baseRevision = committed.id;
    }
    if (recordUndo) {
        undoStacks[std::string(branch)].push_back(committed.id);
        redoStacks[std::string(branch)].clear();
    }
    if (options.live && branch == activeBranch) {
        const auto committedProject = repository->loadRevision(committed.id);
        publish(branch, committed.id, committedProject);
    }
    queueEvent({SessionEventKind::revisionCommitted, client.clientId,
                std::string(branch), committed.id, {}, {}, 0, {}, {}});

    SessionResult result;
    result.ok = true;
    result.branch = std::string(branch);
    result.revisionId = committed.id;
    result.transactionId = newId("commit");
    result.liveEditChange = std::move(scopedChange);
    return result;
}

std::optional<std::string> Session::Impl::timelineLeaseConflict(
    std::string_view branch, const Project& before, const Project& candidate) const {
    std::vector<const TimelineLeasePin*> activePins;
    std::set<std::string, std::less<>> requiredClips;
    std::set<std::string, std::less<>> requiredPatterns;
    std::set<std::pair<std::string, std::string>> requiredNotes;
    std::set<std::string, std::less<>> requiredTracks;
    std::set<std::string, std::less<>> requiredAutomation;
    for (const auto& [token, lease] : timelineLeases) {
        (void)token;
        if (lease.branch != branch) continue;
        for (const auto& pin : lease.pins) {
            activePins.push_back(&pin);
            if (pin.note) {
                requiredPatterns.insert(pin.patternId);
                requiredNotes.emplace(pin.patternId, pin.id);
            } else if (pin.collection == "tracks") {
                requiredTracks.insert(pin.id);
            } else if (pin.collection == "automation") {
                requiredAutomation.insert(pin.id);
            } else {
                requiredClips.insert(pin.id);
            }
        }
    }
    if (activePins.empty()) return std::nullopt;

    const auto beforeJson = toJson(before);
    const auto candidateJson = toJson(candidate);
    struct SnapshotIndex {
        std::map<std::string, const nlohmann::json*, std::less<>> clips;
        std::map<std::pair<std::string, std::string>, const nlohmann::json*> notes;
        std::map<std::string, const nlohmann::json*, std::less<>> tracks;
        std::map<std::string, const nlohmann::json*, std::less<>> automation;
    };
    const auto indexObjects = [&](const nlohmann::json& encoded) {
        SnapshotIndex index;
        const auto clips = encoded.find("clips");
        if (clips != encoded.end() && clips->is_array()) {
            for (const auto& item : *clips) {
                if (!item.is_object()) continue;
                auto id = item.value("id", std::string{});
                if (requiredClips.contains(id)) index.clips.emplace(std::move(id), &item);
            }
        }
        const auto tracks = encoded.find("tracks");
        if (tracks != encoded.end() && tracks->is_array()) {
            for (const auto& item : *tracks) {
                if (!item.is_object()) continue;
                auto id = item.value("id", std::string{});
                if (requiredTracks.contains(id)) index.tracks.emplace(std::move(id), &item);
            }
        }
        const auto automation = encoded.find("automation");
        if (automation != encoded.end() && automation->is_array()) {
            for (const auto& item : *automation) {
                if (!item.is_object()) continue;
                auto id = item.value("id", std::string{});
                if (requiredAutomation.contains(id)) index.automation.emplace(std::move(id), &item);
            }
        }
        const auto patterns = encoded.find("patterns");
        if (patterns == encoded.end() || !patterns->is_array()) return index;
        for (const auto& pattern : *patterns) {
            if (!pattern.is_object()) continue;
            const auto patternId = pattern.value("id", std::string{});
            if (!requiredPatterns.contains(patternId)) continue;
            const auto notes = pattern.find("notes");
            if (notes == pattern.end() || !notes->is_array()) continue;
            for (const auto& note : *notes) {
                if (!note.is_object()) continue;
                auto noteId = note.value("id", std::string{});
                const auto key = std::pair{patternId, noteId};
                if (requiredNotes.contains(key)) index.notes.emplace(key, &note);
            }
        }
        return index;
    };
    const auto beforeIndex = indexObjects(beforeJson);
    const auto candidateIndex = indexObjects(candidateJson);
    const auto valueFor = [](const SnapshotIndex& index, const TimelineLeasePin& pin)
        -> const nlohmann::json* {
        if (pin.collection == "tracks") {
            const auto found = index.tracks.find(pin.id);
            return found == index.tracks.end() ? nullptr : found->second;
        }
        if (pin.collection == "automation") {
            const auto found = index.automation.find(pin.id);
            return found == index.automation.end() ? nullptr : found->second;
        }
        if (!pin.note) {
            const auto found = index.clips.find(pin.id);
            return found == index.clips.end() ? nullptr : found->second;
        }
        const auto found = index.notes.find({pin.patternId, pin.id});
        return found == index.notes.end() ? nullptr : found->second;
    };
    for (const auto* pin : activePins) {
        const auto* prior = valueFor(beforeIndex, *pin);
        const auto* next = valueFor(candidateIndex, *pin);
        if (!prior || *prior != pin->snapshot || !next || *next != *prior) {
            if (pin->note) return "pattern:" + pin->patternId + "/note:" + pin->id;
            if (pin->collection == "tracks") return "track:" + pin->id;
            if (pin->collection == "automation") return "automation:" + pin->id;
            return "clip:" + pin->id;
        }
    }
    return std::nullopt;
}


std::unique_ptr<Session> Session::createNew(const std::filesystem::path& root,
                                            Project initialProject,
                                            SessionOptions options) {
    options.preferredBranch.clear();
    options.preferredProjectId.clear();
    if (initialProject.id.empty()) initialProject.id = freshProjectId();
    if (initialProject.name.empty()) initialProject.name = "Untitled";
    initialProject.revisionId.clear();
    initialProject.parentRevisionId.clear();
    if (initialProject.tracks.empty()) {
        Track master;
        master.id = "master-" + initialProject.id;
        master.name = "Master";
        master.kind = TrackKind::master;
        master.order = 0;
        initialProject.tracks.push_back(std::move(master));
    }
    if (!validate(initialProject).ok()) throw std::invalid_argument("initial project is invalid");
    auto repository = Repository::create(root, std::move(initialProject));
    auto session = std::unique_ptr<Session>(new Session(std::make_unique<Impl>(std::move(repository),
                                                                               std::move(options))));
    const auto head = session->impl_->repository->head(session->impl_->activeBranch);
    if (session->impl_->options.live) {
        const auto project = session->impl_->repository->loadRevision(head.headRevision);
        session->impl_->publish(session->impl_->activeBranch, head.headRevision, project);
    }
    session->impl_->queueEvent({SessionEventKind::projectOpened, "user",
                                session->impl_->activeBranch, head.headRevision, {}, {}, 0, {}, {}});
    session->impl_->notifyPending();
    return session;
}

std::unique_ptr<Session> Session::createDemo(const std::filesystem::path& root,
                                             SessionOptions options) {
    return createNew(root, make_demo_project(), std::move(options));
}

std::unique_ptr<Session> Session::open(const std::filesystem::path& root,
                                       SessionOptions options) {
    auto repository = Repository::open(root);
    auto session = std::unique_ptr<Session>(new Session(std::make_unique<Impl>(std::move(repository),
                                                                               std::move(options))));
    const auto head = session->impl_->repository->head(session->impl_->activeBranch);
    if (session->impl_->options.live) {
        const auto project = session->impl_->repository->loadRevision(head.headRevision);
        if (!validate(project).ok()) throw std::runtime_error("repository head contains an invalid project");
        session->impl_->publish(session->impl_->activeBranch, head.headRevision, project);
    }
    session->impl_->queueEvent({SessionEventKind::projectOpened, "user",
                                session->impl_->activeBranch, head.headRevision, {}, {}, 0, {}, {}});
    session->impl_->notifyPending();
    return session;
}

Session::Session(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&&) noexcept = default;
Session::~Session() = default;

Project Session::snapshot(const ClientContext& client, std::string_view branch,
                          std::string_view revision) const {
    impl_->requireOwnerThread();
    const auto name = impl_->resolveBranch(branch, client);
    return impl_->loadAuthorized(client, name, revision);
}

std::string Session::snapshotJson(const ClientContext& client, std::string_view branch,
                                  std::string_view revision) const {
    return encodeProject(snapshot(client, branch, revision));
}

SessionState Session::state(const ClientContext& client) const {
    impl_->requireOwnerThread();
    const auto branch = impl_->resolveBranch({}, client);
    if (!impl_->canRead(client, branch)) throw std::runtime_error("permission denied for branch state");
    const auto metadata = impl_->repository->projectMetadata();
    const auto head = impl_->repository->head(branch);
    SessionState state;
    state.projectRoot = impl_->repository->root();
    state.assetRoot = state.projectRoot / "assets";
    state.projectId = metadata.projectId;
    state.projectName = metadata.name;
    state.activeBranch = branch;
    state.headRevision = head.headRevision;
    state.currentRevision = head.headRevision;
    state.dirty = std::any_of(impl_->gestures.begin(), impl_->gestures.end(),
        [&](const auto& entry) { return entry.second.branch == branch; });
    return state;
}

std::filesystem::path Session::projectRoot() const {
    impl_->requireOwnerThread();
    return impl_->repository->root();
}

std::filesystem::path Session::assetRoot() const {
    impl_->requireOwnerThread();
    return impl_->repository->root() / "assets";
}

SessionResult Session::activateDeferredLivePublication(const ClientContext& client) {
    impl_->requireOwnerThread();
    if (!client.trustedUser || impl_->revokedClients.contains(client.clientId)) {
        return failure("PERMISSION_DENIED", "only an active trusted Studio client may activate the Live graph");
    }
    if (!impl_->options.live) {
        return failure("CAPABILITY_MISSING", "no Live sink is installed");
    }
    if (impl_->initialLivePublicationAttemptInProgress &&
        !impl_->initialLivePublicationActivated) {
        return failure("ACTIVATION_IN_PROGRESS", "Live handoff activation is already in progress");
    }

    const auto branch = impl_->activeBranch;
    std::string revision;
    const auto resultFor = [&](SessionResult result) {
        result.branch = branch;
        result.revisionId = revision;
        return result;
    };
    const auto success = [&] {
        SessionResult result;
        result.ok = true;
        return resultFor(std::move(result));
    };
    const auto alreadyActivated = !impl_->options.deferInitialLivePublication ||
                                 impl_->initialLivePublicationActivated;
    if (alreadyActivated) {
        try {
            revision = impl_->repository->head(branch).headRevision;
            return success();
        } catch (const std::exception& error) {
            return resultFor(failure("BRANCH_READ_FAILED", error.what()));
        } catch (...) {
            return resultFor(failure("BRANCH_READ_FAILED", "could not read the active branch head"));
        }
    }

    impl_->initialLivePublicationAttemptInProgress = true;
    struct AttemptReset {
        Impl& impl;
        ~AttemptReset() { impl.initialLivePublicationAttemptInProgress = false; }
    } reset{*impl_};
    const auto notifySafely = [&]() noexcept {
        try {
            impl_->notifyPending();
        } catch (...) {
            // Observer delivery cannot change the Live handoff result.
        }
    };
    try {
        const auto head = impl_->repository->head(branch);
        revision = head.headRevision;
        const auto project = impl_->repository->loadRevision(revision);
        const auto validation = validate(project);
        if (!validation.ok()) {
            return resultFor(failure("INVALID_PROJECT",
                "current branch head failed project validation"));
        }
        std::string publishErrorCode;
        std::string publishErrorMessage;
        const bool accepted = impl_->publish(branch, revision, project, true,
                                              &publishErrorCode, &publishErrorMessage);
        if (!accepted) {
            auto result = failure(
                publishErrorCode.empty() ? "LIVE_PUBLISH_REJECTED" : publishErrorCode,
                publishErrorMessage.empty()
                    ? "Live sink did not accept the selected branch head"
                    : std::move(publishErrorMessage));
            notifySafely();
            return resultFor(std::move(result));
        }
        impl_->initialLivePublicationActivated = true;
        notifySafely();
        return success();
    } catch (const std::exception& error) {
        return resultFor(failure("ACTIVATION_FAILED", error.what()));
    } catch (...) {
        return resultFor(failure("ACTIVATION_FAILED",
            "Live handoff activation failed with an unknown exception"));
    }
}

bool Session::hasLiveTapInspector() const noexcept {
    return impl_ && impl_->options.liveInspector != nullptr;
}

std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
Session::auditionGroup(std::string_view jobId, const ClientContext& client) const {
    impl_->requireOwnerThread();
    if (!client.trustedUser || impl_->revokedClients.contains(client.clientId)) {
        return std::unexpected(ObservationAccessError{
            "FORBIDDEN", "trusted active in-process access is required"});
    }
    if (!impl_->options.observations) {
        return std::unexpected(ObservationAccessError{
            "CAPABILITY_MISSING", "no observation provider is installed"});
    }
    return impl_->options.observations->auditionGroup(
        jobId, client, impl_->repository->root());
}

std::vector<BranchSnapshot> Session::branches(const ClientContext& client) const {
    impl_->requireOwnerThread();
    std::vector<BranchSnapshot> result;
    for (const auto& branch : impl_->repository->branches()) {
        if (!impl_->canRead(client, branch.name)) continue;
        result.push_back({branch.name, branch.headRevision, branch.author, branch.createdAtUnixMs});
    }
    return result;
}

nlohmann::json Session::diff(const ClientContext& client, std::string_view branch,
                             std::string_view baseRevision,
                             std::string_view candidateRevision,
                             std::size_t offset, std::size_t limit) const {
    impl_->requireOwnerThread();
    if (limit > 1000) throw std::invalid_argument("diff page limit exceeds 1000");
    auto before = impl_->loadAuthorized(client, branch, baseRevision);
    auto after = impl_->loadAuthorized(client, branch, candidateRevision);
    const auto page = history::diffPage(before, after, offset, limit);
    nlohmann::json changes = nlohmann::json::array();
    for (const auto& change : page.changes) {
        changes.push_back({
            {"selector", history::selectorToJson(change.selector)},
            {"before", change.before ? *change.before : nlohmann::json(nullptr)},
            {"after", change.after ? *change.after : nlohmann::json(nullptr)},
        });
    }
    return {
        {"branch", std::string(branch)},
        {"base_revision", std::string(baseRevision)},
        {"candidate_revision", std::string(candidateRevision)},
        {"offset", page.offset},
        {"total", page.total},
        {"has_more", page.hasMore()},
        {"changes", std::move(changes)},
    };
}

bool Session::canUndo(const ClientContext& client, std::string_view branch) const {
    impl_->requireOwnerThread();
    try {
        const auto selected = impl_->resolveBranch(branch, client);
        const auto found = impl_->undoStacks.find(selected);
        return impl_->canWrite(client, selected) &&
               found != impl_->undoStacks.end() && !found->second.empty();
    } catch (...) {
        return false;
    }
}

bool Session::canRedo(const ClientContext& client, std::string_view branch) const {
    impl_->requireOwnerThread();
    try {
        const auto selected = impl_->resolveBranch(branch, client);
        const auto found = impl_->redoStacks.find(selected);
        return impl_->canWrite(client, selected) &&
               found != impl_->redoStacks.end() && !found->second.empty();
    } catch (...) {
        return false;
    }
}

std::pair<std::string, SessionResult> Session::beginTimelineObjectLease(
    const ClientContext& client, std::string_view branchName, std::string_view expectedHead,
    const std::vector<std::string>& clipIds, std::string_view noteClipId,
    std::string_view notePatternId, const std::vector<std::string>& noteIds,
    const std::vector<std::string>& trackIds,
    const std::vector<std::string>& automationIds) {
    impl_->requireOwnerThread();
    if (!client.trustedUser || client.clientId != "studio" ||
        impl_->revokedClients.contains(client.clientId)) {
        return {{}, failure("PERMISSION_DENIED", "timeline object leases are restricted to trusted Studio")};
    }
    try {
        const auto branch = impl_->resolveBranch(branchName, client);
        const auto head = impl_->repository->head(branch).headRevision;
        if (head != expectedHead)
            return {{}, failure("STALE_REVISION", "timeline gesture base no longer matches the branch head")};
        if (!impl_->canWrite(client, branch))
            return {{}, failure("PERMISSION_DENIED", "Studio cannot edit this timeline branch")};
        const bool hasNoteTarget = !noteClipId.empty() || !notePatternId.empty() || !noteIds.empty();
        if (hasNoteTarget && (noteClipId.empty() || notePatternId.empty() || noteIds.empty()))
            return {{}, failure("INVALID_REQUEST", "note lease requires a clip, pattern, and note IDs")};
        if (clipIds.empty() && !hasNoteTarget && trackIds.empty() && automationIds.empty())
            return {{}, failure("INVALID_REQUEST", "timeline object lease has no targets")};

        const auto project = impl_->loadAuthorized(client, branch);
        const auto encoded = toJson(project);
        std::set<std::string, std::less<>> requiredClipIds(clipIds.begin(), clipIds.end());
        if (hasNoteTarget) requiredClipIds.insert(std::string(noteClipId));
        std::map<std::string, const nlohmann::json*, std::less<>> clipSnapshots;
        const auto clips = encoded.find("clips");
        if (clips != encoded.end() && clips->is_array()) {
            for (const auto& item : *clips) {
                if (!item.is_object()) continue;
                auto id = item.value("id", std::string{});
                if (requiredClipIds.contains(id)) clipSnapshots.emplace(std::move(id), &item);
            }
        }
        std::vector<Impl::TimelineLeasePin> pins;
        std::set<std::string, std::less<>> pinnedClipIds;
        const auto appendClip = [&](std::string_view id) -> bool {
            if (id.empty()) return false;
            const std::string clipId(id);
            if (pinnedClipIds.contains(clipId)) return true;
            const auto clip = clipSnapshots.find(clipId);
            if (clip == clipSnapshots.end()) return false;
            pinnedClipIds.insert(clipId);
            pins.push_back({false, clipId, {}, *clip->second});
            return true;
        };
        for (const auto& id : clipIds) {
            if (!appendClip(id))
                return {{}, failure("INVALID_EDIT", "selected timeline clip does not exist: " + id)};
        }
        const auto appendObjects = [&](const std::vector<std::string>& ids,
                                       std::string_view collection,
                                       std::string_view objectName) -> std::optional<std::string> {
            if (ids.empty()) return std::nullopt;
            std::set<std::string, std::less<>> seen;
            for (const auto& id : ids) {
                if (id.empty() || !seen.insert(id).second)
                    return "timeline " + std::string(objectName) +
                        " lease contains an empty or duplicate ID";
            }
            const auto values = encoded.find(std::string(collection));
            if (values == encoded.end() || !values->is_array())
                return "timeline " + std::string(objectName) + " collection does not exist";
            std::map<std::string, const nlohmann::json*, std::less<>> snapshots;
            for (const auto& item : *values) {
                if (!item.is_object()) continue;
                auto id = item.value("id", std::string{});
                if (seen.contains(id)) snapshots.emplace(std::move(id), &item);
            }
            for (const auto& id : ids) {
                const auto found = snapshots.find(id);
                if (found == snapshots.end())
                    return "selected timeline " + std::string(objectName) +
                        " does not exist: " + id;
                pins.push_back({false, id, {}, *found->second, std::string(collection)});
            }
            return std::nullopt;
        };
        if (const auto error = appendObjects(trackIds, "tracks", "track"))
            return {{}, failure("INVALID_EDIT", *error)};
        if (const auto error = appendObjects(automationIds, "automation", "automation lane"))
            return {{}, failure("INVALID_EDIT", *error)};
        for (const auto& id : automationIds) {
            const auto activeCapture = std::find_if(impl_->gestures.begin(), impl_->gestures.end(),
                [&](const auto& entry) {
                    const auto& active = entry.second;
                    return active.branch == branch && active.automationLaneId == id;
                });
            if (activeCapture != impl_->gestures.end())
                return {{}, failure("HUMAN_OVERRIDE",
                    "automation lane is already controlled by a parameter write gesture")};
        }
        if (hasNoteTarget) {
            if (!appendClip(noteClipId))
                return {{}, failure("INVALID_EDIT", "note lease parent clip does not exist")};
            const std::string targetPattern(notePatternId);
            const auto parent = clipSnapshots.find(std::string(noteClipId));
            if (parent == clipSnapshots.end() ||
                parent->second->value("pattern_id", std::string{}) != targetPattern)
                return {{}, failure("HUMAN_OVERRIDE", "note pattern is no longer mapped by its parent clip")};
            const auto patterns = encoded.find("patterns");
            if (patterns == encoded.end() || !patterns->is_array())
                return {{}, failure("INVALID_EDIT", "note lease pattern does not exist")};
            const auto pattern = std::find_if(patterns->begin(), patterns->end(),
                [&](const nlohmann::json& item) {
                    return item.is_object() && item.value("id", std::string{}) == targetPattern;
                });
            if (pattern == patterns->end() || !pattern->contains("notes") ||
                !pattern->at("notes").is_array())
                return {{}, failure("INVALID_EDIT", "note lease pattern has no note list")};
            std::set<std::string, std::less<>> seenNotes;
            for (const auto& id : noteIds) {
                if (id.empty() || !seenNotes.insert(id).second)
                    return {{}, failure("INVALID_REQUEST", "note lease contains an empty or duplicate ID")};
            }
            std::map<std::string, const nlohmann::json*, std::less<>> noteSnapshots;
            for (const auto& note : pattern->at("notes")) {
                if (!note.is_object()) continue;
                auto id = note.value("id", std::string{});
                if (seenNotes.contains(id)) noteSnapshots.emplace(std::move(id), &note);
            }
            for (const auto& id : noteIds) {
                const auto note = noteSnapshots.find(id);
                if (note == noteSnapshots.end())
                    return {{}, failure("INVALID_EDIT", "selected timeline note does not exist: " + id)};
                pins.push_back({true, id, targetPattern, *note->second});
            }
        }
        std::set<std::string, std::less<>> activeClips;
        std::set<std::pair<std::string, std::string>> activeNotes;
        std::set<std::string, std::less<>> activeTracks;
        std::set<std::string, std::less<>> activeAutomation;
        for (const auto& [token, active] : impl_->timelineLeases) {
            (void)token;
            if (active.branch != branch) continue;
            for (const auto& pin : active.pins) {
                if (pin.note) activeNotes.emplace(pin.patternId, pin.id);
                else if (pin.collection == "tracks") activeTracks.insert(pin.id);
                else if (pin.collection == "automation") activeAutomation.insert(pin.id);
                else activeClips.insert(pin.id);
            }
        }
        for (const auto& requested : pins) {
            const bool alreadyLeased = requested.note
                ? activeNotes.contains({requested.patternId, requested.id})
                : requested.collection == "tracks" ? activeTracks.contains(requested.id)
                : requested.collection == "automation" ? activeAutomation.contains(requested.id)
                : activeClips.contains(requested.id);
            if (alreadyLeased)
                return {{}, failure("HUMAN_OVERRIDE", "timeline object is already controlled by another gesture")};
        }
        const auto token = impl_->newId("timeline-lease");
        impl_->timelineLeases.emplace(token, Impl::TimelineObjectLease{
            token, client.clientId, branch, std::move(pins)});
        SessionResult result;
        result.ok = true;
        result.branch = branch;
        result.revisionId = head;
        return {token, std::move(result)};
    } catch (const std::exception& error) {
        return {{}, failure("INVALID_REQUEST", error.what())};
    }
}

SessionResult Session::endTimelineObjectLease(const ClientContext& client,
                                             std::string_view token) {
    impl_->requireOwnerThread();
    if (!client.trustedUser || client.clientId != "studio")
        return failure("PERMISSION_DENIED", "timeline object leases are restricted to trusted Studio");
    const auto found = impl_->timelineLeases.find(token);
    if (found == impl_->timelineLeases.end())
        return failure("NOT_FOUND", "timeline object lease is no longer active");
    if (found->second.clientId != client.clientId)
        return failure("PERMISSION_DENIED", "timeline object lease belongs to another client");
    SessionResult result;
    result.ok = true;
    result.branch = found->second.branch;
    result.revisionId = impl_->repository->head(found->second.branch).headRevision;
    impl_->timelineLeases.erase(found);
    return result;
}

SessionResult Session::selectBranch(std::string_view branch, const ClientContext& client) {
    impl_->requireOwnerThread();
    SessionResult result;
    try {
        if (!client.trustedUser || impl_->revokedClients.contains(client.clientId)) {
            return failure("PERMISSION_DENIED", "only an active trusted Studio client may change the active view branch");
        }
        const auto head = impl_->repository->head(branch);
        impl_->timelineLeases.clear();
        impl_->activeBranch = std::string(branch);
        const auto project = impl_->repository->loadRevision(head.headRevision);
        impl_->publish(branch, head.headRevision, project);
        result.ok = true;
        result.branch = std::string(branch);
        result.revisionId = head.headRevision;
        impl_->queueEvent({SessionEventKind::branchChanged, client.clientId,
                           std::string(branch), head.headRevision, {}, {}, 0, {}, {}});
    } catch (const std::exception& error) {
        result = failure("NOT_FOUND", error.what());
    }
    impl_->notifyPending();
    return result;
}

SessionResult Session::save(const ClientContext& client) {
    impl_->requireOwnerThread();
    try {
        const auto branch = impl_->resolveBranch({}, client);
        if (!impl_->canRead(client, branch)) return failure("PERMISSION_DENIED", "client cannot read this branch");
        SessionResult result;
        result.ok = true;
        result.branch = branch;
        result.revisionId = impl_->repository->head(branch).headRevision;
        result.message = "all committed project state is already durable";
        return result;
    } catch (const std::exception& error) {
        return failure("PERMISSION_DENIED", error.what());
    }
}

SubscriptionId Session::subscribe(SessionObserver observer) {
    impl_->requireOwnerThread();
    std::lock_guard lock(impl_->mutex);
    const auto id = impl_->nextSubscription++;
    impl_->observers.emplace(id, std::move(observer));
    return id;
}

void Session::unsubscribe(SubscriptionId id) {
    impl_->requireOwnerThread();
    std::lock_guard lock(impl_->mutex);
    impl_->observers.erase(id);
}

SessionResult Session::disconnectClient(std::string_view clientId) {
    impl_->requireOwnerThread();
    SessionResult result;
    result.ok = true;
    for (auto it = impl_->gestures.begin(); it != impl_->gestures.end();) {
        const auto gesture = it->second;
        if (gesture.clientId != clientId) {
            ++it;
            continue;
        }
        const auto head = impl_->repository->head(gesture.branch);
        const auto latest = impl_->repository->loadRevision(head.headRevision);
        const auto currentValue = resolvedParameterValue(latest, gesture.target);
        const bool changed = !currentValue || *currentValue != gesture.startValue;
        const double restoreValue = currentValue.value_or(gesture.startValue);
        const bool liveCancelled = !impl_->options.live || impl_->options.live->parameter_gesture_cancel(
            LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                 restoreValue, liveFrameNow});
        if (!liveCancelled && !changed) {
            result = failure("LIVE_REJECTED", "Live could not release a disconnected client's gesture");
            ++it;
            continue;
        }
        if (!liveCancelled) {
            result = failure("LIVE_REJECTED", "Session cleared the disconnected gesture but Live rejected restoration");
        }
        impl_->queueEvent({SessionEventKind::gestureCancelled, std::string(clientId),
                           gesture.branch, head.headRevision, {},
                           formatParameterAddress(gesture.target), gesture.generation, {}, {}});
        it = impl_->gestures.erase(it);
    }
    for (auto it = impl_->timelineLeases.begin(); it != impl_->timelineLeases.end();) {
        if (it->second.clientId == clientId) it = impl_->timelineLeases.erase(it);
        else ++it;
    }
    for (auto it = impl_->tapCaptures.begin(); it != impl_->tapCaptures.end();) {
        if (it->second.clientId != clientId) {
            ++it;
            continue;
        }
        it->second.cancelRequested = true;
        it->second.ownerReleased = true;
        it->second.initialPage.reset();
        impl_->retireTapReplay(clientId, it->second.id);
        if (!impl_->options.liveInspector) {
            it = impl_->tapCaptures.erase(it);
            continue;
        }
        if (!it->second.terminalReleased) {
            it->second.cancelAccepted =
                impl_->options.liveInspector->cancel_live_tap_capture(it->second.liveCaptureId);
            if (impl_->options.liveInspector->release_live_tap_capture(
                    it->second.liveCaptureId)) {
                it->second.terminalReleased = true;
            }
        }
        if (it->second.terminalReleased) {
            it = impl_->tapCaptures.erase(it);
        } else {
            ++it;
        }
    }
    impl_->retireTapStartReplaysForClient(clientId);
    impl_->notifyPending();
    return result;
}

SessionResult Session::discardClient(std::string_view clientId) {
    impl_->requireOwnerThread();
    // Block reentrant observer callbacks from replaying mutations during discard.
    impl_->retireIdempotencyForClient(clientId);
    for (auto it = impl_->transactions.begin(); it != impl_->transactions.end();) {
        if (it->second.clientId == clientId) it = impl_->transactions.erase(it);
        else ++it;
    }
    auto result = disconnectClient(clientId);
    impl_->forgetIdempotencyForClient(clientId);
    impl_->revokedClients.erase(std::string(clientId));
    if (impl_->options.observations) impl_->options.observations->revokeClient(clientId);
    return result;
}

SessionResult Session::releaseClient(std::string_view clientId) {
    impl_->requireOwnerThread();
    auto result = disconnectClient(clientId);
    impl_->retireIdempotencyForClient(clientId);
    return result;
}

SessionResult Session::revokeClient(std::string_view clientId) {
    impl_->requireOwnerThread();
    impl_->revokedClients.emplace(std::string(clientId));
    for (auto it = impl_->transactions.begin(); it != impl_->transactions.end();) {
        if (it->second.clientId != clientId) {
            ++it;
            continue;
        }
        it = impl_->transactions.erase(it);
    }
    auto result = disconnectClient(clientId);
    impl_->forgetIdempotencyForClient(clientId);
    if (impl_->options.observations) impl_->options.observations->revokeClient(clientId);
    return result;
}

std::pair<GestureToken, SessionResult> Session::beginGesture(
    const ClientContext& client, std::string_view branchName,
    const ParameterAddress& target, double initialValue,
    std::string_view automationLaneId,
    std::optional<double> automationAtQuarterNotes,
    std::uint32_t automationSampleRate) {
    impl_->requireOwnerThread();
    GestureToken token;
    SessionResult result;
    try {
        const auto branch = impl_->resolveBranch(branchName, client);
        if (!impl_->canWrite(client, branch)) return {{}, failure("PERMISSION_DENIED", "client cannot gesture this branch")};
        if (!std::isfinite(initialValue)) return {{}, failure("INVALID_EDIT", "gesture value must be finite")};
        if ((!automationLaneId.empty()) != automationAtQuarterNotes.has_value())
            return {{}, failure("INVALID_REQUEST", "automation capture requires both a lane and an absolute time")};
        const auto address = formatParameterAddress(target);
        auto project = impl_->loadAuthorized(client, branch);
        if (const auto conflict = frozenParameterMutationConflict(project, target)) {
            return {{}, failure("FROZEN_SOURCE_LOCKED",
                "parameter belongs to the source closure of frozen track " + *conflict +
                "; explicitly unfreeze it before editing")};
        }
        const auto parameter = resolvedParameterValue(project, target);
        if (!parameter) return {{}, failure("INVALID_EDIT", "gesture target does not exist")};
        const auto spec = parameterSpec(project, target);
        if (!spec) return {{}, failure("CAPABILITY_MISSING", "gesture target has no declared physical unit")};
        if (!validGestureValue(*spec, initialValue)) {
            return {{}, failure("INVALID_EDIT", "initial gesture value is outside the target's valid range")};
        }
        std::optional<TimelineClock> automationClock;
        std::uint32_t captureSampleRate = automationSampleRate;
        std::optional<Automation> laneSnapshot;
        std::optional<std::uint64_t> captureFrame;
        if (!automationLaneId.empty()) {
            if (impl_->options.liveInspector) {
                const auto context = impl_->options.liveInspector->active_live_tap_context();
                if (context.transport.sampleRate == 0 ||
                    (captureSampleRate != 0 && captureSampleRate != context.transport.sampleRate) ||
                    context.graph.activeRevision != project.revisionId) {
                    return {{}, failure("AUTOMATION_CAPTURE_INVALID",
                        "Live 图尚未与当前工程快照和采样率同步，未写入")};
                }
                captureSampleRate = context.transport.sampleRate;
            }
            if (captureSampleRate == 0)
                return {{}, failure("AUTOMATION_CAPTURE_INVALID", "实时引擎采样率不可用，未写入")};
            automationClock.emplace(project, captureSampleRate);
            const auto frame = gestureFrame(*automationAtQuarterNotes, *automationClock);
            if (!frame) return {{}, failure("INVALID_EDIT", "automation capture position is invalid")};
            captureFrame = frame;
            const auto lane = std::find_if(project.automation.begin(), project.automation.end(),
                [&](const Automation& value) { return value.id == automationLaneId; });
            if (lane == project.automation.end() || lane->target != target) {
                return {{}, failure("AUTOMATION_CAPTURE_INVALID", "武装的自动化曲线不再对应此参数")};
            }
            for (const auto& [token, lease] : impl_->timelineLeases) {
                (void)token;
                if (lease.branch != branch) continue;
                if (std::any_of(lease.pins.begin(), lease.pins.end(),
                        [&](const Impl::TimelineLeasePin& pin) {
                            return !pin.note && pin.collection == "automation" &&
                                   pin.id == automationLaneId;
                        })) {
                    return {{}, failure("HUMAN_OVERRIDE",
                        "automation lane is already controlled by a point-edit gesture")};
                }
            }
            if (lane->interpolation != "linear" && lane->interpolation != "step") {
                return {{}, failure("AUTOMATION_CAPTURE_UNSUPPORTED", "只支持线性或阶梯曲线写入")};
            }
            if (std::count_if(project.automation.begin(), project.automation.end(),
                    [&](const Automation& value) { return value.target == target; }) != 1) {
                return {{}, failure("AUTOMATION_CAPTURE_INVALID", "同一参数存在多条曲线，无法确定写入目标")};
            }
            std::optional<std::uint64_t> previousLaneFrame;
            for (const auto& point : lane->points) {
                const auto pointFrame = gestureFrame(point.at, *automationClock);
                if (!pointFrame || (previousLaneFrame && *pointFrame <= *previousLaneFrame)) {
                    return {{}, failure("AUTOMATION_CAPTURE_UNSUPPORTED",
                        "曲线存在无法区分的引擎采样帧点；为保护曲线形状，当前不能写入")};
                }
                previousLaneFrame = pointFrame;
            }
            const auto laneStartFrame = lane->points.size() >= 2
                ? gestureFrame(lane->points.front().at, *automationClock)
                : std::optional<std::uint64_t>{};
            const auto laneEndFrame = lane->points.size() >= 2
                ? gestureFrame(lane->points.back().at, *automationClock)
                : std::optional<std::uint64_t>{};
            if (!laneStartFrame || !laneEndFrame ||
                *frame < *laneStartFrame || !(*frame < *laneEndFrame)) {
                return {{}, failure("AUTOMATION_CAPTURE_INVALID",
                    "播放游标在曲线已有区间外；不会填补曲线前后空白")};
            }
            laneSnapshot = *lane;
        }
        for (const auto& [id, active] : impl_->gestures) {
            if (active.branch == branch && active.target == target) {
                return {{}, failure("HUMAN_OVERRIDE", "target already has an active gesture")};
            }
        }
        const auto revision = project.revisionId;
        auto generation = ++impl_->nextGeneration;
        auto previous = impl_->generations.find({branch, address});
        if (previous != impl_->generations.end() && generation <= previous->second) {
            generation = previous->second + 1;
            impl_->nextGeneration = generation;
        }
        if (impl_->options.live) {
            const LiveParameterTarget liveTarget{branch, target};
            if (!impl_->options.live->invalidate_agent_target(liveTarget, generation)) {
                return {{}, failure("LIVE_REJECTED", "Live rejected the parameter generation claim")};
            }
            if (!impl_->options.live->parameter_gesture_begin(
                    LiveParameterGesture{liveTarget, generation, initialValue, liveFrameNow})) {
                return {{}, failure("LIVE_REJECTED", "Live rejected the gesture begin event")};
            }
        }
        impl_->generations[{branch, address}] = generation;
        token.value = impl_->newId("gesture");
        token.generation = generation;
        auto [gesture, inserted] = impl_->gestures.emplace(token.value, Impl::Gesture{token.value, client.clientId,
            branch, target, address, generation, *parameter, initialValue, spec->unit,
            spec->minimum, spec->maximum, spec->valueType, revision, {}, std::nullopt,
            initialValue, captureSampleRate, std::move(automationClock), {}, false});
        (void)inserted;
        if (laneSnapshot) {
            gesture->second.automationLaneId = laneSnapshot->id;
            gesture->second.automationLaneSnapshot = *laneSnapshot;
            gesture->second.automationSamples.push_back(
                {*automationAtQuarterNotes, initialValue, *captureFrame});
        }
        result.ok = true;
        result.branch = branch;
        result.revisionId = revision;
        result.gestureToken = token.value;
        result.generation = generation;
        impl_->queueEvent({SessionEventKind::gestureBegan, client.clientId, branch,
                           revision, {}, address, generation, {}, {}});
    } catch (const std::exception& error) {
        result = failure("INVALID_REQUEST", error.what());
    }
    impl_->notifyPending();
    return {std::move(token), std::move(result)};
}

SessionResult Session::changeGesture(const ClientContext& client, std::string_view token,
                                     double value,
                                     std::optional<double> automationAtQuarterNotes) {
    impl_->requireOwnerThread();
    const auto found = impl_->gestures.find(token);
    if (found == impl_->gestures.end()) return failure("NOT_FOUND", "gesture token is not active");
    auto& gesture = found->second;
    if (gesture.clientId != client.clientId && !client.trustedUser) {
        return failure("PERMISSION_DENIED", "gesture belongs to another client");
    }
    if (!impl_->canWrite(client, gesture.branch)) return failure("PERMISSION_DENIED", "client cannot write this branch");
    if (!validValue(gesture.valueType, gesture.minimum, gesture.maximum, value)) {
        return failure("INVALID_EDIT", "gesture value is outside the target's valid range");
    }
    if (impl_->options.live && !impl_->options.live->parameter_gesture_change(
            LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation, value, liveFrameNow})) {
        return failure("LIVE_REJECTED", "Live rejected the gesture preview");
    }
    if (!gesture.automationLaneId.empty() && !gesture.automationCaptureInvalid) {
        const auto sampleAt = automationAtQuarterNotes
            ? gestureTime(*automationAtQuarterNotes) : std::optional<MusicalTime>{};
        const auto sampleFrame = automationAtQuarterNotes && gesture.automationClock
            ? gestureFrame(*automationAtQuarterNotes, *gesture.automationClock)
            : std::optional<std::uint64_t>{};
        if (!sampleAt || !sampleFrame) {
            gesture.automationCaptureInvalid = true;
        } else {
            const auto& previous = gesture.automationSamples.back();
            const auto previousAt = gestureTime(previous.quarterNotes);
            if (!previousAt || *sampleAt < *previousAt || *sampleFrame < previous.sampleFrame) {
                gesture.automationCaptureInvalid = true;
            } else if (*sampleFrame == previous.sampleFrame) {
                gesture.automationSamples.back().value = value;
            } else if (gesture.automationSamples.size() >= kMaximumGestureAutomationSamples) {
                gesture.automationCaptureInvalid = true;
            } else {
                gesture.automationSamples.push_back(
                    {*automationAtQuarterNotes, value, *sampleFrame});
            }
        }
    }
    gesture.value = value;
    SessionResult result;
    result.ok = true;
    result.branch = gesture.branch;
    result.revisionId = gesture.baseRevision;
    result.gestureToken = gesture.token;
    result.generation = gesture.generation;
    impl_->queueEvent({SessionEventKind::gestureChanged, client.clientId, gesture.branch,
                       gesture.baseRevision, {}, gesture.formattedTarget,
                       gesture.generation, {}, {}});
    impl_->notifyPending();
    return result;
}

SessionResult Session::cancelGesture(const ClientContext& client, std::string_view token) {
    impl_->requireOwnerThread();
    const auto found = impl_->gestures.find(token);
    if (found == impl_->gestures.end()) return failure("NOT_FOUND", "gesture token is not active");
    const auto gesture = found->second;
    if (gesture.clientId != client.clientId && !client.trustedUser) {
        return failure("PERMISSION_DENIED", "gesture belongs to another client");
    }
    const auto head = impl_->repository->head(gesture.branch);
    const auto latest = impl_->repository->loadRevision(head.headRevision);
    const auto currentValue = resolvedParameterValue(latest, gesture.target);
    const bool changedSinceBegin = !currentValue || *currentValue != gesture.startValue;
    const double restoreValue = currentValue.value_or(gesture.startValue);
    const bool liveCancelled = !impl_->options.live || impl_->options.live->parameter_gesture_cancel(
        LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                             restoreValue, liveFrameNow});
    if (!liveCancelled && !changedSinceBegin) {
        return failure("LIVE_REJECTED", "Live rejected cancellation; retry to release the active gesture");
    }
    impl_->gestures.erase(found);
    SessionResult result;
    result.ok = true;
    result.branch = gesture.branch;
    result.revisionId = head.headRevision;
    result.gestureToken = gesture.token;
    result.generation = gesture.generation;
    if (!liveCancelled) {
        result.code = "LIVE_REJECTED";
        result.message = "Session lease cleared after a target conflict; Live rejected restoration";
        impl_->queueEvent({SessionEventKind::requestFailed, client.clientId, gesture.branch,
                           head.headRevision, {}, formatParameterAddress(gesture.target),
                           gesture.generation, result.code, result.message});
    } else if (changedSinceBegin) {
        result.message = "gesture cancelled and restored to the latest committed target value";
    }
    impl_->queueEvent({SessionEventKind::gestureCancelled, client.clientId, gesture.branch,
                       head.headRevision, {}, formatParameterAddress(gesture.target),
                       gesture.generation, {}, {}});
    impl_->notifyPending();
    return result;
}

SessionResult Session::endGesture(const ClientContext& client, std::string_view token,
                                 std::string label,
                                 std::optional<double> automationAtQuarterNotes) {
    impl_->requireOwnerThread();
    const auto found = impl_->gestures.find(token);
    if (found == impl_->gestures.end()) return failure("NOT_FOUND", "gesture token is not active");
    auto gesture = found->second;
    if (gesture.clientId != client.clientId && !client.trustedUser) {
        return failure("PERMISSION_DENIED", "gesture belongs to another client");
    }
    if (!impl_->canWrite(client, gesture.branch)) return failure("PERMISSION_DENIED", "client cannot write this branch");
    const auto headRevision = gesture.baseRevision;
    auto before = impl_->repository->loadRevision(headRevision);
    const auto currentValue = resolvedParameterValue(before, gesture.target);
    if (!currentValue || *currentValue != gesture.startValue) {
        const double restoreValue = currentValue.value_or(gesture.startValue);
        const bool liveCancelled = !impl_->options.live || impl_->options.live->parameter_gesture_cancel(
            LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                 restoreValue, liveFrameNow});
        impl_->gestures.erase(found);
        impl_->queueEvent({SessionEventKind::gestureCancelled, client.clientId, gesture.branch,
                           headRevision, {}, gesture.formattedTarget,
                           gesture.generation, "HUMAN_OVERRIDE", "gesture target changed or disappeared"});
        if (!liveCancelled) impl_->queueEvent({SessionEventKind::requestFailed, client.clientId,
            gesture.branch, headRevision, {}, gesture.formattedTarget,
            gesture.generation, "LIVE_REJECTED", "Live did not accept gesture cleanup"});
        auto conflict = failure("HUMAN_OVERRIDE", currentValue
            ? "gesture target changed during the drag; the lease was released"
            : "gesture target was removed during the drag; the lease was released");
        conflict.branch = gesture.branch;
        conflict.revisionId = headRevision;
        conflict.gestureToken = gesture.token;
        conflict.generation = gesture.generation;
        impl_->notifyPending();
        return conflict;
    }

    const bool writingAutomation = !gesture.automationLaneId.empty();
    auto finishWithoutCommit = [&](std::string message, bool invalidCapture) {
        const double restoreValue = resolvedParameterValue(before, gesture.target).value_or(gesture.startValue);
        const bool liveEnded = !impl_->options.live ||
            (invalidCapture
                ? impl_->options.live->parameter_gesture_cancel(
                    LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                         restoreValue, liveFrameNow})
                : impl_->options.live->parameter_gesture_end(
                    LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                         gesture.value, liveFrameNow}));
        impl_->gestures.erase(found);
        SessionResult ended;
        ended.ok = !invalidCapture;
        ended.branch = gesture.branch;
        ended.revisionId = headRevision;
        ended.gestureToken = gesture.token;
        ended.generation = gesture.generation;
        ended.message = std::move(message);
        if (invalidCapture) {
            ended.code = "AUTOMATION_CAPTURE_INVALID";
            impl_->queueEvent({SessionEventKind::gestureCancelled, client.clientId, gesture.branch,
                               headRevision, {}, gesture.formattedTarget, gesture.generation,
                               ended.code, ended.message});
        } else {
            impl_->queueEvent({SessionEventKind::gestureEnded, client.clientId, gesture.branch,
                               headRevision, {}, gesture.formattedTarget, gesture.generation, {}, {}});
        }
        if (!liveEnded) {
            if (!invalidCapture) ended.code = "LIVE_REJECTED";
            ended.message = invalidCapture
                ? "automatic capture was discarded, but Live rejected restoration"
                : "no-op gesture ended, but Live rejected its final control event";
            impl_->queueEvent({SessionEventKind::requestFailed, client.clientId, gesture.branch,
                               headRevision, {}, gesture.formattedTarget,
                               gesture.generation, ended.code, ended.message});
        }
        impl_->notifyPending();
        return ended;
    };
    if (writingAutomation) {
        if (gesture.automationCaptureInvalid || !automationAtQuarterNotes ||
            !gestureTime(*automationAtQuarterNotes) || !gesture.automationClock) {
            return finishWithoutCommit(
                "自动化录制期间播放位置、循环或节拍映射发生变化，或采样上限/时间无效；已恢复读态，未写入", true);
        }
        const auto& clock = *gesture.automationClock;
        if (!sameClockMaps(before, clock) ||
            !liveClockRateMatches(impl_->options.liveInspector, gesture.automationSampleRate)) {
            return finishWithoutCommit(
                "速度、拍号或实时采样率在手势期间发生变化；自动化写入已取消", true);
        }
        if (gesture.automationSamples.empty()) {
            return finishWithoutCommit("自动化录制没有有效样本；未写入", true);
        }
        const auto releaseFrame = gestureFrame(*automationAtQuarterNotes, clock);
        if (!releaseFrame) {
            return finishWithoutCommit("自动化释放位置无法映射到引擎采样帧；未写入", true);
        }
        const auto& samples = gesture.automationSamples;
        const auto startFrame = samples.front().sampleFrame;
        const auto lastSampleFrame = samples.back().sampleFrame;
        if (*releaseFrame < lastSampleFrame) {
            return finishWithoutCommit("播放位置倒退；自动化录制已取消，未写入", true);
        }
        if (!gesture.automationLaneSnapshot) {
            return finishWithoutCommit("自动化目标已失效；未写入", true);
        }
        const auto lanePosition = std::find_if(before.automation.begin(), before.automation.end(),
            [&](const Automation& lane) { return lane.id == gesture.automationLaneId; });
        if (lanePosition == before.automation.end() ||
            !sameAutomation(*lanePosition, *gesture.automationLaneSnapshot)) {
            return finishWithoutCommit(
                "自动化曲线在手势期间已变化；未覆盖其他编辑，已恢复读态", true);
        }
        if (lanePosition->interpolation != "linear" && lanePosition->interpolation != "step") {
            return finishWithoutCommit("该曲线插值暂不支持保形写入；未更改", true);
        }
        if (std::none_of(samples.begin(), samples.end(), [&](const GestureAutomationSample& sample) {
                return sample.value != gesture.automationInitialValue;
            }) && gesture.value == gesture.automationInitialValue) {
            return finishWithoutCommit("参数值未变化；自动化曲线未更改", false);
        }

        const auto& original = *lanePosition;
        if (original.points.size() < 2) {
            return finishWithoutCommit("曲线没有可安全衔接的区间；未写入", true);
        }
        const auto laneStartFrame = gestureFrame(
            original.points.front().at, clock);
        const auto laneEndFrame = gestureFrame(
            original.points.back().at, clock);
        if (!laneStartFrame || !laneEndFrame || startFrame < *laneStartFrame ||
            startFrame >= *laneEndFrame) {
            return finishWithoutCommit("手势起点超出已有曲线；不会填补曲线前后空白", true);
        }
        if (lastSampleFrame == std::numeric_limits<std::uint64_t>::max()) {
            return finishWithoutCommit("录制位置超出安全范围；未写入", true);
        }
        const auto endFrame = std::max(*releaseFrame, lastSampleFrame + 1);
        if (startFrame >= endFrame || endFrame > *laneEndFrame) {
            return finishWithoutCommit(
                "手势区间超出已有曲线；不会填补曲线前后空白，未写入", true);
        }
        const auto startAt = gestureTimeAtFrame(startFrame, clock);
        const auto endAt = gestureTimeAtFrame(endFrame, clock);
        const auto handoffValue = automationValueAtFrame(original, endFrame, clock);
        if (!startAt || !endAt || !handoffValue) {
            return finishWithoutCommit(
                "无法在引擎采样帧上精确恢复曲线边界；未填补空白，未写入", true);
        }

        std::vector<GestureAutomationSample> captured;
        captured.reserve(samples.size() + 1);
        for (const auto& sample : samples) {
            if (sample.sampleFrame < startFrame || sample.sampleFrame >= endFrame) continue;
            captured.push_back(sample);
        }
        if (captured.empty()) {
            return finishWithoutCommit("曲线释放前没有可写入样本；未填补空白", true);
        }
        const auto finalCaptureFrame = endFrame - 1;
        if (captured.back().sampleFrame > finalCaptureFrame) {
            return finishWithoutCommit("手势样本越过曲线释放边界；未写入", true);
        }
        if (captured.back().sampleFrame == finalCaptureFrame) {
            captured.back().value = gesture.value;
        } else {
            const auto finalCaptureAt = gestureTimeAtFrame(finalCaptureFrame, clock);
            if (!finalCaptureAt) {
                return finishWithoutCommit("录制结束位置无法精确映射到引擎采样帧；未写入", true);
            }
            captured.push_back({finalCaptureAt->quarterNotes(), gesture.value, finalCaptureFrame});
        }

        auto candidate = before;
        auto lane = std::find_if(candidate.automation.begin(), candidate.automation.end(),
            [&](const Automation& value) { return value.id == gesture.automationLaneId; });
        if (lane == candidate.automation.end()) {
            return finishWithoutCommit("自动化目标已失效；未写入", true);
        }
        std::vector<AutomationPoint> points;
        points.reserve(std::min(kMaximumGestureAutomationSamples + original.points.size() + 3,
                                original.points.size() + captured.size() + 3));
        std::vector<std::uint64_t> originalFrames;
        originalFrames.reserve(original.points.size());
        for (const auto& point : original.points) {
            const auto pointFrame = gestureFrame(point.at, clock);
            if (!pointFrame) {
                return finishWithoutCommit("原曲线无法映射到当前引擎采样率；未写入", true);
            }
            originalFrames.push_back(*pointFrame);
            if (*pointFrame < startFrame || *pointFrame >= endFrame) points.push_back(point);
        }

        if (startFrame > *laneStartFrame && startFrame > 0) {
            const auto guardFrame = startFrame - 1;
            const bool guardExists = std::find(originalFrames.begin(), originalFrames.end(),
                                               guardFrame) != originalFrames.end();
            if (!guardExists) {
                const auto oldValue = automationValueAtFrame(original, guardFrame, clock);
                const auto guardPoint = oldValue
                    ? automationPointAtFrame(original, guardFrame, *oldValue, clock)
                    : std::optional<AutomationPoint>{};
                if (!guardPoint) {
                    return finishWithoutCommit(
                        "无法在录制左边界保留原曲线形状；未覆盖区间外曲线", true);
                }
                points.push_back(*guardPoint);
            }
        }

        for (const auto& sample : captured) {
            const auto point = automationPointAtFrame(original, sample.sampleFrame, sample.value, clock);
            if (!point) {
                return finishWithoutCommit("自动化样本无法精确映射到引擎采样帧；未写入", true);
            }
            points.push_back(*point);
        }
        const bool handoffExists = std::find(originalFrames.begin(), originalFrames.end(),
                                             endFrame) != originalFrames.end();
        if (!handoffExists) {
            const auto handoffPoint = automationPointAtFrame(original, endFrame, *handoffValue, clock);
            if (!handoffPoint) {
                return finishWithoutCommit("无法在曲线释放边界精确恢复原值；未写入", true);
            }
            points.push_back(*handoffPoint);
        }
        std::sort(points.begin(), points.end(), [](const auto& left, const auto& right) {
            return left.at < right.at;
        });
        if (std::adjacent_find(points.begin(), points.end(),
                [](const auto& left, const auto& right) { return left.at == right.at; }) != points.end()) {
            return finishWithoutCommit("录制点与原曲线时间精度冲突；未覆盖曲线", true);
        }
        lane->points = std::move(points);
        if (sameAutomation(original, *lane)) {
            return finishWithoutCommit("录制结果与现有曲线相同；没有新事务", false);
        }
        auto result = impl_->commitCandidate(client, gesture.branch, headRevision,
                                             std::move(candidate), before, std::move(label),
                                             {}, true, false, gesture.token);
        if (!result.ok) {
            (void)cancelGesture(client, gesture.token);
            return result;
        }
        const bool liveEnded = !impl_->options.live ||
            impl_->options.live->parameter_gesture_end_committed(
            LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                                 gesture.value, liveFrameNow});
        impl_->gestures.erase(found);
        result.gestureToken = gesture.token;
        result.generation = gesture.generation;
        if (!liveEnded) {
            result.code = "LIVE_REJECTED";
            result.message = "自动化事务已提交，但 Live 拒绝恢复读态";
            impl_->queueEvent({SessionEventKind::requestFailed, client.clientId, gesture.branch,
                               result.revisionId, result.transactionId, gesture.formattedTarget,
                               gesture.generation, result.code, result.message});
        }
        impl_->queueEvent({SessionEventKind::gestureEnded, client.clientId, gesture.branch,
                           result.revisionId, result.transactionId, gesture.formattedTarget, gesture.generation, {}, {}});
        impl_->notifyPending();
        return result;
    }

    if (*currentValue == gesture.value) {
        return finishWithoutCommit("gesture ended without a project change", false);
    }
    const nlohmann::json operation = {
        {"op", "parameter.set"}, {"target", gesture.formattedTarget},
        {"value", gesture.value}, {"unit", gesture.unit},
    };
    auto applied = applyOperations(before, nlohmann::json::array({operation}));
    if (!applied.ok()) return failure("INVALID_EDIT", "gesture value failed parameter validation");
    auto candidate = std::move(*applied.candidate);
    auto result = impl_->commitCandidate(client, gesture.branch, headRevision,
                                         std::move(candidate), before, std::move(label),
                                         {}, true, false, gesture.token);
    if (!result.ok) return result;

    const bool liveEnded = !impl_->options.live ||
        impl_->options.live->parameter_gesture_end_committed(
        LiveParameterGesture{{gesture.branch, gesture.target}, gesture.generation,
                             gesture.value, liveFrameNow});
    impl_->gestures.erase(found);
    result.gestureToken = gesture.token;
    result.generation = gesture.generation;
    if (!liveEnded) {
        result.code = "LIVE_REJECTED";
        result.message = "gesture transaction committed, but Live rejected the final control event";
        impl_->queueEvent({SessionEventKind::requestFailed, client.clientId, gesture.branch,
                           result.revisionId, result.transactionId, gesture.formattedTarget,
                           gesture.generation, result.code, result.message});
    }
    impl_->queueEvent({SessionEventKind::gestureEnded, client.clientId, gesture.branch,
                       result.revisionId, result.transactionId, gesture.formattedTarget, gesture.generation, {}, {}});
    impl_->notifyPending();
    return result;
}

SessionResult Session::undo(const ClientContext& client, std::string_view branch) {
    impl_->requireOwnerThread();
    SessionResult result;
    try {
        const auto selected = impl_->resolveBranch(branch, client);
        result = impl_->undoOrRedo(client, selected, false);
    } catch (const std::exception& error) {
        result = failure("INVALID_REQUEST", error.what());
    }
    impl_->notifyPending();
    return result;
}

SessionResult Session::redo(const ClientContext& client, std::string_view branch) {
    impl_->requireOwnerThread();
    SessionResult result;
    try {
        const auto selected = impl_->resolveBranch(branch, client);
        result = impl_->undoOrRedo(client, selected, true);
    } catch (const std::exception& error) {
        result = failure("INVALID_REQUEST", error.what());
    }
    impl_->notifyPending();
    return result;
}

SessionResult Session::Impl::undoOrRedo(const ClientContext& client,
                                        std::string_view branch, bool isRedo) {
    if (!canWrite(client, branch)) return failure("PERMISSION_DENIED", "client cannot write this branch");
    const auto head = repository->head(branch);
    auto& sourceStack = isRedo ? redoStacks[std::string(branch)] : undoStacks[std::string(branch)];
    auto& destinationStack = isRedo ? undoStacks[std::string(branch)] : redoStacks[std::string(branch)];
    if (sourceStack.empty()) return failure(isRedo ? "NOTHING_TO_REDO" : "NOTHING_TO_UNDO",
                                            isRedo ? "no transaction is available to redo" : "no transaction is available to undo");
    const auto editRevisionId = sourceStack.back();
    const auto editRevision = repository->revision(editRevisionId);
    if (editRevision.historyAction != "edit" || editRevision.parents.empty()) {
        return failure("UNDO_HISTORY_INVALID", "history target is not a reversible edit revision");
    }
    const auto before = repository->loadRevision(editRevision.parents.front());
    const auto after = repository->loadRevision(editRevisionId);
    auto current = repository->loadRevision(head.headRevision);
    auto merged = isRedo ? history::forward(current, before, after)
                         : history::reverse(current, before, after);
    if (!merged.ok()) {
        nlohmann::json data = nlohmann::json::object();
        data["conflicts"] = nlohmann::json::array();
        for (const auto& conflict : merged.conflicts) {
            data["conflicts"].push_back({{"selector", history::selectorToJson(conflict.selector)},
                                         {"reason", conflict.reason}});
        }
        data["errors"] = nlohmann::json::array();
        for (const auto& error : merged.errors) {
            data["errors"].push_back({{"selector", history::selectorToJson(error.selector)},
                                      {"code", error.code}, {"message", error.message}});
        }
        return failure("UNDO_CONFLICT", data.dump());
    }
    auto commit = commitCandidate(client, branch, head.headRevision, std::move(merged.project),
                                  current,
                                  std::string(isRedo ? "Redo " : "Undo ") + editRevision.label,
                                  {}, false, false, {},
                                  isRedo ? "redo" : "undo", editRevisionId,
                                  VerifiedMutationCapability::verifiedHistory);
    if (!commit.ok) return commit;
    sourceStack.pop_back();
    destinationStack.push_back(editRevisionId);
    return commit;
}

} // namespace divisi
