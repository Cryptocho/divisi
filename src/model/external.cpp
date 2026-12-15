#include <divisi/external.hpp>

#include <divisi/freeze.hpp>
#include <divisi/model.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <map>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace divisi {
namespace {

using Json = nlohmann::json;

bool validSha256(std::string_view text) noexcept {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool isAsciiToken(std::string_view text, std::size_t maximum) noexcept {
    if (text.empty() || text.size() > maximum) return false;
    const auto alphanumeric = [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9');
    };
    if (!alphanumeric(static_cast<unsigned char>(text.front()))) return false;
    return std::all_of(text.begin(), text.end(), [&](unsigned char ch) {
        return alphanumeric(ch) || ch == '.' || ch == '_' || ch == '-' || ch == ':' || ch == '{' || ch == '}';
    });
}
bool isClassIdentifier(std::string_view text) noexcept {
    if (isAsciiToken(text, 256)) return true;
    if (text.size() > 512) return false;
    std::string_view remainder;
    if (text.starts_with("https://")) remainder = text.substr(8);
    else if (text.starts_with("http://")) remainder = text.substr(7);
    else return false;
    const std::size_t authorityEnd = remainder.find_first_of("/?#");
    const std::string_view authority = remainder.substr(0, authorityEnd);
    if (authority.empty() || authority.find('@') != std::string_view::npos) return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return ch >= 0x21U && ch <= 0x7eU && ch != 0x5cU;
    });
}

bool isSafeText(std::string_view text, std::size_t maximum, bool allowEmpty = true) noexcept {
    if ((!allowEmpty && text.empty()) || text.size() > maximum) return false;
    for (std::size_t index = 0; index < text.size();) {
        const auto lead = static_cast<unsigned char>(text[index]);
        if (lead < 0x80U) {
            if (lead < 0x20U || lead == 0x7fU || lead == '/' || lead == 0x5cU) return false;
            ++index;
            continue;
        }
        std::size_t length = 0;
        if (lead >= 0xc2U && lead <= 0xdfU) length = 2;
        else if (lead >= 0xe0U && lead <= 0xefU) length = 3;
        else if (lead >= 0xf0U && lead <= 0xf4U) length = 4;
        else return false;
        if (index + length > text.size()) return false;
        const auto second = static_cast<unsigned char>(text[index + 1]);
        if ((second & 0xc0U) != 0x80U ||
            (lead == 0xe0U && second < 0xa0U) ||
            (lead == 0xedU && second >= 0xa0U) ||
            (lead == 0xf0U && second < 0x90U) ||
            (lead == 0xf4U && second >= 0x90U)) return false;
        for (std::size_t continuation = 2; continuation < length; ++continuation) {
            if ((static_cast<unsigned char>(text[index + continuation]) & 0xc0U) != 0x80U) return false;
        }
        index += length;
    }
    return true;
}

bool isParameterKey(std::string_view text) noexcept {
    if (text.empty() || text.size() > 128) return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == ':' || ch == '-';
    });
}

const Json& required(const Json& object, std::string_view key) {
    if (!object.is_object() || !object.contains(std::string(key)))
        throw std::invalid_argument("external binding is missing '" + std::string(key) + "'");
    return object.at(std::string(key));
}

std::string requiredString(const Json& object, std::string_view key) {
    const Json& value = required(object, key);
    if (!value.is_string()) throw std::invalid_argument("external binding '" + std::string(key) + "' must be a string");
    return value.get<std::string>();
}

double requiredFiniteNumber(const Json& object, std::string_view key) {
    const Json& value = required(object, key);
    if (!value.is_number()) throw std::invalid_argument("external parameter '" + std::string(key) + "' must be numeric");
    const double number = value.get<double>();
    if (!std::isfinite(number)) throw std::invalid_argument("external parameter '" + std::string(key) + "' must be finite");
    return number;
}

bool requiredBoolean(const Json& object, std::string_view key) {
    const Json& value = required(object, key);
    if (!value.is_boolean()) throw std::invalid_argument("external parameter '" + std::string(key) + "' must be boolean");
    return value.get<bool>();
}

