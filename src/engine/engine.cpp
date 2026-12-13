#include <divisi/engine.hpp>

#include <divisi/effects.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numbers>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <type_traits>
#include <vector>

namespace divisi {
namespace {

constexpr std::uint32_t kInvalid = std::numeric_limits<std::uint32_t>::max();
constexpr double kMinSampleRate = 8000.0;
constexpr double kMaxSampleRate = 384000.0;

[[nodiscard]] std::uint64_t hashString(std::string_view value, std::uint64_t seed = 14695981039346656037ULL) noexcept {
    for (const unsigned char byte : value) {
        seed ^= byte;
        seed *= 1099511628211ULL;
    }
    return seed;
}

[[nodiscard]] std::uint64_t mix64(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}


[[nodiscard]] long double beatValueLong(const MusicalTime& time) noexcept {
    if (time.denominator == 0) {
        return 0.0L;
    }
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

struct TempoSegment {
    long double beat{};
    long double second{};
    double bpm{120.0};
};

class TempoConverter {
public:
    TempoConverter(const Project& project, double sampleRate) : sampleRate_(sampleRate) {
        auto points = project.tempoMap;
        if (points.empty()) {
            points.push_back({MusicalTime{0, 1}, 120.0, {}});
        }
        std::stable_sort(points.begin(), points.end(), [](const TempoPoint& a, const TempoPoint& b) {
            return a.at < b.at;
        });
        long double seconds = 0.0L;
        long double previousBeat = beatValueLong(points.front().at);
        double previousBpm = points.front().bpm;
        segments_.push_back({previousBeat, seconds, previousBpm});
        for (std::size_t index = 1; index < points.size(); ++index) {
            const long double beat = beatValueLong(points[index].at);
            if (beat <= previousBeat || !std::isfinite(points[index].bpm) || points[index].bpm <= 0.0) {
                throw std::invalid_argument("tempo map contains duplicate/reversed positions or invalid BPM");
            }
            seconds += (beat - previousBeat) * (60.0L / static_cast<long double>(previousBpm));
            previousBeat = beat;
            previousBpm = points[index].bpm;
            segments_.push_back({beat, seconds, previousBpm});
        }
        if (segments_.front().beat > 0.0L) {
            segments_.insert(segments_.begin(), {0.0L, 0.0L, segments_.front().bpm});
        } else if (segments_.front().beat < 0.0L) {
            const long double offset = -segments_.front().beat * (60.0L / segments_.front().bpm);
            for (auto& segment : segments_) {
                segment.second += offset;
            }
        }
    }

    [[nodiscard]] std::uint64_t frameAt(const MusicalTime& time) const {
        return frameAtBeat(beatValueLong(time));
    }

    [[nodiscard]] std::uint64_t frameAtBeat(long double beat) const {
        if (beat < 0.0L) {
            throw std::invalid_argument("negative musical time cannot be scheduled");
        }
        const auto it = std::upper_bound(segments_.begin(), segments_.end(), beat,
            [](long double value, const TempoSegment& segment) { return value < segment.beat; });
        const TempoSegment& segment = it == segments_.begin() ? segments_.front() : *(it - 1);
        const long double seconds = segment.second +
            (beat - segment.beat) * (60.0L / static_cast<long double>(segment.bpm));
        const long double exactFrame = seconds * static_cast<long double>(sampleRate_);
        if (exactFrame < 0.0L || exactFrame > static_cast<long double>(std::numeric_limits<std::uint64_t>::max() - 1)) {
            throw std::overflow_error("musical time is outside renderable frame range");
        }
        return static_cast<std::uint64_t>(std::floor(exactFrame + 0.5L));
    }

    [[nodiscard]] double bpmAt(const MusicalTime& time) const noexcept {
        const long double beat = beatValueLong(time);
        const auto it = std::upper_bound(segments_.begin(), segments_.end(), beat,
            [](long double value, const TempoSegment& segment) { return value < segment.beat; });
        const TempoSegment& segment = it == segments_.begin() ? segments_.front() : *(it - 1);
        return segment.bpm;
    }

private:
    double sampleRate_{};
    std::vector<TempoSegment> segments_;
};

using FxState = std::variant<std::monostate, Synthesizer, EnvelopeFollower, Filter, Gain,
                             Saturation, Reverb, Equalizer, Compressor, Delay, Limiter, StereoWidth>;
template <class Node>
void resetNodeIfPresent(FxState& state) noexcept {
    if (auto* node = std::get_if<Node>(&state)) node->reset();
}

template <class Node>
void copyNodeStateIfPresent(FxState& destination, const FxState& source) noexcept {
    auto* target = std::get_if<Node>(&destination);
    const auto* from = std::get_if<Node>(&source);
    if (target != nullptr && from != nullptr) target->copy_state_from(*from);
}

enum class RuntimeKind : std::uint8_t {
    synth, envelope, filter, gain, saturation, reverb,
    equalizer, compressor, delay, limiter, stereoWidth
};

enum class ParamKind : std::uint8_t { synth, effect };

enum class ModulationMap : std::uint8_t { linear, octave, bipolarLinear };

struct RuntimeDevice {
    std::string id;
    std::string kindName;
    RuntimeKind kind{};
    std::size_t track{};
    FxState state;
    std::vector<std::uint32_t> parameters;
    std::size_t tapIndex{};
    std::size_t chainPosition{};
    std::string sidechainTrackId;
    std::size_t sidechainTrack{kInvalid};
    bool hasSidechain{};
    bool sidechainPreFader{true};
    float latestOutput{};
};

struct AutomationValue {
    std::uint64_t frame{};
    double value{};
};

struct RuntimeParameter {
    std::size_t device{};
    std::string key;
    ParamKind kind{};
    std::uint32_t synthParameter{};
    ParameterId effectParameter{};
    double defaultValue{};
    double initialValue{};
    double minimum{};
    double maximum{1.0};
    bool readOnly{};
    bool liveOverride{};
    double liveValue{};
    std::uint64_t lastReleaseOrder{};
    double baseNow{};
    double targetNow{};
    double lastApplied{std::numeric_limits<double>::quiet_NaN()};
    std::string interpolation{"linear"};
    std::vector<AutomationValue> automation;
    std::vector<std::size_t> modulations;
};

struct ModulationRuntime {
    std::size_t sourceDevice{};
    std::size_t targetParameter{};
    double amount{};
    bool bipolar{};
    ModulationMap mapping{ModulationMap::linear};
    std::string id;
};

struct Route {
    std::size_t source{};
    std::size_t target{};
    double gain{1.0};
    bool preFader{};
    bool sidechain{};
    std::string id;
};

struct RuntimeTrack {
    Track model;
    std::vector<std::size_t> devices;
    std::vector<std::size_t> clips;
    std::vector<Route> sends;
    std::size_t outputTrack{kInvalid};
    bool master{};
    bool soloPath{true};
    bool mutedByOption{};
    std::size_t tapIndex{};
};

struct RuntimeClip {
    std::size_t track{};
    const Stereo* samples{};
    std::uint64_t sourceFrames{};
    std::uint32_t sourceRate{};
    std::uint64_t sourceStart{};
    std::uint64_t sourceEnd{};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    double gain{1.0};
    bool loop{};
    std::string id;
};

enum class ScheduledKind : std::uint8_t { noteOff, noteOn };

struct ScheduledEvent {
    std::uint64_t frame{};
    ScheduledKind kind{};
    std::size_t track{};
    NoteToken token{};
    std::uint8_t pitch{};
    float velocity{};
    std::string trackId;
    std::string clipId;
    std::string noteId;
    std::uint64_t stableOrder{};
};

struct TapStorage {
    std::string id;
    std::vector<Stereo> samples;
};

struct LiveEvent {
    std::uint64_t frame{};
    std::uint64_t order{};
    std::uint64_t generation{};
    std::uint32_t parameter{};
    double value{};
    bool releaseOverride{};
    bool setBaseValue{};
};

[[nodiscard]] bool isFinite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] bool synthParamFromKey(std::string_view key, SynthParameter& output) noexcept {
    if (key == "level") output = SynthParameter::level;
    else if (key == "unison") output = SynthParameter::unison;
    else if (key == "detune_cents") output = SynthParameter::detuneCents;
    else if (key == "stereo_width") output = SynthParameter::stereoWidth;
    else if (key == "attack_ms") output = SynthParameter::attackMs;
    else if (key == "decay_ms") output = SynthParameter::decayMs;
    else if (key == "sustain") output = SynthParameter::sustain;
    else if (key == "release_ms") output = SynthParameter::releaseMs;
    else if (key == "sub_level") output = SynthParameter::subLevel;
    else if (key == "sub_octaves") output = SynthParameter::subOctaves;
    else if (key == "oscillator2_level") output = SynthParameter::oscillator2Level;
    else if (key == "waveform") output = SynthParameter::waveform;
    else if (key == "oscillator2_waveform") output = SynthParameter::oscillator2Waveform;
    else if (key == "pitch_env_semitones") output = SynthParameter::pitchEnvSemitones;
    else if (key == "pitch_env_decay_ms") output = SynthParameter::pitchEnvDecayMs;
    else return false;
    return true;
}

[[nodiscard]] std::uint64_t makeToken(std::string_view clipId, std::string_view noteId,
                                      std::uint64_t iteration) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    hash = mix64(hash ^ static_cast<std::uint64_t>(clipId.size()));
    hash = hashString(clipId, hash);
    hash = mix64(hash ^ static_cast<std::uint64_t>(noteId.size()));
    hash = hashString(noteId, hash);
    hash = mix64(hash ^ iteration);
    return hash == 0 ? 1 : hash;
}

} // namespace

