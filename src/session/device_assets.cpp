#include "session_internal.hpp"
#include "assets_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/media.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>

namespace divisi {
namespace {
using Json = nlohmann::json;

[[nodiscard]] const Track* ownerTrack(const Project& project, std::string_view deviceId) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(), [&](const Track& track) {
        return std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) != track.deviceIds.end();
    });
    return found == project.tracks.end() ? nullptr : &*found;
}

[[nodiscard]] std::string sampleName(const std::filesystem::path& path) {
    std::string name = path.filename().string();
    if (name.empty()) name = "Sample";
    if (name.size() > 160) name.resize(160);
    return name;
}
} // namespace

SessionResult Session::importSamplerPad(const ClientContext& client,
                                        const SamplerPadImportRequest& request) {
    using namespace session_detail;
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "sampler import requires a trusted user-selected source path"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot import sampler audio into this branch"));
        if (request.sourcePath.empty()) return finish(failed("INVALID_REQUEST", "sampler source path is required"));
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "sampler import expected head is not the current branch head");
            stale.branch = branch;
            stale.revisionId = before.revisionId;
            return finish(std::move(stale));
        }
        Project operationBase = before;
        std::set<std::string, std::less<>> usedIds;
        collectIds(operationBase, usedIds);
        const auto newUniqueId = [this, &usedIds](std::string_view prefix) {
            for (std::size_t attempt = 0; attempt < 1'000'000; ++attempt) {
                auto id = impl_->newId(prefix);
                if (usedIds.insert(id).second) return id;
            }
            throw std::runtime_error("could not allocate a unique project object ID");
        };

        const auto info = impl_->repository->importAsset(request.sourcePath);
        if (!impl_->repository->verifyAsset(info.sha256)) {
            return finish(failed("ASSET_IMPORT_FAILED", "Journal did not verify the imported sampler source"));
        }
        const AudioMetadata metadata = decodeMetadata(info.path);
        const std::uint64_t endFrame = request.sourceEndFrame == 0 ? metadata.frames : request.sourceEndFrame;
        if (request.sourceStartFrame >= endFrame || endFrame > metadata.frames) {
            return finish(failed("INVALID_EDIT", "sampler source trim must be within original source frames"));
        }
        if (!std::isfinite(request.gain) || request.gain < 0.0) {
            return finish(failed("INVALID_EDIT", "sampler pad gain must be finite and non-negative"));
        }
        const Asset incoming = makeAsset({}, info.sha256, mediaTypeFor(request.sourcePath), metadata);
        std::string assetError;
        const std::string assetId = addOrReuseAsset(operationBase, incoming,
            [&] { return newUniqueId("asset"); }, &assetError);
        if (assetId.empty()) return finish(failed("ASSET_RELINK_REQUIRED", std::move(assetError)));

        Json ops = Json::array();
        std::string trackId = request.trackId;
        std::string deviceId = request.deviceId;
        if (!deviceId.empty()) {
            const auto device = std::find_if(operationBase.devices.begin(), operationBase.devices.end(),
                [&](const Device& item) { return item.id == deviceId; });
            if (device == operationBase.devices.end()) return finish(failed("NOT_FOUND", "sampler device ID does not exist"));
            if (device->kind != "sampler" && device->kind != "drums") {
                return finish(failed("INVALID_DEVICE_KIND", "sample pads require a sampler or drum rack device"));
            }
            const auto* owner = ownerTrack(operationBase, deviceId);
            if (!owner || owner->kind != TrackKind::instrument) {
                return finish(failed("INVALID_DEVICE_OWNER", "sampler device is not attached to an instrument track"));
            }
            if (!trackId.empty() && trackId != owner->id) {
                return finish(failed("INVALID_REQUEST", "requested track does not own the sampler device"));
            }
            trackId = owner->id;
        } else {
            if (request.deviceKind != "sampler" && request.deviceKind != "drums") {
                return finish(failed("INVALID_DEVICE_KIND", "new sample devices must be sampler or drums"));
            }
            if (trackId.empty()) {
                trackId = newUniqueId("track");
                ops.push_back({{"op", "track.create"}, {"track", {
                    {"id", trackId}, {"name", sourceTrackName(request.sourcePath, "Sampler")},
                    {"kind", "instrument"}, {"order", nextTrackOrder(operationBase)},
                }}});
            } else {
                const auto track = std::find_if(operationBase.tracks.begin(), operationBase.tracks.end(),
                    [&](const Track& item) { return item.id == trackId; });
                if (track == operationBase.tracks.end() || track->kind != TrackKind::instrument) {
                    return finish(failed("INVALID_EDIT", "sampler import target must be an instrument track"));
                }
            }
            deviceId = newUniqueId("device");
            ops.push_back({{"op", "device.create"}, {"device", {
                {"id", deviceId}, {"kind", request.deviceKind}, {"track_id", trackId},
            }}});
        }

        const std::string padId = newUniqueId("pad");
        Json pad{
            {"id", padId}, {"key", request.key}, {"name", sampleName(request.sourcePath)},
            {"asset_id", assetId}, {"start_frame", request.sourceStartFrame},
            {"end_frame", endFrame}, {"root_key", request.rootKey}, {"gain", request.gain},
        };
        if (!request.chokeGroup.empty()) pad["choke_group"] = request.chokeGroup;
        ops.push_back({{"op", "pad.create"}, {"device_id", deviceId}, {"pad", std::move(pad)}});
        auto applied = applyOperations(operationBase, ops);
        if (!applied.candidate.has_value() || !applied.issues.empty()) {
            return finish(failed("INVALID_EDIT", commandFailure(applied)));
        }
        Project candidate = std::move(applied.candidate.value());
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "sampler project assets could not be decoded: " + assetLoadError));
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.assetId = assetId;
            result.deviceId = deviceId;
            result.trackId = trackId;
            result.padIds = {padId};
            result.contentHash = info.sha256;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_IMPORT_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}

