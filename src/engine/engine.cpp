#include <divisi/engine.hpp>
#include <divisi/freeze.hpp>
#include <divisi/timeline_clock.hpp>

#include <divisi/effects.hpp>
#include <divisi/mastering.hpp>
#include <divisi/modular.hpp>
#include <divisi/modular_codec.hpp>
#include <divisi/synth.hpp>
#include <divisi/catalog.hpp>
#include <divisi/sampler.hpp>
#include <nlohmann/json.hpp>
#include <array>
#include <charconv>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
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
constexpr std::uint64_t kPerformanceTokenBit = 1ULL << 63U;
constexpr std::size_t kMaxLivePerformanceVoices = 4096;
constexpr std::size_t kMaxExpandedMidiControls = 65'536;
constexpr std::size_t kMaxProbeSources = 512;
constexpr std::size_t kMaxProbeBufferBytes = 32U * 1024U * 1024U;
constexpr std::uint64_t kArrangementTokenMask = ~kPerformanceTokenBit;
constexpr std::uint8_t kTransferTrackHasSmallState = 1U << 0U;
constexpr std::uint8_t kTransferTrackHasUnsupportedState = 1U << 1U;
constexpr std::uint8_t kTransferTrackSmallStateEligible = 1U << 2U;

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

[[nodiscard]] constexpr std::uint8_t performancePriority(PerformanceEventKind kind) noexcept {
    switch (kind) {
    case PerformanceEventKind::allNotesOff: return 0;
    case PerformanceEventKind::sustain: return 1;
    case PerformanceEventKind::noteOff:
    case PerformanceEventKind::controlChange:
    case PerformanceEventKind::pitchBend: return 2;
    case PerformanceEventKind::noteOn: return 3;
    }
    return 4;
}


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
[[nodiscard]] double expressionValueAt(const std::vector<ExpressionPoint>& points,
                                       long double offset) noexcept {
    const ExpressionPoint* left = nullptr;
    const ExpressionPoint* right = nullptr;
    long double leftAt = -std::numeric_limits<long double>::infinity();
    long double rightAt = std::numeric_limits<long double>::infinity();
    for (const ExpressionPoint& point : points) {
        const long double at = beatValueLong(point.offset);
        if (at <= offset && at >= leftAt) {
            left = &point;
            leftAt = at;
        } else if (at > offset && at < rightAt) {
            right = &point;
            rightAt = at;
        }
    }
    if (left == nullptr) return 0.0;
    if (right == nullptr || rightAt <= leftAt) return left->value;
    const long double amount = (offset - leftAt) / (rightAt - leftAt);
    return left->value + (right->value - left->value) * static_cast<double>(amount);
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

struct ModularState {
    std::unique_ptr<modular::Renderer> renderer;

    ModularState() = default;
    explicit ModularState(std::unique_ptr<modular::Renderer> value) noexcept
        : renderer(std::move(value)) {}
    ModularState(const ModularState& other)
        : renderer(other.renderer ? std::make_unique<modular::Renderer>(*other.renderer) : nullptr) {}
    ModularState& operator=(const ModularState& other) {
        if (this == &other) return *this;
        if (!other.renderer) {
            renderer.reset();
        } else if (renderer) {
            *renderer = *other.renderer;
        } else {
            renderer = std::make_unique<modular::Renderer>(*other.renderer);
        }
        return *this;
    }
    ModularState(ModularState&&) noexcept = default;
    ModularState& operator=(ModularState&&) noexcept = default;
    void reset() noexcept {
        if (renderer) renderer->reset();
    }
};

using FxState = std::variant<std::monostate, Synthesizer, DrumRack, EnvelopeFollower, Filter, Gain,
                             Saturation, Reverb, Equalizer, Compressor, Delay, Limiter, StereoWidth,
                             Lfo, Macro, ModularState, MasteringProcessor>;
template <class Node>
void resetNodeIfPresent(FxState& state) noexcept {
    if (auto* node = std::get_if<Node>(&state)) node->reset();
}

template <class Node>
void copyNodeStateIfPresent(FxState& destination, const FxState& source) noexcept {
    auto* target = std::get_if<Node>(&destination);
    const auto* from = std::get_if<Node>(&source);
    if (target == nullptr || from == nullptr) return;
    if constexpr (std::is_same_v<Node, ModularState>) {
        if (target->renderer && from->renderer) *target->renderer = *from->renderer;
    } else {
        target->copy_state_from(*from);
    }
}

enum class RuntimeKind : std::uint8_t {
    synth, modular, sampler, drums, envelope, filter, gain, saturation, reverb,
    equalizer, compressor, delay, limiter, stereoWidth, lfo, macro, mastering
};

enum class ParamKind : std::uint8_t { synth, modular, effect, sampler };

enum class ModulationMap : std::uint8_t { linear, octave, bipolarLinear };

struct RuntimeDevice {
    std::string id;
    std::string kindName;
    RuntimeKind kind{};
    std::size_t track{};
    std::uint64_t seed{};
    FxState state;
    std::vector<std::uint32_t> parameters;
    std::vector<std::uint32_t> sampleParameters;
    std::vector<std::uint32_t> activeSmoothParameters;
    std::vector<std::size_t> laneTargetTracks; // lane 0 is device chain; lanes 1+ route to buses
    std::vector<std::uint8_t> soloLaneOutputPath;
    std::vector<Stereo> laneOutput;
    std::vector<std::uint32_t> globalSourceIds;
    std::vector<float> globalSourceValues;
    std::vector<std::vector<float>> wavetableSamples;
    std::vector<SynthWavetableLevel> wavetableLevels;
    std::uint8_t modularVoiceLimit{};
    std::vector<modular::MidiEvent> modularEvents;
    MasteringSettings masteringSettings{};
    std::uint8_t modularReplayCount{};
    std::uint8_t modularReleaseCount{};
    bool masteringSettingsDirty{};
    bool masteringBypass{};
    float modularLevel{1.0F};
    std::size_t publishedSourceOffset{};
    std::size_t tapIndex{};
    std::size_t dryTapIndex{};
    std::size_t chainPosition{};
    std::string sidechainTrackId;
    std::size_t sidechainTrack{kInvalid};
    bool hasSidechain{};
    bool sidechainPreFader{true};
    float latestOutput{};
    std::vector<SynthVoiceInfo> probeVoiceCache;
    std::vector<std::uint32_t> probeVoiceCacheOffset;
    bool probeTapsEnabled{};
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
    std::uint32_t samplerParameter{};
    std::uint32_t modularParameter{};
    ParameterId effectParameter{};
    double defaultValue{};
    double initialValue{};
    double minimum{};
    double maximum{1.0};
    double smoothingMs{};
    double smoothingCoefficient{};
    double smoothedBaseValue{std::numeric_limits<double>::quiet_NaN()};
    double manualReleaseOffset{std::numeric_limits<double>::quiet_NaN()};
    double smoothedValue{std::numeric_limits<double>::quiet_NaN()};
    bool readOnly{};
    bool freezeLocked{};
    bool sampleDriven{};
    bool smoothingActive{};
    bool manualReleaseSmoothing{};
    std::size_t legacyParentIndex{kInvalid};
    std::vector<std::uint32_t> legacyChildren;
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
    std::size_t sourcePortIndex{};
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
    bool soloAudioPath{true};
};

struct ChannelControlState {
    static constexpr std::size_t kPitchBendIndex = 128;
    std::array<std::array<std::uint16_t, 129>, 16> values{};
    std::array<std::array<bool, 129>, 16> active{};
};
struct LoopControlChannel {
    std::size_t track{};
    std::uint8_t channel{};
};
[[nodiscard]] bool hasActiveChannelControls(const ChannelControlState& state) noexcept {
    for (const auto& channel : state.active)
        if (std::any_of(channel.begin(), channel.end(), [](bool active) { return active; })) return true;
    return false;
}


struct RuntimeTrack {
    Track model;
    double baseFaderDb{};
    double faderTargetDb{};
    double smoothedFaderDb{};
    double faderSmoothingCoefficient{};
    std::uint64_t faderLastReleaseOrder{};
    EngineTrackExecutionStats stats;
    bool freezeLocked{};
    const Stereo* frozenPcm{};
    std::uint64_t frozenFrames{};
    std::uint64_t frozenNext{};
    std::vector<std::size_t> devices;
    std::vector<std::size_t> clips;
    std::vector<Route> sends;
    std::size_t outputTrack{kInvalid};
    bool soloOutputPath{true};
    bool master{};
    bool soloPath{true};
    bool mutedByOption{};
    std::size_t tapIndex{};
    std::size_t dryTapIndex{};
    std::size_t preTapIndex{};
    bool hasModularInstrument{};
    std::uint16_t modularScheduledBurst{};
    std::uint16_t modularInternalCapacity{};
    std::array<bool, 16> performanceSustain{};
    ChannelControlState arrangementControls{};
    ChannelControlState performanceControls{};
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
    std::vector<PlaybackWindow> masked;
};

enum class ScheduledKind : std::uint8_t {
    noteOff, noteOn, noteExpression, controlChange, pitchBend
};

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
    std::uint8_t channel{};
    std::uint64_t stableOrder{};
    double pitchCents{};
    float pressure{};
    float timbre{};
    std::uint64_t deterministicSeed{};
    std::uint8_t controller{};
    std::uint16_t value{};
};


struct TapStorage {
    std::string id;
    std::vector<Stereo> samples;
};

enum class ProbeSourceKind : std::uint8_t { tap, voice, envelopeOut, gainReduction };
enum class VoiceProbeField : std::uint8_t {
    oscillator1, oscillator2, sub, filterInput, filterOutput, voiceOutput,
    envelope1, envelope2, outputPeak, midiNote, frequencyHz, targetFrequencyHz,
    oscillator1Phase, oscillator2Phase, subPhase, voiceLfo1Phase, voiceLfo2Phase,
    modulationContribution
};
struct ProbeSourceResolution {
    ProbeValueKind valueKind{ProbeValueKind::stereo};
    ProbeSourceKind sourceKind{ProbeSourceKind::tap};
    std::size_t deviceIndex{kInvalid};
    std::size_t tapIndex{kInvalid};
    std::uint32_t voiceIndex{};
    std::uint32_t voiceSubIndex{};
    VoiceProbeField voiceField{VoiceProbeField::oscillator1};
};
struct RuntimeProbe {
    std::string id;
    ProbeValueKind valueKind{ProbeValueKind::stereo};
    ProbeSourceKind sourceKind{ProbeSourceKind::tap};
    std::size_t deviceIndex{kInvalid};
    std::size_t tapIndex{kInvalid};
    std::uint32_t voiceIndex{};
    std::uint32_t voiceSubIndex{};
    VoiceProbeField voiceField{VoiceProbeField::oscillator1};
    std::vector<ProbeSample> samples;
    std::atomic<bool> subscribed{};
    bool captureThisBlock{};
    bool lastBlockCaptured{};
    std::uint32_t frameCount{};
    std::uint64_t firstTimelineFrame{};
    std::uint64_t firstMonotonicFrame{};
    std::uint64_t blockSequence{};
    std::uint64_t droppedFrames{};
    std::uint64_t lastReadSequence{};
    std::uint32_t lastCapturedFrames{};
};

