#include <divisi/commands.hpp>

#include <divisi/catalog.hpp>
#include <divisi/modular_codec.hpp>


#include <divisi/timeline_clock.hpp>

#include <nlohmann/json.hpp>

#include "../model/device_compatibility.hpp"
#include "../model/entity_fields.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace divisi {
namespace {
using Json = nlohmann::json;
namespace wire = detail::wire_fields;

struct CommandError final : std::runtime_error {
    std::string path;
    std::string code;
    CommandError(std::string p, std::string c, const std::string& message)
        : std::runtime_error(message), path(std::move(p)), code(std::move(c)) {}
};

[[noreturn]] void fail(std::string path, std::string code, const std::string& message) {
    throw CommandError(std::move(path), std::move(code), message);
}

bool hasAny(const Json& object, std::initializer_list<std::string_view> names) {
    for (const auto name : names) if (object.contains(name)) return true;
    return false;
}
const Json* lookup(const Json& object, std::initializer_list<std::string_view> names) {
    if (!object.is_object()) return nullptr;
    for (const auto name : names) if (object.contains(name)) return &object.at(name);
    return nullptr;
}
const Json& required(const Json& object, std::initializer_list<std::string_view> names,
                     std::string_view path) {
    if (const auto* value = lookup(object, names)) return *value;
    fail(std::string(path), "missing_field", "required field is missing");
}
template<class T>
T typed(const Json& value, std::string_view path, std::string_view expected) {
    try {
        if constexpr (std::is_same_v<T, double>) {
            if (!value.is_number()) fail(std::string(path), "invalid_type", "expected " + std::string(expected));
            const double result = value.get<double>();
            if (!std::isfinite(result)) fail(std::string(path), "invalid_value", "value must be finite");
            return result;
        } else if constexpr (std::is_same_v<T, bool>) {
            if (!value.is_boolean()) fail(std::string(path), "invalid_type", "expected " + std::string(expected));
            return value.get<bool>();
        } else if constexpr (std::is_integral_v<T>) {
            if (!value.is_number_integer() && !value.is_number_unsigned())
                fail(std::string(path), "invalid_type", "expected " + std::string(expected));
            const long double n = value.get<long double>();
            if (n < static_cast<long double>(std::numeric_limits<T>::lowest()) ||
                n > static_cast<long double>(std::numeric_limits<T>::max()))
                fail(std::string(path), "out_of_range", "integer value is outside the target range");
            return value.get<T>();
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (!value.is_string()) fail(std::string(path), "invalid_type", "expected " + std::string(expected));
            return value.get<std::string>();
        } else if constexpr (std::is_same_v<T, std::vector<Id>>) {
            if (!value.is_array()) fail(std::string(path), "invalid_type", "expected " + std::string(expected));
            return value.get<std::vector<Id>>();
        } else {
            return value.get<T>();
        }
    } catch (const CommandError&) { throw; }
      catch (const std::exception&) {
        fail(std::string(path), "invalid_type", "expected " + std::string(expected));
    }
}
std::string text(const Json& object, std::initializer_list<std::string_view> names,
                 std::string_view path) {
    return typed<std::string>(required(object, names, path), path, "string");
}
std::string optionalText(const Json& object, std::initializer_list<std::string_view> names,
                         std::string fallback, std::string_view path) {
    if (const auto* v = lookup(object, names)) return typed<std::string>(*v, path, "string");
    return fallback;
}
double number(const Json& object, std::initializer_list<std::string_view> names,
              std::string_view path) {
    return typed<double>(required(object, names, path), path, "number");
}
double optionalNumber(const Json& object, std::initializer_list<std::string_view> names,
                      double fallback, std::string_view path) {
    if (const auto* v = lookup(object, names)) return typed<double>(*v, path, "number");
    return fallback;
}
bool optionalBool(const Json& object, std::initializer_list<std::string_view> names,
                  bool fallback, std::string_view path) {
    if (const auto* v = lookup(object, names)) return typed<bool>(*v, path, "boolean");
    return fallback;
}
std::int64_t integer(const Json& object, std::initializer_list<std::string_view> names,
                     std::string_view path) {
    return typed<std::int64_t>(required(object, names, path), path, "integer");
}
std::int64_t optionalInteger(const Json& object, std::initializer_list<std::string_view> names,
                             std::int64_t fallback, std::string_view path) {
    if (const auto* v = lookup(object, names)) return typed<std::int64_t>(*v, path, "integer");
    return fallback;
}
MusicalTime timeValue(const Json& value, std::string_view path) {
    MusicalTime result;
    if (value.is_number_integer()) result = MusicalTime{typed<std::int64_t>(value, path, "integer quarter notes"), 1};
    else {
        if (!value.is_object()) fail(std::string(path), "invalid_type", "time must be a {numerator, denominator} object");
        const auto n = integer(value, {"numerator"}, std::string(path) + ".numerator");
        const auto d = integer(value, {"denominator"}, std::string(path) + ".denominator");
        try { result = MusicalTime{n, d}; }
        catch (const std::exception& error) { fail(std::string(path), "invalid_time", error.what()); }
    }
    if (result.numerator < 0) fail(std::string(path), "invalid_time", "musical positions cannot be negative");
    return result;
}
void rejectUnknownKeys(const Json& object, std::initializer_list<std::string_view> allowed,
                       std::string_view path) {
    for (auto it = object.begin(); it != object.end(); ++it) {
        const bool known = std::find(allowed.begin(), allowed.end(), it.key()) != allowed.end();
        if (!known) fail(std::string(path) + "." + it.key(), "unexpected_field", "unexpected command field");
    }
}

constexpr double kMinimumEditableBpm = 10.0;
constexpr double kMaximumEditableBpm = 1000.0;

void validateEditableBpm(double bpm, std::string_view path) {
    if (bpm < kMinimumEditableBpm || bpm > kMaximumEditableBpm)
        fail(std::string(path), "out_of_range", "tempo must be in [10,1000] BPM");
}

void validateEditableTimeSignature(std::int64_t numerator, std::int64_t denominator,
                                   std::string_view path) {
    if (numerator < 1 || numerator > 255)
        fail(std::string(path) + ".numerator", "out_of_range", "time-signature numerator must be in [1,255]");
    if (denominator < 1 || denominator > 256 ||
        (denominator & (denominator - 1)) != 0)
        fail(std::string(path) + ".denominator", "out_of_range",
             "time-signature denominator must be a power of two in [1,256]");
}

void setAbsoluteClipPosition(Clip& clip, std::uint64_t frame,
                             const TimelineClock& clock, std::string_view path) {
    if (clip.absoluteDurationFrames == 0)
        fail(std::string(path), "invalid_absolute_duration", "absolute-time clips require a positive frame duration");
    if (clip.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() - frame)
        fail(std::string(path), "absolute_frame_overflow", "absolute clip frame interval overflows uint64");
    const auto start = clock.time_at_frame(frame);
    const auto end = clock.time_at_frame(frame + clip.absoluteDurationFrames);
    if (!start || !end || !(*start < *end))
        fail(std::string(path), "out_of_range", "absolute clip frame interval cannot be represented on the project timeline");
    clip.absoluteFrameAnchor = frame;
    clip.start = *start;
    clip.length = *end - *start;
}

std::uint64_t frameAt(const TimelineClock& clock, const MusicalTime& at,
                      std::string_view path) {
    try { return clock.frame_at(at); }
    catch (const std::exception& error) {
        fail(std::string(path), "out_of_range", error.what());
    }
}
MusicalTime endTime(const MusicalTime& start, const MusicalTime& length,
                    std::string_view path) {
    try { return start + length; }
    catch (const std::exception& error) {
        fail(std::string(path), "out_of_range", error.what());
    }
}
void setAbsoluteClipLength(Clip& clip, const std::optional<MusicalTime>& musicalStart,
                           const MusicalTime& length, const TimelineClock& clock,
                           std::string_view path) {
    const auto anchor = musicalStart
        ? frameAt(clock, *musicalStart, path) : clip.absoluteFrameAnchor;
    const auto start = musicalStart ? musicalStart : clock.time_at_frame(anchor);
    if (!start)
        fail(std::string(path), "out_of_range",
             "absolute clip frame anchor cannot be represented on the project timeline");
    const auto end = frameAt(clock, endTime(*start, length, path), path);
    if (end <= anchor)
        fail(std::string(path), "invalid_duration",
             "clip length must span at least one project frame");
    clip.absoluteDurationFrames = end - anchor;
    setAbsoluteClipPosition(clip, anchor, clock, path);
}
MusicalTime requiredTime(const Json& object, std::initializer_list<std::string_view> keys,
                         std::string_view path) {
    return timeValue(required(object, keys, path), path);
}
Json readObject(const Json& root, std::initializer_list<std::string_view> names,
                std::string_view path) {
    if (const auto* object = lookup(root, names)) {
        if (!object->is_object()) fail(std::string(path), "invalid_type", "expected object");
        return *object;
    }
    return root;
}

void checkParameterValue(const Device& device, std::string_view key, double value,
                         std::string_view unit, std::string_view path) {
    const auto* spec = catalog_parameter(device.kind, key);
    if (spec == nullptr) fail(std::string(path), "capability_missing", "parameter is not in the stable device catalog: " + std::string(key));
    if (unit != spec->unit) fail(std::string(path), "invalid_unit", "expected unit '" + spec->unit + "' for " + device.kind + "/" + std::string(key));
    if (spec->readOnly) fail(std::string(path), "read_only_parameter", "parameter is read-only");
    if (!catalog_parameter_value_valid(*spec, value))
        fail(std::string(path), "out_of_range", "parameter value must be in [" + std::to_string(spec->min) + ", " + std::to_string(spec->max) + "] " + spec->unit + " and integer-valued when discrete");
}

void checkAutomationValue(const Device& device, std::string_view key, double value,
                          std::string_view unit, std::string_view path) {
    const auto* spec = catalog_parameter(device.kind, key);
    if (!spec) fail(std::string(path), "capability_missing", "automation target is not in the device catalog");
    if (!spec->automatable || spec->readOnly) fail(std::string(path), "not_automatable", "parameter does not support automation");
    checkParameterValue(device, key, value, unit, path);
}

void materializeParameter(Device& device, const ParamSpec& spec) {
    device.parameters.try_emplace(spec.key, spec.defaultValue);
}

void materializeAutomationParameter(Device& device, const ParamSpec& spec) {
    if (device.parameters.contains(spec.key)) return;
    double initialValue = spec.defaultValue;
    if (device.kind == "synth") {
        const auto parentKey = legacy_synth_parent_key(spec.key);
        if (!parentKey.empty()) {
            const auto parent = device.parameters.find(parentKey);
            if (parent != device.parameters.end()) initialValue = parent->second;
        }
    }
    device.parameters.try_emplace(spec.key, initialValue);
}
void storeModularPatch(Device& deviceValue, const Json& patch, std::string_view path) {
    const auto decoded = parseModularPatch(patch);
    if (!decoded) {
        const auto& issue = decoded.issues.front();
        fail(std::string(path) + "." + issue.path, issue.code, issue.message);
    }
    deviceValue.extensions.rawValues["modular_patch"] = modularPatchToJson(*decoded.graph).dump();
}
void materializeDeviceDefaults(std::map<std::string, double, std::less<>>& parameters,
                               std::string_view kind) {
    for (const auto& spec : catalog_parameters(kind)) {
        // Keep a zero-frame limiter lookahead sparse so old and new default
        // projects share the same serialized representation.
        if (kind == "limiter" && spec.key == "lookahead_frames" &&
            spec.defaultValue == 0.0)
            continue;
        parameters.emplace(spec.key, spec.defaultValue);
    }
}

bool hasId(const Project& p, std::string_view id, const Pattern* replacingControls = nullptr) {
    if (p.id == id) return true;
    for (const auto& x : p.outputs) if (x.id == id) return true;
    for (const auto& x : p.tracks) {
        if (x.id == id) return true;
        for (const auto& send : x.sends) if (send.id == id) return true;
    }
    for (const auto& x : p.devices) {
        if (x.id == id) return true;
        for (const auto& pad : x.pads) if (pad.id == id) return true;
    }
    for (const auto& x : p.patterns) {
        if (x.id == id) return true;
        for (const auto& note : x.notes) if (note.id == id) return true;
        if (&x != replacingControls) for (const auto& control : x.midiControls) if (control.id == id) return true;
    }
    for (const auto& x : p.clips) if (x.id == id) return true;
    for (const auto& x : p.automation) if (x.id == id) return true;
    for (const auto& x : p.modulations) if (x.id == id) return true;
    for (const auto& x : p.assets) if (x.id == id) return true;
    return false;
}
std::string newId(const Project& p, std::string base) {
    if (!hasId(p, base)) return base;
    for (std::uint64_t i = 2; i != std::numeric_limits<std::uint64_t>::max(); ++i) {
        auto candidate = base + "." + std::to_string(i);
        if (!hasId(p, candidate)) return candidate;
    }
    fail("id", "id_exhausted", "could not allocate a stable ID");
}
void requireFreshId(const Project& p, const std::string& id, std::string_view path,
                    const Pattern* replacingControls = nullptr) {
    if (id.empty() || id.find('/') != std::string::npos)
        fail(std::string(path), "invalid_id", "IDs must be non-empty and slash-free");
    if (hasId(p, id, replacingControls)) fail(std::string(path), "duplicate_id", "ID already exists: " + id);
}
constexpr std::string_view kNoteCommandAliases[]{"velocity_midi", "velocity_unit"};
const std::set<std::string, std::less<>> kNoteOperationFields{
    "op", "pattern_id", "patternId", "note_id", "noteId", "scope", "clip_id",
    "clipId", "new_pattern_id", "newPatternId", "new_id", "newId", "fields", "changes"
};
constexpr std::string_view kSamplePadCommandAliases[]{
    "assetId", "startFrame", "endFrame", "rootKey", "tuningCents",
    "loopStartFrame", "loopEndFrame", "fadeInFrames", "fadeOutFrames",
    "attackMs", "decayMs", "releaseMs", "pitchEnvSemitones",
    "pitchEnvDecayMs", "chokeGroup", "outputTrackId"
};
void updateExtensions(JsonExtensions& extensions, const Json& fields,
                      std::span<const std::string_view> knownFields,
                      std::span<const std::string_view> commandAliases,
                      bool nullDeletes, bool clearKnown = true) {
    if (clearKnown) {
        for (const auto key : knownFields) extensions.rawValues.erase(std::string(key));
        for (const auto key : commandAliases) extensions.rawValues.erase(std::string(key));
    }
    for (auto field = fields.begin(); field != fields.end(); ++field) {
        if (wire::contains(knownFields, field.key()) ||
            wire::contains(commandAliases, field.key())) continue;
        if (nullDeletes && field.value().is_null()) extensions.rawValues.erase(field.key());
        else extensions.rawValues[field.key()] = field.value().dump();
    }
}
Track& track(Project& p, const Json& op, std::string_view path = "track_id") {
    const auto id = text(op, {"track_id", "trackId", "id"}, path);
    auto* found = findTrack(p, id);
    if (!found) fail(std::string(path), "invalid_reference", "unknown track ID: " + id);
    return *found;
}
Pattern& pattern(Project& p, std::string_view id, std::string_view path = "pattern_id") {
    auto* found = findPattern(p, id);
    if (!found) fail(std::string(path), "invalid_reference", "unknown pattern ID: " + std::string(id));
    return *found;
}
Clip& clip(Project& p, std::string_view id, std::string_view path = "clip_id") {
    auto* found = findClip(p, id);
    if (!found) fail(std::string(path), "invalid_reference", "unknown clip ID: " + std::string(id));
    return *found;
}
Device& device(Project& p, std::string_view id, std::string_view path = "device_id") {
    auto* found = findDevice(p, id);
    if (!found) fail(std::string(path), "invalid_reference", "unknown device ID: " + std::string(id));
    return *found;
}

TrackKind trackKind(std::string_view name, std::string_view path) {
    if (name == "instrument") return TrackKind::instrument;
    if (name == "audio") return TrackKind::audio;
    if (name == "bus") return TrackKind::bus;
    if (name == "master") return TrackKind::master;
    if (name == "reference") return TrackKind::reference;
    fail(std::string(path), "invalid_value", "kind must be instrument, audio, bus, master, or reference");
}
ClipTimebase clipTimebase(std::string_view name, std::string_view path) {
    if (name == "musical") return ClipTimebase::musical;
    if (name == "absolute") return ClipTimebase::absolute;
    fail(std::string(path), "invalid_value", "timebase must be musical or absolute");
}

void checkTrackOutput(const Project& p, const Track& t, std::string_view path) {
    if (t.kind == TrackKind::reference) {
        if (!t.outputId.empty()) fail(std::string(path), "reference_routing", "reference tracks cannot be routed");
        return;
    }
    if (t.outputId.empty()) return;
    if (t.kind == TrackKind::master) {
        const auto output = std::find_if(p.outputs.begin(), p.outputs.end(), [&](const NamedOutput& item) { return item.id == t.outputId; });
        if (output == p.outputs.end()) fail(std::string(path), "invalid_reference", "master output must name a declared output");
        if (output->channels != 2) fail(std::string(path), "invalid_value", "M1 master output must be stereo");
        return;
    }
    const auto* target = findTrack(p, t.outputId);
    if (!target || target == &t || (target->kind != TrackKind::bus && target->kind != TrackKind::master))
        fail(std::string(path), "invalid_reference", "track output must reference another bus or master");
}

Note makeNote(const Project& p, const Json& src) {
    if (!src.is_object()) fail("note", "invalid_type", "note must be an object");
    Note n;
    n.id = text(src, {"id"}, "note.id");
    requireFreshId(p, n.id, "note.id");
    n.start = requiredTime(src, {"start"}, "note.start");
    n.length = requiredTime(src, {"length"}, "note.length");
    if (n.length.numerator <= 0) fail("note.length", "invalid_duration", "note length must be positive");
    const auto pitch = integer(src, {"pitch"}, "note.pitch");
    if (pitch < 0 || pitch > 127) fail("note.pitch", "out_of_range", "MIDI pitch must be in [0,127]");
    n.pitch = static_cast<std::uint8_t>(pitch);
    const auto channel = optionalInteger(src, {"channel"}, 0, "note.channel");
    if (channel < 0 || channel > 15) fail("note.channel", "out_of_range", "MIDI channel must be in [0,15]");
    n.channel = static_cast<std::uint8_t>(channel);
    n.cents = optionalNumber(src, {"cents"}, 0.0, "note.cents");
    if (src.contains("velocity_midi")) {
        const auto midi = typed<double>(src.at("velocity_midi"), "note.velocity_midi", "MIDI velocity");
        if (midi < 0 || midi > 127) fail("note.velocity_midi", "out_of_range", "MIDI velocity must be in [0,127]");
        n.velocity = midi / 127.0;
    } else {
        n.velocity = optionalNumber(src, {"velocity"}, 1.0, "note.velocity");
        const auto velocityUnit = optionalText(src, {"velocity_unit"}, "normalized", "note.velocity_unit");
        if (velocityUnit == "midi") {
            if (n.velocity < 0 || n.velocity > 127) fail("note.velocity", "out_of_range", "MIDI velocity must be in [0,127]");
            n.velocity /= 127.0;
        } else if (velocityUnit != "normalized") fail("note.velocity_unit", "invalid_unit", "velocity unit must be normalized or midi");
    }
    if (n.velocity < 0.0 || n.velocity > 1.0) fail("note.velocity", "out_of_range", "normalized velocity must be in [0,1]");
    updateExtensions(n.extensions, src, wire::note, kNoteCommandAliases, false);
    return n;
}

Json canonicalFields(const Json& input, std::initializer_list<std::pair<std::string_view, std::string_view>> aliases) {
    if (!input.is_object()) fail("fields", "invalid_type", "fields must be an object");
    Json out = input;
    for (const auto& [camel, snake] : aliases) {
        if (input.contains(camel) && !input.contains(snake)) out[std::string(snake)] = input.at(camel);
    }
    return out;
}
// The result borrows the operation or one of its members; only lvalues are accepted.
const Json& fieldsFor(std::reference_wrapper<const Json> source) {
    const Json& op = source.get();
    if (const auto* f = lookup(op, {"fields", "changes"})) {
        if (!f->is_object()) fail("fields", "invalid_type", "fields must be an object");
        return *f;
    }
    return op;
}
void updateTrack(Track& t, const Json& raw) {
    const Json f = canonicalFields(raw, {{"outputId", "output_id"}, {"deviceIds", "device_ids"}, {"faderDb", "fader_db"}});
    if (f.contains("name")) t.name = typed<std::string>(f.at("name"), "fields.name", "string");
    if (f.contains("kind")) t.kind = trackKind(typed<std::string>(f.at("kind"), "fields.kind", "string"), "fields.kind");
    if (f.contains("order")) {
        const auto n = typed<std::int64_t>(f.at("order"), "fields.order", "integer");
        if (n < std::numeric_limits<std::int32_t>::min() || n > std::numeric_limits<std::int32_t>::max()) fail("fields.order", "out_of_range", "order exceeds int32 range");
        t.order = static_cast<std::int32_t>(n);
    }
    if (f.contains("enabled")) t.enabled = typed<bool>(f.at("enabled"), "fields.enabled", "boolean");
    if (f.contains("muted")) t.muted = typed<bool>(f.at("muted"), "fields.muted", "boolean");
    if (f.contains("solo")) t.solo = typed<bool>(f.at("solo"), "fields.solo", "boolean");
    if (f.contains("output_id")) t.outputId = typed<std::string>(f.at("output_id"), "fields.output_id", "string");
    if (f.contains("device_ids")) t.deviceIds = typed<std::vector<Id>>(f.at("device_ids"), "fields.device_ids", "array of IDs");
    if (f.contains("fader_db")) t.faderDb = typed<double>(f.at("fader_db"), "fields.fader_db", "number");
    if (f.contains("pan")) {
        t.pan = typed<double>(f.at("pan"), "fields.pan", "number");
        if (t.pan < -1.0 || t.pan > 1.0) fail("fields.pan", "out_of_range", "pan must be in [-1,1]");
    }
    if (f.contains("color")) {
        if (f.at("color").is_null()) t.color.reset();
        else t.color = typed<std::string>(f.at("color"), "fields.color", "string or null");
    }
}
void updateClip(Clip& c, const Json& raw, const Project& p) {
    const Json f = canonicalFields(raw, {{"trackId", "track_id"}, {"patternId", "pattern_id"}, {"assetId", "asset_id"}, {"sourceOffset", "source_offset"}, {"sourceStartFrame", "source_start_frame"}, {"sourceEndFrame", "source_end_frame"}, {"absoluteFrameAnchor", "absolute_frame_anchor"}, {"absoluteDurationFrames", "absolute_duration_frames"}});
    const auto previousTimebase = c.timebase;
    const auto previousStart = c.start;
    const auto previousLength = c.length;
    if (f.contains("track_id")) c.trackId = typed<std::string>(f.at("track_id"), "fields.track_id", "string");
    std::optional<MusicalTime> requestedStart;
    if (f.contains("start")) requestedStart = timeValue(f.at("start"), "fields.start");
    std::optional<MusicalTime> requestedLength;
    if (f.contains("length")) {
        requestedLength = timeValue(f.at("length"), "fields.length");
        if (requestedLength->numerator <= 0) fail("fields.length", "invalid_duration", "clip length must be positive");
    }
    if (f.contains("timebase")) c.timebase = clipTimebase(typed<std::string>(f.at("timebase"), "fields.timebase", "string"), "fields.timebase");
    if (f.contains("pattern_id")) c.patternId = typed<std::string>(f.at("pattern_id"), "fields.pattern_id", "string");
    if (f.contains("asset_id")) c.assetId = typed<std::string>(f.at("asset_id"), "fields.asset_id", "string");
    if (f.contains("source_offset")) c.sourceOffset = timeValue(f.at("source_offset"), "fields.source_offset");
    if (f.contains("source_start_frame")) c.sourceStartFrame = typed<std::uint64_t>(f.at("source_start_frame"), "fields.source_start_frame", "unsigned integer");
    if (f.contains("source_end_frame")) c.sourceEndFrame = typed<std::uint64_t>(f.at("source_end_frame"), "fields.source_end_frame", "unsigned integer");
    const bool hasFrameAnchor = f.contains("absolute_frame_anchor");
    const bool hasFrameDuration = f.contains("absolute_duration_frames");
    const auto requestedFrameAnchor = hasFrameAnchor
        ? std::optional<std::uint64_t>(typed<std::uint64_t>(f.at("absolute_frame_anchor"),
              "fields.absolute_frame_anchor", "unsigned integer"))
        : std::nullopt;
    const auto requestedFrameDuration = hasFrameDuration
        ? std::optional<std::uint64_t>(typed<std::uint64_t>(f.at("absolute_duration_frames"),
              "fields.absolute_duration_frames", "unsigned integer"))
        : std::nullopt;
    if (c.timebase == ClipTimebase::absolute) {
        const bool timingChanged = hasFrameAnchor || hasFrameDuration ||
            requestedStart.has_value() || requestedLength.has_value() ||
            c.timebase != previousTimebase;
        if (timingChanged) {
            const TimelineClock clock(p, 0);
            std::uint64_t anchor = c.absoluteFrameAnchor;
            if (requestedFrameAnchor)
                anchor = *requestedFrameAnchor;
            else if (requestedStart)
                anchor = frameAt(clock, *requestedStart, "fields.start");
            else if (previousTimebase != ClipTimebase::absolute)
                anchor = frameAt(clock, previousStart, "fields.start");
            c.absoluteFrameAnchor = anchor;
            if (requestedFrameDuration)
                c.absoluteDurationFrames = *requestedFrameDuration;
            std::optional<MusicalTime> musicalStart;
            if (!requestedFrameAnchor) {
                if (requestedStart) musicalStart = requestedStart;
                else if (previousTimebase != ClipTimebase::absolute) musicalStart = previousStart;
            }
            if (requestedFrameDuration) {
                setAbsoluteClipPosition(c, anchor, clock, "fields");
            } else if (requestedLength) {
                setAbsoluteClipLength(c, musicalStart, *requestedLength, clock, "fields.length");
            } else if (previousTimebase != ClipTimebase::absolute) {
                setAbsoluteClipLength(c, musicalStart, previousLength, clock, "fields.length");
            } else {
                setAbsoluteClipPosition(c, anchor, clock, "fields");
            }
        }
    } else {
        if ((requestedFrameAnchor && *requestedFrameAnchor != 0) ||
            (requestedFrameDuration && *requestedFrameDuration != 0))
            fail("fields.timebase", "invalid_timebase",
                 "musical-time clips require zero absolute frame fields");
        const bool returningToMusical = previousTimebase == ClipTimebase::absolute;
        if (returningToMusical && (!requestedStart || !requestedLength)) {
            const TimelineClock clock(p, 0);
            setAbsoluteClipPosition(c, c.absoluteFrameAnchor, clock, "fields");
        }
        if (returningToMusical || hasFrameAnchor || hasFrameDuration) {
            c.absoluteFrameAnchor = 0;
            c.absoluteDurationFrames = 0;
        }
        if (requestedStart) c.start = *requestedStart;
        if (requestedLength) c.length = *requestedLength;
    }
    if (f.contains("loop")) c.loop = typed<bool>(f.at("loop"), "fields.loop", "boolean");
    if (f.contains("transpose")) c.transpose = typed<std::int32_t>(f.at("transpose"), "fields.transpose", "integer");
    if (f.contains("gain")) c.gain = typed<double>(f.at("gain"), "fields.gain", "number");
}
void updateNote(Note& n, const Json& fields) {
    if (!fields.is_object()) fail("fields", "invalid_type", "fields must be an object");
    if (fields.contains("start")) {
        n.start = timeValue(fields.at("start"), "fields.start");
    }
    if (fields.contains("length")) {
        n.length = timeValue(fields.at("length"), "fields.length");
        if (n.length.numerator <= 0) fail("fields.length", "invalid_duration", "note length must be positive");
    }
    if (fields.contains("pitch")) {
        const auto p = typed<std::int64_t>(fields.at("pitch"), "fields.pitch", "MIDI pitch");
        if (p < 0 || p > 127) fail("fields.pitch", "out_of_range", "MIDI pitch must be in [0,127]");
        n.pitch = static_cast<std::uint8_t>(p);
    }
    if (fields.contains("cents")) {
        n.cents = typed<double>(fields.at("cents"), "fields.cents", "number");
    }
    if (fields.contains("velocity_midi")) {
        const double midi = typed<double>(fields.at("velocity_midi"), "fields.velocity_midi", "MIDI velocity");
        if (midi < 0 || midi > 127) fail("fields.velocity_midi", "out_of_range", "MIDI velocity must be in [0,127]");
        n.velocity = midi / 127.0;
    } else if (fields.contains("velocity")) {
        double value = typed<double>(fields.at("velocity"), "fields.velocity", "number");
        const auto unit = optionalText(fields, {"velocity_unit"}, "normalized", "fields.velocity_unit");
        if (unit == "midi") {
            if (value < 0 || value > 127) fail("fields.velocity", "out_of_range", "MIDI velocity must be in [0,127]");
            value /= 127.0;
        } else if (unit != "normalized") fail("fields.velocity_unit", "invalid_unit", "velocity unit must be normalized or midi");
        n.velocity = value;
    }
    if (n.velocity < 0.0 || n.velocity > 1.0) fail("fields.velocity", "out_of_range", "normalized velocity must be in [0,1]");
    if (fields.contains("velocity") || fields.contains("velocity_midi")) {
        n.extensions.rawValues.erase("velocity_midi");
        n.extensions.rawValues.erase("velocity_unit");
    }
    if (fields.contains("channel")) {
        const auto channel = typed<std::int64_t>(fields.at("channel"), "fields.channel", "MIDI channel");
        if (channel < 0 || channel > 15) fail("fields.channel", "out_of_range", "MIDI channel must be in [0,15]");
        n.channel = static_cast<std::uint8_t>(channel);
    }
    updateExtensions(n.extensions, fields, wire::note, kNoteCommandAliases, false, false);
}

bool samplerKind(std::string_view kind) noexcept {
    return kind == "sampler" || kind == "drums";
}

const Asset* findAsset(const Project& p, std::string_view id) noexcept {
    const auto it = std::find_if(p.assets.begin(), p.assets.end(), [id](const Asset& item) { return item.id == id; });
    return it == p.assets.end() ? nullptr : &*it;
}

const Track* deviceOwnerTrack(const Project& p, const Device& d) noexcept {
    for (const auto& t : p.tracks)
        if (std::find(t.deviceIds.begin(), t.deviceIds.end(), d.id) != t.deviceIds.end()) return &t;
    return nullptr;
}

void validateSamplePad(const Project& p, const Device& d, const SamplePad& pad,
                       std::string_view path) {
    if (!samplerKind(d.kind)) fail(std::string(path), "invalid_device_kind", "pads are supported only by sampler and drums devices");
    if (pad.key > 127) fail(std::string(path) + ".key", "out_of_range", "pad MIDI key must be in [0,127]");
    if (pad.rootKey > 127) fail(std::string(path) + ".root_key", "out_of_range", "pad root key must be in [0,127]");
    if (pad.endFrame <= pad.startFrame) fail(std::string(path) + ".end_frame", "invalid_sample_range", "slice must be a non-empty [start_frame,end_frame) range");
    const auto* asset = findAsset(p, pad.assetId);
    if (!asset) fail(std::string(path) + ".asset_id", "invalid_reference", "unknown Project asset ID: " + pad.assetId);
    if (!asset->frames) fail(std::string(path) + ".asset_id", "invalid_asset", "sampler asset must declare original frame count");
    if (pad.endFrame > asset->frames) fail(std::string(path) + ".end_frame", "out_of_range", "slice end frame exceeds source asset");
    if (pad.loop && (pad.loopStartFrame < pad.startFrame || pad.loopEndFrame > pad.endFrame ||
                     pad.loopStartFrame >= pad.loopEndFrame))
        fail(std::string(path) + ".loop_start_frame", "invalid_loop_range", "loop must be a non-empty subrange of the pad slice");
    const auto sliceLength = pad.endFrame - pad.startFrame;
    if (pad.fadeInFrames > sliceLength || pad.fadeOutFrames > sliceLength)
        fail(std::string(path), "out_of_range", "fade frame counts cannot exceed the sample slice length");
    if (!std::isfinite(pad.tuningCents) || !std::isfinite(pad.gain) || pad.gain < 0.0)
        fail(std::string(path), "invalid_value", "tuning must be finite and gain finite/non-negative");
    if (!std::isfinite(pad.attackMs) || pad.attackMs < 0.0 ||
        !std::isfinite(pad.decayMs) || pad.decayMs < 0.0 ||
        !std::isfinite(pad.releaseMs) || pad.releaseMs < 0.0 ||
        !std::isfinite(pad.pitchEnvDecayMs) || pad.pitchEnvDecayMs < 0.0 ||
        !std::isfinite(pad.sustain) || pad.sustain < 0.0 || pad.sustain > 1.0 ||
        !std::isfinite(pad.pitchEnvSemitones))
        fail(std::string(path), "invalid_envelope", "pad envelope values are outside their finite domains");
    if (!pad.outputTrackId.empty()) {
        const auto* output = findTrack(p, pad.outputTrackId);
        if (!output || output->kind != TrackKind::bus)
            fail(std::string(path) + ".output_track_id", "invalid_reference", "pad output must reference an existing bus track");
        const auto* owner = deviceOwnerTrack(p, d);
        if (owner && owner->id == output->id)
            fail(std::string(path) + ".output_track_id", "routing_cycle", "pad cannot route back to its owning track");
    }
}

SamplePad makeSamplePad(const Project& p, const Device& d, const Json& body,
                        std::string_view path, std::string_view fallbackAsset = {}) {
    if (!body.is_object()) fail(std::string(path), "invalid_type", "pad must be a JSON object");
    SamplePad pad;
    pad.id = text(body, {"id"}, std::string(path) + ".id");
    requireFreshId(p, pad.id, std::string(path) + ".id");
    const auto key = integer(body, {"key"}, std::string(path) + ".key");
    if (key < 0 || key > 127) fail(std::string(path) + ".key", "out_of_range", "pad MIDI key must be in [0,127]");
    pad.key = static_cast<std::uint8_t>(key);
    pad.assetId = optionalText(body, {"asset_id", "assetId"}, std::string(fallbackAsset), std::string(path) + ".asset_id");
    if (pad.assetId.empty()) fail(std::string(path) + ".asset_id", "missing_field", "pad must bind an existing Project asset ID");
    pad.startFrame = typed<std::uint64_t>(required(body, {"start_frame", "startFrame"}, std::string(path) + ".start_frame"), std::string(path) + ".start_frame", "unsigned integer");
    pad.endFrame = typed<std::uint64_t>(required(body, {"end_frame", "endFrame"}, std::string(path) + ".end_frame"), std::string(path) + ".end_frame", "unsigned integer");
    const auto rootKey = optionalInteger(body, {"root_key", "rootKey"}, 60, std::string(path) + ".root_key");
    if (rootKey < 0 || rootKey > 127) fail(std::string(path) + ".root_key", "out_of_range", "pad root key must be in [0,127]");
    pad.rootKey = static_cast<std::uint8_t>(rootKey);
    pad.tuningCents = optionalNumber(body, {"tuning_cents", "tuningCents"}, 0.0, std::string(path) + ".tuning_cents");
    pad.gain = optionalNumber(body, {"gain"}, 1.0, std::string(path) + ".gain");
    pad.loop = optionalBool(body, {"loop"}, false, std::string(path) + ".loop");
    pad.loopStartFrame = typed<std::uint64_t>(body.value("loop_start_frame", body.value("loopStartFrame", Json(0))), std::string(path) + ".loop_start_frame", "unsigned integer");
    pad.loopEndFrame = typed<std::uint64_t>(body.value("loop_end_frame", body.value("loopEndFrame", Json(0))), std::string(path) + ".loop_end_frame", "unsigned integer");
    if (pad.loop && pad.loopStartFrame == 0 && pad.loopEndFrame == 0) {
        pad.loopStartFrame = pad.startFrame;
        pad.loopEndFrame = pad.endFrame;
    }
    pad.fadeInFrames = typed<std::uint64_t>(body.value("fade_in_frames", body.value("fadeInFrames", Json(0))), std::string(path) + ".fade_in_frames", "unsigned integer");
    pad.fadeOutFrames = typed<std::uint64_t>(body.value("fade_out_frames", body.value("fadeOutFrames", Json(0))), std::string(path) + ".fade_out_frames", "unsigned integer");
    pad.attackMs = optionalNumber(body, {"attack_ms", "attackMs"}, 0.0, std::string(path) + ".attack_ms");
    pad.decayMs = optionalNumber(body, {"decay_ms", "decayMs"}, 0.0, std::string(path) + ".decay_ms");
    pad.sustain = optionalNumber(body, {"sustain"}, 1.0, std::string(path) + ".sustain");
    pad.releaseMs = optionalNumber(body, {"release_ms", "releaseMs"}, 0.0, std::string(path) + ".release_ms");
    pad.pitchEnvSemitones = optionalNumber(body, {"pitch_env_semitones", "pitchEnvSemitones"}, 0.0, std::string(path) + ".pitch_env_semitones");
    pad.pitchEnvDecayMs = optionalNumber(body, {"pitch_env_decay_ms", "pitchEnvDecayMs"}, 0.0, std::string(path) + ".pitch_env_decay_ms");
    pad.chokeGroup = optionalText(body, {"choke_group", "chokeGroup"}, {}, std::string(path) + ".choke_group");
    pad.outputTrackId = optionalText(body, {"output_track_id", "outputTrackId"}, {}, std::string(path) + ".output_track_id");
    validateSamplePad(p, d, pad, path);
    updateExtensions(pad.extensions, body, wire::samplePad, kSamplePadCommandAliases, false);
    return pad;
}

void addDeviceAsset(Device& d, const Project& p, std::string_view assetId, std::string_view path) {
    if (!findAsset(p, assetId)) fail(std::string(path), "invalid_reference", "unknown Project asset ID: " + std::string(assetId));
    d.assetIds.emplace_back(assetId);
    normalizeDeviceAssetIds(d);
}

std::pair<std::string, std::string> modulationSourceAddress(const Json& object,
                                                             std::string_view path,
                                                             std::string_view fallbackDevice = {},
                                                             std::string_view fallbackPort = "out") {
    std::string deviceId(fallbackDevice);
    std::string port(fallbackPort);
    if (const auto* source = lookup(object, {"source"})) {
        const auto address = typed<std::string>(*source, std::string(path) + ".source", "deviceID/port address");
        const auto slash = address.find('/');
        if (slash == std::string::npos) {
            deviceId = address;
            port = optionalText(object, {"source_port", "sourcePort"}, "out", std::string(path) + ".source_port");
        } else {
            if (slash == 0 || slash + 1 >= address.size() || address.find('/', slash + 1) != std::string::npos)
                fail(std::string(path) + ".source", "invalid_address", "source must be exactly deviceID/port");
            deviceId = address.substr(0, slash);
            port = address.substr(slash + 1);
            if (hasAny(object, {"source_port", "sourcePort"})) {
                const auto explicitPort = text(object, {"source_port", "sourcePort"}, std::string(path) + ".source_port");
                if (explicitPort != port) fail(std::string(path) + ".source_port", "invalid_address", "source port conflicts with source address");
            }
        }
    } else {
        if (hasAny(object, {"source_device_id", "sourceDeviceId"}))
            deviceId = text(object, {"source_device_id", "sourceDeviceId"}, std::string(path) + ".source_device_id");
        if (hasAny(object, {"source_port", "sourcePort"}))
            port = text(object, {"source_port", "sourcePort"}, std::string(path) + ".source_port");
    }
    if (deviceId.empty() || deviceId.find('/') != std::string::npos)
        fail(std::string(path) + ".source", "invalid_address", "source device ID must be non-empty and slash-free");
    if (port.empty() || port.find('/') != std::string::npos)
        fail(std::string(path) + ".source_port", "invalid_address", "source port must be non-empty and slash-free");
    return {std::move(deviceId), std::move(port)};
}

const CatalogModulationSource& requireGlobalModulationSource(const Project& p,
                                                             std::string_view deviceId,
                                                             std::string_view port,
                                                             std::string_view path) {
    const auto* sourceDevice = findDevice(p, deviceId);
    if (!sourceDevice) fail(std::string(path), "invalid_reference", "unknown modulation source device: " + std::string(deviceId));
    const auto* source = catalog_modulation_source(sourceDevice->kind, port);
    if (!source) fail(std::string(path), "capability_missing", "source port is not a global modulation output for device kind " + sourceDevice->kind);
    if (source->unit != "normalized")
        fail(std::string(path), "invalid_unit", "global modulation output ports must be normalized");
    return *source;
}
void requireUniquePadKey(const Device& d, std::uint8_t key,
                         std::string_view exceptId, std::string_view path) {
    for (const auto& pad : d.pads)
        if (pad.id != exceptId && pad.key == key)
            fail(std::string(path), "duplicate_pad_key", "MIDI key is already assigned in this device");
}

void updateSamplePad(const Project& p, Device& d, SamplePad& pad,
                     const Json& raw, std::string_view path) {
    const Json fields = canonicalFields(raw, {
        {"assetId", "asset_id"}, {"startFrame", "start_frame"}, {"endFrame", "end_frame"},
        {"rootKey", "root_key"}, {"tuningCents", "tuning_cents"},
        {"loopStartFrame", "loop_start_frame"}, {"loopEndFrame", "loop_end_frame"},
        {"fadeInFrames", "fade_in_frames"}, {"fadeOutFrames", "fade_out_frames"},
        {"attackMs", "attack_ms"}, {"decayMs", "decay_ms"}, {"releaseMs", "release_ms"},
        {"pitchEnvSemitones", "pitch_env_semitones"}, {"pitchEnvDecayMs", "pitch_env_decay_ms"},
        {"chokeGroup", "choke_group"}, {"outputTrackId", "output_track_id"}
    });
    if (fields.contains("id")) fail(std::string(path) + ".id", "immutable_id", "pad IDs are stable and cannot be changed");
    if (fields.contains("key")) {
        const auto key = typed<std::int64_t>(fields.at("key"), std::string(path) + ".key", "MIDI key");
        if (key < 0 || key > 127) fail(std::string(path) + ".key", "out_of_range", "pad MIDI key must be in [0,127]");
        pad.key = static_cast<std::uint8_t>(key);
    }
    if (fields.contains("asset_id")) pad.assetId = typed<std::string>(fields.at("asset_id"), std::string(path) + ".asset_id", "asset ID");
    if (fields.contains("start_frame")) pad.startFrame = typed<std::uint64_t>(fields.at("start_frame"), std::string(path) + ".start_frame", "unsigned integer");
    if (fields.contains("end_frame")) pad.endFrame = typed<std::uint64_t>(fields.at("end_frame"), std::string(path) + ".end_frame", "unsigned integer");
    if (fields.contains("root_key")) {
        const auto key = typed<std::int64_t>(fields.at("root_key"), std::string(path) + ".root_key", "MIDI key");
        if (key < 0 || key > 127) fail(std::string(path) + ".root_key", "out_of_range", "root key must be in [0,127]");
        pad.rootKey = static_cast<std::uint8_t>(key);
    }
    if (fields.contains("tuning_cents")) pad.tuningCents = typed<double>(fields.at("tuning_cents"), std::string(path) + ".tuning_cents", "number");
    if (fields.contains("gain")) pad.gain = typed<double>(fields.at("gain"), std::string(path) + ".gain", "number");
    if (fields.contains("loop_start_frame")) pad.loopStartFrame = typed<std::uint64_t>(fields.at("loop_start_frame"), std::string(path) + ".loop_start_frame", "unsigned integer");
    if (fields.contains("loop_end_frame")) pad.loopEndFrame = typed<std::uint64_t>(fields.at("loop_end_frame"), std::string(path) + ".loop_end_frame", "unsigned integer");
    if (fields.contains("loop")) pad.loop = typed<bool>(fields.at("loop"), std::string(path) + ".loop", "boolean");
    if (pad.loop && pad.loopStartFrame == 0 && pad.loopEndFrame == 0 && pad.startFrame < pad.endFrame) {
        pad.loopStartFrame = pad.startFrame;
        pad.loopEndFrame = pad.endFrame;
    }
    if (fields.contains("fade_in_frames")) pad.fadeInFrames = typed<std::uint64_t>(fields.at("fade_in_frames"), std::string(path) + ".fade_in_frames", "unsigned integer");
    if (fields.contains("fade_out_frames")) pad.fadeOutFrames = typed<std::uint64_t>(fields.at("fade_out_frames"), std::string(path) + ".fade_out_frames", "unsigned integer");
    if (fields.contains("attack_ms")) pad.attackMs = typed<double>(fields.at("attack_ms"), std::string(path) + ".attack_ms", "number");
    if (fields.contains("decay_ms")) pad.decayMs = typed<double>(fields.at("decay_ms"), std::string(path) + ".decay_ms", "number");
    if (fields.contains("sustain")) pad.sustain = typed<double>(fields.at("sustain"), std::string(path) + ".sustain", "number");
    if (fields.contains("release_ms")) pad.releaseMs = typed<double>(fields.at("release_ms"), std::string(path) + ".release_ms", "number");
    if (fields.contains("pitch_env_semitones")) pad.pitchEnvSemitones = typed<double>(fields.at("pitch_env_semitones"), std::string(path) + ".pitch_env_semitones", "number");
    if (fields.contains("pitch_env_decay_ms")) pad.pitchEnvDecayMs = typed<double>(fields.at("pitch_env_decay_ms"), std::string(path) + ".pitch_env_decay_ms", "number");
    if (fields.contains("choke_group")) pad.chokeGroup = typed<std::string>(fields.at("choke_group"), std::string(path) + ".choke_group", "string");
    if (fields.contains("output_track_id")) {
        if (fields.at("output_track_id").is_null()) pad.outputTrackId.clear();
        else pad.outputTrackId = typed<std::string>(fields.at("output_track_id"), std::string(path) + ".output_track_id", "bus track ID or null");
    }
    requireUniquePadKey(d, pad.key, pad.id, std::string(path) + ".key");
    validateSamplePad(p, d, pad, path);
    updateExtensions(pad.extensions, fields, wire::samplePad, kSamplePadCommandAliases, true);
}

std::string scopeOf(const Json& op) {
    const auto* value = lookup(op, {"scope"});
    if (!value) fail("scope", "missing_field", "scope is required: use shared or clip");
    const auto scope = typed<std::string>(*value, "scope", "string");
    if (scope == "this_copy") return "clip";
    if (scope != "shared" && scope != "clip") fail("scope", "invalid_scope", "scope must be shared or clip/this_copy");
    return scope;
}
std::string copyScopeOf(const Json& op) {
    const auto* value = lookup(op, {"scope"});
    if (!value) fail("scope", "missing_field", "scope is required: use shared or independent");
    const auto scope = typed<std::string>(*value, "scope", "string");
    if (scope == "independent" || scope == "this_copy" || scope == "clip") return "independent";
    if (scope == "shared") return scope;
    fail("scope", "invalid_scope", "scope must be shared or independent/this_copy");
}
MidiControlPoint makeMidiControl(const Project& p, const Json& src, std::string_view path,
                                 const Pattern* replacingControls = nullptr) {
    if (!src.is_object()) fail(std::string(path), "invalid_type", "MIDI control must be an object");
    MidiControlPoint point;
    point.id = text(src, {"id"}, std::string(path) + ".id");
    requireFreshId(p, point.id, std::string(path) + ".id", replacingControls);
    point.at = requiredTime(src, {"at"}, std::string(path) + ".at");
    const auto kind = text(src, {"kind"}, std::string(path) + ".kind");
    if (kind == "cc") point.kind = MidiControlKind::controlChange;
    else if (kind == "pitch_bend") point.kind = MidiControlKind::pitchBend;
    else fail(std::string(path) + ".kind", "invalid_value", "kind must be cc or pitch_bend");
    const auto channel = integer(src, {"channel"}, std::string(path) + ".channel");
    if (channel < 0 || channel > 15) fail(std::string(path) + ".channel", "out_of_range", "MIDI channel must be in [0,15]");
    point.channel = static_cast<std::uint8_t>(channel);
    const auto controller = integer(src, {"controller"}, std::string(path) + ".controller");
    if (controller < 0 || controller > 127) fail(std::string(path) + ".controller", "out_of_range", "MIDI controller must be in [0,127]");
    point.controller = static_cast<std::uint8_t>(controller);
    const auto value = integer(src, {"value"}, std::string(path) + ".value");
    const auto maximum = point.kind == MidiControlKind::controlChange ? 127 : 16383;
    if (value < 0 || value > maximum)
        fail(std::string(path) + ".value", "out_of_range", point.kind == MidiControlKind::controlChange ?
             "control-change value must be in [0,127]" : "pitch-bend value must be in [0,16383]");
    point.value = static_cast<std::uint16_t>(value);
    if (point.kind == MidiControlKind::pitchBend && point.controller != 0)
        fail(std::string(path) + ".controller", "invalid_value", "pitch-bend controller must be zero");
    for (auto field = src.begin(); field != src.end(); ++field)
        if (!wire::contains(wire::midiControlPoint, field.key()))
            point.extensions.rawValues[field.key()] = field.value().dump();
    return point;
}
std::vector<MidiControlPoint> makeMidiControls(const Project& p, const Json& values,
                                               std::string_view path,
                                               const Pattern* replacingControls = nullptr) {
    if (!values.is_array()) fail(std::string(path), "invalid_type", "midi_controls must be an array");
    std::vector<MidiControlPoint> result;
    result.reserve(values.size());
    std::set<std::string, std::less<>> ids;
    std::optional<MusicalTime> previous;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const std::string itemPath = std::string(path) + "[" + std::to_string(i) + "]";
        auto point = makeMidiControl(p, values[i], itemPath, replacingControls);
        if (!ids.insert(point.id).second)
            fail(itemPath + ".id", "duplicate_id", "Pattern contains duplicate MIDI control ID: " + point.id);
        if (previous && point.at < *previous)
            fail(itemPath + ".at", "unsorted_midi_controls", "MIDI controls must be ordered by time");
        previous = point.at;
        result.push_back(std::move(point));
    }
    return result;
}
void remapPatternControlIds(const Project& p, Pattern& clone) {
    std::set<std::string, std::less<>> ids;
    for (auto& point : clone.midiControls) {
        point.id = clone.id + "." + point.id;
        if (!ids.insert(point.id).second || hasId(p, point.id))
            fail("id", "duplicate_id", "derived MIDI control ID already exists: " + point.id);
    }
}
Pattern& scopedPattern(Project& p, const Json& op, const std::string& patternId,
                       std::string_view noteId, std::string& mappedNoteId) {
    auto& source = pattern(p, patternId);
    const auto scope = scopeOf(op);
    if (scope == "shared") {
        mappedNoteId = std::string(noteId);
        return source;
    }
    const auto clipId = text(op, {"clip_id", "clipId"}, "clip_id");
    auto& targetClip = clip(p, clipId);
    if (targetClip.patternId != patternId) fail("clip_id", "invalid_reference", "clip does not reference the selected source pattern");
    const auto newPatternId = text(op, {"new_pattern_id", "newPatternId"}, "new_pattern_id");
    requireFreshId(p, newPatternId, "new_pattern_id");
    Pattern clone = source;
    clone.id = newPatternId;
    remapPatternControlIds(p, clone);
    for (auto& n : clone.notes) {
        const auto old = n.id;
        n.id = newPatternId + "." + old;
        if (hasId(p, n.id)) fail("new_pattern_id", "duplicate_id", "derived note ID already exists: " + n.id);
        if (old == noteId) mappedNoteId = n.id;
    }
    if (mappedNoteId.empty()) fail("note_id", "invalid_reference", "unknown note ID in pattern: " + std::string(noteId));
    targetClip.patternId = newPatternId;
    p.patterns.push_back(std::move(clone));
    return p.patterns.back();
}

