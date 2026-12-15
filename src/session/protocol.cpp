#include "session_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/authorized_jobs.hpp>
#include <divisi/catalog.hpp>
#include <divisi/external.hpp>
#include <divisi/live.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cctype>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace divisi {
namespace {

using Json = nlohmann::json;

struct RpcFault final : std::runtime_error {
    int rpcCode;
    std::string domainCode;
    Json data;

    RpcFault(int jsonRpcCode, const std::string& message, std::string code = {}, Json details = Json::object())
        : std::runtime_error(message), rpcCode(jsonRpcCode),
          domainCode(std::move(code)), data(std::move(details)) {}
};

[[noreturn]] void paramsFault(const std::string& message) {
    throw RpcFault(-32602, message);
}

[[noreturn]] void domainFault(std::string code, const std::string& message,
                              Json data = Json::object()) {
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
                                      bool required = true, std::string fallback = {}) {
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

[[nodiscard]] Json changeArray(const std::vector<history::Change>& changes) {
    Json result = Json::array();
    for (const auto& change : changes) result.push_back(history::changeToJson(change));
    return result;
}

[[nodiscard]] bool containsString(const Json& object, std::string_view key,
                                  std::string_view value) {
    const auto field = object.find(std::string(key));
    if (field == object.end() || !field->is_array()) return false;
    return std::any_of(field->begin(), field->end(), [&](const Json& item) {
        return item.is_string() && item.get<std::string>() == value;
    });
}

[[nodiscard]] bool mediaDeliveryGranted(const ClientContext& client,
                                        std::string_view mimeType) noexcept {
    if (client.trustedUser) return true;
    const bool modality = mimeType == "audio/wav" ? client.audioMediaAllowed :
                         mimeType == "image/png" ? client.imageMediaAllowed : false;
    return modality && (client.inlineMediaAllowed || client.localFileRefsAllowed);
}

[[nodiscard]] bool requestedMediaGranted(std::string_view method, const Json& params,
                                         const ClientContext& client) {
    const bool audio = method == "listen" ||
        ((method == "analyze" || method == "compare") &&
         containsString(params, "outputs", "audio"));
    const bool image = method == "observe" ||
        ((method == "analyze" || method == "compare") &&
         params.contains("views") && params.at("views").is_array() &&
         !params.at("views").empty());
    return (!audio || mediaDeliveryGranted(client, "audio/wav")) &&
           (!image || mediaDeliveryGranted(client, "image/png"));
}

[[nodiscard]] Json externalDependencyIdsJson(const ExternalDependencyIds& ids) {
    return Json{{"affected_device_ids", ids.deviceIds},
                {"affected_track_ids", ids.trackIds}};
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
    std::set<ParameterAddress>* explicitControlTargets = nullptr) {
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

[[nodiscard]] std::vector<std::string> affectedTracks(const Project& before,
                                                       const Project& after,
                                                       const std::vector<history::Change>& changes) {
    std::set<std::string, std::less<>> affected;
    const auto addProject = [&](const Project& project, const history::ChangeSelector& selector) {
        using history::ChangeEntity;
        const auto addPattern = [&](std::string_view patternId) {
            for (const auto& clip : project.clips) {
                if (clip.patternId == patternId) affected.insert(clip.trackId);
            }
        };
        switch (selector.entity) {
        case ChangeEntity::track:
            if (findTrack(project, selector.id)) affected.insert(selector.id);
            break;
        case ChangeEntity::device:
            for (const auto& track : project.tracks) {
                if (std::find(track.deviceIds.begin(), track.deviceIds.end(), selector.id) != track.deviceIds.end()) {
                    affected.insert(track.id);
                }
            }
            break;
        case ChangeEntity::clip:
            if (const auto* clip = findClip(project, selector.id)) affected.insert(clip->trackId);
            break;
        case ChangeEntity::pattern:
            addPattern(selector.id);
            break;
        case ChangeEntity::note:
            if (!selector.parentId.empty()) addPattern(selector.parentId);
            break;
        case ChangeEntity::automation:
            for (const auto& automation : project.automation) {
                if (automation.id == selector.id) {
                    for (const auto& track : project.tracks) {
                        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), automation.target.deviceId) != track.deviceIds.end()) {
                            affected.insert(track.id);
                        }
                    }
                }
            }
            break;
        case ChangeEntity::modulation:
            for (const auto& modulation : project.modulations) {
                if (modulation.id == selector.id) {
                    for (const auto& track : project.tracks) {
                        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), modulation.target.deviceId) != track.deviceIds.end()) {
                            affected.insert(track.id);
                        }
                    }
                }
            }
            break;
        case ChangeEntity::send:
            for (const auto& track : project.tracks) {
                for (const auto& send : track.sends) if (send.id == selector.id) affected.insert(track.id);
            }
            break;
        default:
            break;
        }
    };
    for (const auto& change : changes) {
        addProject(before, change.selector);
        addProject(after, change.selector);
    }
    return {affected.begin(), affected.end()};
}

[[nodiscard]] Json stringArray(const std::vector<std::string>& values) {
    return Json(values);
}

[[nodiscard]] Json serializeAffected(const Project& before, const Project& after,
                                     const std::vector<history::Change>& changes) {
    return stringArray(affectedTracks(before, after, changes));
}

[[nodiscard]] bool hasMutationKey(std::string_view method) {
    return method == "branch" || method == "edit" || method == "commit" ||
           method == "merge" || method == "discard" || method == "rewind" ||
           method == "undo" || method == "redo" || method == "analyze" ||
           method == "compare" || method == "render" || method == "execute" ||
           method == "tap.start";
}

[[nodiscard]] bool revisionAncestor(Repository& repository, std::string_view descendant,
                                    std::string_view candidateAncestor) {
    std::vector<std::string> pending{std::string(descendant)};
    std::set<std::string, std::less<>> visited;
    while (!pending.empty()) {
        auto current = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (current == candidateAncestor) return true;
        try {
            const auto revision = repository.revision(current);
            pending.insert(pending.end(), revision.parents.begin(), revision.parents.end());
        } catch (...) {
            // Invalid parent edges are ignored; no unrelated revision becomes an ancestor.
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::string> commonAncestor(Repository& repository,
                                                         std::string_view first,
                                                         std::string_view second) {
    const auto distances = [&](std::string_view start) {
        std::map<std::string, std::size_t, std::less<>> result;
        std::vector<std::pair<std::string, std::size_t>> pending{{std::string(start), 0}};
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto [current, distance] = pending[i];
            const auto known = result.find(current);
            if (known != result.end() && known->second <= distance) continue;
            result[current] = distance;
            try {
                const auto info = repository.revision(current);
                for (const auto& parent : info.parents) pending.emplace_back(parent, distance + 1);
            } catch (...) {
                // Broken ancestry cannot be selected as a merge base.
            }
        }
        return result;
    };
    const auto left = distances(first);
    const auto right = distances(second);
    std::optional<std::string> best;
    std::size_t bestDistance = std::numeric_limits<std::size_t>::max();
    std::int64_t bestTime = std::numeric_limits<std::int64_t>::min();
    for (const auto& [revisionId, leftDistance] : left) {
        const auto found = right.find(revisionId);
        if (found == right.end()) continue;
        const auto total = leftDistance + found->second;
        std::int64_t created = 0;
        try { created = repository.revision(revisionId).createdAtUnixMs; } catch (...) {}
        if (total < bestDistance || (total == bestDistance && created > bestTime)) {
            best = revisionId;
            bestDistance = total;
            bestTime = created;
        }
    }
    return best;
}

[[nodiscard]] Json revisionJson(const RevisionInfo& revision) {
    return {
        {"revision", revision.id},
        {"parents", revision.parents},
        {"branch", revision.branch},
        {"author", revision.author},
        {"label", revision.label},
        {"created_at_unix_ms", revision.createdAtUnixMs},
    };
}

[[nodiscard]] std::string objectArrayKey(std::string_view object) {
    if (object == "track" || object == "tracks") return "tracks";
    if (object == "device" || object == "devices") return "devices";
    if (object == "pattern" || object == "patterns") return "patterns";
    if (object == "clip" || object == "clips") return "clips";
    if (object == "automation" || object == "automation_lane") return "automation";
    if (object == "modulation" || object == "modulations") return "modulations";
    if (object == "asset" || object == "assets") return "assets";
    if (object == "output" || object == "outputs") return "outputs";
    if (object == "tempo" || object == "tempo_point") return "tempo_map";
    if (object == "time_signature" || object == "time_signature_point") return "time_signature_map";
    return {};
}

[[nodiscard]] Json selectFields(const Json& value, const Json& fields) {
    if (!fields.is_array() || !value.is_object()) paramsFault("fields must be an array of field names");
    Json selected = Json::object();
    for (const auto& field : fields) {
        if (!field.is_string()) paramsFault("each requested field must be a string");
        const auto name = field.get<std::string>();
        if (value.contains(name)) selected[name] = value.at(name);
    }
    return selected;
}
[[nodiscard]] Json objectById(const Json& array, std::string_view id) {
    if (!array.is_array()) return nullptr;
    const auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
        return item.is_object() && item.value("id", std::string{}) == std::string(id);
    });
    return found == array.end() ? Json(nullptr) : *found;
}

[[nodiscard]] Json selectorObject(const Json& root, const history::ChangeSelector& selector) {
    using history::ChangeEntity;
    if (selector.entity == ChangeEntity::project) return root;
    if (selector.entity == ChangeEntity::tempoPoint ||
        selector.entity == ChangeEntity::timeSignaturePoint) {
        const auto key = selector.entity == ChangeEntity::tempoPoint ? "tempo_map" : "time_signature_map";
        for (const auto& item : root.value(key, Json::array())) {
            if (!item.is_object() || !item.contains("at")) continue;
            const auto& at = item.at("at");
            if (at.is_object() && at.contains("numerator") && at.contains("denominator") &&
                MusicalTime{at.at("numerator").get<std::int64_t>(),
                            at.at("denominator").get<std::int64_t>()}.toString() == selector.id) {
                return item;
            }
        }
        return nullptr;
    }
    const auto object = [&](std::string_view key) {
        return objectById(root.value(std::string(key), Json::array()), selector.id);
    };
    switch (selector.entity) {
    case ChangeEntity::track: return object("tracks");
    case ChangeEntity::device: {
        auto result = object("devices");
        if (result.is_object() && selector.field == "parameters" && !selector.key.empty()) {
            return result.value("parameters", Json::object()).value(selector.key, Json(nullptr));
        }
        return result;
    }
    case ChangeEntity::pattern: return object("patterns");
    case ChangeEntity::clip: return object("clips");
    case ChangeEntity::automation: return object("automation");
    case ChangeEntity::modulation: return object("modulations");
    case ChangeEntity::asset: return object("assets");
    case ChangeEntity::output: return object("outputs");
    case ChangeEntity::send: {
        auto track = objectById(root.value("tracks", Json::array()), selector.parentId);
        return track.is_object() ? objectById(track.value("sends", Json::array()), selector.id) : Json(nullptr);
    }
    case ChangeEntity::note: {
        auto pattern = objectById(root.value("patterns", Json::array()), selector.parentId);
        return pattern.is_object() ? objectById(pattern.value("notes", Json::array()), selector.id) : Json(nullptr);
    }
    case ChangeEntity::pad: {
        auto device = objectById(root.value("devices", Json::array()), selector.parentId);
        return device.is_object() ? objectById(device.value("pads", Json::array()), selector.id) : Json(nullptr);
    }
    default: return nullptr;
    }
}

[[nodiscard]] std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

