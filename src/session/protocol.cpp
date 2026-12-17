#include "protocol_internal.hpp"

#include <divisi/catalog.hpp>
#include <divisi/live.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace divisi {
namespace protocol_detail {

using Json = nlohmann::json;

RpcFault::RpcFault(int jsonRpcCode, const std::string& message, std::string code,
                   Json details)
    : std::runtime_error(message), rpcCode(jsonRpcCode),
      domainCode(std::move(code)), data(std::move(details)) {}

[[noreturn]] void paramsFault(const std::string& message) {
    throw RpcFault(-32602, message);
}

[[noreturn]] void domainFault(std::string code, const std::string& message,
                              Json data) {
    throw RpcFault(-32000, message, std::move(code), std::move(data));
}

[[nodiscard]] Json errorResponse(const Json& id, const RpcFault& fault) {
    Json error{{"code", fault.rpcCode}, {"message", fault.what()}};
    if (!fault.domainCode.empty() || !fault.data.empty()) {
        Json data = fault.data.is_object() ? fault.data : Json{{"details", fault.data}};
        if (!fault.domainCode.empty()) data["code"] = fault.domainCode;
        error["data"] = std::move(data);
    }
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}};
}

[[nodiscard]] Json successResponse(const Json& id, Json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

[[nodiscard]] std::string stringParam(const Json& params, std::string_view key,
                                      bool required, std::string fallback) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) {
        if (required) paramsFault("missing required string parameter '" + std::string(key) + "'");
        return fallback;
    }
    if (!it->is_string()) paramsFault("parameter '" + std::string(key) + "' must be a string");
    const auto value = it->get<std::string>();
    if (required && value.empty()) paramsFault("parameter '" + std::string(key) + "' must not be empty");
    return value;
}

[[nodiscard]] std::size_t sizeParam(const Json& params, std::string_view key,
                                    std::size_t fallback, std::size_t maximum) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) return fallback;
    if (!it->is_number_unsigned() && !it->is_number_integer()) {
        paramsFault("parameter '" + std::string(key) + "' must be a non-negative integer");
    }
    if (it->is_number_integer() && it->get<std::int64_t>() < 0) {
        paramsFault("parameter '" + std::string(key) + "' must be non-negative");
    }
    const auto value = it->get<std::uint64_t>();
    if (value > maximum) paramsFault("parameter '" + std::string(key) + "' exceeds the supported limit");
    return static_cast<std::size_t>(value);
}

[[nodiscard]] bool boolParam(const Json& params, std::string_view key, bool fallback) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) return fallback;
    if (!it->is_boolean()) paramsFault("parameter '" + std::string(key) + "' must be a boolean");
    return it->get<bool>();
}

[[nodiscard]] Json requireParams(const Json& request) {
    const auto it = request.find("params");
    if (it == request.end()) return Json::object();
    if (!it->is_object()) paramsFault("params must be a JSON object");
    return *it;
}

constexpr std::size_t kClientReplayEntries = 128;
constexpr std::size_t kGlobalReplayEntries = 4096;
constexpr std::size_t kClientReplayBytes = 2U * 1024U * 1024U;
constexpr std::size_t kGlobalReplayBytes = 16U * 1024U * 1024U;
constexpr std::size_t kGlobalTrustedReplayEntries = 2U * kClientReplayEntries;
constexpr std::size_t kGlobalTrustedReplayBytes = 2U * kClientReplayBytes;
constexpr std::size_t kClientIdempotencyKeys = 65'536;
constexpr std::size_t kGlobalIdempotencyKeys = 262'144;
constexpr std::size_t kGlobalTrustedIdempotencyKeys = 4U * kClientIdempotencyKeys;
constexpr std::size_t kMaxStagedTransactionsPerClient = 128;
constexpr std::size_t kMaxStagedTransactions = 1024;
constexpr auto kMinimumStagedTransactionIdleTtl = std::chrono::seconds(1);
constexpr auto kMaximumStagedTransactionIdleTtl = std::chrono::hours(24);
constexpr std::size_t kMaxIdempotencyKeyBytes = 256;
constexpr std::size_t kMaxIdempotencyFingerprintBytes = 1024U * 1024U;

[[nodiscard]] std::pair<std::uint64_t, std::uint64_t> fingerprintDigest(
    std::string_view fingerprint) noexcept {
    std::uint64_t first = 14695981039346656037ULL;
    std::uint64_t second = 0x9e3779b97f4a7c15ULL;
    for (const unsigned char byte : fingerprint) {
        first = (first ^ byte) * 1099511628211ULL;
        second ^= static_cast<std::uint64_t>(byte) + 0x9e3779b97f4a7c15ULL +
                  (second << 6U) + (second >> 2U);
    }
    const auto avalanche = [](std::uint64_t value) noexcept {
        value ^= value >> 30U;
        value *= 0xbf58476d1ce4e5b9ULL;
        value ^= value >> 27U;
        value *= 0x94d049bb133111ebULL;
        return value ^ (value >> 31U);
    };
    return {avalanche(first ^ fingerprint.size()),
            avalanche(second + fingerprint.size())};
}

template <class ImplType>
[[nodiscard]] bool idempotencyCapacityAvailable(const ImplType& impl,
                                                std::string_view clientId,
                                                bool trustedUser) {
    const auto found = impl.idempotencyClientKeyCounts.find(
        {std::string(clientId), trustedUser});
    const auto clientKeys = found == impl.idempotencyClientKeyCounts.end() ? 0 : found->second;
    return clientKeys < kClientIdempotencyKeys &&
           (trustedUser
                ? impl.trustedIdempotencyKeyCount < kGlobalTrustedIdempotencyKeys
                : impl.idempotencyKeyCount < kGlobalIdempotencyKeys);
}


using SemanticDeviceIndex =
    std::map<std::string, const Device*, std::less<>>;

void indexDevices(SemanticDeviceIndex& index, const Project& project) {
    for (const auto& device : project.devices) index.emplace(device.id, &device);
}

void addSemanticTarget(std::set<ParameterAddress>& targets,
                       const ParameterAddress& target,
                       const SemanticDeviceIndex& devices) {
    if (target.deviceId.empty() || target.key.empty()) return;
    targets.insert(target);
    const auto found = devices.find(target.deviceId);
    if (found == devices.end() || found->second->kind != "synth") return;
    for (const auto& parameter : catalog_parameters(found->second->kind)) {
        if (legacy_synth_parent_key(parameter.key) == target.key &&
            found->second->parameters.find(parameter.key) ==
                found->second->parameters.end()) {
            targets.insert({target.deviceId, std::string(parameter.key)});
        }
    }
}