void validateRouting(const Project& p, std::size_t opIndex, std::vector<OperationIssue>& errors) {
    std::map<std::string, std::vector<std::string>, std::less<>> edges;
    for (const auto& t : p.tracks) {
        if (!t.outputId.empty() && findTrack(p, t.outputId)) edges[t.id].push_back(t.outputId);
        for (const auto& send : t.sends) if (findTrack(p, send.targetTrackId)) edges[t.id].push_back(send.targetTrackId);
        for (const auto& deviceId : t.deviceIds) {
            const auto* d = findDevice(p, deviceId);
            if (!d) continue;
            for (const auto& pad : d->pads)
                if (!pad.outputTrackId.empty() && findTrack(p, pad.outputTrackId)) edges[t.id].push_back(pad.outputTrackId);
        }
    }
    for (const auto& d : p.devices) {
        if (d.sidechainTrackId.empty()) continue;
        const auto* owner = deviceOwnerTrack(p, d);
        if (owner && findTrack(p, d.sidechainTrackId)) edges[d.sidechainTrackId].push_back(owner->id);
    }
    std::map<std::string, int, std::less<>> color;
    std::function<bool(const std::string&)> visit = [&](const std::string& id) {
        color[id] = 1;
        for (const auto& to : edges[id]) {
            if (color[to] == 1) return false;
            if (color[to] == 0 && !visit(to)) return false;
        }
        color[id] = 2;
        return true;
    };
    for (const auto& [id, unused] : edges) {
        (void)unused;
        if (color[id] == 0 && !visit(id)) {
            errors.push_back({"tracks", "cyclic_routing", "routing graph contains a cycle", opIndex});
            return;
        }
    }
}
void validateModulationGraph(const Project& p, std::size_t opIndex, std::vector<OperationIssue>& errors) {
    std::map<std::string, std::vector<std::string>, std::less<>> edges;
    for (const auto& m : p.modulations) edges[m.sourceDeviceId].push_back(m.target.deviceId);
    std::map<std::string, int, std::less<>> color;
    std::function<bool(const std::string&)> visit = [&](const std::string& id) {
        color[id] = 1;
        for (const auto& to : edges[id]) {
            if (color[to] == 1) return false;
            if (color[to] == 0 && !visit(to)) return false;
        }
        color[id] = 2;
        return true;
    };
    for (const auto& [id, unused] : edges) {
        (void)unused;
        if (color[id] == 0 && !visit(id)) {
            errors.push_back({"modulations", "cyclic_modulation", "modulation graph contains a cycle", opIndex});
            return;
        }
    }
}

