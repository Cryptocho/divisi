#include "engine_internal.hpp"

#include <divisi/catalog.hpp>

#include "../model/device_compatibility.hpp"

#include <pocketfft_hdronly.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <complex>
#include <limits>
#include <queue>
#include <set>
#include <tuple>

namespace divisi {
class Engine::Impl::GraphBuilder {
    Engine::Impl& graph_;
    std::map<std::string, std::size_t, std::less<>> trackIndex_;
    std::map<std::string, const Device*, std::less<>> modelDevices_;
public:
    explicit GraphBuilder(Engine::Impl& graph) noexcept : graph_(graph) {}
    bool build(std::string& error);
private:
    bool buildWavetables(RuntimeDevice& runtime, const Device& model, std::string& error);
    bool buildSamplerDevice(RuntimeDevice& runtime, const Device& model, std::string& error);
    bool buildDevices(std::string& error);
    bool buildParameters(std::string& error);
    bool buildRoutes(std::string& error);
    bool buildEventsAndClips(std::string& error);
    bool buildMidiControlsForClip(const Clip& clip, const Pattern& pattern, std::size_t trackIndex,
                                  bool frozen, std::uint64_t startFrame, std::uint64_t endFrame,
                                  long double clipStart, long double sourceOffset,
                                  long double clipLength, long double period,
                                  std::uint64_t& order, std::string& error);
    bool prepareModularEventBuffers(std::string& error);
    bool buildAutomationAndModulation(std::string& error);
    bool sortGraph(std::string& error);
    void buildTransferEligibility();
    bool buildTaps(std::string& error);
    bool buildProbes(std::string& error);
    bool compileEffectiveRoutes(std::string& error);
};

namespace {
constexpr std::size_t kMinimumWavetableCycleFrames = 8;
constexpr std::size_t kMaximumWavetableCycleFrames = 262'144;

[[nodiscard]] bool buildWavetableLevels(std::span<const float> cycle,
                                        RuntimeDevice::Wavetable& wavetable) {
    const std::size_t frameCount = cycle.size();
    const std::uint32_t maxHarmonic = static_cast<std::uint32_t>(frameCount / 2U);
    std::vector<std::uint32_t> cutoffs;
    cutoffs.reserve(kSynthMaxWavetableLevels);
    cutoffs.push_back(maxHarmonic);
    for (std::size_t level = 1; level < kSynthMaxWavetableLevels; ++level) {
        const double fraction = static_cast<double>(level) /
                                static_cast<double>(kSynthMaxWavetableLevels - 1U);
        const double harmonic = std::exp(std::log(static_cast<double>(maxHarmonic)) *
                                         (1.0 - fraction));
        const auto cutoff = std::max<std::uint32_t>(
            1U, static_cast<std::uint32_t>(std::floor(harmonic)));
        if (cutoff < cutoffs.back()) cutoffs.push_back(cutoff);
    }

    wavetable.samples.clear();
    wavetable.levels.clear();
    wavetable.samples.reserve(cutoffs.size());
    wavetable.levels.reserve(cutoffs.size());
    wavetable.samples.emplace_back(cycle.begin(), cycle.end());
    wavetable.levels.push_back({
        std::span<const float>(wavetable.samples.back().data(), wavetable.samples.back().size()),
        maxHarmonic});

    const pocketfft::shape_t shape{frameCount};
    const pocketfft::shape_t axes{0};
    const pocketfft::stride_t inputStride{static_cast<std::ptrdiff_t>(sizeof(double))};
    const pocketfft::stride_t spectrumStride{
        static_cast<std::ptrdiff_t>(sizeof(std::complex<double>))};
    std::vector<double> input(frameCount);
    std::vector<std::complex<double>> spectrum(frameCount / 2U + 1U);
    for (std::size_t frame = 0; frame < frameCount; ++frame) input[frame] = cycle[frame];
    pocketfft::r2c(shape, inputStride, spectrumStride, axes, true,
                   input.data(), spectrum.data(), 1.0);

    for (std::size_t level = 1; level < cutoffs.size(); ++level) {
        const std::uint32_t cutoff = cutoffs[level];
        const std::size_t tableFrames = std::min(
            frameCount, std::max<std::size_t>(
                256U, static_cast<std::size_t>(cutoff) * 8U));
        const pocketfft::shape_t tableShape{tableFrames};
        const pocketfft::stride_t tableStride{static_cast<std::ptrdiff_t>(sizeof(double))};
        std::vector<std::complex<double>> retained(tableFrames / 2U + 1U);
        const std::size_t lastBin = std::min<std::size_t>(
            cutoff, std::min(tableFrames / 2U, spectrum.size() - 1U));
        std::copy_n(spectrum.begin(), lastBin + 1U, retained.begin());
        std::vector<double> reconstructed(tableFrames);
        pocketfft::c2r(tableShape, spectrumStride, tableStride, axes, false,
                       retained.data(), reconstructed.data(),
                       1.0 / static_cast<double>(frameCount));

        std::vector<float>& table = wavetable.samples.emplace_back(tableFrames);
        for (std::size_t frame = 0; frame < tableFrames; ++frame) {
            const double value = reconstructed[frame];
            if (!std::isfinite(value) ||
                std::abs(value) > static_cast<double>(std::numeric_limits<float>::max()))
                return false;
            table[frame] = static_cast<float>(value);
        }
        wavetable.levels.push_back({
            std::span<const float>(table.data(), table.size()), cutoff});
    }
    return true;
}

[[nodiscard]] std::uint64_t hashString(std::string_view value, std::uint64_t seed = 14695981039346656037ULL) noexcept {
    for (const unsigned char byte : value) { seed ^= byte; seed *= 1099511628211ULL; }
    return seed;
}
[[nodiscard]] long double beatValueLong(const MusicalTime& time) noexcept {
    return time.denominator == 0 ? 0.0L : static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}
[[nodiscard]] double expressionValueAt(const std::vector<ExpressionPoint>& points, long double offset) noexcept {
    const ExpressionPoint* left = nullptr; const ExpressionPoint* right = nullptr;
    long double leftAt = -std::numeric_limits<long double>::infinity();
    long double rightAt = std::numeric_limits<long double>::infinity();
    for (const ExpressionPoint& point : points) {
        const long double at = beatValueLong(point.offset);
        if (at <= offset && at >= leftAt) { left = &point; leftAt = at; }
        else if (at > offset && at < rightAt) { right = &point; rightAt = at; }
    }
    if (left == nullptr) return 0.0;
    if (right == nullptr || rightAt <= leftAt) return left->value;
    const long double amount = (offset - leftAt) / (rightAt - leftAt);
    return left->value + (right->value - left->value) * static_cast<double>(amount);
}
[[nodiscard]] std::uint64_t makeToken(std::string_view clipId, std::string_view noteId, std::uint64_t iteration) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    hash = mix64(hash ^ static_cast<std::uint64_t>(clipId.size())); hash = hashString(clipId, hash);
    hash = mix64(hash ^ static_cast<std::uint64_t>(noteId.size())); hash = hashString(noteId, hash);
    hash = mix64(hash ^ iteration); return hash == 0 ? 1 : hash;
}
} // namespace

bool Engine::Impl::GraphBuilder::build(std::string& error) {
    if (!buildDevices(error) || !buildParameters(error) || !buildRoutes(error) ||
        !buildEventsAndClips(error) || !prepareModularEventBuffers(error) ||
        !buildAutomationAndModulation(error) || !sortGraph(error) ||
        !buildTaps(error) || !buildProbes(error) || !compileEffectiveRoutes(error)) {
        return false;
    }
    for (std::size_t index = 0; index < graph_.devices.size(); ++index)
        if (graph_.devices[index].kind == RuntimeKind::mastering) graph_.syncMasteringSettings(index);
    buildTransferEligibility();
    for (auto& track : graph_.tracks)
        track.stats.activeDevices = static_cast<std::uint32_t>(track.devices.size());
    for (std::size_t index = 0; index < graph_.parameters.size(); ++index) {
        RuntimeParameter& parameter = graph_.parameters[index];
        parameter.freezeLocked = graph_.tracks[graph_.devices[parameter.device].track].freezeLocked;
        parameter.sampleDriven = !parameter.automation.empty() || !parameter.modulations.empty() ||
                                 parameter.legacyParentIndex != kInvalid;
        if (parameter.sampleDriven) graph_.devices[parameter.device].sampleParameters.push_back(
            static_cast<std::uint32_t>(index));
    }
    for (RuntimeDevice& device : graph_.devices) {
        device.activeSmoothParameters.reserve(device.parameters.size());
    }
    if (graph_.pdc && !graph_.buildPdc(error)) return false;
    if (graph_.taps.size() > (128U << 20U) / sizeof(Stereo) / graph_.config.maxFrames) {
        error = "engine tap block storage exceeds 128 MiB limit";
        return false;
    }
    graph_.accum.resize(graph_.tracks.size());
    graph_.sidechainAccum.resize(graph_.tracks.size());
    graph_.preFader.resize(graph_.tracks.size());
    graph_.postFader.resize(graph_.tracks.size());
    graph_.publishedTargets = std::vector<std::atomic<float>>(graph_.parameters.size());
    graph_.publishedBases = std::vector<std::atomic<float>>(graph_.parameters.size());
    graph_.publishedModulation = std::vector<std::atomic<float>>(graph_.devices.size());
    graph_.publishedModulationSources = std::vector<std::atomic<float>>(graph_.modulationSourceCount);
    for (std::size_t index = 0; index < graph_.parameters.size(); ++index) graph_.publishParameter(index, true);
    graph_.controlQueue.resize(graph_.config.controlEventCapacity);
    graph_.pendingControls.resize(static_cast<std::size_t>(graph_.config.controlEventCapacity) * 2U);
    graph_.controlSortBuffer.resize(graph_.config.controlEventCapacity);
    graph_.seekLeft.resize(graph_.config.maxFrames);
    graph_.seekRight.resize(graph_.config.maxFrames);
    for (auto& tap : graph_.taps) tap.samples.resize(graph_.config.maxFrames);
    return true;
}

bool Engine::Impl::GraphBuilder::buildWavetables(RuntimeDevice& runtime, const Device& model,
                                   std::string& error) {
    if (model.assetIds.size() > kSynthMaxWavetables) {
        error = "synth device exceeds fixed wavetable-slot capacity: " + model.id;
        return false;
    }
    if (model.assetIds.empty()) return true;
    auto* synth = std::get_if<Synthesizer>(&runtime.state);
    if (synth == nullptr) {
        error = "wavetable bindings require a synth device: " + model.id;
        return false;
    }
    runtime.wavetables.resize(model.assetIds.size());
    for (std::size_t slot = 0; slot < model.assetIds.size(); ++slot) {
        const std::string& assetId = model.assetIds[slot];
        const auto found = graph_.assets.find(assetId);
        if (found == graph_.assets.end()) {
            error = "synth wavetable has no decoded asset view: " + model.id + "/" + assetId;
            return false;
        }
        const AudioAssetView& view = found->second;
        if (view.samples == nullptr || view.frames < kMinimumWavetableCycleFrames ||
            view.frames > kMaximumWavetableCycleFrames) {
            error = "synth wavetable cycle must contain 8..262144 decoded frames: " + model.id + "/" + assetId;
            return false;
        }
        RuntimeDevice::Wavetable& wavetable = runtime.wavetables[slot];
        std::vector<float> mono;
        mono.resize(static_cast<std::size_t>(view.frames));
        for (std::size_t frame = 0; frame < mono.size(); ++frame) {
            const double value = (static_cast<double>(view.samples[frame].l) +
                                  static_cast<double>(view.samples[frame].r)) * 0.5;
            if (!std::isfinite(value)) {
                error = "synth wavetable contains a non-finite sample: " + model.id + "/" + assetId;
                return false;
            }
            mono[frame] = static_cast<float>(value);
        }
        if (!buildWavetableLevels(mono, wavetable)) {
            error = "synth wavetable filtering produced a non-finite sample: " +
                    model.id + "/" + assetId;
            return false;
        }
    }
    graph_.rebindWavetables(runtime);
    return true;
}