[[nodiscard]] Json findSnapshot(const Project& project, const Json& params,
                                std::string_view branch, std::string_view revision) {
    const auto query = stringParam(params, "query", false, {});
    if (query.size() > 256) paramsFault("query exceeds 256 characters");
    auto entityFilter = stringParam(params, "entity", false, {});
    if (entityFilter == "notes" || entityFilter == "sends" || entityFilter == "pads") {
        entityFilter.pop_back();
    } else if (entityFilter == "tracks" || entityFilter == "devices" ||
               entityFilter == "patterns" || entityFilter == "clips" ||
               entityFilter == "assets" || entityFilter == "outputs" ||
               entityFilter == "modulations") {
        entityFilter.pop_back();
    } else if (entityFilter == "automation_lanes" || entityFilter == "automation_lane") {
        entityFilter = "automation";
    }
    if (entityFilter == "tempo") entityFilter = "tempo_point";
    if (entityFilter == "time_signature") entityFilter = "time_signature_point";
    const auto queryLower = lowerAscii(query);
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    const auto root = toJson(project);
    std::size_t total = 0;
    Json page = Json::array();
    const auto appendMatch = [&](Json match) {
        if (total >= offset && page.size() < limit) page.push_back(std::move(match));
        ++total;
    };
    const auto add = [&](history::ChangeEntity entity, std::string id, std::string parent,
                         const Json& object, const std::string& displayEntity = {}) {
        std::string name = object.value("name", std::string{});
        if (name.empty()) name = object.value("label", std::string{});
        if (name.empty()) name = object.value("key", std::string{});
        const auto kind = object.value("kind", std::string{});
        const auto entityName = displayEntity.empty() ? history::entityName(entity) : displayEntity;
        if (!entityFilter.empty() && entityFilter != entityName) return;
        if (!queryLower.empty() &&
            lowerAscii(id + " " + name + " " + kind).find(queryLower) == std::string::npos) return;
        history::ChangeSelector selector;
        selector.entity = entity;
        selector.id = std::move(id);
        selector.parentId = std::move(parent);
        appendMatch({{"selector", history::selectorToJson(selector)},
                     {"entity", entityName}, {"id", selector.id},
                     {"name", name}, {"kind", kind}});
    };
    const auto addArray = [&](std::string_view key, history::ChangeEntity entity) {
        for (const auto& item : root.value(std::string(key), Json::array())) {
            add(entity, item.value("id", std::string{}), {}, item);
        }
    };
    addArray("tracks", history::ChangeEntity::track);
    addArray("devices", history::ChangeEntity::device);
    addArray("patterns", history::ChangeEntity::pattern);
    addArray("clips", history::ChangeEntity::clip);
    addArray("automation", history::ChangeEntity::automation);
    addArray("modulations", history::ChangeEntity::modulation);
    addArray("assets", history::ChangeEntity::asset);
    addArray("outputs", history::ChangeEntity::output);
    for (const auto& device : root.value("devices", Json::array())) {
        const auto deviceId = device.value("id", std::string{});
        for (const auto& pad : device.value("pads", Json::array())) {
            add(history::ChangeEntity::pad, pad.value("id", std::string{}), deviceId, pad);
        }
        const auto parameters = device.value("parameters", Json::object());
        for (auto it = parameters.begin(); it != parameters.end(); ++it) {
            history::ChangeSelector selector{history::ChangeEntity::device, deviceId,
                                               "parameters", it.key(), {}, {}, {}};
            const auto& name = it.key();
            if ((entityFilter.empty() || entityFilter == "parameter") &&
                (queryLower.empty() || lowerAscii(deviceId + " " + name + " " +
                    device.value("kind", std::string{})).find(queryLower) != std::string::npos)) {
                appendMatch({{"selector", history::selectorToJson(selector)},
                             {"entity", "parameter"}, {"id", deviceId + "/" + name},
                             {"name", name}, {"kind", device.value("kind", std::string{})}});
        }
    }
    }
    for (const auto& track : root.value("tracks", Json::array())) {
        const auto trackId = track.value("id", std::string{});
        for (const auto& send : track.value("sends", Json::array())) {
            add(history::ChangeEntity::send, send.value("id", std::string{}), trackId, send);
        }
    }
    for (const auto& pattern : root.value("patterns", Json::array())) {
        const auto patternId = pattern.value("id", std::string{});
        for (const auto& note : pattern.value("notes", Json::array())) {
            add(history::ChangeEntity::note, note.value("id", std::string{}), patternId, note);
        }
    }
    for (const auto& point : root.value("tempo_map", Json::array())) {
        const auto& at = point.at("at");
        const auto time = MusicalTime{at.at("numerator").get<std::int64_t>(),
                                      at.at("denominator").get<std::int64_t>()}.toString();
        add(history::ChangeEntity::tempoPoint, time, {}, point);
    }
    for (const auto& point : root.value("time_signature_map", Json::array())) {
        const auto& at = point.at("at");
        const auto time = MusicalTime{at.at("numerator").get<std::int64_t>(),
                                      at.at("denominator").get<std::int64_t>()}.toString();
        add(history::ChangeEntity::timeSignaturePoint, time, {}, point);
    }
    return {{"branch", branch}, {"revision", revision}, {"query", query},
            {"entity", entityFilter}, {"offset", offset}, {"total", total},
            {"has_more", total > offset + page.size()}, {"matches", std::move(page)}};
}

[[nodiscard]] Json inspectSnapshot(const Project& project, const Json& params,
                                  std::string_view branch, std::string_view revision) {
    const auto object = stringParam(params, "object", false, "summary");
    const auto id = stringParam(params, "id", false, {});
    const auto projectJson = toJson(project);
    Json data;
    std::size_t offset = sizeParam(params, "offset", 0, 1'000'000);
    std::size_t limit = sizeParam(params, "limit", 100, 1000);
    std::size_t total = 1;
    bool hasMore = false;
    if (object == "summary") {
        data = {
            {"id", project.id}, {"name", project.name},
            {"schema_version", snapshotSchemaVersion(project)},
            {"sample_rate", project.sampleRate}, {"revision", project.revisionId},
            {"tracks", project.tracks.size()}, {"devices", project.devices.size()},
            {"patterns", project.patterns.size()}, {"clips", project.clips.size()},
            {"automation", project.automation.size()}, {"modulations", project.modulations.size()},
            {"assets", project.assets.size()},
        };
    } else if (object == "project") {
        data = projectJson;
    } else if (object == "selection") {
        const auto selectors = params.find("selectors");
        if (selectors == params.end() || !selectors->is_array()) {
            paramsFault("inspect selection requires a selectors array");
        }
        if (selectors->size() > 1000) paramsFault("inspect selection exceeds 1000 selectors");
        total = selectors->size();
        const auto begin = std::min(offset, total);
        const auto end = std::min(total, begin + limit);
        data = Json::array();
        for (std::size_t i = begin; i < end; ++i) {
            if (!selectors->at(i).is_object()) paramsFault("each History selector must be an object");
            history::ChangeSelector selector;
            try {
                selector = history::selectorFromJson(selectors->at(i));
            } catch (...) {
                paramsFault("invalid History selector");
            }
            data.push_back({{"selector", history::selectorToJson(selector)},
                            {"object", selectorObject(projectJson, selector)}});
        }
        hasMore = end < total;
    } else if (object == "note" || object == "notes") {
        Json notes = Json::array();
        for (const auto& pattern : projectJson.at("patterns")) {
            for (const auto& note : pattern.value("notes", Json::array())) {
                if (id.empty() || note.value("id", std::string{}) == id) notes.push_back(note);
            }
        }
        total = notes.size();
        if (!id.empty()) {
            data = notes.empty() ? Json(nullptr) : notes.front();
        } else {
            const auto begin = std::min(offset, notes.size());
            const auto end = std::min(notes.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(notes[i]);
            hasMore = end < total;
        }
    } else if (object == "send" || object == "sends") {
        Json sends = Json::array();
        for (const auto& track : projectJson.at("tracks")) {
            for (const auto& send : track.value("sends", Json::array())) {
                if (id.empty() || send.value("id", std::string{}) == id) sends.push_back(send);
            }
        }
        total = sends.size();
        if (!id.empty()) data = sends.empty() ? Json(nullptr) : sends.front();
        else {
            const auto begin = std::min(offset, sends.size());
            const auto end = std::min(sends.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(sends[i]);
            hasMore = end < total;
        }
    } else {
        const auto arrayKey = objectArrayKey(object);
        if (arrayKey.empty() || !projectJson.contains(arrayKey) || !projectJson.at(arrayKey).is_array()) {
            paramsFault("unknown inspect object '" + object + "'");
        }
        const auto& values = projectJson.at(arrayKey);
        Json matches = Json::array();
        for (const auto& value : values) {
            if (id.empty() || value.value("id", std::string{}) == id) matches.push_back(value);
        }
        total = matches.size();
        if (!id.empty()) {
            data = matches.empty() ? Json(nullptr) : matches.front();
        } else {
            const auto begin = std::min(offset, matches.size());
            const auto end = std::min(matches.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(matches[i]);
            hasMore = end < total;
        }
    }
    if (params.contains("fields")) {
        if (data.is_array()) {
            Json selected = Json::array();
            for (auto item : data) {
                if (object == "selection" && item.is_object() && item.contains("object") &&
                    item.at("object").is_object()) {
                    item["object"] = selectFields(item.at("object"), params.at("fields"));
                    selected.push_back(std::move(item));
                } else {
                    selected.push_back(selectFields(item, params.at("fields")));
                }
            }
            data = std::move(selected);
        } else if (data.is_object()) {
            data = selectFields(data, params.at("fields"));
        }
    }
    return {
        {"branch", branch}, {"revision", revision}, {"object", object}, {"data", std::move(data)},
        {"offset", offset}, {"total", total}, {"has_more", hasMore},
    };
}

[[nodiscard]] Json mergeFailureData(const history::MergeResult& merged) {
    Json data{{"conflicts", Json::array()}, {"errors", Json::array()}};
    for (const auto& conflict : merged.conflicts) {
        data["conflicts"].push_back({
            {"selector", history::selectorToJson(conflict.selector)},
            {"ancestor", conflict.ancestor ? *conflict.ancestor : Json(nullptr)},
            {"current", conflict.current ? *conflict.current : Json(nullptr)},
            {"candidate", conflict.candidate ? *conflict.candidate : Json(nullptr)},
            {"reason", conflict.reason},
        });
    }
    for (const auto& error : merged.errors) {
        data["errors"].push_back({
            {"selector", history::selectorToJson(error.selector)},
            {"code", error.code}, {"message", error.message},
        });
    }
    return data;
}

[[nodiscard]] std::vector<history::ChangeSelection> parseSelections(const Json& params) {
    std::vector<history::ChangeSelection> selections;
    const auto it = params.find("selections");
    if (it == params.end()) return selections;
    if (!it->is_array()) paramsFault("selections must be an array");
    for (const auto& item : *it) {
        if (!item.is_object()) paramsFault("each selection must be an object");
        const auto selectorIt = item.find("selector");
        if (selectorIt == item.end()) paramsFault("selection requires a selector object");
        const auto decision = stringParam(item, "decision");
        history::SelectionDecision parsed;
        if (decision == "takeCandidate") parsed = history::SelectionDecision::takeCandidate;
        else if (decision == "keepCurrent") parsed = history::SelectionDecision::keepCurrent;
        else paramsFault("selection decision must be takeCandidate or keepCurrent");
        selections.push_back({history::selectorFromJson(*selectorIt), parsed});
    }
    return selections;
}
[[nodiscard]] std::optional<double> reverseGestureValue(
    const Project& project, const ParameterAddress& target) {
    if (const auto* stored = findParameter(project, target)) return *stored;
    const auto* device = findDevice(project, target.deviceId);
    if (!device) return std::nullopt;
    if (device->kind == "synth") {
        const auto parentKey = legacy_synth_parent_key(target.key);
        if (!parentKey.empty()) {
            const ParameterAddress parent{target.deviceId, std::string(parentKey)};
            if (const auto* value = findParameter(project, parent)) return *value;
        }
    }
    for (const auto& kind : deviceCatalog()) {
        if (kind.value("kind", std::string{}) != device->kind) continue;
        for (const auto& parameter : kind.value("parameters", Json::array())) {
            if (parameter.value("key", std::string{}) == target.key) {
                return parameter.value("default", 0.0);
            }
        }
    }
    return std::nullopt;
}

template <class ImplType>
[[nodiscard]] Json reverseHistoricalEdit(ImplType& session,
                                         const ClientContext& client,
                                         std::string_view branch,
                                         std::string_view expectedHead,
                                         std::string_view targetRevision,
                                         std::string label) {
    const auto branches = session.repository->branches();
    if (std::none_of(branches.begin(), branches.end(), [&](const BranchInfo& item) {
            return item.name == branch;
        })) {
        domainFault("NOT_FOUND", "reverse target branch does not exist",
                    {{"branch", branch}});
    }
    if (!session.canWrite(client, branch)) {
        domainFault("PERMISSION_DENIED", "client cannot write the reverse target branch",
                    {{"branch", branch}});
    }
    const auto currentHead = session.repository->head(branch).headRevision;
    if (expectedHead != currentHead) {
        domainFault("STALE_REVISION", "branch head changed before reverse commit",
                    {{"branch", branch}, {"expected_head", expectedHead},
                     {"current_head", currentHead}, {"reverse_revision", targetRevision}});
    }

    RevisionInfo target;
    try {
        target = session.repository->revision(targetRevision);
    } catch (const std::exception&) {
        domainFault("NOT_FOUND", "reverse target revision does not exist",
                    {{"branch", branch}, {"reverse_revision", targetRevision}});
    }
    const auto targetId = target.id;
    if (!session.branchContainsRevision(branch, targetId)) {
        domainFault("REVISION_NOT_REACHABLE",
                    "reverse target is not reachable from the selected branch history",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"current_head", currentHead}});
    }
    if (target.historyAction != "edit" || target.parents.empty()) {
        domainFault("NOT_REVERSIBLE", "reverse target is not a reversible edit revision",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"history_action", target.historyAction}});
    }

    auto firstParent = currentHead;
    std::set<std::string, std::less<>> visited;
    while (!firstParent.empty() && visited.insert(firstParent).second) {
        const auto revision = session.repository->revision(firstParent);
        if (revision.id == targetId) break;
        if (revision.historyTarget == targetId &&
            (revision.historyAction == "undo" || revision.historyAction == "redo")) {
            if (revision.historyAction == "undo") {
                domainFault("ALREADY_REVERSED",
                            "reverse target was already reversed on this branch",
                            {{"branch", branch}, {"reverse_revision", targetId},
                             {"current_head", currentHead}});
            }
            break;
        }
        firstParent = revision.parents.empty() ? std::string{} : revision.parents.front();
    }

    const auto before = session.repository->loadRevision(target.parents.front());
    const auto after = session.repository->loadRevision(targetId);
    auto current = session.repository->loadRevision(currentHead);
    auto reversed = history::reverse(current, before, after);
    if (!reversed.ok()) {
        auto data = mergeFailureData(reversed);
        data["branch"] = branch;
        data["expected_head"] = expectedHead;
        data["reverse_revision"] = targetId;
        data["current_head"] = currentHead;
        domainFault("UNDO_CONFLICT", "reverse commit conflicts with later changes",
                    std::move(data));
    }
    const auto netChanges = history::diff(current, reversed.project);
    if (netChanges.empty()) {
        domainFault("ALREADY_REVERSED", "reverse target has no remaining changes to revert",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"current_head", currentHead}});
    }

    const auto changedTargets = session.semanticallyChangedTargets(current, reversed.project);
    Json gestureTargets = Json::array();
    for (const auto& [token, gesture] : session.gestures) {
        (void)token;
        if (gesture.branch != branch) continue;
        const auto previousValue = reverseGestureValue(current, gesture.target);
        const auto candidateValue = reverseGestureValue(reversed.project, gesture.target);
        if (changedTargets.contains(gesture.target) || !previousValue ||
            *previousValue != gesture.startValue || !candidateValue ||
            *candidateValue != gesture.startValue) {
            gestureTargets.push_back({{"target", gesture.formattedTarget},
                                      {"generation", gesture.generation}});
        }
    }
    if (!gestureTargets.empty()) {
        domainFault("HUMAN_OVERRIDE", "reverse commit conflicts with an active human gesture",
                    {{"branch", branch}, {"current_head", currentHead},
                     {"reverse_revision", targetId},
                     {"targets", std::move(gestureTargets)}});
    }

    if (label.empty()) label = "Reverse " + target.label;
    const auto changes = changeArray(netChanges);
    const auto affectedTracks = serializeAffected(current, reversed.project, netChanges);
    auto commit = session.commitCandidate(client, branch, expectedHead,
        std::move(reversed.project), current, std::move(label), {}, false, false, {},
        "undo", targetId, VerifiedMutationCapability::verifiedHistory);
    if (!commit.ok) {
        Json data{{"branch", branch}, {"reverse_revision", targetId}};
        if (!commit.revisionId.empty()) data["current_head"] = commit.revisionId;
        if (!commit.target.empty()) data["target"] = commit.target;
        if (!commit.gestureToken.empty()) data["gesture_token"] = commit.gestureToken;
        if (commit.generation != 0) data["generation"] = commit.generation;
        domainFault(commit.code.empty() ? "INVALID_EDIT" : commit.code,
                    commit.message, std::move(data));
    }

    auto& undo = session.undoStacks[std::string(branch)];
    auto& redo = session.redoStacks[std::string(branch)];
    const auto undoTarget = std::find(undo.begin(), undo.end(), targetId);
    if (undoTarget != undo.end()) {
        undo.erase(undoTarget);
        if (std::find(redo.begin(), redo.end(), targetId) == redo.end()) {
            redo.emplace_back(targetId);
        }
    }
    return {{"branch", branch}, {"revision", commit.revisionId},
            {"reversed_revision", targetId}, {"reversed_author", target.author},
            {"reversed_label", target.label}, {"changes", changes},
            {"affected_tracks", affectedTracks}};
}