SessionResult Session::importWavetableAsset(const ClientContext& client,
                                            const WavetableImportRequest& request) {
    using namespace session_detail;
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "wavetable import requires a trusted user-selected source path"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot import wavetable data into this branch"));
        if (request.sourcePath.empty() || request.deviceId.empty()) {
            return finish(failed("INVALID_REQUEST", "wavetable source path and synth device ID are required"));
        }
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "wavetable import expected head is not the current branch head");
            stale.branch = branch;
            stale.revisionId = before.revisionId;
            return finish(std::move(stale));
        }
        const auto device = std::find_if(before.devices.begin(), before.devices.end(), [&](const Device& item) {
            return item.id == request.deviceId;
        });
        if (device == before.devices.end()) return finish(failed("NOT_FOUND", "synth device ID does not exist"));
        if (device->kind != "synth") return finish(failed("INVALID_DEVICE_KIND", "wavetable assets require a synth device"));
        if (device->assetIds.size() >= kSynthMaxWavetables) {
            return finish(failed("CAPACITY_EXCEEDED", "synth device already has the maximum wavetable slots"));
        }
        const std::size_t index = request.assetIndex.value_or(device->assetIds.size());
        if (index > device->assetIds.size() || index >= kSynthMaxWavetables) {
            return finish(failed("INVALID_EDIT", "wavetable asset index is outside the available ordered slots"));
        }

        const auto info = impl_->repository->importAsset(request.sourcePath);
        if (!impl_->repository->verifyAsset(info.sha256)) {
            return finish(failed("ASSET_IMPORT_FAILED", "Journal did not verify the imported wavetable source"));
        }
        const AudioMetadata metadata = decodeMetadata(info.path);
        const Asset incoming = makeAsset({}, info.sha256, mediaTypeFor(request.sourcePath), metadata);
        Project operationBase = before;
        std::set<std::string, std::less<>> usedIds;
        collectIds(operationBase, usedIds);
        const auto newUniqueId = [this, &usedIds](std::string_view prefix) {
            for (std::size_t attempt = 0; attempt < 1'000'000; ++attempt) {
                auto id = impl_->newId(prefix);
                if (usedIds.insert(id).second) return id;
            }
            throw std::runtime_error("could not allocate a unique project object ID");
        };
        std::string assetError;
        const std::string assetId = addOrReuseAsset(operationBase, incoming,
            [&] { return newUniqueId("asset"); }, &assetError);
        if (assetId.empty()) return finish(failed("ASSET_RELINK_REQUIRED", std::move(assetError)));
        const auto assetIt = std::find_if(device->assetIds.begin(), device->assetIds.end(), [&](const std::string& id) {
            return id == assetId;
        });
        if (assetIt != device->assetIds.end()) {
            const auto existingIndex = static_cast<std::size_t>(std::distance(device->assetIds.begin(), assetIt));
            SessionResult result;
            result.ok = true;
            result.branch = branch;
            result.revisionId = before.revisionId;
            result.assetId = assetId;
            result.deviceId = request.deviceId;
            result.contentHash = info.sha256;
            result.assetIndex = existingIndex;
            result.message = "wavetable asset is already bound to this synth";
            return finish(std::move(result));
        }
        Json ops = Json::array({{{"op", "device.asset.bind"}, {"device_id", request.deviceId},
                                  {"asset_id", assetId}, {"index", index}}});
        auto applied = applyOperations(operationBase, ops);
        if (!applied.candidate.has_value() || !applied.issues.empty()) {
            return finish(failed("INVALID_EDIT", commandFailure(applied)));
        }
        Project candidate = std::move(applied.candidate.value());
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "wavetable project assets could not be decoded: " + assetLoadError));
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.assetId = assetId;
            result.deviceId = request.deviceId;
            result.contentHash = info.sha256;
            result.assetIndex = index;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_IMPORT_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}

} // namespace divisi