void addDeviceSemanticTargets(std::set<ParameterAddress>& targets,
                              std::string_view deviceId,
                              const SemanticDeviceIndex& devices) {
    const auto found = devices.find(deviceId);
    if (found == devices.end()) return;
    const auto& device = *found->second;
    for (const auto& parameter : catalog_parameters(device.kind)) {
        addSemanticTarget(targets, {device.id, std::string(parameter.key)}, devices);
    }
    for (const auto& [key, value] : device.parameters) {
        (void)value;
        addSemanticTarget(targets, {device.id, key}, devices);
    }
}

void addDeviceDirectTargets(std::set<ParameterAddress>& targets,
                            std::string_view deviceId,
                            const SemanticDeviceIndex& devices) {
    const auto found = devices.find(deviceId);
    if (found == devices.end()) return;
    const auto& device = *found->second;
    for (const auto& parameter : catalog_parameters(device.kind)) {
        targets.insert({device.id, std::string(parameter.key)});
    }
    for (const auto& [key, value] : device.parameters) {
        (void)value;
        targets.insert({device.id, key});
    }
}

using ObjectTargetMap =
    std::map<std::string, ParameterAddress, std::less<>>;
using ModulationTargetMap =
    std::map<std::string, std::set<ParameterAddress>, std::less<>>;

void addAutomationTargets(ObjectTargetMap& targets, const Project& project) {
    for (const auto& lane : project.automation) {
        if (lane.id.empty() || lane.target.deviceId.empty() || lane.target.key.empty()) continue;
        targets.emplace(lane.id, lane.target);
    }
}

void addModulationTargets(ModulationTargetMap& targets,
                          ObjectTargetMap& targetsById,
                          const Project& project) {
    for (const auto& modulation : project.modulations) {
        if (modulation.id.empty() || modulation.target.deviceId.empty() ||
            modulation.target.key.empty()) continue;
        targetsById.emplace(modulation.id, modulation.target);
        if (!modulation.sourceDeviceId.empty()) {
            targets[modulation.sourceDeviceId].insert(modulation.target);
        }
    }
}

[[nodiscard]] std::set<ParameterAddress> computeSemanticallyChangedTargets(
    const Project& before, const Project& after,
    const std::vector<history::Change>& changes,
    std::set<ParameterAddress>* explicitControlTargets) {
    using history::ChangeEntity;
    std::set<ParameterAddress> targets;
    std::set<std::string, std::less<>> changedSourceDevices;
    SemanticDeviceIndex beforeDevices;
    SemanticDeviceIndex afterDevices;
    indexDevices(beforeDevices, before);
    indexDevices(afterDevices, after);
    ObjectTargetMap beforeAutomationTargets;
    ObjectTargetMap afterAutomationTargets;
    ObjectTargetMap beforeModulationTargets;
    ObjectTargetMap afterModulationTargets;
    ModulationTargetMap modulationTargets;
    addAutomationTargets(beforeAutomationTargets, before);
    addAutomationTargets(afterAutomationTargets, after);
    addModulationTargets(modulationTargets, beforeModulationTargets, before);
    addModulationTargets(modulationTargets, afterModulationTargets, after);
    if (explicitControlTargets) explicitControlTargets->clear();
    const auto addTarget = [&](const ParameterAddress& target,
                               const SemanticDeviceIndex& devices) {
        if (explicitControlTargets) {
            explicitControlTargets->insert(target);
            const auto device = devices.find(target.deviceId);
            if (device != devices.end() && device->second->kind == "synth") {
                for (const auto& parameter : catalog_parameters(device->second->kind)) {
                    if (legacy_synth_parent_key(parameter.key) == target.key &&
                        device->second->parameters.find(parameter.key) ==
                            device->second->parameters.end()) {
                        explicitControlTargets->insert(
                            {target.deviceId, std::string(parameter.key)});
                    }
                }
            }
        }
        addSemanticTarget(targets, target, devices);
    };
    const auto addIndexedTarget = [&](const ObjectTargetMap& index,
                                      const SemanticDeviceIndex& devices,
                                      std::string_view id) {
        const auto found = index.find(std::string(id));
        if (found != index.end()) addTarget(found->second, devices);
    };
    for (const auto& change : changes) {
        const auto& selector = change.selector;
        switch (selector.entity) {
        case ChangeEntity::device:
            if (selector.field == "parameters" && !selector.key.empty()) {
                const ParameterAddress target{selector.id, selector.key};
                addTarget(target, beforeDevices);
                addTarget(target, afterDevices);
            } else if (selector.field == "$entity" || selector.field == "kind" ||
                       selector.field == "algorithm_version") {
                if (explicitControlTargets) {
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, beforeDevices);
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, afterDevices);
                }
                addDeviceSemanticTargets(targets, selector.id, beforeDevices);
                addDeviceSemanticTargets(targets, selector.id, afterDevices);
            } else if (selector.field == "pads/order") {
                if (explicitControlTargets) {
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, beforeDevices);
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, afterDevices);
                }
                addDeviceSemanticTargets(targets, selector.id, beforeDevices);
                addDeviceSemanticTargets(targets, selector.id, afterDevices);
                changedSourceDevices.insert(selector.id);
            } else if (selector.field == "$extensions" && selector.key == "modular_patch") {
                if (explicitControlTargets) {
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, beforeDevices);
                    addDeviceDirectTargets(*explicitControlTargets, selector.id, afterDevices);
                }
                addDeviceSemanticTargets(targets, selector.id, beforeDevices);
                addDeviceSemanticTargets(targets, selector.id, afterDevices);
            }
            if (selector.field == "$entity" || selector.field == "kind" ||
                selector.field == "algorithm_version" || selector.field == "seed" ||
                selector.field == "parameters" || selector.field == "asset_ids" ||
                selector.field == "asset_ids/order" || selector.field == "sidechain_track_id" ||
                selector.field == "sidechain_pre_fader" || selector.field == "pads" ||
                selector.field == "pads/order" ||
                (selector.field == "$extensions" && selector.key == "modular_patch")) {
                changedSourceDevices.insert(selector.id);
            }
            break;
        case ChangeEntity::pad:
            if (!selector.parentId.empty()) {
                if (explicitControlTargets) {
                    addDeviceDirectTargets(*explicitControlTargets, selector.parentId, beforeDevices);
                    addDeviceDirectTargets(*explicitControlTargets, selector.parentId, afterDevices);
                }
                addDeviceSemanticTargets(targets, selector.parentId, beforeDevices);
                addDeviceSemanticTargets(targets, selector.parentId, afterDevices);
                changedSourceDevices.insert(selector.parentId);
            }
            break;
        case ChangeEntity::track:
            if (selector.field == "device_ids") {
                const auto addTrackDevices = [&](const Project& project,
                                                 const SemanticDeviceIndex& devices) {
                    const auto* track = findTrack(project, selector.id);
                    if (!track) return;
                    for (const auto& deviceId : track->deviceIds) {
                        if (explicitControlTargets) {
                            addDeviceDirectTargets(*explicitControlTargets, deviceId, devices);
                        }
                        addDeviceSemanticTargets(targets, deviceId, devices);
                        changedSourceDevices.insert(deviceId);
                    }
                };
                addTrackDevices(before, beforeDevices);
                addTrackDevices(after, afterDevices);
            }
            break;
        case ChangeEntity::automation:
            if (selector.field == "$entity" || selector.field == "target.device_id" ||
                selector.field == "target.key" || selector.field == "interpolation" ||
                selector.field == "points") {
                addIndexedTarget(beforeAutomationTargets, beforeDevices, selector.id);
                addIndexedTarget(afterAutomationTargets, afterDevices, selector.id);
            }
            break;
        case ChangeEntity::modulation:
            if (selector.field == "$entity" || selector.field == "target.device_id" ||
                selector.field == "target.key" || selector.field == "source_device_id" ||
                selector.field == "source_port" || selector.field == "amount" ||
                selector.field == "bipolar" || selector.field == "mapping") {
                addIndexedTarget(beforeModulationTargets, beforeDevices, selector.id);
                addIndexedTarget(afterModulationTargets, afterDevices, selector.id);
            }
            break;
        default:
            break;
        }
    }

    // The before/after control graph is indexed once above. Visit each source
    // device at most once, so cycles and repeated downstream targets terminate.
    std::set<std::string, std::less<>> pendingSources = changedSourceDevices;
    for (const auto& target : targets) pendingSources.insert(target.deviceId);
    std::set<std::string, std::less<>> visitedSources;
    while (!pendingSources.empty()) {
        auto sourceDevice = *pendingSources.begin();
        pendingSources.erase(pendingSources.begin());
        if (!visitedSources.insert(sourceDevice).second) continue;
        const auto outgoing = modulationTargets.find(sourceDevice);
        if (outgoing == modulationTargets.end()) continue;
        for (const auto& target : outgoing->second) {
            if (explicitControlTargets) explicitControlTargets->insert(target);
            addSemanticTarget(targets, target, beforeDevices);
            addSemanticTarget(targets, target, afterDevices);
            pendingSources.insert(target.deviceId);
        }
    }
    return targets;
}

