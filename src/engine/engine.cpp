#include "engine_internal.hpp"

namespace divisi {
namespace {
struct GraphLifecycleCounters {
    std::mutex mutex;
    EngineGraphLifecycleSnapshot snapshot;
};

[[nodiscard]] GraphLifecycleCounters& graphLifecycleCounters() noexcept {
    static GraphLifecycleCounters counters;
    return counters;
}

[[nodiscard]] std::uint64_t recordGraphCreated() {
    GraphLifecycleCounters& counters = graphLifecycleCounters();
    const std::lock_guard lock(counters.mutex);
    ++counters.snapshot.liveGraphs;
    return ++counters.snapshot.totalCreated;
}

void recordGraphDestroyed() noexcept {
    GraphLifecycleCounters& counters = graphLifecycleCounters();
    const std::lock_guard lock(counters.mutex);
    if (counters.snapshot.liveGraphs != 0) --counters.snapshot.liveGraphs;
    ++counters.snapshot.totalDestroyed;
}

[[nodiscard]] constexpr bool liveEventLess(const LiveEvent& a, const LiveEvent& b) noexcept {
    return a.frame != b.frame ? a.frame < b.frame : a.order < b.order;
}

[[nodiscard]] bool isBuiltinDeviceKind(std::string_view kind) noexcept {
    if (kind == "synth" || kind == "modular" || kind == "sampler" || kind == "drums") return true;
    for (const EffectDescriptor& descriptor : effect_catalog())
        if (descriptor.deviceKind == kind) return true;
    return false;
}
[[nodiscard]] std::string boundedUtf8(std::string_view value, std::size_t maxBytes) {
    if (value.size() <= maxBytes) return std::string(value);
    std::size_t end = maxBytes;
    while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) --end;
    return std::string(value.substr(0, end));
}

[[nodiscard]] bool validateBuiltinAlgorithmVersions(const Project& project, std::string& error) {
    constexpr std::uint32_t kSynthV1 = 1;
    constexpr std::uint32_t kSynthV2 = 2;
    constexpr std::uint32_t kOtherSupportedVersion = 1;
    constexpr std::size_t kMaxReportedDevices = 8;
    constexpr std::size_t kMaxIdentityLength = 96;
    std::size_t affected = 0;
    std::size_t reported = 0;
    std::string details;
    for (const Device& device : project.devices) {
        if (!isBuiltinDeviceKind(device.kind)) continue;
        const bool synth = device.kind == "synth";
        const bool supported = synth
            ? (device.algorithmVersion == kSynthV1 || device.algorithmVersion == kSynthV2)
            : device.algorithmVersion == kOtherSupportedVersion;
        const std::string supportedVersions = synth ? "1 or 2"
            : std::to_string(kOtherSupportedVersion);
        if (supported) continue;
        ++affected;
        if (reported == kMaxReportedDevices) continue;
        if (reported != 0) details += "; ";
        details += "device '" + boundedUtf8(device.id, kMaxIdentityLength) + "' (kind '" +
                   boundedUtf8(device.kind, kMaxIdentityLength) + "') requested=" +
                   std::to_string(device.algorithmVersion) + " supported=" + supportedVersions;
        ++reported;
    }
    if (affected == 0) return true;
    if (affected > reported) details += "; and " + std::to_string(affected - reported) + " more affected device(s)";
    error = "unsupported_device_algorithm_version: " + details +
            ". Synth support is versions 1 and 2; other built-ins support version 1 only. "
            "upgrade/supply a supported algorithm version or replace the device(s).";
    return false;
}

[[nodiscard]] bool hasActiveChannelControls(const ChannelControlState& state) noexcept {
    for (const auto& channel : state.active)
        if (std::any_of(channel.begin(), channel.end(), [](bool active) { return active; })) return true;
    return false;
}

[[nodiscard]] bool sameTrackModel(const Track& left, const Track& right) noexcept {
    if (left.id != right.id || left.name != right.name || left.kind != right.kind ||
        left.order != right.order || left.enabled != right.enabled ||
        left.muted != right.muted || left.solo != right.solo ||
        left.outputId != right.outputId || left.deviceIds != right.deviceIds ||
        left.extensions.rawValues != right.extensions.rawValues ||
        left.faderDb != right.faderDb || left.pan != right.pan || left.color != right.color ||
        left.sends.size() != right.sends.size()) return false;
    for (std::size_t index = 0; index < left.sends.size(); ++index) {
        const Send& a = left.sends[index];
        const Send& b = right.sends[index];
        if (a.id != b.id || a.targetTrackId != b.targetTrackId ||
            a.gain != b.gain || a.preFader != b.preFader || a.sidechain != b.sidechain ||
            a.extensions.rawValues != b.extensions.rawValues) return false;
    }
    return true;
}

[[nodiscard]] bool sameDeviceModel(const Device& left, const Device& right) noexcept {
    return left.id == right.id && left.kind == right.kind &&
           left.algorithmVersion == right.algorithmVersion && left.seed == right.seed &&
           left.parameters == right.parameters && left.assetIds == right.assetIds &&
           left.extensions.rawValues == right.extensions.rawValues &&
           left.sidechainTrackId == right.sidechainTrackId &&
           left.sidechainPreFader == right.sidechainPreFader &&
           left.pads.empty() && right.pads.empty();
}

[[nodiscard]] bool sameTempoMap(const std::vector<TempoPoint>& left,
                                const std::vector<TempoPoint>& right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (!(left[index].at == right[index].at) || left[index].bpm != right[index].bpm ||
            left[index].extensions.rawValues != right[index].extensions.rawValues) return false;
    }
    return true;
}

[[nodiscard]] bool sameTimeSignatureMap(const std::vector<TimeSignaturePoint>& left,
                                        const std::vector<TimeSignaturePoint>& right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (!(left[index].at == right[index].at) ||
            left[index].numerator != right[index].numerator ||
            left[index].denominator != right[index].denominator ||
            left[index].extensions.rawValues != right[index].extensions.rawValues) return false;
    }
    return true;
}

} // namespace

Engine::Impl::Impl() : graphIdentity(recordGraphCreated()) {}
Engine::Impl::~Impl() { recordGraphDestroyed(); }

bool Engine::Impl::shouldProcessTrack(std::size_t trackIndex) const noexcept {
    if (trackIndex >= tracks.size() || !tracks[trackIndex].processingEnabled) return false;
    if (pdc) return trackIndex < pdc->tracks.size() && pdc->tracks[trackIndex].active;
    return !pdcPrunedRoutes || tracks[trackIndex].pdcRequired;
}

bool Engine::Impl::shouldProcessDevice(std::size_t deviceIndex) const noexcept {
    if (deviceIndex >= devices.size()) return false;
    const RuntimeDevice& device = devices[deviceIndex];
    if (!shouldProcessTrack(device.track)) return false;
    if (pdc) return deviceIndex < pdc->stages.size() && pdc->stages[deviceIndex].active;
    return !pdcPrunedRoutes ||
        device.chainPosition < tracks[device.track].pdcProcessCount;
}

bool Engine::Impl::shouldProcessPerformance(std::size_t trackIndex) const noexcept {
    if (!shouldProcessTrack(trackIndex)) return false;
    if (pdc)
        return trackIndex < pdc->tracks.size() &&
               pdc->tracks[trackIndex].hasPerformanceConsumer;
    for (const std::size_t deviceIndex : tracks[trackIndex].devices) {
        if (!shouldProcessDevice(deviceIndex)) continue;
        const RuntimeKind kind = devices[deviceIndex].kind;
        if (kind == RuntimeKind::synth || kind == RuntimeKind::modular ||
            kind == RuntimeKind::sampler || kind == RuntimeKind::drums)
            return true;
    }
    return false;
}

std::unique_ptr<Engine::Impl> Engine::Impl::create(const Project& source, EngineConfig requested,
                                                   const EngineCompileOptions& requestedOptions,
                                                   std::string& error, bool checkpointBuild) {
    try {
        if (!std::isfinite(requested.sampleRate) || requested.sampleRate < kMinSampleRate ||
            requested.sampleRate > kMaxSampleRate ||
            std::floor(requested.sampleRate) != requested.sampleRate ||
            requested.maxFrames == 0) {
            error = "invalid engine sample rate or maximum block size (sample rate must be an integer)";
            return {};
        }
        if (requested.controlEventCapacity == 0) {
            // Even a disabled producer needs one slot for the SPSC indices.
            requested.controlEventCapacity = 1;
        }
        if (requested.maxFrames > 1'048'576 || requested.controlEventCapacity > 65'536) {
            error = "engine block or control queue exceeds realtime bound";
            return {};
        }
        if (requested.performanceEventCapacity > 65'536) {
            error = "performance event capacity exceeds realtime bound";
            return {};
        }
        if (requested.faultEventCapacity > 65'536) {
            error = "fault event capacity exceeds realtime bound";
            return {};
        }
        if (!requestedOptions.probeSources.empty()) {
            if (requestedOptions.probeSources.size() > kMaxProbeSources ||
                requested.maxFrames > kMaxProbeBufferBytes / sizeof(ProbeSample)) {
                error = "probe request exceeds preallocated source or memory limit";
                return {};
            }
            const std::size_t bytesPerProbe =
                static_cast<std::size_t>(requested.maxFrames) * sizeof(ProbeSample);
            if (requestedOptions.probeSources.size() > kMaxProbeBufferBytes / bytesPerProbe) {
                error = "probe request exceeds preallocated source or memory limit";
                return {};
            }
        }
        auto impl = std::make_unique<Impl>();
        impl->config = requested;
        impl->performanceEvents.resize(requested.performanceEventCapacity);
        impl->livePerformanceVoices.reserve(kMaxLivePerformanceVoices);
        impl->faultQueue.resize(requested.faultEventCapacity);
        impl->project = source;
        impl->options.includeReferenceTracks = requestedOptions.includeReferenceTracks;
        impl->options.monitorOnly = requestedOptions.monitorOnly;
        impl->options.renderOriginalSources = requestedOptions.renderOriginalSources;
        impl->options.externalDevicePolicy = requestedOptions.externalDevicePolicy;
        impl->soloIds.reserve(requestedOptions.soloTrackIds.size());
        for (const std::string_view id : requestedOptions.soloTrackIds) impl->soloIds.emplace_back(id);
        impl->mutedIds.reserve(requestedOptions.mutedTrackIds.size());
        for (const std::string_view id : requestedOptions.mutedTrackIds) impl->mutedIds.emplace_back(id);
        impl->requestedTapIds.reserve(requestedOptions.requestedTapIds.size());
        for (const std::string_view id : requestedOptions.requestedTapIds)
            impl->requestedTapIds.emplace_back(id);
        impl->ignoreFrozenProgramEndTrackIds.reserve(
            requestedOptions.ignoreFrozenProgramEndTrackIds.size());
        for (const std::string_view id : requestedOptions.ignoreFrozenProgramEndTrackIds)
            impl->ignoreFrozenProgramEndTrackIds.emplace_back(id);
        impl->probeSourceIds.reserve(requestedOptions.probeSources.size());
        for (const std::string_view id : requestedOptions.probeSources)
            impl->probeSourceIds.emplace_back(id);
        impl->assetIds.reserve(requestedOptions.assets.size());
        impl->assetViews.reserve(requestedOptions.assets.size());
        for (const AudioAssetView& asset : requestedOptions.assets) {
            if (asset.assetId.empty() || (asset.frames != 0 && asset.samples == nullptr) || asset.sampleRate == 0) {
                error = "invalid decoded audio asset view";
                return {};
            }
            impl->assetIds.emplace_back(asset.assetId);
            AudioAssetView ownedView{impl->assetIds.back(), asset.samples, asset.frames, asset.sampleRate};
            impl->assetViews.push_back(ownedView);
            if (!impl->assets.emplace(impl->assetIds.back(), ownedView).second) {
                error = "duplicate decoded audio asset ID: " + impl->assetIds.back();
                return {};
            }
        }
        impl->options.includeReferenceTracks = requestedOptions.includeReferenceTracks;
        impl->options.assets = {};
        impl->options.soloTrackIds = {};
        impl->options.mutedTrackIds = {};
        impl->options.requestedTapIds = {};
        const ValidationResult validation = validate(source);
        if (!validation.ok()) {
            const ValidationIssue& issue = validation.issues.front();
            error = issue.path + ": " + issue.message;
            return {};
        }
        if (!validateBuiltinAlgorithmVersions(source, error)) return {};
        const auto renderRate = static_cast<std::uint32_t>(requested.sampleRate);
        impl->clock = std::make_unique<TimelineClock>(source, renderRate);
        if (!impl->build(error)) return {};
        impl->preparingCheckpoint = checkpointBuild;
        if (impl->pdc && !checkpointBuild && !impl->options.monitorOnly) {
            impl->renderDiscard(impl->pdc->latency);
            impl->lastTapFrames = 0;
        }
        return impl;
    } catch (const std::exception& exception) {
        error = exception.what();
        return {};
    } catch (...) {
        error = "unknown exception while compiling engine graph";
        return {};
    }
}

EnginePerformanceStateMetadata Engine::Impl::performanceStateMetadata() const {
    EnginePerformanceStateMetadata metadata;
    metadata.graphIdentity = graphIdentity;
    metadata.latencyFrames = pdc ? pdc->latency : 0;
    metadata.sampleRate = static_cast<std::uint32_t>(std::llround(config.sampleRate));
    metadata.seed = config.seed;
    metadata.trackIds.reserve(tracks.size());
    metadata.trackKinds.reserve(tracks.size());
    metadata.tracks.reserve(tracks.size());
    metadata.tempoMap = project.tempoMap;
    metadata.timeSignatureMap = project.timeSignatureMap;
    for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        const RuntimeTrack& track = tracks[trackIndex];
        metadata.trackIds.push_back(track.model.id);
        metadata.trackKinds.push_back(track.model.kind);
        const std::uint8_t flags = trackIndex < trackTransferFlags.size()
            ? trackTransferFlags[trackIndex] : 0;
        metadata.tracks.push_back({
            track.model,
            (flags & kTransferTrackHasSmallState) != 0,
            (flags & kTransferTrackHasUnsupportedState) != 0,
            (flags & kTransferTrackSmallStateEligible) != 0,
        });
    }
    metadata.devices.reserve(devices.size());
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        const RuntimeDevice& runtime = devices[deviceIndex];
        const auto model = std::find_if(project.devices.begin(), project.devices.end(),
            [&](const Device& device) { return device.id == runtime.id; });
        if (model == project.devices.end()) continue;
        EnginePerformanceStateDeviceMetadata deviceMetadata;
        deviceMetadata.trackIndex = runtime.track;
        deviceMetadata.deviceIndex = deviceIndex;
        deviceMetadata.model = *model;
        deviceMetadata.assets.reserve(model->assetIds.size());
        for (const std::string& assetId : model->assetIds) {
            const auto assetModel = std::find_if(project.assets.begin(), project.assets.end(),
                [&](const Asset& candidate) { return candidate.id == assetId; });
            const auto assetView = assets.find(assetId);
            if (assetModel == project.assets.end() || assetView == assets.end()) continue;
            deviceMetadata.assets.push_back({assetId, assetModel->contentHash,
                                             assetView->second.sampleRate, assetView->second.frames});
        }
        metadata.devices.push_back(std::move(deviceMetadata));
    }
    return metadata;
}