void ensureMaster(Project& p) {
    const auto playable = std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return t.kind != TrackKind::reference; });
    if (!playable || std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& t) { return t.kind == TrackKind::master; })) return;
    Track master;
    master.id = newId(p, p.id.empty() ? "master" : p.id + ".master");
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 0;
    for (const auto& t : p.tracks) master.order = std::max(master.order, static_cast<std::int32_t>(t.order + (t.order < std::numeric_limits<std::int32_t>::max())));
    p.tracks.push_back(std::move(master));
}

void clearTrackInboundReferences(Project& p, const Id& id) {
    std::erase_if(p.clips, [&](const Clip& clip) { return clip.trackId == id; });
    for (auto& track : p.tracks) {
        if (track.outputId == id) track.outputId.clear();
        std::erase_if(track.sends, [&](const Send& send) { return send.targetTrackId == id; });
    }
    for (auto& device : p.devices) {
        if (device.sidechainTrackId == id) device.sidechainTrackId.clear();
        for (auto& pad : device.pads) {
            if (pad.outputTrackId != id) continue;
            pad.outputTrackId.clear();
            pad.extensions.rawValues.erase("output_track_id");
            pad.extensions.rawValues.erase("outputTrackId");
        }
    }
}

void clearDeviceInboundReferences(Project& p, const std::set<std::string>& ids) {
    if (ids.empty()) return;
    for (auto& track : p.tracks) {
        std::erase_if(track.deviceIds, [&](const Id& id) { return ids.contains(id); });
    }
    std::erase_if(p.automation, [&](const Automation& lane) { return ids.contains(lane.target.deviceId); });
    std::erase_if(p.modulations, [&](const Modulation& modulation) {
        return ids.contains(modulation.sourceDeviceId) || ids.contains(modulation.target.deviceId);
    });
}

