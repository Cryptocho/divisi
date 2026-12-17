#pragma once

#include <divisi/external.hpp>

#include <nlohmann/json_fwd.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

/// Exact rational quarter-note position. Construction normalizes the fraction;
/// the public fields make the durable value easy to inspect and serialize.
struct MusicalTime {
    std::int64_t numerator{0};
    std::int64_t denominator{1};

    MusicalTime() = default;
    MusicalTime(std::int64_t numerator, std::int64_t denominator = 1);

    [[nodiscard]] double quarterNotes() const noexcept;
    [[nodiscard]] std::string toString() const;
    [[nodiscard]] std::strong_ordering operator<=>(const MusicalTime& other) const;
    [[nodiscard]] bool operator==(const MusicalTime& other) const;
    [[nodiscard]] MusicalTime operator+(const MusicalTime& other) const;
    [[nodiscard]] MusicalTime operator-(const MusicalTime& other) const;
};

using Id = std::string;

/// Unknown JSON properties are retained as compact JSON values keyed by their
/// original property name, allowing newer schema data to survive older edits.
struct JsonExtensions {
    std::map<std::string, std::string, std::less<>> rawValues;
};

struct TempoPoint {
    MusicalTime at{};
    double bpm{120.0};
    JsonExtensions extensions;
};

struct TimeSignaturePoint {
    MusicalTime at{};
    std::uint16_t numerator{4};
    std::uint16_t denominator{4};
    JsonExtensions extensions;
};

enum class TrackKind { instrument, audio, bus, master, reference };

/// Immutable PRE-fader rendered binding; sourceRevision is provenance only.
/// Version 1 preserves the original dependency digest; new freezes use version 2,
/// which binds all pads and routes in shared sampler/drum devices.
inline constexpr std::uint32_t legacyTrackFreezeSchemaVersion = 1;
inline constexpr std::uint32_t currentTrackFreezeSchemaVersion = 2;
struct TrackFreeze {
    std::uint32_t schemaVersion{currentTrackFreezeSchemaVersion};
    std::uint32_t algorithmVersion{1};
    Id assetId;
    std::string contentHash;
    std::string sourceRevision;
    std::string dependencyHash;
    std::uint32_t sampleRate{0};
    std::uint64_t seed{0};
    std::uint64_t programEndFrame{0};
    std::uint64_t tailFrames{0};
    bool tailTruncated{false};
    bool operator==(const TrackFreeze&) const = default;
};

struct Send {
    Id id;
    Id targetTrackId;
    double gain{1.0};
    bool preFader{false};
    JsonExtensions extensions;
    bool sidechain{false}; // detector-only route; never sums into destination audio
};
/// Editable sampler/drum slice; all frame positions refer to original PCM and
/// endFrame/loopEndFrame are exclusive. Empty outputTrackId means device chain.
struct SamplePad {
    Id id;
    std::uint8_t key{60};
    Id assetId;
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    std::uint8_t rootKey{60};
    double tuningCents{0.0};
    double gain{1.0};
    std::uint64_t loopStartFrame{0};
    std::uint64_t loopEndFrame{0};
    bool loop{false};
    std::uint64_t fadeInFrames{0};
    std::uint64_t fadeOutFrames{0};
    double attackMs{0.0};
    double decayMs{0.0};
    double sustain{1.0};
    double releaseMs{0.0};
    double pitchEnvSemitones{0.0};
    double pitchEnvDecayMs{0.0};
    std::string chokeGroup; // stable shared group label; empty disables choking
    Id outputTrackId; // optional stable bus Track ID; an exclusive alternate output
    JsonExtensions extensions;
};


struct Track {
    Id id;
    std::string name;
    TrackKind kind{TrackKind::instrument};
    std::int32_t order{0};
    bool enabled{true};
    bool muted{false};
    bool solo{false};
    Id outputId; // non-master: downstream bus/master or empty=>unique master; master: NamedOutput or empty=>default stereo
    std::vector<Id> deviceIds; // ordered device chain
    std::vector<Send> sends;
    JsonExtensions extensions;
    double faderDb{0.0};
    double pan{0.0}; // -1 = left, +1 = right
    std::optional<std::string> color; // optional UI color, e.g. "#RRGGBB"
    std::optional<TrackFreeze> preFaderFreeze;
};

struct Device {
    Id id;
    std::string kind;
    std::uint32_t algorithmVersion{1};
    std::uint64_t seed{0};
    std::map<std::string, double, std::less<>> parameters;
    std::vector<Id> assetIds; // deduped device dependencies; order can select wavetable tables
    JsonExtensions extensions;
    Id sidechainTrackId; // optional detector source; empty disables device sidechain
    bool sidechainPreFader{true}; // source taken before its track fader when true
    std::vector<SamplePad> pads; // explicit, user-reorderable pad-slot order
    // Asset IDs are included in assetIds; an alternate bus receives the pad
    // output exclusively, never in addition to the owning device chain.
    /// Present only for kind "external"; metadata remains inert on read.
    std::optional<ExternalBinding> external;
};