[[nodiscard]] std::set<ParameterAddress> computeSemanticallyChangedTargets(
    const Project& before, const Project& after) {
    return computeSemanticallyChangedTargets(before, after, history::diff(before, after));
}


[[nodiscard]] bool hasMutationKey(std::string_view method) {
    return method == "branch" || method == "edit" || method == "commit" ||
           method == "merge" || method == "discard" || method == "rewind" ||
           method == "undo" || method == "redo" || method == "analyze" ||
           method == "compare" || method == "render" || method == "execute" ||
           method == "tap.start";
}

[[nodiscard]] std::string liveEditScopeError(const LiveEditScope& scope) {
    if (scope.branch.empty() || scope.trackId.empty()) {
        return "live-edit scope requires one branch and one target track";
    }
    if (scope.trackId.find('/') != std::string::npos ||
        (scope.deviceId && scope.parameterId &&
         (scope.deviceId->find('/') != std::string::npos ||
          scope.parameterId->find('/') != std::string::npos))) {
        return "live-edit track/device/parameter IDs must be slash-free stable identifiers";
    }
    if (scope.deviceId.has_value() != scope.parameterId.has_value() ||
        (scope.deviceId && (scope.deviceId->empty() || scope.parameterId->empty()))) {
        return "live-edit device and parameter constraints must be supplied together";
    }
    if (scope.startQn.has_value() != scope.endQn.has_value()) {
        return "live-edit QN range requires both inclusive start and exclusive end";
    }
    if (scope.startQn &&
        (scope.startQn->denominator <= 0 || scope.endQn->denominator <= 0 ||
         scope.startQn->numerator < 0 || scope.endQn->numerator < 0 ||
         *scope.startQn >= *scope.endQn)) {
        return "live-edit QN range must be non-negative and half-open with start < end";
    }
    if (scope.operations.empty()) return "live-edit scope requires at least one typed operation";
    for (const auto operation : scope.operations) {
        switch (operation) {
        case LiveEditOperation::parameterSet:
        case LiveEditOperation::automationPoints:
        case LiveEditOperation::trackNotes:
            break;
        default:
            return "live-edit scope contains an unsupported operation";
        }
    }
    if (scope.startQn && scope.operations.contains(LiveEditOperation::parameterSet)) {
        return "time-bounded live-edit scope cannot grant timeless parameter.set edits";
    }
    if (scope.deviceId && scope.operations.contains(LiveEditOperation::trackNotes)) {
        return "device/parameter-constrained scope cannot grant track note edits";
    }
    if (scope.branch == "main") {
        if (!scope.mainWriteOptIn || !scope.confirmedMainWrite) {
            return "main live edits require an explicit opt-in and independent confirmation";
        }
    } else if (scope.mainWriteOptIn || scope.confirmedMainWrite) {
        return "main-write confirmations are valid only for a main-branch scope";
    }
    return {};
}

[[nodiscard]] bool deviceBelongsToTrack(const Project& project,
                                        std::string_view trackId,
                                        std::string_view deviceId) {
    const auto* track = findTrack(project, trackId);
    return track && std::find(track->deviceIds.begin(), track->deviceIds.end(), deviceId) !=
                        track->deviceIds.end();
}

[[nodiscard]] bool targetMatchesScope(const LiveEditScope& scope,
                                      const ParameterAddress& target) {
    return (!scope.deviceId || *scope.deviceId == target.deviceId) &&
           (!scope.parameterId || *scope.parameterId == target.key);
}

[[nodiscard]] bool semanticTargetMatchesScope(const Project& project,
                                              const LiveEditScope& scope,
                                              const ParameterAddress& target) {
    if (targetMatchesScope(scope, target)) return true;
    if (!scope.deviceId || *scope.deviceId != target.deviceId || !scope.parameterId) return false;
    const auto* device = findDevice(project, target.deviceId);
    return device && device->kind == "synth" &&
           legacy_synth_parent_key(target.key) == *scope.parameterId;
}

[[nodiscard]] bool notePatternHasSingleScopedClip(const Project& project,
                                                  std::string_view patternId,
                                                  const LiveEditScope& scope,
                                                  const Clip** clipOut = nullptr) {
    const Clip* result = nullptr;
    for (const auto& clip : project.clips) {
        if (clip.patternId != patternId) continue;
        if (result || clip.trackId != scope.trackId) return false;
        result = &clip;
    }
    if (!result || !findPattern(project, patternId)) return false;
    if (clipOut) *clipOut = result;
    return true;
}