struct LiveEvent {
    std::uint64_t frame{};
    std::uint64_t order{};
    std::uint64_t generation{};
    std::uint32_t parameter{};
    double value{};
    bool releaseOverride{};
    bool setBaseValue{};
    bool trackFader{};
};
struct QueuedPerformanceEvent {
    PerformanceEvent event{};
    std::uint32_t inputOrder{};
};
struct LivePerformanceVoice {
    std::size_t track{};
    std::uint64_t token{};
    std::uint8_t channel{};
    std::uint8_t pitch{};
    float velocity{};
    bool releasePending{};
    bool active{true};
};


#include "pdc.hpp"
[[nodiscard]] bool isFinite(double value) noexcept { return std::isfinite(value); }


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
    struct LiveTransferDevicePair {
        std::size_t source{kInvalid};
        std::size_t target{kInvalid};
    };
    struct LiveTransferTrackPlan {
        std::size_t sourceTrack{kInvalid};
        std::size_t targetTrack{kInvalid};
        std::uint8_t sourceFlags{};
        bool smallStateCompatible{};
        bool channelControlsCompatible{};
        bool hasUntransferableInstrument{};
        std::size_t sourceSmallStateDeviceCount{};
        std::vector<std::size_t> sourceSynthDevices;
        std::vector<LiveTransferDevicePair> smallStatePairs;
    };
    struct LiveTransferPlan {
        std::uint64_t sourceGraphIdentity{};
        std::uint32_t sourceSampleRate{};
        std::uint64_t sourceSeed{};
        std::uint64_t appliedSourceFrame{};
        bool prepared{};
        bool applied{};
        std::vector<std::size_t> sourceTrackToTarget;
        std::vector<std::size_t> sourceDeviceToTarget;
        std::vector<LiveTransferTrackPlan> tracks;
    };
    Impl();
    ~Impl();
    std::uint64_t graphIdentity{};
    EngineConfig config;
    Project project;
    EngineCompileOptions options;
    std::vector<std::string> soloIds;
    std::vector<std::string> mutedIds;
    std::vector<std::string> ignoreFrozenProgramEndTrackIds;
    std::vector<std::string> assetIds;
    std::vector<AudioAssetView> assetViews;
    std::map<std::string, AudioAssetView, std::less<>> assets;
    std::set<std::string, std::less<>> frozenDevices;
    std::uint64_t frozenProgramEnd{};
    bool hasFreezeBindings{};
    std::unique_ptr<const TimelineClock> clock;
    std::vector<RuntimeTrack> tracks;
    std::vector<RuntimeDevice> devices;
    std::vector<std::uint8_t> trackTransferFlags;
    std::vector<RuntimeParameter> parameters;
    std::vector<ModulationRuntime> modulations;
    std::vector<RuntimeClip> clips;
    std::vector<ScheduledEvent> events;
    std::vector<ScheduledNote> scheduledNotes;
    std::vector<ScheduledMidiControl> scheduledMidiControls;

    std::vector<std::size_t> eventOrder;
    std::vector<std::size_t> topoOrder;
    std::vector<TapStorage> taps;
    std::map<std::string, std::uint32_t, std::less<>> tapLookup;
    std::vector<std::string> probeSourceIds;
    std::vector<std::unique_ptr<RuntimeProbe>> probes;
    std::map<std::string, std::uint32_t, std::less<>> probeLookup;
    std::vector<std::vector<std::uint32_t>> probesByDevice;
    std::vector<std::uint32_t> activeProbeIndices;
    bool probeCaptureBlock{};
    std::map<std::string, std::map<std::string, std::uint32_t, std::less<>>, std::less<>> parameterLookup;
    std::vector<std::size_t> masterTracks;
    std::vector<Stereo> accum;
    std::vector<Stereo> sidechainAccum;
    std::vector<Stereo> preFader;
    std::vector<Stereo> postFader;
    std::vector<std::atomic<float>> publishedTargets;
    std::vector<std::atomic<float>> publishedBases;
    std::vector<std::atomic<float>> publishedModulation;
    std::vector<std::atomic<float>> publishedModulationSources;
    std::size_t modulationSourceCount{};
    std::vector<float> seekLeft;
    std::vector<float> seekRight;
    std::size_t masterTapIndex{kInvalid};
    std::vector<LiveEvent> controlQueue;
    std::vector<LiveEvent> pendingControls;
    std::vector<QueuedPerformanceEvent> performanceEvents;
    std::vector<LivePerformanceVoice> livePerformanceVoices;
    LiveTransferPlan liveTransferPlan;
    std::atomic<std::uint64_t> droppedPerformanceStarts{};
    std::size_t performanceEventCount{};
    std::size_t performanceEventCursor{};
    std::size_t pendingControlCount{};
    std::vector<EngineFault> faultQueue;
    std::atomic<std::uint64_t> faultWrite{};
    std::atomic<std::uint64_t> faultRead{};
    std::atomic<std::uint64_t> droppedFaults{};
    std::atomic<std::uint64_t> controlWrite{};
    std::atomic<std::uint64_t> controlRead{};
    std::atomic<std::uint64_t> liveGeneration{1};
    std::atomic<std::uint64_t> publishedTimeline{};
    std::atomic<std::uint64_t> publishedMonotonic{};
    std::uint64_t timelineFrame{};
    std::uint64_t monotonicFrame{};
    double currentBpm{120.0};
    long double currentQuarterPosition{};
    long double monitorQuarterPosition{};
    bool monitorClockActive{};
    std::uint64_t stableEventOrder{};
    std::size_t eventCursor{};
    std::uint32_t lastTapFrames{};
    std::uint32_t currentProbeBlockFrames{};
    std::size_t masterTrack{kInvalid};
    bool hasSolo{};
    bool loopActive{};
    bool stopped{};
    LoopRegion loop{};
    std::unique_ptr<Impl> loopCheckpoint;
    std::vector<ChannelControlState> loopArrangementControls;
    std::vector<LoopControlChannel> loopArrangementChangedChannels;
    std::uint64_t baseRevision{};
    std::uint64_t loopCheckpointBaseRevision{};
    bool preparingCheckpoint{};
    std::optional<std::uint64_t> exclusiveEnd;
    std::unique_ptr<PdcPlan> pdc;
    RuntimeTrack* midiTarget{};
    RuntimeTrack& midiTrack(std::size_t track) noexcept {
        return midiTarget ? *midiTarget : tracks[track];
    }
    bool buildPdc(std::string& error);
    void resetPdc() noexcept;
    void beginTick(std::uint32_t offset, bool monitor) noexcept;
    void finishTick(Stereo& sample, std::uint32_t offset) noexcept;
    void processPdcRange(float* left, float* right, std::uint32_t frames,
                         bool advance, bool monitor) noexcept;
    void stageMidi(std::size_t device, const PdcTag& tag) noexcept;
    void stageBoundary(std::size_t device, const PdcTag& tag) noexcept;
    void copyDeviceState(std::size_t index, const FxState& source) noexcept;
    void dispatchEvent(const ScheduledEvent& event) noexcept;
    Stereo mixInputs(const std::vector<PdcInput>& inputs, std::uint32_t arrival) const noexcept;
    Stereo alignedDetector(std::size_t device) const noexcept;
    Stereo alignedLimiter(std::size_t device, Stereo input) noexcept;

    [[nodiscard]] static std::unique_ptr<Impl> create(const Project& source,
                                                      EngineConfig requested,
                                                      const EngineCompileOptions& requestedOptions,
                                                      std::string& error,
                                                      bool checkpointBuild = false);
    [[nodiscard]] bool build(std::string& error);
    [[nodiscard]] bool buildDevices(std::string& error);
    [[nodiscard]] bool buildSamplerDevice(
        RuntimeDevice& runtime, const Device& model,
        const std::map<std::string, std::size_t, std::less<>>& trackIndex,
        std::string& error);
    [[nodiscard]] bool buildWavetables(RuntimeDevice& runtime, const Device& model,
                                       std::string& error);
    void rebindWavetables(RuntimeDevice& runtime) noexcept;
    [[nodiscard]] bool buildParameters(std::string& error);
    [[nodiscard]] bool buildRoutes(std::string& error);
    [[nodiscard]] bool buildEventsAndClips(std::string& error);
    [[nodiscard]] bool prepareModularEventBuffers(std::string& error);
    [[nodiscard]] bool buildAutomationAndModulation(std::string& error);
    [[nodiscard]] bool sortGraph(std::string& error);
    [[nodiscard]] bool buildTaps(std::string& error);
    [[nodiscard]] bool buildProbes(std::string& error);
    void buildTransferEligibility();
    [[nodiscard]] bool resolveProbeSource(std::string_view sourceId,
                                          ProbeSourceResolution& result) const noexcept;
    template<bool Aligned>
    void processSample(Stereo& output, std::uint32_t blockOffset, bool monitorOnly) noexcept;
    void beginProbeBlock(std::uint32_t frames, bool capture) noexcept;
    void captureProbeSamples(std::uint32_t blockOffset) noexcept;
    void stop(bool preserveEffectTails) noexcept;
    void processRange(float* left, float* right, std::uint32_t frames,
                      bool loopEnabled, bool advanceOutputFrame, bool monitorOnly = false) noexcept;
    void renderDiscard(std::uint64_t frames, const std::stop_token& stopToken = {}) noexcept;
    void dispatchEvents() noexcept;
    void drainControlQueue() noexcept;
    void applyPendingControls() noexcept;
    [[nodiscard]] bool preparePerformanceEvents(std::span<const PerformanceEvent> events,
                                                std::uint32_t frames) noexcept;
    void applyPerformanceEventsAt(std::uint32_t blockOffset) noexcept;
    void handlePerformanceEvent(const PerformanceEvent& event) noexcept;
    void queueModularEvent(std::size_t device, modular::MidiEvent event) noexcept;
    void queueTrackModularEvent(std::size_t track, modular::MidiEvent event) noexcept;
    void syncMasteringSettings(std::size_t device) noexcept;
    void applyChannelControl(std::size_t track, std::uint8_t channel,
                             MidiControlKind kind, std::uint8_t controller,
                             std::uint16_t value, bool performanceSource,
                             bool externalReset = true) noexcept;
    void resetChannelControlBank(std::size_t track, bool performanceSource) noexcept;
    void restoreChannelControlBank(std::size_t track, bool performanceSource,
                                   const ChannelControlState& state) noexcept;
    void restoreLoopArrangementControlChannel(std::size_t track,
                                              std::uint8_t channel,
                                              const ChannelControlState& state) noexcept;
    void releasePerformanceVoice(std::size_t index, bool modularAlreadyReleased = false,
                                bool boundModularRelease = false) noexcept;
    void releasePerformanceToken(std::size_t track, std::uint64_t token,
                                std::uint8_t channel) noexcept;
    [[nodiscard]] bool releaseLivePerformanceForTrack(std::size_t track) noexcept;
    [[nodiscard]] bool hasLivePerformanceForTrack(std::size_t track) const noexcept;
    [[nodiscard]] EnginePerformanceStateMetadata performanceStateMetadata() const;
    [[nodiscard]] bool prepareLivePerformanceTransferFrom(
        const EnginePerformanceStateMetadata& source);
    [[nodiscard]] bool canApplyLivePerformanceTransferFrom(const Impl& source) const noexcept;
    [[nodiscard]] bool applyLivePerformanceTransferFrom(const Impl& source) noexcept;
    void replayLivePerformanceVoices() noexcept;
    bool performanceCompactionPending{};
    void compactPerformanceVoices() noexcept;
    void updateParameter(std::size_t parameterIndex, std::uint64_t atFrame) noexcept;
    void activateSmoothing(std::size_t parameterIndex) noexcept;
    [[nodiscard]] double automationValue(const RuntimeParameter& parameter, std::uint64_t atFrame) const noexcept;
    [[nodiscard]] double clampParameter(const RuntimeParameter& parameter, double value) const noexcept;
    [[nodiscard]] bool applyParameter(std::size_t parameterIndex, double value) noexcept;
    [[nodiscard]] Stereo processEffect(std::size_t deviceIndex, Stereo input,
                                       const Stereo* sidechain) noexcept;
    [[nodiscard]] Stereo sidechainFor(std::size_t deviceIndex) const noexcept;
    [[nodiscard]] Stereo readClip(const RuntimeClip& clip, std::uint64_t frame) noexcept;
    [[nodiscard]] Stereo faderPan(const RuntimeTrack& track, Stereo input) const noexcept;
    [[nodiscard]] bool resetState(bool keepInput = false) noexcept;
    [[nodiscard]] bool replayTo(std::uint64_t target, bool keepInput = false,
                                const std::stop_token& stopToken = {}) noexcept;
    [[nodiscard]] bool replayFromLoopCheckpointTo(
        std::uint64_t target, const std::stop_token& stopToken) noexcept;
    [[nodiscard]] bool prepareLoopControlState(LoopRegion requested) noexcept;
    [[nodiscard]] bool prepareCheckpoint(LoopRegion requested,
                                          const std::stop_token& stopToken) noexcept;
    void restoreCheckpoint() noexcept;
    void copyRuntimeStateFrom(const Impl& source) noexcept;
    void publishParameter(std::size_t index, bool initial = false) noexcept;
    void publishModulationSources(std::size_t deviceIndex) noexcept;
    void pollDeviceFault(std::size_t deviceIndex) noexcept;
    void pushFault(std::size_t deviceIndex, std::uint8_t code) noexcept;
};