struct NamedOutput {
    Id id;
    std::string name;
    std::uint16_t channels{2};
    JsonExtensions extensions;
};

struct ExpressionPoint {
    MusicalTime offset{};
    double value{0.0};
    JsonExtensions extensions;
};

struct Note {
    Id id;
    MusicalTime start{};
    MusicalTime length{1, 1};
    std::uint8_t pitch{60}; // MIDI note number
    double cents{0.0};
    double velocity{1.0};
    std::vector<ExpressionPoint> pitchExpression;
    std::vector<ExpressionPoint> pressureExpression;
    std::vector<ExpressionPoint> timbreExpression;
    JsonExtensions extensions;
    std::uint8_t channel{0}; // MIDI channel 0..15, kept at the tail for aggregate compatibility
};
enum class MidiControlKind : std::uint8_t { controlChange, pitchBend };

/// Durable, channel-specific MIDI control event. CC values are 7-bit; pitch
/// bend values are unsigned 14-bit MIDI values centered at 8192.
struct MidiControlPoint {
    Id id;
    MusicalTime at{};
    MidiControlKind kind{MidiControlKind::controlChange};
    std::uint8_t channel{};
    std::uint8_t controller{};
    std::uint16_t value{};
    JsonExtensions extensions{};
    bool operator==(const MidiControlPoint& other) const {
        return id == other.id && at == other.at && kind == other.kind &&
               channel == other.channel && controller == other.controller &&
               value == other.value && extensions.rawValues == other.extensions.rawValues;
    }
};

struct Pattern {
    Id id;
    std::string name;
    std::vector<Note> notes;
    JsonExtensions extensions;
    MusicalTime loopDuration{}; // zero means infer from contained clips/notes
    std::vector<MidiControlPoint> midiControls;
};

enum class ClipTimebase { musical, absolute };
struct PlaybackWindow {
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    bool operator==(const PlaybackWindow&) const = default;
};

/// One take's verified absolute project-frame windows and frozen old-clip origin.
struct ClipPlaybackMask {
    std::uint32_t schemaVersion{1};
    std::string takeId;
    std::uint32_t sampleRate{0};
    std::optional<std::uint64_t> anchorFrame;
    std::string anchorSeconds;
    std::vector<PlaybackWindow> windows;
    bool operator==(const ClipPlaybackMask&) const = default;
};

struct Clip {
    Id id;
    Id trackId;
    MusicalTime start{};
    MusicalTime length{4, 1};
    ClipTimebase timebase{ClipTimebase::musical};
    Id patternId; // set for MIDI/pattern clips
    Id assetId;   // set for audio clips; asset data stays outside the model
    std::uint64_t sourceStartFrame{0};
    std::uint64_t sourceEndFrame{0};
    bool loop{false};
    std::int32_t transpose{0};
    double gain{1.0};
    JsonExtensions extensions;
    MusicalTime sourceOffset{}; // musical source position, independent of timeline start
    std::uint64_t absoluteFrameAnchor{0};
    std::uint64_t absoluteDurationFrames{0};
    std::vector<ClipPlaybackMask> playbackMask;
};

struct ParameterAddress {
    Id deviceId;
    std::string key;
    auto operator<=>(const ParameterAddress&) const = default;
};
/// Public parameter keys use the stable `deviceId/key` form. Both components
/// are slash-free; parsing rejects missing or extra separators.
[[nodiscard]] std::string formatParameterAddress(const ParameterAddress& address);
[[nodiscard]] ParameterAddress parseParameterAddress(std::string_view address);


struct AutomationPoint {
    MusicalTime at{};
    double value{0.0};
    JsonExtensions extensions;
};

struct Automation {
    Id id;
    ParameterAddress target;
    std::vector<AutomationPoint> points;
    std::string interpolation{"linear"};
    JsonExtensions extensions;
};

struct Modulation {
    Id id;
    Id sourceDeviceId;
    ParameterAddress target;
    double amount{0.0};
    bool bipolar{true};
    std::string mapping{"linear"};
    JsonExtensions extensions;
    std::string sourcePort{"out"}; // slash-free global output port local to sourceDeviceId
};

/// Metadata only: bytes belong to the media layer. `uri` is project-root
/// relative when portable; absolute filesystem paths are supported externally.
struct Asset {
    Id id;
    std::string contentHash;
    std::string mediaType;
    std::string uri;
    std::uint32_t sampleRate{0};
    std::uint16_t channels{0};
    std::uint64_t frames{0};
    JsonExtensions extensions;
};

inline constexpr std::uint32_t currentSchemaVersion = 1;

