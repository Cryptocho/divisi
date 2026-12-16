#include <divisi/external.hpp>

#include <divisi/freeze.hpp>
#include <divisi/model.hpp>

#include <algorithm>
#include <exception>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace divisi {
namespace {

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