bool Engine::Impl::prepareLivePerformanceTransferFrom(
    const EnginePerformanceStateMetadata& source) {
    liveTransferPlan = LiveTransferPlan{};
    if (pdc || source.latencyFrames != 0 || hasFreezeBindings ||
        std::any_of(source.tracks.begin(), source.tracks.end(), [](const auto& track) {
            return track.model.preFaderFreeze.has_value();
        })) return false;
    LiveTransferPlan plan;
    if (source.graphIdentity == 0 || source.sampleRate !=
        static_cast<std::uint32_t>(std::llround(config.sampleRate)) ||
        source.trackIds.size() != source.trackKinds.size() ||
        source.trackIds.size() != source.tracks.size()) return false;
    plan.sourceGraphIdentity = source.graphIdentity;
    plan.sourceSampleRate = source.sampleRate;
    plan.sourceSeed = source.seed;
    plan.sourceTrackToTarget.assign(source.trackIds.size(), kInvalid);
    plan.sourceDeviceToTarget.assign(source.devices.size(), kInvalid);
    plan.tracks.resize(source.trackIds.size());
    std::vector<std::uint8_t> seenDevices(source.devices.size(), 0);
    const bool sameTempo = sameTempoMap(source.tempoMap, project.tempoMap) &&
                           sameTimeSignatureMap(source.timeSignatureMap, project.timeSignatureMap);
    const auto sameControllerInstrumentRouting =
        [&](std::size_t sourceTrack, std::size_t targetTrack) {
            std::vector<std::pair<std::string, std::string>> sourceRouting;
            for (const std::string& deviceId : source.tracks[sourceTrack].model.deviceIds) {
                const auto sourceDevice = std::find_if(source.devices.begin(), source.devices.end(),
                    [&](const EnginePerformanceStateDeviceMetadata& device) {
                        return device.trackIndex == sourceTrack && device.model.id == deviceId;
                    });
                if (sourceDevice == source.devices.end()) return false;
                const std::string& kind = sourceDevice->model.kind;
                if (kind == "synth" || kind == "modular" || kind == "sampler" || kind == "drums")
                    sourceRouting.emplace_back(deviceId, kind);
            }
            std::vector<std::pair<std::string, std::string>> targetRouting;
            for (const std::size_t deviceIndex : tracks[targetTrack].devices) {
                if (deviceIndex >= devices.size()) return false;
                const RuntimeDevice& device = devices[deviceIndex];
                if (device.kind == RuntimeKind::synth || device.kind == RuntimeKind::modular ||
                    device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums)
                    targetRouting.emplace_back(device.id, device.kindName);
            }
            return sourceRouting == targetRouting;
        };


    for (std::size_t sourceTrack = 0; sourceTrack < source.trackIds.size(); ++sourceTrack) {
        const EnginePerformanceStateTrackMetadata& sourceTrackMetadata = source.tracks[sourceTrack];
        if (sourceTrackMetadata.model.id != source.trackIds[sourceTrack] ||
            sourceTrackMetadata.model.kind != source.trackKinds[sourceTrack]) return false;
        LiveTransferTrackPlan& trackPlan = plan.tracks[sourceTrack];
        trackPlan.sourceTrack = sourceTrack;
        trackPlan.sourceFlags = static_cast<std::uint8_t>(
            (sourceTrackMetadata.hasSmallStateEffect ? kTransferTrackHasSmallState : 0U) |
            (sourceTrackMetadata.hasUnsupportedStatefulEffect ? kTransferTrackHasUnsupportedState : 0U));
        for (std::size_t targetTrack = 0; targetTrack < tracks.size(); ++targetTrack) {
            if (tracks[targetTrack].model.id == source.trackIds[sourceTrack] &&
                tracks[targetTrack].model.kind == source.trackKinds[sourceTrack]) {
                plan.sourceTrackToTarget[sourceTrack] = targetTrack;
                trackPlan.targetTrack = targetTrack;
                trackPlan.channelControlsCompatible =
                    sameControllerInstrumentRouting(sourceTrack, targetTrack);
                const std::uint8_t targetFlags = trackTransferFlags[targetTrack];
                const bool targetHasSmall = (targetFlags & kTransferTrackHasSmallState) != 0;
                const bool targetHasUnsupported =
                    (targetFlags & kTransferTrackHasUnsupportedState) != 0;
                const bool targetEligible =
                    (targetFlags & kTransferTrackSmallStateEligible) != 0;
                const bool sourceEligible = sourceTrackMetadata.smallStateTransferEligible &&
                    sourceTrackMetadata.hasSmallStateEffect &&
                    !sourceTrackMetadata.hasUnsupportedStatefulEffect;
                const bool compatible = sameTempo && sourceEligible && targetEligible &&
                    targetHasSmall && !targetHasUnsupported &&
                    sameTrackModel(sourceTrackMetadata.model, tracks[targetTrack].model);
                trackPlan.smallStateCompatible = compatible;
                if (targetHasUnsupported) trackPlan.sourceFlags |= kTransferTrackHasUnsupportedState;
                if (targetHasSmall) trackPlan.sourceFlags |= kTransferTrackHasSmallState;
                break;
            }
        }
    }

    auto assetsMatch = [&](const EnginePerformanceStateDeviceMetadata& sourceDevice,
                           const Device& targetModel) {
        if (sourceDevice.assets.size() != sourceDevice.model.assetIds.size()) return false;
        for (std::size_t assetIndex = 0; assetIndex < sourceDevice.model.assetIds.size(); ++assetIndex) {
            const std::string& assetId = sourceDevice.model.assetIds[assetIndex];
            const EnginePerformanceStateAssetMetadata& sourceAsset = sourceDevice.assets[assetIndex];
            const auto targetAssetModel = std::find_if(project.assets.begin(), project.assets.end(),
                [&](const Asset& asset) { return asset.id == assetId; });
            const auto targetAssetView = assets.find(assetId);
            if (sourceAsset.id != assetId || sourceAsset.contentHash.empty() ||
                targetAssetModel == project.assets.end() || targetAssetModel->contentHash.empty() ||
                targetAssetView == assets.end() ||
                targetAssetModel->contentHash != sourceAsset.contentHash ||
                targetAssetView->second.sampleRate != sourceAsset.sampleRate ||
                targetAssetView->second.frames != sourceAsset.frames) return false;
        }
        return targetModel.assetIds == sourceDevice.model.assetIds;
    };

    for (const EnginePerformanceStateDeviceMetadata& sourceDevice : source.devices) {
        if (sourceDevice.deviceIndex >= plan.sourceDeviceToTarget.size() ||
            sourceDevice.trackIndex >= plan.sourceTrackToTarget.size() ||
            seenDevices[sourceDevice.deviceIndex] != 0) return false;
        seenDevices[sourceDevice.deviceIndex] = 1;
        LiveTransferTrackPlan& trackPlan = plan.tracks[sourceDevice.trackIndex];
        const bool synth = sourceDevice.model.kind == "synth";
        const bool modular = sourceDevice.model.kind == "modular";
        const bool smallState = sourceDevice.model.kind == "filter" ||
                                sourceDevice.model.kind == "envelope";
        if (synth) trackPlan.sourceSynthDevices.push_back(sourceDevice.deviceIndex);
        if (modular) trackPlan.sourceModularDevices.push_back(sourceDevice.deviceIndex);
        if (smallState) ++trackPlan.sourceSmallStateDeviceCount;
        else if (!modular && (sourceDevice.model.kind == "sampler" ||
                              sourceDevice.model.kind == "drums"))
            trackPlan.hasUntransferableInstrument = true;

        if (!synth && !modular && !(smallState && trackPlan.smallStateCompatible)) continue;
        const std::size_t targetTrack = plan.sourceTrackToTarget[sourceDevice.trackIndex];
        if (targetTrack == kInvalid) continue;
        std::size_t targetDeviceIndex = kInvalid;
        for (std::size_t index = 0; index < devices.size(); ++index) {
            if (devices[index].id == sourceDevice.model.id && devices[index].track == targetTrack &&
                ((synth && devices[index].kind == RuntimeKind::synth) ||
                 (modular && devices[index].kind == RuntimeKind::modular) ||
                 (sourceDevice.model.kind == "filter" && devices[index].kind == RuntimeKind::filter) ||
                 (sourceDevice.model.kind == "envelope" && devices[index].kind == RuntimeKind::envelope))) {
                targetDeviceIndex = index;
                break;
            }
        }
        if (targetDeviceIndex == kInvalid) {
            if (modular) trackPlan.hasUntransferableInstrument = true;
            continue;
        }
        const auto targetModel = std::find_if(project.devices.begin(), project.devices.end(),
            [&](const Device& device) { return device.id == sourceDevice.model.id; });
        if (targetModel == project.devices.end() ||
            !sameDeviceModel(sourceDevice.model, *targetModel) ||
            !assetsMatch(sourceDevice, *targetModel)) {
            if (modular) trackPlan.hasUntransferableInstrument = true;
            continue;
        }
        if (modular) {
            const auto* state = std::get_if<ModularState>(&devices[targetDeviceIndex].state);
            if (state == nullptr || !state->renderer) {
                trackPlan.hasUntransferableInstrument = true;
                continue;
            }
            plan.sourceDeviceToTarget[sourceDevice.deviceIndex] = targetDeviceIndex;
            continue;
        }
        if (synth && sourceDevice.model.seed == 0 && source.seed != config.seed) continue;
        if (synth) {
            plan.sourceDeviceToTarget[sourceDevice.deviceIndex] = targetDeviceIndex;
        } else {
            trackPlan.smallStatePairs.push_back({sourceDevice.deviceIndex, targetDeviceIndex});
        }
    }
    if (std::any_of(seenDevices.begin(), seenDevices.end(),
                    [](std::uint8_t seen) { return seen == 0; })) return false;
    for (std::size_t trackIndex = 0; trackIndex < plan.tracks.size(); ++trackIndex) {
        LiveTransferTrackPlan& trackPlan = plan.tracks[trackIndex];
        if (trackPlan.smallStateCompatible &&
            trackPlan.smallStatePairs.size() != trackPlan.sourceSmallStateDeviceCount) {
            trackPlan.smallStateCompatible = false;
            trackPlan.smallStatePairs.clear();
        }
    }
    plan.prepared = true;
    liveTransferPlan = std::move(plan);
    return true;
}
bool Engine::Impl::canApplyLivePerformanceTransferFrom(const Impl& source) const noexcept {
    if (pdc || source.pdc || hasFreezeBindings || source.hasFreezeBindings) return false;
    const LiveTransferPlan& plan = liveTransferPlan;
    if (&source == this || !plan.prepared || source.graphIdentity != plan.sourceGraphIdentity ||
        static_cast<std::uint32_t>(std::llround(source.config.sampleRate)) != plan.sourceSampleRate ||
        source.config.seed != plan.sourceSeed ||
        plan.sourceTrackToTarget.size() != source.tracks.size() ||
        plan.sourceDeviceToTarget.size() != source.devices.size() ||
        plan.tracks.size() != source.tracks.size()) return false;
    const std::uint64_t sourceFrame = source.publishedMonotonic.load(std::memory_order_acquire);
    if (plan.applied) return sourceFrame == plan.appliedSourceFrame;

    for (const LivePerformanceVoice& voice : livePerformanceVoices)
        if (voice.active) return false;
    for (const RuntimeTrack& track : tracks)
        if (std::any_of(track.performanceSustain.begin(), track.performanceSustain.end(),
                        [](bool down) { return down; })) return false;

    std::size_t activeTokenCount = 0;
    for (const LivePerformanceVoice& voice : source.livePerformanceVoices) {
        if (!voice.active) continue;
        if (voice.track >= plan.tracks.size() ||
            plan.sourceTrackToTarget[voice.track] == kInvalid) return false;
        if (!shouldProcessPerformance(plan.sourceTrackToTarget[voice.track])) continue;
        ++activeTokenCount;
        const LiveTransferTrackPlan& trackPlan = plan.tracks[voice.track];
        if (trackPlan.hasUntransferableInstrument ||
            (trackPlan.sourceFlags & kTransferTrackHasUnsupportedState) != 0 ||
            ((trackPlan.sourceFlags & kTransferTrackHasSmallState) != 0 &&
             !trackPlan.smallStateCompatible)) return false;
        for (const std::size_t sourceDevice : trackPlan.sourceSynthDevices)
            if (sourceDevice >= plan.sourceDeviceToTarget.size() ||
                plan.sourceDeviceToTarget[sourceDevice] == kInvalid) return false;
    }
    if (activeTokenCount > livePerformanceVoices.capacity()) return false;

    auto trackHasActiveToken = [&](std::size_t trackIndex) noexcept {
        return std::any_of(source.livePerformanceVoices.begin(), source.livePerformanceVoices.end(),
            [trackIndex](const LivePerformanceVoice& voice) {
                return voice.active && voice.track == trackIndex;
            });
    };

    for (const LiveTransferTrackPlan& trackPlan : plan.tracks) {
        const std::size_t sourceTrackIndex = trackPlan.sourceTrack;
        if (sourceTrackIndex >= source.tracks.size()) return false;
        if (trackPlan.targetTrack != kInvalid &&
            !shouldProcessPerformance(trackPlan.targetTrack)) continue;
        const RuntimeTrack& sourceTrack = source.tracks[sourceTrackIndex];
        for (const std::size_t deviceIndex : sourceTrack.devices) {
            if (deviceIndex >= source.devices.size()) return false;
            const RuntimeDevice& device = source.devices[deviceIndex];
            if (device.kind == RuntimeKind::modular) {
                const auto* state = std::get_if<ModularState>(&device.state);
                if (state != nullptr && state->renderer && state->renderer->active_voices() != 0)
                    return false;
            }
        }
        const bool sustainDown = std::any_of(sourceTrack.performanceSustain.begin(),
            sourceTrack.performanceSustain.end(), [](bool down) { return down; });
        const bool hasActiveToken = trackHasActiveToken(sourceTrackIndex);
        if (!sustainDown && !hasActiveToken) continue;
        if (trackPlan.targetTrack == kInvalid || trackPlan.hasUntransferableInstrument ||
            (trackPlan.sourceFlags & kTransferTrackHasUnsupportedState) != 0 ||
            ((trackPlan.sourceFlags & kTransferTrackHasSmallState) != 0 &&
             !trackPlan.smallStateCompatible)) return false;
        if (sustainDown && !trackPlan.sourceModularDevices.empty()) {
            if (!trackPlan.channelControlsCompatible) return false;
            for (const std::size_t sourceDeviceIndex : trackPlan.sourceModularDevices) {
                if (sourceDeviceIndex >= plan.sourceDeviceToTarget.size()) return false;
                const std::size_t targetDeviceIndex = plan.sourceDeviceToTarget[sourceDeviceIndex];
                if (targetDeviceIndex == kInvalid || targetDeviceIndex >= devices.size()) return false;
                const auto* targetState = std::get_if<ModularState>(&devices[targetDeviceIndex].state);
                if (targetState == nullptr || !targetState->renderer ||
                    targetState->renderer->active_voices() != 0) return false;
            }
        }
        for (const std::size_t sourceDevice : trackPlan.sourceSynthDevices)
            if (sourceDevice >= plan.sourceDeviceToTarget.size() ||
                plan.sourceDeviceToTarget[sourceDevice] == kInvalid) return false;
    }

    for (const LiveTransferTrackPlan& trackPlan : plan.tracks) {
        if (trackPlan.targetTrack == kInvalid ||
            !shouldProcessPerformance(trackPlan.targetTrack))
            continue; // Unmapped or disabled-route tails are discarded.
        const std::size_t sourceTrackIndex = trackPlan.sourceTrack;
        if (sourceTrackIndex >= source.tracks.size()) return false;
        const RuntimeTrack& sourceTrack = source.tracks[sourceTrackIndex];
        const bool sustainDown = std::any_of(sourceTrack.performanceSustain.begin(),
            sourceTrack.performanceSustain.end(), [](bool down) { return down; });
        const bool hasActiveToken = trackHasActiveToken(sourceTrackIndex);
        bool hasPerformanceVoice = false;
        for (const std::size_t sourceDeviceIndex : trackPlan.sourceSynthDevices) {
            if (sourceDeviceIndex >= source.devices.size()) return false;
            const RuntimeDevice& sourceDevice = source.devices[sourceDeviceIndex];
            const auto* sourceSynth = std::get_if<Synthesizer>(&sourceDevice.state);
            if (sourceSynth == nullptr) return false;
            bool deviceHasPerformanceVoice = false;
            for (std::size_t voiceIndex = 0; voiceIndex < sourceSynth->maxVoices(); ++voiceIndex) {
                const SynthVoiceInfo voice = sourceSynth->inspectVoice(voiceIndex);
                if (voice.active && (voice.token & kPerformanceTokenBit) != 0) {
                    deviceHasPerformanceVoice = true;
                    break;
                }
            }
            if (!deviceHasPerformanceVoice) continue;
            hasPerformanceVoice = true;
            const std::size_t targetDeviceIndex = plan.sourceDeviceToTarget[sourceDeviceIndex];
            if (targetDeviceIndex == kInvalid) {
                if (hasActiveToken || sustainDown) return false;
                continue;
            }
            if (targetDeviceIndex >= devices.size()) return false;
            const RuntimeDevice& targetDevice = devices[targetDeviceIndex];
            const auto* targetSynth = std::get_if<Synthesizer>(&targetDevice.state);
            if (targetSynth == nullptr || sourceDevice.kind != RuntimeKind::synth ||
                targetDevice.kind != RuntimeKind::synth) return false;
            if (!targetSynth->can_copy_performance_voices_from(
                    *sourceSynth, kPerformanceTokenBit, kPerformanceTokenBit)) {
                const SynthParameters sourceParameters = sourceSynth->parameters();
                const SynthParameters targetParameters = targetSynth->parameters();
                const bool compatiblePolyphonicTail =
                    sourceParameters.playMode == SynthPlayMode::polyphonic &&
                    targetParameters.playMode == SynthPlayMode::polyphonic;
                if (hasActiveToken || sustainDown || compatiblePolyphonicTail) return false;
                // Released-only mono/legato tails cannot be cloned; they do not pin adoption.
            }
        }

        const bool hasLiveState = sustainDown || hasActiveToken || hasPerformanceVoice;
        if (!hasLiveState) continue;
        if ((trackPlan.sourceFlags & kTransferTrackHasUnsupportedState) != 0) return false;
        if ((trackPlan.sourceFlags & kTransferTrackHasSmallState) == 0) continue;
        if (!trackPlan.smallStateCompatible ||
            trackPlan.smallStatePairs.size() != trackPlan.sourceSmallStateDeviceCount) return false;
        if (timelineFrame != source.timelineFrame || loopActive || source.loopActive ||
            monitorClockActive || source.monitorClockActive || stopped || source.stopped ||
            currentBpm != source.currentBpm ||
            currentQuarterPosition != source.currentQuarterPosition) return false;
        for (const LiveTransferDevicePair& pair : trackPlan.smallStatePairs) {
            if (pair.source >= source.devices.size() || pair.target >= devices.size()) return false;
            const RuntimeDevice& sourceDevice = source.devices[pair.source];
            const RuntimeDevice& targetDevice = devices[pair.target];
            if (sourceDevice.kind != targetDevice.kind ||
                (sourceDevice.kind != RuntimeKind::filter &&
                 sourceDevice.kind != RuntimeKind::envelope)) return false;
            if (sourceDevice.kind == RuntimeKind::filter &&
                (std::get_if<Filter>(&sourceDevice.state) == nullptr ||
                 std::get_if<Filter>(&targetDevice.state) == nullptr)) return false;
            if (sourceDevice.kind == RuntimeKind::envelope &&
                (std::get_if<EnvelopeFollower>(&sourceDevice.state) == nullptr ||
                 std::get_if<EnvelopeFollower>(&targetDevice.state) == nullptr)) return false;
        }
    }
    return true;
}

bool Engine::Impl::applyLivePerformanceTransferFrom(const Impl& source) noexcept {
    if (!canApplyLivePerformanceTransferFrom(source)) return false;
    LiveTransferPlan& plan = liveTransferPlan;
    if (plan.applied) return true;
    const std::uint64_t sourceFrame = source.publishedMonotonic.load(std::memory_order_acquire);

    auto trackHasActiveToken = [&](std::size_t trackIndex) noexcept {
        return std::any_of(source.livePerformanceVoices.begin(), source.livePerformanceVoices.end(),
            [trackIndex](const LivePerformanceVoice& voice) {
                return voice.active && voice.track == trackIndex;
            });
    };
    for (const LiveTransferTrackPlan& trackPlan : plan.tracks) {
        if (trackPlan.targetTrack == kInvalid ||
            !shouldProcessTrack(trackPlan.targetTrack)) continue;
        const std::size_t sourceTrackIndex = trackPlan.sourceTrack;
        const RuntimeTrack& sourceTrack = source.tracks[sourceTrackIndex];
        tracks[trackPlan.targetTrack].smoothedFaderDb = sourceTrack.smoothedFaderDb;
        if (!shouldProcessPerformance(trackPlan.targetTrack)) continue;
        const bool sustainDown = std::any_of(sourceTrack.performanceSustain.begin(),
            sourceTrack.performanceSustain.end(), [](bool down) { return down; });
        const bool hasActiveToken = trackHasActiveToken(sourceTrackIndex);
        bool hasPerformanceVoice = false;
        for (const std::size_t sourceDeviceIndex : trackPlan.sourceSynthDevices) {
            if (sourceDeviceIndex >= plan.sourceDeviceToTarget.size()) continue;
            const std::size_t targetDeviceIndex =
                plan.sourceDeviceToTarget[sourceDeviceIndex];
            if (targetDeviceIndex == kInvalid ||
                !shouldProcessDevice(targetDeviceIndex)) continue;
            const RuntimeDevice& sourceDevice = source.devices[sourceDeviceIndex];
            const auto* sourceSynth = std::get_if<Synthesizer>(&sourceDevice.state);
            if (sourceSynth == nullptr) continue;
            bool deviceHasPerformanceVoice = false;
            for (std::size_t voiceIndex = 0; voiceIndex < sourceSynth->maxVoices(); ++voiceIndex) {
                const SynthVoiceInfo voice = sourceSynth->inspectVoice(voiceIndex);
                if (voice.active && (voice.token & kPerformanceTokenBit) != 0) {
                    deviceHasPerformanceVoice = true;
                    break;
                }
            }
            if (!deviceHasPerformanceVoice) continue;
            hasPerformanceVoice = true;
            const auto* sourceSynthNode = std::get_if<Synthesizer>(&sourceDevice.state);
            auto* targetSynthNode = std::get_if<Synthesizer>(&devices[targetDeviceIndex].state);
            if (sourceSynthNode != nullptr && targetSynthNode != nullptr)
                (void)targetSynthNode->copy_performance_voices_from(
                    *sourceSynthNode, kPerformanceTokenBit, kPerformanceTokenBit);
        }
        if (shouldProcessPerformance(trackPlan.targetTrack) &&
            trackPlan.channelControlsCompatible &&
            hasActiveChannelControls(sourceTrack.performanceControls))
            restoreChannelControlBank(trackPlan.targetTrack, true, sourceTrack.performanceControls);
        else
            resetChannelControlBank(trackPlan.targetTrack, true);
        const bool hasLiveState = sustainDown || hasActiveToken || hasPerformanceVoice;
        if (!hasLiveState || !trackPlan.smallStateCompatible) continue;
        for (const LiveTransferDevicePair& pair : trackPlan.smallStatePairs) {
            const RuntimeDevice& sourceDevice = source.devices[pair.source];
            RuntimeDevice& targetDevice = devices[pair.target];
            if (sourceDevice.kind == RuntimeKind::filter) {
                const auto* sourceFilter = std::get_if<Filter>(&sourceDevice.state);
                auto* targetFilter = std::get_if<Filter>(&targetDevice.state);
                if (sourceFilter == nullptr || targetFilter == nullptr) continue;
                targetFilter->copy_state_from(*sourceFilter);
                for (const std::uint32_t parameterIndex : targetDevice.parameters) {
                    if (parameterIndex >= parameters.size()) continue;
                    const RuntimeParameter& parameter = parameters[parameterIndex];
                    if (parameter.kind != ParamKind::effect || parameter.readOnly) continue;
                    const double value = isFinite(parameter.lastApplied)
                        ? parameter.lastApplied
                        : (isFinite(parameter.smoothedValue) ? parameter.smoothedValue
                                                            : parameter.initialValue);
                    (void)targetFilter->set_parameter(parameter.effectParameter,
                                                       static_cast<float>(value));
                }
            } else if (sourceDevice.kind == RuntimeKind::envelope) {
                const auto* sourceEnvelope = std::get_if<EnvelopeFollower>(&sourceDevice.state);
                auto* targetEnvelope = std::get_if<EnvelopeFollower>(&targetDevice.state);
                if (sourceEnvelope == nullptr || targetEnvelope == nullptr) continue;
                targetEnvelope->copy_state_from(*sourceEnvelope);
                for (const std::uint32_t parameterIndex : targetDevice.parameters) {
                    if (parameterIndex >= parameters.size()) continue;
                    const RuntimeParameter& parameter = parameters[parameterIndex];
                    if (parameter.kind != ParamKind::effect || parameter.readOnly) continue;
                    const double value = isFinite(parameter.lastApplied)
                        ? parameter.lastApplied
                        : (isFinite(parameter.smoothedValue) ? parameter.smoothedValue
                                                            : parameter.initialValue);
                    (void)targetEnvelope->set_parameter(parameter.effectParameter,
                                                         static_cast<float>(value));
                }
            }
        }
    }

    for (std::size_t sourceTrackIndex = 0; sourceTrackIndex < plan.sourceTrackToTarget.size();
         ++sourceTrackIndex) {
        const std::size_t targetTrackIndex = plan.sourceTrackToTarget[sourceTrackIndex];
        if (targetTrackIndex == kInvalid ||
            !shouldProcessPerformance(targetTrackIndex)) continue;
        tracks[targetTrackIndex].performanceSustain =
            source.tracks[sourceTrackIndex].performanceSustain;
        tracks[targetTrackIndex].performanceSustainBySource =
            source.tracks[sourceTrackIndex].performanceSustainBySource;
        const LiveTransferTrackPlan& trackPlan = plan.tracks[sourceTrackIndex];
        if (trackPlan.channelControlsCompatible && !trackPlan.sourceModularDevices.empty()) {
            for (const std::size_t deviceIndex : tracks[targetTrackIndex].devices) {
                if (deviceIndex >= devices.size() ||
                    devices[deviceIndex].kind != RuntimeKind::modular) continue;
                for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                    queueModularPedalState(
                        deviceIndex, channel,
                        source.tracks[sourceTrackIndex].performanceSustainBySource[channel]);
                }
            }
        }
    }
    livePerformanceVoices.clear();
    for (const LivePerformanceVoice& voice : source.livePerformanceVoices) {
        if (!voice.active) continue;
        const std::size_t targetTrack = plan.sourceTrackToTarget[voice.track];
        if (targetTrack == kInvalid || !shouldProcessPerformance(targetTrack)) continue;
        livePerformanceVoices.push_back({targetTrack, voice.token, voice.channel, voice.pitch,
                                         voice.velocity, voice.releasePending, true,
                                         voice.sourceSlot});
    }
    performanceCompactionPending = false;
    plan.applied = true;
    plan.appliedSourceFrame = sourceFrame;
    return true;
}



void Engine::Impl::rebindWavetables(RuntimeDevice& runtime) noexcept {
    if (runtime.kind != RuntimeKind::synth || runtime.wavetables.empty()) return;
    auto* synth = std::get_if<Synthesizer>(&runtime.state);
    if (synth == nullptr) return;
    for (std::size_t slot = 0; slot < runtime.wavetables.size(); ++slot) {
        const SynthWavetableView view{runtime.wavetables[slot].levels};
        (void)synth->bind_wavetable(static_cast<std::uint8_t>(slot), view);
    }
}