[[nodiscard]] bool notePositionInScope(const Note& note, const Clip& clip,
                                       const LiveEditScope& scope) {
    if (!scope.startQn) return true;
    if (clip.timebase != ClipTimebase::musical || clip.loop ||
        clip.sourceOffset != MusicalTime{}) return false;
    const auto start = clip.start + note.start;
    const auto end = start + note.length;
    return note.length.numerator > 0 && start >= clip.start &&
           end <= clip.start + clip.length &&
           start >= *scope.startQn && end <= *scope.endQn;
}

[[nodiscard]] const Note* findScopedNote(const Project& project,
                                         std::string_view patternId,
                                         std::string_view noteId) {
    const auto* pattern = findPattern(project, patternId);
    if (!pattern) return nullptr;
    const auto found = std::find_if(pattern->notes.begin(), pattern->notes.end(),
        [&](const Note& note) { return note.id == noteId; });
    return found == pattern->notes.end() ? nullptr : &*found;
}

[[nodiscard]] const Automation* findAutomation(const Project& project,
                                               std::string_view automationId) {
    const auto found = std::find_if(project.automation.begin(), project.automation.end(),
        [&](const Automation& lane) { return lane.id == automationId; });
    return found == project.automation.end() ? nullptr : &*found;
}

[[nodiscard]] bool automationHasPointAt(const Automation& lane,
                                        const MusicalTime& at) {
    return std::any_of(lane.points.begin(), lane.points.end(),
        [&](const AutomationPoint& point) { return point.at == at; });
}

void includeLiveEditRange(std::optional<MusicalTime>& start,
                          std::optional<MusicalTime>& end,
                          const MusicalTime& eventStart,
                          const MusicalTime& eventEnd) {
    if (!start || eventStart < *start) start = eventStart;
    if (!end || eventEnd > *end) end = eventEnd;
}