Engine::Impl::Impl() : graphIdentity(recordGraphCreated()) {}
Engine::Impl::~Impl() { recordGraphDestroyed(); }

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
        const bool smallState = sourceDevice.model.kind == "filter" ||
                                sourceDevice.model.kind == "envelope";
        if (synth) trackPlan.sourceSynthDevices.push_back(sourceDevice.deviceIndex);
        if (smallState) ++trackPlan.sourceSmallStateDeviceCount;
        else if (sourceDevice.model.kind == "modular" ||
                 sourceDevice.model.kind == "sampler" || sourceDevice.model.kind == "drums")
            trackPlan.hasUntransferableInstrument = true;

        if (!synth && !(smallState && trackPlan.smallStateCompatible)) continue;
        const std::size_t targetTrack = plan.sourceTrackToTarget[sourceDevice.trackIndex];
        if (targetTrack == kInvalid) continue;
        std::size_t targetDeviceIndex = kInvalid;
        for (std::size_t index = 0; index < devices.size(); ++index) {
            if (devices[index].id == sourceDevice.model.id && devices[index].track == targetTrack &&
                ((synth && devices[index].kind == RuntimeKind::synth) ||
                 (sourceDevice.model.kind == "filter" && devices[index].kind == RuntimeKind::filter) ||
                 (sourceDevice.model.kind == "envelope" && devices[index].kind == RuntimeKind::envelope))) {
                targetDeviceIndex = index;
                break;
            }
        }
        if (targetDeviceIndex == kInvalid) continue;
        const auto targetModel = std::find_if(project.devices.begin(), project.devices.end(),
            [&](const Device& device) { return device.id == sourceDevice.model.id; });
        if (targetModel == project.devices.end() ||
            !sameDeviceModel(sourceDevice.model, *targetModel) ||
            !assetsMatch(sourceDevice, *targetModel)) continue;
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
        ++activeTokenCount;
        if (voice.track >= plan.tracks.size() ||
            plan.sourceTrackToTarget[voice.track] == kInvalid) return false;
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
        for (const std::size_t sourceDevice : trackPlan.sourceSynthDevices)
            if (sourceDevice >= plan.sourceDeviceToTarget.size() ||
                plan.sourceDeviceToTarget[sourceDevice] == kInvalid) return false;
    }

    for (const LiveTransferTrackPlan& trackPlan : plan.tracks) {
        if (trackPlan.targetTrack == kInvalid) continue; // Unmapped release-only tails may be discarded.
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
        if (trackPlan.targetTrack == kInvalid) continue;
        const std::size_t sourceTrackIndex = trackPlan.sourceTrack;
        const RuntimeTrack& sourceTrack = source.tracks[sourceTrackIndex];
        tracks[trackPlan.targetTrack].smoothedFaderDb = sourceTrack.smoothedFaderDb;
        const bool sustainDown = std::any_of(sourceTrack.performanceSustain.begin(),
            sourceTrack.performanceSustain.end(), [](bool down) { return down; });
        const bool hasActiveToken = trackHasActiveToken(sourceTrackIndex);
        bool hasPerformanceVoice = false;
        for (const std::size_t sourceDeviceIndex : trackPlan.sourceSynthDevices) {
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
            const std::size_t targetDeviceIndex = plan.sourceDeviceToTarget[sourceDeviceIndex];
            if (targetDeviceIndex == kInvalid) continue;
            const auto* sourceSynthNode = std::get_if<Synthesizer>(&sourceDevice.state);
            auto* targetSynthNode = std::get_if<Synthesizer>(&devices[targetDeviceIndex].state);
            if (sourceSynthNode != nullptr && targetSynthNode != nullptr)
                (void)targetSynthNode->copy_performance_voices_from(
                    *sourceSynthNode, kPerformanceTokenBit, kPerformanceTokenBit);
        }
        if (trackPlan.channelControlsCompatible &&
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
        if (targetTrackIndex == kInvalid) continue;
        tracks[targetTrackIndex].performanceSustain =
            source.tracks[sourceTrackIndex].performanceSustain;
    }
    livePerformanceVoices.clear();
    for (const LivePerformanceVoice& voice : source.livePerformanceVoices) {
        if (!voice.active) continue;
        const std::size_t targetTrack = plan.sourceTrackToTarget[voice.track];
        livePerformanceVoices.push_back({targetTrack, voice.token, voice.channel, voice.pitch,
                                         voice.velocity, voice.releasePending, true});
    }
    performanceCompactionPending = false;
    plan.applied = true;
    plan.appliedSourceFrame = sourceFrame;
    return true;
}


bool Engine::Impl::build(std::string& error) {
    if (!buildDevices(error) || !buildParameters(error) || !buildRoutes(error) ||
        !buildEventsAndClips(error) || !prepareModularEventBuffers(error) ||
        !buildAutomationAndModulation(error) || !sortGraph(error) ||
        !buildTaps(error) || !buildProbes(error)) {
        return false;
    }
    for (std::size_t index = 0; index < devices.size(); ++index)
        if (devices[index].kind == RuntimeKind::mastering) syncMasteringSettings(index);
    buildTransferEligibility();
    for (auto& track : tracks)
        track.stats.activeDevices = static_cast<std::uint32_t>(track.devices.size());
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        RuntimeParameter& parameter = parameters[index];
        parameter.freezeLocked = tracks[devices[parameter.device].track].freezeLocked;
        parameter.sampleDriven = !parameter.automation.empty() || !parameter.modulations.empty() ||
                                 parameter.legacyParentIndex != kInvalid;
        if (parameter.sampleDriven) devices[parameter.device].sampleParameters.push_back(
            static_cast<std::uint32_t>(index));
    }
    for (RuntimeDevice& device : devices) {
        device.activeSmoothParameters.reserve(device.parameters.size());
    }
    if (pdc && !buildPdc(error)) return false;
    if (taps.size() > (128U << 20U) / sizeof(Stereo) / config.maxFrames) {
        error = "engine tap block storage exceeds 128 MiB limit";
        return false;
    }
    accum.resize(tracks.size());
    sidechainAccum.resize(tracks.size());
    preFader.resize(tracks.size());
    postFader.resize(tracks.size());
    publishedTargets = std::vector<std::atomic<float>>(parameters.size());
    publishedBases = std::vector<std::atomic<float>>(parameters.size());
    publishedModulation = std::vector<std::atomic<float>>(devices.size());
    publishedModulationSources = std::vector<std::atomic<float>>(modulationSourceCount);
    for (std::size_t index = 0; index < parameters.size(); ++index) publishParameter(index, true);
    controlQueue.resize(config.controlEventCapacity);
    pendingControls.resize(static_cast<std::size_t>(config.controlEventCapacity) * 2U);
    seekLeft.resize(config.maxFrames);
    seekRight.resize(config.maxFrames);
    for (auto& tap : taps) tap.samples.resize(config.maxFrames);
    return true;
}