void validateDeviceKindReferences(const Project& p, const Device& device,
                                  std::string_view newKind, bool changesKind) {
    for (const auto& modulation : p.modulations) {
        if (modulation.sourceDeviceId == device.id &&
            !catalog_modulation_source(newKind, modulation.sourcePort))
            fail("fields.kind", "dependency_exists",
                 "device kind change would invalidate modulation source port: " + modulation.sourcePort);
        if (modulation.target.deviceId != device.id) continue;
        const auto* targetSpec = catalog_parameter(newKind, modulation.target.key);
        if (!targetSpec || !targetSpec->automatable || targetSpec->readOnly)
            fail("fields.kind", "dependency_exists",
                 "device kind change would invalidate modulation target: " + modulation.target.key);
    }
    if (!device.sidechainTrackId.empty() &&
        !detail::supports_direct_device_sidechain(newKind))
        fail("fields.kind", "dependency_exists",
             "device kind change would make sidechain input unsupported for kind: " + std::string(newKind));
    if (!changesKind) return;
    for (const auto& lane : p.automation) {
        if (lane.target.deviceId != device.id) continue;
        const auto* spec = catalog_parameter(newKind, lane.target.key);
        if (!spec)
            fail("fields.kind", "dependency_exists",
                 "device kind change would invalidate automation lane " + lane.id +
                     " target parameter: " + lane.target.key);
        const auto* oldSpec = catalog_parameter(device.kind, lane.target.key);
        if (!oldSpec || oldSpec->unit != spec->unit)
            fail("fields.kind", "dependency_exists",
                 "device kind change would change the unit of automation lane " + lane.id +
                     " target parameter: " + lane.target.key);
        if (!spec->automatable || spec->readOnly)
            fail("fields.kind", "dependency_exists",
                 "device kind change would make automation lane " + lane.id +
                     " target non-automatable: " + lane.target.key);
        for (std::size_t i = 0; i < lane.points.size(); ++i) {
            const double value = lane.points[i].value;
            if (!catalog_parameter_value_valid(*spec, value)) {
                fail("fields.kind", "dependency_exists",
                     "device kind change would invalidate automation lane " + lane.id +
                         " point " + std::to_string(i) + " for parameter: " + lane.target.key);
            }
        }
    }
}

void ensureTrackRemovalPreservesDeviceOwnership(const Project& p, const Track& removingTrack,
                                                const std::set<std::string>& deviceIds) {
    for (const auto& id : deviceIds) {
        if (!findDevice(p, id)) continue;
        for (const auto& other : p.tracks) {
            if (&other != &removingTrack &&
                std::find(other.deviceIds.begin(), other.deviceIds.end(), id) != other.deviceIds.end())
                fail("track_id", "shared_device",
                     "removing this track would delete a device owned by another track: " + id);
        }
    }
}