[[nodiscard]] std::optional<MusicalTime> musicalTimeFromJson(const Json& value) {
    try {
        if (value.is_number_integer()) return MusicalTime{value.get<std::int64_t>()};
        if (!value.is_object() || !value.contains("numerator") ||
            !value.contains("denominator") ||
            !value.at("numerator").is_number_integer() ||
            !value.at("denominator").is_number_integer()) return std::nullopt;
        return MusicalTime{value.at("numerator").get<std::int64_t>(),
                           value.at("denominator").get<std::int64_t>()};
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::string validateLiveEditOperations(const LiveEditScope& scope,
                                                     const Project& before,
                                                     const Json& operations) {
    if (const auto error = liveEditScopeError(scope); !error.empty()) return error;
    if (!operations.is_array() || operations.empty()) {
        return "live-edit requires at least one typed operation";
    }
    for (const auto& operation : operations) {
        if (!operation.is_object() || !operation.contains("op") ||
            !operation.at("op").is_string()) {
            return "live-edit operations must be typed command objects";
        }
        const auto kind = operation.at("op").get<std::string>();
        if (kind == "parameter.set") {
            if (!scope.operations.contains(LiveEditOperation::parameterSet) || scope.startQn) {
                return "parameter.set is not granted by this live-edit scope";
            }
            if (!operation.contains("target") || !operation.at("target").is_string()) {
                return "parameter.set requires a stable target address";
            }
            ParameterAddress target;
            try { target = parseParameterAddress(operation.at("target").get<std::string>()); }
            catch (...) { return "parameter.set target is malformed"; }
            if (!deviceBelongsToTrack(before, scope.trackId, target.deviceId) ||
                !targetMatchesScope(scope, target)) {
                return "parameter.set target is outside the granted track/device/parameter";
            }
            continue;
        }
        if (kind == "automation.point.add" || kind == "automation.point.set" ||
            kind == "automation.point.remove") {
            if (!scope.operations.contains(LiveEditOperation::automationPoints)) {
                return "automation point edits are not granted by this live-edit scope";
            }
            if (!operation.contains("automation_id") &&
                !operation.contains("lane_id")) return "automation point edit requires an existing lane";
            const auto laneId = operation.value("automation_id",
                operation.value("lane_id", std::string{}));
            const auto* lane = findAutomation(before, laneId);
            if (!lane || !deviceBelongsToTrack(before, scope.trackId, lane->target.deviceId) ||
                !targetMatchesScope(scope, lane->target)) {
                return "automation lane target is outside the granted track/device/parameter";
            }
            continue;
        }
        if (kind == "note.create" || kind == "note.add" || kind == "note.update" ||
            kind == "note.set" || kind == "note.remove" || kind == "note.delete") {
            if (!scope.operations.contains(LiveEditOperation::trackNotes) ||
                scope.deviceId || !operation.contains("pattern_id") ||
                !operation.at("pattern_id").is_string() ||
                !operation.contains("scope") || !operation.at("scope").is_string() ||
                operation.at("scope") != "shared") {
                return "only explicitly scoped shared-note operations on a unique target-track pattern are supported";
            }
            const auto patternId = operation.at("pattern_id").get<std::string>();
            if (!notePatternHasSingleScopedClip(before, patternId, scope)) {
                return "note edits cannot target reused or cross-track patterns";
            }
            continue;
        }
        return "operation is unsupported by this live-edit scope";
    }
    return {};
}

[[nodiscard]] Json liveEditChangeJson(const LiveEditChange& change) {
    const auto timeJson = [](const std::optional<MusicalTime>& time) -> Json {
        if (!time) return nullptr;
        return {{"numerator", time->numerator}, {"denominator", time->denominator}};
    };
    Json operations = Json::array();
    for (const auto operation : change.operations) {
        switch (operation) {
        case LiveEditOperation::parameterSet: operations.push_back("parameter.set"); break;
        case LiveEditOperation::automationPoints: operations.push_back("automation.points"); break;
        case LiveEditOperation::trackNotes: operations.push_back("track.notes"); break;
        }
    }
    return {{"branch", change.branch}, {"track_id", change.trackId},
            {"device_id", change.deviceId ? Json(*change.deviceId) : Json(nullptr)},
            {"parameter_id", change.parameterId ? Json(*change.parameterId) : Json(nullptr)},
            {"start_qn", timeJson(change.startQn)}, {"end_qn", timeJson(change.endQn)},
            {"operations", std::move(operations)}};
}
[[nodiscard]] LiveEditValidationResult validateLiveEditCandidateInternal(
    const LiveEditScope& scope, std::string_view branch,
    const Project& before, const Project& after) {
    const auto fail = [](std::string reason) {
        return LiveEditValidationResult{false, std::move(reason), std::nullopt};
    };
    if (const auto error = liveEditScopeError(scope); !error.empty()) return fail(error);
    if (scope.branch != branch) return fail("candidate branch differs from the granted live-edit branch");
    if (!findTrack(before, scope.trackId) || !findTrack(after, scope.trackId)) {
        return fail("granted target track is missing from the candidate");
    }

    const auto changes = history::diff(before, after);
    if (changes.empty()) return fail("live-edit candidate contains no authorized changes");
    std::set<LiveEditOperation> changedOperations;
    std::optional<MusicalTime> actualStartQn;
    std::optional<MusicalTime> actualEndQn;
    for (const auto& change : changes) {
        const auto& selector = change.selector;
        switch (selector.entity) {
        case history::ChangeEntity::device: {
            if (!scope.operations.contains(LiveEditOperation::parameterSet) || scope.startQn ||
                selector.field != "parameters" || selector.key.empty() ||
                !deviceBelongsToTrack(before, scope.trackId, selector.id) ||
                !deviceBelongsToTrack(after, scope.trackId, selector.id)) {
                return fail("candidate contains an out-of-scope or structural device change");
            }
            const ParameterAddress target{selector.id, selector.key};
            if (!targetMatchesScope(scope, target)) {
                return fail("parameter change is outside the granted device/parameter");
            }
            changedOperations.insert(LiveEditOperation::parameterSet);
            break;
        }
        case history::ChangeEntity::automation: {
            if (!scope.operations.contains(LiveEditOperation::automationPoints) ||
                selector.field != "points" || selector.id.empty()) {
                return fail("candidate contains unsupported automation structure or fields");
            }
            const auto* oldLane = findAutomation(before, selector.id);
            const auto* newLane = findAutomation(after, selector.id);
            if (!oldLane || !newLane || oldLane->target != newLane->target ||
                !deviceBelongsToTrack(before, scope.trackId, oldLane->target.deviceId) ||
                !deviceBelongsToTrack(after, scope.trackId, newLane->target.deviceId) ||
                !targetMatchesScope(scope, oldLane->target)) {
                return fail("automation edit is linked to a missing or out-of-scope parameter");
            }
            if (scope.startQn &&
                (!automationHasPointAt(*oldLane, *scope.startQn) ||
                 !automationHasPointAt(*oldLane, *scope.endQn) ||
                 !automationHasPointAt(*newLane, *scope.startQn) ||
                 !automationHasPointAt(*newLane, *scope.endQn))) {
                return fail("time-bounded automation requires guard points at both range boundaries");
            }
            const auto* point = change.after ? &*change.after :
                                change.before ? &*change.before : nullptr;
            if (!point || !point->is_object() || !point->contains("at")) {
                return fail("automation point edit has no stable position");
            }
            const auto at = musicalTimeFromJson(point->at("at"));
            if (!at) return fail("automation point position is malformed");
            if (scope.startQn &&
                (*at < *scope.startQn || *at >= *scope.endQn ||
                 !selector.intervalStart || !selector.intervalEnd ||
                 *selector.intervalStart < *scope.startQn ||
                 *selector.intervalEnd > *scope.endQn)) {
                return fail("automation point or its curve dependency escapes the granted QN range");
            }
            includeLiveEditRange(actualStartQn, actualEndQn,
                selector.intervalStart.value_or(*at),
                selector.intervalEnd.value_or(*at));
            changedOperations.insert(LiveEditOperation::automationPoints);
            break;
        }
        case history::ChangeEntity::note: {
            static const std::set<std::string, std::less<>> permittedNoteFields{
                "$entity", "start", "length", "pitch", "cents", "velocity",
                "pitch_expression", "pressure_expression", "timbre_expression", "channel",
            };
            if (!scope.operations.contains(LiveEditOperation::trackNotes) || scope.deviceId ||
                !permittedNoteFields.contains(selector.field) || selector.parentId.empty()) {
                return fail("candidate contains unsupported or out-of-scope note changes");
            }
            const Clip* oldClip = nullptr;
            const Clip* newClip = nullptr;
            if (!notePatternHasSingleScopedClip(before, selector.parentId, scope, &oldClip) ||
                !notePatternHasSingleScopedClip(after, selector.parentId, scope, &newClip) ||
                oldClip->id != newClip->id) {
                return fail("note edit affects a reused pattern or a clip outside the target track");
            }
            const auto* oldNote = findScopedNote(before, selector.parentId, selector.id);
            const auto* newNote = findScopedNote(after, selector.parentId, selector.id);
            if (!oldNote && !newNote) {
                return fail("changed note is missing from both candidate snapshots");
            }
            if (scope.startQn &&
                ((oldNote && !notePositionInScope(*oldNote, *oldClip, scope)) ||
                 (newNote && !notePositionInScope(*newNote, *newClip, scope)))) {
                return fail("note edit escapes the granted half-open QN range");
            }
            const auto includeNoteRange = [&](const Note* note, const Clip* clip) {
                if (!note || clip->timebase != ClipTimebase::musical || clip->loop ||
                    clip->sourceOffset != MusicalTime{}) return;
                const auto start = clip->start + note->start;
                includeLiveEditRange(actualStartQn, actualEndQn, start,
                                     start + note->length);
            };
            includeNoteRange(oldNote, oldClip);
            includeNoteRange(newNote, newClip);
            changedOperations.insert(LiveEditOperation::trackNotes);
            break;
        }
        default:
            return fail("candidate contains unsupported structural or project changes");
        }
    }
    for (const auto operation : changedOperations) {
        if (!scope.operations.contains(operation)) {
            return fail("candidate contains an operation not granted by this live-edit scope");
        }
    }

    // Parameter/automation dependencies include linked modulation targets. A
    // scoped source cannot indirectly affect an object outside the same scope.
    const auto semanticTargets = computeSemanticallyChangedTargets(before, after, changes);
    for (const auto& target : semanticTargets) {
        if (!deviceBelongsToTrack(before, scope.trackId, target.deviceId) ||
            !deviceBelongsToTrack(after, scope.trackId, target.deviceId) ||
            !semanticTargetMatchesScope(before, scope, target)) {
            return fail("linked control dependency escapes the granted track/device/parameter");
        }
    }

    LiveEditChange result;
    result.branch = scope.branch;
    result.trackId = scope.trackId;
    result.deviceId = scope.deviceId;
    result.parameterId = scope.parameterId;
    result.startQn = actualStartQn ? actualStartQn : scope.startQn;
    result.endQn = actualEndQn ? actualEndQn : scope.endQn;
    result.operations = std::move(changedOperations);
    return {true, {}, std::move(result)};
}
} // namespace protocol_detail

using namespace protocol_detail;

std::string Session::Impl::requestedBranch(const DispatchRequest& request,
                                           std::string_view key) const {
    const auto name = stringParam(request.params, key, false, {});
    if (name.empty() && !request.client.trustedUser) {
        paramsFault("parameter '" + std::string(key) +
                   "' is required for an untrusted client");
    }
    return resolveBranch(name, request.client);
}

SnapshotChoice Session::Impl::chooseSnapshot(
    const DispatchRequest& request, const nlohmann::json& selection) {
    auto& session = *this;
    const auto& client = request.client;
    const auto now = request.now;
    SnapshotChoice chosen;
    if (selection.contains("transaction_id")) {
        if (selection.contains("revision")) {
            paramsFault("preview cannot also specify a committed revision");
        }
        chosen.branch = stringParam(selection, "branch");
        chosen.transactionId = stringParam(selection, "transaction_id");
        chosen.baseRevision = stringParam(selection, "base_revision");
        if (!session.canRead(client, chosen.branch)) {
            domainFault("PERMISSION_DENIED", "client cannot read the preview branch");
        }
        const auto transaction = session.transactions.find(chosen.transactionId);
        if (transaction == session.transactions.end()) {
            domainFault("NOT_FOUND", "staged transaction does not exist");
        }
        const auto& staged = transaction->second;
        if (staged.clientId != client.clientId && !client.trustedUser) {
            domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
        }
        if (staged.branch != chosen.branch || staged.baseRevision != chosen.baseRevision) {
            paramsFault("preview branch/base_revision does not match the staged transaction");
        }
        if (session.repository->head(chosen.branch).headRevision != staged.baseRevision) {
            const auto currentHead = session.repository->head(chosen.branch).headRevision;
            const auto baseRevision = staged.baseRevision;
            session.retireTransactionReplay(chosen.transactionId);
            session.transactions.erase(transaction);
            domainFault("STALE_REVISION", "staged preview target head changed",
                        {{"branch", chosen.branch}, {"base_revision", baseRevision},
                         {"current_head", currentHead}});
        }
        for (const auto& source : staged.sourcePins) {
            const auto currentHead = session.repository->head(source.branch).headRevision;
            if (currentHead != source.revision) {
                const auto sourceBranch = source.branch;
                const auto sourceRevision = source.revision;
                session.retireTransactionReplay(chosen.transactionId);
                session.transactions.erase(transaction);
                domainFault("STALE_REVISION", "staged merge source head changed",
                            {{"branch", sourceBranch}, {"source_revision", sourceRevision},
                             {"current_head", currentHead}});
            }
        }
        if (staged.clientId == client.clientId || client.trustedUser) {
            transaction->second.lastActivity = now;
        }
        chosen.project = staged.candidate;
        chosen.revision = staged.baseRevision;
        chosen.preview = true;
        return chosen;
    }

    auto branchName = stringParam(selection, "branch", false, {});
    if (branchName.empty() && !client.trustedUser) {
        paramsFault("parameter 'branch' is required for an untrusted client");
    }
    chosen.branch = session.resolveBranch(branchName, client);
    chosen.revision = stringParam(selection, "revision", false, {});
    if (!session.canRead(client, chosen.branch) ||
        (!chosen.revision.empty() &&
         !session.canReadRevisionFromBranch(client, chosen.branch, chosen.revision))) {
        domainFault("PERMISSION_DENIED",
                    "client cannot read the requested branch or revision");
    }
    chosen.project = session.loadAuthorized(client, chosen.branch, chosen.revision);
    if (chosen.revision.empty()) chosen.revision = chosen.project.revisionId;
    return chosen;
}

LiveTapContext Session::Impl::requireLiveTapContext(
    const DispatchRequest& request, const SnapshotChoice& chosen) const {
    const auto& session = *this;
    const auto& client = request.client;
    if (!session.options.liveInspector) {
        domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
    }
    if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
        domainFault("PERMISSION_DENIED",
                    "Live descriptors require sharedMonitor and an audio media grant");
    }
    if (chosen.preview) paramsFault("Live tap descriptors require a committed active graph");
    if (session.repository->head(chosen.branch).headRevision != chosen.revision) {
        domainFault("STALE_REVISION", "Live tap descriptors require the current branch head");
    }
    const auto context = session.options.liveInspector->active_live_tap_context();
    if (context.graph.compiling ||
        context.graph.activeProjectId != chosen.project.id ||
        context.graph.activeBranch != chosen.branch ||
        context.graph.activeRevision != chosen.revision) {
        domainFault("STALE_REVISION",
                    "Live tap descriptors do not match the requested actual graph");
    }
    return context;
}