bool Engine::Impl::buildWavetables(RuntimeDevice& runtime, const Device& model,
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
    constexpr std::uint64_t kMinimumCycleFrames = 8;
    constexpr std::uint64_t kMaximumCycleFrames = 262'144;
    runtime.wavetableSamples.resize(model.assetIds.size());
    runtime.wavetableLevels.resize(model.assetIds.size());
    for (std::size_t slot = 0; slot < model.assetIds.size(); ++slot) {
        const std::string& assetId = model.assetIds[slot];
        const auto found = assets.find(assetId);
        if (found == assets.end()) {
            error = "synth wavetable has no decoded asset view: " + model.id + "/" + assetId;
            return false;
        }
        const AudioAssetView& view = found->second;
        if (view.samples == nullptr || view.frames < kMinimumCycleFrames ||
            view.frames > kMaximumCycleFrames) {
            error = "synth wavetable cycle must contain 8..262144 decoded frames: " + model.id + "/" + assetId;
            return false;
        }
        std::vector<float>& mono = runtime.wavetableSamples[slot];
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
        runtime.wavetableLevels[slot] = {
            std::span<const float>(mono.data(), mono.size()),
            static_cast<std::uint32_t>(view.frames / 2U)};
    }
    rebindWavetables(runtime);
    return true;
}

void Engine::Impl::rebindWavetables(RuntimeDevice& runtime) noexcept {
    if (runtime.kind != RuntimeKind::synth || runtime.wavetableLevels.empty()) return;
    auto* synth = std::get_if<Synthesizer>(&runtime.state);
    if (synth == nullptr) return;
    for (std::size_t slot = 0; slot < runtime.wavetableLevels.size(); ++slot) {
        const SynthWavetableView view{
            std::span<const SynthWavetableLevel>(&runtime.wavetableLevels[slot], 1)};
        (void)synth->bind_wavetable(static_cast<std::uint8_t>(slot), view);
    }
}