std::uint32_t requiredLatency(const Json& value) {
    if (!value.is_number_unsigned() && !value.is_number_integer())
        throw std::invalid_argument("external binding latency_frames must be an integer");
    if (value.is_number_integer() && value.get<std::int64_t>() < 0)
        throw std::invalid_argument("external binding latency_frames cannot be negative");
    const auto latency = value.get<std::uint64_t>();
    if (latency > maxExternalLatencyFrames)
        throw std::invalid_argument("external binding latency_frames exceeds the supported bound");
    return static_cast<std::uint32_t>(latency);
}

void requireOnlyProperties(const Json& value, std::initializer_list<std::string_view> allowed,
                           std::string_view context) {
    if (!value.is_object()) throw std::invalid_argument(std::string(context) + " must be an object");
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end())
            throw std::invalid_argument(std::string(context) + " contains unknown property '" + it.key() + "'");
    }
}

std::string roleName(ExternalDeviceRole role) {
    switch (role) {
    case ExternalDeviceRole::instrument: return "instrument";
    case ExternalDeviceRole::effect: return "effect";
    }
    throw std::invalid_argument("invalid external device role");
}

ExternalDeviceRole readRole(std::string_view name) {
    if (name == "instrument") return ExternalDeviceRole::instrument;
    if (name == "effect") return ExternalDeviceRole::effect;
    throw std::invalid_argument("unknown external device role");
}

std::string fallbackName(ExternalFallbackPolicy policy) {
    switch (policy) {
    case ExternalFallbackPolicy::refuse: return "refuse";
    case ExternalFallbackPolicy::frozenOnly: return "frozen_only";
    }
    throw std::invalid_argument("invalid external fallback policy");
}

ExternalFallbackPolicy readFallback(std::string_view name) {
    if (name == "refuse") return ExternalFallbackPolicy::refuse;
    if (name == "frozen_only") return ExternalFallbackPolicy::frozenOnly;
    throw std::invalid_argument("unknown external fallback policy");
}

[[nodiscard]] std::set<std::string, std::less<>> quotedValues(
    std::string_view message, std::string_view prefix) {
    std::set<std::string, std::less<>> values;
    std::size_t offset = 0;
    while ((offset = message.find(prefix, offset)) != std::string_view::npos) {
        const std::size_t start = offset + prefix.size();
        const std::size_t end = message.find('\'', start);
        if (end == std::string_view::npos) break;
        if (end > start) values.emplace(message.substr(start, end - start));
        offset = end + 1;
    }
    return values;
}

[[nodiscard]] bool knownUnresolvedExternalDiagnostic(
    std::string_view message) noexcept {
    return message.find("unresolved external device(s):") != std::string_view::npos ||
           message.find("original-source rendering is unavailable for unresolved external device(s):") !=
               std::string_view::npos ||
           message.find("original-source rendering is prohibited for unresolved external device(s):") !=
               std::string_view::npos ||
           message.find("external device(s) have no valid current frozen PCM source:") !=
               std::string_view::npos ||
           message.find("external device(s) refuse frozen-only fallback:") != std::string_view::npos ||
           (message.find("external device '") != std::string_view::npos &&
            (message.find("refuses frozen-only fallback") != std::string_view::npos ||
             message.find("does not match the requested rate/seed") != std::string_view::npos));
}

} // namespace

void validateExternalBinding(const ExternalBinding& binding) {
    if (!isAsciiToken(binding.format, 32))
        throw std::invalid_argument("external format must be a bounded inert token");
    if (!isClassIdentifier(binding.classId))
        throw std::invalid_argument("external class ID must be a bounded inert token or HTTP(S) identifier");
    if (!isSafeText(binding.version, 64, false))
        throw std::invalid_argument("external version must be bounded printable metadata");
    if (!validSha256(binding.moduleFingerprint))
        throw std::invalid_argument("external module fingerprint must be lowercase SHA-256");
    if (binding.role != ExternalDeviceRole::instrument && binding.role != ExternalDeviceRole::effect)
        throw std::invalid_argument("external device role is invalid");
    if (binding.fallbackPolicy != ExternalFallbackPolicy::refuse &&
        binding.fallbackPolicy != ExternalFallbackPolicy::frozenOnly)
        throw std::invalid_argument("external fallback policy is invalid");
    if (binding.latencyFrames > maxExternalLatencyFrames)
        throw std::invalid_argument("external latency exceeds the supported bound");
    if (binding.stateHash && !validSha256(*binding.stateHash))
        throw std::invalid_argument("external state hash must be lowercase SHA-256");
    if (binding.parameters.size() > maxExternalParameterDescriptors)
        throw std::invalid_argument("external parameter descriptor count exceeds the supported bound");

    std::set<std::string, std::less<>> keys;
    for (const ExternalParameterDescriptor& descriptor : binding.parameters) {
        if (!isParameterKey(descriptor.key))
            throw std::invalid_argument("external parameter key must be a bounded stable slash-free key");
        if (!keys.insert(descriptor.key).second)
            throw std::invalid_argument("external parameter keys must be unique");
        if (!isSafeText(descriptor.name, 128, false) || !isSafeText(descriptor.unit, 32))
            throw std::invalid_argument("external parameter label or unit is outside its safe bound");
        if (!std::isfinite(descriptor.minimum) || !std::isfinite(descriptor.maximum) ||
            !std::isfinite(descriptor.defaultValue) || descriptor.minimum > descriptor.maximum ||
            descriptor.defaultValue < descriptor.minimum || descriptor.defaultValue > descriptor.maximum)
            throw std::invalid_argument("external parameter range/default is invalid");
    }
}