bool Engine::Impl::GraphBuilder::buildSamplerDevice(
    RuntimeDevice& runtime, const Device& model, std::string& error) {
    if (model.pads.size() > kDrumRackKeys) {
        error = "sampler device exceeds the fixed pad/key capacity: " + model.id;
        return false;
    }
    std::vector<const SamplePad*> orderedPads;
    orderedPads.reserve(model.pads.size());
    std::set<std::string> chokeNames;
    std::set<std::string> laneNames;
    for (const SamplePad& pad : model.pads) {
        orderedPads.push_back(&pad);
        if (!pad.chokeGroup.empty()) chokeNames.insert(pad.chokeGroup);
        if (!pad.outputTrackId.empty()) {
            const auto target = trackIndex_.find(pad.outputTrackId);
            if (target == trackIndex_.end() || graph_.tracks[target->second].model.kind != TrackKind::bus) {
                error = "pad outputTrackId must reference a bus: " + model.id + "/" + pad.id;
                return false;
            }
            laneNames.insert(pad.outputTrackId);
        }
    }
    if (chokeNames.size() > 255 || laneNames.size() > 255) {
        error = "sampler device exceeds fixed choke-group or output-lane capacity: " + model.id;
        return false;
    }
    std::sort(orderedPads.begin(), orderedPads.end(), [](const SamplePad* a, const SamplePad* b) {
        return a->id < b->id;
    });
    std::map<std::string, std::uint8_t, std::less<>> chokeId;
    std::uint16_t nextChoke = 1;
    for (const std::string& name : chokeNames) chokeId.emplace(name, static_cast<std::uint8_t>(nextChoke++));
    std::map<std::string, std::uint8_t, std::less<>> laneIndex;
    runtime.laneTargetTracks.clear();
    runtime.laneTargetTracks.push_back(kInvalid);
    std::uint16_t nextLane = 1;
    for (const std::string& lane : laneNames) {
        laneIndex.emplace(lane, static_cast<std::uint8_t>(nextLane++));
        runtime.laneTargetTracks.push_back(trackIndex_.at(lane));
    }
    runtime.laneOutput.assign(runtime.laneTargetTracks.size(), Stereo{});
    runtime.soloLaneOutputPath.assign(runtime.laneTargetTracks.size(), 1U);

    DrumRack rack{SamplerConfig{graph_.config.sampleRate, 16}};
    rack.setChromatic(model.kind == "sampler");
    if (!rack.prepare(SamplerConfig{graph_.config.sampleRate, 16})) {
        error = "failed to prepare sampler device: " + model.id;
        return false;
    }
    for (std::size_t index = 0; index < orderedPads.size(); ++index) {
        const SamplePad& pad = *orderedPads[index];
        const auto asset = graph_.assets.find(pad.assetId);
        if (asset == graph_.assets.end()) {
            error = "sampler pad has no decoded asset view: " + model.id + "/" + pad.id;
            return false;
        }
        const AudioAssetView& view = asset->second;
        const std::uint64_t endFrame = pad.endFrame == 0 ? view.frames : pad.endFrame;
        if (pad.startFrame >= endFrame || endFrame > view.frames) {
            error = "sampler pad source-frame range is invalid: " + model.id + "/" + pad.id;
            return false;
        }
        SamplerSlice slice;
        slice.startFrame = pad.startFrame;
        slice.endFrame = endFrame;
        slice.loopStartFrame = pad.loopStartFrame == 0 ? pad.startFrame : pad.loopStartFrame;
        slice.loopEndFrame = pad.loopEndFrame == 0 ? endFrame : pad.loopEndFrame;
        slice.rootKey = pad.rootKey;
        slice.fadeInFrames = pad.fadeInFrames;
        slice.fadeOutFrames = pad.fadeOutFrames;
        slice.tuningCents = static_cast<float>(pad.tuningCents);
        slice.loop = pad.loop;
        slice.gain = static_cast<float>(pad.gain);
        slice.attackMs = static_cast<float>(pad.attackMs);
        slice.decayMs = static_cast<float>(pad.decayMs);
        slice.sustain = static_cast<float>(pad.sustain);
        slice.releaseMs = static_cast<float>(pad.releaseMs);
        slice.pitchEnvSemitones = static_cast<float>(pad.pitchEnvSemitones);
        slice.pitchEnvDecayMs = static_cast<float>(pad.pitchEnvDecayMs);

        DrumPad drumPad;
        drumPad.midiKey = pad.key;
        drumPad.chokeGroup = pad.chokeGroup.empty() ? 0 : chokeId.at(pad.chokeGroup);
        drumPad.outputIndex = pad.outputTrackId.empty() ? kDrumChainOutput : laneIndex.at(pad.outputTrackId);
        drumPad.sliceIndex = static_cast<std::uint16_t>(index);
        drumPad.oneShot = model.kind == "drums" && !pad.loop;
        if (!rack.setPad(drumPad, SampleData{view.samples, view.frames, view.sampleRate}, slice)) {
            error = "failed to bind sampler pad: " + model.id + "/" + pad.id;
            return false;
        }
    }
    runtime.state.emplace<DrumRack>(rack);
    return true;
}

bool Engine::Impl::GraphBuilder::buildDevices(std::string& error) {
    graph_.tracks.reserve(graph_.project.tracks.size());
    auto& trackIndex = trackIndex_;
    for (const Track& modelTrack : graph_.project.tracks) {
        if (modelTrack.id.empty() || trackIndex.contains(modelTrack.id)) {
            error = "track IDs must be nonempty and unique";
            return false;
        }
        trackIndex.emplace(modelTrack.id, graph_.tracks.size());
        RuntimeTrack track;
        track.model = modelTrack;
        track.processingEnabled = modelTrack.enabled &&
            (modelTrack.kind != TrackKind::reference || graph_.options.includeReferenceTracks);
        const double pan = std::clamp(modelTrack.pan, -1.0, 1.0);
        track.leftPanGain = static_cast<float>(std::sqrt(1.0 - pan));
        track.rightPanGain = static_cast<float>(std::sqrt(1.0 + pan));
        track.baseFaderDb = modelTrack.faderDb;
        track.faderTargetDb = std::clamp(track.baseFaderDb, -120.0, 120.0);
        track.smoothedFaderDb = track.faderTargetDb;
        track.faderSmoothingCoefficient =
            1.0 - std::exp(-1.0 / (0.005 * graph_.config.sampleRate));
        track.master = modelTrack.kind == TrackKind::master;
        track.mutedByOption = std::find(graph_.mutedIds.begin(), graph_.mutedIds.end(), modelTrack.id) != graph_.mutedIds.end();
        graph_.tracks.push_back(std::move(track));
        if (modelTrack.kind == TrackKind::master) graph_.masterTracks.push_back(graph_.tracks.size() - 1);
    }
    if (graph_.masterTracks.size() != 1) {
        error = "project must contain exactly one master track";
        return false;
    }
    graph_.masterTrack = graph_.masterTracks.front();
    auto& modelDevices = modelDevices_;
    for (const Device& device : graph_.project.devices) {
        if (device.id.empty() || !modelDevices.emplace(device.id, &device).second) {
            error = "device IDs must be nonempty and globally unique";
            return false;
        }
    }
    std::map<std::string, std::vector<std::string>, std::less<>> externalByTrack;
    for (const RuntimeTrack& track : graph_.tracks) {
        for (const std::string& id : track.model.deviceIds) {
            const auto device = modelDevices.find(id);
            if (device != modelDevices.end() && device->second->kind == "external")
                externalByTrack[track.model.id].push_back(id);
        }
    }
    auto externalDetails = [&](std::string_view trackId) {
        std::string details;
        const auto found = externalByTrack.find(trackId);
        if (found == externalByTrack.end()) return details;
        for (const std::string& id : found->second) {
            if (!details.empty()) details += ", ";
            details += "device '" + id + "' on track '" + std::string(trackId) + "'";
        }
        return details;
    };
    for (auto& track : graph_.tracks) {
        if (!track.model.preFaderFreeze) continue;
        graph_.hasFreezeBindings = true;
        const auto& binding = *track.model.preFaderFreeze;
        const auto status = checkFreezeBinding(graph_.project, track.model.id, binding);
        if (!status.current || binding.algorithmVersion != 1) {
            const std::string details = externalDetails(track.model.id);
            const std::string reason = status.current ? "unsupported algorithm version" : status.reason;
            error = details.empty()
                ? "invalid pre-fader freeze on " + track.model.id + ": " + reason
                : "invalid frozen source for " + details + ": " + reason;
            return false;
        }
        const auto view = graph_.assets.find(binding.assetId);
        if (view == graph_.assets.end() || !view->second.samples ||
            view->second.sampleRate != binding.sampleRate ||
            view->second.frames != binding.programEndFrame + binding.tailFrames) {
            const std::string details = externalDetails(track.model.id);
            error = details.empty()
                ? "missing or incompatible frozen PCM: " + track.model.id + "/" + binding.assetId
                : "missing or incompatible frozen PCM for " + details + ": " + binding.assetId;
            return false;
        }
        for (const auto& id : status.sourceTrackIds) {
            auto& dependency = graph_.tracks[trackIndex.at(id)];
            dependency.freezeLocked = true;
            if (!graph_.options.renderOriginalSources && id != track.model.id && dependency.mutedByOption) {
                error = "muting frozen input " + id + " requires rendering original sources";
                return false;
            }
        }
        if (graph_.options.renderOriginalSources) continue;
        if (graph_.config.sampleRate != binding.sampleRate || graph_.config.seed != binding.seed) {
            const std::string details = externalDetails(track.model.id);
            error = details.empty()
                ? "frozen track " + track.model.id +
                    " requires its original rate and seed or rendering original sources"
                : "frozen source for " + details +
                    " does not match the requested rate/seed; original-source rendering is prohibited";
            return false;
        }
        track.stats.frozen = true;
        track.frozenPcm = view->second.samples;
        track.frozenFrames = view->second.frames;
        const bool ignoreProgramEnd = std::find(
            graph_.ignoreFrozenProgramEndTrackIds.begin(),
            graph_.ignoreFrozenProgramEndTrackIds.end(), track.model.id) !=
            graph_.ignoreFrozenProgramEndTrackIds.end();
        if (!ignoreProgramEnd)
            graph_.frozenProgramEnd = std::max(graph_.frozenProgramEnd, binding.programEndFrame);
        graph_.frozenDevices.insert(track.model.deviceIds.begin(), track.model.deviceIds.end());
    }
    if (!externalByTrack.empty()) {
        std::string affected;
        bool hasUnfrozen = false;
        for (const auto& [trackId, deviceIds] : externalByTrack) {
            for (const std::string& id : deviceIds) {
                if (!affected.empty()) affected += ", ";
                affected += "device '" + id + "' on track '" + trackId + "'";
            }
            const auto found = trackIndex.find(trackId);
            if (found == trackIndex.end() || !graph_.tracks[found->second].stats.frozen)
                hasUnfrozen = true;
        }
        if (graph_.options.externalDevicePolicy == ExternalDevicePolicy::rejectUnresolved) {
            error = "unresolved external device(s): " + affected +
                "; choose validated frozen sources explicitly or cancel";
            return false;
        }
        if (graph_.options.renderOriginalSources) {
            error = "original-source rendering is prohibited for unresolved external device(s): " +
                affected;
            return false;
        }
        if (hasUnfrozen) {
            error = "external device(s) have no valid current frozen PCM source: " + affected +
                "; repair the freeze and its managed PCM before choosing frozen sources";
            return false;
        }
        for (const auto& [trackId, deviceIds] : externalByTrack) {
            for (const std::string& id : deviceIds) {
                const Device* device = modelDevices.at(id);
                if (!device->external ||
                    device->external->fallbackPolicy != ExternalFallbackPolicy::frozenOnly) {
                    error = "external device '" + id + "' on track '" + trackId +
                        "' refuses frozen-only fallback";
                    return false;
                }
            }
        }
    }


    std::map<std::string, std::size_t, std::less<>> runtimeById;
    graph_.devices.reserve(graph_.project.devices.size() - std::min(graph_.project.devices.size(), graph_.frozenDevices.size()));
    for (std::size_t trackIdx = 0; trackIdx < graph_.tracks.size(); ++trackIdx) {
        RuntimeTrack& track = graph_.tracks[trackIdx];
        for (std::size_t chainPosition = 0; chainPosition < track.model.deviceIds.size(); ++chainPosition) {
            const std::string& id = track.model.deviceIds[chainPosition];
            const auto source = modelDevices.find(id);
            if (source == modelDevices.end()) {
                error = "track " + track.model.id + " references missing device " + id;
                return false;
            }
            if (runtimeById.contains(id)) {
                error = "device " + id + " is attached to more than one track";
                return false;
            }
            if (track.stats.frozen) {
                runtimeById.emplace(id, kInvalid);
                continue;
            }
            const Device& model = *source->second;
            RuntimeDevice runtime;
            runtime.id = model.id;
            runtime.kindName = model.kind;
            runtime.track = trackIdx;
            runtime.chainPosition = chainPosition;
            runtime.sidechainTrackId = model.sidechainTrackId;
            runtime.sidechainPreFader = model.sidechainPreFader;
            bool known = false;
            if (model.kind == "modular") {
                runtime.kind = RuntimeKind::modular;
                const std::uint64_t seed = model.seed != 0 ? model.seed : mix64(graph_.config.seed ^ hashString(model.id));
                runtime.seed = seed;
                modular::PatchGraph graph = modular::PatchGraph::default_patch();
                const auto encoded = model.extensions.rawValues.find("modular_patch");
                if (encoded != model.extensions.rawValues.end()) {
                    try {
                        const ModularPatchDecodeResult decoded =
                            parseModularPatch(nlohmann::json::parse(encoded->second));
                        if (!decoded) {
                            error = "invalid modular_patch on " + model.id;
                            if (!decoded.issues.empty()) {
                                const auto& issue = decoded.issues.front();
                                error += ": " + issue.path + " " + issue.code + " " + issue.message;
                            }
                            return false;
                        }
                        graph = *decoded.graph;
                    } catch (const std::exception& exception) {
                        error = "invalid modular_patch on " + model.id + ": " + exception.what();
                        return false;
                    }
                }
                const modular::CompileResult compiled =
                    modular::compile(graph, {graph_.config.sampleRate, 1, 16, seed});
                if (!compiled) {
                    error = "cannot compile modular_patch on " + model.id + ": " +
                            std::string(compiled.diagnostic.message);
                    return false;
                }
                runtime.modularVoiceLimit = compiled.patch.maxVoices;
                auto renderer = std::make_unique<modular::Renderer>();
                if (!renderer->prepare(compiled.patch)) {
                    error = "cannot prepare modular instrument " + model.id;
                    return false;
                }
                runtime.state.emplace<ModularState>(std::move(renderer));
                known = true;
            } else if (model.kind == "synth") {
                runtime.kind = RuntimeKind::synth;
                const std::uint64_t seed = model.seed != 0 ? model.seed : mix64(graph_.config.seed ^ hashString(model.id));
                runtime.seed = seed;
                Synthesizer synth{SynthConfig{graph_.config.sampleRate, 16, seed}};
                synth.set_legacy_bipolar_modulation(model.algorithmVersion == 1);
                runtime.state.emplace<Synthesizer>(std::move(synth));
                if (!buildWavetables(runtime, model, error)) return false;
                known = true;
            } else if (model.kind == "sampler" || model.kind == "drums") {
                runtime.kind = model.kind == "sampler" ? RuntimeKind::sampler : RuntimeKind::drums;
                if (!buildSamplerDevice(runtime, model, error)) return false;
                known = true;
            } else {
                for (const EffectDescriptor& descriptor : effect_catalog()) {
                    if (descriptor.deviceKind == model.kind) {
                        known = true;
                        switch (descriptor.kind) {
                        case EffectKind::envelope: {
                            runtime.kind = RuntimeKind::envelope;
                            EnvelopeFollower node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<EnvelopeFollower>(node);
                            break;
                        }
                        case EffectKind::filter: {
                            runtime.kind = RuntimeKind::filter;
                            Filter node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Filter>(node);
                            break;
                        }
                        case EffectKind::gain: {
                            runtime.kind = RuntimeKind::gain;
                            Gain node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Gain>(node);
                            break;
                        }
                        case EffectKind::saturation: {
                            runtime.kind = RuntimeKind::saturation;
                            Saturation node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Saturation>(node);
                            break;
                        }
                        case EffectKind::reverb: {
                            runtime.kind = RuntimeKind::reverb;
                            Reverb node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Reverb>(std::move(node));
                            break;
                        }
                        case EffectKind::equalizer: {
                            runtime.kind = RuntimeKind::equalizer;
                            Equalizer node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Equalizer>(node);
                            break;
                        }
                        case EffectKind::compressor: {
                            runtime.kind = RuntimeKind::compressor;
                            Compressor node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Compressor>(node);
                            break;
                        }
                        case EffectKind::delay: {
                            runtime.kind = RuntimeKind::delay;
                            Delay node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Delay>(std::move(node));
                            break;
                        }
                        case EffectKind::limiter: {
                            runtime.kind = RuntimeKind::limiter;
                            Limiter node;
                            const auto configured = model.parameters.find("lookahead_frames");
                            const double frames = configured == model.parameters.end() ? 0.0 : configured->second;
                            if (!isFinite(frames) || frames < 0 || frames > 2048 || frames != std::floor(frames)) {
                                error = "invalid limiter lookahead_frames on " + model.id;
                                return false;
                            }
                            runtime.limiterLookaheadFrames = track.processingEnabled
                                ? static_cast<std::uint32_t>(frames) : 0U;
                            // Routing decides whether the delay is reachable before
                            // its node buffer or PDC budget is allocated.
                            if (!node.prepare(graph_.config.sampleRate, 0)) {
                                error = "cannot prepare limiter lookahead on " + model.id;
                                return false;
                            }
                            runtime.state.emplace<Limiter>(std::move(node));
                            break;
                        }
                        case EffectKind::stereo_width: {
                            runtime.kind = RuntimeKind::stereoWidth;
                            StereoWidth node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<StereoWidth>(node);
                            break;
                        }
                        case EffectKind::lfo: {
                            runtime.kind = RuntimeKind::lfo;
                            Lfo node;
                            node.prepare(graph_.config.sampleRate);
                            runtime.state.emplace<Lfo>(node);
                            break;
                        }
                        case EffectKind::macro: {
                            runtime.kind = RuntimeKind::macro;
                            Macro node;
                            runtime.state.emplace<Macro>(node);
                            break;
                        }
                        case EffectKind::mastering: {
                            runtime.kind = RuntimeKind::mastering;
                            MasteringProcessor node;
                            if (!node.prepare(graph_.config.sampleRate)) {
                                error = "cannot prepare mastering processor on " + model.id;
                                return false;
                            }
                            runtime.masteringSettings = node.settings();
                            runtime.state.emplace<MasteringProcessor>(std::move(node));
                            break;
                        }
                        }
                        break;
                    }
                }
            }
            if (!known) {
                error = "unsupported device kind '" + model.kind + "' on device " + model.id;
                return false;
            }
            runtime.publishedSourceOffset = graph_.modulationSourceCount;
            for (const CatalogModulationSource& sourcePort : catalog_modulation_sources(model.kind)) {
                std::uint32_t sourceId{};
                if (!catalog_modulation_source_id(model.kind, sourcePort.key, sourceId) ||
                    sourceId != sourcePort.runtimeId) {
                    error = "modulation source catalog ID mismatch for " + model.id + "/" +
                            std::string(sourcePort.key);
                    return false;
                }
                runtime.globalSourceIds.push_back(sourceId);
            }
            runtime.globalSourceValues.resize(runtime.globalSourceIds.size());
            graph_.modulationSourceCount += runtime.globalSourceIds.size();
            const std::size_t deviceIndex = graph_.devices.size();
            runtimeById.emplace(id, deviceIndex);
            track.devices.push_back(deviceIndex);
            graph_.devices.push_back(std::move(runtime));
        }
    }
    for (const auto& [id, model] : modelDevices) {
        (void)model;
        if (!runtimeById.contains(id)) {
            error = "unattached device is not executable: " + id;
            return false;
        }
    }
    return true;
}