bool Engine::Impl::buildSamplerDevice(
    RuntimeDevice& runtime, const Device& model,
    const std::map<std::string, std::size_t, std::less<>>& trackIndex,
    std::string& error) {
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
            const auto target = trackIndex.find(pad.outputTrackId);
            if (target == trackIndex.end() || tracks[target->second].model.kind != TrackKind::bus) {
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
        runtime.laneTargetTracks.push_back(trackIndex.at(lane));
    }
    runtime.laneOutput.assign(runtime.laneTargetTracks.size(), Stereo{});
    runtime.soloLaneOutputPath.assign(runtime.laneTargetTracks.size(), 1U);

    DrumRack rack{SamplerConfig{config.sampleRate, 16}};
    rack.setChromatic(model.kind == "sampler");
    if (!rack.prepare(SamplerConfig{config.sampleRate, 16})) {
        error = "failed to prepare sampler device: " + model.id;
        return false;
    }
    for (std::size_t index = 0; index < orderedPads.size(); ++index) {
        const SamplePad& pad = *orderedPads[index];
        const auto asset = assets.find(pad.assetId);
        if (asset == assets.end()) {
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
        track.baseFaderDb = modelTrack.faderDb;
        track.faderTargetDb = std::clamp(track.baseFaderDb, -120.0, 120.0);
        track.smoothedFaderDb = track.faderTargetDb;
        track.faderSmoothingCoefficient =
            1.0 - std::exp(-1.0 / (0.005 * config.sampleRate));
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
    std::map<std::string, std::vector<std::string>, std::less<>> externalByTrack;
    for (const RuntimeTrack& track : tracks) {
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
    for (auto& track : tracks) {
        if (!track.model.preFaderFreeze) continue;
        hasFreezeBindings = true;
        const auto& binding = *track.model.preFaderFreeze;
        const auto status = checkFreezeBinding(project, track.model.id, binding);
        if (!status.current || binding.algorithmVersion != 1) {
            const std::string details = externalDetails(track.model.id);
            const std::string reason = status.current ? "unsupported algorithm version" : status.reason;
            error = details.empty()
                ? "invalid pre-fader freeze on " + track.model.id + ": " + reason
                : "invalid frozen source for " + details + ": " + reason;
            return false;
        }
        const auto view = assets.find(binding.assetId);
        if (view == assets.end() || !view->second.samples ||
            view->second.sampleRate != binding.sampleRate ||
            view->second.frames != binding.programEndFrame + binding.tailFrames) {
            const std::string details = externalDetails(track.model.id);
            error = details.empty()
                ? "missing or incompatible frozen PCM: " + track.model.id + "/" + binding.assetId
                : "missing or incompatible frozen PCM for " + details + ": " + binding.assetId;
            return false;
        }
        for (const auto& id : status.sourceTrackIds) {
            auto& dependency = tracks[trackIndex.at(id)];
            dependency.freezeLocked = true;
            if (!options.renderOriginalSources && id != track.model.id && dependency.mutedByOption) {
                error = "muting frozen input " + id + " requires rendering original sources";
                return false;
            }
        }
        if (options.renderOriginalSources) continue;
        if (config.sampleRate != binding.sampleRate || config.seed != binding.seed) {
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
            ignoreFrozenProgramEndTrackIds.begin(),
            ignoreFrozenProgramEndTrackIds.end(), track.model.id) !=
            ignoreFrozenProgramEndTrackIds.end();
        if (!ignoreProgramEnd)
            frozenProgramEnd = std::max(frozenProgramEnd, binding.programEndFrame);
        frozenDevices.insert(track.model.deviceIds.begin(), track.model.deviceIds.end());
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
            if (found == trackIndex.end() || !tracks[found->second].stats.frozen)
                hasUnfrozen = true;
        }
        if (options.externalDevicePolicy == ExternalDevicePolicy::rejectUnresolved) {
            error = "unresolved external device(s): " + affected +
                "; choose validated frozen sources explicitly or cancel";
            return false;
        }
        if (options.renderOriginalSources) {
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
    devices.reserve(project.devices.size() - std::min(project.devices.size(), frozenDevices.size()));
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
                const std::uint64_t seed = model.seed != 0 ? model.seed : mix64(config.seed ^ hashString(model.id));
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
                    modular::compile(graph, {config.sampleRate, 1, 16, seed});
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
                const std::uint64_t seed = model.seed != 0 ? model.seed : mix64(config.seed ^ hashString(model.id));
                runtime.seed = seed;
                Synthesizer synth{SynthConfig{config.sampleRate, 16, seed}};
                synth.set_legacy_bipolar_modulation(model.algorithmVersion == 1);
                runtime.state.emplace<Synthesizer>(std::move(synth));
                if (!buildWavetables(runtime, model, error)) return false;
                known = true;
            } else if (model.kind == "sampler" || model.kind == "drums") {
                runtime.kind = model.kind == "sampler" ? RuntimeKind::sampler : RuntimeKind::drums;
                if (!buildSamplerDevice(runtime, model, trackIndex, error)) return false;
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
                            const auto configured = model.parameters.find("lookahead_frames");
                            const double frames = configured == model.parameters.end() ? 0.0 : configured->second;
                            if (!isFinite(frames) || frames < 0 || frames > 2048 || frames != std::floor(frames)) {
                                error = "invalid limiter lookahead_frames on " + model.id;
                                return false;
                            }
                            const auto delay = static_cast<std::uint32_t>(frames);
                            if (delay) {
                                if (!pdc) pdc = std::make_unique<PdcPlan>();
                                // BufferedFrame + a power-of-two peak tree (<4 floats per slot).
                                pdc->budget.charge(delay + 1, 32);
                            }
                            if (!node.prepare(config.sampleRate, delay)) {
                                error = "cannot prepare limiter lookahead on " + model.id;
                                return false;
                            }
                            runtime.state.emplace<Limiter>(std::move(node));
                            break;
                        }
                        case EffectKind::stereo_width: {
                            runtime.kind = RuntimeKind::stereoWidth;
                            StereoWidth node;
                            node.prepare(config.sampleRate);
                            runtime.state.emplace<StereoWidth>(node);
                            break;
                        }
                        case EffectKind::lfo: {
                            runtime.kind = RuntimeKind::lfo;
                            Lfo node;
                            node.prepare(config.sampleRate);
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
                            if (!node.prepare(config.sampleRate)) {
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
            runtime.publishedSourceOffset = modulationSourceCount;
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
            modulationSourceCount += runtime.globalSourceIds.size();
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
    auto configureSmoothing = [&](RuntimeParameter& parameter, const ParamSpec& spec) {
        if (!isFinite(spec.smoothingMs) || spec.smoothingMs < 0.0) return false;
        if (spec.valueType == ParamValueType::continuous && spec.smoothingMs > 0.0) {
            parameter.smoothingMs = spec.smoothingMs;
            parameter.smoothingCoefficient =
                std::exp(-1.0 / (config.sampleRate * spec.smoothingMs * 0.001));
        }
        parameter.smoothedValue = parameter.initialValue;
        return true;
    };
    for (std::size_t deviceIndex = 0; deviceIndex < devices.size(); ++deviceIndex) {
        RuntimeDevice& runtime = devices[deviceIndex];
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
                    initial = parameters[legacyParentIndex].initialValue;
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
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                parameters.push_back(std::move(parameter));
                if (legacyParentIndex != kInvalid)
                    parameters[legacyParentIndex].legacyChildren.push_back(parameterIndex);
                if (!applyParameter(parameterIndex, initial)) {
                    error = "invalid synth parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                parameters[parameterIndex].baseNow = initial;
                parameters[parameterIndex].targetNow = initial;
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
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                parameters.push_back(std::move(parameter));
                if (!applyParameter(parameterIndex, initial)) {
                    error = "invalid modular parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                parameters[parameterIndex].baseNow = initial;
                parameters[parameterIndex].targetNow = initial;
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
                const std::uint32_t parameterIndex = static_cast<std::uint32_t>(parameters.size());
                keyToIndex.emplace(spec.key, parameterIndex);
                runtime.parameters.push_back(parameterIndex);
                parameters.push_back(std::move(parameter));
                if (!applyParameter(parameterIndex, initial)) {
                    error = "invalid sampler parameter: " + model.id + "/" + spec.key;
                    return false;
                }
                parameters[parameterIndex].baseNow = initial;
                parameters[parameterIndex].targetNow = initial;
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
        }
        for (const auto& [key, value] : model.parameters) {
            (void)value;
            if (!keyToIndex.contains(key)) {
                error = "unknown " + model.kind + " parameter: " + model.id + "/" + key;
                return false;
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
            if (send.sidechain && source.model.kind == TrackKind::reference &&
                !options.includeReferenceTracks) {
                error = "excluded reference track cannot feed a sidechain: " + source.model.id;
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
            if (tracks[source->second].model.kind == TrackKind::reference &&
                !options.includeReferenceTracks) {
                error = "excluded reference track cannot be a sidechain source: " + device.sidechainTrackId;
                return false;
            }
            if (device.kind == RuntimeKind::mastering) {
                error = "mastering device " + device.id +
                        " does not support sidechain input; route its detector to a supported dynamics effect";
                return false;
            }
            if (device.kind == RuntimeKind::modular) {
                error = "modular instrument " + device.id + " does not accept sidechain input";
                return false;
            }
            device.sidechainTrack = source->second;
            device.hasSidechain = true;
        }
    }
    for (const RuntimeTrack& source : tracks) {
        for (const Route& route : source.sends) {
            if (!route.sidechain) continue;
            bool supportedDetector = false;
            bool unsupportedM3Target = false;
            for (const std::size_t deviceIndex : tracks[route.target].devices) {
                RuntimeDevice& device = devices[deviceIndex];
                device.hasSidechain = true;
                supportedDetector = supportedDetector ||
                    device.kind == RuntimeKind::envelope || device.kind == RuntimeKind::filter ||
                    device.kind == RuntimeKind::gain || device.kind == RuntimeKind::compressor;
                unsupportedM3Target = unsupportedM3Target ||
                    device.kind == RuntimeKind::mastering || device.kind == RuntimeKind::modular;
            }
            if (unsupportedM3Target && !supportedDetector) {
                error = "sidechain route to track " + tracks[route.target].model.id +
                        " has no supported detector; mastering and modular devices do not accept sidechain input";
                return false;
            }
        }
    }

    // A solo keeps its own downstream path and only those incoming routes required
    // to build the selected track. Route flags avoid leaking a dependency's other
    // sends or sibling sampler lanes into the solo mix.
    if (soloIds.empty()) {
        for (const RuntimeTrack& track : tracks)
            if (track.model.solo) soloIds.push_back(track.model.id);
    }
    hasSolo = !soloIds.empty();
    for (RuntimeTrack& track : tracks) {
        track.soloPath = !hasSolo;
        track.soloOutputPath = !hasSolo;
        for (Route& route : track.sends) route.soloAudioPath = !hasSolo;
    }
    for (RuntimeDevice& device : devices)
        device.soloLaneOutputPath.assign(device.laneTargetTracks.size(), hasSolo ? 0U : 1U);

    if (hasSolo) {
        std::vector<std::uint8_t> backwardProcessed(tracks.size());
        std::vector<std::uint8_t> forwardProcessed(tracks.size());
        std::vector<std::size_t> backwardPending;
        std::vector<std::size_t> forwardPending;
        std::vector<std::size_t> relevantTracks;

        auto markRelevant = [&](std::size_t trackIndex) {
            if (!tracks[trackIndex].soloPath) {
                tracks[trackIndex].soloPath = true;
                relevantTracks.push_back(trackIndex);
            }
        };
        auto markDependency = [&](std::size_t trackIndex) {
            markRelevant(trackIndex);
            if (!backwardProcessed[trackIndex]) backwardPending.push_back(trackIndex);
        };
        for (const std::string& id : soloIds) {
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
            auto incoming = [&](std::size_t source) {
                markRelevant(source);
                if (!backwardProcessed[source]) backwardPending.push_back(source);
            };
            for (std::size_t source = 0; source < tracks.size(); ++source) {
                RuntimeTrack& track = tracks[source];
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
                    RuntimeDevice& device = devices[deviceIndex];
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
            RuntimeTrack& track = tracks[source];
            auto outgoing = [&](std::size_t target) {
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
                RuntimeDevice& device = devices[deviceIndex];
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
            for (const std::size_t deviceIndex : tracks[target].devices) {
                const RuntimeDevice& device = devices[deviceIndex];
                if (device.sidechainTrack != kInvalid) markDependency(device.sidechainTrack);
            }
            for (const RuntimeTrack& source : tracks) {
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
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (tracks[i].frozenPcm && forwardProcessed[i] && !backwardProcessed[i]) {
                error = "solo enters frozen sum " + tracks[i].model.id +
                    "; render original sources to isolate an upstream input";
                return false;
            }
        }
    }
    return true;
}

bool Engine::Impl::buildEventsAndClips(std::string& error) {
    events.clear();
    scheduledNotes.clear();
    scheduledMidiControls.clear();

    std::map<std::string, std::size_t, std::less<>> trackById;
    for (std::size_t index = 0; index < tracks.size(); ++index) trackById.emplace(tracks[index].model.id, index);
    std::map<std::string, const Pattern*, std::less<>> patternById;
    for (const Pattern& pattern : project.patterns) patternById.emplace(pattern.id, &pattern);
    std::map<std::string, AudioAssetView, std::less<>> assetById = assets;
    const std::uint32_t renderRate = clock->sample_rate();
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
        const bool frozen = tracks[trackIndex].stats.frozen;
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
                clip.absoluteFrameAnchor, project.sampleRate, renderRate);
            if (!scaledStart) {
                error = "absolute clip start frame cannot be represented at engine sample rate: " + clip.id;
                return false;
            }
            startFrame = *scaledStart;
            const auto scaledEnd = TimelineClock::scale_frame(projectEnd, project.sampleRate, renderRate);
            if (!scaledEnd) {
                error = "absolute clip end frame cannot be represented at engine sample rate: " + clip.id;
                return false;
            }
            endFrame = *scaledEnd;
        } else {
            startFrame = clock->frame_at(clip.start);
            endFrame = clock->frame_at(clip.start + clip.length);
        }
        if (endFrame <= startFrame) {
            error = "clip has empty or reversed interval: " + clip.id;
            return false;
        }
        if (audioAsset != nullptr) {
            const std::size_t clipIndex = clips.size();
            clips.push_back({trackIndex, audioAsset->samples, audioAsset->frames, audioAsset->sampleRate,
                             clip.sourceStartFrame, sourceEnd, startFrame, endFrame,
                             clip.gain, clip.loop, clip.id, projectClipPlaybackMasks(clip, renderRate)});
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
        const long double clipStart = clip.timebase == ClipTimebase::musical
            ? beatValueLong(clip.start)
            : clock->at_frame(startFrame).qn;
        const long double clipEndQuarter = clip.timebase == ClipTimebase::musical
            ? clipStart + beatValueLong(clip.length)
            : clock->at_frame(endFrame).qn;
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
                        std::uint64_t noteStartFrame = clock->frame_at_qn(noteStartQuarter);
                        std::uint64_t noteEndFrame = clock->frame_at_qn(noteEndQuarter);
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
                                ? clock->at_frame(noteStartFrame).qn : clipStart + localStart;
                            const long double endQuarter = clip.timebase == ClipTimebase::absolute
                                ? clock->at_frame(noteEndFrame).qn : clipStart + localEnd;
                            const std::string& trackId = tracks[trackIndex].model.id;
                            scheduledNotes.push_back({trackId, clip.id, pattern.id, note.id, repetition,
                                noteStartFrame, noteEndFrame, startQuarter, endQuarter, token, note.channel,
                                pitch, note.cents, noteVelocity});
                            // Preserve SMF schedule/token identity, but do not
                            // compile a single runtime voice event for this clip.
                            if (frozen) {
                                if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
                                continue;
                            }
                            events.push_back({noteStartFrame, ScheduledKind::noteOn, trackIndex, token,
                                pitch, static_cast<float>(noteVelocity), trackId, clip.id, note.id,
                                note.channel, order++, 0.0, 0.0F, 0.0F, deterministicSeed});
                            events.push_back({noteEndFrame, ScheduledKind::noteOff, trackIndex, token, 0,
                                0.0F, trackId, clip.id, note.id, note.channel, order++});
                            const long double elapsedAtStart = std::max(0.0L, localStart - rawStart);
                            const double startPitchCents = note.cents +
                                expressionValueAt(note.pitchExpression, elapsedAtStart);
                            const float startPressure = static_cast<float>(std::clamp(
                                expressionValueAt(note.pressureExpression, elapsedAtStart), 0.0, 1.0));
                            const float startTimbre = static_cast<float>(std::clamp(
                                expressionValueAt(note.timbreExpression, elapsedAtStart), 0.0, 1.0));
                            events.push_back({noteStartFrame, ScheduledKind::noteExpression, trackIndex, token,
                                pitch, 0.0F, trackId, clip.id, note.id, note.channel, order++,
                                startPitchCents, startPressure, startTimbre});
                            for (const long double offset : expressionOffsets) {
                                const long double localAt = rawStart + offset;
                                if (offset <= elapsedAtStart || offset >= noteLength ||
                                    localAt <= localStart || localAt >= localEnd) continue;
                                std::uint64_t expressionFrame{};
                                expressionFrame = clock->frame_at_qn(clipStart + localAt);
                                expressionFrame = std::max(expressionFrame, noteStartFrame);
                                if (expressionFrame >= noteEndFrame) continue;
                                const double pitchCents = note.cents + expressionValueAt(note.pitchExpression, offset);
                                const float pressure = static_cast<float>(std::clamp(
                                    expressionValueAt(note.pressureExpression, offset), 0.0, 1.0));
                                const float timbre = static_cast<float>(std::clamp(
                                    expressionValueAt(note.timbreExpression, offset), 0.0, 1.0));
                                events.push_back({expressionFrame, ScheduledKind::noteExpression, trackIndex, token,
                                    pitch, 0.0F, trackId, clip.id, note.id, note.channel, order++,
                                    pitchCents, pressure, timbre});
                            }
                        }
                    }
                }
                if (!clip.loop || repetition == std::numeric_limits<std::uint64_t>::max()) break;
            }
        }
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
            const std::uint64_t frame = clock->frame_at_qn(clipStart + localAt);
            return std::clamp(frame, startFrame, endFrame - 1U);
        };
        const auto addControl = [&](const MidiControlPoint& point, std::size_t sourceOrder,
                                    std::uint64_t repetition, long double sourceAt,
                                    long double localAt) {
            if (scheduledMidiControls.size() >= kMaxExpandedMidiControls ||
                expandedControls.size() >= kMaxExpandedMidiControls - scheduledMidiControls.size()) {
                error = "MIDI control expansion exceeds the realtime-safe schedule limit";
                return false;
            }
            const std::uint64_t frame = frameAtLocalControl(localAt);
            const long double quarter = clip.timebase == ClipTimebase::absolute
                ? clock->at_frame(frame).qn
                : clipStart + localAt;
            expandedControls.push_back({&point, sourceOrder, repetition, sourceAt, frame, quarter});
            return true;
        };
        for (std::size_t controlIndex = 0; controlIndex < pattern.midiControls.size(); ++controlIndex) {
            const MidiControlPoint& point = pattern.midiControls[controlIndex];
            const long double pointAt = beatValueLong(point.at);
            if (sourceOffset > pointAt) {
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
        const std::string& controlTrackId = tracks[trackIndex].model.id;
        for (const ExpandedControl& expanded : expandedControls) {
            const MidiControlPoint& point = *expanded.point;
            scheduledMidiControls.push_back({controlTrackId, expanded.frame, expanded.quarter,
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
            events.push_back(std::move(event));
        }
    }
    for (RuntimeTrack& track : tracks) {
        std::sort(track.clips.begin(), track.clips.end(), [&](std::size_t a, std::size_t b) {
            return clips[a].id < clips[b].id;
        });
    }
    std::stable_sort(events.begin(), events.end(), [](const ScheduledEvent& a, const ScheduledEvent& b) {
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
    std::stable_sort(scheduledNotes.begin(), scheduledNotes.end(), [](const ScheduledNote& a, const ScheduledNote& b) {
        if (a.startFrame != b.startFrame) return a.startFrame < b.startFrame;
        return std::tie(a.trackId, a.clipId, a.noteId, a.repetition) <
               std::tie(b.trackId, b.clipId, b.noteId, b.repetition);
    });
    std::stable_sort(scheduledMidiControls.begin(), scheduledMidiControls.end(),
        [](const ScheduledMidiControl& a, const ScheduledMidiControl& b) {
            return a.frame < b.frame;
        });
    return true;
}

bool Engine::Impl::prepareModularEventBuffers(std::string& error) {
    if (std::none_of(devices.begin(), devices.end(),
                     [](const RuntimeDevice& device) { return device.kind == RuntimeKind::modular; }))
        return true;

    std::vector<std::size_t> maximumBurst(tracks.size(), 0);
    std::vector<std::size_t> frameCounts(tracks.size(), 0);
    std::vector<std::size_t> touchedTracks;
    touchedTracks.reserve(tracks.size());
    std::vector<std::size_t> internalCapacity(tracks.size(), 0);
    for (const RuntimeDevice& device : devices) {
        if (device.kind != RuntimeKind::modular) continue;
        RuntimeTrack& track = tracks[device.track];
        track.hasModularInstrument = true;
        internalCapacity[device.track] = std::max(
            internalCapacity[device.track],
            3U * static_cast<std::size_t>(device.modularVoiceLimit) +
                4U * modular::kMaxChannels);
    }
    for (std::size_t begin = 0; begin < events.size();) {
        std::size_t end = begin + 1;
        while (end < events.size() && events[end].frame == events[begin].frame) ++end;
        touchedTracks.clear();
        for (std::size_t index = begin; index < end; ++index) {
            const std::size_t track = events[index].track;
            if (!tracks[track].hasModularInstrument) continue;
            if (frameCounts[track] == 0) touchedTracks.push_back(track);
            ++frameCounts[track];
        }
        for (const std::size_t track : touchedTracks) {
            maximumBurst[track] = std::max(maximumBurst[track], frameCounts[track]);
            frameCounts[track] = 0;
        }
        begin = end;
    }
    for (std::size_t track = 0; track < tracks.size(); ++track) {
        if (!tracks[track].hasModularInstrument) continue;
        const std::size_t burst = maximumBurst[track];
        const std::size_t internal = internalCapacity[track];
        const std::size_t performance = config.performanceEventCapacity;
        if (burst > modular::kMaxEventsPerBlock ||
            internal > modular::kMaxEventsPerBlock - burst ||
            performance > modular::kMaxEventsPerBlock - burst - internal) {
            error = "scheduled, live, and transport modular MIDI events exceed the fixed block bound on track " +
                    tracks[track].model.id;
            return false;
        }
        tracks[track].modularScheduledBurst = static_cast<std::uint16_t>(burst);
        tracks[track].modularInternalCapacity = static_cast<std::uint16_t>(internal);
    }
    for (RuntimeDevice& device : devices) {
        if (device.kind != RuntimeKind::modular) continue;
        const std::size_t capacity = maximumBurst[device.track] +
            config.performanceEventCapacity + internalCapacity[device.track];
        device.modularEvents.reserve(capacity);
    }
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
        if (frozenDevices.contains(automation.target.deviceId)) continue;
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
        target.legacyParentIndex = kInvalid;
        if (automation.interpolation != "linear" && automation.interpolation != "cubic" &&
            automation.interpolation != "step" && automation.interpolation != "hold") {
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
            target.automation.push_back({clock->frame_at(point.at), point.value});
        }
        std::stable_sort(target.automation.begin(), target.automation.end(),
            [](const AutomationValue& a, const AutomationValue& b) { return a.frame < b.frame; });
    }
    std::map<std::string, std::size_t, std::less<>> deviceById;
    for (std::size_t index = 0; index < devices.size(); ++index) deviceById.emplace(devices[index].id, index);
    for (const Modulation& modulation : project.modulations) {
        if (frozenDevices.contains(modulation.target.deviceId)) continue;
        const auto source = deviceById.find(modulation.sourceDeviceId);
        const std::uint32_t target = findParameterIndex(modulation.target);
        if (source == deviceById.end() || target == kInvalid) {
            error = "modulation references an unknown source device or target parameter";
            return false;
        }
        const RuntimeDevice& sourceDevice = devices[source->second];
        if (!options.includeReferenceTracks &&
            tracks[sourceDevice.track].model.kind == TrackKind::reference) {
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
        if (parameters[target].readOnly) {
            error = "modulation targets a read-only parameter";
            return false;
        }
        parameters[target].legacyParentIndex = kInvalid;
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
        modulations.push_back({source->second, sourcePortIndex, target, modulation.amount,
                              modulation.bipolar, mapping, modulation.id});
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
            for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane) {
                const std::size_t target = device.laneTargetTracks[lane];
                if (target >= count || target == source) {
                    error = "sampler output lane routes to an invalid/self bus: " + device.id;
                    return false;
                }
                addEdge(source, target);
            }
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
void Engine::Impl::buildTransferEligibility() {
    trackTransferFlags.assign(tracks.size(), 0);
    std::vector<std::uint8_t> hasScheduledInput(tracks.size(), 0);
    std::vector<std::uint8_t> hasParameterLane(tracks.size(), 0);
    for (const ScheduledEvent& event : events)
        if (event.track < hasScheduledInput.size()) hasScheduledInput[event.track] = 1;
    for (const RuntimeClip& clip : clips)
        if (clip.track < hasScheduledInput.size()) hasScheduledInput[clip.track] = 1;
    for (const RuntimeParameter& parameter : parameters) {
        if ((!parameter.automation.empty() || !parameter.modulations.empty()) &&
            parameter.device < devices.size() && devices[parameter.device].track < hasParameterLane.size())
            hasParameterLane[devices[parameter.device].track] = 1;
    }
    for (const ModulationRuntime& modulation : modulations) {
        if (modulation.sourceDevice < devices.size())
            hasParameterLane[devices[modulation.sourceDevice].track] = 1;
        if (modulation.targetParameter < parameters.size()) {
            const std::size_t device = parameters[modulation.targetParameter].device;
            if (device < devices.size()) hasParameterLane[devices[device].track] = 1;
        }
    }

    for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        const RuntimeTrack& track = tracks[trackIndex];
        bool hasSynth = false;
        bool hasSmallState = false;
        bool hasUnsupportedState = false;
        bool sawStateEffect = false;
        bool orderedChain = true;
        for (const std::size_t deviceIndex : track.devices) {
            if (deviceIndex >= devices.size()) {
                orderedChain = false;
                continue;
            }
            const RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                hasSynth = true;
                if (sawStateEffect) orderedChain = false;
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
        for (std::size_t otherTrack = 0; otherTrack < tracks.size(); ++otherTrack) {
            for (const Route& route : tracks[otherTrack].sends) {
                if (route.target == trackIndex) hasExternalRoute = true;
                if (route.sidechain && (route.source == trackIndex || route.target == trackIndex))
                    hasSidechainDependency = true;
            }
            if (otherTrack != trackIndex && tracks[otherTrack].outputTrack == trackIndex)
                hasExternalRoute = true;
        }
        for (const RuntimeDevice& device : devices) {
            if (device.sidechainTrack == trackIndex) hasSidechainDependency = true;
            for (std::size_t lane = 1; lane < device.laneTargetTracks.size(); ++lane)
                if (device.laneTargetTracks[lane] == trackIndex) hasExternalRoute = true;
        }

        const bool directMaster = track.outputTrack == masterTrack && track.sends.empty() &&
                                  masterTrack < tracks.size() &&
                                  tracks[masterTrack].devices.empty();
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
        trackTransferFlags[trackIndex] = flags;
    }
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
        RuntimeTrack& track = tracks[trackIndex];
        track.tapIndex = addTap(track.model.id);
        if (!track.stats.frozen) track.dryTapIndex = addTap(track.model.id + "/dry");
        track.preTapIndex = addTap(track.model.id + "/pre");
        tapLookup.emplace(track.model.id + "/post", static_cast<std::uint32_t>(track.tapIndex));
        for (const std::size_t deviceIndex : track.devices) {
            devices[deviceIndex].tapIndex = addTap(devices[deviceIndex].id);
            devices[deviceIndex].dryTapIndex = addTap(devices[deviceIndex].id + "/dry");
        }
    }
    // Bind the public alias only after allocating every real routing port.
    // An ordinary node called "master" must retain an independent history.
    masterTapIndex = tracks[masterTrack].tapIndex;
    tapLookup.insert_or_assign("master", static_cast<std::uint32_t>(masterTapIndex));
    return true;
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

bool Engine::Impl::buildProbes(std::string& error) {
    if (probeSourceIds.empty()) return true;
    probes.reserve(probeSourceIds.size());
    activeProbeIndices.reserve(probeSourceIds.size());
    probesByDevice.resize(devices.size());
    for (const std::string& sourceId : probeSourceIds) {
        if (probeLookup.contains(sourceId)) {
            error = "duplicate probe source ID: " + sourceId;
            return false;
        }
        ProbeSourceResolution source;
        if (!resolveProbeSource(sourceId, source)) {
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
        probe->samples.resize(config.maxFrames);
        const auto probeIndex = static_cast<std::uint32_t>(probes.size());
        probeLookup.emplace(probe->id, probeIndex);
        if (source.sourceKind != ProbeSourceKind::tap) {
            probesByDevice[source.deviceIndex].push_back(probeIndex);
            if (source.sourceKind == ProbeSourceKind::voice) {
                RuntimeDevice& runtime = devices[source.deviceIndex];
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
        probes.push_back(std::move(probe));
    }
    return true;
}


void Engine::Impl::publishParameter(std::size_t index, bool initial) noexcept {
    if (index >= parameters.size()) return;
    if (pdc && !initial) {
        auto& lane = pdc->values[index];
        lane.last = pdc->tick + lane.history.data.size() - 1;
        if (!lane.pending) {
            lane.pending = true;
            lane.first = lane.last;
            pdc->pendingValues.push_back(index);
        }
        return;
    }
    publishedTargets[index].store(static_cast<float>(parameters[index].targetNow), std::memory_order_relaxed);
    publishedBases[index].store(static_cast<float>(parameters[index].baseNow), std::memory_order_relaxed);
}
void Engine::Impl::publishModulationSources(std::size_t deviceIndex) noexcept {
    if (deviceIndex >= devices.size()) return;
    RuntimeDevice& device = devices[deviceIndex];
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
    if (deviceIndex >= devices.size()) return;
    RuntimeDevice& device = devices[deviceIndex];
    if (device.kind != RuntimeKind::modular) return;
    auto* state = std::get_if<ModularState>(&device.state);
    if (state == nullptr || !state->renderer) return;
    auto* renderer = state->renderer.get();
    event.sampleOffset = 0;
    if (device.modularEvents.size() >= device.modularEvents.capacity()) {
        // Compile-time burst validation reserves every accepted scheduled/live event.
        // If an internal invariant is violated, release safely instead of leaving held voices.
        renderer->all_notes_off(event.channel, event.performanceSource);
        device.modularEvents.clear();
        if (event.type == modular::EventType::note_off) return;
    }
    if (device.modularEvents.size() < device.modularEvents.capacity())
        device.modularEvents.push_back(event);
}

void Engine::Impl::queueTrackModularEvent(std::size_t trackIndex,
                                          modular::MidiEvent event) noexcept {
    if (trackIndex >= tracks.size()) return;
    for (const std::size_t deviceIndex : midiTrack(trackIndex).devices)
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

Stereo Engine::Impl::faderPan(const RuntimeTrack& track, Stereo input) const noexcept {
    const double safeFaderDb = std::clamp(track.smoothedFaderDb, -120.0, 120.0);
    const float gain = static_cast<float>(std::pow(10.0, safeFaderDb / 20.0));
    const double pan = std::clamp(track.model.pan, -1.0, 1.0);
    const float leftPan = static_cast<float>(std::sqrt(1.0 - pan));
    const float rightPan = static_cast<float>(std::sqrt(1.0 + pan));
    return {input.l * gain * leftPan, input.r * gain * rightPan};
}

void Engine::Impl::dispatchEvents() noexcept {
    while (eventCursor < events.size() && events[eventCursor].frame <= timelineFrame) {
        dispatchEvent(events[eventCursor++]);
    }
}
void Engine::Impl::dispatchEvent(const ScheduledEvent& event) noexcept {
    ++tracks[event.track].stats.dispatchedEvents;
    if (event.kind == ScheduledKind::controlChange || event.kind == ScheduledKind::pitchBend) {
        applyChannelControl(event.track, event.channel,
            event.kind == ScheduledKind::controlChange
                ? MidiControlKind::controlChange : MidiControlKind::pitchBend,
            event.controller, event.value, false);
        return;
    }
    if (event.track >= tracks.size()) return;
    for (const std::size_t deviceIndex : midiTrack(event.track).devices) {
        if (deviceIndex >= devices.size()) continue;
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
                                       bool externalReset) noexcept {
    if (trackIndex >= tracks.size() || channel >= 16U) return;
    if ((kind == MidiControlKind::controlChange && (controller > 127U || value > 127U)) ||
        (kind == MidiControlKind::pitchBend && (controller != 0U || value > 16383U))) return;
    RuntimeTrack& track = midiTrack(trackIndex);
    ChannelControlState& state =
        performanceSource ? track.performanceControls : track.arrangementControls;
    if (kind == MidiControlKind::controlChange && controller == 121U) {
        state.values[channel].fill(0);
        state.active[channel].fill(false);
        if (externalReset && performanceSource) track.performanceSustain[channel] = false;
    } else {
        const std::size_t controlIndex = kind == MidiControlKind::pitchBend
            ? ChannelControlState::kPitchBendIndex : controller;
        if (controlIndex >= state.values[channel].size()) return;
        state.values[channel][controlIndex] = value;
        state.active[channel][controlIndex] = true;
    }
    if (kind == MidiControlKind::controlChange && controller == 64U &&
        performanceSource && externalReset)
        track.performanceSustain[channel] = value >= 64U;
    if (externalReset && kind == MidiControlKind::controlChange &&
        controller == 123U && performanceSource)
        track.performanceSustain[channel] = false;
    for (const std::size_t deviceIndex : track.devices) {
        if (deviceIndex >= devices.size()) continue;
        RuntimeDevice& device = devices[deviceIndex];
        if (device.kind == RuntimeKind::synth) {
            if (auto* synth = std::get_if<Synthesizer>(&device.state))
                (void)synth->set_channel_control(channel, kind, controller, value, performanceSource);
        } else if (device.kind == RuntimeKind::sampler) {
            if (auto* rack = std::get_if<DrumRack>(&device.state))
                (void)rack->set_channel_control(channel, kind, controller, value, performanceSource);
        } else if (device.kind == RuntimeKind::modular && externalReset &&
                   kind == MidiControlKind::controlChange &&
                   (controller == 64U || controller == 121U || controller == 123U)) {
            if (controller == 123U) {
                queueModularEvent(deviceIndex, {modular::EventType::all_notes_off, 0, 0,
                                                channel, 0, 0.0F, performanceSource});
            } else if (controller != 121U || externalReset) {
                const bool down = controller == 64U && value >= 64U;
                queueModularEvent(deviceIndex, {modular::EventType::sustain_pedal, 0, 0, channel, 0,
                                                down ? 1.0F : 0.0F, performanceSource});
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
    resetChannelControlBank(trackIndex, performanceSource);
    for (std::uint8_t channel = 0; channel < 16U; ++channel) {
        for (std::size_t controlIndex = 0; controlIndex < desired.active[channel].size(); ++controlIndex) {
            if (!desired.active[channel][controlIndex]) continue;
            const bool bend = controlIndex == ChannelControlState::kPitchBendIndex;
            applyChannelControl(trackIndex, channel,
                bend ? MidiControlKind::pitchBend : MidiControlKind::controlChange,
                bend ? 0U : static_cast<std::uint8_t>(controlIndex),
                desired.values[channel][controlIndex], performanceSource, false);
        }
    }
}


void Engine::Impl::restoreLoopArrangementControlChannel(
    std::size_t trackIndex, std::uint8_t channel,
    const ChannelControlState& state) noexcept {
    if (trackIndex >= tracks.size() || channel >= 16U) return;
    applyChannelControl(trackIndex, channel, MidiControlKind::controlChange, 121U, 0U,
                        false, false);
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
    while (read < write && pendingControlCount < capacity) {
        LiveEvent event = controlQueue[static_cast<std::size_t>(read % controlQueue.size())];
        ++read;
        if (event.generation != generation ||
            (event.trackFader ? event.parameter >= tracks.size()
                              : event.parameter >= parameters.size())) continue;
        if (pdc && !event.trackFader) {
            const auto input = pdc->stages[parameters[event.parameter].device].input;
            const auto ahead = pdc->latency - input;
            event.frame = event.frame > ahead ? event.frame - ahead : 0;
            if (pdc->tick < input)
                event.frame = std::max(event.frame, monotonicFrame + input - pdc->tick);
        }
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
    std::size_t consumed = 0;
    while (consumed < pendingControlCount && pendingControls[consumed].frame <= monotonicFrame) {
        const LiveEvent event = pendingControls[consumed++];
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
        if (pdc) pdc->liveHistory = true;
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
            if (!parameter.sampleDriven) {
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
            if (!parameter.sampleDriven) {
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
        if (!parameter.sampleDriven) {
            if (parameter.smoothingCoefficient > 0.0) activateSmoothing(event.parameter);
            else updateParameter(event.parameter, timelineFrame);
        }
    }
    if (consumed == 0) return;
    for (std::size_t index = consumed; index < pendingControlCount; ++index)
        pendingControls[index - consumed] = pendingControls[index];
    pendingControlCount -= consumed;
}
bool Engine::Impl::preparePerformanceEvents(std::span<const PerformanceEvent> input,
                                           std::uint32_t frames) noexcept {
    performanceEventCount = 0;
    performanceEventCursor = 0;
    if (input.size() > performanceEvents.size()) return false;
    for (std::size_t index = 0; index < input.size(); ++index) {
        const PerformanceEvent& event = input[index];
        if (event.frameOffset >= frames || !event.track || event.track.value >= tracks.size() ||
            tracks[event.track.value].freezeLocked ||
            static_cast<std::uint8_t>(event.kind) > static_cast<std::uint8_t>(PerformanceEventKind::pitchBend) ||
            event.channel > 15U) {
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
        if (event.internalControlReset &&
            (event.kind != PerformanceEventKind::controlChange || event.controller != 121U))
            return false;
        if (event.kind == PerformanceEventKind::pitchBend &&
            (event.controller != 0U || event.value > 16383U)) return false;
        performanceEvents[index] = {event, static_cast<std::uint32_t>(index)};
    }
    performanceEventCount = input.size();
    performanceEventCursor = 0;
    std::sort(performanceEvents.begin(), performanceEvents.begin() +
              static_cast<std::ptrdiff_t>(performanceEventCount),
        [](const QueuedPerformanceEvent& a, const QueuedPerformanceEvent& b) {
            if (a.event.frameOffset != b.event.frameOffset) return a.event.frameOffset < b.event.frameOffset;
            const std::uint8_t priorityA = performancePriority(a.event.kind);
            const std::uint8_t priorityB = performancePriority(b.event.kind);
            if (priorityA != priorityB) return priorityA < priorityB;
            if (a.event.sequence != b.event.sequence) return a.event.sequence < b.event.sequence;
            return a.inputOrder < b.inputOrder;
        });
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
            if (deviceIndex >= devices.size()) continue;
            RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->noteOff(token, voice.channel);
            } else if (device.kind == RuntimeKind::modular) {
                if (!modularAlreadyReleased &&
                    (!boundModularRelease ||
                     device.modularReleaseCount < device.modularVoiceLimit)) {
                    queueModularEvent(deviceIndex, {modular::EventType::note_off, 0, token,
                                                    voice.channel, voice.pitch, 0.0F, true});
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
    for (const std::size_t deviceIndex : track.devices) {
        if (deviceIndex >= devices.size()) continue;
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
        if (deviceIndex >= devices.size()) continue;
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
            if (midiTrack(track).performanceSustain[channel]) {
                const NoteToken modularToken = token | kPerformanceTokenBit;
                for (const std::size_t deviceIndex : midiTrack(track).devices) {
                    if (deviceIndex < devices.size() &&
                        devices[deviceIndex].kind == RuntimeKind::modular)
                        queueModularEvent(deviceIndex, {modular::EventType::note_off, 0,
                                                        modularToken, channel, voice.pitch, 0.0F,
                                                        true});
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
                                             event.velocity, false});
        {
            const NoteToken token = event.token | kPerformanceTokenBit;
            for (const std::size_t deviceIndex : track.devices) {
                if (deviceIndex >= devices.size()) continue;
                RuntimeDevice& device = devices[deviceIndex];
                if (device.kind == RuntimeKind::synth) {
                    if (auto* synth = std::get_if<Synthesizer>(&device.state))
                        synth->noteOn(event.channel, token, event.pitch, event.velocity);
                } else if (device.kind == RuntimeKind::modular) {
                    queueModularEvent(deviceIndex, {modular::EventType::note_on, 0, token,
                                                    event.channel, event.pitch, event.velocity,
                                                    true});
                } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                    if (auto* rack = std::get_if<DrumRack>(&device.state))
                        rack->noteOn(event.channel, token, event.pitch, event.velocity);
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
        if (track.performanceSustain[event.channel] == down) return;
        track.performanceSustain[event.channel] = down;
        queueTrackModularEvent(trackIndex, {modular::EventType::sustain_pedal, 0, 0,
                                            event.channel, 0, down ? 1.0F : 0.0F, true});
        if (!down) {
            for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
                const LivePerformanceVoice& voice = livePerformanceVoices[index];
                if (voice.active && voice.track == trackIndex && voice.channel == event.channel &&
                    voice.releasePending) {
                    releasePerformanceVoice(index, true);
                }
            }
        }
        return;
    }
    case PerformanceEventKind::allNotesOff:
        track.performanceSustain[event.channel] = false;
        for (const std::size_t deviceIndex : track.devices) {
            if (deviceIndex < devices.size() && devices[deviceIndex].kind == RuntimeKind::modular) {
                queueModularEvent(deviceIndex, {modular::EventType::all_notes_off, 0, 0,
                                                event.channel, 0, 0.0F, true});
            }
        }
        for (std::size_t index = 0; index < livePerformanceVoices.size(); ++index) {
            const LivePerformanceVoice& voice = livePerformanceVoices[index];
            if (voice.active && voice.track == trackIndex && voice.channel == event.channel)
                releasePerformanceVoice(index, true);
        }
        return;
    case PerformanceEventKind::controlChange:
        applyChannelControl(trackIndex, event.channel, MidiControlKind::controlChange,
                            event.controller, event.value, true,
                            !event.internalControlReset);
        return;
    case PerformanceEventKind::pitchBend:
        applyChannelControl(trackIndex, event.channel, MidiControlKind::pitchBend,
                            0U, event.value, true);
        return;
    }
}

void Engine::Impl::replayLivePerformanceVoices() noexcept {
    for (RuntimeDevice& device : devices) device.modularReplayCount = 0;
    if (midiTarget != nullptr) {
        for (const std::size_t deviceIndex : midiTarget->devices) {
            if (deviceIndex >= devices.size() || devices[deviceIndex].kind != RuntimeKind::modular)
                continue;
            for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                if (midiTarget->performanceSustain[channel])
                    queueModularEvent(deviceIndex, {modular::EventType::sustain_pedal, 0, 0,
                                                    channel, 0, 1.0F, true});
            }
        }
    } else {
        for (const RuntimeTrack& track : tracks) {
            for (const std::size_t deviceIndex : track.devices) {
                if (deviceIndex >= devices.size() || devices[deviceIndex].kind != RuntimeKind::modular)
                    continue;
                for (std::uint8_t channel = 0; channel < 16U; ++channel) {
                    if (track.performanceSustain[channel])
                        queueModularEvent(deviceIndex, {modular::EventType::sustain_pedal, 0, 0,
                                                        channel, 0, 1.0F, true});
                }
            }
        }
    }
    for (std::size_t index = livePerformanceVoices.size(); index != 0; --index) {
        const LivePerformanceVoice& voice = livePerformanceVoices[index - 1];
        if (!voice.active || voice.track >= tracks.size()) continue;
        const NoteToken token = voice.token | kPerformanceTokenBit;
        for (const std::size_t deviceIndex : midiTrack(voice.track).devices) {
            if (deviceIndex >= devices.size()) continue;
            RuntimeDevice& device = devices[deviceIndex];
            if (device.kind == RuntimeKind::synth) {
                if (auto* synth = std::get_if<Synthesizer>(&device.state))
                    synth->noteOn(voice.channel, token, voice.pitch, voice.velocity);
            } else if (device.kind == RuntimeKind::modular) {
                if (device.modularReplayCount >= device.modularVoiceLimit) continue;
                queueModularEvent(deviceIndex, {modular::EventType::note_on, 0, token,
                                                voice.channel, voice.pitch, voice.velocity, true});
                if (voice.releasePending)
                    queueModularEvent(deviceIndex, {modular::EventType::note_off, 0, token,
                                                    voice.channel, voice.pitch, 0.0F, true});
                ++device.modularReplayCount;
            } else if (device.kind == RuntimeKind::sampler || device.kind == RuntimeKind::drums) {
                if (auto* rack = std::get_if<DrumRack>(&device.state))
                    rack->noteOn(voice.channel, token, voice.pitch, voice.velocity);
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
        if (device.probeVoiceCache.empty()) continue;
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
    for (const std::size_t trackIndex : topoOrder) {
        RuntimeTrack& track = tracks[trackIndex];
        const bool referenceExcluded = track.model.kind == TrackKind::reference && !options.includeReferenceTracks;
        const bool allowedBySolo = track.soloPath && !referenceExcluded;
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
        if (!track.model.enabled) signal = {};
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
            if constexpr (Aligned) {
                auto& stage = pdc->stages[deviceIndex];
                if (!stage.feed.data.empty()) signal = stage.feed.align(pdc->tick, signal);
                if (pdc->tick < stage.input) {
                    signal = {};
                    continue;
                }
                const auto& tag = pdc->tags.read(pdc->tick, stage.input);
                frame = tag.frame;
                currentQuarterPosition = tag.quarter;
                currentBpm = tag.bpm;
                stageBoundary(deviceIndex, tag);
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
            taps[device.dryTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = signal;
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
                            pdc->ports[first + lane].history.write(pdc->tick, device.laneOutput[lane]);
                    } else if (track.model.enabled && !track.model.muted && !track.mutedByOption &&
                        allowedBySolo) {
                        for (std::size_t lane = 1; lane < device.laneOutput.size(); ++lane) {
                            if (hasSolo && (lane >= device.soloLaneOutputPath.size() ||
                                            device.soloLaneOutputPath[lane] == 0U)) continue;
                            const std::size_t targetTrack = device.laneTargetTracks[lane];
                            accum[targetTrack].l += device.laneOutput[lane].l;
                            accum[targetTrack].r += device.laneOutput[lane].r;
                        }
                    }
                }
            } else {
                if (!trackDryCaptured) {
                    taps[track.dryTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = signal;
                    trackDryCaptured = true;
                }
                const Stereo detector = Aligned ? alignedDetector(deviceIndex) : sidechainFor(deviceIndex);
                const Stereo* detectorPtr = device.hasSidechain ? &detector : nullptr;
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
            taps[device.tapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = deviceOutput;
        }
        if (!trackDryCaptured && !track.frozenPcm) {
            taps[track.dryTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = signal;
        }
        preFader[trackIndex] = signal;
        taps[track.preTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = signal;
        const double faderDelta = track.faderTargetDb - track.smoothedFaderDb;
        if (std::abs(faderDelta) <= 1.0e-6) {
            track.smoothedFaderDb = track.faderTargetDb;
        } else {
            track.smoothedFaderDb += faderDelta * track.faderSmoothingCoefficient;
        }
        Stereo post = track.model.enabled ? faderPan(track, signal) : Stereo{};
        if (track.model.muted || track.mutedByOption) post = {};
        postFader[trackIndex] = post;
        taps[track.tapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = post;
        if constexpr (Aligned) {
            pdc->ports[track.preTapIndex].history.write(pdc->tick, signal);
            pdc->ports[track.tapIndex].history.write(pdc->tick, post);
            continue;
        }
        for (const Route& route : track.sends) {
            const Stereo source = route.preFader ? preFader[trackIndex] : postFader[trackIndex];
            const Stereo scaled{static_cast<float>(source.l * route.gain), static_cast<float>(source.r * route.gain)};
            if (route.sidechain) {
                sidechainAccum[route.target].l += scaled.l;
                sidechainAccum[route.target].r += scaled.r;
            } else if (allowedBySolo && (!hasSolo || route.soloAudioPath) &&
                       !track.mutedByOption && (!track.model.muted || route.preFader)) {
                accum[route.target].l += scaled.l;
                accum[route.target].r += scaled.r;
            }
        }
        if (track.outputTrack != kInvalid && allowedBySolo &&
            (!hasSolo || track.soloOutputPath) && !track.mutedByOption) {
            accum[track.outputTrack].l += post.l;
            accum[track.outputTrack].r += post.r;
        }
    }
    output = postFader[masterTrack];
    taps[masterTapIndex].samples[static_cast<std::size_t>(lastTapFrames)] = output;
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
            if (control.kind == MidiControlKind::controlChange && control.controller == 121U) {
                target.values[control.channel].fill(0);
                target.active[control.channel].fill(false);
                continue;
            }
            const std::size_t controlIndex = control.kind == MidiControlKind::pitchBend
                ? ChannelControlState::kPitchBendIndex : control.controller;
            if (controlIndex >= target.values[control.channel].size()) continue;
            target.values[control.channel][controlIndex] = control.value;
            target.active[control.channel][controlIndex] = true;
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
        soloViews.reserve(soloIds.size());
        mutedViews.reserve(mutedIds.size());
        for (const std::string& id : soloIds) soloViews.emplace_back(id);
        for (const std::string& id : mutedIds) mutedViews.emplace_back(id);
        EngineCompileOptions checkpointOptions;
        checkpointOptions.soloTrackIds = soloViews;
        checkpointOptions.mutedTrackIds = mutedViews;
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
                const auto& levels = devices[i].wavetableLevels;
                for (std::size_t slot = 0; slot < levels.size(); ++slot) {
                    const SynthWavetableView view{std::span<const SynthWavetableLevel>(&levels[slot], 1)};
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
        rebindWavetables(destination);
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
    if (!impl_ || !impl_->pdc || handle.value >= impl_->taps.size()) return 0;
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
    return found == impl_->tapLookup.end() ? TapHandle{} : TapHandle{found->second};
}

std::span<const Stereo> Engine::tap_buffer(TapHandle handle) const noexcept {
    if (!impl_ || !handle || handle.value >= impl_->taps.size()) return {};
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