void applyP2DeviceOperation(Project& p, const Json& op, std::string_view kind) {
    if (kind == "device.asset.bind") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const auto assetId = text(op, {"asset_id", "assetId"}, "asset_id");
        if (!findAsset(p, assetId)) fail("asset_id", "invalid_reference", "unknown Project asset ID: " + assetId);
        if (std::find(d.assetIds.begin(), d.assetIds.end(), assetId) != d.assetIds.end())
            fail("asset_id", "duplicate_reference", "asset is already bound to this device");
        const auto index = optionalInteger(op, {"index"}, static_cast<std::int64_t>(d.assetIds.size()), "index");
        if (index < 0 || static_cast<std::size_t>(index) > d.assetIds.size())
            fail("index", "out_of_range", "asset binding index is out of range");
        d.assetIds.insert(d.assetIds.begin() + index, assetId);
        normalizeDeviceAssetIds(d);
    } else if (kind == "device.asset.unbind") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const auto assetId = text(op, {"asset_id", "assetId"}, "asset_id");
        if (std::any_of(d.pads.begin(), d.pads.end(), [&](const SamplePad& pad) { return pad.assetId == assetId; }))
            fail("asset_id", "dependency_exists", "asset is still used by a sampler/drum pad");
        const auto found = std::find(d.assetIds.begin(), d.assetIds.end(), assetId);
        if (found == d.assetIds.end()) fail("asset_id", "invalid_reference", "asset is not bound to this device");
        d.assetIds.erase(found);
    } else if (kind == "device.sidechain.set") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const auto& fields = fieldsFor(op);
        if (hasAny(fields, {"source_track_id", "sourceTrackId", "sidechain_track_id", "sidechainTrackId"})) {
            const auto* source = lookup(fields, {"source_track_id", "sourceTrackId", "sidechain_track_id", "sidechainTrackId"});
            if (source->is_null()) d.sidechainTrackId.clear();
            else {
                d.sidechainTrackId = typed<std::string>(*source, "fields.source_track_id", "track ID or null");
                const auto* trackItem = findTrack(p, d.sidechainTrackId);
                if (!trackItem) fail("fields.source_track_id", "invalid_reference", "unknown sidechain source track: " + d.sidechainTrackId);
                const auto* owner = deviceOwnerTrack(p, d);
                if (owner && owner->id == trackItem->id) fail("fields.source_track_id", "invalid_reference", "device cannot sidechain from its own track");
            }
        }
        if (hasAny(fields, {"pre_fader", "preFader"}))
            d.sidechainPreFader = typed<bool>(required(fields, {"pre_fader", "preFader"}, "fields.pre_fader"), "fields.pre_fader", "boolean");
    } else if (kind == "device.kind.set") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const auto& fields = fieldsFor(op);
        const auto newKind = text(fields, {"kind"}, "fields.kind");
        if (!catalog_device(newKind)) fail("fields.kind", "capability_missing", "unknown device kind");
        const bool reset = optionalBool(fields, {"reset_parameters"}, false, "fields.reset_parameters");
        const bool changesModularKind = d.kind != newKind && (d.kind == "modular" || newKind == "modular");
        const bool changesKind = d.kind != newKind;
        if (changesModularKind && !reset)
            fail("fields.kind", "incompatible_device_state", "transferring to or from modular requires reset_parameters=true");
        const bool hasModularPatch = d.extensions.rawValues.contains("modular_patch");
        if (newKind != "modular" && hasModularPatch && !reset)
            fail("fields.kind", "stale_device_state", "reset_parameters=true is required to remove stale modular_patch state");
        if (!d.pads.empty() && !samplerKind(newKind))
            fail("fields.kind", "dependency_exists", "remove sampler/drum pads before changing to a non-sampler device kind");
        std::map<std::string, double, std::less<>> parameters;
        materializeDeviceDefaults(parameters, newKind);
        if (!reset) {
            for (const auto& [key, value] : d.parameters) {
                const auto* oldSpec = catalog_parameter(d.kind, key);
                const auto* newSpec = catalog_parameter(newKind, key);
                if (!newSpec || (oldSpec && oldSpec->unit != newSpec->unit))
                    fail("fields.kind", "incompatible_parameters", "device kind change requires reset_parameters for key: " + key);
                if (!std::isfinite(value) || value < newSpec->min || value > newSpec->max)
                    fail("fields.kind", "incompatible_parameters", "existing value is outside the new device parameter range: " + key);
                parameters[key] = value;
            }
        }
        validateDeviceKindReferences(p, d, newKind, changesKind);
        d.kind = newKind;
        d.parameters = std::move(parameters);
        if (changesKind)
            d.algorithmVersion = newKind == "synth" ? 2U : 1U;
        if (changesModularKind) {
            if (newKind == "modular")
                d.extensions.rawValues["modular_patch"] =
                    modularPatchToJson(modular::PatchGraph::default_patch()).dump();
            else
                d.extensions.rawValues.erase("modular_patch");
        } else if (newKind != "modular" && hasModularPatch && reset) {
            d.extensions.rawValues.erase("modular_patch");
        }
    } else if (kind == "preset.apply" || kind == "device.preset.apply") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const Json payload = readObject(op, {"preset"}, "preset");
        std::string presetId;
        if (const auto* id = lookup(payload, {"preset_id", "id"})) {
            presetId = typed<std::string>(*id, "preset.preset_id", "stable preset ID");
            if (presetId.empty()) fail("preset.preset_id", "invalid_value", "preset ID cannot be empty");
            if (presetId != "default")
                fail("preset.preset_id", "unsupported_preset", "only the catalog default or inline parameter presets are supported");
        }
        if (presetId == "default") {
            d.parameters.clear();
            materializeDeviceDefaults(d.parameters, d.kind);
        }
        if (const auto* values = lookup(payload, {"parameters"})) {
            if (!values->is_object()) fail("preset.parameters", "invalid_type", "preset parameters must be an object");
            const Json units = payload.value("parameter_units", payload.value("units", Json::object()));
            if (!units.is_object()) fail("preset.parameter_units", "invalid_type", "preset units must be an object");
            for (auto it = values->begin(); it != values->end(); ++it) {
                double value = 0.0;
                std::string unit;
                if (it.value().is_object()) {
                    value = number(it.value(), {"value"}, "preset.parameters." + it.key() + ".value");
                    unit = text(it.value(), {"unit"}, "preset.parameters." + it.key() + ".unit");
                } else {
                    value = typed<double>(it.value(), "preset.parameters." + it.key(), "number");
                    if (!units.contains(it.key())) fail("preset.parameter_units." + it.key(), "missing_field", "unit is required for each preset parameter");
                    unit = typed<std::string>(units.at(it.key()), "preset.parameter_units." + it.key(), "string");
                }
                checkParameterValue(d, it.key(), value, unit, "preset.parameters." + it.key());
                d.parameters[it.key()] = value;
            }
        } else if (presetId != "default") {
            fail("preset.parameters", "missing_field", "preset.apply requires editable parameters or preset_id=default");
        }
        if (const auto* assets = lookup(payload, {"asset_ids", "assetIds"})) {
            const auto ids = typed<std::vector<Id>>(*assets, "preset.asset_ids", "array of asset IDs");
            const bool replace = optionalBool(payload, {"replace_assets"}, false, "preset.replace_assets");
            if (replace) {
                d.assetIds.clear();
                for (const auto& assetId : ids) {
                    if (!findAsset(p, assetId)) fail("preset.asset_ids", "invalid_reference", "unknown Project asset ID: " + assetId);
                    d.assetIds.push_back(assetId);
                }
                normalizeDeviceAssetIds(d);
            } else for (const auto& assetId : ids) addDeviceAsset(d, p, assetId, "preset.asset_ids");
        }
    } else if (kind == "pad.create" || kind == "pad.add" || kind == "pad.slice") {
        const auto deviceId = text(op, {"device_id", "deviceId"}, "device_id");
        auto& d = device(p, deviceId);
        if (!samplerKind(d.kind)) fail("device_id", "invalid_device_kind", "pads can be created only on sampler or drums devices");
        if (kind == "pad.slice") {
            const auto assetId = text(op, {"asset_id", "assetId"}, "asset_id");
            const auto* slices = lookup(op, {"slices"});
            if (!slices || !slices->is_array() || slices->empty()) fail("slices", "invalid_value", "pad.slice requires a non-empty slice array");
            std::vector<SamplePad> added;
            std::set<std::string> ids;
            std::set<std::uint8_t> keys;
            for (std::size_t i = 0; i < slices->size(); ++i) {
                const auto path = "slices[" + std::to_string(i) + "]";
                SamplePad pad = makeSamplePad(p, d, (*slices)[i], path, assetId);
                if (!ids.insert(pad.id).second) fail(path + ".id", "duplicate_id", "slice IDs must be unique in a batch");
                requireUniquePadKey(d, pad.key, {}, path + ".key");
                if (!keys.insert(pad.key).second) fail(path + ".key", "duplicate_pad_key", "slice keys must be unique in a batch");
                added.push_back(std::move(pad));
            }
            d.pads.insert(d.pads.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
        } else {
            Json body = readObject(op, {"pad"}, "pad");
            if (!lookup(op, {"pad"})) {
                for (const auto field : {"op", "device_id", "deviceId", "pad_id", "padId"})
                    body.erase(field);
            }
            SamplePad pad = makeSamplePad(p, d, body, "pad");
            requireUniquePadKey(d, pad.key, {}, "pad.key");
            d.pads.push_back(std::move(pad));
        }
        normalizeDeviceAssetIds(d);
    } else if (kind == "pad.update" || kind == "pad.set" || kind == "pad.output.set") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        if (!samplerKind(d.kind)) fail("device_id", "invalid_device_kind", "pad edits require sampler or drums device");
        const auto id = text(op, {"pad_id", "padId"}, "pad_id");
        auto found = std::find_if(d.pads.begin(), d.pads.end(), [id](const SamplePad& pad) { return pad.id == id; });
        if (found == d.pads.end()) fail("pad_id", "invalid_reference", "unknown pad ID: " + id);
        const bool hasFields = lookup(op, {"fields", "changes"}) != nullptr;
        Json fields = fieldsFor(op);
        if (!hasFields) {
            for (const auto field : {"op", "device_id", "deviceId", "pad_id", "padId"})
                fields.erase(field);
        }
        if (kind == "pad.output.set") {
            fields = Json{{"output_track_id", required(op, {"output_track_id", "outputTrackId"}, "output_track_id")}};
        }
        updateSamplePad(p, d, *found, fields, "fields");
        normalizeDeviceAssetIds(d);
    } else if (kind == "pad.remove" || kind == "pad.delete") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        const auto id = text(op, {"pad_id", "padId"}, "pad_id");
        const auto old = d.pads.size();
        d.pads.erase(std::remove_if(d.pads.begin(), d.pads.end(), [id](const SamplePad& pad) { return pad.id == id; }), d.pads.end());
        if (old == d.pads.size()) fail("pad_id", "invalid_reference", "unknown pad ID: " + id);
    } else if (kind == "pad.reorder" || kind == "pad.move") {
        auto& d = device(p, text(op, {"device_id", "deviceId"}, "device_id"));
        if (kind == "pad.move") {
            const auto id = text(op, {"pad_id", "padId"}, "pad_id");
            auto found = std::find_if(d.pads.begin(), d.pads.end(), [id](const SamplePad& pad) { return pad.id == id; });
            if (found == d.pads.end()) fail("pad_id", "invalid_reference", "unknown pad ID: " + id);
            const auto index = integer(op, {"index"}, "index");
            SamplePad pad = *found;
            d.pads.erase(found);
            if (index < 0 || static_cast<std::size_t>(index) > d.pads.size()) fail("index", "out_of_range", "pad insertion index is out of range");
            d.pads.insert(d.pads.begin() + index, std::move(pad));
        } else {
            const auto ids = typed<std::vector<Id>>(required(op, {"pad_ids", "padIds"}, "pad_ids"), "pad_ids", "array of stable pad IDs");
            if (ids.size() != d.pads.size()) fail("pad_ids", "invalid_order", "pad order must contain every current pad exactly once");
            std::set<std::string> unique;
            std::vector<SamplePad> ordered;
            ordered.reserve(ids.size());
            for (const auto& id : ids) {
                if (!unique.insert(id).second) fail("pad_ids", "duplicate_id", "pad order contains a duplicate ID: " + id);
                const auto found = std::find_if(d.pads.begin(), d.pads.end(), [&id](const SamplePad& pad) { return pad.id == id; });
                if (found == d.pads.end()) fail("pad_ids", "invalid_reference", "pad order contains an unknown ID: " + id);
                ordered.push_back(*found);
            }
            d.pads = std::move(ordered);
        }
    } else {
        fail("op", "unknown_operation", "unsupported device operation: " + std::string(kind));
    }
}