/// Plain-copyable project snapshot; IDs are stable identities, vector position
/// (or Track::order) is presentation/order and is not identity.
struct Project {
    Id id;
    std::string name;
    std::uint32_t schemaVersion{currentSchemaVersion};
    std::uint32_t sampleRate{48000};
    std::string revisionId;
    std::string parentRevisionId;
    std::vector<TempoPoint> tempoMap{{MusicalTime{0, 1}, 120.0, {}}};
    std::vector<TimeSignaturePoint> timeSignatureMap{{MusicalTime{0, 1}, 4, 4, {}}};
    std::vector<NamedOutput> outputs;
    std::vector<Track> tracks;
    std::vector<Device> devices;
    std::vector<Pattern> patterns;
    std::vector<Clip> clips;
    std::vector<Automation> automation;
    std::vector<Modulation> modulations;
    std::vector<Asset> assets;
    JsonExtensions extensions;
};


inline constexpr std::uint64_t maxPlaybackMaskFrame = 10000000000000ULL;
inline constexpr std::size_t maxPlaybackMaskWindowsPerClip = 4096;
inline constexpr std::size_t maxPlaybackMaskWindowsPerProject = 65536;
inline constexpr std::size_t maxPlaybackMaskGroupsPerClip = 1024;
inline constexpr std::size_t maxPlaybackMaskGroupsPerProject = 65536;
inline constexpr std::uint64_t maxTrackFreezeFrames = 50000000;

/// On-wire format version; Project::schemaVersion remains repository baseline 1.
[[nodiscard]] std::uint32_t snapshotSchemaVersion(const Project& project) noexcept;

/// Construct a provenance-bound group from exact absolute project-frame spans.
/// The spans are sorted and overlapping/adjacent intervals are unioned.
[[nodiscard]] ClipPlaybackMask makeClipPlaybackMask(
    const Project& project, const Clip& oldClip, std::string takeId,
    std::vector<PlaybackWindow> absoluteProjectWindows);

/// Project one group to its local timeline at renderRate. Zero-width projected
/// intervals are omitted; no current Clip start or frame+offset arithmetic used.
[[nodiscard]] std::vector<PlaybackWindow> projectClipPlaybackMask(
    const ClipPlaybackMask& mask, std::uint32_t renderRate);

/// Project and union all groups attached to a Clip into local render-rate windows.
[[nodiscard]] std::vector<PlaybackWindow> projectClipPlaybackMasks(
    const Clip& clip, std::uint32_t renderRate);

/// Throws std::invalid_argument for unsupported/ambiguous group data.
void validateClipPlaybackMask(const ClipPlaybackMask& mask);

struct ValidationIssue {
    std::string path;
    std::string code;
    std::string message;
};

struct ValidationResult {
    std::vector<ValidationIssue> issues;
    [[nodiscard]] bool ok() const noexcept { return issues.empty(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Control-domain validation; graph compilation additionally validates DSP
/// device kinds/parameters, port layouts, and executable routing constraints.
[[nodiscard]] ValidationResult validate(const Project& project);

/// Keeps explicit dependency order (including wavetable indices), removes
/// duplicates, then appends pad-only assets in stable ID order.
void normalizeDeviceAssetIds(Device& device);
/// True when assetIds are unique and contain every non-empty pad.assetId.
[[nodiscard]] bool deviceAssetIdsNormalized(const Device& device) noexcept;

class ModelError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// JSON schema is versioned in Project::schemaVersion. The codec preserves
/// unknown object properties in JsonExtensions; entity arrays are ID ordered
/// except user-reorderable Device::pads and timeline-ordered curves.
[[nodiscard]] nlohmann::json toJson(const Project& project);
/// Import project JSON, deriving absolute clips' musical display coordinates
/// from their authoritative frame intervals and tempo map.
[[nodiscard]] Project fromJson(const nlohmann::json& json);
[[nodiscard]] std::string encodeProject(const Project& project, int indent = -1);
/// Decode an immutable persisted snapshot without applying import-time
/// normalization to derived absolute-clip coordinates.
[[nodiscard]] Project decodeProjectSnapshot(std::string_view jsonText);
[[nodiscard]] Project decodeProject(std::string_view jsonText);

[[nodiscard]] Track* findTrack(Project& project, std::string_view id) noexcept;
[[nodiscard]] const Track* findTrack(const Project& project, std::string_view id) noexcept;
[[nodiscard]] Device* findDevice(Project& project, std::string_view id) noexcept;
[[nodiscard]] const Device* findDevice(const Project& project, std::string_view id) noexcept;
/// Control-thread helper. Audio code should retain the resolved numeric handle.
[[nodiscard]] double* findParameter(Project& project, const ParameterAddress& address) noexcept;
[[nodiscard]] const double* findParameter(const Project& project, const ParameterAddress& address) noexcept;
[[nodiscard]] Pattern* findPattern(Project& project, std::string_view id) noexcept;
[[nodiscard]] const Pattern* findPattern(const Project& project, std::string_view id) noexcept;
[[nodiscard]] Clip* findClip(Project& project, std::string_view id) noexcept;
[[nodiscard]] const Clip* findClip(const Project& project, std::string_view id) noexcept;

} // namespace divisi