[[nodiscard]] std::string rewindTargetBranch(const Json& params) {
    const auto targetBranch = stringParam(params, "target_branch", false, {});
    const auto branchAlias = stringParam(params, "branch", false, {});
    if (!targetBranch.empty() && !branchAlias.empty() && targetBranch != branchAlias) {
        paramsFault("target_branch and branch must identify the same branch");
    }
    const auto branch = targetBranch.empty() ? branchAlias : targetBranch;
    if (branch.empty()) paramsFault("reverse rewind requires target_branch");
    return branch;
}


[[nodiscard]] std::string tapStateName(LiveTapCaptureState state) {
    switch (state) {
    case LiveTapCaptureState::preparing: return "preparing";
    case LiveTapCaptureState::capturing: return "capturing";
    case LiveTapCaptureState::complete: return "complete";
    case LiveTapCaptureState::cancelled: return "cancelled";
    case LiveTapCaptureState::failed: return "failed";
    }
    return "failed";
}

[[nodiscard]] std::string tapEndReasonName(LiveTapCaptureEndReason reason) {
    switch (reason) {
    case LiveTapCaptureEndReason::none: return "none";
    case LiveTapCaptureEndReason::durationReached: return "duration_reached";
    case LiveTapCaptureEndReason::sampleLimit: return "sample_limit";
    case LiveTapCaptureEndReason::cancelled: return "cancelled";
    case LiveTapCaptureEndReason::projectChanged: return "project_changed";
    case LiveTapCaptureEndReason::revisionChanged: return "revision_changed";
    case LiveTapCaptureEndReason::unsupportedSource: return "unsupported_source";
    case LiveTapCaptureEndReason::compileFailed: return "compile_failed";
    case LiveTapCaptureEndReason::sourceUnavailable: return "source_unavailable";
    }
    return "failed";
}

[[nodiscard]] std::string tapKindName(ProbeValueKind kind) {
    return kind == ProbeValueKind::stereo ? "stereo" : "scalar";
}

[[nodiscard]] Json tapPageJson(std::string_view tapId, std::uint64_t offset,
                               const LiveTapCapturePage& page) {
    const auto& status = page.status;
    Json samples = Json::array();
    for (const auto& sample : page.samples) {
        samples.push_back({
            {"timeline_frame", sample.timelineFrame},
            {"monotonic_frame", sample.monotonicFrame},
            {"stereo", {{"left", sample.stereo.l}, {"right", sample.stereo.r}}},
            {"value", sample.value}, {"channel", sample.channel},
            {"pitch", sample.pitch}, {"active", sample.active},
        });
    }
    Json overrides = Json::array();
    constexpr std::size_t maxOverrides = 256;
    const auto overrideCount = std::min(status.activeOverrides.size(), maxOverrides);
    for (std::size_t i = 0; i < overrideCount; ++i) {
        const auto& item = status.activeOverrides[i];
        overrides.push_back({
            {"branch", item.target.branch},
            {"device_id", item.target.address.deviceId},
            {"key", item.target.address.key},
            {"generation", item.generation}, {"value", item.value},
        });
    }
    const bool overridesTruncated = status.activeOverrides.size() > maxOverrides;
    const bool done = status.state == LiveTapCaptureState::complete ||
                      status.state == LiveTapCaptureState::cancelled ||
                      status.state == LiveTapCaptureState::failed;
    return {
        {"tap_id", tapId}, {"state", tapStateName(status.state)}, {"done", done},
        {"offset", offset}, {"next_offset", page.nextOffset},
        {"project_id", status.projectId}, {"branch", status.branch},
        {"revision", status.revision}, {"source_id", status.sourceId},
        {"kind", tapKindName(status.kind)}, {"sample_rate", status.sampleRate},
        {"first_timeline_frame", status.firstTimelineFrame},
        {"first_monotonic_frame", status.firstMonotonicFrame},
        {"last_timeline_frame", status.lastTimelineFrame},
        {"last_monotonic_frame", status.lastMonotonicFrame},
        {"loop_pass_start", status.loopPassStart}, {"loop_pass_end", status.loopPassEnd},
        {"requested_frames", status.requestedFrames},
        {"captured_frames", status.capturedFrames}, {"lost_frames", status.lostFrames},
        {"dropped_frames", status.droppedFrames}, {"truncated", status.truncated},
        {"delay_compensation_frames", status.delayCompensationFrames},
        {"end_reason", tapEndReasonName(status.endReason)},
        {"active_overrides", std::move(overrides)}, {"samples", std::move(samples)},
        {"active_overrides_truncated", overridesTruncated},
    };
}

[[nodiscard]] Json tapContextJson(const LiveTapContext& context) {
    const auto transportName = [&] {
        switch (context.transport.state) {
        case LiveTransportSnapshot::State::stopped: return "stopped";
        case LiveTransportSnapshot::State::playing: return "playing";
        case LiveTransportSnapshot::State::paused: return "paused";
        }
        return "stopped";
    }();
    Json loop = nullptr;
    if (context.transport.loop) {
        loop = {{"start_frame", context.transport.loop->startFrame},
                {"end_frame", context.transport.loop->endFrame}};
    }
    Json overrides = Json::array();
    constexpr std::size_t maxOverrides = 256;
    const auto overrideCount = std::min(context.activeOverrides.size(), maxOverrides);
    for (std::size_t i = 0; i < overrideCount; ++i) {
        const auto& item = context.activeOverrides[i];
        overrides.push_back({
            {"branch", item.target.branch},
            {"device_id", item.target.address.deviceId},
            {"key", item.target.address.key},
            {"generation", item.generation}, {"value", item.value},
        });
    }
    const bool overridesTruncated = context.activeOverrides.size() > maxOverrides;
    return {
        {"project_id", context.graph.activeProjectId},
        {"branch", context.graph.activeBranch},
        {"revision", context.graph.activeRevision},
        {"delay_compensation_frames", context.graph.delayCompensationFrames},
        {"rendering_original_sources", context.graph.renderingOriginalSources},
        {"transport", {{"state", transportName},
                       {"timeline_frame", context.transport.timelineFrame},
                       {"monotonic_frame", context.transport.monotonicFrame},
                       {"loop", std::move(loop)}, {"loop_pass", context.transport.loopPass}}},
        {"active_overrides", std::move(overrides)},
        {"active_overrides_truncated", overridesTruncated},
    };
}