nlohmann::json externalBindingToJson(const ExternalBinding& binding) {
    validateExternalBinding(binding);
    Json parameters = Json::array();
    std::vector<const ExternalParameterDescriptor*> ordered;
    ordered.reserve(binding.parameters.size());
    for (const auto& parameter : binding.parameters) ordered.push_back(&parameter);
    std::sort(ordered.begin(), ordered.end(), [](const auto* lhs, const auto* rhs) {
        return lhs->key < rhs->key;
    });
    for (const auto* descriptor : ordered) {
        parameters.push_back(Json{{"automatable", descriptor->automatable}, {"default_value", descriptor->defaultValue},
                                  {"key", descriptor->key}, {"maximum", descriptor->maximum},
                                  {"minimum", descriptor->minimum}, {"name", descriptor->name},
                                  {"unit", descriptor->unit}});
    }
    Json result{{"class_id", binding.classId}, {"fallback_policy", fallbackName(binding.fallbackPolicy)},
                {"format", binding.format}, {"latency_frames", binding.latencyFrames},
                {"module_fingerprint", binding.moduleFingerprint}, {"parameters", std::move(parameters)},
                {"role", roleName(binding.role)}, {"version", binding.version}};
    if (binding.stateHash) result["state_hash"] = *binding.stateHash;
    return result;
}

ExternalBinding externalBindingFromJson(const nlohmann::json& value) {
    requireOnlyProperties(value,
        {"format", "class_id", "version", "module_fingerprint", "role", "parameters",
         "state_hash", "latency_frames", "fallback_policy"}, "external binding");
    ExternalBinding result;
    result.format = requiredString(value, "format");
    result.classId = requiredString(value, "class_id");
    result.version = requiredString(value, "version");
    result.moduleFingerprint = requiredString(value, "module_fingerprint");
    result.role = readRole(requiredString(value, "role"));
    result.fallbackPolicy = readFallback(requiredString(value, "fallback_policy"));
    result.latencyFrames = requiredLatency(required(value, "latency_frames"));
    if (value.contains("state_hash")) {
        if (!value.at("state_hash").is_string())
            throw std::invalid_argument("external state_hash must be a SHA-256 string when present");
        result.stateHash = value.at("state_hash").get<std::string>();
    }
    const Json& parameters = required(value, "parameters");
    if (!parameters.is_array()) throw std::invalid_argument("external parameter descriptors must be an array");
    if (parameters.size() > maxExternalParameterDescriptors)
        throw std::invalid_argument("external parameter descriptor count exceeds the supported bound");
    result.parameters.reserve(parameters.size());
    for (const Json& parameter : parameters) {
        requireOnlyProperties(parameter,
            {"key", "name", "minimum", "maximum", "default_value", "unit", "automatable"},
            "external parameter descriptor");
        ExternalParameterDescriptor descriptor;
        descriptor.key = requiredString(parameter, "key");
        descriptor.name = requiredString(parameter, "name");
        descriptor.minimum = requiredFiniteNumber(parameter, "minimum");
        descriptor.maximum = requiredFiniteNumber(parameter, "maximum");
        descriptor.defaultValue = requiredFiniteNumber(parameter, "default_value");
        descriptor.unit = requiredString(parameter, "unit");
        descriptor.automatable = requiredBoolean(parameter, "automatable");
        result.parameters.push_back(std::move(descriptor));
    }
    validateExternalBinding(result);
    return result;
}