struct Engine::Impl {
    EngineConfig config;
    Project project;
    EngineCompileOptions options;
    std::vector<std::string> soloIds;
    std::vector<std::string> mutedIds;
    std::vector<std::string> assetIds;
    std::vector<AudioAssetView> assetViews;
    std::map<std::string, AudioAssetView, std::less<>> assets;
    std::unique_ptr<TempoConverter> tempo;
    std::vector<RuntimeTrack> tracks;
    std::vector<RuntimeDevice> devices;
    std::vector<RuntimeParameter> parameters;
    std::vector<ModulationRuntime> modulations;
    std::vector<RuntimeClip> clips;
    std::vector<ScheduledEvent> events;
    std::vector<std::size_t> eventOrder;
    std::vector<std::size_t> topoOrder;
    std::vector<TapStorage> taps;
    std::map<std::string, std::uint32_t, std::less<>> tapLookup;
    std::map<std::string, std::map<std::string, std::uint32_t, std::less<>>, std::less<>> parameterLookup;
    std::vector<std::size_t> masterTracks;
    std::vector<Stereo> accum;
    std::vector<Stereo> sidechainAccum;
    std::vector<Stereo> preFader;
    std::vector<Stereo> postFader;
    std::vector<std::atomic<float>> publishedTargets;
    std::vector<std::atomic<float>> publishedBases;
    std::vector<std::atomic<float>> publishedModulation;
    std::vector<float> seekLeft;
    std::vector<float> seekRight;
    std::size_t masterTapIndex{kInvalid};
    std::vector<LiveEvent> controlQueue;
    std::vector<LiveEvent> pendingControls;
    std::size_t pendingControlCount{};
    std::atomic<std::uint64_t> controlWrite{};
    std::atomic<std::uint64_t> controlRead{};
    std::atomic<std::uint64_t> liveGeneration{1};
    std::atomic<std::uint64_t> publishedTimeline{};
    std::atomic<std::uint64_t> publishedMonotonic{};
    std::uint64_t timelineFrame{};
    std::uint64_t monotonicFrame{};
    std::uint64_t stableEventOrder{};
    std::size_t eventCursor{};
    std::uint32_t lastTapFrames{};
    std::size_t masterTrack{kInvalid};
    bool loopActive{};
    bool stopped{};
    LoopRegion loop{};
    std::unique_ptr<Impl> loopCheckpoint;
    std::uint64_t baseRevision{};
    std::uint64_t loopCheckpointBaseRevision{};
    bool preparingCheckpoint{};

    [[nodiscard]] static std::unique_ptr<Impl> create(const Project& source,
                                                      EngineConfig requested,
                                                      const EngineCompileOptions& requestedOptions,
                                                      std::string& error,
                                                      bool checkpointBuild = false);
    [[nodiscard]] bool build(std::string& error);
    [[nodiscard]] bool buildDevices(std::string& error);
    [[nodiscard]] bool buildParameters(std::string& error);
    [[nodiscard]] bool buildRoutes(std::string& error);
    [[nodiscard]] bool buildEventsAndClips(std::string& error);
    [[nodiscard]] bool buildAutomationAndModulation(std::string& error);
    [[nodiscard]] bool sortGraph(std::string& error);
    [[nodiscard]] bool buildTaps(std::string& error);
    void processSample(Stereo& output) noexcept;
    void stop(bool preserveEffectTails) noexcept;
    void processRange(float* left, float* right, std::uint32_t frames,
                      bool loopEnabled, bool advanceOutputFrame) noexcept;
    void renderDiscard(std::uint64_t frames) noexcept;
    void dispatchEvents() noexcept;
    void drainControlQueue() noexcept;
    void applyPendingControls() noexcept;
    void updateParameter(std::size_t parameterIndex, std::uint64_t atFrame) noexcept;
    [[nodiscard]] double automationValue(const RuntimeParameter& parameter, std::uint64_t atFrame) const noexcept;
    [[nodiscard]] double clampParameter(const RuntimeParameter& parameter, double value) const noexcept;
    [[nodiscard]] bool applyParameter(std::size_t parameterIndex, double value) noexcept;
    [[nodiscard]] Stereo processEffect(std::size_t deviceIndex, Stereo input,
                                       const Stereo* sidechain) noexcept;
    [[nodiscard]] Stereo sidechainFor(std::size_t deviceIndex) const noexcept;
    [[nodiscard]] Stereo readClip(const RuntimeClip& clip, std::uint64_t frame) const noexcept;
    [[nodiscard]] Stereo faderPan(const RuntimeTrack& track, Stereo input) const noexcept;
    [[nodiscard]] bool resetState() noexcept;
    [[nodiscard]] bool replayTo(std::uint64_t target) noexcept;
    [[nodiscard]] bool replayFromLoopCheckpointTo(std::uint64_t target) noexcept;
    [[nodiscard]] bool prepareCheckpoint(LoopRegion requested) noexcept;
    void restoreCheckpoint() noexcept;
    void copyRuntimeStateFrom(const Impl& source) noexcept;
    void publishParameter(std::size_t index) noexcept;
};

std::unique_ptr<Engine::Impl> Engine::Impl::create(const Project& source, EngineConfig requested,
                                                   const EngineCompileOptions& requestedOptions,
                                                   std::string& error, bool checkpointBuild) {
    try {
        if (!std::isfinite(requested.sampleRate) || requested.sampleRate < kMinSampleRate ||
            requested.sampleRate > kMaxSampleRate || requested.maxFrames == 0) {
            error = "invalid engine sample rate or maximum block size";
            return {};
        }
        if (requested.controlEventCapacity == 0) {
            requested.controlEventCapacity = 1;
        }
        auto impl = std::make_unique<Impl>();
        impl->config = requested;
        impl->project = source;
        impl->options.includeReferenceTracks = requestedOptions.includeReferenceTracks;
        impl->soloIds.reserve(requestedOptions.soloTrackIds.size());
        for (const std::string_view id : requestedOptions.soloTrackIds) impl->soloIds.emplace_back(id);
        impl->mutedIds.reserve(requestedOptions.mutedTrackIds.size());
        for (const std::string_view id : requestedOptions.mutedTrackIds) impl->mutedIds.emplace_back(id);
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
        const ValidationResult validation = validate(source);
        if (!validation.ok()) {
            const ValidationIssue& issue = validation.issues.front();
            error = issue.path + ": " + issue.message;
            return {};
        }
        impl->tempo = std::make_unique<TempoConverter>(source, requested.sampleRate);
        if (!impl->build(error)) return {};
        if (checkpointBuild) impl->preparingCheckpoint = true;
        return impl;
    } catch (const std::exception& exception) {
        error = exception.what();
        return {};
    } catch (...) {
        error = "unknown exception while compiling engine graph";
        return {};
    }
}