LiveEditValidationResult validateLiveEditCandidate(
    const LiveEditScope& scope, std::string_view branch,
    const Project& before, const Project& after) {
    return validateLiveEditCandidateInternal(scope, branch, before, after);
}

std::set<ParameterAddress> Session::Impl::semanticallyChangedTargets(
    const Project& before, const Project& after) const {
    return computeSemanticallyChangedTargets(before, after);
}

ClientContext ClientContext::trustedStudio() {
    ClientContext context;
    context.clientId = "studio";
    context.trustedUser = true;
    return context;
}

void Session::Impl::retireIdempotencyKey(std::string_view clientId,
                                         std::string_view key,
                                         std::string_view fingerprint,
                                         bool trustedUser) {
    const auto mapKey = std::pair{std::string(clientId), std::string(key)};
    const auto found = idempotency.find(mapKey);
    if (found != idempotency.end()) trustedUser = found->second.trustedUser;
    const std::string_view retiredFingerprint =
        found == idempotency.end() ? fingerprint : std::string_view(found->second.fingerprint);
    const auto [retired, inserted] =
        idempotencyRetired.emplace(
            mapKey, RetiredIdempotencyEntry{fingerprintDigest(retiredFingerprint), trustedUser});
    (void)retired;
    if (inserted && found == idempotency.end()) {
        ++idempotencyClientKeyCounts[{std::string(clientId), trustedUser}];
        if (trustedUser) ++trustedIdempotencyKeyCount;
        else ++idempotencyKeyCount;
    }
    if (found == idempotency.end()) return;
    idempotencyBytes -= std::min(idempotencyBytes, found->second.bytes);
    idempotency.erase(found);
}

void Session::Impl::retireIdempotencyForClient(std::string_view clientId) {
    const auto ownedClient = std::string(clientId);
    auto active = idempotency.lower_bound({ownedClient, {}});
    while (active != idempotency.end() && active->first.first == clientId) {
        const auto key = active->first.second;
        const auto fingerprint = active->second.fingerprint;
        const bool trustedUser = active->second.trustedUser;
        ++active;
        retireIdempotencyKey(clientId, key, fingerprint, trustedUser);
    }
}

void Session::Impl::forgetIdempotencyForClient(std::string_view clientId) {
    const auto ownedClient = std::string(clientId);
    for (const bool trustedUser : {false, true}) {
        const auto count = idempotencyClientKeyCounts.find({ownedClient, trustedUser});
        if (count == idempotencyClientKeyCounts.end()) continue;
        if (trustedUser) {
            trustedIdempotencyKeyCount -=
                std::min(trustedIdempotencyKeyCount, count->second);
        } else {
            idempotencyKeyCount -= std::min(idempotencyKeyCount, count->second);
        }
        idempotencyClientKeyCounts.erase(count);
    }
    auto active = idempotency.lower_bound({ownedClient, {}});
    while (active != idempotency.end() && active->first.first == clientId) {
        idempotencyBytes -= std::min(idempotencyBytes, active->second.bytes);
        active = idempotency.erase(active);
    }
    auto retired = idempotencyRetired.lower_bound({ownedClient, {}});
    while (retired != idempotencyRetired.end() && retired->first.first == clientId) {
        retired = idempotencyRetired.erase(retired);
    }
}