bool Engine::Impl::resolveProbeSource(std::string_view sourceId,
                                      ProbeSourceResolution& result) const noexcept {
    result = {};
    if (sourceId.empty()) return false;
    const auto directTap = tapLookup.find(sourceId);
    if (directTap != tapLookup.end()) {
        result.sourceKind = ProbeSourceKind::tap;
        result.tapIndex = directTap->second;
        return true;
    }

    std::size_t deviceIndex = kInvalid;
    std::size_t deviceIdLength = 0;
    for (std::size_t index = 0; index < devices.size(); ++index) {
        const std::string& id = devices[index].id;
        if (id.size() <= deviceIdLength || sourceId.size() <= id.size() ||
            sourceId.substr(0, id.size()) != id || sourceId[id.size()] != '/') continue;
        deviceIndex = index;
        deviceIdLength = id.size();
    }
    if (deviceIndex == kInvalid) return false;
    const RuntimeDevice& device = devices[deviceIndex];
    const std::string_view suffix = sourceId.substr(deviceIdLength + 1);
    result.deviceIndex = deviceIndex;

    if (suffix == "dry" || suffix == "in") {
        result.sourceKind = ProbeSourceKind::tap;
        result.tapIndex = device.dryTapIndex;
        return true;
    }
    if (suffix == "out") {
        if (device.kind == RuntimeKind::envelope) {
            result.sourceKind = ProbeSourceKind::envelopeOut;
            result.valueKind = ProbeValueKind::scalar;
        } else {
            result.sourceKind = ProbeSourceKind::tap;
            result.tapIndex = device.tapIndex;
        }
        return true;
    }
    if (suffix == "gain_reduction_db" &&
        (device.kind == RuntimeKind::compressor || device.kind == RuntimeKind::gain ||
         device.kind == RuntimeKind::mastering)) {
        result.sourceKind = ProbeSourceKind::gainReduction;
        result.valueKind = ProbeValueKind::scalar;
        return true;
    }
    if (!suffix.starts_with("voice/") || device.kind != RuntimeKind::synth) return false;
    const auto* synth = std::get_if<Synthesizer>(&device.state);
    if (synth == nullptr) return false;
    const std::string_view voiceAndField = suffix.substr(6);
    const std::size_t separator = voiceAndField.find('/');
    if (separator == std::string_view::npos) return false;
    const std::string_view slotText = voiceAndField.substr(0, separator);
    std::uint32_t voiceIndex{};
    const auto [end, error] = std::from_chars(slotText.data(),
        slotText.data() + slotText.size(), voiceIndex);
    if (error != std::errc{} || end != slotText.data() + slotText.size() ||
        voiceIndex >= synth->maxVoices()) return false;
    const std::string_view field = voiceAndField.substr(separator + 1);
    result.sourceKind = ProbeSourceKind::voice;
    result.voiceIndex = voiceIndex;
    if (field == "out") {
        result.voiceField = VoiceProbeField::voiceOutput;
    } else if (field == "osc1") {
        result.voiceField = VoiceProbeField::oscillator1;
    } else if (field == "osc2") {
        result.voiceField = VoiceProbeField::oscillator2;
    } else if (field == "sub") {
        result.voiceField = VoiceProbeField::sub;
    } else if (field == "filter-in") {
        result.voiceField = VoiceProbeField::filterInput;
    } else if (field == "filter-out") {
        result.voiceField = VoiceProbeField::filterOutput;
    } else if (field == "envelope") {
        result.voiceField = VoiceProbeField::envelope1;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "envelope2") {
        result.voiceField = VoiceProbeField::envelope2;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "output-peak") {
        result.voiceField = VoiceProbeField::outputPeak;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "pitch" || field == "midi-note") {
        result.voiceField = VoiceProbeField::midiNote;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "frequency-hz") {
        result.voiceField = VoiceProbeField::frequencyHz;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "target-frequency-hz") {
        result.voiceField = VoiceProbeField::targetFrequencyHz;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "phase" || field == "osc1/phase/0") {
        result.voiceField = VoiceProbeField::oscillator1Phase;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "sub/phase") {
        result.voiceField = VoiceProbeField::subPhase;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "voice-lfo1/phase") {
        result.voiceField = VoiceProbeField::voiceLfo1Phase;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field == "voice-lfo2/phase") {
        result.voiceField = VoiceProbeField::voiceLfo2Phase;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field.starts_with("osc1/phase/") || field.starts_with("osc2/phase/")) {
        const bool oscillator1 = field.starts_with("osc1/");
        const std::string_view laneText = field.substr(11);
        std::uint32_t lane{};
        const auto [laneEnd, laneError] = std::from_chars(
            laneText.data(), laneText.data() + laneText.size(), lane);
        if (laneError != std::errc{} || laneEnd != laneText.data() + laneText.size() ||
            lane >= kSynthMaxUnison) return false;
        result.voiceField = oscillator1 ? VoiceProbeField::oscillator1Phase
                                        : VoiceProbeField::oscillator2Phase;
        result.voiceSubIndex = lane;
        result.valueKind = ProbeValueKind::scalar;
    } else if (field.starts_with("modulation/")) {
        const std::string_view destination = field.substr(11);
        if (destination == "pitch_semitones") result.voiceSubIndex = 0;
        else if (destination == "filter_cutoff_octaves") result.voiceSubIndex = 1;
        else if (destination == "oscillator1_level") result.voiceSubIndex = 2;
        else if (destination == "oscillator2_level") result.voiceSubIndex = 3;
        else if (destination == "stereo_width") result.voiceSubIndex = 4;
        else return false;
        result.voiceField = VoiceProbeField::modulationContribution;
        result.valueKind = ProbeValueKind::scalar;
    } else {
        return false;
    }
    return true;
}