void applyOne(Project& p, const Json& op) {
    if (!op.is_object()) fail("op", "invalid_type", "each operation must be an object");
    const auto kind = text(op, {"op"}, "op");
    if (kind == "project.update") {
        const auto& f = fieldsFor(op);
        if (f.contains("name")) p.name = typed<std::string>(f.at("name"), "fields.name", "string");
        else fail("fields.name", "missing_field", "project.update requires name");
    } else if (kind == "track.create" || kind == "track.add") {
        const Json body = readObject(op, {"track"}, "track");
        Track t;
        t.id = text(body, {"id"}, "track.id"); requireFreshId(p, t.id, "track.id");
        t.name = optionalText(body, {"name"}, t.id, "track.name");
        t.kind = trackKind(optionalText(body, {"kind"}, "instrument", "track.kind"), "track.kind");
        const auto order = optionalInteger(body, {"order"}, static_cast<std::int64_t>(p.tracks.size()), "track.order");
        if (order < std::numeric_limits<std::int32_t>::min() || order > std::numeric_limits<std::int32_t>::max()) fail("track.order", "out_of_range", "order exceeds int32 range");
        t.order = static_cast<std::int32_t>(order);
        t.enabled = optionalBool(body, {"enabled"}, true, "track.enabled");
        t.muted = optionalBool(body, {"muted"}, false, "track.muted");
        t.solo = optionalBool(body, {"solo"}, false, "track.solo");
        t.outputId = optionalText(body, {"output_id", "outputId"}, {}, "track.output_id");
        t.faderDb = optionalNumber(body, {"fader_db", "faderDb"}, 0.0, "track.fader_db");
        t.pan = optionalNumber(body, {"pan"}, 0.0, "track.pan");
        if (t.pan < -1.0 || t.pan > 1.0) fail("track.pan", "out_of_range", "pan must be in [-1,1]");
        if (t.kind == TrackKind::master && std::any_of(p.tracks.begin(), p.tracks.end(), [](const Track& existing) { return existing.kind == TrackKind::master; }))
            fail("track.kind", "multiple_masters", "project already has a master track");
        checkTrackOutput(p, t, "track.output_id");
        p.tracks.push_back(std::move(t));
    } else if (kind == "track.update" || kind == "track.set" || kind == "track.rename" || kind == "track.color" || kind == "track.mixer.set" || kind == "mixer.set") {
        auto& t = track(p, op);
        if (kind == "track.rename") t.name = text(op, {"name"}, "name");
        else if (kind == "track.color") {
            const auto* c = lookup(op, {"color"});
            if (!c || c->is_null()) t.color.reset(); else t.color = typed<std::string>(*c, "color", "string");
        } else updateTrack(t, fieldsFor(op));
        checkTrackOutput(p, t, "fields.output_id");
        if (t.kind == TrackKind::master && std::count_if(p.tracks.begin(), p.tracks.end(), [](const Track& x) { return x.kind == TrackKind::master; }) > 1)
            fail("fields.kind", "multiple_masters", "project may contain only one master track");
        std::set<std::string> chainIds;
        for (const auto& deviceId : t.deviceIds) {
            if (!findDevice(p, deviceId)) fail("fields.device_ids", "invalid_reference", "unknown device ID in track chain: " + deviceId);
            if (!chainIds.insert(deviceId).second) fail("fields.device_ids", "duplicate_reference", "device appears more than once in track chain: " + deviceId);
            for (const auto& other : p.tracks) if (&other != &t && std::find(other.deviceIds.begin(), other.deviceIds.end(), deviceId) != other.deviceIds.end())
                fail("fields.device_ids", "shared_device", "device is already owned by another track: " + deviceId);
        }
    } else if (kind == "track.remove" || kind == "track.delete") {
        const auto id = text(op, {"track_id", "trackId", "id"}, "track_id");
        auto it = std::find_if(p.tracks.begin(), p.tracks.end(), [&](const Track& t) { return t.id == id; });
        if (it == p.tracks.end()) fail("track_id", "invalid_reference", "unknown track ID: " + id);
        std::set<std::string> deviceIds(it->deviceIds.begin(), it->deviceIds.end());
        ensureTrackRemovalPreservesDeviceOwnership(p, *it, deviceIds);
        p.tracks.erase(it);
        clearTrackInboundReferences(p, id);
        clearDeviceInboundReferences(p, deviceIds);
        std::erase_if(p.devices, [&](const Device& device) { return deviceIds.contains(device.id); });
    } else if (kind == "clip.create" || kind == "clip.add") {
        const Json body = readObject(op, {"clip"}, "clip");
        Clip c;
        c.id = text(body, {"id"}, "clip.id"); requireFreshId(p, c.id, "clip.id");
        c.trackId = text(body, {"track_id", "trackId"}, "clip.track_id");
        if (!findTrack(p, c.trackId)) fail("clip.track_id", "invalid_reference", "unknown track ID: " + c.trackId);
        c.start = requiredTime(body, {"start"}, "clip.start"); c.length = requiredTime(body, {"length"}, "clip.length");
        if (c.length.numerator <= 0) fail("clip.length", "invalid_duration", "clip length must be positive");
        c.timebase = clipTimebase(optionalText(body, {"timebase"}, "musical", "clip.timebase"), "clip.timebase");
        c.patternId = optionalText(body, {"pattern_id", "patternId"}, {}, "clip.pattern_id");
        c.assetId = optionalText(body, {"asset_id", "assetId"}, {}, "clip.asset_id");
        if (c.patternId.empty() == c.assetId.empty()) fail("clip", "invalid_clip_source", "clip must reference exactly one pattern or asset");
        if (!c.patternId.empty() && !findPattern(p, c.patternId)) fail("clip.pattern_id", "invalid_reference", "unknown pattern ID: " + c.patternId);
        if (!c.assetId.empty() && std::none_of(p.assets.begin(), p.assets.end(), [&](const Asset& a) { return a.id == c.assetId; })) fail("clip.asset_id", "invalid_reference", "unknown asset ID: " + c.assetId);
        c.sourceOffset = body.contains("source_offset") ? timeValue(body.at("source_offset"), "clip.source_offset") : MusicalTime{};
        c.sourceStartFrame = typed<std::uint64_t>(body.value("source_start_frame", Json(0)), "clip.source_start_frame", "unsigned integer");
        c.sourceEndFrame = typed<std::uint64_t>(body.value("source_end_frame", Json(0)), "clip.source_end_frame", "unsigned integer");
        c.absoluteFrameAnchor = typed<std::uint64_t>(body.value("absolute_frame_anchor", Json(0)), "clip.absolute_frame_anchor", "unsigned integer");
        c.absoluteDurationFrames = typed<std::uint64_t>(body.value("absolute_duration_frames", Json(0)), "clip.absolute_duration_frames", "unsigned integer");
        c.loop = optionalBool(body, {"loop"}, false, "clip.loop");
        c.transpose = static_cast<std::int32_t>(optionalInteger(body, {"transpose"}, 0, "clip.transpose"));
        c.gain = optionalNumber(body, {"gain"}, 1.0, "clip.gain");
        if (c.timebase == ClipTimebase::absolute) {
            const TimelineClock clock(p, 0);
            const bool hasFrameAnchor = body.contains("absolute_frame_anchor");
            const bool hasFrameDuration = body.contains("absolute_duration_frames");
            if (!hasFrameAnchor && !hasFrameDuration) {
                setAbsoluteClipLength(c, c.start, c.length, clock, "clip");
            } else {
                if (!hasFrameAnchor) c.absoluteFrameAnchor = frameAt(clock, c.start, "clip.start");
                if (hasFrameDuration)
                    setAbsoluteClipPosition(c, c.absoluteFrameAnchor, clock, "clip");
                else
                    setAbsoluteClipLength(c, std::nullopt, c.length, clock, "clip.length");
            }
        }
        p.clips.push_back(std::move(c));
    } else if (kind == "clip.update" || kind == "clip.set") {
        const auto id = text(op, {"clip_id", "clipId", "id"}, "clip_id");
        auto& c = clip(p, id);
        updateClip(c, fieldsFor(op), p);
        if (!findTrack(p, c.trackId)) fail("fields.track_id", "invalid_reference", "unknown track ID: " + c.trackId);
        if (c.patternId.empty() == c.assetId.empty()) fail("fields", "invalid_clip_source", "clip must reference exactly one pattern or asset");
        if (!c.patternId.empty() && !findPattern(p, c.patternId)) fail("fields.pattern_id", "invalid_reference", "unknown pattern ID: " + c.patternId);
        if (!c.assetId.empty() && std::none_of(p.assets.begin(), p.assets.end(), [&](const Asset& a) { return a.id == c.assetId; })) fail("fields.asset_id", "invalid_reference", "unknown asset ID: " + c.assetId);
    } else if (kind == "clip.move") {
        auto& c = clip(p, text(op, {"clip_id", "clipId"}, "clip_id"));
        const auto at = requiredTime(op, {"start", "to"}, "start");
        if (c.timebase == ClipTimebase::absolute) {
            const TimelineClock clock(p, 0);
            setAbsoluteClipPosition(c, frameAt(clock, at, "start"), clock, "start");
        } else {
            c.start = at;
        }
        if (hasAny(op, {"track_id", "trackId"})) {
            c.trackId = text(op, {"track_id", "trackId"}, "track_id");
            if (!findTrack(p, c.trackId)) fail("track_id", "invalid_reference", "unknown track ID: " + c.trackId);
        }
    } else if (kind == "clip.resize") {
        auto& c = clip(p, text(op, {"clip_id", "clipId"}, "clip_id"));
        const auto length = requiredTime(op, {"length"}, "length");
        if (length.numerator <= 0) fail("length", "invalid_duration", "clip length must be positive");
        if (c.timebase == ClipTimebase::absolute) {
            const TimelineClock clock(p, 0);
            setAbsoluteClipLength(c, std::nullopt, length, clock, "length");
        } else {
            c.length = length;
        }
    } else if (kind == "clip.remove" || kind == "clip.delete") {
        const auto id = text(op, {"clip_id", "clipId", "id"}, "clip_id");
        const auto old = p.clips.size();
        p.clips.erase(std::remove_if(p.clips.begin(), p.clips.end(), [&](const Clip& c) { return c.id == id; }), p.clips.end());
        if (p.clips.size() == old) fail("clip_id", "invalid_reference", "unknown clip ID: " + id);
    } else if (kind == "clip.copy" || kind == "clip.duplicate" || kind == "clip.repeat") {
        const auto sourceId = text(op, {"clip_id", "clipId"}, "clip_id");
        const Clip source = clip(p, sourceId);
        if (kind == "clip.copy" || kind == "clip.duplicate") {
            const auto scope = copyScopeOf(op);
            Clip copy = source;
            copy.id = text(op, {"id", "new_id", "newId"}, "id"); requireFreshId(p, copy.id, "id");
            if (copy.timebase == ClipTimebase::absolute) {
                const TimelineClock clock(p, 0);
                std::uint64_t targetFrame = 0;
                if (op.contains("start")) {
                    targetFrame = frameAt(clock, timeValue(op.at("start"), "start"), "start");
                } else {
                    if (copy.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() -
                                                          copy.absoluteFrameAnchor)
                        fail("clip_id", "absolute_frame_overflow", "absolute clip frame interval overflows uint64");
                    targetFrame = copy.absoluteFrameAnchor + copy.absoluteDurationFrames;
                }
                setAbsoluteClipPosition(copy, targetFrame, clock, "start");
            } else {
                copy.start = op.contains("start") ? timeValue(op.at("start"), "start") : source.start + source.length;
            }
            if (hasAny(op, {"track_id", "trackId"})) copy.trackId = text(op, {"track_id", "trackId"}, "track_id");
            if (scope == "independent") {
                if (source.patternId.empty()) fail("scope", "invalid_scope", "independent copy requires a pattern clip");
                const auto newPatternId = text(op, {"new_pattern_id", "newPatternId"}, "new_pattern_id"); requireFreshId(p, newPatternId, "new_pattern_id");
                Pattern cloned = pattern(p, source.patternId); cloned.id = newPatternId;
                remapPatternControlIds(p, cloned);
                for (auto& note : cloned.notes) {
                    note.id = newPatternId + "." + note.id;
                    if (hasId(p, note.id)) fail("new_pattern_id", "duplicate_id", "derived note ID already exists: " + note.id);
                }
                p.patterns.push_back(std::move(cloned)); copy.patternId = newPatternId;
            }
            p.clips.push_back(std::move(copy));
        } else {
            const auto* ids = lookup(op, {"ids"});
            if (!ids || !ids->is_array() || ids->empty()) fail("ids", "invalid_value", "clip.repeat requires a non-empty array of stable IDs");
            const auto spacing = requiredTime(op, {"spacing", "interval"}, "spacing");
            if (spacing.numerator <= 0) fail("spacing", "invalid_value", "repeat spacing must be positive");
            const auto scope = copyScopeOf(op);
            const Json* patternIds = lookup(op, {"pattern_ids", "new_pattern_ids"});
            if (scope == "independent" && (!patternIds || !patternIds->is_array() || patternIds->size() != ids->size()))
                fail("pattern_ids", "invalid_value", "independent repeat requires one stable pattern ID per repeated clip");
            MusicalTime at = source.start;
            std::optional<TimelineClock> clock;
            if (source.timebase == ClipTimebase::absolute) {
                clock.emplace(p, 0);
                const auto sourceTime = clock->time_at_frame(source.absoluteFrameAnchor);
                if (!sourceTime) fail("clip_id", "out_of_range", "absolute clip frame anchor cannot be represented on the project timeline");
                at = *sourceTime;
            }
            for (std::size_t i = 0; i < ids->size(); ++i) {
                at = at + spacing;
                Clip copy = source;
                copy.id = typed<std::string>((*ids)[i], "ids[" + std::to_string(i) + "]", "string"); requireFreshId(p, copy.id, "ids[" + std::to_string(i) + "]");
                if (clock) setAbsoluteClipPosition(copy, frameAt(*clock, at, "spacing"), *clock, "spacing");
                else copy.start = at;
                if (scope == "independent") {
                    if (source.patternId.empty()) fail("scope", "invalid_scope", "independent repetition requires a pattern clip");
                    const auto patternId = typed<std::string>((*patternIds)[i], "pattern_ids[" + std::to_string(i) + "]", "string"); requireFreshId(p, patternId, "pattern_ids[" + std::to_string(i) + "]");
                    Pattern cloned = pattern(p, source.patternId); cloned.id = patternId;
                    remapPatternControlIds(p, cloned);
                    for (auto& note : cloned.notes) {
                        note.id = patternId + "." + note.id;
                        if (hasId(p, note.id)) fail("pattern_ids", "duplicate_id", "derived note ID already exists: " + note.id);
                    }
                    p.patterns.push_back(std::move(cloned)); copy.patternId = patternId;
                }
                p.clips.push_back(std::move(copy));
            }
        }
    } else if (kind == "pattern.create" || kind == "pattern.add") {
        const Json body = readObject(op, {"pattern"}, "pattern");
        Pattern pat;
        pat.id = text(body, {"id"}, "pattern.id"); requireFreshId(p, pat.id, "pattern.id");
        pat.name = optionalText(body, {"name"}, pat.id, "pattern.name");
        if (const auto* loop = lookup(body, {"loop_duration", "loopDuration"})) pat.loopDuration = timeValue(*loop, "pattern.loop_duration");
        std::set<std::string, std::less<>> patternObjectIds{pat.id};
        if (const auto* notes = lookup(body, {"notes"})) {
            if (!notes->is_array()) fail("pattern.notes", "invalid_type", "notes must be an array");
            for (const auto& item : *notes) {
                Note note = makeNote(p, item);
                if (!patternObjectIds.insert(note.id).second) fail("pattern.notes", "duplicate_id", "Pattern contains duplicate object ID: " + note.id);
                pat.notes.push_back(std::move(note));
            }
        }
        if (const auto* controls = lookup(body, {"midi_controls", "midiControls"})) {
            pat.midiControls = makeMidiControls(p, *controls, "pattern.midi_controls");
            for (const auto& control : pat.midiControls)
                if (!patternObjectIds.insert(control.id).second)
                    fail("pattern.midi_controls", "duplicate_id", "Pattern contains duplicate object ID: " + control.id);
        }
        p.patterns.push_back(std::move(pat));
    } else if (kind == "pattern.update" || kind == "pattern.set") {
        const auto id = text(op, {"pattern_id", "patternId", "id"}, "pattern_id");
        auto& pat = pattern(p, id);
        if (scopeOf(op) != "shared") fail("scope", "invalid_scope", "pattern.update edits a shared Pattern; use scope=shared");
        const Json f = canonicalFields(fieldsFor(op), {{"loopDuration", "loop_duration"}, {"midiControls", "midi_controls"}});
        if (f.contains("name")) pat.name = typed<std::string>(f.at("name"), "fields.name", "string");
        if (f.contains("loop_duration")) pat.loopDuration = timeValue(f.at("loop_duration"), "fields.loop_duration");
        if (f.contains("midi_controls"))
            pat.midiControls = makeMidiControls(p, f.at("midi_controls"), "fields.midi_controls", &pat);
    } else if (kind == "pattern.remove" || kind == "pattern.delete") {
        const auto id = text(op, {"pattern_id", "patternId", "id"}, "pattern_id");
        if (std::any_of(p.clips.begin(), p.clips.end(), [&](const Clip& c) { return c.patternId == id; })) fail("pattern_id", "dependency_exists", "pattern is still referenced by one or more clips");
        const auto old = p.patterns.size();
        p.patterns.erase(std::remove_if(p.patterns.begin(), p.patterns.end(), [&](const Pattern& pat) { return pat.id == id; }), p.patterns.end());
        if (old == p.patterns.size()) fail("pattern_id", "invalid_reference", "unknown pattern ID: " + id);
    } else if (kind == "pattern.copy") {
        const auto src = text(op, {"pattern_id", "source_pattern_id"}, "pattern_id");
        Pattern copy = pattern(p, src);
        copy.id = text(op, {"id", "new_pattern_id"}, "id"); requireFreshId(p, copy.id, "id");
        remapPatternControlIds(p, copy);
        if (copyScopeOf(op) != "independent") fail("scope", "invalid_scope", "pattern.copy always creates an independent Pattern");
        for (auto& n : copy.notes) {
            n.id = copy.id + "." + n.id;
            if (hasId(p, n.id)) fail("id", "duplicate_id", "derived note ID already exists: " + n.id);
        }
        p.patterns.push_back(std::move(copy));
    } else if (kind == "note.create" || kind == "note.add") {
        const auto patternId = text(op, {"pattern_id", "patternId"}, "pattern_id");
        auto& pat = pattern(p, patternId);
        const bool hasNoteBody = lookup(op, {"note"}) != nullptr;
        Json noteObj = readObject(op, {"note"}, "note");
        if (!hasNoteBody)
            for (const auto& key : kNoteOperationFields) noteObj.erase(key);
        Note n = makeNote(p, noteObj);
        const auto scope = scopeOf(op);
        if (scope == "shared") pat.notes.push_back(std::move(n));
        else {
            const auto clipId = text(op, {"clip_id", "clipId"}, "clip_id");
            auto& target = clip(p, clipId);
            if (target.patternId != patternId) fail("clip_id", "invalid_reference", "clip does not reference selected pattern");
            const auto newPatternId = text(op, {"new_pattern_id", "newPatternId"}, "new_pattern_id"); requireFreshId(p, newPatternId, "new_pattern_id");
            Pattern clone = pat; clone.id = newPatternId;
            remapPatternControlIds(p, clone);
            for (auto& existing : clone.notes) {
                existing.id = newPatternId + "." + existing.id;
                if (hasId(p, existing.id)) fail("new_pattern_id", "duplicate_id", "derived note ID already exists: " + existing.id);
            }
            target.patternId = newPatternId; clone.notes.push_back(std::move(n)); p.patterns.push_back(std::move(clone));
        }
    } else if (kind == "note.update" || kind == "note.set" || kind == "note.remove" || kind == "note.delete" || kind == "note.copy") {
        const auto patternId = text(op, {"pattern_id", "patternId"}, "pattern_id");
        const auto noteId = text(op, {"note_id", "noteId", "id"}, "note_id");
        auto& source = pattern(p, patternId);
        auto sourceNote = std::find_if(source.notes.begin(), source.notes.end(), [&](const Note& n) { return n.id == noteId; });
        if (sourceNote == source.notes.end()) fail("note_id", "invalid_reference", "unknown note ID in pattern: " + noteId);
        if (kind == "note.copy") {
            if (scopeOf(op) != "shared") fail("scope", "invalid_scope", "note.copy mutates its shared Pattern; use scope=shared");
            Note copy = *sourceNote;
            copy.id = text(op, {"new_id", "newId", "id"}, "new_id"); requireFreshId(p, copy.id, "new_id");
            if (lookup(op, {"fields", "changes"}))
                updateNote(copy, fieldsFor(op));
            Json flatOverrides = op;
            for (const auto& key : kNoteOperationFields) flatOverrides.erase(key);
            flatOverrides.erase("id");
            updateNote(copy, flatOverrides);
            source.notes.push_back(std::move(copy));
        } else {
            std::string effectiveId;
            auto& pat = scopedPattern(p, op, patternId, noteId, effectiveId);
            auto it = std::find_if(pat.notes.begin(), pat.notes.end(), [&](const Note& n) { return n.id == effectiveId; });
            if (it == pat.notes.end()) fail("note_id", "invalid_reference", "note disappeared while copying pattern");
            if (kind == "note.remove" || kind == "note.delete") pat.notes.erase(it);
            else if (lookup(op, {"fields", "changes"})) updateNote(*it, fieldsFor(op));
            else {
                Json flatFields = fieldsFor(op);
                for (const auto& key : kNoteOperationFields) flatFields.erase(key);
                flatFields.erase("id");
                updateNote(*it, flatFields);
            }
        }
    } else if (kind == "device.create" || kind == "device.insert") {
        const Json body = readObject(op, {"device"}, "device");
        Device d;
        d.id = text(body, {"id"}, "device.id"); requireFreshId(p, d.id, "device.id");
        d.kind = text(body, {"kind"}, "device.kind");
        if (!catalog_device(d.kind))
            fail("device.kind", "capability_missing", "unknown device kind; query deviceCatalog() for supported stable kinds");
        const auto version = optionalInteger(body, {"algorithm_version", "algorithmVersion"},
                                             d.kind == "synth" ? 2 : 1, "device.algorithm_version");
        if (version <= 0 || version > std::numeric_limits<std::uint32_t>::max()) fail("device.algorithm_version", "out_of_range", "algorithm version must be a positive uint32");
        if ((d.kind == "modular" || d.kind == "mastering") && version != 1)
            fail("device.algorithm_version", "unsupported_version", d.kind + " devices support algorithm version 1 only");
        if (d.kind != "modular" && body.contains("modular_patch"))
            fail("device.modular_patch", "invalid_device_kind", "modular_patch is valid only for modular devices");
        if (hasAny(body, {"asset_ids", "assetIds"})) {
            d.assetIds = typed<std::vector<Id>>(required(body, {"asset_ids", "assetIds"}, "device.asset_ids"), "device.asset_ids", "array of asset IDs");
            for (const auto& assetId : d.assetIds) if (!findAsset(p, assetId))
                fail("device.asset_ids", "invalid_reference", "unknown Project asset ID: " + assetId);
            normalizeDeviceAssetIds(d);
        }
        d.algorithmVersion = static_cast<std::uint32_t>(version);
        d.seed = typed<std::uint64_t>(body.value("seed", Json(0)), "device.seed", "unsigned integer");
        d.sidechainTrackId = optionalText(body, {"sidechain_track_id", "sidechainTrackId"}, {}, "device.sidechain_track_id");
        d.sidechainPreFader = optionalBool(body, {"sidechain_pre_fader", "sidechainPreFader"}, true, "device.sidechain_pre_fader");
        if (!d.sidechainTrackId.empty() && !findTrack(p, d.sidechainTrackId)) fail("device.sidechain_track_id", "invalid_reference", "unknown sidechain track ID: " + d.sidechainTrackId);
        if (d.kind == "modular") {
            if (const auto* patch = lookup(body, {"modular_patch"}))
                storeModularPatch(d, *patch, "device.modular_patch");
            else
                d.extensions.rawValues["modular_patch"] = modularPatchToJson(modular::PatchGraph::default_patch()).dump();
        }
        materializeDeviceDefaults(d.parameters, d.kind);
        if (const auto* params = lookup(body, {"parameters"})) {
            if (!params->is_object()) fail("device.parameters", "invalid_type", "parameters must be an object of parameter values");
            const Json units = body.value("parameter_units", Json::object());
            if (!units.is_object()) fail("device.parameter_units", "invalid_type", "parameter_units must be an object");
            for (auto it = params->begin(); it != params->end(); ++it) {
                const auto* spec = catalog_parameter(d.kind, it.key());
                if (!spec) fail("device.parameters." + it.key(), "capability_missing", "parameter is not in stable device catalog");
                if (!units.contains(it.key())) fail("device.parameter_units." + it.key(), "missing_field", "unit is required for supplied parameter value");
                const auto v = typed<double>(it.value(), "device.parameters." + it.key(), "number");
                const auto u = typed<std::string>(units.at(it.key()), "device.parameter_units." + it.key(), "string");
                checkParameterValue(d, it.key(), v, u, "device.parameters." + it.key());
                d.parameters[it.key()] = v;
            }
        }
        Track* chainOwner = nullptr;
        std::int64_t chainIndex = 0;
        if (hasAny(body, {"track_id", "trackId"})) {
            const auto trackId = text(body, {"track_id", "trackId"}, "device.track_id");
            chainOwner = findTrack(p, trackId);
            if (!chainOwner) fail("device.track_id", "invalid_reference", "unknown track ID: " + trackId);
            chainIndex = optionalInteger(body, {"index"}, static_cast<std::int64_t>(chainOwner->deviceIds.size()), "device.index");
            if (chainIndex < 0 || static_cast<std::size_t>(chainIndex) > chainOwner->deviceIds.size()) fail("device.index", "out_of_range", "chain insertion index is out of range");
        }
        p.devices.push_back(std::move(d));
        if (chainOwner) chainOwner->deviceIds.insert(chainOwner->deviceIds.begin() + chainIndex, p.devices.back().id);
    } else if (kind == "modular.patch.set") {
        rejectUnknownKeys(op, {"op", "device_id", "deviceId", "patch"}, "op");
        auto& target = device(p, text(op, {"device_id", "deviceId"}, "device_id"), "device_id");
        if (target.kind != "modular")
            fail("device_id", "invalid_device_kind", "modular.patch.set requires a modular device");
        if (target.algorithmVersion != 1)
            fail("device_id", "unsupported_algorithm_version", "modular.patch.set requires modular algorithm version 1");
        storeModularPatch(target, required(op, {"patch"}, "patch"), "patch");
    } else if (kind == "device.remove") {
        const auto id = text(op, {"device_id", "deviceId", "id"}, "device_id");
        if (!findDevice(p, id)) fail("device_id", "invalid_reference", "unknown device ID: " + id);
        const std::set<std::string> deviceIds{id};
        clearDeviceInboundReferences(p, deviceIds);
        std::erase_if(p.devices, [&](const Device& device) { return device.id == id; });
    } else if (kind == "device.asset.bind" || kind == "device.asset.unbind" ||
               kind == "device.sidechain.set" || kind == "device.kind.set" ||
               kind == "preset.apply" || kind == "device.preset.apply" ||
               kind == "pad.create" || kind == "pad.add" || kind == "pad.slice" ||
               kind == "pad.update" || kind == "pad.set" || kind == "pad.output.set" ||
               kind == "pad.remove" || kind == "pad.delete" || kind == "pad.reorder" ||
               kind == "pad.move") {
        applyP2DeviceOperation(p, op, kind);
    } else if (kind == "device.chain.set" || kind == "device.chain.add" || kind == "device.chain.insert" || kind == "device.chain.remove" || kind == "device.chain.move") {
        auto& owner = track(p, op);
        if (kind == "device.chain.set") {
            auto ids = typed<std::vector<Id>>(required(op, {"device_ids", "deviceIds"}, "device_ids"), "device_ids", "array of IDs");
            std::set<std::string> unique;
            for (const auto& id : ids) {
                if (!findDevice(p, id)) fail("device_ids", "invalid_reference", "unknown device ID: " + id);
                if (!unique.insert(id).second) fail("device_ids", "duplicate_reference", "device appears more than once in chain: " + id);
                for (const auto& other : p.tracks) if (&other != &owner && std::find(other.deviceIds.begin(), other.deviceIds.end(), id) != other.deviceIds.end())
                    fail("device_ids", "shared_device", "device is already owned by another track: " + id);
            }
            owner.deviceIds = std::move(ids);
        }
        else {
            auto id = text(op, {"device_id", "deviceId"}, "device_id");
            auto it = std::find(owner.deviceIds.begin(), owner.deviceIds.end(), id);
            if (kind == "device.chain.add" || kind == "device.chain.insert") {
                if (it != owner.deviceIds.end()) fail("device_id", "duplicate_reference", "device already appears in this chain");
                if (!findDevice(p, id)) fail("device_id", "invalid_reference", "unknown device ID: " + id);
                for (const auto& other : p.tracks) if (&other != &owner && std::find(other.deviceIds.begin(), other.deviceIds.end(), id) != other.deviceIds.end())
                    fail("device_id", "shared_device", "device is already owned by another track: " + id);
                const auto index = optionalInteger(op, {"index"}, static_cast<std::int64_t>(owner.deviceIds.size()), "index");
                if (index < 0 || static_cast<std::size_t>(index) > owner.deviceIds.size()) fail("index", "out_of_range", "chain insertion index is out of range");
                owner.deviceIds.insert(owner.deviceIds.begin() + index, std::move(id));
            } else {
                if (it == owner.deviceIds.end()) fail("device_id", "invalid_reference", "device is not in this chain");
                owner.deviceIds.erase(it);
                if (kind == "device.chain.move") {
                    const auto index = integer(op, {"index"}, "index");
                    if (index < 0 || static_cast<std::size_t>(index) > owner.deviceIds.size()) fail("index", "out_of_range", "chain insertion index is out of range");
                    owner.deviceIds.insert(owner.deviceIds.begin() + index, std::move(id));
                }
            }
        }
    } else if (kind == "parameter.set") {
        const auto addressText = text(op, {"target"}, "target");
        ParameterAddress address;
        try { address = parseParameterAddress(addressText); }
        catch (const std::exception& e) { fail("target", "invalid_address", e.what()); }
        auto& d = device(p, address.deviceId, "target");
        const double v = number(op, {"value"}, "value");
        const auto unit = text(op, {"unit"}, "unit");
        checkParameterValue(d, address.key, v, unit, "value");
        d.parameters[address.key] = v;
    } else if (kind == "modulation.connect") {
        Modulation m;
        if (hasAny(op, {"id"})) m.id = text(op, {"id"}, "id");
        const auto [sourceDeviceId, sourcePort] = modulationSourceAddress(op, "modulation");
        m.sourceDeviceId = sourceDeviceId;
        m.sourcePort = sourcePort;
        (void)requireGlobalModulationSource(p, m.sourceDeviceId, m.sourcePort, "source");
        const auto* target = lookup(op, {"target"});
        if (!target) fail("target", "missing_field", "target must be stable deviceID/key address");
        try {
            if (target->is_string()) m.target = parseParameterAddress(target->get<std::string>());
            else if (target->is_object()) {
                m.target.deviceId = text(*target, {"device_id", "deviceId"}, "target.device_id");
                m.target.key = text(*target, {"key"}, "target.key");
            } else fail("target", "invalid_type", "target must be address string or object");
        } catch (const std::exception& e) { fail("target", "invalid_address", e.what()); }
        m.amount = number(op, {"depth", "amount"}, "depth");
        const auto unit = text(op, {"unit"}, "unit");
        auto& targetDevice = device(p, m.target.deviceId, "target");
        const auto* spec = catalog_parameter(targetDevice.kind, m.target.key);
        if (!spec) fail("target", "capability_missing", "target parameter is not in stable device catalog");
        if (!spec->automatable || spec->readOnly) fail("target", "invalid_target", "modulation target is not an exposed writable control");
        materializeParameter(targetDevice, *spec);
        if (unit == "octave" || unit == "octaves") {
            if (spec->unit != "Hz") fail("unit", "invalid_unit", "octave modulation is only supported for frequency-valued targets");
            m.mapping = "octave";
        } else if (unit == spec->unit) {
            m.mapping = optionalText(op, {"mapping"}, "linear", "mapping");
            if (m.mapping != "linear" && m.mapping != "unipolar" && m.mapping != "exponential")
                fail("mapping", "invalid_value", "mapping must be linear, unipolar, or exponential for this unit");
        } else {
            fail("unit", "invalid_unit", "expected target physical unit '" + spec->unit + "' or octave for frequency targets");
        }
        m.bipolar = optionalBool(op, {"bipolar"}, m.mapping != "unipolar", "bipolar");
        if (m.id.empty()) m.id = newId(p, "mod." + m.sourceDeviceId + "." + m.sourcePort + "." + m.target.deviceId + "." + m.target.key);
        requireFreshId(p, m.id, "id");
        p.modulations.push_back(std::move(m));
    } else if (kind == "modulation.update") {
        const auto id = text(op, {"id", "modulation_id", "modulationId"}, "id");
        auto it = std::find_if(p.modulations.begin(), p.modulations.end(), [&](const Modulation& m) { return m.id == id; });
        if (it == p.modulations.end()) fail("id", "invalid_reference", "unknown modulation ID: " + id);
        const auto& f = fieldsFor(op);
        if (hasAny(f, {"source", "source_device_id", "sourceDeviceId", "source_port", "sourcePort"})) {
            const auto [sourceDeviceId, sourcePort] = modulationSourceAddress(f, "fields.source", it->sourceDeviceId, it->sourcePort);
            it->sourceDeviceId = sourceDeviceId;
            it->sourcePort = sourcePort;
        }
        (void)requireGlobalModulationSource(p, it->sourceDeviceId, it->sourcePort, "fields.source");
        if (f.contains("target")) {
            try { it->target = parseParameterAddress(typed<std::string>(f.at("target"), "fields.target", "address")); }
            catch (const std::exception& e) { fail("fields.target", "invalid_address", e.what()); }
        }
        auto& targetDevice = device(p, it->target.deviceId, "fields.target");
        const auto* spec = catalog_parameter(targetDevice.kind, it->target.key);
        if (!spec) fail("fields.target", "capability_missing", "target parameter is not in stable device catalog");
        if (!spec->automatable || spec->readOnly) fail("fields.target", "invalid_target", "modulation target is not an exposed writable control");
        materializeParameter(targetDevice, *spec);
        if (f.contains("depth") || f.contains("amount")) it->amount = number(f, {"depth", "amount"}, "fields.depth");
        if (f.contains("unit")) {
            const auto unit = text(f, {"unit"}, "fields.unit");
            if (unit == "octave" || unit == "octaves") {
                if (spec->unit != "Hz") fail("fields.unit", "invalid_unit", "octave modulation is only supported for frequency-valued targets");
                it->mapping = "octave";
            } else if (unit == spec->unit) {
                it->mapping = optionalText(f, {"mapping"}, "linear", "fields.mapping");
                if (it->mapping != "linear" && it->mapping != "unipolar" && it->mapping != "exponential")
                    fail("fields.mapping", "invalid_value", "mapping must be linear, unipolar, or exponential");
            } else fail("fields.unit", "invalid_unit", "unit does not match the modulation target parameter");
        } else if (f.contains("mapping")) {
            it->mapping = text(f, {"mapping"}, "fields.mapping");
            if (it->mapping != "linear" && it->mapping != "unipolar" && it->mapping != "exponential" && it->mapping != "octave" && it->mapping != "octaves")
                fail("fields.mapping", "invalid_value", "unsupported modulation mapping");
            if ((it->mapping == "octave" || it->mapping == "octaves") && spec->unit != "Hz")
                fail("fields.mapping", "invalid_unit", "octave modulation is only supported for frequency-valued targets");
        }
        if (it->mapping == "octaves") it->mapping = "octave";
        if (it->mapping != "linear" && it->mapping != "unipolar" &&
            it->mapping != "exponential" && it->mapping != "octave")
            fail("fields.mapping", "invalid_value", "unsupported modulation mapping");
        if (it->mapping == "octave" && spec->unit != "Hz")
            fail("fields.mapping", "invalid_unit", "octave modulation is only supported for frequency-valued targets");
        if (f.contains("bipolar")) it->bipolar = typed<bool>(f.at("bipolar"), "fields.bipolar", "boolean");
    } else if (kind == "modulation.disconnect") {
        const auto id = text(op, {"id", "modulation_id", "modulationId"}, "id");
        const auto old = p.modulations.size();
        p.modulations.erase(std::remove_if(p.modulations.begin(), p.modulations.end(), [&](const Modulation& m) { return m.id == id; }), p.modulations.end());
        if (old == p.modulations.size()) fail("id", "invalid_reference", "unknown modulation ID: " + id);
    } else if (kind == "routing.output.set" || kind == "track.output.set") {
        auto& t = track(p, op); t.outputId = text(op, {"output_id", "target_track_id", "targetTrackId"}, "output_id");
        checkTrackOutput(p, t, "output_id");
    } else if (kind == "routing.send.add" || kind == "send.add") {
        auto& source = track(p, op);
        if (source.kind == TrackKind::reference) fail("track_id", "reference_routing", "reference tracks cannot route sends");
        Send s;
        s.id = text(op, {"id"}, "id"); requireFreshId(p, s.id, "id");
        s.targetTrackId = text(op, {"target_track_id", "targetTrackId"}, "target_track_id");
        const auto* destination = findTrack(p, s.targetTrackId);
        if (!destination) fail("target_track_id", "invalid_reference", "unknown send target track: " + s.targetTrackId);
        if (destination->kind == TrackKind::reference) fail("target_track_id", "reference_routing", "reference tracks cannot receive sends");
        s.gain = optionalNumber(op, {"gain"}, 1.0, "gain");
        if (s.gain < 0.0) fail("gain", "out_of_range", "send gain must be non-negative");
        s.preFader = optionalBool(op, {"pre_fader", "preFader"}, false, "pre_fader");
        s.sidechain = optionalBool(op, {"sidechain"}, false, "sidechain");
        source.sends.push_back(std::move(s));
    } else if (kind == "routing.send.update" || kind == "send.update") {
        auto& source = track(p, op);
        const auto id = text(op, {"send_id", "sendId", "id"}, "send_id");
        auto it = std::find_if(source.sends.begin(), source.sends.end(), [&](const Send& s) { return s.id == id; });
        if (it == source.sends.end()) fail("send_id", "invalid_reference", "unknown send in source track: " + id);
        const auto& f = fieldsFor(op);
        if (f.contains("target_track_id")) it->targetTrackId = typed<std::string>(f.at("target_track_id"), "fields.target_track_id", "string");
        else if (f.contains("targetTrackId")) it->targetTrackId = typed<std::string>(f.at("targetTrackId"), "fields.targetTrackId", "string");
        if (f.contains("gain")) {
            it->gain = typed<double>(f.at("gain"), "fields.gain", "number");
            if (it->gain < 0.0) fail("fields.gain", "out_of_range", "send gain must be non-negative");
        }
        if (f.contains("pre_fader")) it->preFader = typed<bool>(f.at("pre_fader"), "fields.pre_fader", "boolean");
        else if (f.contains("preFader")) it->preFader = typed<bool>(f.at("preFader"), "fields.preFader", "boolean");
        if (f.contains("sidechain")) it->sidechain = typed<bool>(f.at("sidechain"), "fields.sidechain", "boolean");
        const auto* destination = findTrack(p, it->targetTrackId);
        if (!destination) fail("fields.target_track_id", "invalid_reference", "unknown send target track: " + it->targetTrackId);
        if (destination->kind == TrackKind::reference) fail("fields.target_track_id", "reference_routing", "reference tracks cannot receive sends");
    } else if (kind == "routing.send.remove" || kind == "send.remove") {
        auto& source = track(p, op);
        const auto id = text(op, {"send_id", "sendId", "id"}, "send_id");
        const auto old = source.sends.size(); source.sends.erase(std::remove_if(source.sends.begin(), source.sends.end(), [&](const Send& s) { return s.id == id; }), source.sends.end());
        if (old == source.sends.size()) fail("send_id", "invalid_reference", "unknown send in source track: " + id);
    } else if (kind == "automation.create") {
        const Json body = readObject(op, {"automation", "lane"}, "automation");
        Automation a;
        a.id = text(body, {"id"}, "automation.id"); requireFreshId(p, a.id, "automation.id");
        const auto* target = lookup(body, {"target"});
        if (!target) fail("automation.target", "missing_field", "target is required");
        try {
            if (target->is_string()) a.target = parseParameterAddress(target->get<std::string>());
            else if (target->is_object()) {
                a.target.deviceId = text(*target, {"device_id", "deviceId"}, "automation.target.device_id");
                a.target.key = text(*target, {"key"}, "automation.target.key");
            } else fail("automation.target", "invalid_type", "target must be address string or object");
        } catch (const std::exception& e) { fail("automation.target", "invalid_address", e.what()); }
        auto& targetDevice = device(p, a.target.deviceId, "automation.target");
        const auto* spec = catalog_parameter(targetDevice.kind, a.target.key);
        if (!spec) fail("automation.target", "capability_missing", "automation target is not in stable device catalog");
        if (!spec->automatable || spec->readOnly) fail("automation.target", "not_automatable", "parameter does not support automation");
        const auto unit = text(body, {"unit"}, "automation.unit");
        if (unit != spec->unit) fail("automation.unit", "invalid_unit", "expected unit '" + spec->unit + "'");
        materializeAutomationParameter(targetDevice, *spec);
        a.interpolation = optionalText(body, {"interpolation"}, "linear", "automation.interpolation");
        if (a.interpolation != "step" && a.interpolation != "linear" && a.interpolation != "cubic")
            fail("automation.interpolation", "invalid_value", "interpolation must be step, linear, or cubic");
        if (const auto* points = lookup(body, {"points"})) {
            if (!points->is_array()) fail("automation.points", "invalid_type", "points must be an array");
            for (std::size_t i = 0; i < points->size(); ++i) {
                const auto& pt = (*points)[i];
                AutomationPoint point{requiredTime(pt, {"at"}, "automation.points.at"), number(pt, {"value"}, "automation.points.value"), {}};
                checkAutomationValue(targetDevice, a.target.key, point.value, unit, "automation.points[" + std::to_string(i) + "].value");
                a.points.push_back(std::move(point));
            }
            std::sort(a.points.begin(), a.points.end(), [](const auto& left, const auto& right) { return left.at < right.at; });
            for (std::size_t i = 1; i < a.points.size(); ++i) if (a.points[i - 1].at == a.points[i].at)
                fail("automation.points", "duplicate_point", "automation point times must be unique");
        }
        p.automation.push_back(std::move(a));
    } else if (kind == "automation.update") {
        const auto id = text(op, {"automation_id", "lane_id", "id"}, "automation_id");
        auto it = std::find_if(p.automation.begin(), p.automation.end(), [&](const Automation& a) { return a.id == id; });
        if (it == p.automation.end()) fail("automation_id", "invalid_reference", "unknown automation lane: " + id);
        const auto& f = fieldsFor(op);
        if (f.contains("interpolation")) {
            it->interpolation = typed<std::string>(f.at("interpolation"), "fields.interpolation", "string");
            if (it->interpolation != "step" && it->interpolation != "linear" && it->interpolation != "cubic")
                fail("fields.interpolation", "invalid_value", "interpolation must be step, linear, or cubic");
        }
        if (f.contains("target")) {
            try { it->target = parseParameterAddress(typed<std::string>(f.at("target"), "fields.target", "address")); }
            catch (const std::exception& e) { fail("fields.target", "invalid_address", e.what()); }
            auto& targetDevice = device(p, it->target.deviceId, "fields.target");
            const auto* spec = catalog_parameter(targetDevice.kind, it->target.key);
            if (!spec) fail("fields.target", "capability_missing", "automation target is not in stable device catalog");
            if (!spec->automatable || spec->readOnly) fail("fields.target", "not_automatable", "parameter does not support automation");
            materializeAutomationParameter(targetDevice, *spec);
            const auto unit = text(f, {"unit"}, "fields.unit");
            if (unit != spec->unit) fail("fields.unit", "invalid_unit", "expected unit '" + spec->unit + "'");
            for (const auto& point : it->points)
                checkAutomationValue(targetDevice, it->target.key, point.value, unit, "automation.points.value");
        }
        if (!f.contains("target")) {
            auto& targetDevice = device(p, it->target.deviceId, "automation.target");
            const auto* spec = catalog_parameter(targetDevice.kind, it->target.key);
            if (!spec) fail("fields.target", "capability_missing", "automation target is not in stable device catalog");
            if (!spec->automatable || spec->readOnly) fail("fields.target", "not_automatable", "parameter does not support automation");
            if (f.contains("unit")) {
                const auto unit = text(f, {"unit"}, "fields.unit");
                if (unit != spec->unit) fail("fields.unit", "invalid_unit", "expected unit '" + spec->unit + "'");
                for (const auto& point : it->points)
                    checkAutomationValue(targetDevice, it->target.key, point.value, unit, "automation.points.value");
            }
            materializeAutomationParameter(targetDevice, *spec);
        }
    } else if (kind == "automation.remove") {
        const auto id = text(op, {"automation_id", "lane_id", "id"}, "automation_id");
        const auto old = p.automation.size();
        p.automation.erase(std::remove_if(p.automation.begin(), p.automation.end(), [&](const Automation& a) { return a.id == id; }), p.automation.end());
        if (old == p.automation.size()) fail("automation_id", "invalid_reference", "unknown automation lane: " + id);
    } else if (kind == "automation.point.add" || kind == "automation.point.set" || kind == "automation.point.remove") {
        const auto id = text(op, {"automation_id", "lane_id"}, "automation_id");
        auto laneIt = std::find_if(p.automation.begin(), p.automation.end(), [&](const Automation& a) { return a.id == id; });
        if (laneIt == p.automation.end()) fail("automation_id", "invalid_reference", "unknown automation lane: " + id);
        const MusicalTime at = requiredTime(op, {"at"}, "at");
        auto pointIt = std::find_if(laneIt->points.begin(), laneIt->points.end(), [&](const AutomationPoint& pt) { return pt.at == at; });
        if (kind == "automation.point.remove") {
            if (pointIt == laneIt->points.end()) fail("at", "invalid_reference", "no point at requested time");
            if (const auto* unitValue = lookup(op, {"unit"})) {
                const auto& targetDevice = device(p, laneIt->target.deviceId, "automation.target");
                const auto* spec = catalog_parameter(targetDevice.kind, laneIt->target.key);
                if (!spec) fail("target", "capability_missing", "automation target is not in stable device catalog");
                const auto unit = typed<std::string>(*unitValue, "unit", "parameter unit");
                if (unit != spec->unit) fail("unit", "invalid_unit", "expected unit '" + spec->unit + "'");
            }
            laneIt->points.erase(pointIt);
        } else {
            auto& d = device(p, laneIt->target.deviceId, "automation.target");
            const auto* spec = catalog_parameter(d.kind, laneIt->target.key);
            if (!spec) fail("target", "capability_missing", "automation target is not in stable device catalog");
            if (!spec->automatable || spec->readOnly) fail("target", "not_automatable", "parameter does not support automation");
            materializeAutomationParameter(d, *spec);
            const auto unit = text(op, {"unit"}, "unit");
            const double value = number(op, {"value"}, "value");
            checkAutomationValue(d, laneIt->target.key, value, unit, "value");
            if (kind == "automation.point.add" && pointIt != laneIt->points.end()) fail("at", "duplicate_point", "automation point already exists at time");
            if (kind == "automation.point.set" && pointIt == laneIt->points.end()) fail("at", "invalid_reference", "no point at requested time");
            if (pointIt == laneIt->points.end()) laneIt->points.push_back({at, value, {}}); else pointIt->value = value;
            std::sort(laneIt->points.begin(), laneIt->points.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
        }
    } else if (kind == "tempo.set" || kind == "tempo.point.add" || kind == "tempo.point.update") {
        rejectUnknownKeys(op, {"op", "at", "bpm", "value"}, "op");
        if (op.contains("bpm") && op.contains("value"))
            fail("bpm", "invalid_value", "supply either bpm or value, not both");
        const double bpm = number(op, {"bpm", "value"}, "bpm");
        validateEditableBpm(bpm, "bpm");
        const MusicalTime at = op.contains("at") ? timeValue(op.at("at"), "at") : MusicalTime{};
        auto it = std::find_if(p.tempoMap.begin(), p.tempoMap.end(), [&](const TempoPoint& point) { return point.at == at; });
        if (kind == "tempo.point.add" && it != p.tempoMap.end()) fail("at", "duplicate_point", "tempo point already exists at time");
        if (kind == "tempo.point.update" && it == p.tempoMap.end()) fail("at", "invalid_reference", "no tempo point at requested time");
        if (it == p.tempoMap.end()) p.tempoMap.push_back({at, bpm, {}}); else it->bpm = bpm;
        std::sort(p.tempoMap.begin(), p.tempoMap.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
    } else if (kind == "tempo.point.remove") {
        rejectUnknownKeys(op, {"op", "at"}, "op");
        const auto at = requiredTime(op, {"at"}, "at");
        if (at == MusicalTime{}) fail("at", "invalid_value", "the initial tempo point at zero cannot be removed");
        const auto old = p.tempoMap.size(); p.tempoMap.erase(std::remove_if(p.tempoMap.begin(), p.tempoMap.end(), [&](const TempoPoint& point) { return point.at == at; }), p.tempoMap.end());
        if (old == p.tempoMap.size()) fail("at", "invalid_reference", "no tempo point at requested time");
    } else if (kind == "time_signature.set" || kind == "time_signature.point.add" ||
               kind == "time_signature.point.update") {
        rejectUnknownKeys(op, {"op", "at", "numerator", "denominator"}, "op");
        const auto numerator = integer(op, {"numerator"}, "numerator");
        const auto denominator = integer(op, {"denominator"}, "denominator");
        validateEditableTimeSignature(numerator, denominator, "time_signature");
        const MusicalTime at = op.contains("at") ? timeValue(op.at("at"), "at") : MusicalTime{};
        auto it = std::find_if(p.timeSignatureMap.begin(), p.timeSignatureMap.end(),
                               [&](const TimeSignaturePoint& point) { return point.at == at; });
        if (kind == "time_signature.point.add" && it != p.timeSignatureMap.end())
            fail("at", "duplicate_point", "time-signature point already exists at time");
        if (kind == "time_signature.point.update" && it == p.timeSignatureMap.end())
            fail("at", "invalid_reference", "no time-signature point at requested time");
        const TimeSignaturePoint value{at, static_cast<std::uint16_t>(numerator),
                                       static_cast<std::uint16_t>(denominator), {}};
        if (it == p.timeSignatureMap.end()) p.timeSignatureMap.push_back(value);
        else {
            it->numerator = value.numerator;
            it->denominator = value.denominator;
        }
        std::sort(p.timeSignatureMap.begin(), p.timeSignatureMap.end(),
                  [](const auto& a, const auto& b) { return a.at < b.at; });
    } else if (kind == "time_signature.point.remove") {
        rejectUnknownKeys(op, {"op", "at"}, "op");
        const auto at = requiredTime(op, {"at"}, "at");
        if (at == MusicalTime{})
            fail("at", "invalid_value", "the initial time-signature point at zero cannot be removed");
        const auto old = p.timeSignatureMap.size();
        p.timeSignatureMap.erase(std::remove_if(p.timeSignatureMap.begin(), p.timeSignatureMap.end(),
            [&](const TimeSignaturePoint& point) { return point.at == at; }), p.timeSignatureMap.end());
        if (old == p.timeSignatureMap.size())
            fail("at", "invalid_reference", "no time-signature point at requested time");
    } else {
        fail("op", "unknown_operation", "unsupported operation: " + kind);
    }
}

} // namespace

Json deviceCatalog() {
    Json result = Json::array();
    for (const auto& device : catalog_devices()) {
        Json params = Json::array();
        for (const auto& spec : catalog_parameters(device.kind)) {
            const char* valueType = spec.valueType == ParamValueType::continuous ? "continuous" :
                                    spec.valueType == ParamValueType::discrete ? "discrete" : "toggle";
            std::uint32_t runtimeId = 0;
            const bool hasRuntimeId = catalog_parameter_id(device.kind, spec.key, runtimeId);
            Json parameter{{"key", spec.key}, {"name", spec.name}, {"unit", spec.unit},
                           {"min", spec.min}, {"max", spec.max}, {"default", spec.defaultValue},
                           {"automatable", spec.automatable}, {"read_only", spec.readOnly},
                           {"requires_rebuild", spec.requiresRebuild}, {"value_type", valueType}};
            if (hasRuntimeId) parameter["runtime_id"] = runtimeId;
            params.push_back(std::move(parameter));
        }
        Json sources = Json::array();
        for (const auto& source : catalog_modulation_sources(device.kind))
            sources.push_back({{"key", source.key}, {"name", source.name}, {"unit", source.unit},
                               {"min", source.min}, {"max", source.max}, {"runtime_id", source.runtimeId}});
        const char* role = device.role == DeviceRole::instrument ? "instrument" :
                           device.role == DeviceRole::modulator ? "modulator" : "effect";
        result.push_back({{"kind", device.kind}, {"name", device.name}, {"role", role},
                          {"parameters", std::move(params)}, {"modulation_sources", std::move(sources)}});
    }
    return result;
}

OperationResult applyOperations(const Project& original, const nlohmann::json& ops) {
    OperationResult result;
    if (!ops.is_array()) {
        result.issues.push_back({"ops", "invalid_type", "ops must be a JSON array", std::nullopt});
        return result;
    }
    Project candidate = original;
    std::size_t lastRoutingOp = 0;
    std::size_t lastModulationOp = 0;
    std::size_t lastTempoOperation = 0;
    bool routingChanged = false;
    bool modulationChanged = false;
    bool tempoChanged = false;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        try {
            const auto& op = ops[i];
            const std::string name = op.is_object() && op.contains("op") && op.at("op").is_string()
                ? op.at("op").get<std::string>() : std::string{};
            applyOne(candidate, op);
            if (name.rfind("tempo.", 0) == 0) {
                tempoChanged = true;
                lastTempoOperation = i;
            }
            if (name.rfind("routing.", 0) == 0 || name.rfind("pad.", 0) == 0 || name.rfind("device.chain.", 0) == 0 || name == "track.output.set" || name == "routing.send.add" || name == "routing.send.update" || name == "routing.send.remove" || name == "send.add" || name == "send.update" || name == "send.remove" || name == "track.remove" || name == "track.delete" || name == "track.create" || name == "track.add" || name == "track.update" || name == "track.set" || name == "track.mixer.set" || name == "mixer.set" || name == "device.create" || name == "device.insert" || name == "device.remove" || name == "device.sidechain.set") {
                routingChanged = true; lastRoutingOp = i;
            }
            if (name.rfind("modulation.", 0) == 0 || name == "device.remove" || name == "track.remove" || name == "track.delete") { modulationChanged = true; lastModulationOp = i; }
        } catch (const CommandError& error) {
            result.issues.push_back({error.path, error.code, error.what(), i});
            return result;
        } catch (const std::exception& error) {
            result.issues.push_back({"ops[" + std::to_string(i) + "]", "invalid_operation", error.what(), i});
            return result;
        }
    }
    const bool hasAbsoluteClips = std::any_of(candidate.clips.begin(), candidate.clips.end(),
        [](const Clip& clip) { return clip.timebase == ClipTimebase::absolute; });
    if (tempoChanged && hasAbsoluteClips) {
        try {
            const TimelineClock clock(candidate, 0);
            for (std::size_t i = 0; i < candidate.clips.size(); ++i) {
                auto& clip = candidate.clips[i];
                if (clip.timebase != ClipTimebase::absolute) continue;
                setAbsoluteClipPosition(clip, clip.absoluteFrameAnchor, clock,
                                        "clips[" + std::to_string(i) + "]");
            }
        } catch (const CommandError& error) {
            result.issues.push_back({error.path, error.code, error.what(), lastTempoOperation});
            return result;
        } catch (const std::exception& error) {
            result.issues.push_back({"tempoMap", "unrepresentable_timeline_clock",
                                     error.what(), lastTempoOperation});
            return result;
        }
    }
    try { ensureMaster(candidate); }
    catch (const CommandError& error) {
        result.issues.push_back({error.path, error.code, error.what(), ops.empty() ? std::nullopt : std::optional<std::size_t>(ops.size() - 1)});
        return result;
    }
    if (routingChanged) validateRouting(candidate, lastRoutingOp, result.issues);
    if (modulationChanged) validateModulationGraph(candidate, lastModulationOp, result.issues);
    if (!result.issues.empty()) return result;
    const auto validation = validate(candidate);
    for (const auto& issue : validation.issues)
        result.issues.push_back({issue.path, issue.code, issue.message, ops.empty() ? std::nullopt : std::optional<std::size_t>(ops.size() - 1)});
    if (!result.issues.empty()) return result;
    result.candidate = std::move(candidate);
    return result;
}

} // namespace divisi
