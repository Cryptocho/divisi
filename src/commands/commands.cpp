#include <divisi/commands.hpp>

#include <divisi/effects.hpp>
#include <divisi/synth.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace divisi {
namespace {
using Json = nlohmann::json;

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

const ParamSpec* parameterSpec(std::string_view kind, std::string_view key) {
    if (kind == "synth") {
        for (const auto& spec : synthParameterSpecs()) if (spec.key == key) return &spec;
        return nullptr;
    }
    for (const auto& descriptor : effect_catalog()) {
        if (descriptor.deviceKind != kind) continue;
        for (const auto& spec : effect_parameters(descriptor.kind)) if (spec.key == key) return &spec;
    }
    return nullptr;
}
void checkParameterValue(const Device& device, std::string_view key, double value,
                         std::string_view unit, std::string_view path) {
    const auto* spec = parameterSpec(device.kind, key);
    if (spec == nullptr) fail(std::string(path), "capability_missing", "parameter is not in the stable device catalog: " + std::string(key));
    if (unit != spec->unit) fail(std::string(path), "invalid_unit", "expected unit '" + spec->unit + "' for " + device.kind + "/" + std::string(key));
    if (spec->readOnly) fail(std::string(path), "read_only_parameter", "parameter is read-only");
    if (value < spec->min || value > spec->max) fail(std::string(path), "out_of_range", "parameter value must be in [" + std::to_string(spec->min) + ", " + std::to_string(spec->max) + "] " + spec->unit);
    if (spec->valueType != ParamValueType::continuous && std::floor(value) != value)
        fail(std::string(path), "out_of_range", "discrete parameter requires an integer catalog value");
}

bool hasId(const Project& p, std::string_view id) {
    if (p.id == id) return true;
    for (const auto& x : p.outputs) if (x.id == id) return true;
    for (const auto& x : p.tracks) {
        if (x.id == id) return true;
        for (const auto& send : x.sends) if (send.id == id) return true;
    }
    for (const auto& x : p.devices) if (x.id == id) return true;
    for (const auto& x : p.patterns) {
        if (x.id == id) return true;
        for (const auto& note : x.notes) if (note.id == id) return true;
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
void requireFreshId(const Project& p, const std::string& id, std::string_view path) {
    if (id.empty() || id.find('/') != std::string::npos)
        fail(std::string(path), "invalid_id", "IDs must be non-empty and slash-free");
    if (hasId(p, id)) fail(std::string(path), "duplicate_id", "ID already exists: " + id);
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

Note makeNote(const Project& p, const Json& src, bool allowIdFallback = false) {
    if (!src.is_object()) fail("note", "invalid_type", "note must be an object");
    Note n;
    if (allowIdFallback && src.contains("id")) n.id = typed<std::string>(src.at("id"), "note.id", "string");
    else n.id = text(src, {"id"}, "note.id");
    requireFreshId(p, n.id, "note.id");
    n.start = requiredTime(src, {"start"}, "note.start");
    n.length = requiredTime(src, {"length"}, "note.length");
    if (n.length.numerator <= 0) fail("note.length", "invalid_duration", "note length must be positive");
    const auto pitch = integer(src, {"pitch"}, "note.pitch");
    if (pitch < 0 || pitch > 127) fail("note.pitch", "out_of_range", "MIDI pitch must be in [0,127]");
    n.pitch = static_cast<std::uint8_t>(pitch);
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
void updateClip(Clip& c, const Json& raw) {
    const Json f = canonicalFields(raw, {{"trackId", "track_id"}, {"patternId", "pattern_id"}, {"assetId", "asset_id"}, {"sourceOffset", "source_offset"}, {"sourceStartFrame", "source_start_frame"}, {"sourceEndFrame", "source_end_frame"}, {"absoluteFrameAnchor", "absolute_frame_anchor"}, {"absoluteDurationFrames", "absolute_duration_frames"}});
    if (f.contains("track_id")) c.trackId = typed<std::string>(f.at("track_id"), "fields.track_id", "string");
    if (f.contains("start")) c.start = timeValue(f.at("start"), "fields.start");
    if (f.contains("length")) {
        c.length = timeValue(f.at("length"), "fields.length");
        if (c.length.numerator <= 0) fail("fields.length", "invalid_duration", "clip length must be positive");
    }
    if (f.contains("timebase")) c.timebase = clipTimebase(typed<std::string>(f.at("timebase"), "fields.timebase", "string"), "fields.timebase");
    if (f.contains("pattern_id")) c.patternId = typed<std::string>(f.at("pattern_id"), "fields.pattern_id", "string");
    if (f.contains("asset_id")) c.assetId = typed<std::string>(f.at("asset_id"), "fields.asset_id", "string");
    if (f.contains("source_offset")) c.sourceOffset = timeValue(f.at("source_offset"), "fields.source_offset");
    if (f.contains("source_start_frame")) c.sourceStartFrame = typed<std::uint64_t>(f.at("source_start_frame"), "fields.source_start_frame", "unsigned integer");
    if (f.contains("source_end_frame")) c.sourceEndFrame = typed<std::uint64_t>(f.at("source_end_frame"), "fields.source_end_frame", "unsigned integer");
    if (f.contains("absolute_frame_anchor")) c.absoluteFrameAnchor = typed<std::uint64_t>(f.at("absolute_frame_anchor"), "fields.absolute_frame_anchor", "unsigned integer");
    if (f.contains("absolute_duration_frames")) c.absoluteDurationFrames = typed<std::uint64_t>(f.at("absolute_duration_frames"), "fields.absolute_duration_frames", "unsigned integer");
    if (f.contains("loop")) c.loop = typed<bool>(f.at("loop"), "fields.loop", "boolean");
    if (f.contains("transpose")) c.transpose = typed<std::int32_t>(f.at("transpose"), "fields.transpose", "integer");
    if (f.contains("gain")) c.gain = typed<double>(f.at("gain"), "fields.gain", "number");
}
void updateNote(Note& n, const Json& raw) {
    if (raw.contains("start")) n.start = timeValue(raw.at("start"), "fields.start");
    if (raw.contains("length")) {
        n.length = timeValue(raw.at("length"), "fields.length");
        if (n.length.numerator <= 0) fail("fields.length", "invalid_duration", "note length must be positive");
    }
    if (raw.contains("pitch")) {
        const auto p = typed<std::int64_t>(raw.at("pitch"), "fields.pitch", "MIDI pitch");
        if (p < 0 || p > 127) fail("fields.pitch", "out_of_range", "MIDI pitch must be in [0,127]");
        n.pitch = static_cast<std::uint8_t>(p);
    }
    if (raw.contains("cents")) n.cents = typed<double>(raw.at("cents"), "fields.cents", "number");
    if (raw.contains("velocity_midi")) {
        const double midi = typed<double>(raw.at("velocity_midi"), "fields.velocity_midi", "MIDI velocity");
        if (midi < 0 || midi > 127) fail("fields.velocity_midi", "out_of_range", "MIDI velocity must be in [0,127]");
        n.velocity = midi / 127.0;
    } else if (raw.contains("velocity")) {
        double value = typed<double>(raw.at("velocity"), "fields.velocity", "number");
        const auto unit = optionalText(raw, {"velocity_unit"}, "normalized", "fields.velocity_unit");
        if (unit == "midi") {
            if (value < 0 || value > 127) fail("fields.velocity", "out_of_range", "MIDI velocity must be in [0,127]");
            value /= 127.0;
        } else if (unit != "normalized") fail("fields.velocity_unit", "invalid_unit", "velocity unit must be normalized or midi");
        n.velocity = value;
    }
    if (n.velocity < 0.0 || n.velocity > 1.0) fail("fields.velocity", "out_of_range", "normalized velocity must be in [0,1]");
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
        p.clips.erase(std::remove_if(p.clips.begin(), p.clips.end(), [&](const Clip& c) { return c.trackId == id; }), p.clips.end());
        p.tracks.erase(it);
        for (auto& t : p.tracks) {
            if (t.outputId == id) t.outputId.clear();
            t.sends.erase(std::remove_if(t.sends.begin(), t.sends.end(), [&](const Send& s) { return s.targetTrackId == id; }), t.sends.end());
        }
        for (auto& d : p.devices) if (d.sidechainTrackId == id) d.sidechainTrackId.clear();
        p.devices.erase(std::remove_if(p.devices.begin(), p.devices.end(), [&](const Device& d) { return deviceIds.contains(d.id); }), p.devices.end());
        p.automation.erase(std::remove_if(p.automation.begin(), p.automation.end(), [&](const Automation& a) { return deviceIds.contains(a.target.deviceId); }), p.automation.end());
        p.modulations.erase(std::remove_if(p.modulations.begin(), p.modulations.end(), [&](const Modulation& m) { return deviceIds.contains(m.sourceDeviceId) || deviceIds.contains(m.target.deviceId); }), p.modulations.end());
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
        p.clips.push_back(std::move(c));
    } else if (kind == "clip.update" || kind == "clip.set") {
        const auto id = text(op, {"clip_id", "clipId", "id"}, "clip_id");
        auto& c = clip(p, id);
        updateClip(c, fieldsFor(op));
        if (!findTrack(p, c.trackId)) fail("fields.track_id", "invalid_reference", "unknown track ID: " + c.trackId);
        if (c.patternId.empty() == c.assetId.empty()) fail("fields", "invalid_clip_source", "clip must reference exactly one pattern or asset");
        if (!c.patternId.empty() && !findPattern(p, c.patternId)) fail("fields.pattern_id", "invalid_reference", "unknown pattern ID: " + c.patternId);
        if (!c.assetId.empty() && std::none_of(p.assets.begin(), p.assets.end(), [&](const Asset& a) { return a.id == c.assetId; })) fail("fields.asset_id", "invalid_reference", "unknown asset ID: " + c.assetId);
    } else if (kind == "clip.move") {
        auto& c = clip(p, text(op, {"clip_id", "clipId"}, "clip_id"));
        c.start = requiredTime(op, {"start", "to"}, "start");
        if (hasAny(op, {"track_id", "trackId"})) {
            c.trackId = text(op, {"track_id", "trackId"}, "track_id");
            if (!findTrack(p, c.trackId)) fail("track_id", "invalid_reference", "unknown track ID: " + c.trackId);
        }
    } else if (kind == "clip.resize") {
        auto& c = clip(p, text(op, {"clip_id", "clipId"}, "clip_id"));
        c.length = requiredTime(op, {"length"}, "length");
        if (c.length.numerator <= 0) fail("length", "invalid_duration", "clip length must be positive");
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
            copy.start = op.contains("start") ? timeValue(op.at("start"), "start") : source.start + source.length;
            if (hasAny(op, {"track_id", "trackId"})) copy.trackId = text(op, {"track_id", "trackId"}, "track_id");
            if (scope == "independent") {
                if (source.patternId.empty()) fail("scope", "invalid_scope", "independent copy requires a pattern clip");
                const auto newPatternId = text(op, {"new_pattern_id", "newPatternId"}, "new_pattern_id"); requireFreshId(p, newPatternId, "new_pattern_id");
                Pattern cloned = pattern(p, source.patternId); cloned.id = newPatternId;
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
            for (std::size_t i = 0; i < ids->size(); ++i) {
                at = at + spacing;
                Clip copy = source;
                copy.id = typed<std::string>((*ids)[i], "ids[" + std::to_string(i) + "]", "string"); requireFreshId(p, copy.id, "ids[" + std::to_string(i) + "]");
                copy.start = at;
                if (scope == "independent") {
                    if (source.patternId.empty()) fail("scope", "invalid_scope", "independent repetition requires a pattern clip");
                    const auto patternId = typed<std::string>((*patternIds)[i], "pattern_ids[" + std::to_string(i) + "]", "string"); requireFreshId(p, patternId, "pattern_ids[" + std::to_string(i) + "]");
                    Pattern cloned = pattern(p, source.patternId); cloned.id = patternId;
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
        if (const auto* notes = lookup(body, {"notes"})) {
            if (!notes->is_array()) fail("pattern.notes", "invalid_type", "notes must be an array");
            std::set<std::string> noteIds;
            for (const auto& item : *notes) {
                Note note = makeNote(p, item);
                if (!noteIds.insert(note.id).second) fail("pattern.notes", "duplicate_id", "Pattern contains duplicate note ID: " + note.id);
                pat.notes.push_back(std::move(note));
            }
        }
        p.patterns.push_back(std::move(pat));
    } else if (kind == "pattern.update" || kind == "pattern.set") {
        const auto id = text(op, {"pattern_id", "patternId", "id"}, "pattern_id");
        auto& pat = pattern(p, id);
        if (scopeOf(op) != "shared") fail("scope", "invalid_scope", "pattern.update edits a shared Pattern; use scope=shared");
        const auto& f = fieldsFor(op);
        if (f.contains("name")) pat.name = typed<std::string>(f.at("name"), "fields.name", "string");
        if (f.contains("loop_duration")) pat.loopDuration = timeValue(f.at("loop_duration"), "fields.loop_duration");
        else if (f.contains("loopDuration")) pat.loopDuration = timeValue(f.at("loopDuration"), "fields.loopDuration");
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
        if (copyScopeOf(op) != "independent") fail("scope", "invalid_scope", "pattern.copy always creates an independent Pattern");
        for (auto& n : copy.notes) {
            n.id = copy.id + "." + n.id;
            if (hasId(p, n.id)) fail("id", "duplicate_id", "derived note ID already exists: " + n.id);
        }
        p.patterns.push_back(std::move(copy));
    } else if (kind == "note.create" || kind == "note.add") {
        const auto patternId = text(op, {"pattern_id", "patternId"}, "pattern_id");
        auto& pat = pattern(p, patternId);
        const Json noteObj = readObject(op, {"note"}, "note");
        Note n = makeNote(p, noteObj);
        const auto scope = scopeOf(op);
        if (scope == "shared") pat.notes.push_back(std::move(n));
        else {
            const auto clipId = text(op, {"clip_id", "clipId"}, "clip_id");
            auto& target = clip(p, clipId);
            if (target.patternId != patternId) fail("clip_id", "invalid_reference", "clip does not reference selected pattern");
            const auto newPatternId = text(op, {"new_pattern_id", "newPatternId"}, "new_pattern_id"); requireFreshId(p, newPatternId, "new_pattern_id");
            Pattern clone = pat; clone.id = newPatternId;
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
            if (op.contains("start")) copy.start = timeValue(op.at("start"), "start");
            if (op.contains("length")) copy.length = timeValue(op.at("length"), "length");
            if (op.contains("pitch")) {
                const auto pitch = integer(op, {"pitch"}, "pitch"); if (pitch < 0 || pitch > 127) fail("pitch", "out_of_range", "MIDI pitch must be in [0,127]"); copy.pitch = static_cast<std::uint8_t>(pitch);
            }
            if (op.contains("velocity") || op.contains("velocity_midi")) updateNote(copy, op);
            source.notes.push_back(std::move(copy));
        } else {
            std::string effectiveId;
            auto& pat = scopedPattern(p, op, patternId, noteId, effectiveId);
            auto it = std::find_if(pat.notes.begin(), pat.notes.end(), [&](const Note& n) { return n.id == effectiveId; });
            if (it == pat.notes.end()) fail("note_id", "invalid_reference", "note disappeared while copying pattern");
            if (kind == "note.remove" || kind == "note.delete") pat.notes.erase(it);
            else updateNote(*it, fieldsFor(op));
        }
    } else if (kind == "device.create") {
        const Json body = readObject(op, {"device"}, "device");
        Device d;
        d.id = text(body, {"id"}, "device.id"); requireFreshId(p, d.id, "device.id");
        d.kind = text(body, {"kind"}, "device.kind");
        if (d.kind != "synth" && !std::any_of(effect_catalog().begin(), effect_catalog().end(), [&](const EffectDescriptor& desc) { return desc.deviceKind == d.kind; }))
            fail("device.kind", "capability_missing", "unknown device kind; query deviceCatalog() for supported stable kinds");
        const auto version = optionalInteger(body, {"algorithm_version", "algorithmVersion"}, 1, "device.algorithm_version");
        if (version <= 0 || version > std::numeric_limits<std::uint32_t>::max()) fail("device.algorithm_version", "out_of_range", "algorithm version must be a positive uint32");
        d.algorithmVersion = static_cast<std::uint32_t>(version);
        d.seed = typed<std::uint64_t>(body.value("seed", Json(0)), "device.seed", "unsigned integer");
        d.sidechainTrackId = optionalText(body, {"sidechain_track_id", "sidechainTrackId"}, {}, "device.sidechain_track_id");
        d.sidechainPreFader = optionalBool(body, {"sidechain_pre_fader", "sidechainPreFader"}, true, "device.sidechain_pre_fader");
        if (!d.sidechainTrackId.empty() && !findTrack(p, d.sidechainTrackId)) fail("device.sidechain_track_id", "invalid_reference", "unknown sidechain track ID: " + d.sidechainTrackId);
        for (const auto& desc : effect_catalog()) if (desc.deviceKind == d.kind) for (const auto& spec : effect_parameters(desc.kind)) d.parameters.emplace(spec.key, spec.defaultValue);
        if (d.kind == "synth") for (const auto& spec : synthParameterSpecs()) d.parameters.emplace(spec.key, spec.defaultValue);
        if (const auto* params = lookup(body, {"parameters"})) {
            if (!params->is_object()) fail("device.parameters", "invalid_type", "parameters must be an object of parameter values");
            const Json units = body.value("parameter_units", Json::object());
            if (!units.is_object()) fail("device.parameter_units", "invalid_type", "parameter_units must be an object");
            for (auto it = params->begin(); it != params->end(); ++it) {
                const auto* spec = parameterSpec(d.kind, it.key());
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
    } else if (kind == "device.remove") {
        const auto id = text(op, {"device_id", "deviceId", "id"}, "device_id");
        if (!findDevice(p, id)) fail("device_id", "invalid_reference", "unknown device ID: " + id);
        for (auto& t : p.tracks) t.deviceIds.erase(std::remove(t.deviceIds.begin(), t.deviceIds.end(), id), t.deviceIds.end());
        p.devices.erase(std::remove_if(p.devices.begin(), p.devices.end(), [&](const Device& d) { return d.id == id; }), p.devices.end());
        p.automation.erase(std::remove_if(p.automation.begin(), p.automation.end(), [&](const Automation& a) { return a.target.deviceId == id; }), p.automation.end());
        p.modulations.erase(std::remove_if(p.modulations.begin(), p.modulations.end(), [&](const Modulation& m) { return m.sourceDeviceId == id || m.target.deviceId == id; }), p.modulations.end());
    } else if (kind == "device.chain.set" || kind == "device.chain.add" || kind == "device.chain.remove" || kind == "device.chain.move") {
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
            if (kind == "device.chain.add") {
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
        m.sourceDeviceId = text(op, {"source_device_id", "sourceDeviceId", "source"}, "source");
        if (m.sourceDeviceId.find('/') != std::string::npos) {
            ParameterAddress sourceAddress;
            try { sourceAddress = parseParameterAddress(m.sourceDeviceId); }
            catch (const std::exception& e) { fail("source", "invalid_address", e.what()); }
            if (sourceAddress.key != "out") fail("source", "invalid_address", "modulation source port must be /out");
            m.sourceDeviceId = sourceAddress.deviceId;
        }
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
        const auto& sourceDevice = device(p, m.sourceDeviceId, "source");
        const auto& targetDevice = device(p, m.target.deviceId, "target");
        const auto* spec = parameterSpec(targetDevice.kind, m.target.key);
        if (!spec) fail("target", "capability_missing", "target parameter is not in stable device catalog");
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
        if (m.mapping == "octave" && sourceDevice.kind != "envelope")
            fail("source", "invalid_reference", "octave side-chain modulation must source an envelope follower");
        m.bipolar = optionalBool(op, {"bipolar"}, m.mapping != "unipolar", "bipolar");
        if (m.id.empty()) m.id = newId(p, "mod." + m.sourceDeviceId + "." + m.target.deviceId + "." + m.target.key);
        requireFreshId(p, m.id, "id");
        p.modulations.push_back(std::move(m));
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
        const auto& targetDevice = device(p, a.target.deviceId, "automation.target");
        const auto* spec = parameterSpec(targetDevice.kind, a.target.key);
        if (!spec) fail("automation.target", "capability_missing", "automation target is not in stable device catalog");
        const auto unit = text(body, {"unit"}, "automation.unit");
        a.interpolation = optionalText(body, {"interpolation"}, "linear", "automation.interpolation");
        if (a.interpolation != "step" && a.interpolation != "linear" && a.interpolation != "cubic")
            fail("automation.interpolation", "invalid_value", "interpolation must be step, linear, or cubic");
        if (const auto* points = lookup(body, {"points"})) {
            if (!points->is_array()) fail("automation.points", "invalid_type", "points must be an array");
            for (std::size_t i = 0; i < points->size(); ++i) {
                const auto& pt = (*points)[i];
                AutomationPoint point{requiredTime(pt, {"at"}, "automation.points.at"), number(pt, {"value"}, "automation.points.value"), {}};
                checkParameterValue(targetDevice, a.target.key, point.value, unit, "automation.points[" + std::to_string(i) + "].value");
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
            const auto& targetDevice = device(p, it->target.deviceId, "fields.target");
            const auto* spec = parameterSpec(targetDevice.kind, it->target.key);
            if (!spec) fail("fields.target", "capability_missing", "automation target is not in stable device catalog");
            const auto unit = text(f, {"unit"}, "fields.unit");
            if (unit != spec->unit) fail("fields.unit", "invalid_unit", "expected unit '" + spec->unit + "'");
            for (const auto& point : it->points)
                checkParameterValue(targetDevice, it->target.key, point.value, unit, "automation.points.value");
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
            laneIt->points.erase(pointIt);
        } else {
            const auto& d = device(p, laneIt->target.deviceId, "automation.target");
            const auto unit = text(op, {"unit"}, "unit");
            const double value = number(op, {"value"}, "value"); checkParameterValue(d, laneIt->target.key, value, unit, "value");
            if (kind == "automation.point.add" && pointIt != laneIt->points.end()) fail("at", "duplicate_point", "automation point already exists at time");
            if (kind == "automation.point.set" && pointIt == laneIt->points.end()) fail("at", "invalid_reference", "no point at requested time");
            if (pointIt == laneIt->points.end()) laneIt->points.push_back({at, value, {}}); else pointIt->value = value;
            std::sort(laneIt->points.begin(), laneIt->points.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
        }
    } else if (kind == "tempo.set" || kind == "tempo.point.add" || kind == "tempo.point.update") {
        const double bpm = number(op, {"bpm", "value"}, "bpm");
        if (bpm <= 0.0) fail("bpm", "out_of_range", "tempo must be positive");
        const MusicalTime at = op.contains("at") ? timeValue(op.at("at"), "at") : MusicalTime{};
        auto it = std::find_if(p.tempoMap.begin(), p.tempoMap.end(), [&](const TempoPoint& point) { return point.at == at; });
        if (kind == "tempo.point.add" && it != p.tempoMap.end()) fail("at", "duplicate_point", "tempo point already exists at time");
        if (kind == "tempo.point.update" && it == p.tempoMap.end()) fail("at", "invalid_reference", "no tempo point at requested time");
        if (it == p.tempoMap.end()) p.tempoMap.push_back({at, bpm, {}}); else it->bpm = bpm;
        std::sort(p.tempoMap.begin(), p.tempoMap.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
    } else if (kind == "tempo.point.remove") {
        const auto at = requiredTime(op, {"at"}, "at");
        if (at == MusicalTime{}) fail("at", "invalid_value", "the initial tempo point at zero cannot be removed");
        const auto old = p.tempoMap.size(); p.tempoMap.erase(std::remove_if(p.tempoMap.begin(), p.tempoMap.end(), [&](const TempoPoint& point) { return point.at == at; }), p.tempoMap.end());
        if (old == p.tempoMap.size()) fail("at", "invalid_reference", "no tempo point at requested time");
    } else {
        fail("op", "unknown_operation", "unsupported operation: " + kind);
    }
}

} // namespace

Json deviceCatalog() {
    Json result = Json::array();
    const auto append = [&](std::string_view kind, std::span<const ParamSpec> specs) {
        Json params = Json::array();
        for (const auto& spec : specs) {
            const char* valueType = spec.valueType == ParamValueType::continuous ? "continuous" :
                                    spec.valueType == ParamValueType::discrete ? "discrete" : "toggle";
            params.push_back({{"key", spec.key}, {"name", spec.name}, {"unit", spec.unit},
                              {"min", spec.min}, {"max", spec.max}, {"default", spec.defaultValue},
                              {"automatable", spec.automatable}, {"read_only", spec.readOnly}, {"value_type", valueType}});
        }
        result.push_back({{"kind", kind}, {"parameters", std::move(params)}});
    };
    append("synth", synthParameterSpecs());
    for (const auto& descriptor : effect_catalog()) append(descriptor.deviceKind, effect_parameters(descriptor.kind));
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
    bool routingChanged = false;
    bool modulationChanged = false;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        try {
            const auto& op = ops[i];
            const std::string name = op.is_object() && op.contains("op") && op.at("op").is_string()
                ? op.at("op").get<std::string>() : std::string{};
            applyOne(candidate, op);
            if (name.rfind("routing.", 0) == 0 || name == "track.output.set" || name == "routing.send.add" || name == "routing.send.update" || name == "routing.send.remove" || name == "send.add" || name == "send.update" || name == "send.remove" || name == "track.remove" || name == "track.delete" || name == "track.create" || name == "track.add" || name == "track.update" || name == "track.set" || name == "track.mixer.set" || name == "mixer.set") {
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
        result.issues.push_back({issue.path, issue.code, issue.message, std::nullopt});
    if (!result.issues.empty()) return result;
    result.candidate = std::move(candidate);
    return result;
}

} // namespace divisi