void Engine::Impl::publishParameter(std::size_t index, bool initial) noexcept {
    if (index >= parameters.size()) return;
    const bool deviceEnabled = shouldProcessDevice(parameters[index].device);
    if (pdc && !initial && deviceEnabled) {
        auto& lane = pdc->values[index];
        if (!lane.history.data.empty()) {
            lane.last = pdc->tick + lane.history.data.size() - 1;
            if (!lane.pending) {
                lane.pending = true;
                lane.first = lane.last;
                pdc->pendingValues.push_back(index);
            }
            return;
        }
    }
    publishedTargets[index].store(static_cast<float>(parameters[index].targetNow), std::memory_order_relaxed);
    publishedBases[index].store(static_cast<float>(parameters[index].baseNow), std::memory_order_relaxed);
}
void Engine::Impl::publishModulationSources(std::size_t deviceIndex) noexcept {
    if (deviceIndex >= devices.size()) return;
    RuntimeDevice& device = devices[deviceIndex];
    if (!shouldProcessDevice(deviceIndex)) return;
    for (std::size_t port = 0; port < device.globalSourceIds.size(); ++port) {
        float value = 0.0F;
        switch (device.kind) {
        case RuntimeKind::synth:
            if (auto* node = std::get_if<Synthesizer>(&device.state)) {
                value = node->modulation_source_value(
                    static_cast<SynthModSource>(device.globalSourceIds[port]), 0);
            }
            break;
        case RuntimeKind::envelope:
            if (auto* node = std::get_if<EnvelopeFollower>(&device.state)) value = node->normalized_output();
            break;
        case RuntimeKind::lfo:
            if (auto* node = std::get_if<Lfo>(&device.state)) value = node->output();
            break;
        case RuntimeKind::macro:
            if (auto* node = std::get_if<Macro>(&device.state)) value = node->output();
            break;
        case RuntimeKind::modular:
        case RuntimeKind::mastering:
        case RuntimeKind::sampler:
        case RuntimeKind::drums:
        case RuntimeKind::filter:
        case RuntimeKind::gain:
        case RuntimeKind::saturation:
        case RuntimeKind::reverb:
        case RuntimeKind::equalizer:
        case RuntimeKind::compressor:
        case RuntimeKind::delay:
        case RuntimeKind::limiter:
        case RuntimeKind::stereoWidth:
            break;
        }
        if (!std::isfinite(value)) value = 0.0F;
        value = std::clamp(value, 0.0F, 1.0F);
        device.globalSourceValues[port] = value;
        const auto index = device.publishedSourceOffset + port;
        if (pdc) {
            auto& history = pdc->sources[index];
            const auto audible = history.align(pdc->tick, value);
            if (pdc->tick >= pdc->latency)
                publishedModulationSources[index].store(audible, std::memory_order_relaxed);
        } else {
            publishedModulationSources[index].store(value, std::memory_order_relaxed);
        }
    }
}
void Engine::Impl::pushFault(std::size_t deviceIndex, std::uint8_t code) noexcept {
    if (code == static_cast<std::uint8_t>(EffectFaultCode::none)) return;
    const std::uint64_t write = faultWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = faultRead.load(std::memory_order_acquire);
    if (faultQueue.empty() || write - read >= faultQueue.size()) {
        droppedFaults.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    faultQueue[static_cast<std::size_t>(write % faultQueue.size())] = {
        DeviceHandle{static_cast<std::uint32_t>(deviceIndex)}, code};
    faultWrite.store(write + 1U, std::memory_order_release);
}

void Engine::Impl::pollDeviceFault(std::size_t deviceIndex) noexcept {
    if (deviceIndex >= devices.size()) return;
    RuntimeDevice& device = devices[deviceIndex];
    std::uint8_t code = static_cast<std::uint8_t>(EffectFaultCode::none);
    switch (device.kind) {
    case RuntimeKind::envelope:
        if (auto* node = std::get_if<EnvelopeFollower>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::filter:
        if (auto* node = std::get_if<Filter>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::gain:
        if (auto* node = std::get_if<Gain>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::saturation:
        if (auto* node = std::get_if<Saturation>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::reverb:
        if (auto* node = std::get_if<Reverb>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::equalizer:
        if (auto* node = std::get_if<Equalizer>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::compressor:
        if (auto* node = std::get_if<Compressor>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::delay:
        if (auto* node = std::get_if<Delay>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::limiter:
        if (auto* node = std::get_if<Limiter>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::stereoWidth:
        if (auto* node = std::get_if<StereoWidth>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::lfo:
        if (auto* node = std::get_if<Lfo>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::macro:
        if (auto* node = std::get_if<Macro>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::mastering:
        if (auto* node = std::get_if<MasteringProcessor>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::modular:
        if (auto* state = std::get_if<ModularState>(&device.state);
            state != nullptr && state->renderer && state->renderer->consume_non_finite_fault())
            code = static_cast<std::uint8_t>(EffectFaultCode::non_finite_output);
        break;
    case RuntimeKind::synth:
        if (auto* node = std::get_if<Synthesizer>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    case RuntimeKind::sampler:
    case RuntimeKind::drums:
        if (auto* node = std::get_if<DrumRack>(&device.state))
            code = static_cast<std::uint8_t>(node->consume_fault_code());
        break;
    }
    pushFault(deviceIndex, code);
}

double Engine::Impl::automationValue(const RuntimeParameter& parameter, std::uint64_t atFrame) const noexcept {
    if (parameter.automation.empty()) return parameter.initialValue;
    const auto upper = std::upper_bound(parameter.automation.begin(), parameter.automation.end(), atFrame,
        [](std::uint64_t frame, const AutomationValue& value) { return frame < value.frame; });
    if (upper == parameter.automation.begin() || upper == parameter.automation.end()) {
        if (upper == parameter.automation.begin()) return parameter.initialValue;
        const AutomationValue& last = parameter.automation.back();
        return atFrame == last.frame ? last.value : parameter.initialValue;
    }
    const AutomationValue& right = *upper;
    const AutomationValue& left = *(upper - 1);
    if ((parameter.interpolation != "linear" && parameter.interpolation != "cubic") ||
        right.frame == left.frame) return left.value;
    double fraction = static_cast<double>(atFrame - left.frame) / static_cast<double>(right.frame - left.frame);
    if (parameter.interpolation == "cubic") fraction = fraction * fraction * (3.0 - 2.0 * fraction);
    return left.value + (right.value - left.value) * fraction;
}

double Engine::Impl::clampParameter(const RuntimeParameter& parameter, double value) const noexcept {
    if (!std::isfinite(value)) return parameter.defaultValue;
    return std::clamp(value, parameter.minimum, parameter.maximum);
}

bool Engine::Impl::applyParameter(std::size_t parameterIndex, double value) noexcept {
    if (parameterIndex >= parameters.size()) return false;
    RuntimeParameter& parameter = parameters[parameterIndex];
    if (parameter.readOnly) return true;
    if (parameter.device >= devices.size()) return false;
    RuntimeDevice& device = devices[parameter.device];
    value = clampParameter(parameter, value);
    if (std::isfinite(parameter.lastApplied) && parameter.lastApplied == value) return true;
    bool accepted = false;
    if (parameter.kind == ParamKind::synth) {
        if (auto* node = std::get_if<Synthesizer>(&device.state)) {
            node->setParameter(static_cast<SynthParameter>(parameter.synthParameter), value);
            accepted = true;
        }
    } else if (parameter.kind == ParamKind::modular) {
        if (device.kind == RuntimeKind::modular &&
            parameter.modularParameter == static_cast<std::uint32_t>(ModularParameterId::level)) {
            device.modularLevel = static_cast<float>(value);
            accepted = true;
        }
    } else if (parameter.kind == ParamKind::sampler) {
        if (auto* node = std::get_if<DrumRack>(&device.state)) {
            node->setParameter(static_cast<SamplerParameter>(parameter.samplerParameter), value);
            accepted = true;
        }
    } else {
        const float argument = static_cast<float>(value);
        switch (device.kind) {
        case RuntimeKind::envelope:
            if (auto* node = std::get_if<EnvelopeFollower>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::filter:
            if (auto* node = std::get_if<Filter>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::gain:
            if (auto* node = std::get_if<Gain>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::saturation:
            if (auto* node = std::get_if<Saturation>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::reverb:
            if (auto* node = std::get_if<Reverb>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::equalizer:
            if (auto* node = std::get_if<Equalizer>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::compressor:
            if (auto* node = std::get_if<Compressor>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::delay:
            if (auto* node = std::get_if<Delay>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::limiter:
            if (auto* node = std::get_if<Limiter>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::stereoWidth:
            if (auto* node = std::get_if<StereoWidth>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::sampler:
        case RuntimeKind::drums:
            break;
        case RuntimeKind::lfo:
            if (auto* node = std::get_if<Lfo>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::macro:
            if (auto* node = std::get_if<Macro>(&device.state))
                accepted = node->set_parameter(parameter.effectParameter, argument);
            break;
        case RuntimeKind::mastering: {
            MasteringParameterBinding binding{};
            if (!mastering_parameter_binding(
                    static_cast<std::uint32_t>(parameter.effectParameter), binding)) break;
            if (binding.field == MasteringParameterField::bypass) {
                device.masteringBypass = argument >= 0.5F;
            } else {
                MasteringBandSettings* band = binding.band < mastering_band_count
                    ? &device.masteringSettings.bands[binding.band] : nullptr;
                switch (binding.field) {
                case MasteringParameterField::thresholdDbfs:
                    device.masteringSettings.threshold_dbfs = argument;
                    break;
                case MasteringParameterField::ratio:
                    device.masteringSettings.ratio = argument;
                    break;
                case MasteringParameterField::attackMs:
                    device.masteringSettings.attack_ms = argument;
                    break;
                case MasteringParameterField::releaseMs:
                    device.masteringSettings.release_ms = argument;
                    break;
                case MasteringParameterField::maximumReductionDb:
                    device.masteringSettings.maximum_reduction_db = argument;
                    break;
                case MasteringParameterField::width:
                    device.masteringSettings.width = argument;
                    break;
                case MasteringParameterField::lowMonoHz:
                    device.masteringSettings.low_mono_hz = argument;
                    break;
                case MasteringParameterField::lowMonoAmount:
                    device.masteringSettings.low_mono_amount = argument;
                    break;
                case MasteringParameterField::bandEnabled:
                    if (band == nullptr) break;
                    band->enabled = argument >= 0.5F;
                    break;
                case MasteringParameterField::bandCenterHz:
                    if (band == nullptr) break;
                    band->center_hz = argument;
                    break;
                case MasteringParameterField::bandGainDb:
                    if (band == nullptr) break;
                    band->gain_db = argument;
                    break;
                case MasteringParameterField::bandQ:
                    if (band == nullptr) break;
                    band->q = argument;
                    break;
                case MasteringParameterField::bandThresholdDbfs:
                    if (band == nullptr) break;
                    band->threshold_dbfs = argument;
                    break;
                case MasteringParameterField::bandDynamicRangeDb:
                    if (band == nullptr) break;
                    band->dynamic_range_db = argument;
                    break;
                case MasteringParameterField::bypass:
                    break;
                }
            }
            device.masteringSettingsDirty = true;
            accepted = true;
            break;
        }
        case RuntimeKind::modular:
            break;
        case RuntimeKind::synth:
            break;
        }
    }
    if (accepted) parameter.lastApplied = value;
    return accepted;
}

void Engine::Impl::activateSmoothing(std::size_t parameterIndex) noexcept {
    if (parameterIndex >= parameters.size()) return;
    RuntimeParameter& parameter = parameters[parameterIndex];
    if (parameter.sampleDriven || parameter.smoothingCoefficient <= 0.0 ||
        parameter.smoothingActive) return;
    auto& active = devices[parameter.device].activeSmoothParameters;
    if (active.size() >= active.capacity()) return;
    active.push_back(static_cast<std::uint32_t>(parameterIndex));
    parameter.smoothingActive = true;
}
void Engine::Impl::updateParameter(std::size_t parameterIndex, std::uint64_t atFrame) noexcept {
    RuntimeParameter& parameter = parameters[parameterIndex];
    const bool legacyFollow = parameter.legacyParentIndex != kInvalid && !parameter.liveOverride;
    const bool stableParameter = parameter.automation.empty() && parameter.modulations.empty() &&
                                 !legacyFollow;
    if (stableParameter) {
        const double stableValue = parameter.liveOverride ? parameter.liveValue : parameter.initialValue;
        if (parameter.lastApplied == stableValue && parameter.targetNow == stableValue &&
            (parameter.smoothingCoefficient == 0.0 || !parameter.smoothingActive)) return;
    }
    const double base = legacyFollow ? parameters[parameter.legacyParentIndex].targetNow
        : (parameter.liveOverride ? parameter.liveValue : automationValue(parameter, atFrame));
    parameter.baseNow = clampParameter(parameter, base);

    auto applyModulations = [&](double value) noexcept {
        for (const std::size_t modulationIndex : parameter.modulations) {
            const ModulationRuntime& modulation = modulations[modulationIndex];
            const RuntimeDevice& sourceDevice = devices[modulation.sourceDevice];
            if (!shouldProcessDevice(modulation.sourceDevice)) continue;
            double source = modulation.sourcePortIndex < sourceDevice.globalSourceValues.size()
                ? sourceDevice.globalSourceValues[modulation.sourcePortIndex] : 0.0;
            if (pdc) {
                const auto port = sourceDevice.publishedSourceOffset + modulation.sourcePortIndex;
                const auto age = pdc->stages[parameter.device].input -
                                 pdc->stages[modulation.sourceDevice].output;
                source = pdc->sources[port].read(pdc->tick, age);
            }
            if (modulation.bipolar) source = source * 2.0 - 1.0;
            if (modulation.mapping == ModulationMap::octave)
                value *= std::exp2(modulation.amount * source);
            else
                value += modulation.amount * source;
        }
        return value;
    };
    parameter.targetNow = clampParameter(parameter, applyModulations(parameter.baseNow));
    double appliedValue = parameter.targetNow;

    if (parameter.smoothingCoefficient > 0.0 && parameter.sampleDriven &&
        parameter.liveOverride) {
        // Smooth the manual base only. Automation is bypassed by the override,
        // and the current modulation trajectory remains sample-accurate.
        if (!std::isfinite(parameter.smoothedBaseValue))
            parameter.smoothedBaseValue = parameter.baseNow;
        else
            parameter.smoothedBaseValue = parameter.baseNow +
                (parameter.smoothedBaseValue - parameter.baseNow) *
                    parameter.smoothingCoefficient;
        appliedValue = clampParameter(parameter,
            applyModulations(parameter.smoothedBaseValue));
        const double threshold = std::max(1.0e-12, std::abs(parameter.baseNow) * 1.0e-9);
        if (std::abs(parameter.smoothedBaseValue - parameter.baseNow) <= threshold) {
            parameter.smoothedBaseValue = parameter.baseNow;
            appliedValue = parameter.targetNow;
            parameter.smoothingActive = false;
        } else {
            parameter.smoothingActive = true;
        }
        parameter.smoothedValue = appliedValue;
    } else if (parameter.smoothingCoefficient > 0.0 && parameter.sampleDriven &&
               parameter.manualReleaseSmoothing) {
        if (!std::isfinite(parameter.manualReleaseOffset)) {
            parameter.manualReleaseOffset = std::isfinite(parameter.smoothedBaseValue)
                ? parameter.smoothedBaseValue - parameter.baseNow : 0.0;
        }
        parameter.manualReleaseOffset *= parameter.smoothingCoefficient;
        parameter.smoothedBaseValue = parameter.baseNow + parameter.manualReleaseOffset;
        const double threshold = std::max(1.0e-12, std::abs(parameter.baseNow) * 1.0e-9);
        if (std::abs(parameter.manualReleaseOffset) <= threshold) {
            parameter.smoothedBaseValue = parameter.baseNow;
            parameter.manualReleaseSmoothing = false;
            parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
        }
        appliedValue = parameter.manualReleaseSmoothing
            ? clampParameter(parameter, applyModulations(parameter.smoothedBaseValue))
            : parameter.targetNow;
        parameter.smoothedValue = appliedValue;
        parameter.smoothingActive = parameter.manualReleaseSmoothing;
    } else if (parameter.smoothingCoefficient > 0.0 && !parameter.sampleDriven) {
        if (!std::isfinite(parameter.smoothedValue)) parameter.smoothedValue = parameter.targetNow;
        else parameter.smoothedValue = parameter.targetNow +
            (parameter.smoothedValue - parameter.targetNow) * parameter.smoothingCoefficient;
        appliedValue = parameter.smoothedValue;
        const double threshold = std::max(1.0e-12, std::abs(parameter.targetNow) * 1.0e-9);
        if (std::abs(parameter.smoothedValue - parameter.targetNow) <= threshold) {
            parameter.smoothedValue = parameter.targetNow;
            appliedValue = parameter.targetNow;
            parameter.smoothingActive = false;
        } else {
            activateSmoothing(parameterIndex);
        }
    } else {
        parameter.smoothedValue = parameter.targetNow;
        parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
        parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
        parameter.manualReleaseSmoothing = false;
        parameter.smoothingActive = false;
    }
    if (parameter.lastApplied != appliedValue) (void)applyParameter(parameterIndex, appliedValue);
    publishParameter(parameterIndex);
}

Stereo Engine::Impl::sidechainFor(std::size_t deviceIndex) const noexcept {
    const RuntimeDevice& device = devices[deviceIndex];
    Stereo result = sidechainAccum[device.track];
    if (device.sidechainEnabled) {
        const Stereo source = device.sidechainPreFader ? preFader[device.sidechainTrack] : postFader[device.sidechainTrack];
        result.l += source.l;
        result.r += source.r;
    }
    return result;
}

Stereo Engine::Impl::processEffect(std::size_t deviceIndex, Stereo input, const Stereo* sidechain) noexcept {
    if (deviceIndex >= devices.size()) return input;
    RuntimeDevice& runtime = devices[deviceIndex];
    switch (runtime.kind) {
    case RuntimeKind::synth:
    case RuntimeKind::modular:
    case RuntimeKind::sampler:
    case RuntimeKind::drums:
        return input;
    case RuntimeKind::envelope: {
        auto* node = std::get_if<EnvelopeFollower>(&runtime.state);
        if (node == nullptr) return input;
        (void)node->process(input, sidechain);
        runtime.latestOutput = node->normalized_output();
        publishedModulation[deviceIndex].store(runtime.latestOutput, std::memory_order_relaxed);
        // The detector is a control source only; never replace the audio path with its envelope.
        return input;
    }
    case RuntimeKind::filter:
        if (auto* node = std::get_if<Filter>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::gain:
        if (auto* node = std::get_if<Gain>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::saturation:
        if (auto* node = std::get_if<Saturation>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::reverb:
        if (auto* node = std::get_if<Reverb>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::equalizer:
        if (auto* node = std::get_if<Equalizer>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::compressor:
        if (auto* node = std::get_if<Compressor>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::delay:
        if (auto* node = std::get_if<Delay>(&runtime.state)) return node->process(input, currentBpm, sidechain);
        break;
    case RuntimeKind::limiter:
        if (auto* node = std::get_if<Limiter>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::stereoWidth:
        if (auto* node = std::get_if<StereoWidth>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::lfo:
        if (auto* node = std::get_if<Lfo>(&runtime.state)) {
            const Stereo output = node->process_audio(input, currentBpm);
            runtime.latestOutput = node->output();
            publishedModulation[deviceIndex].store(runtime.latestOutput, std::memory_order_relaxed);
            return output;
        }
        break;
    case RuntimeKind::macro:
        if (auto* node = std::get_if<Macro>(&runtime.state)) {
            const Stereo output = node->process_audio(input);
            runtime.latestOutput = node->output();
            publishedModulation[deviceIndex].store(runtime.latestOutput, std::memory_order_relaxed);
            return output;
        }
        break;
    case RuntimeKind::mastering:
        syncMasteringSettings(deviceIndex);
        if (auto* node = std::get_if<MasteringProcessor>(&runtime.state))
            return node->process(input);
        break;
    }
    return input;
}

void Engine::Impl::syncMasteringSettings(std::size_t deviceIndex) noexcept {
    if (deviceIndex >= devices.size()) return;
    RuntimeDevice& device = devices[deviceIndex];
    if (!device.masteringSettingsDirty) return;
    auto* processor = std::get_if<MasteringProcessor>(&device.state);
    if (processor == nullptr) return;
    if (!processor->set_settings_preserving_state(device.masteringSettings)) return;
    processor->set_bypass(device.masteringBypass);
    device.masteringSettingsDirty = false;
}

void Engine::Impl::queueModularEvent(std::size_t deviceIndex,
                                     modular::MidiEvent event) noexcept {
    if (deviceIndex >= devices.size() || !shouldProcessDevice(deviceIndex)) return;
    RuntimeDevice& device = devices[deviceIndex];
    if (device.kind != RuntimeKind::modular) return;
    auto* state = std::get_if<ModularState>(&device.state);
    if (state == nullptr || !state->renderer) return;
    auto* renderer = state->renderer.get();
    event.sampleOffset = 0;
    if (device.modularEvents.size() >= device.modularEvents.capacity()) {
        // Compile-time burst validation reserves every accepted scheduled/live event.
        // If an internal invariant is violated, release safely instead of leaving held voices.
        if (event.type == modular::EventType::all_sound_off)
            renderer->all_sound_off(event.channel, event.performanceSource, event.sourceSlot);
        else
            renderer->all_notes_off(event.channel, event.performanceSource, event.sourceSlot);
        device.modularEvents.clear();
        if (event.type == modular::EventType::note_off) return;
    }
    if (device.modularEvents.size() < device.modularEvents.capacity())
        device.modularEvents.push_back(event);
}

void Engine::Impl::queueModularPedalState(
    std::size_t deviceIndex, std::uint8_t channel,
    const std::array<bool, kMidiSourceSlotCount + 1U>& sourcePedals) noexcept {
    std::uint64_t sourceMask = 0;
    for (std::size_t slot = 0; slot < kMidiSourceSlotCount; ++slot)
        if (sourcePedals[slot]) sourceMask |= std::uint64_t{1} << slot;
    queueModularEvent(deviceIndex, {
        modular::EventType::sustain_pedal_state, 0, 0, channel, 0,
        sourcePedals[kMidiSourceSlotCount] ? 1.0F : 0.0F, true,
        modular::kAllSourceSlots, sourceMask});
}

void Engine::Impl::queueTrackModularEvent(std::size_t trackIndex,
                                          modular::MidiEvent event) noexcept {
    if (trackIndex >= tracks.size() || !shouldProcessTrack(trackIndex)) return;
    for (const std::size_t deviceIndex : midiTrack(trackIndex).devices)
        if (shouldProcessDevice(deviceIndex))
            queueModularEvent(deviceIndex, event);
}

Stereo Engine::Impl::readClip(const RuntimeClip& clip, std::uint64_t frame) noexcept {
    if (frame < clip.startFrame || frame >= clip.endFrame || clip.samples == nullptr || clip.sourceEnd <= clip.sourceStart) return {};
    if (!clip.masked.empty()) {
        // Mask only the read, not the source clock: no re-anchor, phase reset
        // or change to the interpolation neighbour across a gap or loop seam.
        const auto offset = frame - clip.startFrame;
        const auto next = std::upper_bound(clip.masked.begin(), clip.masked.end(), offset,
            [](std::uint64_t at, const PlaybackWindow& window) { return at < window.endFrame; });
        if (next != clip.masked.end() && next->startFrame <= offset) return {};
    }
    const long double sourcePosition = static_cast<long double>(clip.sourceStart) +
        static_cast<long double>(frame - clip.startFrame) * static_cast<long double>(clip.sourceRate) /
        static_cast<long double>(config.sampleRate);
    const std::uint64_t sourceLength = clip.sourceEnd - clip.sourceStart;
    long double local = sourcePosition - static_cast<long double>(clip.sourceStart);
    if (clip.loop) {
        local = std::fmod(local, static_cast<long double>(sourceLength));
    } else if (local >= static_cast<long double>(sourceLength)) {
        return {};
    }
    const std::uint64_t first = clip.sourceStart + static_cast<std::uint64_t>(std::floor(local));
    const std::uint64_t second = clip.loop
        ? clip.sourceStart + ((first + 1U - clip.sourceStart) % sourceLength)
        : std::min(first + 1U, clip.sourceEnd - 1U);
    const float fraction = static_cast<float>(local - std::floor(local));
    ++tracks[clip.track].stats.clipReads;
    const Stereo a = clip.samples[first];
    const Stereo b = clip.samples[second];
    return {(a.l + (b.l - a.l) * fraction) * static_cast<float>(clip.gain),
            (a.r + (b.r - a.r) * fraction) * static_cast<float>(clip.gain)};
}

Stereo Engine::Impl::faderPan(RuntimeTrack& track, Stereo input) const noexcept {
    const double safeFaderDb = std::clamp(track.smoothedFaderDb, -120.0, 120.0);
    if (track.faderGainCacheDb != safeFaderDb) {
        track.faderGainCacheDb = safeFaderDb;
        track.faderGainCache = static_cast<float>(std::pow(10.0, safeFaderDb / 20.0));
    }
    return {input.l * track.faderGainCache * track.leftPanGain,
            input.r * track.faderGainCache * track.rightPanGain};
}

void Engine::Impl::dispatchEvents() noexcept {
    while (eventCursor < events.size() && events[eventCursor].frame <= timelineFrame) {
        dispatchEvent(events[eventCursor++]);
    }
}
void Engine::Impl::dispatchEvent(const ScheduledEvent& event) noexcept {
    if (event.track >= tracks.size() || !shouldProcessPerformance(event.track)) return;
    ++tracks[event.track].stats.dispatchedEvents;
    if (event.kind == ScheduledKind::controlChange || event.kind == ScheduledKind::pitchBend) {
        applyChannelControl(event.track, event.channel,
            event.kind == ScheduledKind::controlChange
                ? MidiControlKind::controlChange : MidiControlKind::pitchBend,
            event.controller, event.value, false);
        return;
    }
    for (const std::size_t deviceIndex : midiTrack(event.track).devices) {
        if (!shouldProcessDevice(deviceIndex)) continue;
        RuntimeDevice& device = devices[deviceIndex];
        if (device.kind == RuntimeKind::synth) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
                switch (event.kind) {
                case ScheduledKind::noteOff: synth->noteOff(event.token, event.channel); break;
                case ScheduledKind::noteOn:
                    synth->noteOnWithSeed(event.channel, event.token, event.pitch, event.velocity,
                                          device.seed ^ mix64(event.deterministicSeed));
                    break;
                case ScheduledKind::noteExpression:
                    synth->set_note_expression(event.token, static_cast<float>(event.pitchCents),
                                               event.pressure, event.timbre);
                    break;
                case ScheduledKind::controlChange:
                case ScheduledKind::pitchBend: break;
                }
            }
        } else if (device.kind == RuntimeKind::modular) {
            switch (event.kind) {
            case ScheduledKind::noteOff:
                queueModularEvent(deviceIndex, {modular::EventType::note_off, 0, event.token,
                                                event.channel, event.pitch, 0.0F});
                break;
            case ScheduledKind::noteOn:
                queueModularEvent(deviceIndex, {modular::EventType::note_on, 0, event.token,
                                                event.channel, event.pitch, event.velocity});
                break;
            case ScheduledKind::noteExpression:
            case ScheduledKind::controlChange:
            case ScheduledKind::pitchBend:
                break;
            }
        } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
            if (auto* rack = std::get_if<DrumRack>(&device.state)) {
                if (event.kind == ScheduledKind::noteOff) rack->noteOff(event.token, event.channel);
                else if (event.kind == ScheduledKind::noteOn)
                    rack->noteOn(event.channel, event.token, event.pitch, event.velocity);
            }
        }
    }
}
void Engine::Impl::applyChannelControl(std::size_t trackIndex, std::uint8_t channel,
                                       MidiControlKind kind, std::uint8_t controller,
                                       std::uint16_t value, bool performanceSource,
                                       bool externalReset,
                                       bool preserveSustainOnReset,
                                       std::uint8_t sourceSlot) noexcept {
    if (trackIndex >= tracks.size() || !shouldProcessTrack(trackIndex) ||
        channel >= 16U) return;
    if ((kind == MidiControlKind::controlChange && (controller > 127U || value > 127U)) ||
        (kind == MidiControlKind::pitchBend && (controller != 0U || value > 16383U))) return;
    RuntimeTrack& track = midiTrack(trackIndex);
    ChannelControlState& state =
        performanceSource ? track.performanceControls : track.arrangementControls;
    if (kind == MidiControlKind::controlChange && controller == 120U) {
        if (performanceSource && externalReset) {
            auto& sustainBySource = track.performanceSustainBySource[channel];
            if (sourceSlot == kUnspecifiedMidiSourceSlot) sustainBySource.fill(false);
            else sustainBySource[midiSourceIndex(sourceSlot)] = false;
            track.performanceSustain[channel] =
                std::any_of(sustainBySource.begin(), sustainBySource.end(),
                            [](bool down) { return down; });
            track.performanceControls.values[channel][64U] =
                track.performanceSustain[channel] ? 127U : 0U;
            track.performanceControls.active[channel][64U] =
                track.performanceSustain[channel];
        } else if (!performanceSource) {
            state.values[channel][64U] = 0;
            state.active[channel][64U] = false;
        }
        for (const std::size_t deviceIndex : track.devices) {
            if (!shouldProcessDevice(deviceIndex)) continue;
            RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    (void)synth->set_channel_control(channel, kind, controller, value,
                                                     performanceSource, false, sourceSlot);
            } else if (device.kind == RuntimeKind::sampler ||
                       device.kind == RuntimeKind::drums) {
                if (auto* rack = std::get_if<DrumRack>(&device.state))
                    (void)rack->set_channel_control(channel, kind, controller, value,
                                                    performanceSource, false, sourceSlot);
            } else if (device.kind == RuntimeKind::modular) {
                queueModularEvent(deviceIndex, {modular::EventType::all_sound_off, 0, 0,
                                                channel, 0, 0.0F, performanceSource,
                                                sourceSlot});
            }
        }
        if (performanceSource && externalReset) {
            for (std::size_t index = livePerformanceVoices.size(); index != 0; --index) {
                const LivePerformanceVoice& voice = livePerformanceVoices[index - 1];
                if (voice.active && voice.track == trackIndex && voice.channel == channel &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     voice.sourceSlot == sourceSlot)) {
                    livePerformanceVoices[index - 1].active = false;
                    performanceCompactionPending = true;
                }
            }
            if (performanceCompactionPending) compactPerformanceVoices();
        }
        return;
    }
    if (kind == MidiControlKind::controlChange && controller == 121U) {
        state.values[channel].fill(0);
        state.active[channel].fill(false);
        if (externalReset && performanceSource) {
            auto& sustainBySource = track.performanceSustainBySource[channel];
            sustainBySource.fill(false);
            track.performanceSustain[channel] = false;
            track.performanceControls.values[channel][64U] = 0;
            track.performanceControls.active[channel][64U] = false;
        }
    } else {
        const std::size_t controlIndex = kind == MidiControlKind::pitchBend
            ? ChannelControlState::kPitchBendIndex : controller;
        if (controlIndex >= state.values[channel].size()) return;
        if (kind != MidiControlKind::controlChange ||
            (controller != 120U && controller != 123U)) {
            state.values[channel][controlIndex] = value;
            state.active[channel][controlIndex] = true;
        }
    }
    if (kind == MidiControlKind::controlChange && controller == 123U) {
        if (!performanceSource || !track.performanceSustain[channel]) {
            state.values[channel][64U] = 0;
            state.active[channel][64U] = false;
        } else {
            state.values[channel][64U] = 127U;
            state.active[channel][64U] = true;
        }
    }
    if (kind == MidiControlKind::controlChange && controller == 64U &&
        performanceSource && externalReset) {
        auto& sustainBySource = track.performanceSustainBySource[channel];
        if (sourceSlot == kUnspecifiedMidiSourceSlot) sustainBySource.fill(value >= 64U);
        else sustainBySource[midiSourceIndex(sourceSlot)] = value >= 64U;
        track.performanceSustain[channel] =
            std::any_of(sustainBySource.begin(), sustainBySource.end(),
                        [](bool down) { return down; });
        track.performanceControls.values[channel][64U] =
            track.performanceSustain[channel] ? 127U : 0U;
        track.performanceControls.active[channel][64U] = true;
    }
    if (externalReset && kind == MidiControlKind::controlChange &&
        controller == 123U && performanceSource) {
        auto& sustainBySource = track.performanceSustainBySource[channel];
        if (sourceSlot == kUnspecifiedMidiSourceSlot) sustainBySource.fill(false);
        else sustainBySource[midiSourceIndex(sourceSlot)] = false;
        track.performanceSustain[channel] =
            std::any_of(sustainBySource.begin(), sustainBySource.end(),
                        [](bool down) { return down; });
        state.values[channel][64U] = track.performanceSustain[channel] ? 127U : 0U;
        state.active[channel][64U] = track.performanceSustain[channel];
    }
    const std::uint8_t deviceSourceSlot =
        kind == MidiControlKind::controlChange && controller == 121U &&
                performanceSource && externalReset
            ? kUnspecifiedMidiSourceSlot : sourceSlot;
    for (const std::size_t deviceIndex : track.devices) {
        if (!shouldProcessDevice(deviceIndex)) continue;
        RuntimeDevice& device = devices[deviceIndex];
        if (device.kind == RuntimeKind::synth) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state);
                synth != nullptr &&
                !(performanceSource && kind == MidiControlKind::controlChange &&
                  controller == 64U))
                (void)synth->set_channel_control(channel, kind, controller, value,
                                                 performanceSource,
                                                 !preserveSustainOnReset, deviceSourceSlot);
        } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
            if (auto* rack = std::get_if<DrumRack>(&device.state);
                rack != nullptr &&
                !(performanceSource && kind == MidiControlKind::controlChange &&
                  controller == 64U))
                (void)rack->set_channel_control(channel, kind, controller, value,
                                                performanceSource,
                                                !preserveSustainOnReset, deviceSourceSlot);
        } else if (device.kind == RuntimeKind::modular &&
                   kind == MidiControlKind::controlChange &&
                   (controller == 64U || controller == 121U ||
                    (controller == 123U && externalReset))) {
            if (controller == 121U && preserveSustainOnReset) continue;
            if (controller == 123U) {
                queueModularEvent(deviceIndex, {modular::EventType::all_notes_off, 0, 0,
                                                channel, 0, 0.0F, performanceSource,
                                                deviceSourceSlot});
            } else {
                const bool down = controller == 64U && value >= 64U;
                queueModularEvent(deviceIndex, {modular::EventType::sustain_pedal, 0, 0, channel, 0,
                                                down ? 1.0F : 0.0F, performanceSource,
                                                deviceSourceSlot});
            }
        }
    }
    const bool releasesPending = kind == MidiControlKind::controlChange &&
        (controller == 121U || (controller == 64U && value < 64U));
    if (externalReset && kind == MidiControlKind::controlChange && performanceSource &&
        (releasesPending || controller == 123U)) {
        for (std::size_t index = livePerformanceVoices.size(); index != 0; --index) {
            const LivePerformanceVoice& voice = livePerformanceVoices[index - 1];
            if (voice.active && voice.track == trackIndex && voice.channel == channel &&
                ((controller == 121U && performanceSource) ||
                 sourceSlot == kUnspecifiedMidiSourceSlot ||
                 voice.sourceSlot == sourceSlot) &&
                (controller == 123U || (releasesPending && voice.releasePending)))
                releasePerformanceVoice(index - 1, true);
        }
        if (performanceCompactionPending) compactPerformanceVoices();
    }
}

void Engine::Impl::resetChannelControlBank(std::size_t trackIndex,
                                          bool performanceSource) noexcept {
    if (trackIndex >= tracks.size()) return;
    for (std::uint8_t channel = 0; channel < 16U; ++channel)
        applyChannelControl(trackIndex, channel, MidiControlKind::controlChange, 121U, 0U,
                            performanceSource, false);
}

void Engine::Impl::restoreChannelControlBank(std::size_t trackIndex, bool performanceSource,
                                             const ChannelControlState& state) noexcept {
    if (trackIndex >= tracks.size()) return;
    const ChannelControlState desired = state;
    for (std::uint8_t channel = 0; channel < 16U; ++channel)
        applyChannelControl(trackIndex, channel, MidiControlKind::controlChange, 121U, 0U,
                            performanceSource, false, true);
    for (std::uint8_t channel = 0; channel < 16U; ++channel) {
        for (std::size_t controlIndex = 0; controlIndex < desired.active[channel].size(); ++controlIndex) {
            if (!desired.active[channel][controlIndex]) continue;
            const bool bend = controlIndex == ChannelControlState::kPitchBendIndex;
            applyChannelControl(trackIndex, channel,
                bend ? MidiControlKind::pitchBend : MidiControlKind::controlChange,
                bend ? 0U : static_cast<std::uint8_t>(controlIndex),
                desired.values[channel][controlIndex], performanceSource, false);
        }
        if (!desired.active[channel][64U]) {
            for (const std::size_t deviceIndex : midiTrack(trackIndex).devices) {
                if (deviceIndex < devices.size() &&
                    devices[deviceIndex].kind == RuntimeKind::modular)
                    queueModularEvent(deviceIndex, {modular::EventType::sustain_pedal, 0, 0,
                                                    channel, 0, 0.0F, performanceSource});
            }
        }
    }
}


void Engine::Impl::restoreLoopArrangementControlChannel(
    std::size_t trackIndex, std::uint8_t channel,
    const ChannelControlState& state) noexcept {
    if (trackIndex >= tracks.size() || channel >= 16U) return;
    applyChannelControl(trackIndex, channel, MidiControlKind::controlChange, 121U, 0U,
                        false, false, true);
    for (std::size_t controlIndex = 0; controlIndex < state.active[channel].size(); ++controlIndex) {
        if (!state.active[channel][controlIndex]) continue;
        const bool bend = controlIndex == ChannelControlState::kPitchBendIndex;
        applyChannelControl(trackIndex, channel,
            bend ? MidiControlKind::pitchBend : MidiControlKind::controlChange,
            bend ? 0U : static_cast<std::uint8_t>(controlIndex),
            state.values[channel][controlIndex], false, false);
    }
}

void Engine::Impl::drainControlQueue() noexcept {
    const std::uint64_t write = controlWrite.load(std::memory_order_acquire);
    std::uint64_t read = controlRead.load(std::memory_order_relaxed);
    const std::uint64_t generation = liveGeneration.load(std::memory_order_relaxed);
    const std::size_t capacity = pendingControls.size();
    std::size_t batchCount = 0;
    bool batchOrdered = true;
    while (read < write && pendingControlCount + batchCount < capacity &&
           batchCount < controlSortBuffer.size()) {
        LiveEvent event = controlQueue[static_cast<std::size_t>(read % controlQueue.size())];
        ++read;
        if (event.generation != generation ||
            (event.trackFader ? event.parameter >= tracks.size()
                              : event.parameter >= parameters.size())) continue;
        if (pdc && !event.trackFader &&
            shouldProcessDevice(parameters[event.parameter].device)) {
            const auto input = pdc->stages[parameters[event.parameter].device].input;
            const auto ahead = pdc->latency - input;
            event.frame = event.frame > ahead ? event.frame - ahead : 0;
            if (pdc->tick < input)
                event.frame = std::max(event.frame, monotonicFrame + input - pdc->tick);
        }
        if (event.frame < monotonicFrame) event.frame = monotonicFrame;
        event.order = read;
        if (batchCount != 0 && liveEventLess(event, controlSortBuffer[batchCount - 1]))
            batchOrdered = false;
        controlSortBuffer[batchCount++] = event;
    }
    if (batchCount != 0) {
        // Sort only this drain, then merge into the pending ring without shifting its head.
        if (!batchOrdered) {
            std::sort(controlSortBuffer.begin(),
                      controlSortBuffer.begin() + static_cast<std::ptrdiff_t>(batchCount),
                      liveEventLess);
        }

        if (pendingControlCount == 0) pendingControlHead = 0;
        const bool appendInOrder = pendingControlCount == 0 ||
            !liveEventLess(controlSortBuffer[0],
                pendingControls[(pendingControlHead + pendingControlCount - 1) % capacity]);
        if (appendInOrder) {
            for (std::size_t index = 0; index < batchCount; ++index)
                pendingControls[(pendingControlHead + pendingControlCount + index) % capacity] =
                    controlSortBuffer[index];
        } else {
            // Merge backwards so the occupied pending run is never overwritten unread.
            std::size_t oldIndex = pendingControlCount;
            std::size_t newIndex = batchCount;
            std::size_t output = pendingControlCount + batchCount;
            while (oldIndex != 0 && newIndex != 0) {
                const std::size_t oldPosition =
                    (pendingControlHead + oldIndex - 1) % capacity;
                const std::size_t outputPosition =
                    (pendingControlHead + output - 1) % capacity;
                if (liveEventLess(controlSortBuffer[newIndex - 1],
                                  pendingControls[oldPosition])) {
                    pendingControls[outputPosition] = pendingControls[oldPosition];
                    --oldIndex;
                } else {
                    pendingControls[outputPosition] = controlSortBuffer[newIndex - 1];
                    --newIndex;
                }
                --output;
            }
            while (newIndex != 0) {
                pendingControls[(pendingControlHead + output - 1) % capacity] =
                    controlSortBuffer[newIndex - 1];
                --newIndex;
                --output;
            }
        }
        pendingControlCount += batchCount;
    }
    controlRead.store(read, std::memory_order_release);
}

void Engine::Impl::applyPendingControls() noexcept {
    const std::size_t capacity = pendingControls.size();
    std::size_t consumed = 0;
    while (consumed < pendingControlCount &&
           pendingControls[(pendingControlHead + consumed) % capacity].frame <= monotonicFrame) {
        const LiveEvent event = pendingControls[(pendingControlHead + consumed) % capacity];
        ++consumed;
        if (event.generation != liveGeneration.load(std::memory_order_relaxed) ||
            (event.trackFader ? event.parameter >= tracks.size()
                              : event.parameter >= parameters.size())) continue;
        if (event.trackFader) {
            RuntimeTrack& track = tracks[event.parameter];
            if (event.order <= track.faderLastReleaseOrder) continue;
            if (event.setBaseValue) {
                track.baseFaderDb = event.value;
                track.faderTargetDb = std::clamp(event.value, -120.0, 120.0);
                track.faderLastReleaseOrder = event.order;
            } else if (event.releaseOverride) {
                track.faderTargetDb = std::clamp(track.baseFaderDb, -120.0, 120.0);
                track.faderLastReleaseOrder = event.order;
            } else {
                track.faderTargetDb = std::clamp(event.value, -120.0, 120.0);
            }
            continue;
        }
        RuntimeParameter& parameter = parameters[event.parameter];
        const bool processingEnabled = shouldProcessDevice(parameter.device);
        if (pdc && processingEnabled) pdc->liveHistory = true;
        if (event.setBaseValue) {
            const bool smoothBaseTransition = parameter.sampleDriven &&
                parameter.smoothingCoefficient > 0.0;
            parameter.initialValue = clampParameter(parameter, event.value);
            if (parameter.legacyParentIndex != kInvalid) {
                parameter.legacyParentIndex = kInvalid;
                parameter.sampleDriven = !parameter.automation.empty() ||
                                         !parameter.modulations.empty();
            }
            for (const std::uint32_t childIndex : parameter.legacyChildren) {
                RuntimeParameter& child = parameters[childIndex];
                if (child.legacyParentIndex == event.parameter)
                    child.initialValue = parameter.initialValue;
            }
            ++baseRevision;
            if (baseRevision == 0) ++baseRevision;
            parameter.liveOverride = false;
            parameter.liveValue = 0.0;
            parameter.lastReleaseOrder = event.order;
            if (smoothBaseTransition) {
                if (!std::isfinite(parameter.smoothedBaseValue))
                    parameter.smoothedBaseValue = parameter.baseNow;
                parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
                parameter.manualReleaseSmoothing = true;
            } else {
                parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
                parameter.manualReleaseSmoothing = false;
                parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
            }
            if (!processingEnabled) {
                updateParameter(event.parameter, timelineFrame);
            } else if (!parameter.sampleDriven) {
                if (smoothBaseTransition) {
                    parameter.smoothedValue = std::isfinite(parameter.lastApplied)
                        ? parameter.lastApplied : parameter.initialValue;
                    parameter.smoothingActive = false;
                    parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
                    parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
                    parameter.manualReleaseSmoothing = false;
                    activateSmoothing(event.parameter);
                } else {
                    parameter.baseNow = parameter.initialValue;
                    parameter.targetNow = parameter.initialValue;
                    parameter.smoothedValue = parameter.initialValue;
                    parameter.smoothingActive = false;
                    (void)applyParameter(event.parameter, parameter.initialValue);
                    publishParameter(event.parameter);
                }
            }
            continue;
        }
        if (event.releaseOverride) {
            const bool wasOverridden = parameter.liveOverride;
            const bool hadTransition = parameter.manualReleaseSmoothing;
            parameter.liveOverride = false;
            parameter.liveValue = 0.0;
            parameter.lastReleaseOrder = event.order;
            parameter.manualReleaseSmoothing = parameter.sampleDriven &&
                parameter.smoothingCoefficient > 0.0 && (wasOverridden || hadTransition);
            if (!parameter.manualReleaseSmoothing)
                parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
            if (!parameter.manualReleaseSmoothing)
                parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
            if (!processingEnabled) {
                updateParameter(event.parameter, timelineFrame);
            } else if (!parameter.sampleDriven) {
                if (parameter.smoothingCoefficient > 0.0) activateSmoothing(event.parameter);
                else updateParameter(event.parameter, timelineFrame);
            }
            continue;
        }
        // A cancel invalidates older gesture samples already queued for later frames.
        if (event.order <= parameter.lastReleaseOrder) continue;
        if (parameter.sampleDriven && parameter.smoothingCoefficient > 0.0 &&
            !parameter.liveOverride && !parameter.manualReleaseSmoothing)
            parameter.smoothedBaseValue = parameter.baseNow;
        parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
        parameter.manualReleaseSmoothing = false;
        parameter.liveOverride = true;
        parameter.liveValue = clampParameter(parameter, event.value);
        if (!processingEnabled) {
            updateParameter(event.parameter, timelineFrame);
        } else if (!parameter.sampleDriven) {
            if (parameter.smoothingCoefficient > 0.0) activateSmoothing(event.parameter);
            else updateParameter(event.parameter, timelineFrame);
        }
    }
    if (consumed == 0) return;
    pendingControlCount -= consumed;
    pendingControlHead = pendingControlCount == 0
        ? 0 : (pendingControlHead + consumed) % capacity;
}
bool Engine::Impl::preparePerformanceEvents(std::span<const PerformanceEvent> input,
                                           std::uint32_t frames) noexcept {
    performanceEventCount = 0;
    performanceEventCursor = 0;
    if (input.size() > performanceEvents.size()) return false;
    const auto eventLess = [](const QueuedPerformanceEvent& a,
                              const QueuedPerformanceEvent& b) noexcept {
        if (a.event.frameOffset != b.event.frameOffset)
            return a.event.frameOffset < b.event.frameOffset;
        if (a.event.sequence != b.event.sequence) return a.event.sequence < b.event.sequence;
        return a.inputOrder < b.inputOrder;
    };
    bool alreadyOrdered = true;
    std::size_t accepted = 0;
    for (std::size_t index = 0; index < input.size(); ++index) {
        const PerformanceEvent& event = input[index];
        if (event.frameOffset >= frames || !event.track || event.track.value >= tracks.size() ||
            (pdc && event.track.value >= pdc->tracks.size()) ||
            tracks[event.track.value].freezeLocked ||
            static_cast<std::uint8_t>(event.kind) > static_cast<std::uint8_t>(PerformanceEventKind::pitchBend) ||
            event.channel > 15U ||
            (event.sourceSlot >= kMidiSourceSlotCount &&
             event.sourceSlot != kUnspecifiedMidiSourceSlot)) {
            return false;
        }
        if (event.kind == PerformanceEventKind::noteOn || event.kind == PerformanceEventKind::noteOff) {
            if (event.token == 0 || (event.token & kPerformanceTokenBit) != 0 || event.pitch > 127U) return false;
            if (event.kind == PerformanceEventKind::noteOn &&
                (!std::isfinite(event.velocity) || event.velocity < 0.0F || event.velocity > 1.0F)) return false;
        }
        if (event.kind == PerformanceEventKind::sustain &&
            (!std::isfinite(event.controlValue) || event.controlValue < 0.0F || event.controlValue > 1.0F)) {
            return false;
        }
        if (event.kind == PerformanceEventKind::controlChange &&
            (event.controller > 127U || event.value > 127U)) return false;
        if (event.kind == PerformanceEventKind::allNotesOff &&
            event.controller == 120U && event.value > 127U) return false;
        if (event.internalControlReset &&
            (event.kind != PerformanceEventKind::controlChange || event.controller != 121U))
            return false;
        if (event.kind == PerformanceEventKind::pitchBend &&
            (event.controller != 0U || event.value > 16383U)) return false;
        if (!shouldProcessPerformance(event.track.value)) continue;
        performanceEvents[accepted] = {event, static_cast<std::uint32_t>(index)};
        if (accepted != 0 && eventLess(performanceEvents[accepted], performanceEvents[accepted - 1]))
            alreadyOrdered = false;
        ++accepted;
    }
    if (pdc && !pdc->hasPerformanceSpace(input)) return false;
    performanceEventCount = accepted;
    performanceEventCursor = 0;
    if (!alreadyOrdered)
        std::sort(performanceEvents.begin(), performanceEvents.begin() +
                  static_cast<std::ptrdiff_t>(performanceEventCount), eventLess);
    return true;
}
void Engine::Impl::compactPerformanceVoices() noexcept {
    if (!performanceCompactionPending) return;
    std::size_t retained = 0;
    for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
        if (!livePerformanceVoices[index].active) continue;
        if (retained != index) livePerformanceVoices[retained] = livePerformanceVoices[index];
        ++retained;
    }
    livePerformanceVoices.resize(retained);
    performanceCompactionPending = false;
}

void Engine::Impl::releasePerformanceVoice(std::size_t index, bool modularAlreadyReleased,
                                          bool boundModularRelease) noexcept {
    if (index >= livePerformanceVoices.size() || !livePerformanceVoices[index].active) return;
    const LivePerformanceVoice voice = livePerformanceVoices[index];
    const NoteToken token = voice.token | kPerformanceTokenBit;
    if (voice.track < tracks.size()) {
        for (const std::size_t deviceIndex : midiTrack(voice.track).devices) {
            if (!shouldProcessDevice(deviceIndex)) continue;
            RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->noteOff(token, voice.channel);
            } else if (device.kind == RuntimeKind::modular) {
                if (!modularAlreadyReleased &&
                    (!boundModularRelease ||
                     device.modularReleaseCount < device.modularVoiceLimit)) {
                    queueModularEvent(deviceIndex, {modular::EventType::note_off, 0, token,
                                                    voice.channel, voice.pitch, 0.0F, true,
                                                    voice.sourceSlot});
                    if (boundModularRelease) ++device.modularReleaseCount;
                }
            } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                if (auto* rack = std::get_if<DrumRack>(&device.state))
                    rack->noteOff(token, voice.channel);
            }
        }
    }
    livePerformanceVoices[index].releasePending = false;
    livePerformanceVoices[index].active = false;
    performanceCompactionPending = true;
}
bool Engine::Impl::releaseLivePerformanceForTrack(std::size_t trackIndex) noexcept {
    if (trackIndex >= tracks.size()) return false;
    if (!shouldProcessPerformance(trackIndex)) return true;
    if (pdc && !midiTarget) {
        for (const auto index : tracks[trackIndex].devices) {
            auto* midi = pdc->stages[index].midi.get();
            if (!midi) continue;
            midi->head = kNoPerformance;
            midiTarget = &midi->target;
            livePerformanceVoices.swap(midi->voices);
            (void)releaseLivePerformanceForTrack(trackIndex);
            livePerformanceVoices.swap(midi->voices);
            midiTarget = nullptr;
        }
        return true;
    }
    RuntimeTrack& track = midiTrack(trackIndex);
    track.performanceSustain.fill(false);
    track.performanceSustainBySource = {};
    for (const std::size_t deviceIndex : track.devices) {
        if (!shouldProcessDevice(deviceIndex)) continue;
        if (devices[deviceIndex].kind == RuntimeKind::modular) {
            devices[deviceIndex].modularReleaseCount = 0;
            for (std::uint8_t channel = 0; channel < 16U; ++channel)
                queueModularEvent(deviceIndex, {modular::EventType::all_notes_off, 0, 0,
                                                channel, 0, 0.0F, true});
        }
    }
    for (std::size_t index = livePerformanceVoices.size(); index != 0; --index) {
        const LivePerformanceVoice& voice = livePerformanceVoices[index - 1];
        if (voice.active && voice.track == trackIndex)
            releasePerformanceVoice(index - 1, true, true);
    }
    if (performanceCompactionPending) compactPerformanceVoices();
    resetChannelControlBank(trackIndex, true);
    return true;
}
bool Engine::Impl::hasLivePerformanceForTrack(std::size_t trackIndex) const noexcept {
    if (trackIndex >= tracks.size()) return false;
    if (!shouldProcessPerformance(trackIndex)) return false;
    const RuntimeTrack& track = tracks[trackIndex];
    if (pdc) {
        for (const auto index : track.devices) {
            const auto* midi = pdc->stages[index].midi.get();
            if (midi && (!midi->voices.empty() || midi->head != kNoPerformance ||
                std::any_of(midi->target.performanceSustain.begin(),
                            midi->target.performanceSustain.end(), [](bool down) { return down; })))
                return true;
        }
    }
    if (std::any_of(track.performanceSustain.begin(), track.performanceSustain.end(),
                    [](bool down) { return down; })) return true;
    for (const LivePerformanceVoice& voice : livePerformanceVoices)
        if (voice.active && voice.track == trackIndex) return true;
    for (const std::size_t deviceIndex : track.devices) {
        if (!shouldProcessDevice(deviceIndex)) continue;
        const RuntimeDevice& device = devices[deviceIndex];
        if (device.kind == RuntimeKind::synth) {
            const auto* synth = std::get_if<Synthesizer>(&device.state);
            if (synth == nullptr) continue;
            for (std::size_t voiceIndex = 0; voiceIndex < synth->maxVoices(); ++voiceIndex) {
                const SynthVoiceInfo voice = synth->inspectVoice(voiceIndex);
                if (voice.active && (voice.token & kPerformanceTokenBit) != 0) return true;
            }
        } else if (device.kind == RuntimeKind::modular) {
            const auto* state = std::get_if<ModularState>(&device.state);
            if (state != nullptr && state->renderer && state->renderer->active_voices() != 0) return true;
        } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
            const auto* rack = std::get_if<DrumRack>(&device.state);
            if (rack == nullptr) continue;
            for (std::size_t voiceIndex = 0; voiceIndex < rack->maxVoices(); ++voiceIndex) {
                const SamplerVoiceInfo voice = rack->inspectVoice(voiceIndex);
                if (voice.active && (voice.token & kPerformanceTokenBit) != 0) return true;
            }
        }
    }
    return false;
}



void Engine::Impl::releasePerformanceToken(std::size_t track, std::uint64_t token,
                                           std::uint8_t channel) noexcept {
    for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
        const LivePerformanceVoice& voice = livePerformanceVoices[index];
        if (voice.active && !voice.releasePending && voice.track == track &&
            voice.token == token && voice.channel == channel) {
            if (midiTrack(track).performanceSustainBySource[channel]
                [midiSourceIndex(voice.sourceSlot)]) {
                const NoteToken modularToken = token | kPerformanceTokenBit;
                for (const std::size_t deviceIndex : midiTrack(track).devices) {
                    if (deviceIndex < devices.size() &&
                        devices[deviceIndex].kind == RuntimeKind::modular)
                        queueModularEvent(deviceIndex, {modular::EventType::note_off, 0,
                                                        modularToken, channel, voice.pitch, 0.0F,
                                                        true, voice.sourceSlot});
                }
                livePerformanceVoices[index].releasePending = true;
            } else {
                releasePerformanceVoice(index);
            }
            return;
        }
    }
}

void Engine::Impl::handlePerformanceEvent(const PerformanceEvent& event) noexcept {
    if (!event.track || event.track.value >= tracks.size()) return;
    const std::size_t trackIndex = event.track.value;
    if (!shouldProcessPerformance(trackIndex)) return;
    ++tracks[trackIndex].stats.dispatchedEvents;
    RuntimeTrack& track = midiTrack(trackIndex);
    switch (event.kind) {
    case PerformanceEventKind::noteOn: {
        if (event.velocity <= 0.0F) {
            releasePerformanceToken(trackIndex, event.token, event.channel);
            return;
        }
        std::size_t reusableVoice = kInvalid;
        std::size_t currentVoice = kInvalid;
        for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
            const LivePerformanceVoice& existing = livePerformanceVoices[index];
            if (!existing.active || existing.track != trackIndex || existing.token != event.token)
                continue;
            if (!existing.releasePending) currentVoice = index;
            else if (existing.channel == event.channel) reusableVoice = index;
        }
        if (currentVoice != kInvalid &&
            livePerformanceVoices[currentVoice].channel != event.channel)
            releasePerformanceToken(trackIndex, event.token,
                                    livePerformanceVoices[currentVoice].channel);
        if (currentVoice != kInvalid &&
            livePerformanceVoices[currentVoice].channel == event.channel) {
            reusableVoice = currentVoice;
        }
        if (reusableVoice != kInvalid) {
            LivePerformanceVoice& replaced = livePerformanceVoices[reusableVoice];
            replaced.pitch = event.pitch;
            replaced.velocity = event.velocity;
            replaced.releasePending = false;
            replaced.sourceSlot = event.sourceSlot;
        }
        if (reusableVoice == kInvalid &&
            livePerformanceVoices.size() >= livePerformanceVoices.capacity() &&
            performanceCompactionPending) compactPerformanceVoices();
        if (reusableVoice == kInvalid &&
            livePerformanceVoices.size() >= livePerformanceVoices.capacity()) {
            droppedPerformanceStarts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (reusableVoice == kInvalid)
            livePerformanceVoices.push_back({trackIndex, event.token, event.channel, event.pitch,
                                             event.velocity, false, true, event.sourceSlot});
        {
            const NoteToken token = event.token | kPerformanceTokenBit;
            for (const std::size_t deviceIndex : track.devices) {
                if (!shouldProcessDevice(deviceIndex)) continue;
                RuntimeDevice& device = devices[deviceIndex];
                if (device.kind == RuntimeKind::synth) {
                    if (auto* synth = std::get_if<Synthesizer>(&device.state))
                        synth->noteOn(event.channel, token, event.pitch, event.velocity,
                                      event.sourceSlot);
                } else if (device.kind == RuntimeKind::modular) {
                    queueModularEvent(deviceIndex, {modular::EventType::note_on, 0, token,
                                                    event.channel, event.pitch, event.velocity,
                                                    true, event.sourceSlot});
                } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                    if (auto* rack = std::get_if<DrumRack>(&device.state))
                        rack->noteOn(event.channel, token, event.pitch, event.velocity,
                                     event.sourceSlot);
                }
            }
        }
        return;
    }
    case PerformanceEventKind::noteOff:
        releasePerformanceToken(trackIndex, event.token, event.channel);
        return;
    case PerformanceEventKind::sustain: {
        const bool down = event.controlValue >= 0.5F;
        auto& sourcePedals = track.performanceSustainBySource[event.channel];
        bool changed = false;
        if (event.sourceSlot == kUnspecifiedMidiSourceSlot) {
            changed = std::any_of(sourcePedals.begin(), sourcePedals.end(),
                                  [down](bool state) { return state != down; });
            sourcePedals.fill(down);
        } else {
            bool& sourcePedal = sourcePedals[midiSourceIndex(event.sourceSlot)];
            changed = sourcePedal != down;
            sourcePedal = down;
        }
        if (!changed) return;
        track.performanceSustain[event.channel] =
            std::any_of(sourcePedals.begin(), sourcePedals.end(),
                        [](bool state) { return state; });
        track.performanceControls.values[event.channel][64U] =
            track.performanceSustain[event.channel] ? 127U : 0U;
        track.performanceControls.active[event.channel][64U] = true;
        queueTrackModularEvent(trackIndex, {modular::EventType::sustain_pedal, 0, 0,
                                            event.channel, 0, down ? 1.0F : 0.0F, true,
                                            event.sourceSlot});
        if (!down) {
            for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
                const LivePerformanceVoice& voice = livePerformanceVoices[index];
                if (voice.active && voice.track == trackIndex && voice.channel == event.channel &&
                    (event.sourceSlot == kUnspecifiedMidiSourceSlot ||
                     voice.sourceSlot == event.sourceSlot) &&
                    voice.releasePending) {
                    releasePerformanceVoice(index, true);
                }
            }
        }
        return;
    }
    case PerformanceEventKind::allNotesOff: {
        if (event.controller == 120U) {
            applyChannelControl(trackIndex, event.channel,
                                MidiControlKind::controlChange, 120U, event.value,
                                true, true, false, event.sourceSlot);
            return;
        }
        auto& sourcePedals = track.performanceSustainBySource[event.channel];
        if (event.sourceSlot == kUnspecifiedMidiSourceSlot)
            sourcePedals.fill(false);
        else
            sourcePedals[midiSourceIndex(event.sourceSlot)] = false;
        track.performanceSustain[event.channel] =
            std::any_of(sourcePedals.begin(), sourcePedals.end(),
                        [](bool down) { return down; });
        track.performanceControls.values[event.channel][64U] =
            track.performanceSustain[event.channel] ? 127U : 0U;
        track.performanceControls.active[event.channel][64U] = true;
        for (const std::size_t deviceIndex : track.devices) {
            if (deviceIndex < devices.size() && devices[deviceIndex].kind == RuntimeKind::modular) {
                queueModularEvent(deviceIndex, {modular::EventType::all_notes_off, 0, 0,
                                                event.channel, 0, 0.0F, true,
                                                event.sourceSlot});
            }
        }
        for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
            const LivePerformanceVoice& voice = livePerformanceVoices[index];
            if (voice.active && voice.track == trackIndex && voice.channel == event.channel &&
                (event.sourceSlot == kUnspecifiedMidiSourceSlot ||
                 voice.sourceSlot == event.sourceSlot))
                releasePerformanceVoice(index, true);
        }
        return;
    }
    case PerformanceEventKind::controlChange:
        applyChannelControl(trackIndex, event.channel, MidiControlKind::controlChange,
                            event.controller, event.value, true,
                            !event.internalControlReset, event.internalControlReset,
                            event.sourceSlot);
        return;
    case PerformanceEventKind::pitchBend:
        applyChannelControl(trackIndex, event.channel, MidiControlKind::pitchBend,
                            0U, event.value, true, true, false, event.sourceSlot);
        return;
    }
}

void Engine::Impl::replayLivePerformanceVoices() noexcept {
    for (RuntimeDevice& device : devices) device.modularReplayCount = 0;
    if (midiTarget != nullptr) {
        for (const std::size_t deviceIndex : midiTarget->devices) {
            if (!shouldProcessDevice(deviceIndex) ||
                devices[deviceIndex].kind != RuntimeKind::modular)
                continue;
            for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                queueModularPedalState(deviceIndex, channel,
                                       midiTarget->performanceSustainBySource[channel]);
            }
        }
    } else {
        for (const RuntimeTrack& track : tracks) {
            for (const std::size_t deviceIndex : track.devices) {
                if (!shouldProcessDevice(deviceIndex) ||
                    devices[deviceIndex].kind != RuntimeKind::modular)
                    continue;
                for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                    queueModularPedalState(deviceIndex, channel,
                                           track.performanceSustainBySource[channel]);
                }
            }
        }
    }
    for (std::size_t index = livePerformanceVoices.size(); index != 0; --index) {
        const LivePerformanceVoice& voice = livePerformanceVoices[index - 1];
        if (!voice.active || voice.track >= tracks.size()) continue;
        const NoteToken token = voice.token | kPerformanceTokenBit;
        for (const std::size_t deviceIndex : midiTrack(voice.track).devices) {
            if (!shouldProcessDevice(deviceIndex)) continue;
            RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->noteOn(voice.channel, token, voice.pitch, voice.velocity,
                                  voice.sourceSlot);
            } else if (device.kind == RuntimeKind::modular) {
                if (device.modularReplayCount >= device.modularVoiceLimit) continue;
                queueModularEvent(deviceIndex, {modular::EventType::note_on, 0, token,
                                                voice.channel, voice.pitch, voice.velocity, true,
                                                voice.sourceSlot});
                if (voice.releasePending)
                    queueModularEvent(deviceIndex, {modular::EventType::note_off, 0, token,
                                                    voice.channel, voice.pitch, 0.0F, true,
                                                    voice.sourceSlot});
                ++device.modularReplayCount;
            } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                if (auto* rack = std::get_if<DrumRack>(&device.state))
                    rack->noteOn(voice.channel, token, voice.pitch, voice.velocity,
                                 voice.sourceSlot);
            }
        }
    }
}

void Engine::Impl::applyPerformanceEventsAt(std::uint32_t blockOffset) noexcept {
    while (performanceEventCursor < performanceEventCount &&
           performanceEvents[performanceEventCursor].event.frameOffset <= blockOffset) {
        const PerformanceEvent& event = performanceEvents[performanceEventCursor++].event;
        handlePerformanceEvent(event);
    }
}

void Engine::Impl::beginProbeBlock(std::uint32_t frames, bool capture) noexcept {
    currentProbeBlockFrames = frames;
    probeCaptureBlock = capture && frames != 0 && !probes.empty();
    activeProbeIndices.clear();
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        RuntimeDevice& device = devices[deviceIndex];
        if (!tracks[device.track].processingEnabled) {
            if (device.probeTapsEnabled) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->enable_taps(false);
                device.probeTapsEnabled = false;
            }
            continue;
        }
        if (device.probeVoiceCache.empty()) continue;
        if (pdc && !pdc->stages[deviceIndex].active) {
            if (device.probeTapsEnabled) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->enable_taps(false);
                device.probeTapsEnabled = false;
            }
            continue;
        }
        bool tapsNeeded = pdc && frames != 0 && pdc->stages[deviceIndex].output < pdc->latency;
        if (probeCaptureBlock && !tapsNeeded) {
            for (const std::uint32_t probeIndex : probesByDevice[deviceIndex]) {
                const RuntimeProbe& probe = *probes[probeIndex];
                if (probe.sourceKind == ProbeSourceKind::voice &&
                    probe.subscribed.load(std::memory_order_acquire)) {
                    tapsNeeded = true;
                    break;
                }
            }
        }
        if (device.probeTapsEnabled != tapsNeeded) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state))
                synth->enable_taps(tapsNeeded);
            device.probeTapsEnabled = tapsNeeded;
        }
        std::fill(device.probeVoiceCacheOffset.begin(),
                  device.probeVoiceCacheOffset.end(), kInvalid);
    }

    for (std::size_t index = 0; index < probes.size(); ++index) {
        RuntimeProbe& probe = *probes[index];
        if (probe.lastBlockCaptured && probe.lastReadSequence < probe.blockSequence)
            probe.droppedFrames += probe.lastCapturedFrames;
        probe.captureThisBlock = probeCaptureBlock &&
            probe.subscribed.load(std::memory_order_acquire);
        probe.lastBlockCaptured = probe.captureThisBlock;
        if (probe.captureThisBlock || (pdc && frames && !pdc->probes[index].data.empty()))
            activeProbeIndices.push_back(static_cast<std::uint32_t>(index));
        if (!probe.captureThisBlock) {
            probe.frameCount = 0;
            probe.lastCapturedFrames = 0;
            continue;
        }
        if (probe.blockSequence != std::numeric_limits<std::uint64_t>::max())
            ++probe.blockSequence;
        probe.firstTimelineFrame = timelineFrame;
        probe.firstMonotonicFrame = monotonicFrame;
        probe.frameCount = frames;
        probe.lastCapturedFrames = frames;
    }
    probeCaptureBlock = !activeProbeIndices.empty();
}

void Engine::Impl::captureProbeSamples(std::uint32_t blockOffset) noexcept {
    if (!probeCaptureBlock || blockOffset >= currentProbeBlockFrames) return;
    for (const std::uint32_t probeIndex : activeProbeIndices) {
        RuntimeProbe& probe = *probes[probeIndex];
        ProbeSample sample;
        sample.timelineFrame = timelineFrame;
        sample.monotonicFrame = monotonicFrame;
        switch (probe.sourceKind) {
        case ProbeSourceKind::tap:
            if (probe.tapIndex >= taps.size()) continue;
            sample.stereo = taps[probe.tapIndex].samples[blockOffset];
            break;
        case ProbeSourceKind::envelopeOut: {
            if (probe.deviceIndex >= devices.size()) continue;
            const auto* envelope = std::get_if<EnvelopeFollower>(&devices[probe.deviceIndex].state);
            if (envelope == nullptr) continue;
            sample.value = envelope->normalized_output();
            break;
        }
        case ProbeSourceKind::gainReduction: {
            if (probe.deviceIndex >= devices.size()) continue;
            const RuntimeDevice& device = devices[probe.deviceIndex];
            if (const auto* compressor = std::get_if<Compressor>(&device.state))
                sample.value = compressor->gain_reduction_db();
            else if (const auto* gain = std::get_if<Gain>(&device.state))
                sample.value = gain->gain_reduction_db();
            else if (const auto* mastering = std::get_if<MasteringProcessor>(&device.state))
                sample.value = mastering->gain_reduction_db();
            else
                continue;
            break;
        }
        case ProbeSourceKind::voice: {
            if (probe.deviceIndex >= devices.size()) continue;
            RuntimeDevice& device = devices[probe.deviceIndex];
            if (probe.voiceIndex >= device.probeVoiceCache.size()) continue;
            if (device.probeVoiceCacheOffset[probe.voiceIndex] != blockOffset) {
                const auto* synth = std::get_if<Synthesizer>(&device.state);
                if (synth == nullptr) continue;
                device.probeVoiceCache[probe.voiceIndex] = synth->inspectVoice(probe.voiceIndex);
                device.probeVoiceCacheOffset[probe.voiceIndex] = blockOffset;
            }
            const SynthVoiceInfo& voice = device.probeVoiceCache[probe.voiceIndex];
            sample.active = voice.active;
            if (!voice.active) break;
            sample.voiceToken = voice.token;
            sample.channel = static_cast<std::uint8_t>(voice.channel);
            sample.pitch = voice.midiNote;
            switch (probe.voiceField) {
            case VoiceProbeField::oscillator1: sample.stereo = voice.oscillator1Tap; break;
            case VoiceProbeField::oscillator2: sample.stereo = voice.oscillator2Tap; break;
            case VoiceProbeField::sub: sample.stereo = voice.subTap; break;
            case VoiceProbeField::filterInput: sample.stereo = voice.filterInputTap; break;
            case VoiceProbeField::filterOutput: sample.stereo = voice.filterOutputTap; break;
            case VoiceProbeField::voiceOutput: sample.stereo = voice.voiceOutputTap; break;
            case VoiceProbeField::envelope1: sample.value = voice.envelope; break;
            case VoiceProbeField::envelope2: sample.value = voice.envelope2; break;
            case VoiceProbeField::outputPeak: sample.value = voice.outputPeak; break;
            case VoiceProbeField::midiNote: sample.value = voice.midiNote; break;
            case VoiceProbeField::frequencyHz: sample.value = voice.frequencyHz; break;
            case VoiceProbeField::targetFrequencyHz: sample.value = voice.targetFrequencyHz; break;
            case VoiceProbeField::oscillator1Phase:
                sample.value = voice.oscillatorPhases[0][probe.voiceSubIndex];
                break;
            case VoiceProbeField::oscillator2Phase:
                sample.value = voice.oscillatorPhases[1][probe.voiceSubIndex];
                break;
            case VoiceProbeField::subPhase: sample.value = voice.subPhase; break;
            case VoiceProbeField::voiceLfo1Phase: sample.value = voice.voiceLfoPhases[0]; break;
            case VoiceProbeField::voiceLfo2Phase: sample.value = voice.voiceLfoPhases[1]; break;
            case VoiceProbeField::modulationContribution:
                sample.value = voice.modulationContributions[probe.voiceSubIndex];
                break;
            }
            break;
        }
        }
        if (pdc && probe.sourceKind != ProbeSourceKind::tap) {
            auto& history = pdc->probes[probeIndex];
            if (!history.data.empty()) sample = history.align(pdc->tick, sample);
            if (pdc->tick < pdc->latency) {
                sample = {};
                sample.active = false;
            }
            sample.timelineFrame = timelineFrame;
            sample.monotonicFrame = monotonicFrame;
        }
        if (!probe.captureThisBlock) continue;
        probe.samples[blockOffset] = sample;
    }
}

#include "pdc.inc"

template<bool Aligned>
void Engine::Impl::processSample(Stereo& output, std::uint32_t blockOffset, bool monitorOnly) noexcept {
    if constexpr (!Aligned) {
        std::fill(accum.begin(), accum.end(), Stereo{});
        std::fill(sidechainAccum.begin(), sidechainAccum.end(), Stereo{});
        std::fill(preFader.begin(), preFader.end(), Stereo{});
        std::fill(postFader.begin(), postFader.end(), Stereo{});
        if (!stopped && !monitorOnly) dispatchEvents();
        applyPerformanceEventsAt(blockOffset);
        const auto tempoContext = clock->at_frame(timelineFrame);
        if (monitorOnly) {
            if (!monitorClockActive) monitorQuarterPosition = tempoContext.qn;
            monitorClockActive = true;
            currentQuarterPosition = monitorQuarterPosition;
            currentBpm = clock->bpm_at_qn(monitorQuarterPosition);
        } else {
            monitorClockActive = false;
            currentQuarterPosition = tempoContext.qn;
            currentBpm = tempoContext.bpm;
        }
    }
    auto writeTap = [&](std::size_t tapIndex, Stereo value) {
        taps[tapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = value;
        if constexpr (Aligned) {
            auto& port = pdc->ports[tapIndex];
            if (port.active) port.history.write(pdc->tick, value);
        }
    };
    for (const std::size_t trackIndex : topoOrder) {
        RuntimeTrack& track = tracks[trackIndex];
        if (!shouldProcessTrack(trackIndex)) {
            const Stereo silence{};
            if (!track.stats.frozen) writeTap(track.dryTapIndex, silence);
            writeTap(track.preTapIndex, silence);
            writeTap(track.tapIndex, silence);
            for (const std::size_t deviceIndex : track.devices) {
                RuntimeDevice& device = devices[deviceIndex];
                writeTap(device.dryTapIndex, silence);
                writeTap(device.tapIndex, silence);
            }
            continue;
        }
        Stereo signal{};
        auto frame = timelineFrame;
        bool arrangement = !stopped && !monitorOnly;
        if constexpr (Aligned) {
            const auto& bus = pdc->tracks[trackIndex];
            if (pdc->tick < bus.input) continue;
            const auto& tag = pdc->tags.read(pdc->tick, bus.input);
            frame = tag.frame;
            arrangement = tag.arrangement;
            signal = mixInputs(bus.inputs, bus.input);
        } else {
            signal = accum[trackIndex];
        }
        if (track.frozenPcm) {
            // Already aligned pre-fader PCM replaces the entire source sum.
            // A stop can continue the verified tail, never unread program audio.
            signal = {};
            if (arrangement) track.frozenNext = frame;
            const bool storedTail = (stopped || (pdc && pdc->tail)) &&
                track.frozenNext >= track.model.preFaderFreeze->programEndFrame;
            if ((arrangement || storedTail) && track.frozenNext < track.frozenFrames) {
                signal = track.frozenPcm[track.frozenNext++];
                ++track.stats.frozenReads;
            }
        } else if (arrangement) {
            for (const std::size_t clipIndex : track.clips) {
                const Stereo sample = readClip(clips[clipIndex], frame);
                signal.l += sample.l;
                signal.r += sample.r;
            }
        }
        bool trackDryCaptured = false;
        for (const std::size_t deviceIndex : track.devices) {
            RuntimeDevice& device = devices[deviceIndex];
            bool observeInputOnly = false;
            if constexpr (Aligned) {
                auto& stage = pdc->stages[deviceIndex];
                if (!shouldProcessDevice(deviceIndex) && !stage.observeInput) {
                    writeTap(device.dryTapIndex, {});
                    writeTap(device.tapIndex, {});
                    continue;
                }
                observeInputOnly = !shouldProcessDevice(deviceIndex);
                if (!stage.feed.data.empty()) signal = stage.feed.align(pdc->tick, signal);
                if (pdc->tick < stage.input) {
                    writeTap(device.dryTapIndex, {});
                    writeTap(device.tapIndex, {});
                    continue;
                }
                const auto& tag = pdc->tags.read(pdc->tick, stage.input);
                frame = tag.frame;
                currentQuarterPosition = tag.quarter;
                currentBpm = tag.bpm;
                if (!observeInputOnly) stageBoundary(deviceIndex, tag);
            } else if (pdcPrunedRoutes && !shouldProcessDevice(deviceIndex)) {
                if (device.pdcDryTapRequired) {
                    writeTap(device.dryTapIndex, signal);
                    if (!trackDryCaptured &&
                        device.kind != RuntimeKind::synth &&
                        device.kind != RuntimeKind::modular &&
                        device.kind != RuntimeKind::drums &&
                        device.kind != RuntimeKind::sampler) {
                        writeTap(track.dryTapIndex, signal);
                        trackDryCaptured = true;
                    }
                } else {
                    writeTap(device.dryTapIndex, {});
                }
                writeTap(device.tapIndex, {});
                continue;
            }
            if (observeInputOnly) {
                writeTap(device.dryTapIndex, signal);
                if (!trackDryCaptured &&
                    device.kind != RuntimeKind::synth &&
                    device.kind != RuntimeKind::modular &&
                    device.kind != RuntimeKind::drums &&
                    device.kind != RuntimeKind::sampler) {
                    writeTap(track.dryTapIndex, signal);
                    trackDryCaptured = true;
                }
                writeTap(device.tapIndex, {});
                continue;
            }
            ++track.stats.deviceCalls;
            for (const std::uint32_t parameterIndex : device.sampleParameters) updateParameter(parameterIndex, frame);
            for (std::size_t activeIndex = 0; activeIndex < device.activeSmoothParameters.size();) {
                const std::uint32_t parameterIndex = device.activeSmoothParameters[activeIndex];
                updateParameter(parameterIndex, frame);
                if (!parameters[parameterIndex].smoothingActive) {
                    device.activeSmoothParameters[activeIndex] = device.activeSmoothParameters.back();
                    device.activeSmoothParameters.pop_back();
                } else {
                    ++activeIndex;
                }
            }
            if (device.kind == RuntimeKind::mastering) syncMasteringSettings(deviceIndex);
            writeTap(device.dryTapIndex, signal);
            Stereo deviceOutput{};
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
                    synth->set_sync_context(currentBpm, static_cast<double>(currentQuarterPosition));
                    deviceOutput = synth->renderSample();
                    pollDeviceFault(deviceIndex);
                    signal.l += deviceOutput.l;
                    signal.r += deviceOutput.r;
                }
            } else if (device.kind == RuntimeKind::modular) {
                float mono{};
                if (auto* state = std::get_if<ModularState>(&device.state);
                    state != nullptr && state->renderer) {
                    const bool rendered = state->renderer->render(
                        &mono, 1, std::span<const modular::MidiEvent>(device.modularEvents));
                    if (!rendered) mono = 0.0F;
                }
                device.modularEvents.clear();
                if (!std::isfinite(mono)) {
                    mono = 0.0F;
                    pushFault(deviceIndex,
                              static_cast<std::uint8_t>(EffectFaultCode::non_finite_output));
                }
                pollDeviceFault(deviceIndex);
                const float levelled = mono * device.modularLevel;
                deviceOutput = {levelled, levelled};
                signal.l += levelled;
                signal.r += levelled;
            } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                std::fill(device.laneOutput.begin(), device.laneOutput.end(), Stereo{});
                if (auto* rack = std::get_if<DrumRack>(&device.state)) {
                    rack->renderSample(device.laneOutput);
                    pollDeviceFault(deviceIndex);
                    if (!device.laneOutput.empty()) {
                        deviceOutput = device.laneOutput[0];
                        signal.l += deviceOutput.l;
                        signal.r += deviceOutput.r;
                    }
                    if constexpr (Aligned) {
                        const auto first = pdc->stages[deviceIndex].firstLane;
                        for (std::size_t lane = 1; lane < device.laneOutput.size(); ++lane)
                            if (pdc->ports[first + lane].active)
                                pdc->ports[first + lane].history.write(pdc->tick, device.laneOutput[lane]);
                    } else {
                        for (std::size_t lane = 1; lane < device.laneOutput.size(); ++lane) {
                            if (lane >= device.laneOutputEnabled.size() ||
                                device.laneOutputEnabled[lane] == 0U) continue;
                            const std::size_t targetTrack = device.laneTargetTracks[lane];
                            accum[targetTrack].l += device.laneOutput[lane].l;
                            accum[targetTrack].r += device.laneOutput[lane].r;
                        }
                    }
                }
            } else {
                if (!trackDryCaptured) {
                    writeTap(track.dryTapIndex, signal);
                    trackDryCaptured = true;
                }
                const Stereo detector = Aligned ? alignedDetector(deviceIndex) : sidechainFor(deviceIndex);
                const Stereo* detectorPtr = device.consumesDetector ? &detector : nullptr;
                if constexpr (Aligned) {
                    const auto& stage = pdc->stages[deviceIndex];
                    signal = stage.output != stage.input ? alignedLimiter(deviceIndex, signal)
                                                        : processEffect(deviceIndex, signal, detectorPtr);
                } else {
                    signal = processEffect(deviceIndex, signal, detectorPtr);
                }
                deviceOutput = signal;
                pollDeviceFault(deviceIndex);
            }
            if (!device.globalSourceIds.empty()) publishModulationSources(deviceIndex);
            writeTap(device.tapIndex, deviceOutput);
        }
        if (!trackDryCaptured && !track.frozenPcm) {
            writeTap(track.dryTapIndex, signal);
        }
        bool incompleteOutput = false;
        if constexpr (Aligned)
            incompleteOutput = !pdc->tracks[trackIndex].complete;
        else if (pdcPrunedRoutes)
            incompleteOutput = !track.pdcComplete;
        if (incompleteOutput) {
            const Stereo silence{};
            preFader[trackIndex] = silence;
            postFader[trackIndex] = silence;
            writeTap(track.preTapIndex, silence);
            writeTap(track.tapIndex, silence);
            continue;
        }
        preFader[trackIndex] = signal;
        writeTap(track.preTapIndex, signal);
        const double faderDelta = track.faderTargetDb - track.smoothedFaderDb;
        if (std::abs(faderDelta) <= 1.0e-6) {
            track.smoothedFaderDb = track.faderTargetDb;
        } else {
            track.smoothedFaderDb += faderDelta * track.faderSmoothingCoefficient;
        }
        Stereo post = track.model.enabled ? faderPan(track, signal) : Stereo{};
        if (track.model.muted || track.mutedByOption) post = {};
        postFader[trackIndex] = post;
        writeTap(track.tapIndex, post);
        if constexpr (Aligned) {
            continue;
        }
        for (const Route& route : track.sends) {
            const Stereo source = route.preFader ? preFader[trackIndex] : postFader[trackIndex];
            const Stereo scaled{static_cast<float>(source.l * route.gain), static_cast<float>(source.r * route.gain)};
            if (route.detectorEnabled) {
                sidechainAccum[route.target].l += scaled.l;
                sidechainAccum[route.target].r += scaled.r;
            } else if (route.audioEnabled) {
                accum[route.target].l += scaled.l;
                accum[route.target].r += scaled.r;
            }
        }
        if (track.audioOutputEnabled) {
            accum[track.outputTrack].l += post.l;
            accum[track.outputTrack].r += post.r;
        }
    }
    output = postFader[masterTrack];
    writeTap(masterTapIndex, output);
    if constexpr (!Aligned) {
        if (probeCaptureBlock) captureProbeSamples(blockOffset);
    }
}

void Engine::Impl::processRange(float* left, float* right, std::uint32_t frames,
                                bool loopEnabled, bool advanceOutputFrame, bool monitorOnly) noexcept {
    if (pdc) {
        processPdcRange(left, right, frames, advanceOutputFrame, monitorOnly);
        return;
    }
    lastTapFrames = 0;
    beginProbeBlock(frames, advanceOutputFrame);
    for (std::uint32_t offset = 0; offset < frames; ++offset) {
        if (!stopped && exclusiveEnd && timelineFrame >= *exclusiveEnd) stop(true);
        if (advanceOutputFrame) {
            drainControlQueue();
            applyPendingControls();
        }
        Stereo sample{};
        processSample<false>(sample, offset, monitorOnly);
        left[offset] = sample.l;
        right[offset] = sample.r;
        if (monitorOnly) {
            monitorQuarterPosition += static_cast<long double>(currentBpm) /
                                      (60.0L * static_cast<long double>(config.sampleRate));
        }
        ++lastTapFrames;
        if (!stopped && !monitorOnly) ++timelineFrame;
        if (advanceOutputFrame) ++monotonicFrame;
        publishedTimeline.store(timelineFrame, std::memory_order_release);
        if (advanceOutputFrame) publishedMonotonic.store(monotonicFrame, std::memory_order_release);
        if (!monitorOnly && loopEnabled && loopActive && timelineFrame >= loop.endFrame) {
            if (loop.mode == LoopMode::restartFromPreRoll) {
                restoreCheckpoint();
            } else {
                for (RuntimeDevice& device : devices) {
                    if (device.kind == RuntimeKind::synth) {
                        if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
                            synth->latch_tail_controls();
                            synth->allNotesOff(false);
                        }
                    } else if (device.kind == RuntimeKind::modular) {
                        if (auto* state = std::get_if<ModularState>(&device.state))
                            if (state->renderer) state->renderer->all_notes_off();
                    } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                        if (auto* rack = std::get_if<DrumRack>(&device.state)) {
                            rack->latch_tail_controls();
                            rack->allNotesOff(false);
                        }
                    }
                }
                timelineFrame = loop.startFrame;
                eventCursor = static_cast<std::size_t>(std::lower_bound(events.begin(), events.end(), timelineFrame,
                    [](const ScheduledEvent& event, std::uint64_t frame) { return event.frame < frame; }) - events.begin());
                for (const LoopControlChannel changed : loopArrangementChangedChannels) {
                    if (changed.track < loopArrangementControls.size())
                        restoreLoopArrangementControlChannel(changed.track, changed.channel,
                                                             loopArrangementControls[changed.track]);
                }
                replayLivePerformanceVoices();
                publishedTimeline.store(timelineFrame, std::memory_order_release);
            }
        }
    }
}
void Engine::Impl::renderDiscard(std::uint64_t frames,
                                 const std::stop_token& stopToken) noexcept {
    performanceEventCount = 0;
    performanceEventCursor = 0;
    while (frames != 0 && !stopToken.stop_requested()) {
        const std::uint32_t amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, config.maxFrames));
        processRange(seekLeft.data(), seekRight.data(), amount, false, false);
        frames -= amount;
    }
}

bool Engine::Impl::resetState(bool keepInput) noexcept {
    beginProbeBlock(0, false);
    if (pdc) resetPdc();
    livePerformanceVoices.clear();
    performanceCompactionPending = false;
    for (RuntimeTrack& track : tracks) {
        track.frozenNext = 0;
        track.performanceSustain.fill(false);
        track.performanceSustainBySource = {};
        track.arrangementControls = ChannelControlState{};
        track.performanceControls = ChannelControlState{};
    }
    for (RuntimeDevice& device : devices) {
        switch (device.kind) {
        case RuntimeKind::synth: resetNodeIfPresent<Synthesizer>(device.state); break;
        case RuntimeKind::modular: resetNodeIfPresent<ModularState>(device.state); break;
        case RuntimeKind::sampler:
        case RuntimeKind::drums: resetNodeIfPresent<DrumRack>(device.state); break;
        case RuntimeKind::envelope: resetNodeIfPresent<EnvelopeFollower>(device.state); break;
        case RuntimeKind::filter: resetNodeIfPresent<Filter>(device.state); break;
        case RuntimeKind::gain: resetNodeIfPresent<Gain>(device.state); break;
        case RuntimeKind::saturation: resetNodeIfPresent<Saturation>(device.state); break;
        case RuntimeKind::reverb: resetNodeIfPresent<Reverb>(device.state); break;
        case RuntimeKind::equalizer: resetNodeIfPresent<Equalizer>(device.state); break;
        case RuntimeKind::compressor: resetNodeIfPresent<Compressor>(device.state); break;
        case RuntimeKind::delay: resetNodeIfPresent<Delay>(device.state); break;
        case RuntimeKind::limiter: resetNodeIfPresent<Limiter>(device.state); break;
        case RuntimeKind::stereoWidth: resetNodeIfPresent<StereoWidth>(device.state); break;
        case RuntimeKind::lfo: resetNodeIfPresent<Lfo>(device.state); break;
        case RuntimeKind::macro: resetNodeIfPresent<Macro>(device.state); break;
        case RuntimeKind::mastering:
            resetNodeIfPresent<MasteringProcessor>(device.state);
            device.masteringSettingsDirty = false;
            break;
        }
        device.modularEvents.clear();
        device.latestOutput = 0.0F;
        device.activeSmoothParameters.clear();
        std::fill(device.globalSourceValues.begin(), device.globalSourceValues.end(), 0.0F);
        for (std::size_t port = 0; port < device.globalSourceValues.size(); ++port) {
            publishedModulationSources[device.publishedSourceOffset + port].store(0.0F, std::memory_order_relaxed);
        }
    }
    for (RuntimeParameter& parameter : parameters) {
        if (parameter.legacyParentIndex != kInvalid)
            parameter.initialValue = parameters[parameter.legacyParentIndex].initialValue;
    }
    for (RuntimeParameter& parameter : parameters) {
        parameter.liveOverride = false;
        parameter.liveValue = 0.0;
        if (!keepInput) parameter.lastReleaseOrder = 0;
        parameter.lastApplied = std::numeric_limits<double>::quiet_NaN();
        parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
        parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
        parameter.manualReleaseSmoothing = false;
        parameter.smoothedValue = parameter.initialValue;
        parameter.smoothingActive = false;
        parameter.baseNow = parameter.initialValue;
        parameter.targetNow = parameter.initialValue;
    }
    stopped = false;
    timelineFrame = 0;
    monitorQuarterPosition = 0.0L;
    monitorClockActive = false;
    eventCursor = 0;
    lastTapFrames = 0;
    // Every visible tap slot is overwritten before publication. Clearing the
    // entire configured maximum block here would also run on a one-frame stop.
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        (void)applyParameter(index, parameters[index].initialValue);
        publishParameter(index, true);
    }
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        publishedModulation[deviceIndex].store(0.0F, std::memory_order_relaxed);
    }
    if (!keepInput) {
        pendingControlCount = 0;
        performanceEventCount = 0;
        performanceEventCursor = 0;
        const std::uint64_t write = controlWrite.load(std::memory_order_acquire);
        controlRead.store(write, std::memory_order_release);
        liveGeneration.fetch_add(1, std::memory_order_acq_rel);
    }
    publishedTimeline.store(0, std::memory_order_release);
    return true;
}
void Engine::Impl::stop(bool preserveEffectTails) noexcept {
    stopped = true;
    loopActive = false;
    if (pdc) {
        if (preserveEffectTails) {
            // A spontaneous live stop drains only the already admitted horizon;
            // a fenced offline render has already reached the release tag.
            if (!pdc->tail) pdc->release = true;
            pdc->tail = true;
        } else {
            const auto frame = timelineFrame;
            (void)resetState();
            stopped = pdc->tail = true;
            pdc->fresh = false;
            pdc->inputFrame = timelineFrame = frame;
            publishedTimeline.store(frame, std::memory_order_release);
        }
        return;
    }
    livePerformanceVoices.clear();
    performanceCompactionPending = false;
    for (RuntimeTrack& track : tracks) {
        track.performanceSustain.fill(false);
        track.performanceSustainBySource = {};
        if (!preserveEffectTails) track.frozenNext = 0;
    }
    for (RuntimeDevice& device : devices) {
        if (device.kind == RuntimeKind::synth) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
                if (preserveEffectTails) synth->latch_tail_controls();
                synth->allNotesOff(!preserveEffectTails);
            }
            continue;
        }
        if (device.kind == RuntimeKind::modular) {
            device.modularEvents.clear();
            if (auto* state = std::get_if<ModularState>(&device.state)) {
                if (state->renderer) {
                    if (preserveEffectTails) state->renderer->all_notes_off();
                    else state->renderer->reset();
                }
            }
            continue;
        }
        if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
            if (auto* rack = std::get_if<DrumRack>(&device.state)) {
                if (preserveEffectTails) rack->latch_tail_controls();
                rack->allNotesOff(!preserveEffectTails);
            }
            continue;
        }
        if (preserveEffectTails) continue;
        switch (device.kind) {
        case RuntimeKind::synth:
        case RuntimeKind::modular:
        case RuntimeKind::sampler:
        case RuntimeKind::drums: break;
        case RuntimeKind::envelope: resetNodeIfPresent<EnvelopeFollower>(device.state); break;
        case RuntimeKind::filter: resetNodeIfPresent<Filter>(device.state); break;
        case RuntimeKind::gain: resetNodeIfPresent<Gain>(device.state); break;
        case RuntimeKind::saturation: resetNodeIfPresent<Saturation>(device.state); break;
        case RuntimeKind::reverb: resetNodeIfPresent<Reverb>(device.state); break;
        case RuntimeKind::equalizer: resetNodeIfPresent<Equalizer>(device.state); break;
        case RuntimeKind::compressor: resetNodeIfPresent<Compressor>(device.state); break;
        case RuntimeKind::delay: resetNodeIfPresent<Delay>(device.state); break;
        case RuntimeKind::limiter: resetNodeIfPresent<Limiter>(device.state); break;
        case RuntimeKind::stereoWidth: resetNodeIfPresent<StereoWidth>(device.state); break;
        case RuntimeKind::lfo: resetNodeIfPresent<Lfo>(device.state); break;
        case RuntimeKind::macro: resetNodeIfPresent<Macro>(device.state); break;
        case RuntimeKind::mastering: resetNodeIfPresent<MasteringProcessor>(device.state); break;
        }
    }
    for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        resetChannelControlBank(trackIndex, false);
        resetChannelControlBank(trackIndex, true);
    }
}