bool Engine::Impl::GraphBuilder::buildParameters(std::string& error) {
    const auto& modelDevices = modelDevices_;
    auto configureSmoothing = [&](RuntimeParameter& parameter, const ParamSpec& spec) {
        if (!isFinite(spec.smoothingMs) || spec.smoothingMs < 0.0) return false;
        if (spec.valueType == ParamValueType::continuous && spec.smoothingMs > 0.0) {
            parameter.smoothingMs = spec.smoothingMs;
            parameter.smoothingCoefficient =
                std::exp(-1.0 / (graph_.config.sampleRate * spec.smoothingMs * 0.001));
        }
        parameter.smoothedValue = parameter.initialValue;
        return true;
    };
    for (std::size_t deviceIndex = 0; deviceIndex < graph_.devices.size(); ++deviceIndex) {
        RuntimeDevice& runtime = graph_.devices[deviceIndex];
        const Device& model = *modelDevices.at(runtime.id);
        std::map<std::string, std::uint32_t, std::less<>> keyToIndex;
        if (runtime.kind == RuntimeKind::synth) {
            for (const ParamSpec& spec : catalog_parameters(model.kind)) {
                SynthParameter synthParameter{};
                std::uint32_t catalogId{};
                if (!synth_parameter_id(spec.key, synthParameter) ||
                    !catalog_parameter_id(model.kind, spec.key, catalogId)) {
                    error = "catalog/Tone parameter is not resolvable: " + model.id + "/" + spec.key;
                    return false;
                }
                if (catalogId != static_cast<std::uint32_t>(synthParameter)) {
                    error = "catalog/Tone synth parameter ID mismatch for " + model.id + "/" + spec.key;
                    return false;
                }
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::synth;
                parameter.synthParameter = catalogId;
                parameter.defaultValue = spec.defaultValue;
                const auto value = model.parameters.find(spec.key);
                const std::string_view parentKey = legacy_synth_parent_key(spec.key);
                std::size_t legacyParentIndex = kInvalid;
                double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                if (value == model.parameters.end() && !parentKey.empty()) {
                    const auto parent = keyToIndex.find(parentKey);
                    if (parent == keyToIndex.end()) {
                        error = "legacy synth parent parameter is missing from catalog order: " +
                                model.id + "/" + std::string(parentKey);
                        return false;
                    }
                    legacyParentIndex = parent->second;
                    initial = graph_.parameters[legacyParentIndex].initialValue;
                }
                parameter.legacyParentIndex = legacyParentIndex;
                parameter.initialValue = initial;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                parameter.readOnly = spec.readOnly;
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                if (!configureSmoothing(parameter, spec)) {
                    error = "invalid smoothing metadata for " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(graph_.parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                graph_.parameters.push_back(std::move(parameter));
                if (legacyParentIndex != kInvalid)
                    graph_.parameters[legacyParentIndex].legacyChildren.push_back(parameterIndex);
                if (!graph_.applyParameter(parameterIndex, initial)) {
                    error = "invalid synth parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                graph_.parameters[parameterIndex].baseNow = initial;
                graph_.parameters[parameterIndex].targetNow = initial;
            }
        } else if (runtime.kind == RuntimeKind::modular) {
            for (const ParamSpec& spec : catalog_parameters(model.kind)) {
                std::uint32_t catalogId{};
                if (!catalog_parameter_id(model.kind, spec.key, catalogId) ||
                    catalogId != static_cast<std::uint32_t>(ModularParameterId::level) ||
                    catalog_parameter_key(model.kind, catalogId) != spec.key) {
                    error = "catalog/modular parameter is not resolvable: " + model.id + "/" + spec.key;
                    return false;
                }
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::modular;
                parameter.modularParameter = catalogId;
                parameter.defaultValue = spec.defaultValue;
                const auto value = model.parameters.find(spec.key);
                const double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                parameter.initialValue = initial;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                parameter.readOnly = spec.readOnly;
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                if (!configureSmoothing(parameter, spec)) {
                    error = "invalid smoothing metadata for " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(graph_.parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                graph_.parameters.push_back(std::move(parameter));
                if (!graph_.applyParameter(parameterIndex, initial)) {
                    error = "invalid modular parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                graph_.parameters[parameterIndex].baseNow = initial;
                graph_.parameters[parameterIndex].targetNow = initial;
            }
        } else if (runtime.kind == RuntimeKind::sampler || runtime.kind == RuntimeKind::drums) {
            for (const ParamSpec& spec : catalog_parameters(model.kind)) {
                SamplerParameter samplerParameter{};
                std::uint32_t catalogId{};
                if (!sampler_parameter_id(spec.key, samplerParameter) ||
                    !catalog_parameter_id(model.kind, spec.key, catalogId)) {
                    error = "catalog/Sampler parameter is not resolvable: " + model.id + "/" + spec.key;
                    return false;
                }
                if (catalogId != static_cast<std::uint32_t>(samplerParameter)) {
                    error = "catalog/Sampler parameter ID mismatch for " + model.id + "/" + spec.key;
                    return false;
                }
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::sampler;
                parameter.samplerParameter = catalogId;
                parameter.defaultValue = spec.defaultValue;
                const auto value = model.parameters.find(spec.key);
                const double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                parameter.initialValue = initial;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                parameter.readOnly = spec.readOnly;
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                if (!configureSmoothing(parameter, spec)) {
                    error = "invalid smoothing metadata for " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(graph_.parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                graph_.parameters.push_back(std::move(parameter));
                if (!graph_.applyParameter(parameterIndex, initial)) {
                    error = "invalid sampler parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                graph_.parameters[parameterIndex].baseNow = initial;
                graph_.parameters[parameterIndex].targetNow = initial;
            }
        } else {
            EffectKind effectKind{};
            bool foundKind = false;
            for (const EffectDescriptor& descriptor : effect_catalog()) {
                if (descriptor.deviceKind == model.kind) {
                    effectKind = descriptor.kind;
                    foundKind = true;
                    break;
                }
            }
            if (!foundKind) {
                error = "missing effect descriptor for " + model.kind;
                return false;
            }
            for (const ParamSpec& spec : catalog_parameters(model.kind)) {
                ParameterId effectParameter{};
                std::uint32_t catalogId{};
                if (!parameter_id(effectKind, spec.key, effectParameter) ||
                    !catalog_parameter_id(model.kind, spec.key, catalogId)) {
                    error = "catalog/Effects parameter is not resolvable: " + model.id + "/" + spec.key;
                    return false;
                }
                if (catalogId != static_cast<std::uint32_t>(effectParameter)) {
                    error = "catalog/Effects parameter ID mismatch for " + model.id + "/" + spec.key;
                    return false;
                }
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::effect;
                parameter.effectParameter = static_cast<ParameterId>(catalogId);
                parameter.defaultValue = spec.defaultValue;
                const auto value = model.parameters.find(spec.key);
                const double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                parameter.initialValue = initial;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                // Structural settings are writable in the model only. DSP memory
                // was fixed by prepare(); never forward these to a runtime setter.
                parameter.readOnly = spec.readOnly ||
                    (runtime.kind == RuntimeKind::limiter && spec.key == "lookahead_frames");
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                if (!configureSmoothing(parameter, spec)) {
                    error = "invalid smoothing metadata for " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(graph_.parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                graph_.parameters.push_back(std::move(parameter));
                if (!graph_.applyParameter(parameterIndex, initial)) {
                    error = "invalid effect parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                graph_.parameters[parameterIndex].baseNow = initial;
                graph_.parameters[parameterIndex].targetNow = initial;
            }
        }
        for (const auto& [key, value] : model.parameters) {
            (void)value;
            if (!keyToIndex.contains(key)) {
                error = "unknown " + model.kind + " parameter: " + model.id + "/" + key;
                return false;
            }
        }
        auto& lookup = graph_.parameterLookup[runtime.id];
        for (const auto& [key, index] : keyToIndex) lookup.emplace(key, index);
    }
    return true;
}

bool Engine::Impl::GraphBuilder::buildRoutes(std::string& error) {
    const auto& trackById = trackIndex_;
        for (std::size_t sourceIndex = 0; sourceIndex < graph_.tracks.size(); ++sourceIndex) {
        RuntimeTrack& source = graph_.tracks[sourceIndex];
        if (!source.master) {
            const std::string& outputId = source.model.outputId;
            const auto target = outputId.empty() ? trackById.find(graph_.tracks[graph_.masterTrack].model.id) : trackById.find(outputId);
            if (target == trackById.end()) {
                error = "track " + source.model.id + " has unknown outputId " + outputId;
                return false;
            }
            if (target->second == sourceIndex) {
                error = "track output routes to itself: " + source.model.id;
                return false;
            }
            source.outputTrack = target->second;
        } else if (!source.model.outputId.empty()) {
            const auto output = std::find_if(graph_.project.outputs.begin(), graph_.project.outputs.end(), [&](const NamedOutput& item) {
                return item.id == source.model.outputId;
            });
            if (output == graph_.project.outputs.end() || output->channels != 2) {
                error = "master outputId must name an available stereo output";
                return false;
            }
        }
        for (const Send& send : source.model.sends) {
            const auto target = trackById.find(send.targetTrackId);
            if (target == trackById.end() || target->second == sourceIndex || !isFinite(send.gain)) {
                error = "invalid send route from track " + source.model.id;
                return false;
            }
            if (send.sidechain && source.model.kind == TrackKind::reference &&
                !graph_.options.includeReferenceTracks) {
                error = "excluded reference track cannot feed a sidechain: " + source.model.id;
                return false;
            }
            if (source.processingEnabled && graph_.tracks[target->second].processingEnabled)
                source.sends.push_back({sourceIndex, target->second, send.gain, send.preFader, send.sidechain, send.id});
        }
        std::sort(source.sends.begin(), source.sends.end(),
            [](const Route& a, const Route& b) { return a.id < b.id; });
        source.mutedByOption = source.mutedByOption ||
            std::find(graph_.mutedIds.begin(), graph_.mutedIds.end(), source.model.id) != graph_.mutedIds.end();
    }
    for (RuntimeDevice& device : graph_.devices) {
        if (!device.sidechainTrackId.empty()) {
            const auto source = trackById.find(device.sidechainTrackId);
            if (source == trackById.end()) {
                error = "device " + device.id + " references unknown sidechain track " + device.sidechainTrackId;
                return false;
            }
            if (graph_.tracks[source->second].model.kind == TrackKind::reference &&
                !graph_.options.includeReferenceTracks) {
                error = "excluded reference track cannot be a sidechain source: " + device.sidechainTrackId;
                return false;
            }
            if (!detail::supports_direct_device_sidechain(device.kindName)) {
                error = "device " + device.id + " of kind " + device.kindName +
                        " does not support direct sidechain input";
                return false;
            }
            device.sidechainTrack = source->second;
            device.hasSidechain = true;
        }
    }
    for (const RuntimeTrack& source : graph_.tracks) {
        for (const Route& route : source.sends) {
            if (!route.sidechain) continue;
            bool supportedDetector = false;
            bool unsupportedM3Target = false;
            for (const std::size_t deviceIndex : graph_.tracks[route.target].devices) {
                RuntimeDevice& device = graph_.devices[deviceIndex];
                device.hasSidechain = true;
                supportedDetector = supportedDetector ||
                    device.kind == RuntimeKind::envelope || device.kind == RuntimeKind::filter ||
                    device.kind == RuntimeKind::gain || device.kind == RuntimeKind::compressor;
                unsupportedM3Target = unsupportedM3Target ||
                    device.kind == RuntimeKind::mastering || device.kind == RuntimeKind::modular;
            }
            if (unsupportedM3Target && !supportedDetector) {
                error = "sidechain route to track " + graph_.tracks[route.target].model.id +
                        " has no supported detector; mastering and modular devices do not accept sidechain input";
                return false;
            }
        }
    }

    // A solo keeps its own downstream path and only those incoming routes required
    // to build the selected track. Route flags avoid leaking a dependency's other
    // sends or sibling sampler lanes into the solo mix.
    if (graph_.soloIds.empty()) {
        for (const RuntimeTrack& track : graph_.tracks)
            if (track.model.solo && track.processingEnabled)
                graph_.soloIds.push_back(track.model.id);
    }
    graph_.soloIds.erase(std::remove_if(graph_.soloIds.begin(), graph_.soloIds.end(),
        [&](const std::string& id) {
            const auto found = trackById.find(id);
            return found != trackById.end() &&
                   !graph_.tracks[found->second].processingEnabled;
        }), graph_.soloIds.end());
    graph_.hasSolo = !graph_.soloIds.empty();
    for (RuntimeTrack& track : graph_.tracks) {
        track.soloPath = !graph_.hasSolo;
        track.soloOutputPath = !graph_.hasSolo;
        for (Route& route : track.sends) route.soloAudioPath = !graph_.hasSolo;
    }
    for (RuntimeDevice& device : graph_.devices)
        device.soloLaneOutputPath.assign(device.laneTargetTracks.size(), graph_.hasSolo ? 0U : 1U);

    if (graph_.hasSolo) {
        std::vector<std::uint8_t> backwardProcessed(graph_.tracks.size());
        std::vector<std::uint8_t> forwardProcessed(graph_.tracks.size());
        std::vector<std::size_t> backwardPending;
        std::vector<std::size_t> forwardPending;
        std::vector<std::size_t> relevantTracks;

        auto markRelevant = [&](std::size_t trackIndex) {
            if (!graph_.tracks[trackIndex].soloPath) {
                graph_.tracks[trackIndex].soloPath = true;
                relevantTracks.push_back(trackIndex);
            }
        };
        auto markDependency = [&](std::size_t trackIndex) {
            if (!graph_.tracks[trackIndex].processingEnabled) return;
            markRelevant(trackIndex);
            if (!backwardProcessed[trackIndex]) backwardPending.push_back(trackIndex);
        };
        for (const std::string& id : graph_.soloIds) {
            const auto found = trackById.find(id);
            if (found == trackById.end()) {
                error = "unknown solo track " + id;
                return false;
            }
            const std::size_t root = found->second;
            markDependency(root);
            forwardPending.push_back(root);
        }

        auto markIncoming = [&](std::size_t target) {
            if (!graph_.tracks[target].processingEnabled) return;
            auto incoming = [&](std::size_t source) {
                if (!graph_.tracks[source].processingEnabled) return;
                markRelevant(source);
                if (!backwardProcessed[source]) backwardPending.push_back(source);
            };
            for (std::size_t source = 0; source < graph_.tracks.size(); ++source) {
                RuntimeTrack& track = graph_.tracks[source];
                if (!track.processingEnabled) continue;
                if (track.outputTrack == target) {
                    track.soloOutputPath = true;
                    incoming(source);
                }
                for (Route& route : track.sends) {
                    if (!route.sidechain && route.target == target) {
                        route.soloAudioPath = true;
                        incoming(source);
                    }
                }
                for (const std::size_t deviceIndex : track.devices) {
                    RuntimeDevice& device = graph_.devices[deviceIndex];
                    for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
                        if (device.laneTargetTracks[lane] != target) continue;
                        device.soloLaneOutputPath[lane] = 1U;
                        incoming(source);
                    }
                }
            }
        };
        while (!backwardPending.empty()) {
            const std::size_t target = backwardPending.back();
            backwardPending.pop_back();
            if (backwardProcessed[target]) continue;
            backwardProcessed[target] = 1;
            markIncoming(target);
        }

        auto markOutgoing = [&](std::size_t source) {
            RuntimeTrack& track = graph_.tracks[source];
            if (!track.processingEnabled) return;
            auto outgoing = [&](std::size_t target) {
                if (!graph_.tracks[target].processingEnabled) return;
                markRelevant(target);
                if (!forwardProcessed[target]) forwardPending.push_back(target);
            };
            if (track.outputTrack != kInvalid) {
                track.soloOutputPath = true;
                outgoing(track.outputTrack);
            }
            for (Route& route : track.sends) {
                if (route.sidechain) continue;
                route.soloAudioPath = true;
                outgoing(route.target);
            }
            for (const std::size_t deviceIndex : track.devices) {
                RuntimeDevice& device = graph_.devices[deviceIndex];
                for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
                    device.soloLaneOutputPath[lane] = 1U;
                    outgoing(device.laneTargetTracks[lane]);
                }
            }
        };
        while (!forwardPending.empty()) {
            const std::size_t source = forwardPending.back();
            forwardPending.pop_back();
            if (forwardProcessed[source]) continue;
            forwardProcessed[source] = 1;
            markOutgoing(source);
        }

        // Detector sources are independent dependencies, not audio forwarding
        // paths. Include their upstream mix but never enable their other outputs.
        std::size_t scan = 0;
        while (scan < relevantTracks.size()) {
            const std::size_t target = relevantTracks[scan++];
            for (const std::size_t deviceIndex : graph_.tracks[target].devices) {
                const RuntimeDevice& device = graph_.devices[deviceIndex];
                if (device.sidechainTrack != kInvalid) markDependency(device.sidechainTrack);
            }
            for (const RuntimeTrack& source : graph_.tracks) {
                for (const Route& route : source.sends) {
                    if (route.sidechain && route.target == target) markDependency(route.source);
                }
            }
            while (!backwardPending.empty()) {
                const std::size_t dependency = backwardPending.back();
                backwardPending.pop_back();
                if (backwardProcessed[dependency]) continue;
                backwardProcessed[dependency] = 1;
                markIncoming(dependency);
            }
        }
        // A solo propagated into (rather than originating at or downstream
        // of) a frozen sum can select only a subset of its baked input edges.
        for (std::size_t i = 0; i < graph_.tracks.size(); ++i) {
            if (graph_.tracks[i].frozenPcm && forwardProcessed[i] && !backwardProcessed[i]) {
                error = "solo enters frozen sum " + graph_.tracks[i].model.id +
                    "; render original sources to isolate an upstream input";
                return false;
            }
        }
    }
    return true;
}

bool Engine::Impl::GraphBuilder::buildEventsAndClips(std::string& error) {
    graph_.events.clear();
    graph_.scheduledNotes.clear();
    graph_.scheduledMidiControls.clear();

    const auto& trackById = trackIndex_;
    std::map<std::string, const Pattern*, std::less<>> patternById;
    for (const Pattern& pattern : graph_.project.patterns) patternById.emplace(pattern.id, &pattern);
    std::map<std::string, AudioAssetView, std::less<>> assetById = graph_.assets;
    const std::uint32_t renderRate = graph_.clock->sample_rate();
    std::vector<const Clip*> orderedClips;
    orderedClips.reserve(graph_.project.clips.size());
    for (const Clip& clip : graph_.project.clips) orderedClips.push_back(&clip);
    std::sort(orderedClips.begin(), orderedClips.end(),
        [](const Clip* a, const Clip* b) { return a->id < b->id; });
    std::set<NoteToken> usedTokens;
    std::uint64_t order = 0;
    for (const Clip* clipPtr : orderedClips) {
        const Clip& clip = *clipPtr;
        const auto trackIt = trackById.find(clip.trackId);
        if (trackIt == trackById.end()) {
            error = "clip references missing track " + clip.trackId;
            return false;
        }
        const std::size_t trackIndex = trackIt->second;
        if (!graph_.tracks[trackIndex].processingEnabled) continue;
        const bool frozen = graph_.tracks[trackIndex].stats.frozen;
        if (frozen && !clip.assetId.empty()) continue;
        const AudioAssetView* audioAsset = nullptr;
        std::uint64_t sourceEnd{};
        if (!clip.assetId.empty()) {
            const auto assetIt = assetById.find(clip.assetId);
            if (assetIt == assetById.end()) {
                error = "audio clip has no decoded asset view: " + clip.assetId;
                return false;
            }
            audioAsset = &assetIt->second;
            sourceEnd = clip.sourceEndFrame == 0 ? audioAsset->frames : clip.sourceEndFrame;
            if (clip.sourceStartFrame >= sourceEnd || sourceEnd > audioAsset->frames) {
                error = "audio clip source range is invalid: " + clip.id;
                return false;
            }
        }
        std::uint64_t startFrame{};
        std::uint64_t endFrame{};
        if (clip.timebase == ClipTimebase::absolute) {
            if (clip.absoluteDurationFrames == 0) {
                error = "absolute clip has no duration: " + clip.id;
                return false;
            }
            if (clip.absoluteDurationFrames >
                std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
                error = "absolute clip project-frame interval overflows uint64: " + clip.id;
                return false;
            }
            const std::uint64_t projectEnd = clip.absoluteFrameAnchor + clip.absoluteDurationFrames;
            const auto scaledStart = TimelineClock::scale_frame(
                clip.absoluteFrameAnchor, graph_.project.sampleRate, renderRate);
            if (!scaledStart) {
                error = "absolute clip start frame cannot be represented at engine sample rate: " + clip.id;
                return false;
            }
            startFrame = *scaledStart;
            const auto scaledEnd = TimelineClock::scale_frame(projectEnd, graph_.project.sampleRate, renderRate);
            if (!scaledEnd) {
                error = "absolute clip end frame cannot be represented at engine sample rate: " + clip.id;
                return false;
            }
            endFrame = *scaledEnd;
        } else {
            startFrame = graph_.clock->frame_at(clip.start);
            endFrame = graph_.clock->frame_at(clip.start + clip.length);
        }
        if (endFrame <= startFrame) {
            error = "clip has empty or reversed interval: " + clip.id;
            return false;
        }
        if (audioAsset != nullptr) {
            const std::size_t clipIndex = graph_.clips.size();
            graph_.clips.push_back({trackIndex, audioAsset->samples, audioAsset->frames, audioAsset->sampleRate,
                             clip.sourceStartFrame, sourceEnd, startFrame, endFrame,
                             clip.gain, clip.loop, clip.id, projectClipPlaybackMasks(clip, renderRate)});
            graph_.tracks[trackIndex].clips.push_back(clipIndex);
            continue;
        }
        if (clip.patternId.empty()) continue;
        const auto patternIt = patternById.find(clip.patternId);
        if (patternIt == patternById.end()) {
            error = "clip references missing pattern " + clip.patternId;
            return false;
        }
        const Pattern& pattern = *patternIt->second;
        long double period = beatValueLong(pattern.loopDuration);
        std::vector<const Note*> orderedNotes;
        orderedNotes.reserve(pattern.notes.size());
        for (const Note& note : pattern.notes) orderedNotes.push_back(&note);
        std::sort(orderedNotes.begin(), orderedNotes.end(),
            [](const Note* a, const Note* b) { return a->id < b->id; });
        if (period <= 0.0L) {
            for (const Note* note : orderedNotes) {
                period = std::max(period, beatValueLong(note->start) + beatValueLong(note->length));
            }
            if (period <= 0.0L) period = 4.0L;
        }
        const long double sourceOffset = beatValueLong(clip.sourceOffset);
        const long double clipStart = clip.timebase == ClipTimebase::musical
            ? beatValueLong(clip.start)
            : graph_.clock->at_frame(startFrame).qn;
        const long double clipEndQuarter = clip.timebase == ClipTimebase::musical
            ? clipStart + beatValueLong(clip.length)
            : graph_.clock->at_frame(endFrame).qn;
        const long double clipLength = clipEndQuarter - clipStart;
        for (const Note* notePtr : orderedNotes) {
            const Note& note = *notePtr;
            const long double notePosition = beatValueLong(note.start);
            const long double noteLength = beatValueLong(note.length);
            const long double noteEnd = notePosition + noteLength;
            std::vector<long double> expressionOffsets;
            expressionOffsets.reserve(note.pitchExpression.size() + note.pressureExpression.size() +
                                      note.timbreExpression.size());
            for (const ExpressionPoint& point : note.pitchExpression)
                expressionOffsets.push_back(beatValueLong(point.offset));
            for (const ExpressionPoint& point : note.pressureExpression)
                expressionOffsets.push_back(beatValueLong(point.offset));
            for (const ExpressionPoint& point : note.timbreExpression)
                expressionOffsets.push_back(beatValueLong(point.offset));
            std::sort(expressionOffsets.begin(), expressionOffsets.end());
            expressionOffsets.erase(std::unique(expressionOffsets.begin(), expressionOffsets.end()),
                                    expressionOffsets.end());
            std::uint64_t firstIteration = 0;
            if (clip.loop && noteEnd <= sourceOffset) {
                const long double first = std::floor((sourceOffset - noteEnd) / period) + 1.0L;
                if (first > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
                    error = "clip source offset produces too many pattern repetitions: " + clip.id;
                    return false;
                }
                firstIteration = static_cast<std::uint64_t>(first);
            }
            for (std::uint64_t repetition = firstIteration;; ++repetition) {
                const long double rawStart = static_cast<long double>(repetition) * period + notePosition - sourceOffset;
                if (rawStart >= clipLength) break;
                const long double rawEnd = rawStart + noteLength;
                if (rawEnd > 0.0L) {
                    const long double localStart = std::max(0.0L, rawStart);
                    const long double localEnd = std::min(clipLength, rawEnd);
                    if (localEnd > localStart) {
                        const long double noteStartQuarter = clipStart + localStart;
                        const long double noteEndQuarter = clipStart + localEnd;
                        std::uint64_t noteStartFrame = graph_.clock->frame_at_qn(noteStartQuarter);
                        std::uint64_t noteEndFrame = graph_.clock->frame_at_qn(noteEndQuarter);
                        noteStartFrame = std::max(noteStartFrame, startFrame);
                        noteEndFrame = std::min(noteEndFrame, endFrame);
                        if (noteEndFrame > noteStartFrame) {
                            const std::uint64_t deterministicSeed = makeToken(clip.id, note.id, repetition);
                            NoteToken token = deterministicSeed & kArrangementTokenMask;
                            if (token == 0) token = 1;
                            std::uint64_t collision = 0;
                            while (!usedTokens.insert(token).second) {
                                token = mix64(token ^ (++collision * 0x9e3779b97f4a7c15ULL)) &
                                    kArrangementTokenMask;
                                if (token == 0) token = collision + 1U;
                            }
                            const auto pitch = static_cast<std::uint8_t>(
                                std::clamp<int>(static_cast<int>(note.pitch) + clip.transpose, 0, 127));
                            const double noteVelocity = std::clamp(note.velocity * clip.gain, 0.0, 1.0);
                            const long double startQuarter = clip.timebase == ClipTimebase::absolute
                                ? graph_.clock->at_frame(noteStartFrame).qn : clipStart + localStart;
                            const long double endQuarter = clip.timebase == ClipTimebase::absolute
                                ? graph_.clock->at_frame(noteEndFrame).qn : clipStart + localEnd;
                            const std::string& trackId = graph_.tracks[trackIndex].model.id;
                            graph_.scheduledNotes.push_back({trackId, clip.id, pattern.id, note.id, repetition,
                                noteStartFrame, noteEndFrame, startQuarter, endQuarter, token, note.channel,
                                pitch, note.cents, noteVelocity});
                            // Preserve SMF schedule/token identity, but do not
                            // compile a single runtime voice event for this clip.
                            if (frozen) {
                                if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
                                continue;
                            }
                            graph_.events.push_back({noteStartFrame, ScheduledKind::noteOn, trackIndex, token,
                                pitch, static_cast<float>(noteVelocity), trackId, clip.id, note.id,
                                note.channel, order++, 0.0, 0.0F, 0.0F, deterministicSeed});
                            graph_.events.push_back({noteEndFrame, ScheduledKind::noteOff, trackIndex, token, 0,
                                0.0F, trackId, clip.id, note.id, note.channel, order++});
                            const long double elapsedAtStart = std::max(0.0L, localStart - rawStart);
                            const double startPitchCents = note.cents +
                                expressionValueAt(note.pitchExpression, elapsedAtStart);
                            const float startPressure = static_cast<float>(std::clamp(
                                expressionValueAt(note.pressureExpression, elapsedAtStart), 0.0, 1.0));
                            const float startTimbre = static_cast<float>(std::clamp(
                                expressionValueAt(note.timbreExpression, elapsedAtStart), 0.0, 1.0));
                            graph_.events.push_back({noteStartFrame, ScheduledKind::noteExpression, trackIndex, token,
                                pitch, 0.0F, trackId, clip.id, note.id, note.channel, order++,
                                startPitchCents, startPressure, startTimbre});
                            for (const long double offset : expressionOffsets) {
                                const long double localAt = rawStart + offset;
                                if (offset <= elapsedAtStart || offset >= noteLength ||
                                    localAt <= localStart || localAt >= localEnd) continue;
                                std::uint64_t expressionFrame{};
                                expressionFrame = graph_.clock->frame_at_qn(clipStart + localAt);
                                expressionFrame = std::max(expressionFrame, noteStartFrame);
                                if (expressionFrame >= noteEndFrame) continue;
                                const double pitchCents = note.cents + expressionValueAt(note.pitchExpression, offset);
                                const float pressure = static_cast<float>(std::clamp(
                                    expressionValueAt(note.pressureExpression, offset), 0.0, 1.0));
                                const float timbre = static_cast<float>(std::clamp(
                                    expressionValueAt(note.timbreExpression, offset), 0.0, 1.0));
                                graph_.events.push_back({expressionFrame, ScheduledKind::noteExpression, trackIndex, token,
                                    pitch, 0.0F, trackId, clip.id, note.id, note.channel, order++,
                                    pitchCents, pressure, timbre});
                            }
                        }
                    }
                }
                if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
            }
        }
        if (!buildMidiControlsForClip(clip, pattern, trackIndex, frozen, startFrame, endFrame,
                                     clipStart, sourceOffset, clipLength, period, order, error))
            return false;
    }
    for (RuntimeTrack& track : graph_.tracks) {
        std::sort(track.clips.begin(), track.clips.end(), [&](std::size_t a, std::size_t b) {
            return graph_.clips[a].id < graph_.clips[b].id;
        });
    }
    std::stable_sort(graph_.events.begin(), graph_.events.end(), [](const ScheduledEvent& a, const ScheduledEvent& b) {
        if (a.frame != b.frame) return a.frame < b.frame;
        const auto priority = [](ScheduledKind kind) {
            switch (kind) {
            case ScheduledKind::noteOff: return 0;
            case ScheduledKind::controlChange:
            case ScheduledKind::pitchBend: return 1;
            case ScheduledKind::noteOn: return 2;
            case ScheduledKind::noteExpression: return 3;
            }
            return 4;
        };
        const std::uint8_t priorityA = priority(a.kind);
        const std::uint8_t priorityB = priority(b.kind);
        if (priorityA != priorityB) return priorityA < priorityB;
        const auto isMidiControl = [](ScheduledKind kind) {
            return kind == ScheduledKind::controlChange || kind == ScheduledKind::pitchBend;
        };
        if (isMidiControl(a.kind) && isMidiControl(b.kind))
            return a.stableOrder < b.stableOrder;
        if (a.kind != b.kind)
            return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
        return std::tie(a.trackId, a.clipId, a.noteId, a.stableOrder) <
               std::tie(b.trackId, b.clipId, b.noteId, b.stableOrder);
    });
    std::stable_sort(graph_.scheduledNotes.begin(), graph_.scheduledNotes.end(), [](const ScheduledNote& a, const ScheduledNote& b) {
        if (a.startFrame != b.startFrame) return a.startFrame < b.startFrame;
        return std::tie(a.trackId, a.clipId, a.noteId, a.repetition) <
               std::tie(b.trackId, b.clipId, b.noteId, b.repetition);
    });
    std::stable_sort(graph_.scheduledMidiControls.begin(), graph_.scheduledMidiControls.end(),
        [](const ScheduledMidiControl& a, const ScheduledMidiControl& b) {
            return a.frame < b.frame;
        });
    return true;
}

bool Engine::Impl::GraphBuilder::buildMidiControlsForClip(
    const Clip& clip, const Pattern& pattern, std::size_t trackIndex, bool frozen,
    std::uint64_t startFrame, std::uint64_t endFrame, long double clipStart,
    long double sourceOffset, long double clipLength, long double period,
    std::uint64_t& order, std::string& error) {
    struct ExpandedControl {
        const MidiControlPoint* point{};
        std::size_t sourceOrder{};
        std::uint64_t repetition{};
        long double sourceAt{};
        std::uint64_t frame{};
        long double quarter{};
    };
    std::vector<ExpandedControl> expandedControls;
    const auto frameAtLocalControl = [&](long double localAt) {
        const std::uint64_t frame = graph_.clock->frame_at_qn(clipStart + localAt);
        return std::clamp(frame, startFrame, endFrame - 1U);
    };
    const auto addControl = [&](const MidiControlPoint& point, std::size_t sourceOrder,
                                std::uint64_t repetition, long double sourceAt,
                                long double localAt) {
        if (graph_.scheduledMidiControls.size() >= kMaxExpandedMidiControls ||
            expandedControls.size() >= kMaxExpandedMidiControls - graph_.scheduledMidiControls.size()) {
            error = "MIDI control expansion exceeds the realtime-safe schedule limit";
            return false;
        }
        const std::uint64_t frame = frameAtLocalControl(localAt);
        const long double quarter = clip.timebase == ClipTimebase::absolute
            ? graph_.clock->at_frame(frame).qn
            : clipStart + localAt;
        expandedControls.push_back({&point, sourceOrder, repetition, sourceAt, frame, quarter});
        return true;
    };
    struct PriorPedalCommand {
        long double sourceAt{};
        std::uint64_t repetition{};
        std::size_t sourceOrder{};
        std::uint8_t controller{};
        bool active{};
    };
    // CC120/123 are not replayed as snapshots, but their pedal-clearing effect
    // suppresses an older CC64 chase at the cropped clip entry.
    std::array<PriorPedalCommand, 16> priorPedalCommands{};
    for (std::size_t controlIndex = 0; controlIndex < pattern.midiControls.size(); ++controlIndex) {
        const MidiControlPoint& point = pattern.midiControls[controlIndex];
        if (point.kind != MidiControlKind::controlChange ||
            (point.controller != 64U && point.controller != 120U &&
             point.controller != 123U)) continue;
        const long double pointAt = beatValueLong(point.at);
        if (!(sourceOffset > pointAt)) continue;
        long double sourceAt = pointAt;
        std::uint64_t repetition = 0;
        if (clip.loop) {
            const long double previous =
                std::ceil((sourceOffset - pointAt) / period) - 1.0L;
            if (previous > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
                error = "clip source offset produces too many MIDI control repetitions: " + clip.id;
                return false;
            }
            if (previous < 0.0L) continue;
            repetition = static_cast<std::uint64_t>(previous);
            sourceAt = static_cast<long double>(repetition) * period + pointAt;
        }
        if (!(sourceAt < sourceOffset)) continue;
        PriorPedalCommand& latest = priorPedalCommands[point.channel];
        if (!latest.active || sourceAt > latest.sourceAt ||
            (sourceAt == latest.sourceAt &&
             (repetition > latest.repetition ||
              (repetition == latest.repetition && controlIndex > latest.sourceOrder)))) {
            latest = {sourceAt, repetition, controlIndex, point.controller, true};
        }
    }
    for (std::size_t controlIndex = 0; controlIndex < pattern.midiControls.size(); ++controlIndex) {
        const MidiControlPoint& point = pattern.midiControls[controlIndex];
        const long double pointAt = beatValueLong(point.at);
        const bool oneShotCommand = point.kind == MidiControlKind::controlChange &&
            (point.controller == 120U || point.controller == 123U);
        const PriorPedalCommand& priorPedal =
            priorPedalCommands[point.channel];
        const bool pedalResetBeforeOffset = point.kind == MidiControlKind::controlChange &&
            point.controller == 64U && priorPedal.active &&
            (priorPedal.controller == 120U || priorPedal.controller == 123U);
        if (sourceOffset > pointAt && !oneShotCommand && !pedalResetBeforeOffset) {
            if (clip.loop) {
                const long double previous =
                    std::ceil((sourceOffset - pointAt) / period) - 1.0L;
                if (previous > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
                    error = "clip source offset produces too many MIDI control repetitions: " + clip.id;
                    return false;
                }
                if (previous >= 0.0L) {
                    const auto repetition = static_cast<std::uint64_t>(previous);
                    const long double sourceAt =
                        static_cast<long double>(repetition) * period + pointAt;
                    if (sourceAt < sourceOffset &&
                        !addControl(point, controlIndex, repetition, sourceAt, 0.0L)) return false;
                }
            } else if (!addControl(point, controlIndex, 0, pointAt, 0.0L)) {
                return false;
            }
        }

        long double firstIteration = 0.0L;
        if (clip.loop) {
            firstIteration = std::max(0.0L, std::ceil((sourceOffset - pointAt) / period));
        }
        if (firstIteration > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
            error = "clip source offset produces too many MIDI control repetitions: " + clip.id;
            return false;
        }
        for (std::uint64_t repetition = static_cast<std::uint64_t>(firstIteration);;) {
            const long double sourceAt =
                static_cast<long double>(repetition) * period + pointAt;
            const long double localAt = sourceAt - sourceOffset;
            if (localAt >= clipLength) break;
            if (localAt >= 0.0L &&
                !addControl(point, controlIndex, repetition, sourceAt, localAt)) return false;
            if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
            ++repetition;
        }
    }
    std::stable_sort(expandedControls.begin(), expandedControls.end(),
        [](const ExpandedControl& a, const ExpandedControl& b) {
            if (a.frame != b.frame) return a.frame < b.frame;
            if (a.sourceAt != b.sourceAt) return a.sourceAt < b.sourceAt;
            if (a.repetition != b.repetition) return a.repetition < b.repetition;
            return a.sourceOrder < b.sourceOrder;
        });
    const std::string& controlTrackId = graph_.tracks[trackIndex].model.id;
    for (const ExpandedControl& expanded : expandedControls) {
        const MidiControlPoint& point = *expanded.point;
        graph_.scheduledMidiControls.push_back({controlTrackId, expanded.frame, expanded.quarter,
            point.kind, point.channel, point.controller, point.value});
        if (frozen) continue;
        ScheduledEvent event;
        event.frame = expanded.frame;
        event.kind = point.kind == MidiControlKind::controlChange
            ? ScheduledKind::controlChange : ScheduledKind::pitchBend;
        event.track = trackIndex;
        event.trackId = controlTrackId;
        event.clipId = clip.id;
        event.noteId = point.id;
        event.channel = point.channel;
        event.stableOrder = order++;
        event.controller = point.controller;
        event.value = point.value;
        graph_.events.push_back(std::move(event));
    }
    return true;
}

bool Engine::Impl::GraphBuilder::prepareModularEventBuffers(std::string& error) {
    if (std::none_of(graph_.devices.begin(), graph_.devices.end(),
                     [](const RuntimeDevice& device) { return device.kind == RuntimeKind::modular; }))
        return true;

    std::vector<std::size_t> maximumBurst(graph_.tracks.size(), 0);
    std::vector<std::size_t> frameCounts(graph_.tracks.size(), 0);
    std::vector<std::size_t> touchedTracks;
    touchedTracks.reserve(graph_.tracks.size());
    std::vector<std::size_t> internalCapacity(graph_.tracks.size(), 0);
    for (const RuntimeDevice& device : graph_.devices) {
        if (device.kind != RuntimeKind::modular) continue;
        RuntimeTrack& track = graph_.tracks[device.track];
        track.hasModularInstrument = true;
        // A restart restores two pedal banks and replays one performance-pedal
        // snapshot per channel; each replayed voice may queue on plus off.
        internalCapacity[device.track] = std::max(
            internalCapacity[device.track],
            3U * static_cast<std::size_t>(device.modularVoiceLimit) +
                3U * modular::kMaxChannels);
    }
    for (std::size_t begin = 0; begin < graph_.events.size();) {
        std::size_t end = begin + 1;
        while (end < graph_.events.size() && graph_.events[end].frame == graph_.events[begin].frame) ++end;
        touchedTracks.clear();
        for (std::size_t index = begin; index < end; ++index) {
            const std::size_t track = graph_.events[index].track;
            if (!graph_.tracks[track].hasModularInstrument) continue;
            if (frameCounts[track] == 0) touchedTracks.push_back(track);
            ++frameCounts[track];
        }
        for (const std::size_t track : touchedTracks) {
            maximumBurst[track] = std::max(maximumBurst[track], frameCounts[track]);
            frameCounts[track] = 0;
        }
        begin = end;
    }
    for (std::size_t track = 0; track < graph_.tracks.size(); ++track) {
        if (!graph_.tracks[track].hasModularInstrument) continue;
        const std::size_t burst = maximumBurst[track];
        const std::size_t internal = internalCapacity[track];
        const std::size_t performance = graph_.config.performanceEventCapacity;
        if (burst > modular::kMaxEventsPerBlock ||
            internal > modular::kMaxEventsPerBlock - burst ||
            performance > modular::kMaxEventsPerBlock - burst - internal) {
            error = "scheduled, live, and transport modular MIDI events exceed the fixed block bound on track " +
                    graph_.tracks[track].model.id;
            return false;
        }
        graph_.tracks[track].modularScheduledBurst = static_cast<std::uint16_t>(burst);
        graph_.tracks[track].modularInternalCapacity = static_cast<std::uint16_t>(internal);
    }
    for (RuntimeDevice& device : graph_.devices) {
        if (device.kind != RuntimeKind::modular) continue;
        const std::size_t capacity = maximumBurst[device.track] +
            graph_.config.performanceEventCapacity + internalCapacity[device.track];
        device.modularEvents.reserve(capacity);
    }
    return true;
}

bool Engine::Impl::GraphBuilder::buildAutomationAndModulation(std::string& error) {
    auto findParameterIndex = [&](const ParameterAddress& address) -> std::uint32_t {
        const auto device = graph_.parameterLookup.find(address.deviceId);
        if (device == graph_.parameterLookup.end()) return kInvalid;
        const auto key = device->second.find(address.key);
        return key == device->second.end() ? kInvalid : key->second;
    };
    for (const Automation& automation : graph_.project.automation) {
        if (graph_.frozenDevices.contains(automation.target.deviceId)) continue;
        const std::uint32_t parameterIndex = findParameterIndex(automation.target);
        if (parameterIndex == kInvalid) {
            error = "automation targets unknown parameter " + automation.target.deviceId + "/" + automation.target.key;
            return false;
        }
        RuntimeParameter& target = graph_.parameters[parameterIndex];
        if (target.readOnly) {
            error = "automation targets read-only parameter " + automation.target.deviceId + "/" + automation.target.key;
            return false;
        }
        if (automation.points.empty()) continue;
        target.legacyParentIndex = kInvalid;
        if (automation.interpolation != "linear" && automation.interpolation != "cubic" &&
            automation.interpolation != "step" && automation.interpolation != "hold") {
            error = "unsupported automation interpolation: " + automation.interpolation;
            return false;
        }
        target.interpolation = automation.interpolation;
        target.automation.reserve(automation.points.size());
        for (const AutomationPoint& point : automation.points) {
            if (!isFinite(point.value) || point.value < target.minimum || point.value > target.maximum) {
                error = "automation value out of range for " + automation.target.deviceId + "/" + automation.target.key;
                return false;
            }
            target.automation.push_back({graph_.clock->frame_at(point.at), point.value});
        }
        std::stable_sort(target.automation.begin(), target.automation.end(),
            [](const AutomationValue& a, const AutomationValue& b) { return a.frame < b.frame; });
    }
    std::map<std::string, std::size_t, std::less<>> deviceById;
    for (std::size_t index = 0; index < graph_.devices.size(); ++index) deviceById.emplace(graph_.devices[index].id, index);
    for (const Modulation& modulation : graph_.project.modulations) {
        if (graph_.frozenDevices.contains(modulation.target.deviceId)) continue;
        const auto source = deviceById.find(modulation.sourceDeviceId);
        const std::uint32_t target = findParameterIndex(modulation.target);
        if (source == deviceById.end() || target == kInvalid) {
            error = "modulation references an unknown source device or target parameter";
            return false;
        }
        const RuntimeDevice& sourceDevice = graph_.devices[source->second];
        if (!graph_.options.includeReferenceTracks &&
            graph_.tracks[sourceDevice.track].model.kind == TrackKind::reference) {
            error = "excluded reference track cannot be a modulation source: " + sourceDevice.id;
            return false;
        }
        const CatalogModulationSource* sourcePort =
            catalog_modulation_source(sourceDevice.kindName, modulation.sourcePort);
        if (sourcePort == nullptr) {
            error = "modulation references an unknown/global-ineligible source port: " +
                    modulation.sourceDeviceId + "/" + modulation.sourcePort;
            return false;
        }
        const auto sourcePortPosition = std::find(sourceDevice.globalSourceIds.begin(),
                                                  sourceDevice.globalSourceIds.end(),
                                                  sourcePort->runtimeId);
        if (sourcePortPosition == sourceDevice.globalSourceIds.end()) {
            error = "modulation source port has no runtime binding: " +
                    modulation.sourceDeviceId + "/" + modulation.sourcePort;
            return false;
        }
        const std::size_t sourcePortIndex = static_cast<std::size_t>(
            sourcePortPosition - sourceDevice.globalSourceIds.begin());
        if (graph_.parameters[target].readOnly) {
            error = "modulation targets a read-only parameter";
            return false;
        }
        graph_.parameters[target].legacyParentIndex = kInvalid;
        ModulationMap mapping{};
        if (modulation.mapping == "linear" || modulation.mapping == "unipolar") mapping = ModulationMap::linear;
        else if (modulation.mapping == "octave" || modulation.mapping == "octaves" ||
                 modulation.mapping == "exponential") mapping = ModulationMap::octave;
        else if (modulation.mapping == "bipolar_linear") mapping = ModulationMap::bipolarLinear;
        else {
            error = "unsupported modulation mapping: " + modulation.mapping;
            return false;
        }
        const std::size_t targetTrack =
            graph_.devices[graph_.parameters[target].device].track;
        if (!graph_.tracks[sourceDevice.track].processingEnabled ||
            !graph_.tracks[targetTrack].processingEnabled) continue;
        const std::size_t modIndex = graph_.modulations.size();
        graph_.modulations.push_back({source->second, sourcePortIndex, target, modulation.amount,
                              modulation.bipolar, mapping, modulation.id});
        graph_.parameters[target].modulations.push_back(modIndex);
    }
    for (RuntimeParameter& parameter : graph_.parameters) {
        std::sort(parameter.modulations.begin(), parameter.modulations.end(), [&](std::size_t a, std::size_t b) {
            return graph_.modulations[a].id < graph_.modulations[b].id;
        });
    }
    return true;
}

bool Engine::Impl::GraphBuilder::sortGraph(std::string& error) {
    const std::size_t count = graph_.tracks.size();
    std::vector<std::vector<std::size_t>> edges(count);
    std::vector<std::size_t> indegree(count, 0);
    auto addEdge = [&](std::size_t source, std::size_t target) {
        auto& targets = edges[source];
        if (std::find(targets.begin(), targets.end(), target) == targets.end()) {
            targets.push_back(target);
            ++indegree[target];
        }
    };
    for (std::size_t source = 0; source < graph_.tracks.size(); ++source) {
        const RuntimeTrack& track = graph_.tracks[source];
        if (!track.processingEnabled) continue;
        if (track.outputTrack != kInvalid &&
            graph_.tracks[track.outputTrack].processingEnabled) addEdge(source, track.outputTrack);
        for (const Route& route : track.sends) addEdge(route.source, route.target);
        for (const std::size_t deviceIndex : track.devices) {
            const RuntimeDevice& device = graph_.devices[deviceIndex];
            for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
                const std::size_t target = device.laneTargetTracks[lane];
                if (target >= count || target == source) {
                    error = "sampler output lane routes to an invalid/self bus: " + device.id;
                    return false;
                }
                if (graph_.tracks[target].processingEnabled) addEdge(source, target);
            }
            if (!device.sidechainTrackId.empty()) {
                const auto sourceTrack = std::find_if(graph_.tracks.begin(), graph_.tracks.end(), [&](const RuntimeTrack& candidate) {
                    return candidate.model.id == device.sidechainTrackId;
                });
                if (sourceTrack != graph_.tracks.end() && sourceTrack->processingEnabled)
                    addEdge(static_cast<std::size_t>(sourceTrack - graph_.tracks.begin()), source);
            }
        }
    }
    for (const ModulationRuntime& modulation : graph_.modulations) {
        const std::size_t sourceTrack = graph_.devices[modulation.sourceDevice].track;
        const std::size_t targetTrack = graph_.devices[graph_.parameters[modulation.targetParameter].device].track;
        if (!graph_.tracks[sourceTrack].processingEnabled ||
            !graph_.tracks[targetTrack].processingEnabled) continue;
        if (sourceTrack == targetTrack) {
            const RuntimeDevice& source = graph_.devices[modulation.sourceDevice];
            const RuntimeDevice& target = graph_.devices[graph_.parameters[modulation.targetParameter].device];
            if (source.chainPosition >= target.chainPosition) {
                error = "modulation source must precede target device on its track";
                return false;
            }
        } else {
            addEdge(sourceTrack, targetTrack);
        }
    }
    struct Ready {
        std::int32_t order{};
        std::string id;
        std::size_t index{};
        bool operator>(const Ready& other) const noexcept {
            return std::tie(order, id, index) > std::tie(other.order, other.id, other.index);
        }
    };
    std::priority_queue<Ready, std::vector<Ready>, std::greater<>> ready;
    for (std::size_t index = 0; index < count; ++index) {
        if (indegree[index] == 0) ready.push({graph_.tracks[index].model.order, graph_.tracks[index].model.id, index});
    }
    graph_.topoOrder.clear();
    graph_.topoOrder.reserve(count);
    while (!ready.empty()) {
        const std::size_t source = ready.top().index;
        ready.pop();
        graph_.topoOrder.push_back(source);
        for (const std::size_t destination : edges[source]) {
            if (--indegree[destination] == 0) {
                ready.push({graph_.tracks[destination].model.order, graph_.tracks[destination].model.id, destination});
            }
        }
    }
    if (graph_.topoOrder.size() != count) {
        error = "audio, send, or sidechain routing contains a feedback cycle";
        return false;
    }
    return true;
}
void Engine::Impl::GraphBuilder::buildTransferEligibility() {
    graph_.trackTransferFlags.assign(graph_.tracks.size(), 0);
    std::vector<std::uint8_t> hasScheduledInput(graph_.tracks.size(), 0);
    std::vector<std::uint8_t> hasParameterLane(graph_.tracks.size(), 0);
    for (const ScheduledEvent& event : graph_.events)
        if (event.track < hasScheduledInput.size()) hasScheduledInput[event.track] = 1;
    for (const RuntimeClip& clip : graph_.clips)
        if (clip.track < hasScheduledInput.size()) hasScheduledInput[clip.track] = 1;
    for (const RuntimeParameter& parameter : graph_.parameters) {
        if ((!parameter.automation.empty() || !parameter.modulations.empty()) &&
            parameter.device < graph_.devices.size() && graph_.devices[parameter.device].track < hasParameterLane.size())
            hasParameterLane[graph_.devices[parameter.device].track] = 1;
    }
    for (const ModulationRuntime& modulation : graph_.modulations) {
        if (modulation.sourceDevice < graph_.devices.size())
            hasParameterLane[graph_.devices[modulation.sourceDevice].track] = 1;
        if (modulation.targetParameter < graph_.parameters.size()) {
            const std::size_t device = graph_.parameters[modulation.targetParameter].device;
            if (device < graph_.devices.size()) hasParameterLane[graph_.devices[device].track] = 1;
        }
    }

    for (std::size_t trackIndex = 0; trackIndex < graph_.tracks.size(); ++trackIndex) {
        const RuntimeTrack& track = graph_.tracks[trackIndex];
        bool hasSynth = false;
        bool hasSmallState = false;
        bool hasUnsupportedState = false;
        bool sawStateEffect = false;
        bool orderedChain = true;
        for (const std::size_t deviceIndex : track.devices) {
            if (deviceIndex >= graph_.devices.size()) {
                orderedChain = false;
                continue;
            }
            const RuntimeDevice& device = graph_.devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                hasSynth = true;
                if (sawStateEffect) orderedChain = false;
            } else if (device.kind == RuntimeKind::modular) {
                // Modular voices are checked directly during transfer preflight.
            } else if (device.kind == RuntimeKind::envelope || device.kind == RuntimeKind::filter) {
                hasSmallState = true;
                sawStateEffect = true;
            } else {
                hasUnsupportedState = true;
                sawStateEffect = true;
            }
            if (device.hasSidechain || device.sidechainTrack != kInvalid)
                hasUnsupportedState = true;
        }

        bool hasExternalRoute = false;
        bool hasSidechainDependency = false;
        for (std::size_t otherTrack = 0; otherTrack < graph_.tracks.size(); ++otherTrack) {
            for (const Route& route : graph_.tracks[otherTrack].sends) {
                if (route.target == trackIndex) hasExternalRoute = true;
                if (route.sidechain && (route.source == trackIndex || route.target == trackIndex))
                    hasSidechainDependency = true;
            }
            if (otherTrack != trackIndex && graph_.tracks[otherTrack].outputTrack == trackIndex)
                hasExternalRoute = true;
        }
        for (const RuntimeDevice& device : graph_.devices) {
            if (device.sidechainTrack == trackIndex) hasSidechainDependency = true;
            for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane)
                if (device.laneTargetTracks[lane] == trackIndex) hasExternalRoute = true;
        }

        const bool directMaster = track.outputTrack == graph_.masterTrack && track.sends.empty() &&
                                  graph_.masterTrack < graph_.tracks.size() &&
                                  graph_.tracks[graph_.masterTrack].devices.empty();
        if (!directMaster || hasExternalRoute || hasSidechainDependency ||
            hasParameterLane[trackIndex] != 0)
            hasUnsupportedState = hasUnsupportedState || hasSmallState;

        std::uint8_t flags = 0;
        if (hasSmallState) flags |= kTransferTrackHasSmallState;
        if (hasUnsupportedState || !directMaster || hasSidechainDependency)
            flags |= kTransferTrackHasUnsupportedState;

        const bool eligible = track.model.kind == TrackKind::instrument && hasSynth &&
            hasSmallState && !hasUnsupportedState && orderedChain && directMaster &&
            !hasExternalRoute && !hasSidechainDependency &&
            hasScheduledInput[trackIndex] == 0 && hasParameterLane[trackIndex] == 0;
        if (eligible) flags |= kTransferTrackSmallStateEligible;
        graph_.trackTransferFlags[trackIndex] = flags;
    }
}


bool Engine::Impl::GraphBuilder::buildTaps(std::string& error) {
    (void)error;
    auto addTap = [&](const std::string& id) -> std::size_t {
        const auto existing = graph_.tapLookup.find(id);
        if (existing != graph_.tapLookup.end()) return existing->second;
        const auto index = static_cast<std::uint32_t>(graph_.taps.size());
        graph_.tapLookup.emplace(id, index);
        TapStorage storage;
        storage.id = id;
        graph_.taps.push_back(std::move(storage));
        return index;
    };
    for (std::size_t trackIndex = 0; trackIndex < graph_.tracks.size(); ++trackIndex) {
        RuntimeTrack& track = graph_.tracks[trackIndex];
        track.tapIndex = addTap(track.model.id);
        if (!track.stats.frozen) track.dryTapIndex = addTap(track.model.id + "/dry");
        track.preTapIndex = addTap(track.model.id + "/pre");
        graph_.tapLookup.emplace(track.model.id + "/post", static_cast<std::uint32_t>(track.tapIndex));
        for (const std::size_t deviceIndex : track.devices) {
            graph_.devices[deviceIndex].tapIndex = addTap(graph_.devices[deviceIndex].id);
            graph_.devices[deviceIndex].dryTapIndex = addTap(graph_.devices[deviceIndex].id + "/dry");
        }
    }
    // Bind the public alias only after allocating every real routing port.
    // An ordinary node called "master" must retain an independent history.
    graph_.masterTapIndex = graph_.tracks[graph_.masterTrack].tapIndex;
    graph_.tapLookup.insert_or_assign("master", static_cast<std::uint32_t>(graph_.masterTapIndex));
    return true;
}



bool Engine::Impl::GraphBuilder::buildProbes(std::string& error) {
    if (graph_.probeSourceIds.empty()) return true;
    graph_.probes.reserve(graph_.probeSourceIds.size());
    graph_.activeProbeIndices.reserve(graph_.probeSourceIds.size());
    graph_.probesByDevice.resize(graph_.devices.size());
    for (const std::string& sourceId : graph_.probeSourceIds) {
        if (graph_.probeLookup.contains(sourceId)) {
            error = "duplicate probe source ID: " + sourceId;
            return false;
        }
        ProbeSourceResolution source;
        if (!graph_.resolveProbeSource(sourceId, source)) {
            error = "unsupported probe source: " + sourceId;
            return false;
        }
        auto probe = std::make_unique<RuntimeProbe>();
        probe->id = sourceId;
        probe->valueKind = source.valueKind;
        probe->sourceKind = source.sourceKind;
        probe->deviceIndex = source.deviceIndex;
        probe->tapIndex = source.tapIndex;
        probe->voiceIndex = source.voiceIndex;
        probe->voiceSubIndex = source.voiceSubIndex;
        probe->voiceField = source.voiceField;
        probe->samples.resize(graph_.config.maxFrames);
        const auto probeIndex = static_cast<std::uint32_t>(graph_.probes.size());
        graph_.probeLookup.emplace(probe->id, probeIndex);
        if (source.sourceKind != ProbeSourceKind::tap) {
            graph_.probesByDevice[source.deviceIndex].push_back(probeIndex);
            if (source.sourceKind == ProbeSourceKind::voice) {
                RuntimeDevice& runtime = graph_.devices[source.deviceIndex];
                const auto* synth = std::get_if<Synthesizer>(&runtime.state);
                if (synth == nullptr) {
                    error = "voice probe source is not a synth: " + sourceId;
                    return false;
                }
                const std::size_t voiceCount = synth->maxVoices();
                runtime.probeVoiceCache.resize(voiceCount);
                runtime.probeVoiceCacheOffset.assign(voiceCount, kInvalid);
            }
        }
        graph_.probes.push_back(std::move(probe));
    }
    return true;
}

bool Engine::Impl::GraphBuilder::compileEffectiveRoutes(std::string& error) {
    const bool hadPdc = std::any_of(
        graph_.devices.begin(), graph_.devices.end(),
        [](const RuntimeDevice& device) { return device.limiterLookaheadFrames != 0; });
    const auto detectorConsumer = [](RuntimeKind kind) {
        return kind == RuntimeKind::envelope || kind == RuntimeKind::filter ||
               kind == RuntimeKind::gain || kind == RuntimeKind::compressor;
    };
    const auto isDetectorConsumer = [&](const RuntimeDevice& device) {
        return detail::supports_direct_device_sidechain(device.kindName) &&
               detectorConsumer(device.kind);
    };
    std::vector<std::uint8_t> hasDetectorSend(graph_.tracks.size());
    for (const RuntimeTrack& source : graph_.tracks)
        for (const Route& route : source.sends)
            if (route.sidechain && route.target < hasDetectorSend.size())
                hasDetectorSend[route.target] = 1U;
    for (RuntimeTrack& track : graph_.tracks) {
        track.audioOutputEnabled = track.processingEnabled &&
            track.outputTrack != kInvalid &&
            graph_.tracks[track.outputTrack].processingEnabled &&
            track.soloPath && track.soloOutputPath && !track.model.muted &&
            !track.mutedByOption;
        for (Route& route : track.sends) {
            const bool targetEnabled = route.target < graph_.tracks.size() &&
                graph_.tracks[route.target].processingEnabled;
            route.audioEnabled = !route.sidechain && track.processingEnabled &&
                targetEnabled && track.soloPath && route.soloAudioPath &&
                !track.mutedByOption && (!track.model.muted || route.preFader);
            route.detectorEnabled = route.sidechain && track.processingEnabled &&
                targetEnabled && (route.preFader ||
                    (!track.model.muted && !track.mutedByOption)) &&
                std::any_of(
                    graph_.tracks[route.target].devices.begin(),
                    graph_.tracks[route.target].devices.end(),
                    [&](std::size_t device) {
                        return isDetectorConsumer(graph_.devices[device]);
                    });
        }
    }
    for (RuntimeDevice& device : graph_.devices) {
        const RuntimeTrack& track = graph_.tracks[device.track];
        device.consumesDetector = (device.hasSidechain ||
            hasDetectorSend[device.track] != 0U) &&
            isDetectorConsumer(device) &&
            track.processingEnabled;
        device.sidechainEnabled = device.hasSidechain && device.consumesDetector &&
            device.sidechainTrack != kInvalid &&
            graph_.tracks[device.sidechainTrack].processingEnabled &&
            (device.sidechainPreFader ||
             (!graph_.tracks[device.sidechainTrack].model.muted &&
              !graph_.tracks[device.sidechainTrack].mutedByOption));
        device.laneOutputEnabled.assign(device.laneTargetTracks.size(), 0U);
        for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
            const std::size_t target = device.laneTargetTracks[lane];
            if (target < graph_.tracks.size() && graph_.tracks[target].processingEnabled &&
                track.processingEnabled && track.soloPath &&
                lane < device.soloLaneOutputPath.size() &&
                device.soloLaneOutputPath[lane] != 0U &&
                !track.model.muted && !track.mutedByOption)
                device.laneOutputEnabled[lane] = 1U;
        }
    }

    graph_.pdcObservationPorts.clear();
    auto addObservationPort = [&](std::size_t port) {
        if (port < graph_.taps.size() &&
            std::find(graph_.pdcObservationPorts.begin(),
                      graph_.pdcObservationPorts.end(), port) ==
                graph_.pdcObservationPorts.end())
            graph_.pdcObservationPorts.push_back(port);
    };
    auto requireTrack = [&](std::size_t index) {
        if (index >= graph_.tracks.size()) return false;
        RuntimeTrack& track = graph_.tracks[index];
        if (!track.processingEnabled) return false;
        const bool changed = !track.pdcRequired;
        track.pdcRequired = true;
        return changed;
    };
    auto requireInput = [&](std::size_t index) {
        RuntimeTrack& track = graph_.tracks[index];
        bool changed = requireTrack(index);
        if (!track.pdcNeedsInput) changed = true;
        track.pdcNeedsInput = true;
        return changed;
    };
    auto requireThrough = [&](std::size_t index, std::size_t count) {
        if (index >= graph_.tracks.size()) return false;
        RuntimeTrack& track = graph_.tracks[index];
        if (!track.processingEnabled) return false;
        bool changed = requireInput(index);
        count = std::min(count, track.devices.size());
        if (count > track.pdcProcessCount) {
            track.pdcProcessCount = count;
            changed = true;
        }
        return changed;
    };
    auto requireComplete = [&](std::size_t index, bool preFader) {
        if (index >= graph_.tracks.size()) return false;
        RuntimeTrack& track = graph_.tracks[index];
        if (!track.processingEnabled) return false;
        if (!preFader && (track.model.muted || track.mutedByOption)) return false;
        bool changed = requireThrough(index, track.devices.size());
        if (!track.pdcComplete) {
            track.pdcComplete = true;
            changed = true;
        }
        return changed;
    };
    auto requireDeviceOutput = [&](std::size_t deviceIndex) {
        if (deviceIndex >= graph_.devices.size()) return false;
        const RuntimeDevice& device = graph_.devices[deviceIndex];
        return requireThrough(device.track, device.chainPosition + 1U);
    };
    auto requireDeviceInput = [&](std::size_t deviceIndex) {
        if (deviceIndex >= graph_.devices.size()) return false;
        RuntimeDevice& device = graph_.devices[deviceIndex];
        bool changed = requireThrough(device.track, device.chainPosition);
        if (!device.pdcDryTapRequired) {
            device.pdcDryTapRequired = true;
            changed = true;
        }
        return changed;
    };
    auto requireTap = [&](std::size_t port) {
        addObservationPort(port);
        for (std::size_t trackIndex = 0; trackIndex < graph_.tracks.size(); ++trackIndex) {
            RuntimeTrack& track = graph_.tracks[trackIndex];
            if (port == track.tapIndex) return requireComplete(trackIndex, false);
            if (port == track.preTapIndex) return requireComplete(trackIndex, true);
            if (port == track.dryTapIndex) {
                std::size_t firstEffect = track.devices.size();
                for (std::size_t position = 0; position < track.devices.size(); ++position) {
                    const RuntimeKind kind = graph_.devices[track.devices[position]].kind;
                    const bool instrument = kind == RuntimeKind::synth ||
                        kind == RuntimeKind::modular || kind == RuntimeKind::drums ||
                        kind == RuntimeKind::sampler;
                    if (!instrument) {
                        firstEffect = position;
                        break;
                    }
                }
                bool changed = requireThrough(trackIndex, firstEffect);
                if (firstEffect == track.devices.size()) {
                    track.pdcComplete = true;
                }
                if (!track.pdcDryTapRequired) {
                    track.pdcDryTapRequired = true;
                    changed = true;
                }
                return changed;
            }
        }
        for (std::size_t deviceIndex = 0; deviceIndex < graph_.devices.size(); ++deviceIndex) {
            RuntimeDevice& device = graph_.devices[deviceIndex];
            if (port == device.tapIndex) return requireDeviceOutput(deviceIndex);
            if (port == device.dryTapIndex) return requireDeviceInput(deviceIndex);
        }
        return false;
    };

    const RuntimeTrack& master = graph_.tracks[graph_.masterTrack];
    requireTap(master.tapIndex); // Master render output is always an observation root.
    for (const std::string& id : graph_.requestedTapIds) {
        const auto found = graph_.tapLookup.find(id);
        if (found == graph_.tapLookup.end()) {
            error = "unsupported requested tap: " + id;
            return false;
        }
        (void)requireTap(found->second);
    }
    for (const auto& probePtr : graph_.probes) {
        const RuntimeProbe& probe = *probePtr;
        if (probe.sourceKind == ProbeSourceKind::tap) {
            (void)requireTap(probe.tapIndex);
        } else {
            if (probe.deviceIndex >= graph_.devices.size()) {
                error = "probe source references an unknown device: " + probe.id;
                return false;
            }
            (void)requireDeviceOutput(probe.deviceIndex);
            addObservationPort(graph_.devices[probe.deviceIndex].tapIndex);
        }
    }

    enum class DependencyKind : std::uint8_t {
        audio, detectorSend, samplerLane, deviceSidechain, modulation
    };
    struct Dependency {
        std::size_t sourceTrack{};
        std::size_t sourceDevice{kInvalid};
        std::size_t targetDevice{kInvalid};
        DependencyKind kind{};
        bool preFader{};
    };
    std::vector<std::vector<Dependency>> incoming(graph_.tracks.size());
    for (std::size_t sourceIndex = 0; sourceIndex < graph_.tracks.size(); ++sourceIndex) {
        const RuntimeTrack& source = graph_.tracks[sourceIndex];
        if (source.audioOutputEnabled)
            incoming[source.outputTrack].push_back(
                {sourceIndex, kInvalid, kInvalid, DependencyKind::audio, false});
        for (const Route& route : source.sends) {
            if (route.audioEnabled || route.detectorEnabled)
                incoming[route.target].push_back({
                    sourceIndex, kInvalid, kInvalid,
                    route.detectorEnabled ? DependencyKind::detectorSend
                                          : DependencyKind::audio,
                    route.preFader});
        }
        for (const std::size_t deviceIndex : source.devices) {
            const RuntimeDevice& device = graph_.devices[deviceIndex];
            for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
                if (lane < device.laneOutputEnabled.size() &&
                    device.laneOutputEnabled[lane])
                    incoming[device.laneTargetTracks[lane]].push_back({
                        sourceIndex, deviceIndex, kInvalid,
                        DependencyKind::samplerLane, false});
            }
        }
    }
    for (std::size_t targetDevice = 0; targetDevice < graph_.devices.size(); ++targetDevice) {
        const RuntimeDevice& device = graph_.devices[targetDevice];
        if (device.sidechainEnabled)
            incoming[device.track].push_back({
                device.sidechainTrack, kInvalid, targetDevice,
                DependencyKind::deviceSidechain, device.sidechainPreFader});
    }
    for (const ModulationRuntime& modulation : graph_.modulations) {
        const std::size_t sourceDevice = modulation.sourceDevice;
        const std::size_t targetDevice = graph_.parameters[modulation.targetParameter].device;
        const std::size_t sourceTrack = graph_.devices[sourceDevice].track;
        const std::size_t targetTrack = graph_.devices[targetDevice].track;
        if (sourceTrack != targetTrack)
            incoming[targetTrack].push_back({
                sourceTrack, sourceDevice, targetDevice,
                DependencyKind::modulation, false});
    }

    // Audio dependencies are topologically ordered at compile time. Walking
    // that order backwards visits each effective incoming edge once.
    for (auto position = graph_.topoOrder.rbegin();
         position != graph_.topoOrder.rend(); ++position) {
        const std::size_t target = *position;
        RuntimeTrack& targetTrack = graph_.tracks[target];
        if (!targetTrack.processingEnabled || !targetTrack.pdcNeedsInput ||
            targetTrack.stats.frozen) continue;
        targetTrack.pdcDetectorNeeded = std::any_of(
            targetTrack.devices.begin(), targetTrack.devices.end(),
            [&](std::size_t deviceIndex) {
                const RuntimeDevice& device = graph_.devices[deviceIndex];
                return device.consumesDetector &&
                    device.chainPosition < targetTrack.pdcProcessCount;
            });
        for (const Dependency& dependency : incoming[target]) {
            switch (dependency.kind) {
            case DependencyKind::audio:
            case DependencyKind::detectorSend:
                if (dependency.kind == DependencyKind::audio ||
                    targetTrack.pdcDetectorNeeded)
                    (void)requireComplete(dependency.sourceTrack, dependency.preFader);
                break;
            case DependencyKind::samplerLane:
                (void)requireThrough(dependency.sourceTrack,
                    graph_.devices[dependency.sourceDevice].chainPosition + 1U);
                break;
            case DependencyKind::deviceSidechain: {
                const RuntimeDevice& consumer = graph_.devices[dependency.targetDevice];
                if (consumer.chainPosition < targetTrack.pdcProcessCount)
                    (void)requireComplete(dependency.sourceTrack, dependency.preFader);
                break;
            }
            case DependencyKind::modulation: {
                const RuntimeDevice& targetDevice = graph_.devices[dependency.targetDevice];
                if (targetDevice.chainPosition < targetTrack.pdcProcessCount)
                    (void)requireThrough(dependency.sourceTrack,
                        graph_.devices[dependency.sourceDevice].chainPosition + 1U);
                break;
            }
            }
        }
    }

    // Retain zero-latency incidental paths and complete any already-retained
    // prefixes whose full dependency closure is safe. Prefix safety matters for
    // sampler lanes and modulators that bypass later source-track devices.
    std::vector<std::vector<std::uint8_t>> safePrefix(graph_.tracks.size());
    for (const std::size_t trackIndex : graph_.topoOrder) {
        const RuntimeTrack& track = graph_.tracks[trackIndex];
        bool safeInput = track.processingEnabled;
        if (!track.stats.frozen) {
            for (const Dependency& dependency : incoming[trackIndex]) {
                std::size_t sourcePrefix = graph_.tracks[dependency.sourceTrack].devices.size();
                if (dependency.kind == DependencyKind::samplerLane ||
                    dependency.kind == DependencyKind::modulation)
                    sourcePrefix = graph_.devices[dependency.sourceDevice].chainPosition + 1U;
                if (dependency.sourceTrack >= safePrefix.size() ||
                    sourcePrefix >= safePrefix[dependency.sourceTrack].size() ||
                    safePrefix[dependency.sourceTrack][sourcePrefix] == 0U) {
                    safeInput = false;
                    break;
                }
            }
        }
        auto& prefix = safePrefix[trackIndex];
        prefix.resize(track.devices.size() + 1U);
        prefix[0] = safeInput ? 1U : 0U;
        for (std::size_t count = 1; count < prefix.size(); ++count) {
            const RuntimeDevice& device = graph_.devices[track.devices[count - 1U]];
            prefix[count] = safeInput && prefix[count - 1U] != 0U &&
                device.limiterLookaheadFrames == 0 ? 1U : 0U;
        }
        if (track.processingEnabled && prefix.back() != 0U) {
            RuntimeTrack& incidental = graph_.tracks[trackIndex];
            incidental.pdcRequired = true;
            incidental.pdcNeedsInput = true;
            incidental.pdcComplete = true;
            incidental.pdcProcessCount = incidental.devices.size();
            incidental.pdcDetectorNeeded = std::any_of(
                incidental.devices.begin(), incidental.devices.end(),
                [&](std::size_t deviceIndex) {
                    return graph_.devices[deviceIndex].consumesDetector;
                });
        }
    }

    if (hadPdc) {
        for (RuntimeTrack& track : graph_.tracks) {
            if (!track.processingEnabled) {
                graph_.taps[track.tapIndex].available = true;
                graph_.taps[track.preTapIndex].available = true;
                if (track.dryTapIndex != kInvalid)
                    graph_.taps[track.dryTapIndex].available = true;
            } else {
                graph_.taps[track.tapIndex].available =
                    track.pdcComplete || track.model.muted || track.mutedByOption;
                graph_.taps[track.preTapIndex].available = track.pdcComplete;
                if (track.dryTapIndex != kInvalid)
                    graph_.taps[track.dryTapIndex].available =
                        track.pdcComplete || track.pdcDryTapRequired;
            }
            for (const std::size_t deviceIndex : track.devices) {
                const RuntimeDevice& device = graph_.devices[deviceIndex];
                const bool activeOutput = track.processingEnabled &&
                    device.chainPosition < track.pdcProcessCount;
                graph_.taps[device.tapIndex].available =
                    !track.processingEnabled || activeOutput;
                graph_.taps[device.dryTapIndex].available =
                    !track.processingEnabled || activeOutput ||
                    device.pdcDryTapRequired;
            }
        }
        const bool hasRoutedLookahead = [&] {
            for (const RuntimeTrack& track : graph_.tracks) {
                if (!track.pdcRequired) continue;
                for (const std::size_t deviceIndex : track.devices) {
                    const RuntimeDevice& device = graph_.devices[deviceIndex];
                    if (device.chainPosition >= track.pdcProcessCount) continue;
                    if (device.limiterLookaheadFrames != 0) return true;
                }
            }
            return false;
        }();
        if (hasRoutedLookahead) {
            for (RuntimeTrack& track : graph_.tracks) {
                if (!track.pdcRequired) continue;
                for (const std::size_t deviceIndex : track.devices) {
                    RuntimeDevice& device = graph_.devices[deviceIndex];
                    const std::uint32_t delay = device.limiterLookaheadFrames;
                    if (delay == 0 || device.chainPosition >= track.pdcProcessCount) continue;
                    auto* limiter = std::get_if<Limiter>(&device.state);
                    if (limiter == nullptr) continue;
                    if (!graph_.pdc) graph_.pdc = std::make_unique<PdcPlan>();
                    // BufferedFrame plus a power-of-two peak tree (<4 floats per slot).
                    graph_.pdc->budget.charge(delay + 1U, 32);
                    if (!limiter->prepare(graph_.config.sampleRate, delay)) {
                        error = "cannot prepare active limiter lookahead on " + device.id;
                        return false;
                    }
                }
            }
        } else if (hadPdc) {
            graph_.pdcPrunedRoutes = true;
        }
    }

    // Materialize the active input taps once. These bits are consumed by both
    // processSample and buildPdc rather than recomputing mute/solo predicates.
    for (RuntimeTrack& track : graph_.tracks) {
        track.pdcRequired = track.pdcRequired && track.processingEnabled;
    }
    return true;
}


bool Engine::Impl::build(std::string& error) {
    return GraphBuilder(*this).build(error);
}

} // namespace divisi