void Session::Impl::retireTransactionReplay(std::string_view transactionId) {
    for (auto it = idempotency.begin(); it != idempotency.end();) {
        const auto& entry = it->second;
        const bool stagedResponse = entry.method == "edit" ||
            (entry.method == "merge" && entry.response.is_object() &&
             entry.response.contains("result") && entry.response.at("result").is_object() &&
             entry.response.at("result").value("preview", false));
        const bool referencesTransaction = entry.response.is_object() &&
            entry.response.contains("result") && entry.response.at("result").is_object() &&
            entry.response.at("result").value("transaction_id", std::string{}) == transactionId;
        if (!stagedResponse || !referencesTransaction) {
            ++it;
            continue;
        }
        idempotencyRetired.emplace(
            it->first, RetiredIdempotencyEntry{
                fingerprintDigest(entry.fingerprint), entry.trustedUser});
        idempotencyBytes -= std::min(idempotencyBytes, entry.bytes);
        it = idempotency.erase(it);
    }
}

void Session::Impl::retireTapReplay(std::string_view clientId, std::string_view tapId) {
    const auto ownedClient = std::string(clientId);
    auto active = idempotency.lower_bound({ownedClient, {}});
    while (active != idempotency.end() && active->first.first == clientId) {
        const auto& entry = active->second;
        if (entry.method != "tap.start" || !entry.response.is_object()) {
            ++active;
            continue;
        }
        const auto result = entry.response.find("result");
        if (result == entry.response.end() || !result->is_object() ||
            result->value("tap_id", std::string{}) != tapId) {
            ++active;
            continue;
        }
        const auto key = active->first.second;
        const auto fingerprint = entry.fingerprint;
        const bool trustedUser = entry.trustedUser;
        ++active;
        retireIdempotencyKey(clientId, key, fingerprint, trustedUser);
    }
}

void Session::Impl::retireTapStartReplaysForClient(std::string_view clientId) {
    const auto ownedClient = std::string(clientId);
    auto active = idempotency.lower_bound({ownedClient, {}});
    while (active != idempotency.end() && active->first.first == clientId) {
        const auto& entry = active->second;
        if (entry.method != "tap.start") {
            ++active;
            continue;
        }
        const auto key = active->first.second;
        const auto fingerprint = entry.fingerprint;
        const bool trustedUser = entry.trustedUser;
        ++active;
        retireIdempotencyKey(clientId, key, fingerprint, trustedUser);
    }
}

std::chrono::steady_clock::time_point Session::Impl::transactionNow() const noexcept {
    if (options.transactionClock) {
        try {
            return options.transactionClock();
        } catch (...) {
            // A broken host clock must not disable transaction expiry.
        }
    }
    return std::chrono::steady_clock::now();
}

std::chrono::steady_clock::duration Session::Impl::transactionIdleTtl() const noexcept {
    using Clock = std::chrono::steady_clock;
    const auto minimum =
        std::chrono::duration_cast<Clock::duration>(kMinimumStagedTransactionIdleTtl);
    const auto maximum =
        std::chrono::duration_cast<Clock::duration>(kMaximumStagedTransactionIdleTtl);
    const auto configured = options.stagedTransactionIdleTtl;
    if (configured < minimum) return minimum;
    return std::min(configured, maximum);
}

std::size_t Session::Impl::transactionLimitPerClient() const noexcept {
    return std::min(options.maxStagedTransactionsPerClient,
                    kMaxStagedTransactionsPerClient);
}

std::size_t Session::Impl::transactionLimitGlobal() const noexcept {
    return std::min(options.maxStagedTransactions, kMaxStagedTransactions);
}

void Session::Impl::expireStagedTransactions(std::chrono::steady_clock::time_point now) {
    const auto idleTtl = transactionIdleTtl();
    for (auto transaction = transactions.begin(); transaction != transactions.end();) {
        const auto lastActivity = transaction->second.lastActivity;
        if (now < lastActivity || now - lastActivity < idleTtl) {
            ++transaction;
            continue;
        }
        const auto transactionId = transaction->first;
        retireTransactionReplay(transactionId);
        transaction = transactions.erase(transaction);
    }
}