bool Engine::Impl::replayTo(std::uint64_t target, bool keepInput,
                            const std::stop_token& stopToken) noexcept {
    if (stopToken.stop_requested() ||
        target > std::numeric_limits<std::uint64_t>::max() - kMaxGraphLatency - 1) return false;
    (void)resetState(keepInput);
    if (pdc && !options.monitorOnly) {
        renderDiscard(target + pdc->latency, stopToken);
        lastTapFrames = 0;
        publishedTimeline.store(timelineFrame, std::memory_order_release);
    } else {
        renderDiscard(target, stopToken);
    }
    return !stopToken.stop_requested() && timelineFrame == target;
}
bool Engine::Impl::replayFromLoopCheckpointTo(
    std::uint64_t target, const std::stop_token& stopToken) noexcept {
    if (stopToken.stop_requested() ||
        !loopCheckpoint || loopCheckpointBaseRevision != baseRevision ||
        target < loop.startFrame || target >= loop.endFrame ||
        loop.mode != LoopMode::restartFromPreRoll ||
        loopCheckpoint->devices.size() != devices.size() ||
        loopCheckpoint->parameters.size() != parameters.size()) {
        return false;
    }
    (void)resetState();
    copyRuntimeStateFrom(*loopCheckpoint);
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        updateParameter(index, timelineFrame);
    }
    renderDiscard(target - loop.startFrame, stopToken);
    return !stopToken.stop_requested() && timelineFrame == target;
}
bool Engine::Impl::prepareLoopControlState(LoopRegion requested) noexcept {
    try {
        std::vector<ChannelControlState> state(tracks.size());
        std::vector<std::array<bool, 16>> changed(tracks.size());
        for (auto& channels : changed) channels.fill(false);
        for (const ScheduledMidiControl& control : scheduledMidiControls) {
            const auto track = std::find_if(tracks.begin(), tracks.end(),
                [&](const RuntimeTrack& candidate) { return candidate.model.id == control.trackId; });
            if (track == tracks.end() || track->stats.frozen || control.channel >= 16U) continue;
            const std::size_t trackIndex = static_cast<std::size_t>(track - tracks.begin());
            if (control.frame >= requested.startFrame) {
                changed[trackIndex][control.channel] = true;
                continue;
            }
            ChannelControlState& target = state[trackIndex];
            if (control.kind == MidiControlKind::controlChange) {
                if (control.controller == 120U) {
                    target.values[control.channel][64U] = 0;
                    target.active[control.channel][64U] = false;
                    continue;
                }
                if (control.controller == 121U) {
                    target.values[control.channel].fill(0);
                    target.active[control.channel].fill(false);
                    continue;
                }
                if (control.controller == 123U) {
                    target.values[control.channel][64U] = 0;
                    target.active[control.channel][64U] = false;
                    continue;
                }
            }
            const std::size_t controlIndex = control.kind == MidiControlKind::pitchBend
                ? ChannelControlState::kPitchBendIndex : control.controller;
            if (controlIndex >= target.values[control.channel].size()) continue;
            target.values[control.channel][controlIndex] = control.value;
            target.active[control.channel][controlIndex] = true;
        }
        for (std::size_t trackIndex = 0; trackIndex < state.size(); ++trackIndex) {
            for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                const auto& controls = state[trackIndex];
                if (controls.active[channel][64U] &&
                    controls.values[channel][64U] >= 64U)
                    changed[trackIndex][channel] = true;
            }
        }
        std::vector<LoopControlChannel> changedChannels;
        for (std::size_t trackIndex = 0; trackIndex < changed.size(); ++trackIndex) {
            for (std::uint8_t channel = 0; channel < 16U; ++channel)
                if (changed[trackIndex][channel]) changedChannels.push_back({trackIndex, channel});
        }
        loopArrangementControls = std::move(state);
        loopArrangementChangedChannels = std::move(changedChannels);
        return true;
    } catch (...) {
        return false;
    }
}


