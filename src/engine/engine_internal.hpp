#pragma once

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
namespace engine_detail {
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

[[nodiscard]] inline bool isFinite(double value) noexcept { return std::isfinite(value); }

[[nodiscard]] inline std::uint64_t mix64(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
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
    struct Wavetable {
        std::vector<std::vector<float>> samples;
        std::vector<SynthWavetableLevel> levels;
    };
    std::vector<Wavetable> wavetables;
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
    std::uint32_t limiterLookaheadFrames{};
    std::vector<std::uint8_t> laneOutputEnabled;
    bool pdcDryTapRequired{};
    std::string sidechainTrackId;
    std::size_t sidechainTrack{kInvalid};
    bool hasSidechain{};
    bool consumesDetector{};
    bool sidechainEnabled{};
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
    bool audioEnabled{};
    bool detectorEnabled{};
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


struct RuntimeTrack {
    Track model;
    // Effective render gate; unlike model.enabled this also respects reference inclusion.
    bool processingEnabled{true};
    double baseFaderDb{};
    double faderTargetDb{};
    double smoothedFaderDb{};
    double faderSmoothingCoefficient{};
    double faderGainCacheDb{};
    float faderGainCache{1.0F};
    float leftPanGain{1.0F};
    float rightPanGain{1.0F};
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
    bool audioOutputEnabled{};
    bool pdcRequired{};
    bool pdcNeedsInput{};
    bool pdcComplete{};
    bool pdcDetectorNeeded{};
    bool pdcDryTapRequired{};
    std::size_t pdcProcessCount{};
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
    std::array<std::array<bool, kMidiSourceSlotCount + 1U>, 16> performanceSustainBySource{};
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
    bool available{true};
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
    std::uint8_t sourceSlot{kUnspecifiedMidiSourceSlot};
};



#include "pdc.hpp"
} // namespace engine_detail
using namespace engine_detail;

struct Engine::Impl {
    struct GraphBuilder;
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
        std::vector<std::size_t> sourceModularDevices;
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
    std::vector<std::string> requestedTapIds;
    std::vector<std::size_t> pdcObservationPorts;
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
    std::vector<LiveEvent> controlSortBuffer;
    std::vector<QueuedPerformanceEvent> performanceEvents;
    std::vector<LivePerformanceVoice> livePerformanceVoices;
    LiveTransferPlan liveTransferPlan;
    std::atomic<std::uint64_t> droppedPerformanceStarts{};
    std::size_t performanceEventCount{};
    std::size_t performanceEventCursor{};
    std::size_t pendingControlCount{};
    std::size_t pendingControlHead{};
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
    bool pdcPrunedRoutes{};
    RuntimeTrack* midiTarget{};
    RuntimeTrack& midiTrack(std::size_t track) noexcept {
        return midiTarget ? *midiTarget : tracks[track];
    }
    [[nodiscard]] bool shouldProcessTrack(std::size_t track) const noexcept;
    [[nodiscard]] bool shouldProcessDevice(std::size_t device) const noexcept;
    [[nodiscard]] bool shouldProcessPerformance(std::size_t track) const noexcept;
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
    void rebindWavetables(RuntimeDevice& runtime) noexcept;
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
    void queueModularPedalState(
        std::size_t device, std::uint8_t channel,
        const std::array<bool, kMidiSourceSlotCount + 1U>& sourcePedals) noexcept;
    void queueTrackModularEvent(std::size_t track, modular::MidiEvent event) noexcept;
    void syncMasteringSettings(std::size_t device) noexcept;
    void applyChannelControl(std::size_t track, std::uint8_t channel,
                             MidiControlKind kind, std::uint8_t controller,
                             std::uint16_t value, bool performanceSource,
                             bool externalReset = true,
                             bool preserveSustainOnReset = false,
                             std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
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
    [[nodiscard]] Stereo faderPan(RuntimeTrack& track, Stereo input) const noexcept;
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

} // namespace divisi
