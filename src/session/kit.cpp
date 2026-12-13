#include "session_internal.hpp"
#include "assets_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/kit.hpp>
#include <divisi/media.hpp>

#include <chrono>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace divisi {
namespace {
using Json = nlohmann::json;

class TemporaryFile final {
public:
    explicit TemporaryFile(std::filesystem::path path) : path_(std::move(path)) {}
    ~TemporaryFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
private:
    std::filesystem::path path_;
};
} // namespace

SessionResult Session::instantiateBuiltInKit(const ClientContext& client,
                                             const BuiltInKitRequest& request) {
    using namespace session_detail;
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "built-in kit instantiation requires a trusted user"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot instantiate a kit in this branch"));
        if (request.kitId != "builtin.drop") return finish(failed("UNSUPPORTED_KIT", "unknown built-in kit ID"));
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "kit instantiation expected head is not the current branch head");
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
        const std::uint32_t sampleRate = before.sampleRate == 0 ? 48'000U : before.sampleRate;
        const std::uint64_t seed = request.seed == 0 ? kBuiltInKitDefaultSeed : request.seed;
        auto kit = makeBuiltInDropKit(seed, sampleRate);
        const auto cache = checkedCacheDirectory(impl_->repository->root());
        static std::atomic_uint64_t stagedSequence{0};
        std::vector<KitPadInfo> pads;
        pads.reserve(kit.sounds.size());
        std::vector<std::string> assetIds;
        assetIds.reserve(kit.sounds.size());
        for (const auto& sound : kit.allSounds()) {
            if (sound.pcm.empty() || sound.sampleRate == 0) {
                return finish(failed("ASSET_IMPORT_FAILED", "built-in kit produced an empty or invalid sound"));
            }
            const auto sequence = stagedSequence.fetch_add(1, std::memory_order_relaxed);
            const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto stagePath = cache / (".session-kit-" + std::to_string(nonce) + "-" +
                                             std::to_string(sequence) + ".wav");
            TemporaryFile temporary(stagePath);
            const auto written = write_wav(stagePath, sound.pcm, sound.sampleRate);
            if (!written) return finish(failed("ASSET_IMPORT_FAILED", written.error().message));
            const auto info = impl_->repository->importAsset(stagePath);
            if (!impl_->repository->verifyAsset(info.sha256)) {
                return finish(failed("ASSET_IMPORT_FAILED", "Journal did not verify generated kit audio"));
            }
            const AudioMetadata metadata{sound.sampleRate, 2,
                                         static_cast<std::uint64_t>(sound.pcm.size())};
            const Asset incoming = makeAsset({}, info.sha256, "audio/wav", metadata);
            std::string assetError;
            const std::string assetId = addOrReuseAsset(operationBase, incoming,
                [&] { return newUniqueId("asset"); }, &assetError);
            if (assetId.empty()) return finish(failed("ASSET_RELINK_REQUIRED", std::move(assetError)));
            assetIds.push_back(assetId);
            const auto slice = sound.suggestedSlice();
            KitPadInfo pad;
            pad.name = std::string(sound.name);
            pad.assetId = assetId;
            pad.key = sound.midiKey;
            pad.rootKey = sound.rootKey;
            pad.chokeGroup = sound.chokeGroup;
            pad.startFrame = slice.startFrame;
            pad.endFrame = slice.endFrame;
            pad.gain = static_cast<double>(slice.gain);
            pad.padId = newUniqueId("pad");
            pads.push_back(std::move(pad));
        }
        // Release generated PCM before the shared Media cache decodes managed WAVs.
        for (auto& sound : kit.sounds) std::vector<Stereo>().swap(sound.pcm);
        std::sort(assetIds.begin(), assetIds.end());
        assetIds.erase(std::unique(assetIds.begin(), assetIds.end()), assetIds.end());

        std::string trackId = request.trackId;
        Json ops = Json::array();
        if (trackId.empty()) {
            trackId = newUniqueId("track");
            ops.push_back({{"op", "track.create"}, {"track", {
                {"id", trackId}, {"name", "Built-in Drop Kit"}, {"kind", "instrument"},
                {"order", nextTrackOrder(operationBase)},
            }}});
        } else {
            const auto track = std::find_if(operationBase.tracks.begin(), operationBase.tracks.end(),
                [&](const Track& item) { return item.id == trackId; });
            if (track == operationBase.tracks.end()) return finish(failed("INVALID_EDIT", "built-in kit target track does not exist"));
            if (track->kind != TrackKind::instrument) return finish(failed("INVALID_EDIT", "built-in kits require an instrument track"));
        }
        const std::string deviceId = newUniqueId("device");
        ops.push_back({{"op", "device.create"}, {"device", {
            {"id", deviceId}, {"kind", "drums"}, {"seed", seed}, {"track_id", trackId},
        }}});
        for (const auto& pad : pads) {
            Json body{
                {"id", pad.padId}, {"key", pad.key}, {"asset_id", pad.assetId},
                {"name", pad.name},
                {"start_frame", pad.startFrame}, {"end_frame", pad.endFrame},
                {"root_key", pad.rootKey}, {"gain", pad.gain},
            };
            if (pad.chokeGroup != 0) body["choke_group"] = std::to_string(pad.chokeGroup);
            ops.push_back({{"op", "pad.create"}, {"device_id", deviceId}, {"pad", std::move(body)}});
        }
        auto applied = applyOperations(operationBase, ops);
        if (!applied.candidate.has_value() || !applied.issues.empty()) {
            return finish(failed("INVALID_EDIT", commandFailure(applied)));
        }
        Project candidate = std::move(applied.candidate.value());
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "built-in kit assets could not be decoded: " + assetLoadError));
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.trackId = trackId;
            result.deviceId = deviceId;
            result.assetIds = std::move(assetIds);
            result.padIds.reserve(pads.size());
            for (const auto& pad : pads) result.padIds.push_back(pad.padId);
            if (!result.assetIds.empty()) result.assetId = result.assetIds.front();
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_IMPORT_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}

} // namespace divisi