nlohmann::json Session::Impl::dispatch(const nlohmann::json& request,
                                      const ClientContext& client) {
    requireOwnerThread();
    Json id = nullptr;
    std::string method;
    Json params = Json::object();
    try {
        if (!request.is_object()) throw RpcFault(-32600, "JSON-RPC request must be an object");
        if (!request.contains("jsonrpc") || !request.at("jsonrpc").is_string() ||
            request.at("jsonrpc") != "2.0") {
            throw RpcFault(-32600, "jsonrpc must be '2.0'");
        }
        if (!request.contains("id") || request.at("id").is_object() ||
            request.at("id").is_array() || request.at("id").is_boolean()) {
            throw RpcFault(-32600, "request id must be a string, number, or null");
        }
        id = request.at("id");
        if (!request.contains("method") || !request.at("method").is_string()) {
            throw RpcFault(-32600, "method must be a string");
        }
        method = request.at("method").get<std::string>();
        params = requireParams(request);
        if (client.clientId.empty()) throw RpcFault(-32602, "client context requires a stable clientId");
    } catch (const RpcFault& error) {
        return errorResponse(id, error);
    } catch (const std::exception& error) {
        return errorResponse(id, RpcFault(-32600, error.what()));
    }
    if (revokedClients.contains(client.clientId)) {
        return errorResponse(id, RpcFault(-32000,
            "client identity has been terminally revoked", "CLIENT_REVOKED"));
    }

    const auto now = transactionNow();
    expireStagedTransactions(now);

    const bool mutation = hasMutationKey(method);
    bool cacheMutationResponse = false;
    std::string key;
    std::pair<std::string, std::string> idempotencyKey;
    std::string fingerprint;
    if (mutation) {
        try {
            key = stringParam(params, "idempotency_key");
            if (key.size() > kMaxIdempotencyKeyBytes) {
                paramsFault("idempotency_key exceeds the supported 256-byte limit");
            }
            idempotencyKey = {client.clientId, key};
            fingerprint = method + "\n" + params.dump();
            if (fingerprint.size() > kMaxIdempotencyFingerprintBytes) {
                paramsFault("mutation request exceeds the bounded idempotency fingerprint limit");
            }
            if (const auto existing = idempotency.find(idempotencyKey); existing != idempotency.end()) {
                if (existing->second.trustedUser != client.trustedUser ||
                    existing->second.fingerprint != fingerprint) {
                    return errorResponse(id, RpcFault(-32000,
                        "idempotency key was already used with a different request",
                        "IDEMPOTENCY_KEY_REUSED"));
                }
                const auto& cached = existing->second;
                const bool stagedResponse = cached.method == "edit" ||
                    (cached.method == "merge" && cached.response.is_object() &&
                     cached.response.contains("result") &&
                     cached.response.at("result").is_object() &&
                     cached.response.at("result").value("preview", false));
                auto replay = cached.response;
                if (stagedResponse && replay.is_object() &&
                    replay.contains("result") && replay.at("result").is_object()) {
                    const auto transactionId =
                        replay.at("result").value("transaction_id", std::string{});
                    const auto transaction = transactions.find(transactionId);
                    if (transaction == transactions.end()) {
                        // Other staged-transaction removal paths retire this replay; an active
                        // replay with no staged transaction therefore represents a commit.
                        replay["result"]["transaction_consumed"] = true;
                    } else if (transaction->second.clientId == client.clientId) {
                        transaction->second.lastActivity = now;
                    }
                }
                replay["id"] = id;
                return replay;
            }
            if (const auto retired = idempotencyRetired.find(idempotencyKey);
                retired != idempotencyRetired.end()) {
                if (retired->second.trustedUser != client.trustedUser) {
                    return errorResponse(id, RpcFault(-32000,
                        "idempotency key was already used with a different request",
                        "IDEMPOTENCY_KEY_REUSED"));
                }
                const bool sameBody =
                    retired->second.fingerprintDigest == fingerprintDigest(fingerprint);
                return errorResponse(id, RpcFault(-32000,
                    sameBody ? "idempotency key has expired and cannot be applied again"
                             : "idempotency key was already used with a different request",
                    sameBody ? "IDEMPOTENCY_KEY_EXPIRED" : "IDEMPOTENCY_KEY_REUSED"));
            }
            if (!idempotencyCapacityAvailable(*this, client.clientId, client.trustedUser)) {
                return errorResponse(id, RpcFault(-32000,
                    "client idempotency history reached its bounded lifetime capacity",
                    "IDEMPOTENCY_CAPACITY"));
            }
        } catch (const RpcFault& error) {
            return errorResponse(id, error);
        }
    }
    const DispatchRequest dispatchRequest{id, method, params, client, now, cacheMutationResponse};
    Json response;
    try {
        if (client.liveEditScope &&
            (method == "branch" || method == "merge" || method == "rewind" ||
             method == "undo" || method == "redo" || method == "execute")) {
            domainFault("PERMISSION_DENIED",
                        "this operation is unsupported while an explicit live-edit scope is active");
        }
        if (!dispatchEdit(dispatchRequest, response) &&
            !dispatchHistory(dispatchRequest, response) &&
            !dispatchTap(dispatchRequest, response) &&
            !dispatchObservation(dispatchRequest, response)) {
            throw RpcFault(-32601, "method not found");
        }
    } catch (const RpcFault& error) {
        response = errorResponse(id, error);
        if (!error.domainCode.empty()) {
            queueEvent({SessionEventKind::requestFailed, client.clientId, {}, {}, {}, {}, 0,
                        error.domainCode, error.what()});
        }
    } catch (const std::exception& error) {
        response = errorResponse(id, RpcFault(-32000, error.what(), "INTERNAL_ERROR"));
        queueEvent({SessionEventKind::requestFailed, client.clientId, {}, {}, {}, {}, 0,
                    "INTERNAL_ERROR", error.what()});
    } catch (...) {
        response = errorResponse(id, RpcFault(-32603, "unknown Session dispatch error"));
    }
    if (mutation && ((response.is_object() && response.contains("result")) ||
                     cacheMutationResponse)) {
        const auto responseBytes = response.dump().size();
        const auto entryBytes = responseBytes + fingerprint.size() + key.size() +
                                client.clientId.size() + method.size() + 128U;
        if (responseBytes > kClientReplayBytes || entryBytes > kClientReplayBytes) {
            retireIdempotencyKey(client.clientId, key, fingerprint, client.trustedUser);
        } else {
            while (true) {
                std::size_t clientEntries = 0;
                std::size_t clientBytes = 0;
                std::size_t globalEntries = 0;
                std::size_t globalBytes = 0;
                for (const auto& [storedKey, entry] : idempotency) {
                    if (storedKey.first == client.clientId &&
                        entry.trustedUser == client.trustedUser) {
                        ++clientEntries;
                        clientBytes += entry.bytes;
                    }
                    if (entry.trustedUser == client.trustedUser) {
                        ++globalEntries;
                        globalBytes += entry.bytes;
                    }
                }
                const bool clientOver = clientEntries >= kClientReplayEntries ||
                    clientBytes + entryBytes > kClientReplayBytes;
                const auto globalEntryLimit = client.trustedUser
                    ? kGlobalTrustedReplayEntries : kGlobalReplayEntries;
                const auto globalByteLimit = client.trustedUser
                    ? kGlobalTrustedReplayBytes : kGlobalReplayBytes;
                const bool globalOver = globalEntries >= globalEntryLimit ||
                    globalBytes + entryBytes > globalByteLimit;
                if (!clientOver && !globalOver) break;

                auto oldest = idempotency.end();
                for (auto it = idempotency.begin(); it != idempotency.end(); ++it) {
                    if (clientOver &&
                        (it->first.first != client.clientId ||
                         it->second.trustedUser != client.trustedUser)) continue;
                    if (!clientOver && globalOver &&
                        it->second.trustedUser != client.trustedUser) continue;
                    if (oldest == idempotency.end() ||
                        it->second.sequence < oldest->second.sequence) oldest = it;
                }
                if (oldest == idempotency.end()) {
                    retireIdempotencyKey(client.clientId, key, fingerprint,
                                         client.trustedUser);
                    break;
                }
                const auto evictedClient = oldest->first.first;
                const auto evictedKey = oldest->first.second;
                retireIdempotencyKey(evictedClient, evictedKey);
            }
            if (!idempotencyRetired.contains(idempotencyKey)) {
                const auto [cached, inserted] = idempotency.emplace(
                    idempotencyKey, IdempotencyEntry{
                        method, fingerprint, response, entryBytes, ++idempotencySequence,
                        client.trustedUser});
                (void)cached;
                if (inserted) {
                    ++idempotencyClientKeyCounts[{client.clientId, client.trustedUser}];
                    if (client.trustedUser) ++trustedIdempotencyKeyCount;
                    else ++idempotencyKeyCount;
                    idempotencyBytes += entryBytes;
                }
            }
        }
    }
    return response;
}

nlohmann::json Session::dispatch(const nlohmann::json& request,
                                 const ClientContext& client) {
    impl_->requireOwnerThread();
    auto response = impl_->dispatch(request, client);
    impl_->notifyPending();
    return response;
}

} // namespace divisi