bool Engine::Impl::build(std::string& error) {
    if (!buildDevices(error) || !buildParameters(error) || !buildRoutes(error) ||
        !buildEventsAndClips(error) || !buildAutomationAndModulation(error) ||
        !sortGraph(error) || !buildTaps(error)) {
        return false;
    }
    accum.resize(tracks.size());
    sidechainAccum.resize(tracks.size());
    preFader.resize(tracks.size());
    postFader.resize(tracks.size());
    publishedTargets = std::vector<std::atomic<float>>(parameters.size());
    publishedBases = std::vector<std::atomic<float>>(parameters.size());
    publishedModulation = std::vector<std::atomic<float>>(devices.size());
    for (std::size_t index = 0; index < parameters.size(); ++index) publishParameter(index);
    controlQueue.resize(config.controlEventCapacity);
    pendingControls.resize(static_cast<std::size_t>(config.controlEventCapacity) * 2U);
    seekLeft.resize(config.maxFrames);
    seekRight.resize(config.maxFrames);
    for (auto& tap : taps) tap.samples.resize(config.maxFrames);
    return true;
}

bool Engine::Impl::buildDevices(std::string& error) {
    tracks.reserve(project.tracks.size());
    std::map<std::string, std::size_t, std::less<>> trackIndex;
    for (const Track& modelTrack : project.tracks) {
        if (modelTrack.id.empty() || trackIndex.contains(modelTrack.id)) {
            error = "track IDs must be nonempty and unique";
            return false;
        }
        trackIndex.emplace(modelTrack.id, tracks.size());
        RuntimeTrack track;
        track.model = modelTrack;
        track.master = modelTrack.kind == TrackKind::master;
        track.mutedByOption = std::find(mutedIds.begin(), mutedIds.end(), modelTrack.id) != mutedIds.end();
        tracks.push_back(std::move(track));
        if (modelTrack.kind == TrackKind::master) masterTracks.push_back(tracks.size() - 1);
    }
    if (masterTracks.size() != 1) {
        error = "project must contain exactly one master track";
        return false;
    }
    masterTrack = masterTracks.front();

    std::map<std::string, const Device*, std::less<>> modelDevices;
    for (const Device& device : project.devices) {
        if (device.id.empty() || !modelDevices.emplace(device.id, &device).second) {
            error = "device IDs must be nonempty and globally unique";
            return false;
        }
    }

    std::map<std::string, std::size_t, std::less<>> runtimeById;
    devices.reserve(project.devices.size());
    for (std::size_t trackIdx = 0; trackIdx < tracks.size(); ++trackIdx) {
        RuntimeTrack& track = tracks[trackIdx];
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
            const Device& model = *source->second;
            RuntimeDevice runtime;
            runtime.id = model.id;
            runtime.kindName = model.kind;
            runtime.track = trackIdx;
            runtime.chainPosition = chainPosition;
            runtime.sidechainTrackId = model.sidechainTrackId;
            runtime.sidechainPreFader = model.sidechainPreFader;
            bool known = false;
            if (model.kind == "synth") {
                runtime.kind = RuntimeKind::synth;
                const std::uint64_t seed = model.seed != 0 ? model.seed : mix64(config.seed ^ hashString(model.id));
                runtime.state.emplace<Synthesizer>(SynthConfig{config.sampleRate, 16, seed});
                known = true;
            } else {
                for (const EffectDescriptor& descriptor : effect_catalog()) {
                    if (descriptor.deviceKind == model.kind) {
                        known = true;
                        switch (descriptor.kind) {
                        case EffectKind::envelope: {
                            runtime.kind = RuntimeKind::envelope;
                            EnvelopeFollower node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<EnvelopeFollower>(node);
                            break;
                        }
                        case EffectKind::filter: {
                            runtime.kind = RuntimeKind::filter;
                            Filter node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Filter>(node);
                            break;
                        }
                        case EffectKind::gain: {
                            runtime.kind = RuntimeKind::gain;
                            Gain node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Gain>(node);
                            break;
                        }
                        case EffectKind::saturation: {
                            runtime.kind = RuntimeKind::saturation;
                            Saturation node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Saturation>(node);
                            break;
                        }
                        case EffectKind::reverb: {
                            runtime.kind = RuntimeKind::reverb;
                            Reverb node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Reverb>(std::move(node));
                            break;
                        }
                        case EffectKind::equalizer: {
                            runtime.kind = RuntimeKind::equalizer;
                            Equalizer node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Equalizer>(node);
                            break;
                        }
                        case EffectKind::compressor: {
                            runtime.kind = RuntimeKind::compressor;
                            Compressor node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Compressor>(node);
                            break;
                        }
                        case EffectKind::delay: {
                            runtime.kind = RuntimeKind::delay;
                            Delay node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Delay>(std::move(node));
                            break;
                        }
                        case EffectKind::limiter: {
                            runtime.kind = RuntimeKind::limiter;
                            Limiter node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<Limiter>(node);
                            break;
                        }
                        case EffectKind::stereo_width: {
                            runtime.kind = RuntimeKind::stereoWidth;
                            StereoWidth node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<StereoWidth>(node);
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
            const std::size_t deviceIndex = devices.size();
            runtimeById.emplace(id, deviceIndex);
            track.devices.push_back(deviceIndex);
            devices.push_back(std::move(runtime));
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

bool Engine::Impl::buildParameters(std::string& error) {
    std::map<std::string, const Device*, std::less<>> modelDevices;
    for (const Device& device : project.devices) modelDevices.emplace(device.id, &device);
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        RuntimeDevice& runtime = devices[deviceIndex];
        const Device& model = *modelDevices.at(runtime.id);
        std::map<std::string, std::uint32_t, std::less<>> keyToIndex;
        if (runtime.kind == RuntimeKind::synth) {
            for (const ParamSpec& spec : synthParameterSpecs()) {
                SynthParameter synthParameter{};
                if (!synthParamFromKey(spec.key, synthParameter)) continue;
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::synth;
                parameter.synthParameter = static_cast<std::uint32_t>(synthParameter);
                parameter.defaultValue = spec.defaultValue;
                parameter.initialValue = model.parameters.contains(spec.key) ? model.parameters.at(spec.key) : spec.defaultValue;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                parameter.readOnly = spec.readOnly;
                const auto value = model.parameters.find(spec.key);
                const double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                parameters.push_back(std::move(parameter));
                if (!applyParameter(parameterIndex, initial)) {
                    error = "invalid synth parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                parameters[parameterIndex].baseNow = initial;
                parameters[parameterIndex].targetNow = initial;
            }
            for (const auto& [key, value] : model.parameters) {
                (void)value;
                if (!keyToIndex.contains(key)) {
                    error = "unknown synth parameter: " + model.id + "/" + key;
                    return false;
                }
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
            for (const ParamSpec& spec : effect_parameters(effectKind)) {
                ParameterId effectParameter{};
                if (!parameter_id(effectKind, spec.key, effectParameter)) continue;
                RuntimeParameter parameter;
                parameter.device = deviceIndex;
                parameter.key = spec.key;
                parameter.kind = ParamKind::effect;
                parameter.effectParameter = effectParameter;
                parameter.defaultValue = spec.defaultValue;
                parameter.initialValue = model.parameters.contains(spec.key) ? model.parameters.at(spec.key) : spec.defaultValue;
                parameter.minimum = spec.min;
                parameter.maximum = spec.max;
                parameter.readOnly = spec.readOnly;
                const auto value = model.parameters.find(spec.key);
                const double initial = value == model.parameters.end() ? spec.defaultValue : value->second;
                if (!isFinite(initial) || initial < spec.min || initial > spec.max) {
                    error = "parameter out of range: " + model.id + "/" + spec.key;
                    return false;
                }
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                parameters.push_back(std::move(parameter));
                if (!applyParameter(parameterIndex, initial)) {
                    error = "invalid effect parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                parameters[parameterIndex].baseNow = initial;
                parameters[parameterIndex].targetNow = initial;
            }
            for (const auto& [key, value] : model.parameters) {
                (void)value;
                if (!keyToIndex.contains(key)) {
                    error = "unknown effect parameter: " + model.id + "/" + key;
                    return false;
                }
            }
        }
        auto& lookup = parameterLookup[runtime.id];
        for (const auto& [key, index] : keyToIndex) lookup.emplace(key, index);
    }
    return true;
}

bool Engine::Impl::buildRoutes(std::string& error) {
    std::map<std::string, std::size_t, std::less<>> trackById;
    for (std::size_t index = 0; index < tracks.size(); ++index) trackById.emplace(tracks[index].model.id, index);
    std::map<std::string, std::size_t, std::less<>> deviceTrack;
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        deviceTrack.emplace(devices[deviceIndex].id, devices[deviceIndex].track);
    }
    for (std::size_t sourceIndex = 0; sourceIndex < tracks.size(); ++sourceIndex) {
        RuntimeTrack& source = tracks[sourceIndex];
        if (!source.master) {
            const std::string& outputId = source.model.outputId;
            const auto target = outputId.empty() ? trackById.find(tracks[masterTrack].model.id) : trackById.find(outputId);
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
            const auto output = std::find_if(project.outputs.begin(), project.outputs.end(), [&](const NamedOutput& item) {
                return item.id == source.model.outputId;
            });
            if (output == project.outputs.end() || output->channels != 2) {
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
            source.sends.push_back({sourceIndex, target->second, send.gain, send.preFader, send.sidechain, send.id});
        }
        std::sort(source.sends.begin(), source.sends.end(),
            [](const Route& a, const Route& b) { return a.id < b.id; });
        source.mutedByOption = source.mutedByOption ||
            std::find(mutedIds.begin(), mutedIds.end(), source.model.id) != mutedIds.end();
    }
    for (RuntimeDevice& device : devices) {
        if (!device.sidechainTrackId.empty()) {
            const auto source = trackById.find(device.sidechainTrackId);
            if (source == trackById.end()) {
                error = "device " + device.id + " references unknown sidechain track " + device.sidechainTrackId;
                return false;
            }
            device.sidechainTrack = source->second;
            device.hasSidechain = true;
        }
    }
    for (const RuntimeTrack& source : tracks) {
        for (const Route& route : source.sends) {
            if (!route.sidechain) continue;
            for (const std::size_t deviceIndex : tracks[route.target].devices) devices[deviceIndex].hasSidechain = true;
        }
    }

    // Explicit and model-level solo flags share the same output-isolation behavior.
    if (soloIds.empty()) {
        for (const RuntimeTrack& track : tracks) if (track.model.solo) soloIds.push_back(track.model.id);
    }
    const bool anySolo = !soloIds.empty();
    for (auto& track : tracks) track.soloPath = !anySolo;
    if (anySolo) {
        std::vector<std::size_t> pending;
        for (const std::string& id : soloIds) {
            const auto found = trackById.find(id);
            if (found == trackById.end()) {
                error = "unknown solo track " + id;
                return false;
            }
            if (!tracks[found->second].soloPath) {
                tracks[found->second].soloPath = true;
                pending.push_back(found->second);
            }
        }
        // Only ordinary audio routes propagate solo audibility. Sidechain paths are dependencies, not audio.
        for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
            const std::size_t source = pending[cursor];
            const RuntimeTrack& track = tracks[source];
            auto mark = [&](std::size_t destination) {
                if (!tracks[destination].soloPath) {
                    tracks[destination].soloPath = true;
                    pending.push_back(destination);
                }
            };
            if (track.outputTrack != kInvalid) mark(track.outputTrack);
            for (const Route& route : track.sends) if (!route.sidechain) mark(route.target);
        }
    }
    return true;
}

bool Engine::Impl::buildEventsAndClips(std::string& error) {
    std::map<std::string, std::size_t, std::less<>> trackById;
    for (std::size_t index = 0; index < tracks.size(); ++index) trackById.emplace(tracks[index].model.id, index);
    std::map<std::string, const Pattern*, std::less<>> patternById;
    for (const Pattern& pattern : project.patterns) patternById.emplace(pattern.id, &pattern);
    std::map<std::string, AudioAssetView, std::less<>> assetById = assets;
    std::vector<const Clip*> orderedClips;
    orderedClips.reserve(project.clips.size());
    for (const Clip& clip : project.clips) orderedClips.push_back(&clip);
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
        std::uint64_t startFrame{};
        std::uint64_t endFrame{};
        if (clip.timebase == ClipTimebase::absolute) {
            startFrame = clip.absoluteFrameAnchor;
            const std::uint64_t duration = clip.absoluteDurationFrames != 0
                ? clip.absoluteDurationFrames
                : (clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0);
            if (duration == 0) {
                error = "absolute clip has no duration: " + clip.id;
                return false;
            }
            endFrame = startFrame + duration;
        } else {
            startFrame = tempo->frameAt(clip.start);
            endFrame = tempo->frameAt(clip.start + clip.length);
        }
        if (endFrame <= startFrame) {
            error = "clip has empty or reversed interval: " + clip.id;
            return false;
        }
        if (!clip.assetId.empty()) {
            const auto assetIt = assetById.find(clip.assetId);
            if (assetIt == assetById.end()) {
                error = "audio clip has no decoded asset view: " + clip.assetId;
                return false;
            }
            const AudioAssetView& asset = assetIt->second;
            const std::uint64_t sourceEnd = clip.sourceEndFrame == 0 ? asset.frames : clip.sourceEndFrame;
            if (clip.sourceStartFrame >= sourceEnd || sourceEnd > asset.frames) {
                error = "audio clip source range is invalid: " + clip.id;
                return false;
            }
            const std::size_t clipIndex = clips.size();
            clips.push_back({trackIndex, asset.samples, asset.frames, asset.sampleRate,
                             clip.sourceStartFrame, sourceEnd, startFrame, endFrame,
                             clip.gain, clip.loop, clip.id});
            tracks[trackIndex].clips.push_back(clipIndex);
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
        const long double clipStart = beatValueLong(clip.start);
        const long double clipLength = clip.timebase == ClipTimebase::musical
            ? beatValueLong(clip.length)
            : static_cast<long double>(endFrame - startFrame) * static_cast<long double>(tempo->bpmAt(clip.start)) /
              (60.0L * static_cast<long double>(config.sampleRate));
        const long double secondsPerBeat = 60.0L / static_cast<long double>(tempo->bpmAt(clip.start));
        for (const Note* notePtr : orderedNotes) {
            const Note& note = *notePtr;
            const long double notePosition = beatValueLong(note.start);
            const long double noteLength = beatValueLong(note.length);
            const long double noteEnd = notePosition + noteLength;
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
                        std::uint64_t noteStartFrame{};
                        std::uint64_t noteEndFrame{};
                        if (clip.timebase == ClipTimebase::absolute) {
                            const long double startOffset = localStart * secondsPerBeat * static_cast<long double>(config.sampleRate);
                            const long double endOffset = localEnd * secondsPerBeat * static_cast<long double>(config.sampleRate);
                            noteStartFrame = startFrame + static_cast<std::uint64_t>(std::floor(startOffset + 0.5L));
                            noteEndFrame = startFrame + static_cast<std::uint64_t>(std::floor(endOffset + 0.5L));
                        } else {
                            noteStartFrame = tempo->frameAtBeat(clipStart + localStart);
                            noteEndFrame = tempo->frameAtBeat(clipStart + localEnd);
                        }
                        noteStartFrame = std::max(noteStartFrame, startFrame);
                        noteEndFrame = std::min(noteEndFrame, endFrame);
                        if (noteEndFrame > noteStartFrame) {
                            NoteToken token = makeToken(clip.id, note.id, repetition);
                            std::uint64_t collision = 0;
                            while (!usedTokens.insert(token).second) {
                                token = mix64(token ^ (++collision * 0x9e3779b97f4a7c15ULL));
                                if (token == 0) token = collision + 1U;
                            }
                            events.push_back({noteStartFrame, ScheduledKind::noteOn, trackIndex, token,
                                static_cast<std::uint8_t>(std::clamp<int>(static_cast<int>(note.pitch) + clip.transpose, 0, 127)),
                                static_cast<float>(std::clamp(note.velocity * clip.gain, 0.0, 1.0)),
                                tracks[trackIndex].model.id, clip.id, note.id, order++});
                            events.push_back({noteEndFrame, ScheduledKind::noteOff, trackIndex, token, 0, 0.0F,
                                tracks[trackIndex].model.id, clip.id, note.id, order++});
                        }
                    }
                }
                if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
            }
        }
    }
    for (RuntimeTrack& track : tracks) {
        std::sort(track.clips.begin(), track.clips.end(), [&](std::size_t a, std::size_t b) {
            return clips[a].id < clips[b].id;
        });
    }
    std::stable_sort(events.begin(), events.end(), [](const ScheduledEvent& a, const ScheduledEvent& b) {
        if (a.frame != b.frame) return a.frame < b.frame;
        if (a.kind != b.kind) return a.kind == ScheduledKind::noteOff;
        return std::tie(a.trackId, a.clipId, a.noteId, a.stableOrder) <
               std::tie(b.trackId, b.clipId, b.noteId, b.stableOrder);
    });
    return true;
}

bool Engine::Impl::buildAutomationAndModulation(std::string& error) {
    auto findParameterIndex = [&](const ParameterAddress& address) -> std::uint32_t {
        const auto device = parameterLookup.find(address.deviceId);
        if (device == parameterLookup.end()) return kInvalid;
        const auto key = device->second.find(address.key);
        return key == device->second.end() ? kInvalid : key->second;
    };
    for (const Automation& automation : project.automation) {
        const std::uint32_t parameterIndex = findParameterIndex(automation.target);
        if (parameterIndex == kInvalid) {
            error = "automation targets unknown parameter " + automation.target.deviceId + "/" + automation.target.key;
            return false;
        }
        RuntimeParameter& target = parameters[parameterIndex];
        if (target.readOnly) {
            error = "automation targets read-only parameter " + automation.target.deviceId + "/" + automation.target.key;
            return false;
        }
        if (automation.interpolation != "linear" && automation.interpolation != "step" &&
            automation.interpolation != "hold") {
            error = "unsupported automation interpolation: " + automation.interpolation;
            return false;
        }
        if (!target.automation.empty()) {
            error = "multiple automation lanes target one parameter; merge them before compile";
            return false;
        }
        target.interpolation = automation.interpolation;
        target.automation.reserve(automation.points.size());
        for (const AutomationPoint& point : automation.points) {
            if (!isFinite(point.value) || point.value < target.minimum || point.value > target.maximum) {
                error = "automation value out of range for " + automation.target.deviceId + "/" + automation.target.key;
                return false;
            }
            target.automation.push_back({tempo->frameAt(point.at), point.value});
        }
        std::stable_sort(target.automation.begin(), target.automation.end(),
            [](const AutomationValue& a, const AutomationValue& b) { return a.frame < b.frame; });
    }
    std::map<std::string, std::size_t, std::less<>> deviceById;
    for (std::size_t index = 0; index < devices.size(); ++index) deviceById.emplace(devices[index].id, index);
    for (const Modulation& modulation : project.modulations) {
        const auto source = deviceById.find(modulation.sourceDeviceId);
        const std::uint32_t target = findParameterIndex(modulation.target);
        if (source == deviceById.end() || target == kInvalid) {
            error = "modulation references an unknown source device or target parameter";
            return false;
        }
        if (devices[source->second].kind != RuntimeKind::envelope) {
            error = "P0 modulation sources must be envelope devices: " + modulation.sourceDeviceId;
            return false;
        }
        if (parameters[target].readOnly) {
            error = "modulation targets a read-only parameter";
            return false;
        }
        ModulationMap mapping{};
        if (modulation.mapping == "linear" || modulation.mapping == "unipolar") mapping = ModulationMap::linear;
        else if (modulation.mapping == "octave" || modulation.mapping == "octaves" ||
                 modulation.mapping == "exponential") mapping = ModulationMap::octave;
        else if (modulation.mapping == "bipolar_linear") mapping = ModulationMap::bipolarLinear;
        else {
            error = "unsupported modulation mapping: " + modulation.mapping;
            return false;
        }
        const std::size_t modIndex = modulations.size();
        modulations.push_back({source->second, target, modulation.amount, modulation.bipolar, mapping, modulation.id});
        parameters[target].modulations.push_back(modIndex);
    }
    for (RuntimeParameter& parameter : parameters) {
        std::sort(parameter.modulations.begin(), parameter.modulations.end(), [&](std::size_t a, std::size_t b) {
            return modulations[a].id < modulations[b].id;
        });
    }
    return true;
}

bool Engine::Impl::sortGraph(std::string& error) {
    const std::size_t count = tracks.size();
    std::vector<std::vector<std::size_t>> edges(count);
    std::vector<std::size_t> indegree(count, 0);
    auto addEdge = [&](std::size_t source, std::size_t target) {
        auto& targets = edges[source];
        if (std::find(targets.begin(), targets.end(), target) == targets.end()) {
            targets.push_back(target);
            ++indegree[target];
        }
    };
    for (std::size_t source = 0; source < tracks.size(); ++source) {
        const RuntimeTrack& track = tracks[source];
        if (track.outputTrack != kInvalid) addEdge(source, track.outputTrack);
        for (const Route& route : track.sends) addEdge(route.source, route.target);
        for (const std::size_t deviceIndex : track.devices) {
            const RuntimeDevice& device = devices[deviceIndex];
            if (!device.sidechainTrackId.empty()) {
                const auto sourceTrack = std::find_if(tracks.begin(), tracks.end(), [&](const RuntimeTrack& candidate) {
                    return candidate.model.id == device.sidechainTrackId;
                });
                if (sourceTrack != tracks.end()) addEdge(static_cast<std::size_t>(sourceTrack - tracks.begin()), source);
            }
        }
    }
    for (const ModulationRuntime& modulation : modulations) {
        const std::size_t sourceTrack = devices[modulation.sourceDevice].track;
        const std::size_t targetTrack = devices[parameters[modulation.targetParameter].device].track;
        if (sourceTrack == targetTrack) {
            const RuntimeDevice& source = devices[modulation.sourceDevice];
            const RuntimeDevice& target = devices[parameters[modulation.targetParameter].device];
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
        if (indegree[index] == 0) ready.push({tracks[index].model.order, tracks[index].model.id, index});
    }
    topoOrder.clear();
    topoOrder.reserve(count);
    while (!ready.empty()) {
        const std::size_t source = ready.top().index;
        ready.pop();
        topoOrder.push_back(source);
        for (const std::size_t destination : edges[source]) {
            if (--indegree[destination] == 0) {
                ready.push({tracks[destination].model.order, tracks[destination].model.id, destination});
            }
        }
    }
    if (topoOrder.size() != count) {
        error = "audio, send, or sidechain routing contains a feedback cycle";
        return false;
    }
    return true;
}

bool Engine::Impl::buildTaps(std::string& error) {
    (void)error;
    auto addTap = [&](const std::string& id) -> std::size_t {
        const auto existing = tapLookup.find(id);
        if (existing != tapLookup.end()) return existing->second;
        const auto index = static_cast<std::uint32_t>(taps.size());
        tapLookup.emplace(id, index);
        TapStorage storage;
        storage.id = id;
        taps.push_back(std::move(storage));
        return index;
    };
    for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        tracks[trackIndex].tapIndex = addTap(tracks[trackIndex].model.id);
        if (tracks[trackIndex].master) {
            const std::size_t masterAlias = addTap("master");
            (void)masterAlias;
            masterTapIndex = masterAlias;
        }
        for (const std::size_t deviceIndex : tracks[trackIndex].devices) {
            devices[deviceIndex].tapIndex = addTap(devices[deviceIndex].id);
        }
    }
    return true;
}

void Engine::Impl::publishParameter(std::size_t index) noexcept {
    if (index >= parameters.size()) return;
    publishedTargets[index].store(static_cast<float>(parameters[index].targetNow), std::memory_order_relaxed);
    publishedBases[index].store(static_cast<float>(parameters[index].baseNow), std::memory_order_relaxed);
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
    if (parameter.interpolation != "linear" || right.frame == left.frame) return left.value;
    const double fraction = static_cast<double>(atFrame - left.frame) / static_cast<double>(right.frame - left.frame);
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
        case RuntimeKind::synth:
            break;
        }
    }
    if (accepted) parameter.lastApplied = value;
    return accepted;
}

void Engine::Impl::updateParameter(std::size_t parameterIndex, std::uint64_t atFrame) noexcept {
    RuntimeParameter& parameter = parameters[parameterIndex];
    if (parameter.automation.empty() && parameter.modulations.empty()) {
        const double stableValue = parameter.liveOverride ? parameter.liveValue : parameter.initialValue;
        if (parameter.lastApplied == stableValue && parameter.targetNow == stableValue) return;
    }
    double base = parameter.liveOverride ? parameter.liveValue : automationValue(parameter, atFrame);
    parameter.baseNow = clampParameter(parameter, base);
    double target = parameter.baseNow;
    for (const std::size_t modulationIndex : parameter.modulations) {
        const ModulationRuntime& modulation = modulations[modulationIndex];
        double source = devices[modulation.sourceDevice].latestOutput;
        if (modulation.bipolar) source = source * 2.0 - 1.0;
        if (modulation.mapping == ModulationMap::octave) {
            target *= std::exp2(modulation.amount * source);
        } else {
            target += modulation.amount * source;
        }
    }
    parameter.targetNow = clampParameter(parameter, target);
    (void)applyParameter(parameterIndex, parameter.targetNow);
    publishParameter(parameterIndex);
}

Stereo Engine::Impl::sidechainFor(std::size_t deviceIndex) const noexcept {
    const RuntimeDevice& device = devices[deviceIndex];
    Stereo result = sidechainAccum[device.track];
    if (device.sidechainTrack != kInvalid) {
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
        return input;
    case RuntimeKind::envelope: {
        auto* node = std::get_if<EnvelopeFollower>(&runtime.state);
        if (node == nullptr) return input;
        (void)node->process(input, sidechain);
        runtime.latestOutput = node->value();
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
        if (auto* node = std::get_if<Delay>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::limiter:
        if (auto* node = std::get_if<Limiter>(&runtime.state)) return node->process(input, sidechain);
        break;
    case RuntimeKind::stereoWidth:
        if (auto* node = std::get_if<StereoWidth>(&runtime.state)) return node->process(input, sidechain);
        break;
    }
    return input;
}

Stereo Engine::Impl::readClip(const RuntimeClip& clip, std::uint64_t frame) const noexcept {
    if (frame < clip.startFrame || frame >= clip.endFrame || clip.samples == nullptr || clip.sourceEnd <= clip.sourceStart) return {};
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
    const Stereo a = clip.samples[first];
    const Stereo b = clip.samples[second];
    return {(a.l + (b.l - a.l) * fraction) * static_cast<float>(clip.gain),
            (a.r + (b.r - a.r) * fraction) * static_cast<float>(clip.gain)};
}

Stereo Engine::Impl::faderPan(const RuntimeTrack& track, Stereo input) const noexcept {
    const float gain = static_cast<float>(std::pow(10.0, track.model.faderDb / 20.0));
    const double pan = std::clamp(track.model.pan, -1.0, 1.0);
    const float leftPan = static_cast<float>(std::sqrt(1.0 - pan));
    const float rightPan = static_cast<float>(std::sqrt(1.0 + pan));
    return {input.l * gain * leftPan, input.r * gain * rightPan};
}

void Engine::Impl::dispatchEvents() noexcept {
    while (eventCursor < events.size() && events[eventCursor].frame <= timelineFrame) {
        const ScheduledEvent& event = events[eventCursor++];
        if (event.track >= tracks.size()) continue;
        for (const std::size_t deviceIndex : tracks[event.track].devices) {
            if (deviceIndex >= devices.size() || devices[deviceIndex].kind != RuntimeKind::synth) continue;
            auto* synth = std::get_if<Synthesizer>(&devices[deviceIndex].state);
            if (synth == nullptr) continue;
            if (event.kind == ScheduledKind::noteOff) synth->noteOff(event.token);
            else synth->noteOn(event.token, event.pitch, event.velocity);
        }
    }
}

void Engine::Impl::drainControlQueue() noexcept {
    const std::uint64_t write = controlWrite.load(std::memory_order_acquire);
    std::uint64_t read = controlRead.load(std::memory_order_relaxed);
    const std::uint64_t generation = liveGeneration.load(std::memory_order_relaxed);
    const std::size_t capacity = pendingControls.size();
    while (read < write && pendingControlCount < capacity) {
        LiveEvent event = controlQueue[static_cast<std::size_t>(read % controlQueue.size())];
        ++read;
        if (event.generation != generation || event.parameter >= parameters.size()) continue;
        if (event.frame < monotonicFrame) event.frame = monotonicFrame;
        event.order = read;
        std::size_t position = pendingControlCount;
        while (position > 0) {
            const LiveEvent& previous = pendingControls[position - 1];
            if (previous.frame < event.frame ||
                (previous.frame == event.frame && previous.order <= event.order)) break;
            pendingControls[position] = previous;
            --position;
        }
        pendingControls[position] = event;
        ++pendingControlCount;
    }
    controlRead.store(read, std::memory_order_release);
}

void Engine::Impl::applyPendingControls() noexcept {
    while (pendingControlCount != 0 && pendingControls[0].frame <= monotonicFrame) {
        const LiveEvent event = pendingControls[0];
        for (std::size_t index = 1; index < pendingControlCount; ++index) {
            pendingControls[index - 1] = pendingControls[index];
        }
        --pendingControlCount;
        if (event.generation != liveGeneration.load(std::memory_order_relaxed) ||
            event.parameter >= parameters.size()) continue;
        RuntimeParameter& parameter = parameters[event.parameter];
        if (event.setBaseValue) {
            parameter.initialValue = clampParameter(parameter, event.value);
            ++baseRevision;
            if (baseRevision == 0) ++baseRevision;
            parameter.liveOverride = false;
            parameter.liveValue = 0.0;
            parameter.lastReleaseOrder = event.order;
            continue;
        }
        if (event.releaseOverride) {
            parameter.liveOverride = false;
            parameter.liveValue = 0.0;
            parameter.lastReleaseOrder = event.order;
            continue;
        }
        // A cancel invalidates older gesture samples already queued for later frames.
        if (event.order <= parameter.lastReleaseOrder) continue;
        parameter.liveOverride = true;
        parameter.liveValue = clampParameter(parameter, event.value);
    }
}

void Engine::Impl::processSample(Stereo& output) noexcept {
    std::fill(accum.begin(), accum.end(), Stereo{});
    std::fill(sidechainAccum.begin(), sidechainAccum.end(), Stereo{});
    std::fill(preFader.begin(), preFader.end(), Stereo{});
    std::fill(postFader.begin(), postFader.end(), Stereo{});
    if (!stopped) dispatchEvents();
    for (const std::size_t trackIndex : topoOrder) {
        RuntimeTrack& track = tracks[trackIndex];
        Stereo signal = accum[trackIndex];
        if (!track.model.enabled) signal = {};
        if (!stopped) {
            for (const std::size_t clipIndex : track.clips) {
                const Stereo sample = readClip(clips[clipIndex], timelineFrame);
                signal.l += sample.l;
                signal.r += sample.r;
            }
        }
        if (!track.model.enabled) signal = {};
        for (const std::size_t deviceIndex : track.devices) {
            RuntimeDevice& device = devices[deviceIndex];
            for (const std::size_t parameterIndex : device.parameters) updateParameter(parameterIndex, timelineFrame);
            Stereo deviceOutput{};
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
                    deviceOutput = synth->renderSample();
                    signal.l += deviceOutput.l;
                    signal.r += deviceOutput.r;
                }
            } else {
                const Stereo detector = sidechainFor(deviceIndex);
                const Stereo* detectorPtr = device.hasSidechain ? &detector : nullptr;
                signal = processEffect(deviceIndex, signal, detectorPtr);
                deviceOutput = signal;
            }
            taps[device.tapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = deviceOutput;
        }
        preFader[trackIndex] = signal;
        Stereo post = track.model.enabled ? faderPan(track, signal) : Stereo{};
        if (track.model.muted || track.mutedByOption) post = {};
        postFader[trackIndex] = post;
        taps[track.tapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = post;
        const bool referenceExcluded = track.model.kind == TrackKind::reference && !options.includeReferenceTracks;
        const bool allowedBySolo = track.soloPath && !referenceExcluded;
        for (const Route& route : track.sends) {
            const Stereo source = route.preFader ? preFader[trackIndex] : postFader[trackIndex];
            const Stereo scaled{static_cast<float>(source.l * route.gain), static_cast<float>(source.r * route.gain)};
            if (route.sidechain) {
                sidechainAccum[route.target].l += scaled.l;
                sidechainAccum[route.target].r += scaled.r;
            } else if (allowedBySolo && !track.mutedByOption && (!track.model.muted || route.preFader)) {
                accum[route.target].l += scaled.l;
                accum[route.target].r += scaled.r;
            }
        }
        if (track.outputTrack != kInvalid && allowedBySolo && !track.mutedByOption) {
            accum[track.outputTrack].l += post.l;
            accum[track.outputTrack].r += post.r;
        }
    }
    output = postFader[masterTrack];
    taps[masterTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = output;
}

void Engine::Impl::processRange(float* left, float* right, std::uint32_t frames,
                                bool loopEnabled, bool advanceOutputFrame) noexcept {
    lastTapFrames = 0;
    for (std::uint32_t offset = 0; offset < frames; ++offset) {
        if (advanceOutputFrame) {
            drainControlQueue();
            applyPendingControls();
        }
        Stereo sample{};
        processSample(sample);
        left[offset] = sample.l;
        right[offset] = sample.r;
        ++lastTapFrames;
        if (!stopped) ++timelineFrame;
        if (advanceOutputFrame) ++monotonicFrame;
        publishedTimeline.store(timelineFrame, std::memory_order_release);
        if (advanceOutputFrame) publishedMonotonic.store(monotonicFrame, std::memory_order_release);
        if (loopEnabled && loopActive && timelineFrame >= loop.endFrame) {
            if (loop.mode == LoopMode::restartFromPreRoll) {
                restoreCheckpoint();
            } else {
                for (RuntimeDevice& device : devices) {
                    if (device.kind == RuntimeKind::synth) {
                        if (auto* synth = std::get_if<Synthesizer>(&device.state)) synth->allNotesOff(false);
                    }
                }
                timelineFrame = loop.startFrame;
                eventCursor = static_cast<std::size_t>(std::lower_bound(events.begin(), events.end(), timelineFrame,
                    [](const ScheduledEvent& event, std::uint64_t frame) { return event.frame < frame; }) - events.begin());
                publishedTimeline.store(timelineFrame, std::memory_order_release);
            }
        }
    }
}

void Engine::Impl::renderDiscard(std::uint64_t frames) noexcept {
    while (frames != 0) {
        const std::uint32_t amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, config.maxFrames));
        processRange(seekLeft.data(), seekRight.data(), amount, false, false);
        frames -= amount;
    }
}

bool Engine::Impl::resetState() noexcept {
    for (RuntimeDevice& device : devices) {
        switch (device.kind) {
        case RuntimeKind::synth: resetNodeIfPresent<Synthesizer>(device.state); break;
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
        }
        device.latestOutput = 0.0F;
    }
    for (RuntimeParameter& parameter : parameters) {
        parameter.liveOverride = false;
        parameter.liveValue = 0.0;
        parameter.lastReleaseOrder = 0;
        parameter.lastApplied = std::numeric_limits<double>::quiet_NaN();
        parameter.baseNow = parameter.initialValue;
        parameter.targetNow = parameter.initialValue;
    }
    stopped = false;
    timelineFrame = 0;
    eventCursor = 0;
    lastTapFrames = 0;
    for (TapStorage& tap : taps) std::fill(tap.samples.begin(), tap.samples.end(), Stereo{});
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        (void)applyParameter(index, parameters[index].initialValue);
        publishParameter(index);
    }
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        publishedModulation[deviceIndex].store(0.0F, std::memory_order_relaxed);
    }
    pendingControlCount = 0;
    const std::uint64_t write = controlWrite.load(std::memory_order_acquire);
    controlRead.store(write, std::memory_order_release);
    liveGeneration.fetch_add(1, std::memory_order_acq_rel);
    publishedTimeline.store(0, std::memory_order_release);
    return true;
}
void Engine::Impl::stop(bool preserveEffectTails) noexcept {
    stopped = true;
    loopActive = false;
    for (RuntimeDevice& device : devices) {
        if (device.kind == RuntimeKind::synth) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state))
                synth->allNotesOff(!preserveEffectTails);
            continue;
        }
        if (preserveEffectTails) continue;
        switch (device.kind) {
        case RuntimeKind::synth: break;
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
        }
    }
}