bool Engine::Impl::prepareCheckpoint(LoopRegion requested,
                                      const std::stop_token& stopToken) noexcept {
    try {
        std::vector<std::string_view> soloViews;
        std::vector<std::string_view> mutedViews;
        std::vector<std::string_view> probeViews;
        std::vector<std::string_view> requestedTapViews;
        soloViews.reserve(soloIds.size());
        mutedViews.reserve(mutedIds.size());
        probeViews.reserve(probeSourceIds.size());
        requestedTapViews.reserve(requestedTapIds.size());
        for (const std::string& id : soloIds) soloViews.emplace_back(id);
        for (const std::string& id : mutedIds) mutedViews.emplace_back(id);
        for (const std::string& id : probeSourceIds) probeViews.emplace_back(id);
        for (const std::string& id : requestedTapIds) requestedTapViews.emplace_back(id);
        EngineCompileOptions checkpointOptions;
        checkpointOptions.soloTrackIds = soloViews;
        checkpointOptions.mutedTrackIds = mutedViews;
        checkpointOptions.probeSources = probeViews;
        checkpointOptions.requestedTapIds = requestedTapViews;
        checkpointOptions.includeReferenceTracks = options.includeReferenceTracks;
        checkpointOptions.renderOriginalSources = options.renderOriginalSources;
        checkpointOptions.externalDevicePolicy = options.externalDevicePolicy;
        checkpointOptions.assets = assetViews;
        std::string error;
        auto checkpoint = create(project, config, checkpointOptions, error, true);
        if (!checkpoint || checkpoint->parameters.size() != parameters.size()) return false;
        // The prepared snapshot must reflect runtime base commits already applied to this instance.
        for (std::size_t index = 0; index < parameters.size(); ++index) {
            checkpoint->parameters[index].initialValue = parameters[index].initialValue;
        }
        checkpoint->baseRevision = baseRevision;
        if (pdc) {
            auto& worker = *checkpoint->pdc;
            worker.checkpoint = std::make_unique<PdcCheckpoint>();
            auto& plan = *worker.checkpoint;
            plan.budget.charge(devices.size(), sizeof(FxState));
            plan.budget.charge(parameters.size(), sizeof(double));
            if (plan.budget.bytes > kGraphHistoryBytes - pdc->budget.bytes) return false;
            plan.saved.reserve(devices.size());
            for (const auto& device : checkpoint->devices) {
                // A delayed limiter checkpoint is scalar. Do not retain a
                // second copy of its transport ring/tree. Account for the
                // worker's extra dynamic Delay and Reverb state as well.
                if (device.kind == RuntimeKind::limiter) {
                    plan.saved.emplace_back(std::in_place_type<Limiter>);
                    continue;
                }
                if (device.kind == RuntimeKind::modular)
                    plan.budget.charge(1, sizeof(modular::Renderer));
                if (device.kind == RuntimeKind::delay)
                    plan.budget.charge(static_cast<std::size_t>(config.sampleRate), 16 * sizeof(float));
                if (device.kind == RuntimeKind::reverb)
                    plan.budget.charge(static_cast<std::size_t>(config.sampleRate), sizeof(float));
                if (plan.budget.bytes > kGraphHistoryBytes - pdc->budget.bytes) return false;
                plan.saved.push_back(device.state);
            }
            plan.savedParameters.resize(parameters.size());
            checkpoint->loop = requested;
            checkpoint->exclusiveEnd = requested.endFrame;
            if (!checkpoint->replayTo(requested.startFrame + 1, false, stopToken)) return false;
            // The compact snapshot outlives this temporary graph. Wavetable
            // views must point to immutable storage in the owning graph.
            for (std::size_t i = 0; i < devices.size(); ++i) {
                auto* synth = std::get_if<Synthesizer>(&plan.saved[i]);
                if (!synth) continue;
                const auto& wavetables = devices[i].wavetables;
                for (std::size_t slot = 0; slot < wavetables.size(); ++slot) {
                    const SynthWavetableView view{wavetables[slot].levels};
                    if (!synth->bind_wavetable(static_cast<std::uint8_t>(slot), view)) return false;
                }
            }
        } else if (!checkpoint->replayTo(requested.startFrame, false, stopToken)) return false;
        // Faulted pre-roll omits locally isolated voices and private diagnostics;
        // refuse this checkpoint rather than silently using incomplete state.
        const bool hasPrivateFaults =
            checkpoint->faultWrite.load(std::memory_order_relaxed) !=
                checkpoint->faultRead.load(std::memory_order_relaxed) ||
            checkpoint->droppedFaults.load(std::memory_order_relaxed) != 0U;
        if (hasPrivateFaults) return false;
        if (pdc) pdc->checkpoint = std::move(checkpoint->pdc->checkpoint);
        else loopCheckpoint = std::move(checkpoint);
        loopCheckpointBaseRevision = baseRevision;
        loop = requested;
        loopArrangementControls.clear();
        loopArrangementChangedChannels.clear();
        loopActive = true;
        return true;
    } catch (...) {
        return false;
    }
}