[[nodiscard]] Json inspectLiveTapDescriptors(const LiveTapContext& context,
                                             const std::vector<LiveProbeDescriptor>& descriptors,
                                             const Json& params,
                                             std::string_view branch,
                                             std::string_view revision) {
    const auto id = stringParam(params, "id", false, {});
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    Json matches = Json::array();
    for (const auto& descriptor : descriptors) {
        if (!id.empty() && descriptor.sourceId != id) continue;
        matches.push_back({{"source_id", descriptor.sourceId},
                           {"kind", tapKindName(descriptor.kind)}});
    }
    const auto total = matches.size();
    Json data;
    bool hasMore = false;
    if (!id.empty()) {
        data = matches.empty() ? Json(nullptr) : matches.front();
    } else {
        const auto begin = std::min(offset, total);
        const auto end = std::min(total, begin + limit);
        data = Json::array();
        for (std::size_t i = begin; i < end; ++i) data.push_back(std::move(matches[i]));
        hasMore = end < total;
    }
    return {{"branch", branch}, {"revision", revision}, {"object", "tap"},
            {"data", std::move(data)}, {"offset", offset}, {"total", total},
            {"has_more", hasMore}, {"live", tapContextJson(context)}};
}

[[nodiscard]] Json findLiveTapDescriptors(const LiveTapContext& context,
                                           const std::vector<LiveProbeDescriptor>& descriptors,
                                           const Json& params,
                                           std::string_view branch,
                                           std::string_view revision) {
    const auto query = stringParam(params, "query", false, {});
    if (query.size() > 256) paramsFault("query exceeds 256 characters");
    const auto lowered = lowerAscii(query);
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    Json matches = Json::array();
    for (const auto& descriptor : descriptors) {
        const auto kind = tapKindName(descriptor.kind);
        if (!lowered.empty() &&
            lowerAscii(descriptor.sourceId + " " + kind).find(lowered) == std::string::npos) continue;
        matches.push_back({{"source_id", descriptor.sourceId}, {"kind", kind}});
    }
    const auto total = matches.size();
    const auto begin = std::min(offset, total);
    const auto end = std::min(total, begin + limit);
    Json page = Json::array();
    for (std::size_t i = begin; i < end; ++i) page.push_back(std::move(matches[i]));
    return {{"branch", branch}, {"revision", revision}, {"entity", "tap"},
            {"offset", offset}, {"total", total}, {"has_more", end < total},
            {"matches", std::move(page)}, {"live", tapContextJson(context)}};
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
} // namespace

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
                if (stagedResponse && cached.response.is_object() &&
                    cached.response.contains("result") &&
                    cached.response.at("result").is_object()) {
                    const auto transactionId =
                        cached.response.at("result").value("transaction_id", std::string{});
                    const auto transaction = transactions.find(transactionId);
                    if (transaction != transactions.end() &&
                        transaction->second.clientId == client.clientId) {
                        transaction->second.lastActivity = now;
                    }
                }
                auto replay = existing->second.response;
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
    const auto requestedBranch = [&](std::string_view key) {
        const auto name = stringParam(params, key, false, {});
        if (name.empty() && !client.trustedUser) {
            paramsFault("parameter '" + std::string(key) + "' is required for an untrusted client");
        }
        return resolveBranch(name, client);
    };

    struct SnapshotChoice {
        Project project;
        std::string branch;
        std::string revision;
        std::string baseRevision;
        std::string transactionId;
        bool preview{false};
    };
    const auto chooseSnapshot = [&](const Json& selection) {
        SnapshotChoice chosen;
        if (selection.contains("transaction_id")) {
            if (selection.contains("revision")) paramsFault("preview cannot also specify a committed revision");
            chosen.branch = stringParam(selection, "branch");
            chosen.transactionId = stringParam(selection, "transaction_id");
            chosen.baseRevision = stringParam(selection, "base_revision");
            if (!canRead(client, chosen.branch)) {
                domainFault("PERMISSION_DENIED", "client cannot read the preview branch");
            }
            const auto transactionIt = transactions.find(chosen.transactionId);
            if (transactionIt == transactions.end()) domainFault("NOT_FOUND", "staged transaction does not exist");
            const auto& staged = transactionIt->second;
            if (staged.clientId != client.clientId && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
            }
            if (staged.branch != chosen.branch || staged.baseRevision != chosen.baseRevision) {
                paramsFault("preview branch/base_revision does not match the staged transaction");
            }
            if (repository->head(chosen.branch).headRevision != staged.baseRevision) {
                const auto currentHead = repository->head(chosen.branch).headRevision;
                const auto baseRevision = staged.baseRevision;
                retireTransactionReplay(chosen.transactionId);
                transactions.erase(transactionIt);
                domainFault("STALE_REVISION", "staged preview target head changed",
                            {{"branch", chosen.branch}, {"base_revision", baseRevision},
                             {"current_head", currentHead}});
            }
            for (const auto& source : staged.sourcePins) {
                const auto currentHead = repository->head(source.branch).headRevision;
                if (currentHead != source.revision) {
                    const auto sourceBranch = source.branch;
                    const auto sourceRevision = source.revision;
                    retireTransactionReplay(chosen.transactionId);
                    transactions.erase(transactionIt);
                    domainFault("STALE_REVISION", "staged merge source head changed",
                                {{"branch", sourceBranch}, {"source_revision", sourceRevision},
                                 {"current_head", currentHead}});
                }
            }
            if (staged.clientId == client.clientId || client.trustedUser) {
                transactionIt->second.lastActivity = now;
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
        chosen.branch = resolveBranch(branchName, client);
        chosen.revision = stringParam(selection, "revision", false, {});
        if (!canRead(client, chosen.branch) ||
            (!chosen.revision.empty() &&
             !canReadRevisionFromBranch(client, chosen.branch, chosen.revision))) {
            domainFault("PERMISSION_DENIED", "client cannot read the requested branch or revision");
        }
        chosen.project = loadAuthorized(client, chosen.branch, chosen.revision);
        if (chosen.revision.empty()) chosen.revision = chosen.project.revisionId;
        return chosen;
    };
    const auto requireLiveTapContext = [&](const SnapshotChoice& chosen) {
        if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
        if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
            domainFault("PERMISSION_DENIED", "Live descriptors require sharedMonitor and an audio media grant");
        }
        if (chosen.preview) paramsFault("Live tap descriptors require a committed active graph");
        if (repository->head(chosen.branch).headRevision != chosen.revision) {
            domainFault("STALE_REVISION", "Live tap descriptors require the current branch head");
        }
        const auto context = options.liveInspector->active_live_tap_context();
        if (context.graph.compiling || context.graph.activeProjectId != chosen.project.id ||
            context.graph.activeBranch != chosen.branch ||
            context.graph.activeRevision != chosen.revision) {
            domainFault("STALE_REVISION", "Live tap descriptors do not match the requested actual graph");
        }
        return context;
    };

    Json response;
    try {
        if (client.liveEditScope &&
            (method == "branch" || method == "merge" || method == "rewind" ||
             method == "undo" || method == "redo" || method == "execute")) {
            domainFault("PERMISSION_DENIED",
                        "this operation is unsupported while an explicit live-edit scope is active");
        }
        if (method == "branch") {
            if (!permitted(client, Permission::createBranch)) {
                domainFault("PERMISSION_DENIED", "client cannot create a candidate branch");
            }
            const auto name = stringParam(params, "name");
            const bool isPrivate = boolParam(params, "private", true);
            if (!isPrivate && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "untrusted clients may create only private branches");
            }
            std::string fromRevision = stringParam(params, "from_revision", false, {});
            const auto sourceBranchParam = stringParam(params, "source_branch", false, {});
            if (fromRevision.empty()) {
                if (!sourceBranchParam.empty()) {
                    if (!canRead(client, sourceBranchParam)) {
                        domainFault("PERMISSION_DENIED", "client cannot read the source branch");
                    }
                    fromRevision = repository->head(sourceBranchParam).headRevision;
                } else if (client.trustedUser) {
                    fromRevision = repository->head(activeBranch).headRevision;
                } else {
                    paramsFault("from_revision or source_branch is required for an untrusted client");
                }
            }
            const bool baseVisible = sourceBranchParam.empty()
                ? canReadRevision(client, fromRevision)
                : canReadRevisionFromBranch(client, sourceBranchParam, fromRevision);
            if (!baseVisible) {
                domainFault("PERMISSION_DENIED", "client cannot read the requested branch base");
            }
            if (!client.trustedUser) {
                bool readableHead = false;
                if (!sourceBranchParam.empty()) {
                    readableHead = repository->head(sourceBranchParam).headRevision == fromRevision;
                } else {
                    for (const auto& branch : repository->branches()) {
                        if (canRead(client, branch.name) && branch.headRevision == fromRevision) {
                            readableHead = true;
                            break;
                        }
                    }
                }
                if (!readableHead && !permitted(client, Permission::rewind)) {
                    domainFault("PERMISSION_DENIED", "rewind permission is required for a historical branch base");
                }
            }
            const auto created = repository->createBranch(name, fromRevision, author(client));
            branchOwners[name] = isPrivate ? client.clientId : std::string{};
            queueEvent({SessionEventKind::branchChanged, client.clientId, name,
                        created.headRevision, {}, {}, 0, {}, {}});
            response = successResponse(id, {
                {"branch", created.name}, {"from_revision", fromRevision},
                {"head_revision", created.headRevision}, {"private", isPrivate},
            });
        } else if (method == "edit") {
            const auto branch = requestedBranch("branch");
            if (!canWrite(client, branch)) domainFault("PERMISSION_DENIED", "client cannot edit this branch");
            const auto baseRevision = stringParam(params, "base_revision");
            const auto head = repository->head(branch);
            if (head.headRevision != baseRevision) {
                domainFault("STALE_REVISION", "edit base does not match the current branch head",
                            {{"branch", branch}, {"current_head", head.headRevision},
                             {"base_revision", baseRevision}});
            }
            if (!params.contains("ops") || !params.at("ops").is_array()) paramsFault("ops must be a JSON array");
            const auto before = repository->loadRevision(baseRevision);
            if (client.liveEditScope) {
                const auto scopeError = validateLiveEditOperations(
                    *client.liveEditScope, before, params.at("ops"));
                if (!scopeError.empty()) {
                    domainFault("PERMISSION_DENIED", scopeError);
                }
            }
            const auto applied = applyOperations(before, params.at("ops"));
            if (!applied.ok()) {
                Json issues = Json::array();
                std::string domainCode = "INVALID_EDIT";
                for (const auto& issue : applied.issues) {
                    issues.push_back({
                        {"path", issue.path}, {"code", issue.code}, {"message", issue.message},
                        {"op_index", issue.opIndex ? Json(*issue.opIndex) : Json(nullptr)},
                    });
                    if (issue.code == "capability_missing") domainCode = "CAPABILITY_MISSING";
                }
                domainFault(domainCode, "operation batch was rejected without changing the project",
                            {{"issues", std::move(issues)}});
            }
            auto candidate = *applied.candidate;
            if (client.liveEditScope) {
                const auto validation = validateLiveEditCandidate(
                    *client.liveEditScope, branch, before, candidate);
                if (!validation.allowed) {
                    domainFault("PERMISSION_DENIED",
                                validation.reason.empty()
                                    ? "candidate is outside the granted live-edit scope"
                                    : validation.reason);
                }
            }
            if (const auto conflict = timelineLeaseConflict(branch, before, candidate)) {
                domainFault("HUMAN_OVERRIDE", *conflict,
                            {{"branch", branch}, {"base_revision", baseRevision}});
            }
            if (!(client.trustedUser && client.externalRecoveryAllowed)) {
                const ExternalDependencyIds affected =
                    inspectDestructiveExternalDependencyChanges(before, candidate);
                if (!affected.deviceIds.empty()) {
                    Json details = externalDependencyIdsJson(affected);
                    details["branch"] = branch;
                    details["base_revision"] = baseRevision;
                    domainFault("UNRESOLVED_DEPENDENCY",
                        "destructive removal of an unresolved external device or its track requires an explicit trusted host recovery grant",
                        std::move(details));
                }
            }
            if (const auto frozen = frozenSourceMutationConflict(before, candidate)) {
                domainFault("FROZEN_SOURCE_LOCKED",
                            "track " + *frozen +
                                " has a pre-fader freeze; explicitly unfreeze it before changing its source closure",
                            {{"branch", branch}, {"base_revision", baseRevision}, {"track_id", *frozen}});
            }
            if (const auto compileError = compile(candidate)) {
                const ExternalDependencyDiagnostic dependency =
                    inspectExternalDependencyDiagnostic(candidate, *compileError);
                const bool unresolved = dependency.unresolved ||
                    compileError->find("asset loading failed") != std::string::npos ||
                    compileError->starts_with("unsupported_device_algorithm_version:");
                Json details{{"base_revision", baseRevision}};
                if (dependency.unresolved) {
                    details.update(externalDependencyIdsJson(dependency.affected));
                }
                domainFault(unresolved ? "UNRESOLVED_DEPENDENCY" : "INVALID_EDIT",
                            "candidate failed engine compilation: " + *compileError,
                            std::move(details));
            }
            const auto changes = history::diff(before, candidate);
            std::set<ParameterAddress> explicitControlTargets;
            const auto semanticTargets = computeSemanticallyChangedTargets(
                before, candidate, changes, &explicitControlTargets);
            std::set<ParameterAddress> generationTargets = semanticTargets;
            for (const auto& operation : params.at("ops")) {
                if (!operation.is_object() ||
                    operation.value("op", std::string{}) != "parameter.set" ||
                    !operation.contains("target") || !operation.at("target").is_string()) continue;
                ParameterAddress target;
                try { target = parseParameterAddress(operation.at("target").get<std::string>()); }
                catch (const std::exception& error) { paramsFault(error.what()); }
                generationTargets.insert(target);
                for (const auto& [gestureId, gesture] : gestures) {
                    (void)gestureId;
                    if (gesture.branch == branch && gesture.target == target) {
                        domainFault("HUMAN_OVERRIDE", "target is currently controlled by a human gesture",
                                    {{"target", formatParameterAddress(target)},
                                     {"generation", gesture.generation}});
                    }
                }
            }
            const bool hasNonParameterOperation = std::any_of(
                params.at("ops").begin(), params.at("ops").end(),
                [](const Json& operation) {
                    return !operation.is_object() ||
                           operation.value("op", std::string{}) != "parameter.set";
                });
            if (!client.trustedUser) {
                const auto& stageTargets = hasNonParameterOperation
                    ? semanticTargets
                    : explicitControlTargets;
                for (const auto& [gestureId, gesture] : gestures) {
                    (void)gestureId;
                    if (gesture.branch == branch && stageTargets.contains(gesture.target)) {
                        domainFault("HUMAN_OVERRIDE", "target is currently controlled by a human gesture",
                                    {{"target", gesture.formattedTarget},
                                     {"generation", gesture.generation}});
                    }
                }
            }
            std::vector<std::pair<std::string, std::uint64_t>> capturedGenerations;
            std::set<std::string, std::less<>> capturedTargets;
            for (const auto& target : generationTargets) {
                auto captured = generationFor(branch, target);
                if (capturedTargets.insert(captured.first).second) {
                    capturedGenerations.push_back(std::move(captured));
                }
            }
            const auto clientTransactionCount = static_cast<std::size_t>(std::count_if(
                transactions.begin(), transactions.end(), [&](const auto& item) {
                    return item.second.clientId == client.clientId;
                }));
            if (clientTransactionCount >= transactionLimitPerClient()) {
                domainFault("TRANSACTION_CAPACITY",
                            "client reached the bounded staged-transaction limit");
            }
            if (transactions.size() >= transactionLimitGlobal()) {
                domainFault("TRANSACTION_CAPACITY",
                            "session reached the bounded staged-transaction limit");
            }
            const auto label = stringParam(params, "label", false, "Agent edit");
            const auto idValue = newId("tx");
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(before, candidate, changes);
            StagedTransaction staged;
            staged.id = idValue;
            staged.clientId = client.clientId;
            staged.branch = branch;
            staged.baseRevision = baseRevision;
            staged.label = label;
            staged.before = before;
            staged.candidate = std::move(candidate);
            staged.generations = std::move(capturedGenerations);
            staged.changes = changedJson;
            staged.lastActivity = now;
            transactions.emplace(idValue, std::move(staged));
            response = successResponse(id, {
                {"transaction_id", idValue}, {"branch", branch}, {"base_revision", baseRevision},
                {"changes", changedJson}, {"affected_tracks", tracks}, {"warnings", Json::array()},
            });
        } else if (method == "commit") {
            const auto branch = requestedBranch("branch");
            if (!canWrite(client, branch)) domainFault("PERMISSION_DENIED", "client cannot commit to this branch");
            const auto transactionId = stringParam(params, "transaction_id");
            const auto expectedHead = stringParam(params, "expected_head");
            const auto transactionIt = transactions.find(transactionId);
            if (transactionIt == transactions.end()) domainFault("NOT_FOUND", "staged transaction does not exist");
            const auto& staged = transactionIt->second;
            if (staged.clientId != client.clientId && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
            }
            if (staged.branch != branch) paramsFault("transaction branch does not match request branch");
            if (transactionIt->second.clientId == client.clientId || client.trustedUser) {
                transactionIt->second.lastActivity = now;
            }
            const auto head = repository->head(branch);
            if (expectedHead != head.headRevision || staged.baseRevision != expectedHead) {
                const auto baseRevision = staged.baseRevision;
                retireTransactionReplay(transactionId);
                transactions.erase(transactionIt);
                cacheMutationResponse = true;
                domainFault("STALE_REVISION", "branch head changed since the edit was staged",
                            {{"branch", branch}, {"current_head", head.headRevision},
                             {"expected_head", expectedHead}, {"base_revision", baseRevision}});
            }
            for (const auto& source : staged.sourcePins) {
                const auto sourceHead = repository->head(source.branch).headRevision;
                if (sourceHead != source.revision) {
                    const auto staleBranch = source.branch;
                    const auto staleRevision = source.revision;
                    retireTransactionReplay(transactionId);
                    transactions.erase(transactionIt);
                    cacheMutationResponse = true;
                    domainFault("STALE_REVISION", "source branch head changed since merge preview",
                                {{"branch", staleBranch}, {"expected_revision", staleRevision},
                                 {"current_head", sourceHead}});
                }
            }
            std::string conflictTarget;
            if (!generationsMatch(staged, &conflictTarget)) {
                std::uint64_t generation = 0;
                const auto found = generations.find({branch, conflictTarget});
                if (found != generations.end()) generation = found->second;
                retireTransactionReplay(transactionId);
                transactions.erase(transactionIt);
                cacheMutationResponse = true;
                domainFault("HUMAN_OVERRIDE", "a human gesture superseded this staged parameter edit",
                            {{"targets", Json::array({{{"target", conflictTarget}, {"generation", generation}}})}});
            }
            auto candidate = staged.candidate;
            auto before = staged.before;
            const auto changes = history::diff(before, candidate);
            if (staged.mergePreview) {
                const auto touchedTargets = computeSemanticallyChangedTargets(before, candidate, changes);
                for (const auto& [token, gesture] : gestures) {
                    (void)token;
                    if (gesture.branch != branch || !touchedTargets.contains(gesture.target)) continue;
                    const auto target = gesture.formattedTarget;
                    const auto generation = gesture.generation;
                    retireTransactionReplay(transactionId);
                    transactions.erase(transactionIt);
                    cacheMutationResponse = true;
                    domainFault("HUMAN_OVERRIDE", "merge preview conflicts with an active human gesture",
                                {{"targets", Json::array({{{"target", target}, {"generation", generation}}})}});
                }
            }
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(before, candidate, changes);
            const ExternalDependencyIds removedDependencyIds =
                inspectDestructiveExternalDependencyChanges(before, candidate);
            const ExternalDependencyInspection candidateDependencies =
                inspectExternalDependencies(candidate);
            auto result = commitCandidate(client, branch, expectedHead, std::move(candidate),
                                          before, staged.label, staged.additionalParents,
                                          true, staged.mergePreview);
            if (!result.ok) {
                Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
                if (result.code == "UNRESOLVED_DEPENDENCY") {
                    if (!result.deviceId.empty() || !result.trackId.empty()) {
                        data.update(externalDependencyIdsJson(removedDependencyIds));
                    } else {
                        const ExternalDependencyDiagnostic dependency =
                            inspectExternalDependencyDiagnostic(candidateDependencies, result.message);
                        if (dependency.unresolved)
                            data.update(externalDependencyIdsJson(dependency.affected));
                    }
                }
                if (!result.target.empty()) {
                    data["targets"] = Json::array({{{"target", result.target}, {"generation", result.generation}}});
                }
                if (result.code == "HUMAN_OVERRIDE") {
                    retireTransactionReplay(transactionId);
                    transactions.erase(transactionIt);
                    cacheMutationResponse = true;
                }
                domainFault(result.code.empty() ? "INVALID_EDIT" : result.code,
                            result.message, std::move(data));
            }
            const bool mergePreview = staged.mergePreview;
            const auto mergeBase = staged.baseRevision;
            Json sourcePins = Json::array();
            for (const auto& source : staged.sourcePins) {
                sourcePins.push_back({{"source_branch", source.branch},
                                      {"source_revision", source.revision}});
            }
            transactions.erase(transactionIt);
            Json commitData{{"transaction_id", transactionId}, {"branch", branch},
                            {"revision", result.revisionId}, {"changes", changedJson},
                            {"affected_tracks", tracks}, {"warnings", Json::array()}};
            if (result.liveEditChange) {
                commitData["live_edit_change"] = liveEditChangeJson(*result.liveEditChange);
            }
            if (mergePreview) {
                commitData["merge"] = true;
                commitData["base_revision"] = mergeBase;
                commitData["sources"] = std::move(sourcePins);
            }
            response = successResponse(id, std::move(commitData));
        } else if (method == "merge" && params.contains("sources")) {
            if (!client.trustedUser) domainFault("PERMISSION_DENIED", "staged multi-source merge is trusted-Studio only");
            if (!boolParam(params, "preview", false)) paramsFault("multi-source merge requires preview:true");
            const auto targetBranch = stringParam(params, "target_branch");
            const auto expectedHead = stringParam(params, "expected_head");
            const auto sourceItems = params.find("sources");
            if (sourceItems == params.end() || !sourceItems->is_array() ||
                sourceItems->empty() || sourceItems->size() > 2) {
                paramsFault("sources must contain one or two contributions");
            }
            const auto targetHead = repository->head(targetBranch).headRevision;
            if (expectedHead != targetHead) {
                domainFault("STALE_REVISION", "target branch head changed before merge preview",
                            {{"branch", targetBranch}, {"current_head", targetHead},
                             {"expected_head", expectedHead}});
            }
            auto current = repository->loadRevision(targetHead);
            std::vector<history::MergeContribution> contributions;
            std::vector<SourcePin> sourcePins;
            std::vector<std::string> additionalParents;
            Json sourceMetadata = Json::array();
            std::set<std::string, std::less<>> seenBranches;
            std::size_t selectorCount = 0;
            for (const auto& source : *sourceItems) {
                if (!source.is_object()) paramsFault("each merge source must be an object");
                const auto sourceBranch = stringParam(source, "source_branch");
                const auto sourceRevision = stringParam(source, "source_revision");
                if (sourceBranch == targetBranch || !seenBranches.insert(sourceBranch).second) {
                    paramsFault("merge sources must be distinct from the target and each other");
                }
                if (!canRead(client, sourceBranch) || !canRead(client, targetBranch) ||
                    !canReadRevisionFromBranch(client, sourceBranch, sourceRevision)) {
                    domainFault("PERMISSION_DENIED", "client cannot read one of the selected merge sources");
                }
                const auto sourceHead = repository->head(sourceBranch).headRevision;
                if (sourceHead != sourceRevision) {
                    domainFault("STALE_REVISION", "source revision must pin the selected branch head",
                                {{"branch", sourceBranch}, {"expected_revision", sourceRevision},
                                 {"current_head", sourceHead}});
                }
                auto baseRevision = stringParam(source, "base_revision", false, {});
                if (baseRevision.empty()) {
                    const auto ancestor = commonAncestor(*repository, targetHead, sourceRevision);
                    if (!ancestor) domainFault("CONFLICT", "merge sources have no common ancestor");
                    baseRevision = *ancestor;
                } else if (!revisionAncestor(*repository, targetHead, baseRevision) ||
                           !revisionAncestor(*repository, sourceRevision, baseRevision)) {
                    paramsFault("base_revision must be an ancestor of both selected revisions");
                }
                if (!canReadRevisionFromBranch(client, targetBranch, baseRevision) ||
                    !canReadRevisionFromBranch(client, sourceBranch, baseRevision)) {
                    domainFault("PERMISSION_DENIED", "client cannot read a selected merge base");
                }
                const auto selections = parseSelections(source);
                if (selections.empty()) paramsFault("each source requires explicit non-empty selections");
                selectorCount += selections.size();
                if (selectorCount > 512) paramsFault("merge proposal exceeds 512 explicit selectors");
                auto base = repository->loadRevision(baseRevision);
                auto candidate = repository->loadRevision(sourceRevision);
                contributions.push_back({std::move(base), std::move(candidate), selections});
                sourcePins.push_back({sourceBranch, sourceRevision});
                additionalParents.push_back(sourceRevision);
                Json selectionsJson = Json::array();
                for (const auto& selection : selections) {
                    selectionsJson.push_back({{"selector", history::selectorToJson(selection.selector)},
                                              {"decision", selection.decision == history::SelectionDecision::takeCandidate
                                                  ? "takeCandidate" : "keepCurrent"}});
                }
                sourceMetadata.push_back({{"source_branch", sourceBranch},
                                          {"source_revision", sourceRevision},
                                          {"base_revision", baseRevision},
                                          {"selections", std::move(selectionsJson)}});
            }
            auto merged = history::mergeContributions(current, contributions);
            if (!merged.ok()) {
                domainFault("CONFLICT", "multi-source merge has conflicts or invalid dependencies",
                            mergeFailureData(merged));
            }
            const auto changes = history::diff(current, merged.project);
            if (changes.empty()) domainFault("NO_CHANGES", "multi-source merge preview has no selected changes");
            if (changes.size() > 4096) paramsFault("merge preview exceeds the bounded change limit");
            std::vector<std::pair<std::string, std::uint64_t>> capturedGenerations;
            std::set<std::string, std::less<>> capturedTargets;
            for (const auto& target : computeSemanticallyChangedTargets(current, merged.project, changes)) {
                auto captured = generationFor(targetBranch, target);
                if (capturedTargets.insert(captured.first).second) {
                    capturedGenerations.push_back(std::move(captured));
                }
            }
            if (capturedGenerations.size() > 1024) {
                paramsFault("merge preview exceeds the bounded gesture dependency limit");
            }
            const auto clientTransactionCount = static_cast<std::size_t>(std::count_if(
                transactions.begin(), transactions.end(), [&](const auto& item) {
                    return item.second.clientId == client.clientId;
                }));
            if (clientTransactionCount >= transactionLimitPerClient()) {
                domainFault("TRANSACTION_CAPACITY",
                            "client reached the bounded staged-transaction limit");
            }
            if (transactions.size() >= transactionLimitGlobal()) {
                domainFault("TRANSACTION_CAPACITY",
                            "session reached the bounded staged-transaction limit");
            }
            std::set<std::string, std::less<>> dependencyDevices;
            const auto transactionId = newId("tx");
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(current, merged.project, changes);
            StagedTransaction staged;
            staged.id = transactionId;
            staged.clientId = client.clientId;
            staged.branch = targetBranch;
            staged.baseRevision = targetHead;
            staged.label = "Collaboration multi-source merge";
            staged.before = current;
            staged.candidate = std::move(merged.project);
            staged.generations = std::move(capturedGenerations);
            staged.additionalParents = std::move(additionalParents);
            staged.sourcePins = std::move(sourcePins);
            staged.dependencyDevices.assign(dependencyDevices.begin(), dependencyDevices.end());
            staged.mergePreview = true;
            staged.changes = changedJson;
            staged.lastActivity = now;
            transactions.emplace(transactionId, std::move(staged));
            response = successResponse(id, {
                {"transaction_id", transactionId}, {"branch", targetBranch},
                {"base_revision", targetHead}, {"preview", true}, {"merge", true},
                {"sources", std::move(sourceMetadata)}, {"changes", changedJson},
                {"affected_tracks", tracks}, {"warnings", Json::array()},
            });
        } else if (method == "discard") {
            const auto branch = stringParam(params, "branch");
            const auto transactionId = stringParam(params, "transaction_id");
            const auto transactionIt = transactions.find(transactionId);
            if (transactionIt == transactions.end()) domainFault("NOT_FOUND", "staged transaction does not exist");
            const auto stagedBranch = transactionIt->second.branch;
            const auto baseRevision = transactionIt->second.baseRevision;
            if (transactionIt->second.clientId != client.clientId && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
            }
            if (stagedBranch != branch) paramsFault("transaction branch does not match request branch");
            if (params.contains("base_revision") &&
                stringParam(params, "base_revision") != baseRevision) {
                paramsFault("base_revision does not match the staged transaction");
            }
            retireTransactionReplay(transactionId);
            transactions.erase(transactionIt);
            response = successResponse(id, {{"transaction_id", transactionId}, {"branch", branch},
                                            {"base_revision", baseRevision}, {"discarded", true}});
        } else if (method == "merge") {
            const auto sourceBranch = stringParam(params, "source_branch");
            const auto sourceRevision = stringParam(params, "source_revision");
            const auto targetBranch = requestedBranch("target_branch");
            if (!canRead(client, sourceBranch) || !canRead(client, targetBranch)) {
                domainFault("PERMISSION_DENIED", "client cannot read one of the merge branches");
            }
            if (!canMerge(client, targetBranch)) domainFault("PERMISSION_DENIED", "client cannot merge into the target branch");
            if (!canReadRevisionFromBranch(client, sourceBranch, sourceRevision)) {
                domainFault("PERMISSION_DENIED", "source_revision is not visible on the selected source branch");
            }
            const auto expectedHead = stringParam(params, "expected_head");
            const auto targetHead = repository->head(targetBranch).headRevision;
            if (expectedHead != targetHead) {
                domainFault("STALE_REVISION", "target branch head changed before merge",
                            {{"branch", targetBranch}, {"current_head", targetHead},
                             {"expected_head", expectedHead}});
            }
            auto baseRevision = stringParam(params, "base_revision", false, {});
            if (baseRevision.empty()) {
                const auto ancestor = commonAncestor(*repository, targetHead, sourceRevision);
                if (!ancestor) domainFault("CONFLICT", "branches have no common ancestor");
                baseRevision = *ancestor;
            } else if (!revisionAncestor(*repository, targetHead, baseRevision) ||
                       !revisionAncestor(*repository, sourceRevision, baseRevision)) {
                paramsFault("base_revision must be a common ancestor of target and source revisions");
            }
            if (!canReadRevisionFromBranch(client, targetBranch, baseRevision) ||
                !canReadRevisionFromBranch(client, sourceBranch, baseRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read the merge base");
            }
            const auto base = repository->loadRevision(baseRevision);
            const auto current = repository->loadRevision(targetHead);
            const auto candidate = repository->loadRevision(sourceRevision);
            const auto selections = parseSelections(params);
            auto merged = selections.empty()
                ? history::merge(base, current, candidate)
                : history::selectiveMerge(base, current, candidate, selections);
            if (!merged.ok()) {
                domainFault("CONFLICT", "merge has unresolved conflicts or dependencies",
                            mergeFailureData(merged));
            }
            const auto changes = history::diff(current, merged.project);
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(current, merged.project, changes);
            const ExternalDependencyIds removedDependencyIds =
                inspectDestructiveExternalDependencyChanges(current, merged.project);
            const ExternalDependencyInspection candidateDependencies =
                inspectExternalDependencies(merged.project);
            auto result = commitCandidate(client, targetBranch, expectedHead,
                                          std::move(merged.project), current,
                                          stringParam(params, "label", false, "Merge " + sourceBranch),
                                          {sourceRevision}, true, true);
            if (!result.ok) {
                Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
                if (result.code == "UNRESOLVED_DEPENDENCY") {
                    if (!result.deviceId.empty() || !result.trackId.empty()) {
                        data.update(externalDependencyIdsJson(removedDependencyIds));
                    } else {
                        const ExternalDependencyDiagnostic dependency =
                            inspectExternalDependencyDiagnostic(candidateDependencies, result.message);
                        if (dependency.unresolved)
                            data.update(externalDependencyIdsJson(dependency.affected));
                    }
                }
                if (!result.target.empty()) {
                    data["targets"] = Json::array({{{"target", result.target}, {"generation", result.generation}}});
                }
                domainFault(result.code.empty() ? "INVALID_EDIT" : result.code,
                            result.message, std::move(data));
            }
            Json applied = Json::array();
            for (const auto& selector : merged.applied) applied.push_back(history::selectorToJson(selector));
            response = successResponse(id, {
                {"branch", targetBranch}, {"source_branch", sourceBranch},
                {"source_revision", sourceRevision}, {"base_revision", baseRevision},
                {"revision", result.revisionId}, {"changes", changedJson},
                {"applied", std::move(applied)}, {"affected_tracks", tracks},
            });
        } else if (method == "rewind") {
            if (params.contains("reverse_revision")) {
                if (!client.trustedUser) {
                    domainFault("PERMISSION_DENIED",
                                "reverse commit is available only to trusted Studio");
                }
                if (params.contains("revision") || params.contains("name")) {
                    paramsFault("reverse rewind cannot also create a branch");
                }
                const auto branch = rewindTargetBranch(params);
                const auto expectedHead = stringParam(params, "expected_head");
                const auto targetRevision = stringParam(params, "reverse_revision");
                const auto label = stringParam(params, "label", false, {});
                response = successResponse(id, reverseHistoricalEdit(
                    *this, client, branch, expectedHead, targetRevision, label));
            } else {
                if (!permitted(client, Permission::createBranch) ||
                    !permitted(client, Permission::rewind)) {
                    domainFault("PERMISSION_DENIED", "client cannot create a rewind branch");
                }
                const auto revision = stringParam(params, "revision");
                if (!canReadRevision(client, revision)) domainFault("PERMISSION_DENIED", "client cannot read the rewind revision");
                auto name = stringParam(params, "name", false, {});
                if (name.empty()) name = newId("rewind");
                const auto created = repository->createBranch(name, revision, author(client));
                branchOwners[name] = client.clientId;
                queueEvent({SessionEventKind::branchChanged, client.clientId, name,
                            created.headRevision, {}, {}, 0, {}, {}});
                response = successResponse(id, {
                    {"branch", name}, {"revision", created.headRevision}, {"rewound_from", revision},
                });
            }
        } else if (method == "history") {
            const auto branch = requestedBranch("branch");
            if (!canRead(client, branch)) domainFault("PERMISSION_DENIED", "client cannot read this branch history");
            const auto offset = sizeParam(params, "offset", 0, 100'000);
            const auto limit = sizeParam(params, "limit", 100, 1000);
            std::vector<RevisionInfo> revisions;
            auto current = repository->head(branch).headRevision;
            const auto needed = offset + limit + 1;
            while (!current.empty() && revisions.size() < needed) {
                const auto revision = repository->revision(current);
                revisions.push_back(revision);
                current = revision.parents.empty() ? std::string{} : revision.parents.front();
            }
            Json items = Json::array();
            const auto begin = std::min(offset, revisions.size());
            const auto end = std::min(revisions.size(), begin + limit);
            for (std::size_t i = begin; i < end; ++i) items.push_back(revisionJson(revisions[i]));
            response = successResponse(id, {
                {"branch", branch}, {"offset", offset}, {"total_returned", end - begin},
                {"has_more", revisions.size() > end}, {"revisions", std::move(items)},
            });
        } else if (method == "inspect") {
            const auto chosen = chooseSnapshot(params);
            const auto object = stringParam(params, "object", false, "summary");
            Json result;
            if (object == "tap" || object == "taps") {
                const auto context = requireLiveTapContext(chosen);
                const auto descriptors = options.liveInspector->live_probe_descriptors();
                if (descriptors.size() > 16'384) domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
                result = inspectLiveTapDescriptors(context, descriptors, params,
                                                   chosen.branch, chosen.revision);
            } else {
                result = inspectSnapshot(chosen.project, params, chosen.branch, chosen.revision);
            }
            if (chosen.preview) {
                result["preview"] = true;
                result["base_revision"] = chosen.baseRevision;
                result["transaction_id"] = chosen.transactionId;
            }
            response = successResponse(id, std::move(result));
        } else if (method == "find") {
            const auto chosen = chooseSnapshot(params);
            const auto entity = stringParam(params, "entity", false, {});
            Json result;
            if (entity == "tap" || entity == "taps" || entity == "probe") {
                const auto context = requireLiveTapContext(chosen);
                const auto descriptors = options.liveInspector->live_probe_descriptors();
                if (descriptors.size() > 16'384) domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
                result = findLiveTapDescriptors(context, descriptors, params,
                                                chosen.branch, chosen.revision);
            } else {
                result = findSnapshot(chosen.project, params, chosen.branch, chosen.revision);
            }
            if (chosen.preview) {
                result["preview"] = true;
                result["base_revision"] = chosen.baseRevision;
                result["transaction_id"] = chosen.transactionId;
            }
            response = successResponse(id, std::move(result));
        } else if (method == "branches") {
            Json entries = Json::array();
            for (const auto& branch : repository->branches()) {
                if (!canRead(client, branch.name)) continue;
                entries.push_back({
                    {"name", branch.name}, {"head_revision", branch.headRevision},
                    {"author", branch.author}, {"created_at_unix_ms", branch.createdAtUnixMs},
                });
            }
            response = successResponse(id, {{"branches", std::move(entries)}});
        } else if (method == "diff") {
            const auto branch = requestedBranch("branch");
            const auto baseRevision = stringParam(params, "base_revision");
            const auto candidateRevision = stringParam(params, "candidate_revision");
            if (!canRead(client, branch)) domainFault("PERMISSION_DENIED", "client cannot read this branch");
            if (!canReadRevisionFromBranch(client, branch, baseRevision) ||
                !canReadRevisionFromBranch(client, branch, candidateRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read one of the diff revisions");
            }
            const auto offset = sizeParam(params, "offset", 0, 1'000'000);
            const auto limit = sizeParam(params, "limit", 100, 1000);
            const auto before = repository->loadRevision(baseRevision);
            const auto after = repository->loadRevision(candidateRevision);
            const auto page = history::diffPage(before, after, offset, limit);
            Json changes = Json::array();
            for (const auto& change : page.changes) {
                changes.push_back({
                    {"selector", history::selectorToJson(change.selector)},
                    {"before", change.before ? *change.before : Json(nullptr)},
                    {"after", change.after ? *change.after : Json(nullptr)},
                });
            }
            response = successResponse(id, {
                {"branch", branch}, {"base_revision", baseRevision},
                {"candidate_revision", candidateRevision}, {"offset", page.offset},
                {"total", page.total}, {"has_more", page.hasMore()}, {"changes", std::move(changes)},
            });
        } else if (method == "undo" || method == "redo") {
            const auto branch = requestedBranch("branch");
            const bool isRedo = method == "redo";
            auto result = undoOrRedo(client, branch, isRedo);
            if (!result.ok) domainFault(result.code, result.message,
                {{"branch", result.branch}, {"revision", result.revisionId}});
            response = successResponse(id, {{"branch", result.branch}, {"revision", result.revisionId}});
        } else if (method == "tap.start") {
            if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
            if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
                domainFault("PERMISSION_DENIED", "Live tap requires sharedMonitor and an audio media grant");
            }
            for (auto it = tapCaptures.begin(); it != tapCaptures.end();) {
                if ((it->second.cancelRequested || it->second.ownerReleased) &&
                    (it->second.terminalReleased ||
                     options.liveInspector->release_live_tap_capture(it->second.liveCaptureId))) {
                    it = tapCaptures.erase(it);
                } else {
                    ++it;
                }
            }
            const auto branch = stringParam(params, "branch");
            const auto revision = stringParam(params, "revision");
            const auto sourceId = stringParam(params, "source_id");
            const auto duration = sizeParam(params, "duration_ms", 1000, 5000);
            if (duration == 0) paramsFault("duration_ms must be between 1 and 5000");
            if (!canReadRevisionFromBranch(client, branch, revision)) {
                domainFault("PERMISSION_DENIED", "client cannot monitor this branch revision");
            }
            const auto metadata = repository->projectMetadata();
            const auto currentHead = repository->head(branch).headRevision;
            if (revision != currentHead) {
                domainFault("STALE_REVISION", "Live tap requires the exact current branch revision",
                            {{"branch", branch}, {"requested_revision", revision},
                             {"current_head", currentHead}});
            }
            const auto liveContext = options.liveInspector->active_live_tap_context();
            const auto& graph = liveContext.graph;
            if (graph.compiling || graph.request != graph.activeRequest ||
                graph.activeProjectId != metadata.projectId || graph.activeBranch != branch ||
                graph.activeRevision != revision || graph.requestedProjectId != metadata.projectId ||
                graph.requestedBranch != branch || graph.requestedRevision != revision) {
                domainFault("STALE_REVISION", "Live graph is not on the requested project revision");
            }
            const auto descriptors = options.liveInspector->live_probe_descriptors();
            if (descriptors.size() > 16'384) {
                domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
            }
            const bool sourcePredeclared = std::any_of(
                descriptors.begin(), descriptors.end(), [&](const LiveProbeDescriptor& descriptor) {
                    return descriptor.sourceId == sourceId;
                });
            const auto expectedSetupRequest = graph.request + (sourcePredeclared ? 0U : 1U);
            LiveTapCaptureRequest captureRequest;
            captureRequest.sourceId = sourceId;
            captureRequest.expectedProjectId = metadata.projectId;
            captureRequest.expectedBranch = branch;
            captureRequest.expectedRevision = revision;
            captureRequest.durationMs = static_cast<std::uint32_t>(duration);
            std::uint64_t liveCaptureId = 0;
            if (!options.liveInspector->begin_live_tap_capture(captureRequest, liveCaptureId)) {
                domainFault("BUSY", "Live rejected the bounded tap capture request");
            }
            LiveTapCapturePage page;
            const bool pageAvailable =
                options.liveInspector->read_live_tap_capture(liveCaptureId, 0, 1, page);
            const auto setupGraph = options.liveInspector->active_live_tap_context().graph;
            if (!pageAvailable || page.status.projectId != metadata.projectId ||
                page.status.branch != branch || page.status.revision != revision ||
                page.status.sourceId != sourceId || setupGraph.request != expectedSetupRequest ||
                setupGraph.requestedProjectId != metadata.projectId ||
                setupGraph.requestedBranch != branch || setupGraph.requestedRevision != revision ||
                setupGraph.activeProjectId != metadata.projectId ||
                setupGraph.activeBranch != branch || setupGraph.activeRevision != revision ||
                (setupGraph.activeRequest != graph.activeRequest &&
                 setupGraph.activeRequest != expectedSetupRequest)) {
                options.liveInspector->cancel_live_tap_capture(liveCaptureId);
                TapCapture cleanup{newId("tap-cleanup"), client.clientId, metadata.projectId,
                                   repository->root().lexically_normal().generic_string(),
                                   branch, revision, sourceId, liveCaptureId};
                cleanup.cancelRequested = true;
                cleanup.cancelAccepted = true;
                cleanup.ownerReleased = true;
                if (!options.liveInspector->release_live_tap_capture(liveCaptureId)) {
                    tapCaptures.emplace(cleanup.id, std::move(cleanup));
                }
                domainFault("STALE_REVISION", "Live graph does not match the authorized tap target");
            }
            const auto tapId = newId("tap");
            TapCapture capture{tapId, client.clientId, metadata.projectId,
                               repository->root().lexically_normal().generic_string(),
                               branch, revision, sourceId, liveCaptureId};
            capture.setupRequest = setupGraph.request;
            capture.setupActiveRequest = graph.activeRequest;
            capture.lastStatusPage = tapPageJson(tapId, 0, page);
            if (!page.samples.empty()) capture.initialPage = capture.lastStatusPage;
            tapCaptures.emplace(tapId, std::move(capture));
            response = successResponse(id, {
                {"tap_id", tapId}, {"state", tapStateName(page.status.state)},
                {"project_id", page.status.projectId}, {"branch", page.status.branch},
                {"revision", page.status.revision}, {"source_id", page.status.sourceId},
            });
        } else if (method == "tap.poll") {
            if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
            const auto tapId = stringParam(params, "tap_id");
            const auto found = tapCaptures.find(tapId);
            if (found == tapCaptures.end() || found->second.clientId != client.clientId) {
                domainFault("NOT_FOUND", "Live tap capture is unavailable");
            }
            if (found->second.ownerReleased) {
                if (options.liveInspector->release_live_tap_capture(found->second.liveCaptureId)) {
                    tapCaptures.erase(found);
                }
                domainFault("NOT_FOUND", "Live tap capture is unavailable");
            }
            const auto capture = found->second;
            const auto stopCapture = [&] {
                found->second.cancelRequested = true;
                found->second.cancelAccepted =
                    options.liveInspector->cancel_live_tap_capture(capture.liveCaptureId);
                found->second.ownerReleased = true;
                found->second.initialPage.reset();
                if (options.liveInspector->release_live_tap_capture(capture.liveCaptureId)) {
                    tapCaptures.erase(found);
                }
            };
            if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
                stopCapture();
                domainFault("PERMISSION_DENIED", "Live tap authorization was revoked");
            }
            const auto offset = sizeParam(params, "offset", 0, 262144);
            const auto limit = sizeParam(params, "limit", 1024, 4096);
            if (limit == 0) paramsFault("limit must be between 1 and 4096");
            if (capture.cancelRequested) {
                Json result = capture.lastStatusPage.value_or(Json::object());
                if (!result.is_object()) result = Json::object();
                const auto capturedFrames = result.value("captured_frames", std::uint64_t{0});
                bool released = capture.terminalReleased;
                if (!released) {
                    released = options.liveInspector->release_live_tap_capture(capture.liveCaptureId);
                    if (released) found->second.terminalReleased = true;
                }
                result["tap_id"] = tapId;
                result["state"] = released
                    ? (capture.cancelAccepted ? "cancelled" : "complete")
                    : "cancelling";
                result["done"] = released;
                result["samples"] = Json::array();
                result["offset"] = capturedFrames;
                result["next_offset"] = capturedFrames;
                result["captured_frames"] = capturedFrames;
                result["active_overrides"] = Json::array();
                result["active_overrides_truncated"] = false;
                if (released) tapCaptures.erase(found);
                else found->second.lastStatusPage = result;
                response = successResponse(id, std::move(result));
            } else {
                const auto currentProject = repository->projectMetadata().projectId;
                const auto currentRoot = repository->root().lexically_normal().generic_string();
                const auto currentHead = repository->head(capture.branch).headRevision;
                if (currentProject != capture.projectId || currentRoot != capture.projectRoot ||
                    currentHead != capture.revision ||
                    !canReadRevisionFromBranch(client, capture.branch, capture.revision)) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live tap target or authorization changed");
                }
                LiveTapCapturePage statusPage;
                if (!options.liveInspector->read_live_tap_capture(
                        capture.liveCaptureId, 0, 1, statusPage)) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live tap capture is no longer available");
                }
                if (statusPage.status.projectId != capture.projectId ||
                    statusPage.status.branch != capture.branch ||
                    statusPage.status.revision != capture.revision ||
                    statusPage.status.sourceId != capture.sourceId) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live graph changed during tap capture");
                }
                const auto liveContext = options.liveInspector->active_live_tap_context();
                const auto& graph = liveContext.graph;
                const bool graphIdentityMatches =
                    graph.request == capture.setupRequest &&
                    graph.requestedProjectId == capture.projectId &&
                    graph.requestedBranch == capture.branch &&
                    graph.requestedRevision == capture.revision &&
                    graph.activeProjectId == capture.projectId &&
                    graph.activeBranch == capture.branch &&
                    graph.activeRevision == capture.revision;
                const bool graphReady = graphIdentityMatches && !graph.compiling &&
                                        graph.activeRequest == capture.setupRequest;
                const bool setupPreparing = graphIdentityMatches &&
                    statusPage.status.state == LiveTapCaptureState::preparing &&
                    graph.activeRequest == capture.setupActiveRequest;
                const bool terminalPage =
                    statusPage.status.state == LiveTapCaptureState::complete ||
                    statusPage.status.state == LiveTapCaptureState::cancelled ||
                    statusPage.status.state == LiveTapCaptureState::failed;
                const bool setupTerminal = graphIdentityMatches && terminalPage &&
                    (graph.activeRequest == capture.setupActiveRequest ||
                     graph.activeRequest == capture.setupRequest);
                if (!graphReady && !setupPreparing && !setupTerminal) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live tap setup or graph target changed");
                }
                if (setupPreparing && !graphReady && !setupTerminal) {
                    statusPage.samples.clear();
                    statusPage.nextOffset = offset;
                    auto result = tapPageJson(tapId, offset, statusPage);
                    result["done"] = false;
                    result["next_offset"] = offset;
                    result["samples"] = Json::array();
                    found->second.lastStatusPage = result;
                    response = successResponse(id, std::move(result));
                } else {
                    LiveTapCapturePage page;
                    if (offset == 0 && limit == 1) {
                        page = std::move(statusPage);
                    } else if (!options.liveInspector->read_live_tap_capture(
                                   capture.liveCaptureId, offset,
                                   static_cast<std::uint32_t>(limit), page)) {
                        stopCapture();
                        domainFault("STALE_REVISION", "Live tap capture is no longer available");
                    }
                    if (page.status.projectId != capture.projectId ||
                        page.status.branch != capture.branch ||
                        page.status.revision != capture.revision ||
                        page.status.sourceId != capture.sourceId) {
                        stopCapture();
                        domainFault("STALE_REVISION", "Live graph changed during tap capture");
                    }
                    const bool done = page.status.state == LiveTapCaptureState::complete ||
                                      page.status.state == LiveTapCaptureState::cancelled ||
                                      page.status.state == LiveTapCaptureState::failed;
                    auto result = tapPageJson(tapId, offset, page);
                    if (offset == 0 && page.samples.empty() && found->second.initialPage) {
                        Json firstPage = std::move(*found->second.initialPage);
                        found->second.initialPage.reset();
                        const auto freshStatus = tapPageJson(tapId, 0, page);
                        for (const auto* key : {
                                 "state", "done", "project_id", "branch", "revision", "source_id",
                                 "kind", "sample_rate", "first_timeline_frame",
                                 "first_monotonic_frame", "last_timeline_frame",
                                 "last_monotonic_frame", "loop_pass_start", "loop_pass_end",
                                 "requested_frames", "captured_frames", "lost_frames",
                                 "dropped_frames", "truncated", "end_reason", "active_overrides",
                                 "active_overrides_truncated"}) {
                            firstPage[key] = freshStatus.at(key);
                        }
                        firstPage["offset"] = 0;
                        firstPage["next_offset"] = 1;
                        firstPage["samples"] = result.at("samples");
                        result = std::move(firstPage);
                    } else if (offset == 0) {
                        found->second.initialPage.reset();
                    }
                    const auto nextOffset = result.value("next_offset", page.nextOffset);
                    const auto capturedFrames = page.status.capturedFrames;
                    found->second.lastStatusPage = result;
                    if (done && nextOffset >= capturedFrames &&
                        options.liveInspector->release_live_tap_capture(capture.liveCaptureId)) {
                        tapCaptures.erase(found);
                    }
                    response = successResponse(id, std::move(result));
                }
            }
        } else if (method == "tap.cancel") {
            if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
            const auto tapId = stringParam(params, "tap_id");
            const auto found = tapCaptures.find(tapId);
            if (found == tapCaptures.end() || found->second.clientId != client.clientId) {
                domainFault("NOT_FOUND", "Live tap capture is unavailable");
            }
            if (found->second.ownerReleased) {
                if (found->second.terminalReleased ||
                    options.liveInspector->release_live_tap_capture(found->second.liveCaptureId)) {
                    tapCaptures.erase(found);
                }
                domainFault("NOT_FOUND", "Live tap capture is unavailable");
            }
            auto& capture = found->second;
            if (!capture.terminalReleased) {
                capture.cancelRequested = true;
                capture.initialPage.reset();
                const auto liveId = capture.liveCaptureId;
                capture.cancelAccepted = options.liveInspector->cancel_live_tap_capture(liveId);
                if (options.liveInspector->release_live_tap_capture(liveId)) {
                    capture.terminalReleased = true;
                }
            }
            response = successResponse(id, {
                {"tap_id", tapId}, {"cancelled", capture.cancelAccepted},
                {"state", capture.cancelAccepted ? "cancelled" : "complete"},
            });
        } else if (method == "compare") {
            if (!permitted(client, Permission::observe)) {
                domainFault("PERMISSION_DENIED", "client cannot compare project observations");
            }
            if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
            if (!requestedMediaGranted("compare", params, client)) {
                domainFault("PERMISSION_DENIED", "requested observation media or representation was not negotiated");
            }
            if (boolParam(params, "audition_group", false) && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "only trusted Studio can request an audition group");
            }
            const auto members = params.find("members");
            if (members == params.end() || !members->is_array() ||
                members->size() < 2 || members->size() > 3) {
                paramsFault("compare members must contain two or three snapshot references");
            }
            Json normalized = params;
            Json normalizedMembers = Json::array();
            std::vector<Project> snapshots;
            snapshots.reserve(members->size());
            std::optional<std::uint32_t> commonRate;
            for (const auto& member : *members) {
                if (!member.is_object()) paramsFault("each compare member must be an object");
                for (const auto key : {"member_id", "preview", "committed", "project", "project_json", "path"}) {
                    if (member.contains(key)) paramsFault("compare member contains a server-owned or forbidden field");
                }
                const auto chosen = chooseSnapshot(member);
                if (commonRate && *commonRate != chosen.project.sampleRate) {
                    paramsFault("compare members must use one common native sample rate");
                }
                commonRate = chosen.project.sampleRate;
                const auto memberId = newId("member");
                Json normalizedMember{{"member_id", memberId}, {"branch", chosen.branch},
                                      {"revision", chosen.revision}, {"preview", chosen.preview},
                                      {"committed", !chosen.preview}};
                if (chosen.preview) {
                    normalizedMember["base_revision"] = chosen.baseRevision;
                    normalizedMember["transaction_id"] = chosen.transactionId;
                }
                normalizedMembers.push_back(std::move(normalizedMember));
                snapshots.push_back(chosen.project);
            }
            normalized["members"] = std::move(normalizedMembers);
            auto result = options.observations->submitGroup(
                "compare", normalized,
                std::span<const Project>(snapshots.data(), snapshots.size()),
                repository->root(), client);
            response = successResponse(id, std::move(result));
        } else if (method == "render" || method == "execute") {
            if (!options.observations) domainFault("CAPABILITY_MISSING", "no authorized job provider is installed");
            const bool hasAuthority = client.jobAuthority && !client.jobAuthority->revoked();
            if (!hasAuthority) domainFault("PERMISSION_DENIED", "a current trusted job authority is required");
            if (method == "render") {
                if (!permitted(client, Permission::render) || !client.jobAuthority->exportAllowed()) {
                    domainFault("PERMISSION_DENIED", "client lacks render permission or export grant");
                }
                const auto chosen = chooseSnapshot(params);
                if (chosen.preview) paramsFault("render requires a committed snapshot");
                Json normalized = params;
                normalized["branch"] = chosen.branch;
                normalized["revision"] = chosen.revision;
                auto result = options.observations->submit(
                    method, normalized, chosen.project, repository->root(), client);
                response = successResponse(id, std::move(result));
            } else {
                if (!permitted(client, Permission::execute) || !client.jobAuthority->scriptAllowed()) {
                    domainFault("PERMISSION_DENIED", "client lacks execute permission or script grant");
                }
                const auto branch = stringParam(params, "branch");
                if (!canWrite(client, branch)) {
                    domainFault("PERMISSION_DENIED", "client cannot propose operations for this branch");
                }
                const auto baseRevision = stringParam(params, "base_revision");
                const auto currentHead = repository->head(branch).headRevision;
                if (baseRevision != currentHead) {
                    domainFault("STALE_REVISION", "execute base_revision must pin the current branch head",
                                {{"branch", branch}, {"base_revision", baseRevision},
                                 {"current_head", currentHead}});
                }
                const auto snapshot = repository->loadRevision(baseRevision);
                auto result = options.observations->submit(
                    method, params, snapshot, repository->root(), client);
                response = successResponse(id, std::move(result));
            }
        } else if (method == "media.chunk") {
            if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
            const bool actionGrant = client.jobAuthority && !client.jobAuthority->revoked() &&
                ((permitted(client, Permission::render) && client.jobAuthority->exportAllowed()) ||
                 (permitted(client, Permission::execute) && client.jobAuthority->scriptAllowed()));
            if (!permitted(client, Permission::observe) && !actionGrant) {
                domainFault("PERMISSION_DENIED", "client has no authorized media job scope");
            }
            if (!client.trustedUser &&
                (!client.inlineMediaAllowed ||
                 (!client.audioMediaAllowed && !client.imageMediaAllowed))) {
                domainFault("PERMISSION_DENIED", "inline media delivery was not negotiated for this client");
            }
            Project jobScope;
            jobScope.id = repository->projectMetadata().projectId;
            auto result = options.observations->submit(
                method, params, jobScope, repository->root(), client);
            const auto providerError = result.is_object() ? result.find("error") : result.end();
            if (providerError != result.end() && providerError->is_object()) {
                const auto code = providerError->value("code", std::string{});
                if (!code.empty()) {
                    std::string safeMessage;
                    if (code == "NOT_FOUND" || code == "ARTIFACT_UNAVAILABLE") {
                        safeMessage = "media artifact is unavailable";
                    } else if (code == "FORBIDDEN") {
                        safeMessage = "media artifact is not available to this client";
                    } else if (code == "INVALID_PARAMS") {
                        safeMessage = "invalid media chunk request";
                    } else if (code == "UNSUPPORTED_MEDIA") {
                        safeMessage = "media artifact format is not streamable";
                    } else {
                        domainFault("MEDIA_CHUNK_FAILED", "media chunk request failed");
                    }
                    domainFault(code, safeMessage);
                }
            }
            response = successResponse(id, std::move(result));
        } else if (method == "listen" || method == "observe" || method == "analyze" ||
                   method == "observation.status" || method == "observation.cancel" ||
                   method == "observation.get") {
            const bool controls = method == "observation.status" ||
                                  method == "observation.cancel" ||
                                  method == "observation.get";
            const bool authorityControl = client.jobAuthority && !client.jobAuthority->revoked() &&
                ((permitted(client, Permission::render) && client.jobAuthority->exportAllowed()) ||
                 (permitted(client, Permission::execute) && client.jobAuthority->scriptAllowed()));
            if (!permitted(client, Permission::observe) && !(controls && authorityControl)) {
                domainFault("PERMISSION_DENIED", "client cannot request or control this observation job");
            }
            if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
            nlohmann::json result;
            if (controls) {
                // Owner + project/root scope is checked by the provider; no branch is resubmitted.
                Project jobScope;
                jobScope.id = repository->projectMetadata().projectId;
                result = options.observations->submit(method, params, jobScope, repository->root(), client);
            } else {
                if (!requestedMediaGranted(method, params, client)) {
                    domainFault("PERMISSION_DENIED", "requested observation media or representation was not negotiated");
                }
                if (method == "analyze" && params.contains("transaction_id")) {
                    paramsFault("analyze uses committed snapshots; use a compare preview member");
                }
                const auto chosen = chooseSnapshot(params);
                if (chosen.preview) paramsFault("offline analysis does not accept staged previews");
                Json normalized = params;
                normalized["branch"] = chosen.branch;
                normalized["revision"] = chosen.revision;
                // Provider receives only the exact detached authorized snapshot; it must not re-enter Session.
                result = options.observations->submit(
                    method, normalized, chosen.project, repository->root(), client);
            }
            response = successResponse(id, std::move(result));
        } else {
            return errorResponse(id, RpcFault(-32601, "method not found"));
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