bool Engine::Impl::replayTo(std::uint64_t target) noexcept {
    (void)resetState();
    renderDiscard(target);
    return timelineFrame == target;
}
bool Engine::Impl::replayFromLoopCheckpointTo(std::uint64_t target) noexcept {
    if (!loopCheckpoint || loopCheckpointBaseRevision != baseRevision ||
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
    renderDiscard(target - loop.startFrame);
    return timelineFrame == target;
}

bool Engine::Impl::prepareCheckpoint(LoopRegion requested) noexcept {
    try {
        std::vector<std::string_view> soloViews;
        std::vector<std::string_view> mutedViews;
        soloViews.reserve(soloIds.size());
        mutedViews.reserve(mutedIds.size());
        for (const std::string& id : soloIds) soloViews.emplace_back(id);
        for (const std::string& id : mutedIds) mutedViews.emplace_back(id);
        EngineCompileOptions checkpointOptions;
        checkpointOptions.soloTrackIds = soloViews;
        checkpointOptions.mutedTrackIds = mutedViews;
        checkpointOptions.includeReferenceTracks = options.includeReferenceTracks;
        checkpointOptions.assets = assetViews;
        std::string error;
        auto checkpoint = create(project, config, checkpointOptions, error, true);
        if (!checkpoint || checkpoint->parameters.size() != parameters.size()) return false;
        // The prepared snapshot must reflect runtime base commits already applied to this instance.
        for (std::size_t index = 0; index < parameters.size(); ++index) {
            checkpoint->parameters[index].initialValue = parameters[index].initialValue;
        }
        checkpoint->baseRevision = baseRevision;
        if (!checkpoint->replayTo(requested.startFrame)) return false;
        loopCheckpoint = std::move(checkpoint);
        loopCheckpointBaseRevision = baseRevision;
        loop = requested;
        loopActive = true;
        return true;
    } catch (...) {
        return false;
    }
}

void Engine::Impl::copyRuntimeStateFrom(const Impl& source) noexcept {
    const std::size_t count = std::min(devices.size(), source.devices.size());
    for (std::size_t index = 0; index < count; ++index) {
        RuntimeDevice& destination = devices[index];
        const RuntimeDevice& from = source.devices[index];
        switch (destination.kind) {
        case RuntimeKind::synth: copyNodeStateIfPresent<Synthesizer>(destination.state, from.state); break;
        case RuntimeKind::envelope: copyNodeStateIfPresent<EnvelopeFollower>(destination.state, from.state); break;
        case RuntimeKind::filter: copyNodeStateIfPresent<Filter>(destination.state, from.state); break;
        case RuntimeKind::gain: copyNodeStateIfPresent<Gain>(destination.state, from.state); break;
        case RuntimeKind::saturation: copyNodeStateIfPresent<Saturation>(destination.state, from.state); break;
        case RuntimeKind::reverb: copyNodeStateIfPresent<Reverb>(destination.state, from.state); break;
        case RuntimeKind::equalizer: copyNodeStateIfPresent<Equalizer>(destination.state, from.state); break;
        case RuntimeKind::compressor: copyNodeStateIfPresent<Compressor>(destination.state, from.state); break;
        case RuntimeKind::delay: copyNodeStateIfPresent<Delay>(destination.state, from.state); break;
        case RuntimeKind::limiter: copyNodeStateIfPresent<Limiter>(destination.state, from.state); break;
        case RuntimeKind::stereoWidth: copyNodeStateIfPresent<StereoWidth>(destination.state, from.state); break;
        }
        destination.latestOutput = from.latestOutput;
        publishedModulation[index].store(destination.latestOutput, std::memory_order_relaxed);
    }
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        RuntimeParameter& destination = parameters[index];
        const RuntimeParameter& from = source.parameters[index];
        destination.baseNow = from.baseNow;
        destination.targetNow = from.targetNow;
        destination.lastApplied = from.lastApplied;
        publishParameter(index);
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
    }
    // The snapshot may predate a durable base commit; restore historical DSP/voice
    // continuity, then apply the current base and any active live overrides.
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        updateParameter(index, timelineFrame);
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

bool Engine::render(float* left, float* right, std::uint32_t frames) noexcept {
    if (!impl_ || left == nullptr || right == nullptr || frames > impl_->config.maxFrames) return false;
    if (frames == 0) {
        impl_->lastTapFrames = 0;
        return true;
    }
    impl_->processRange(left, right, frames, true, true);
    return true;
}

bool Engine::reset() noexcept {
    if (!impl_) return false;
    return impl_->resetState();
}

bool Engine::seek(std::uint64_t absoluteFrame) noexcept {
    if (!impl_) return false;
    const bool hadLoop = impl_->loopActive;
    const bool validLoopCheckpoint =
        hadLoop && impl_->loop.mode == LoopMode::restartFromPreRoll &&
        impl_->loopCheckpoint != nullptr &&
        impl_->loopCheckpointBaseRevision == impl_->baseRevision &&
        absoluteFrame >= impl_->loop.startFrame && absoluteFrame < impl_->loop.endFrame;
    impl_->loopActive = false;
    impl_->stopped = false;
    const bool success = validLoopCheckpoint
        ? impl_->replayFromLoopCheckpointTo(absoluteFrame)
        : impl_->replayTo(absoluteFrame);
    impl_->loopActive = hadLoop;
    return success;
}

bool Engine::set_loop(LoopRegion loop) noexcept {
    if (!impl_ || loop.endFrame <= loop.startFrame || loop.mode > LoopMode::carryEffectTails) return false;
    if (loop.mode == LoopMode::restartFromPreRoll && !impl_->prepareCheckpoint(loop)) return false;
    if (loop.mode == LoopMode::carryEffectTails) {
        impl_->loop = loop;
        impl_->loopCheckpoint.reset();
        impl_->loopCheckpointBaseRevision = 0;
        impl_->loopActive = true;
    }
    return true;
}
void Engine::stop(bool preserveEffectTails) noexcept {
    if (impl_) impl_->stop(preserveEffectTails);
}

void Engine::clear_loop() noexcept {
    if (!impl_) return;
    impl_->loopActive = false;
    impl_->loopCheckpoint.reset();
    impl_->loopCheckpointBaseRevision = 0;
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

ParameterHandle Engine::find_parameter(std::string_view deviceId, std::string_view key) const noexcept {
    if (!impl_) return {};
    const auto device = impl_->parameterLookup.find(deviceId);
    if (device == impl_->parameterLookup.end()) return {};
    const auto parameter = device->second.find(key);
    return parameter == device->second.end() ? ParameterHandle{} : ParameterHandle{parameter->second};
}

bool Engine::enqueue_parameter(ParameterHandle handle, std::uint64_t frame, double value) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size() || !std::isfinite(value)) return false;
    const std::uint64_t current = impl_->publishedMonotonic.load(std::memory_order_acquire);
    if (frame < current) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly || value < parameter.minimum || value > parameter.maximum) return false;
    LiveEvent event{frame, write, impl_->liveGeneration.load(std::memory_order_acquire), handle.value, value};
    impl_->controlQueue[static_cast<std::size_t>(write % impl_->controlQueue.size())] = event;
    impl_->controlWrite.store(write + 1U, std::memory_order_release);
    return true;
}
bool Engine::enqueue_release_override(ParameterHandle handle, std::uint64_t monotonicFrame) noexcept {
    if (!impl_ || !handle || handle.value >= impl_->parameters.size()) return false;
    if (monotonicFrame < impl_->publishedMonotonic.load(std::memory_order_acquire)) return false;
    const RuntimeParameter& parameter = impl_->parameters[handle.value];
    if (parameter.readOnly) return false;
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
    if (parameter.readOnly || value < parameter.minimum || value > parameter.maximum) return false;
    const std::uint64_t write = impl_->controlWrite.load(std::memory_order_relaxed);
    const std::uint64_t read = impl_->controlRead.load(std::memory_order_acquire);
    if (write - read >= impl_->controlQueue.size()) return false;
    LiveEvent event{monotonicFrame, write, impl_->liveGeneration.load(std::memory_order_acquire),
                    handle.value, value, false, true};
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
    if (!impl_) return 0.0;
    for (std::size_t index = 0; index < impl_->devices.size(); ++index) {
        if (impl_->devices[index].id == sourceDeviceId) {
            return impl_->publishedModulation[index].load(std::memory_order_relaxed);
        }
    }
    return 0.0;
}

TapHandle Engine::find_tap(std::string_view nodeId) const noexcept {
    if (!impl_) return {};
    const auto found = impl_->tapLookup.find(nodeId);
    return found == impl_->tapLookup.end() ? TapHandle{} : TapHandle{found->second};
}

std::span<const Stereo> Engine::tap_buffer(TapHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->taps.size()) return {};
    const TapStorage& tap = impl_->taps[handle.value];
    const std::size_t length = std::min<std::size_t>(impl_->lastTapFrames, tap.samples.size());
    return {tap.samples.data(), length};
}

} // namespace divisi