void Engine::Impl::copyDeviceState(std::size_t index, const FxState& source) noexcept {
    RuntimeDevice& destination = devices[index];
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (!std::is_same_v<T, std::monostate>)
            copyNodeStateIfPresent<T>(destination.state, source);
    }, source);
    if (auto* synth = std::get_if<Synthesizer>(&destination.state)) {
        if (destination.probeTapsEnabled) synth->enable_taps(true);
    }
}

void Engine::Impl::copyRuntimeStateFrom(const Impl& source) noexcept {
    const std::size_t count = std::min(devices.size(), source.devices.size());
    for (std::size_t index = 0; index < count; ++index) {
        copyDeviceState(index, source.devices[index].state);
        RuntimeDevice& destination = devices[index];
        const RuntimeDevice& from = source.devices[index];
        destination.activeSmoothParameters.clear();
        destination.latestOutput = from.latestOutput;
        publishedModulation[index].store(destination.latestOutput, std::memory_order_relaxed);
        const std::size_t sourceCount = std::min(destination.globalSourceValues.size(),
                                                 from.globalSourceValues.size());
        std::copy_n(from.globalSourceValues.begin(), sourceCount, destination.globalSourceValues.begin());
        for (std::size_t port = 0; port < sourceCount; ++port) {
            publishedModulationSources[destination.publishedSourceOffset + port].store(
                destination.globalSourceValues[port], std::memory_order_relaxed);
        }
    }
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        RuntimeParameter& destination = parameters[index];
        const RuntimeParameter& from = source.parameters[index];
        destination.baseNow = from.baseNow;
        destination.targetNow = from.targetNow;
        destination.lastApplied = from.lastApplied;
        destination.smoothedValue = from.smoothedValue;
        destination.smoothingActive = false;
        publishParameter(index);
    }
    const std::size_t trackCount = std::min(tracks.size(), source.tracks.size());
    for (std::size_t index = 0; index < trackCount; ++index) {
        tracks[index].frozenNext = source.tracks[index].frozenNext;
        tracks[index].arrangementControls = source.tracks[index].arrangementControls;
        restoreChannelControlBank(index, false, tracks[index].arrangementControls);
        restoreChannelControlBank(index, true, tracks[index].performanceControls);
    }
    timelineFrame = loop.startFrame;
    eventCursor = source.eventCursor;
    publishedTimeline.store(timelineFrame, std::memory_order_release);
}