ExternalDependencyInspection inspectExternalDependencies(const Project& project) {
    ExternalDependencyInspection result;
    bool projectModelValid = false;
    try {
        projectModelValid = validate(project).ok();
    } catch (const std::exception&) {
        projectModelValid = false;
    }
    std::map<std::string, std::size_t, std::less<>> devicePositions;
    for (const Device& device : project.devices) {
        if (device.kind != "external" && !device.external) continue;
        ExternalDeviceImpact impact;
        impact.deviceId = device.id;
        impact.unresolved = true;
        devicePositions.emplace(device.id, result.devices.size());
        result.devices.push_back(std::move(impact));
    }

    for (const Track& track : project.tracks) {
        ExternalTrackImpact trackImpact;
        trackImpact.trackId = track.id;
        for (const std::string& deviceId : track.deviceIds) {
            const auto found = devicePositions.find(deviceId);
            if (found == devicePositions.end()) continue;
            trackImpact.externalDeviceIds.push_back(deviceId);
            result.devices[found->second].trackIds.push_back(track.id);
        }
        if (trackImpact.externalDeviceIds.empty()) continue;
        std::sort(trackImpact.externalDeviceIds.begin(), trackImpact.externalDeviceIds.end());
        trackImpact.externalDeviceIds.erase(
            std::unique(trackImpact.externalDeviceIds.begin(), trackImpact.externalDeviceIds.end()),
            trackImpact.externalDeviceIds.end());
        if (track.preFaderFreeze) {
            trackImpact.freezeAssetId = track.preFaderFreeze->assetId;
            if (!projectModelValid) {
                trackImpact.freezeReason = "project model validation failed; current freeze is not eligible";
            } else {
                try {
                    const FreezeBindingStatus status = checkFreezeBinding(project, track.id, *track.preFaderFreeze);
                    trackImpact.freezeBindingCurrent = status.current;
                    trackImpact.freezeReason = status.reason;
                    if (status.current) {
                        const bool frozenOnlyPermitted = std::all_of(
                            trackImpact.externalDeviceIds.begin(), trackImpact.externalDeviceIds.end(),
                            [&](const std::string& deviceId) {
                                const Device* device = findDevice(project, deviceId);
                                return device != nullptr && device->external &&
                                       device->external->fallbackPolicy == ExternalFallbackPolicy::frozenOnly;
                            });
                        trackImpact.currentFreezeEligible = frozenOnlyPermitted;
                        if (!frozenOnlyPermitted)
                            trackImpact.freezeReason = "external fallback policy refuses frozen-only use";
                    }
                } catch (const std::exception& error) {
                    trackImpact.freezeReason = std::string("freeze eligibility could not be checked: ") + error.what();
                }
            }
        } else {
            trackImpact.freezeReason = "track has no pre-fader freeze binding";
        }
        for (const std::string& deviceId : trackImpact.externalDeviceIds) {
            const auto found = devicePositions.find(deviceId);
            if (found == devicePositions.end()) continue;
            if (trackImpact.freezeBindingCurrent)
                result.devices[found->second].currentFreezeBindingTrackIds.push_back(track.id);
            if (trackImpact.currentFreezeEligible)
                result.devices[found->second].currentFrozenTrackIds.push_back(track.id);
        }
        result.tracks.push_back(std::move(trackImpact));
    }
    for (ExternalDeviceImpact& impact : result.devices) {
        std::sort(impact.trackIds.begin(), impact.trackIds.end());
        impact.trackIds.erase(std::unique(impact.trackIds.begin(), impact.trackIds.end()), impact.trackIds.end());
        std::sort(impact.currentFreezeBindingTrackIds.begin(), impact.currentFreezeBindingTrackIds.end());
        impact.currentFreezeBindingTrackIds.erase(
            std::unique(impact.currentFreezeBindingTrackIds.begin(), impact.currentFreezeBindingTrackIds.end()),
            impact.currentFreezeBindingTrackIds.end());
        std::sort(impact.currentFrozenTrackIds.begin(), impact.currentFrozenTrackIds.end());
        impact.currentFrozenTrackIds.erase(
            std::unique(impact.currentFrozenTrackIds.begin(), impact.currentFrozenTrackIds.end()),
            impact.currentFrozenTrackIds.end());
    }
    std::sort(result.devices.begin(), result.devices.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.deviceId < rhs.deviceId;
    });
    std::sort(result.tracks.begin(), result.tracks.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.trackId < rhs.trackId;
    });
    return result;
}