void Engine::Impl::restoreCheckpoint() noexcept {
    if (loopCheckpoint) {
        // Rewind timeline, notes and effects on every restart-mode wrap. Runtime
        // controls are monotonic output-time state and are reapplied below.
        copyRuntimeStateFrom(*loopCheckpoint);
    } else {
        timelineFrame = loop.startFrame;
        eventCursor = static_cast<std::size_t>(std::lower_bound(events.begin(), events.end(), timelineFrame,
            [](const ScheduledEvent& event, std::uint64_t frame) { return event.frame < frame; }) - events.begin());
        for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex)
            restoreChannelControlBank(trackIndex, true, tracks[trackIndex].performanceControls);
    }
    replayLivePerformanceVoices();
    // The snapshot may predate a durable base commit; restore historical DSP/voice
    // continuity, then apply the current base and any active live overrides.
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        RuntimeParameter& parameter = parameters[index];
        if (parameter.sampleDriven) {
            updateParameter(index, timelineFrame);
        } else {
            const double value = parameter.liveOverride ? parameter.liveValue : parameter.initialValue;
            parameter.baseNow = value;
            parameter.targetNow = value;
            parameter.smoothedValue = value;
            parameter.smoothedBaseValue = std::numeric_limits<double>::quiet_NaN();
            parameter.manualReleaseOffset = std::numeric_limits<double>::quiet_NaN();
            parameter.manualReleaseSmoothing = false;
            parameter.smoothingActive = false;
            (void)applyParameter(index, value);
            publishParameter(index);
        }
    }
    publishedTimeline.store(timelineFrame, std::memory_order_release);
}

Engine::Engine(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Engine::~Engine() = default;
Engine::Engine(Engine&&) noexcept = default;
Engine& Engine::operator=(Engine&&) noexcept = default;

std::unique_ptr<Engine> Engine::compile(const Project& project, EngineConfig config,
                                        const EngineCompileOptions& options, std::string* error) {
    std::string localError;
    auto impl = Impl::create(project, config, options, localError);
    if (!impl) {
        if (error != nullptr) *error = std::move(localError);
        return {};
    }
    if (error != nullptr) error->clear();
    return std::unique_ptr<Engine>(new Engine(std::move(impl)));
}

EngineGraphLifecycleSnapshot Engine::process_graph_lifecycle_snapshot() noexcept {
    GraphLifecycleCounters& counters = graphLifecycleCounters();
    const std::lock_guard lock(counters.mutex);
    auto result = counters.snapshot;
    result.reservedPdcHistoryBytes = reservedHistoryBytes.load(std::memory_order_relaxed);
    return result;
}

bool Engine::has_performance_event_space(
    std::span<const PerformanceEvent> events) const noexcept {
    if (!impl_ || events.size() > impl_->config.performanceEventCapacity)
        return false;
    return !impl_->pdc || impl_->pdc->hasPerformanceSpace(events);
}

bool Engine::render(float* left, float* right, std::uint32_t frames) noexcept {
    return render(left, right, frames, {});
}

bool Engine::render(float* left, float* right, std::uint32_t frames,
                    std::span<const PerformanceEvent> events) noexcept {
    if (!impl_ || left == nullptr || right == nullptr || frames > impl_->config.maxFrames) return false;
    if (impl_->options.monitorOnly || (impl_->pdc && impl_->pdc->pureMonitor)) return false;
    if (frames == 0) {
        if (!events.empty()) return false;
        impl_->lastTapFrames = 0;
        impl_->beginProbeBlock(0, false);
        return true;
    }
    if (!impl_->preparePerformanceEvents(events, frames)) return false;
    impl_->processRange(left, right, frames, true, true);
    impl_->compactPerformanceVoices();
    impl_->performanceEventCount = 0;
    impl_->performanceEventCursor = 0;
    return true;
}

bool Engine::render_monitor(float* left, float* right, std::uint32_t frames,
                            std::span<const PerformanceEvent> events) noexcept {
    if (!impl_ || left == nullptr || right == nullptr || frames > impl_->config.maxFrames) return false;
    if (frames == 0) {
        if (!events.empty()) return false;
        impl_->lastTapFrames = 0;
        impl_->beginProbeBlock(0, false);
        return true;
    }
    if (!impl_->preparePerformanceEvents(events, frames)) return false;
    if (impl_->pdc && impl_->pdc->fresh && !impl_->pdc->pureMonitor && !impl_->stopped) {
        // Compatibility for a newly compiled monitor without the explicit
        // monitorOnly flag. Discard primed arrangement state, never replay it.
        (void)impl_->resetState(true);
        impl_->pdc->pureMonitor = true;
    }
    impl_->processRange(left, right, frames, false, true, true);
    impl_->compactPerformanceVoices();
    impl_->performanceEventCount = 0;
    impl_->performanceEventCursor = 0;
    return true;
}

bool Engine::reset() noexcept {
    if (!impl_) return false;
    impl_->exclusiveEnd.reset();
    return impl_->replayTo(0);
}

bool Engine::prepare_playback(std::uint64_t startFrame,
                              std::optional<std::uint64_t> exclusiveEnd) noexcept {
    if (!impl_ || impl_->options.monitorOnly || (exclusiveEnd && *exclusiveEnd <= startFrame) ||
        (exclusiveEnd && (impl_->loopActive || *exclusiveEnd < impl_->frozenProgramEnd)) ||
        startFrame > std::numeric_limits<std::uint64_t>::max() - kMaxGraphLatency - 1) return false;
    impl_->exclusiveEnd = exclusiveEnd;
    return seek(startFrame);
}

bool Engine::seek(std::uint64_t absoluteFrame) noexcept {
    return seekInterruptible(absoluteFrame, {});
}

bool Engine::seekInterruptible(std::uint64_t absoluteFrame,
                               const std::stop_token& stopToken) noexcept {
    if (!impl_ || stopToken.stop_requested()) return false;
    if (impl_->options.monitorOnly || (impl_->exclusiveEnd && absoluteFrame > *impl_->exclusiveEnd)) return false;
    if (impl_->pdc) {
        if (impl_->loopActive && absoluteFrame >= impl_->loop.endFrame) return false;
        return impl_->replayTo(absoluteFrame, false, stopToken);
    }
    const bool hadLoop = impl_->loopActive;
    const bool validLoopCheckpoint =
        hadLoop && impl_->loop.mode == LoopMode::restartFromPreRoll &&
        impl_->loopCheckpoint != nullptr &&
        impl_->loopCheckpointBaseRevision == impl_->baseRevision &&
        absoluteFrame >= impl_->loop.startFrame && absoluteFrame < impl_->loop.endFrame;
    impl_->loopActive = false;
    impl_->stopped = false;
    const bool success = validLoopCheckpoint
        ? impl_->replayFromLoopCheckpointTo(absoluteFrame, stopToken)
        : impl_->replayTo(absoluteFrame, false, stopToken);
    impl_->loopActive = hadLoop;
    return success;
}

bool Engine::set_loop(LoopRegion loop) noexcept {
    return setLoopInterruptible(loop, {});
}

bool Engine::setLoopInterruptible(LoopRegion loop, const std::stop_token& stopToken) noexcept {
    if (!impl_ || stopToken.stop_requested() ||
        loop.endFrame <= loop.startFrame || loop.mode > LoopMode::carryEffectTails) return false;
    if (impl_->options.monitorOnly || impl_->exclusiveEnd) return false;
    if (impl_->frozenProgramEnd &&
        (loop.mode == LoopMode::carryEffectTails || loop.endFrame < impl_->frozenProgramEnd)) return false;
    const bool keepPipeline = impl_->pdc && !impl_->loopActive && !impl_->stopped &&
        !impl_->pdc->pureMonitor && impl_->pdc->inputFrame < loop.endFrame;
    const auto target = impl_->timelineFrame < loop.endFrame ? impl_->timelineFrame : loop.startFrame;
    if (impl_->pdc && !keepPipeline &&
        (impl_->pdc->liveHistory || target > std::numeric_limits<std::uint64_t>::max() - kMaxGraphLatency - 1))
        return false;
    if (loop.mode == LoopMode::restartFromPreRoll) {
        if (!impl_->prepareCheckpoint(loop, stopToken)) return false;
    } else {
        if (!impl_->prepareLoopControlState(loop)) return false;
        impl_->loop = loop;
        impl_->loopCheckpoint.reset();
        if (impl_->pdc) impl_->pdc->checkpoint.reset();
        impl_->loopCheckpointBaseRevision = 0;
        impl_->loopActive = true;
    }
    if (!impl_->pdc) return true;
    if (keepPipeline) {
        // No post-end material has been admitted. Preserve queued controls,
        // voices and already computed history, fencing only pending windows.
        if (loop.mode == LoopMode::restartFromPreRoll) {
            for (auto& tag : impl_->pdc->tags.data) {
                if (tag.arrangement && tag.frame < loop.endFrame)
                    tag.window = static_cast<std::uint32_t>(
                        std::min<std::uint64_t>(tag.window, loop.endFrame - tag.frame));
            }
        }
        return true;
    }
    return impl_->replayTo(target, true, stopToken);
}
void Engine::stop(bool preserveEffectTails) noexcept {
    if (impl_) impl_->stop(preserveEffectTails);
}

bool Engine::clear_loop() noexcept {
    if (!impl_) return false;
    if (impl_->pdc && impl_->stopped) {
        // stop(true) already disabled scheduling but a delayed stage may
        // still need the checkpoint. After draining (or hard stop), release it.
        const auto& plan = *impl_->pdc;
        for (std::uint32_t age = 1; age <= plan.latency && age <= plan.tick; ++age)
            if (plan.tags.read(plan.tick, age).wrap) return true;
    }
    const bool reprepare = impl_->pdc && impl_->loopActive &&
        (impl_->pdc->inputFrame < impl_->timelineFrame ||
         impl_->pdc->inputFrame - impl_->timelineFrame != impl_->pdc->latency);
    if (reprepare && (impl_->pdc->liveHistory ||
        impl_->timelineFrame > std::numeric_limits<std::uint64_t>::max() - kMaxGraphLatency - 1))
        return false;
    if (impl_->pdc) {
        impl_->pdc->checkpoint.reset();
        if (!reprepare && impl_->loopActive) {
            for (auto& tag : impl_->pdc->tags.data) tag.window = kMaxGraphLatency + 1;
        }
    }
    impl_->loopActive = false;
    impl_->loopCheckpoint.reset();
    impl_->loopCheckpointBaseRevision = 0;
    impl_->loopArrangementControls.clear();
    impl_->loopArrangementChangedChannels.clear();
    return !reprepare || impl_->replayTo(impl_->timelineFrame, true);
}

std::uint64_t Engine::frame_position() const noexcept {
    return impl_ ? impl_->publishedTimeline.load(std::memory_order_acquire) : 0;
}
std::uint64_t Engine::monotonic_frame_position() const noexcept {
    return impl_ ? impl_->publishedMonotonic.load(std::memory_order_acquire) : 0;
}
std::uint32_t Engine::sample_rate() const noexcept {
    return impl_ ? static_cast<std::uint32_t>(std::llround(impl_->config.sampleRate)) : 0;
}
std::uint32_t Engine::max_frames() const noexcept { return impl_ ? impl_->config.maxFrames : 0; }
std::uint32_t Engine::latency_frames() const noexcept {
    return impl_ && impl_->pdc ? impl_->pdc->latency : 0;
}
std::uint32_t Engine::tap_latency(TapHandle handle) const noexcept {
    if (!impl_ || !impl_->pdc || !handle || handle.value >= impl_->taps.size() ||
        !impl_->taps[handle.value].available) return 0;
    return impl_->pdc->ports[handle.value].arrival;
}
std::uint64_t Engine::frame_at(const MusicalTime& time) const {
    return impl_ ? impl_->clock->frame_at(time) : 0;
}
TrackHandle Engine::find_track(std::string_view trackId) const noexcept {
    if (!impl_) return {};
    for (std::size_t index = 0; index < impl_->tracks.size(); ++index) {
        if (impl_->tracks[index].model.id == trackId) return {static_cast<std::uint32_t>(index)};
    }
    return {};
}
EngineTrackExecutionStats Engine::track_execution_stats(TrackHandle track) const noexcept {
    if (!impl_ || !track || track.value >= impl_->tracks.size()) return {};
    return impl_->tracks[track.value].stats;
}
bool Engine::accepts_live_performance(TrackHandle track) const noexcept {
    return impl_ && track && track.value < impl_->tracks.size() &&
           impl_->shouldProcessPerformance(track.value) &&
           !impl_->tracks[track.value].freezeLocked;
}
bool Engine::release_live_performance_for_track(TrackHandle track) noexcept {
    if (!impl_ || !track || track.value >= impl_->tracks.size()) return false;
    return impl_->releaseLivePerformanceForTrack(track.value);
}
bool Engine::has_live_performance_for_track(TrackHandle track) const noexcept {
    return impl_ && track && track.value < impl_->tracks.size() &&
        impl_->hasLivePerformanceForTrack(track.value);
}

EngineScheduleView Engine::schedule() const noexcept {
    if (!impl_) return {};
    return {std::span<const ScheduledNote>(impl_->scheduledNotes),
            std::span<const TempoPoint>(impl_->project.tempoMap),
            std::span<const TimeSignaturePoint>(impl_->project.timeSignatureMap),
            std::span<const ScheduledMidiControl>(impl_->scheduledMidiControls)};
}
EnginePerformanceStateMetadata Engine::performance_state_metadata() const {
    return impl_ ? impl_->performanceStateMetadata() : EnginePerformanceStateMetadata{};
}

bool Engine::prepare_live_performance_state_transfer_from(
    const EnginePerformanceStateMetadata& source) {
    return impl_ && impl_->prepareLivePerformanceTransferFrom(source);
}

bool Engine::can_apply_live_performance_state_transfer_from(const Engine& source) const noexcept {
    return impl_ && source.impl_ && impl_->canApplyLivePerformanceTransferFrom(*source.impl_);
}

bool Engine::apply_live_performance_state_transfer_from(const Engine& source) noexcept {
    return impl_ && source.impl_ && impl_->applyLivePerformanceTransferFrom(*source.impl_);
}
DeviceHandle Engine::find_device(std::string_view deviceId) const noexcept {
    if (!impl_) return {};
    for (std::size_t index = 0; index < impl_->devices.size(); ++index) {
        if (impl_->devices[index].id == deviceId) return {static_cast<std::uint32_t>(index)};
    }
    return {};
}

std::string_view Engine::device_id(DeviceHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->devices.size()) return {};
    return impl_->devices[handle.value].id;
}

bool Engine::consume_fault(EngineFault& fault) noexcept {
    if (!impl_ || impl_->faultQueue.empty()) return false;
    const std::uint64_t read = impl_->faultRead.load(std::memory_order_relaxed);
    const std::uint64_t write = impl_->faultWrite.load(std::memory_order_acquire);
    if (read == write) return false;
    fault = impl_->faultQueue[static_cast<std::size_t>(read % impl_->faultQueue.size())];
    impl_->faultRead.store(read + 1U, std::memory_order_release);
    return true;
}

std::uint64_t Engine::dropped_faults() const noexcept {
    return impl_ ? impl_->droppedFaults.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Engine::dropped_performance_starts() const noexcept {
    return impl_ ? impl_->droppedPerformanceStarts.load(std::memory_order_relaxed) : 0;
}

ParameterHandle Engine::find_parameter(std::string_view deviceId, std::string_view key) const noexcept {
    if (!impl_) return {};
    const auto device = impl_->parameterLookup.find(deviceId);
    if (device == impl_->parameterLookup.end()) return {};
    const auto parameter = device->second.find(key);
    return parameter == device->second.end() ? ParameterHandle{} : ParameterHandle{parameter->second};
}

bool Engine::accepts_live_parameter_writes(ParameterHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size()) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly || parameter.freezeLocked ||
        parameter.device >= impl_->devices.size()) return false;
    const RuntimeDevice& device = impl_->devices[parameter.device];
    const ParamSpec* spec = catalog_parameter(device.kindName, parameter.key);
    return spec != nullptr && !spec->readOnly && !spec->requiresRebuild;
}

bool Engine::enqueue_parameter(ParameterHandle handle, std::uint64_t frame, double value) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size() || !std::isfinite(value)) return false;
    const std::uint64_t current = impl_->publishedMonotonic.load(std::memory_order_acquire);
    if (frame < current) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly || parameter.freezeLocked || value < parameter.minimum || value > parameter.maximum) return false;
    LiveEvent event{frame, write, impl_->liveGeneration.load(std::memory_order_acquire), handle.value, value};
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}
bool Engine::enqueue_release_override(ParameterHandle handle, std::uint64_t monotonicFrame) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size()) return false;
    if (monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly || parameter.freezeLocked) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    handle.value, 0.0, true};
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}
bool Engine::enqueue_base_parameter(ParameterHandle handle, std::uint64_t monotonicFrame,
                                   double value) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size() || !std::isfinite(value)) return false;
    if (monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly || parameter.freezeLocked || value < parameter.minimum || value > parameter.maximum) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    handle.value, value, false, true};
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}

bool Engine::enqueue_track_fader_preview(TrackHandle track, std::uint64_t monotonicFrame,
                                         double faderDb) noexcept {
    if (!impl_ || !track || track.value >= impl_->tracks.size() || !std::isfinite(faderDb) ||
        monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    track.value, faderDb};
    event.trackFader = true;
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}

bool Engine::enqueue_track_fader_cancel(TrackHandle track,
                                        std::uint64_t monotonicFrame) noexcept {
    if (!impl_ || !track || track.value >= impl_->tracks.size() ||
        monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    track.value, 0.0, true};
    event.trackFader = true;
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}

bool Engine::enqueue_track_fader_commit(TrackHandle track, std::uint64_t monotonicFrame,
                                        double faderDb) noexcept {
    if (!impl_ || !track || track.value >= impl_->tracks.size() || !std::isfinite(faderDb) ||
        monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    track.value, faderDb, false, true};
    event.trackFader = true;
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}

double Engine::parameter_target(ParameterHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size()) return std::numeric_limits<double>::quiet_NaN();
    return impl_->publishedTargets[handle.value].load(std::memory_order_relaxed);
}

double Engine::parameter_base_value(ParameterHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size()) return std::numeric_limits<double>::quiet_NaN();
    return impl_->publishedBases[handle.value].load(std::memory_order_relaxed);
}

double Engine::modulation_source_value(std::string_view sourceDeviceId) const noexcept {
    return modulation_source_value(sourceDeviceId, "out");
}

double Engine::modulation_source_value(std::string_view sourceDeviceId,
                                       std::string_view sourcePort) const noexcept {
    if (!impl_) return 0.0;
    for (const RuntimeDevice& device : impl_->devices) {
        if (device.id != sourceDeviceId) continue;
        std::uint32_t sourceId{};
        if (!catalog_modulation_source_id(device.kindName, sourcePort, sourceId)) return 0.0;
        const auto source = std::find(device.globalSourceIds.begin(), device.globalSourceIds.end(), sourceId);
        if (source == device.globalSourceIds.end()) return 0.0;
        const std::size_t index = static_cast<std::size_t>(source - device.globalSourceIds.begin());
        return impl_->publishedModulationSources[device.publishedSourceOffset + index].load(
            std::memory_order_relaxed);
    }
    return 0.0;
}

TapHandle Engine::find_tap(std::string_view nodeId) const noexcept {
    if (!impl_) return {};
    const auto found = impl_->tapLookup.find(nodeId);
    if (found == impl_->tapLookup.end() ||
        !impl_->taps[found->second].available) return {};
    return TapHandle{found->second};
}

std::span<const Stereo> Engine::tap_buffer(TapHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->taps.size() ||
        !impl_->taps[handle.value].available) return {};
    const TapStorage& tap = impl_->taps[handle.value];
    const std::size_t length = std::min<std::size_t>(impl_->lastTapFrames, tap.samples.size());
    return {tap.samples.data(), length};
}

bool Engine::probe_supported(std::string_view sourceId) const noexcept {
    if (!impl_) return false;
    ProbeSourceResolution resolution;
    return impl_->resolveProbeSource(sourceId, resolution);
}

ProbeHandle Engine::find_probe(std::string_view sourceId) const noexcept {
    if (!impl_) return {};
    const auto found = impl_->probeLookup.find(sourceId);
    return found == impl_->probeLookup.end() ? ProbeHandle{} : ProbeHandle{found->second};
}

bool Engine::subscribe_probe(ProbeHandle handle) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->probes.size()) return false;
    impl_->probes[handle.value]->subscribed.store(true, std::memory_order_release);
    return true;
}

bool Engine::unsubscribe_probe(ProbeHandle handle) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->probes.size()) return false;
    impl_->probes[handle.value]->subscribed.store(false, std::memory_order_release);
    return true;
}

ProbeBlockView Engine::probe_buffer(ProbeHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->probes.size()) return {};
    RuntimeProbe& probe = *impl_->probes[handle.value];
    if (!probe.lastBlockCaptured) {
        const bool subscribed = probe.subscribed.load(std::memory_order_acquire);
        return {probe.id, probe.valueKind, {}, probe.firstTimelineFrame,
                probe.firstMonotonicFrame, 0, probe.blockSequence,
                probe.droppedFrames, subscribed};
    }
    probe.lastReadSequence = probe.blockSequence;
    return {probe.id, probe.valueKind,
            std::span<const ProbeSample>(probe.samples.data(), probe.frameCount),
            probe.firstTimelineFrame, probe.firstMonotonicFrame, probe.frameCount,
            probe.blockSequence, probe.droppedFrames, true};
}

ProbeSampleStatus Engine::probe_sample(ProbeHandle handle, std::uint64_t monotonicFrame,
                                      ProbeSample& sample) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->probes.size())
        return ProbeSampleStatus::invalidHandle;
    RuntimeProbe& probe = *impl_->probes[handle.value];
    if (!probe.lastBlockCaptured) {
        return probe.subscribed.load(std::memory_order_acquire)
            ? ProbeSampleStatus::unavailable : ProbeSampleStatus::unsubscribed;
    }
    const std::uint64_t offset = monotonicFrame - probe.firstMonotonicFrame;
    if (offset >= probe.frameCount) return ProbeSampleStatus::stale;
    sample = probe.samples[static_cast<std::size_t>(offset)];
    probe.lastReadSequence = probe.blockSequence;
    return ProbeSampleStatus::available;
}

} // namespace divisi