ExternalDependencyIds inspectDestructiveExternalDependencyChanges(
    const Project& before, const Project& after) {
    ExternalDependencyIds result;
    std::set<std::string, std::less<>> deviceIds;
    std::set<std::string, std::less<>> trackIds;
    const ExternalDependencyInspection inspection = inspectExternalDependencies(before);
    for (const ExternalDeviceImpact& impact : inspection.devices) {
        const Device* nextDevice = findDevice(after, impact.deviceId);
        const bool deviceRemoved = nextDevice == nullptr || !nextDevice->external.has_value();
        bool relationshipRemoved = false;
        for (const std::string& trackId : impact.trackIds) {
            const Track* nextTrack = findTrack(after, trackId);
            if (nextTrack == nullptr ||
                std::find(nextTrack->deviceIds.begin(), nextTrack->deviceIds.end(),
                          impact.deviceId) == nextTrack->deviceIds.end()) {
                trackIds.insert(trackId);
                relationshipRemoved = true;
            }
        }
        if (deviceRemoved || relationshipRemoved) deviceIds.insert(impact.deviceId);
    }
    result.deviceIds.assign(deviceIds.begin(), deviceIds.end());
    result.trackIds.assign(trackIds.begin(), trackIds.end());
    return result;
}

ExternalDependencyDiagnostic inspectExternalDependencyDiagnostic(
    const Project& project, std::string_view diagnostic) {
    return inspectExternalDependencyDiagnostic(inspectExternalDependencies(project), diagnostic);
}

ExternalDependencyDiagnostic inspectExternalDependencyDiagnostic(
    const ExternalDependencyInspection& inspection, std::string_view diagnostic) {
    ExternalDependencyDiagnostic result;
    const bool knownDiagnostic = knownUnresolvedExternalDiagnostic(diagnostic);
    const std::set<std::string, std::less<>> reportedDevices = quotedValues(diagnostic, "device '");
    const std::set<std::string, std::less<>> reportedTracks = quotedValues(diagnostic, "track '");
    const std::set<std::string, std::less<>> reportedAssets = quotedValues(diagnostic, "asset '");
    std::set<std::string, std::less<>> affectedDevices;
    std::set<std::string, std::less<>> affectedTracks;
    std::map<std::string, const ExternalTrackImpact*, std::less<>> tracksById;
    for (const ExternalTrackImpact& track : inspection.tracks)
        tracksById.emplace(track.trackId, &track);
    for (const ExternalDeviceImpact& impact : inspection.devices) {
        const bool namesDevice = reportedDevices.contains(impact.deviceId);
        for (const std::string& trackId : impact.trackIds) {
            const bool namesTrack = reportedTracks.contains(trackId);
            const auto track = tracksById.find(trackId);
            const bool namesFreezeAsset = track != tracksById.end() &&
                !track->second->freezeAssetId.empty() &&
                reportedAssets.contains(track->second->freezeAssetId);
            if (namesDevice || namesTrack || namesFreezeAsset) {
                affectedDevices.insert(impact.deviceId);
                if (namesDevice || namesTrack || namesFreezeAsset)
                    affectedTracks.insert(trackId);
            }
        }
        if (impact.trackIds.empty() && namesDevice) affectedDevices.insert(impact.deviceId);
    }
    if (affectedDevices.empty() && knownDiagnostic && reportedDevices.empty() &&
        reportedTracks.empty() && reportedAssets.empty()) {
        for (const ExternalDeviceImpact& impact : inspection.devices) {
            affectedDevices.insert(impact.deviceId);
            affectedTracks.insert(impact.trackIds.begin(), impact.trackIds.end());
        }
    }
    result.unresolved = knownDiagnostic || !affectedDevices.empty();
    result.affected.deviceIds.assign(affectedDevices.begin(), affectedDevices.end());
    result.affected.trackIds.assign(affectedTracks.begin(), affectedTracks.end());
    return result;
}

} // namespace divisi
