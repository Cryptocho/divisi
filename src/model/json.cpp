#include <divisi/model.hpp>
#include <divisi/timeline_clock.hpp>

#include <nlohmann/json.hpp>

#include <initializer_list>
#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace divisi {
namespace {

using Json = nlohmann::json;
template <typename Range, typename Convert>
Json idOrderedArray(const Range& range, Convert convert) {
    using Value = typename Range::value_type;
    std::vector<const Value*> ordered;
    ordered.reserve(range.size());
    for (const auto& item : range) ordered.push_back(&item);
    std::sort(ordered.begin(), ordered.end(), [](const Value* lhs, const Value* rhs) {
        return lhs->id < rhs->id;
    });
    Json result = Json::array();
    for (const auto* item : ordered) result.push_back(convert(*item));
    return result;
}


[[noreturn]] void typeError(std::string_view path, std::string_view expected) {
    throw ModelError("invalid project JSON at " + std::string(path) + ": expected " + std::string(expected));
}

template <typename T>
T required(const Json& object, const char* key, std::string_view path) {
    if (!object.is_object() || !object.contains(key)) typeError(path, key);
    try {
        return object.at(key).get<T>();
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON at " + std::string(path) + "." + key + ": " + error.what());
    }
}

template <typename T>
T withDefault(const Json& object, const char* key, T fallback, std::string_view path) {
    if (!object.is_object() || !object.contains(key)) return fallback;
    try {
        return object.at(key).get<T>();
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON at " + std::string(path) + "." + key + ": " + error.what());
    }
}

void requireObject(const Json& value, std::string_view path) {
    if (!value.is_object()) typeError(path, "object");
}
void requireArray(const Json& value, std::string_view path) {
    if (!value.is_array()) typeError(path, "array");
}

void rejectUnknownProperties(const Json& object, std::initializer_list<std::string_view> allowed,
                             std::string_view path) {
    requireObject(object, path);
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end()) {
            throw ModelError("invalid project JSON at " + std::string(path) +
                             ": unknown reserved child property '" + it.key() + "'");
        }
    }
}
JsonExtensions readExtensions(const Json& object, std::initializer_list<std::string_view> known,
                              std::string_view path) {
    requireObject(object, path);
    JsonExtensions result;
    for (auto it = object.begin(); it != object.end(); ++it) {
        bool recognized = false;
        for (const auto key : known) {
            if (it.key() == key) { recognized = true; break; }
        }
        if (!recognized) result.rawValues.emplace(it.key(), it.value().dump(-1, ' ', false, Json::error_handler_t::strict));
    }
    return result;
}

void mergeExtensions(Json& object, const JsonExtensions& extensions) {
    for (const auto& [key, raw] : extensions.rawValues) {
        if (object.contains(key)) throw ModelError("extension property collides with known property: " + key);
        Json value;
        try {
            value = Json::parse(raw);
        } catch (const std::exception& error) {
            throw ModelError("invalid extension JSON for '" + key + "': " + error.what());
        }
        object[key] = std::move(value);
    }
}
void rejectExtensionCollision(const JsonExtensions& extensions, std::string_view key) {
    if (extensions.rawValues.contains(key)) {
        throw ModelError("extension property collides with known property: " + std::string(key));
    }
}

Json musicalTimeJson(const MusicalTime& time) {
    return Json{{"denominator", time.denominator}, {"numerator", time.numerator}};
}
std::int64_t exactSignedInteger(const Json& value, std::string_view path) {
    if (value.is_number_unsigned()) {
        const auto number = value.get<std::uint64_t>();
        if (number > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            throw ModelError("invalid project JSON at " + std::string(path) + ": integer is outside int64 range");
        return static_cast<std::int64_t>(number);
    }
    if (!value.is_number_integer())
        typeError(path, "integer");
    return value.get<std::int64_t>();
}
std::uint64_t exactUnsignedInteger(const Json& value, std::uint64_t maximum, std::string_view path) {
    std::uint64_t number = 0;
    if (value.is_number_unsigned()) number = value.get<std::uint64_t>();
    else if (value.is_number_integer()) {
        const auto signedNumber = value.get<std::int64_t>();
        if (signedNumber < 0) throw ModelError("invalid project JSON at " + std::string(path) + ": integer cannot be negative");
        number = static_cast<std::uint64_t>(signedNumber);
    } else {
        typeError(path, "integer");
    }
    if (number > maximum)
        throw ModelError("invalid project JSON at " + std::string(path) + ": integer is outside the supported range");
    return number;
}

std::uint64_t requiredUnsigned(const Json& object, const char* key, std::uint64_t maximum,
                               std::string_view path) {
    return exactUnsignedInteger(required<Json>(object, key, path), maximum, std::string(path) + "." + key);
}

std::uint64_t withDefaultUnsigned(const Json& object, const char* key, std::uint64_t fallback,
                                 std::uint64_t maximum, std::string_view path) {
    if (!object.is_object() || !object.contains(key)) return fallback;
    return exactUnsignedInteger(object.at(key), maximum, std::string(path) + "." + key);
}
Json toJson(const PlaybackWindow& value) {
    return Json{{"end_frame", value.endFrame}, {"start_frame", value.startFrame}};
}

PlaybackWindow readPlaybackWindow(const Json& value, std::string_view path) {
    rejectUnknownProperties(value, {"start_frame", "end_frame"}, path);
    return {
        exactUnsignedInteger(required<Json>(value, "start_frame", path),
                            std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".start_frame"),
        exactUnsignedInteger(required<Json>(value, "end_frame", path),
                            std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".end_frame")
    };
}

Json toJson(const ClipPlaybackMask& value) {
    Json windows = Json::array();
    for (const auto& window : value.windows) windows.push_back(toJson(window));
    Json out{{"sample_rate", value.sampleRate}, {"schema_version", value.schemaVersion},
             {"take_id", value.takeId}, {"windows", std::move(windows)}};
    if (value.anchorFrame) out["anchor_frame"] = *value.anchorFrame;
    else out["anchor_seconds"] = value.anchorSeconds;
    return out;
}

ClipPlaybackMask readClipPlaybackMask(const Json& value, std::string_view path) {
    rejectUnknownProperties(value,
        {"schema_version", "take_id", "sample_rate", "anchor_frame", "anchor_seconds", "windows"}, path);
    ClipPlaybackMask result;
    result.schemaVersion = static_cast<std::uint32_t>(exactUnsignedInteger(
        required<Json>(value, "schema_version", path), 1, std::string(path) + ".schema_version"));
    result.takeId = required<std::string>(value, "take_id", path);
    result.sampleRate = static_cast<std::uint32_t>(exactUnsignedInteger(
        required<Json>(value, "sample_rate", path), 768000, std::string(path) + ".sample_rate"));
    const bool hasFrame = value.contains("anchor_frame");
    const bool hasSeconds = value.contains("anchor_seconds");
    if (hasFrame == hasSeconds) {
        throw ModelError("invalid project JSON at " + std::string(path) + ": exactly one anchor form is required");
    }
    if (hasFrame) {
        result.anchorFrame = exactUnsignedInteger(value.at("anchor_frame"),
            std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".anchor_frame");
    } else {
        result.anchorSeconds = required<std::string>(value, "anchor_seconds", path);
    }
    const auto& windows = required<Json>(value, "windows", path);
    requireArray(windows, std::string(path) + ".windows");
    if (windows.empty() || windows.size() > maxPlaybackMaskWindowsPerClip) {
        throw ModelError("invalid project JSON at " + std::string(path) + ".windows: window count exceeds limit or is empty");
    }
    result.windows.reserve(windows.size());
    for (std::size_t i = 0; i < windows.size(); ++i) {
        result.windows.push_back(readPlaybackWindow(
            windows[i], std::string(path) + ".windows[" + std::to_string(i) + "]"));
    }
    try {
        validateClipPlaybackMask(result);
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON at " + std::string(path) + ": " + error.what());
    }
    return result;
}

Json toJson(const TrackFreeze& value) {
    return Json{{"algorithm_version", value.algorithmVersion}, {"asset_id", value.assetId},
                {"content_hash", value.contentHash}, {"dependency_hash", value.dependencyHash},
                {"program_end_frame", value.programEndFrame}, {"sample_rate", value.sampleRate},
                {"schema_version", value.schemaVersion}, {"seed", value.seed},
                {"source_revision", value.sourceRevision}, {"tail_frames", value.tailFrames},
                {"tail_truncated", value.tailTruncated}};
}

TrackFreeze readTrackFreeze(const Json& value, std::string_view path) {
    rejectUnknownProperties(value,
        {"schema_version", "algorithm_version", "asset_id", "content_hash", "source_revision",
         "dependency_hash", "sample_rate", "seed", "program_end_frame", "tail_frames", "tail_truncated"},
        path);
    TrackFreeze result;
    result.schemaVersion = static_cast<std::uint32_t>(exactUnsignedInteger(
        required<Json>(value, "schema_version", path), currentTrackFreezeSchemaVersion,
        std::string(path) + ".schema_version"));
    result.algorithmVersion = static_cast<std::uint32_t>(exactUnsignedInteger(
        required<Json>(value, "algorithm_version", path), std::numeric_limits<std::uint32_t>::max(),
        std::string(path) + ".algorithm_version"));
    result.assetId = required<Id>(value, "asset_id", path);
    result.contentHash = required<std::string>(value, "content_hash", path);
    result.sourceRevision = required<std::string>(value, "source_revision", path);
    result.dependencyHash = required<std::string>(value, "dependency_hash", path);
    result.sampleRate = static_cast<std::uint32_t>(exactUnsignedInteger(
        required<Json>(value, "sample_rate", path), 768000, std::string(path) + ".sample_rate"));
    result.seed = exactUnsignedInteger(required<Json>(value, "seed", path),
        std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".seed");
    result.programEndFrame = exactUnsignedInteger(required<Json>(value, "program_end_frame", path),
        std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".program_end_frame");
    result.tailFrames = exactUnsignedInteger(required<Json>(value, "tail_frames", path),
        std::numeric_limits<std::uint64_t>::max(), std::string(path) + ".tail_frames");
    const auto& truncated = required<Json>(value, "tail_truncated", path);
    if (!truncated.is_boolean()) typeError(std::string(path) + ".tail_truncated", "boolean");
    result.tailTruncated = truncated.get<bool>();
    return result;
}
MusicalTime readMusicalTime(const Json& value, std::string_view path, bool strictIntegers = false) {
    requireObject(value, path);
    if (!value.contains("numerator")) typeError(std::string(path) + ".numerator", "numerator");
    if (!value.contains("denominator")) typeError(std::string(path) + ".denominator", "denominator");
    const auto numerator = strictIntegers
        ? exactSignedInteger(value.at("numerator"), std::string(path) + ".numerator")
        : required<std::int64_t>(value, "numerator", path);
    const auto denominator = strictIntegers
        ? exactSignedInteger(value.at("denominator"), std::string(path) + ".denominator")
        : required<std::int64_t>(value, "denominator", path);
    try {
        return {numerator, denominator};
    } catch (const std::exception& error) {
        throw ModelError("invalid musical time at " + std::string(path) + ": " + error.what());
    }
}

std::string trackKindName(TrackKind kind) {
    switch (kind) {
    case TrackKind::instrument: return "instrument";
    case TrackKind::audio: return "audio";
    case TrackKind::bus: return "bus";
    case TrackKind::master: return "master";
    case TrackKind::reference: return "reference";
    }
    throw ModelError("invalid TrackKind value");
}
TrackKind readTrackKind(const Json& value, std::string_view path) {
    const auto name = value.get<std::string>();
    if (name == "instrument") return TrackKind::instrument;
    if (name == "audio") return TrackKind::audio;
    if (name == "bus") return TrackKind::bus;
    if (name == "master") return TrackKind::master;
    if (name == "reference") return TrackKind::reference;
    throw ModelError("invalid project JSON at " + std::string(path) + ": unknown track kind '" + name + "'");
}

std::string timebaseName(ClipTimebase timebase) {
    switch (timebase) {
    case ClipTimebase::musical: return "musical";
    case ClipTimebase::absolute: return "absolute";
    }
    throw ModelError("invalid ClipTimebase value");
}
ClipTimebase readTimebase(const Json& value, std::string_view path) {
    const auto name = value.get<std::string>();
    if (name == "musical") return ClipTimebase::musical;
    if (name == "absolute") return ClipTimebase::absolute;
    throw ModelError("invalid project JSON at " + std::string(path) + ": unknown clip timebase '" + name + "'");
}

Json toJson(const TempoPoint& value) {
    Json out{{"at", musicalTimeJson(value.at)}, {"bpm", value.bpm}};
    mergeExtensions(out, value.extensions);
    return out;
}
TempoPoint readTempoPoint(const Json& value, std::string_view path) {
    requireObject(value, path);
    TempoPoint result;
    result.at = readMusicalTime(required<Json>(value, "at", path), std::string(path) + ".at");
    result.bpm = required<double>(value, "bpm", path);
    result.extensions = readExtensions(value, {"at", "bpm"}, path);
    return result;
}
Json toJson(const TimeSignaturePoint& value) {
    Json out{{"at", musicalTimeJson(value.at)}, {"denominator", value.denominator}, {"numerator", value.numerator}};
    mergeExtensions(out, value.extensions);
    return out;
}
TimeSignaturePoint readTimeSignaturePoint(const Json& value, std::string_view path) {
    requireObject(value, path);
    TimeSignaturePoint result;
    result.at = readMusicalTime(required<Json>(value, "at", path), std::string(path) + ".at");
    result.numerator = static_cast<std::uint16_t>(requiredUnsigned(value, "numerator", 65535, path));
    result.denominator = static_cast<std::uint16_t>(requiredUnsigned(value, "denominator", 65535, path));
    result.extensions = readExtensions(value, {"at", "numerator", "denominator"}, path);
    return result;
}

Json toJson(const Send& value) {
    Json out{{"gain", value.gain}, {"id", value.id}, {"pre_fader", value.preFader},
             {"sidechain", value.sidechain}, {"target_track_id", value.targetTrackId}};
    mergeExtensions(out, value.extensions);
    return out;
}
Send readSend(const Json& value, std::string_view path) {
    requireObject(value, path);
    Send result;
    result.id = required<Id>(value, "id", path);
    result.targetTrackId = required<Id>(value, "target_track_id", path);
    result.gain = required<double>(value, "gain", path);
    result.preFader = withDefault<bool>(value, "pre_fader", false, path);
    result.sidechain = withDefault<bool>(value, "sidechain", false, path);
    result.extensions = readExtensions(value, {"id", "target_track_id", "gain", "pre_fader", "sidechain"}, path);
    return result;
}

Json toJson(const Track& value) {
    Json deviceIds = value.deviceIds;
    Json sends = idOrderedArray(value.sends, [](const Send& send) { return toJson(send); });
    Json out{{"device_ids", std::move(deviceIds)}, {"enabled", value.enabled}, {"fader_db", value.faderDb},
             {"id", value.id}, {"kind", trackKindName(value.kind)}, {"muted", value.muted},
             {"name", value.name}, {"order", value.order}, {"output_id", value.outputId},
             {"pan", value.pan}, {"sends", std::move(sends)}, {"solo", value.solo},
             {"color", value.color ? Json(*value.color) : Json(nullptr)}};
    rejectExtensionCollision(value.extensions, "pre_fader_freeze");
    if (value.preFaderFreeze) out["pre_fader_freeze"] = toJson(*value.preFaderFreeze);
    mergeExtensions(out, value.extensions);
    return out;
}
Track readTrack(const Json& value, std::string_view path) {
    requireObject(value, path);
    Track result;
    result.id = required<Id>(value, "id", path);
    result.name = required<std::string>(value, "name", path);
    try { result.kind = readTrackKind(required<Json>(value, "kind", path), std::string(path) + ".kind"); }
    catch (const std::exception& error) { throw ModelError(error.what()); }
    result.order = required<std::int32_t>(value, "order", path);
    result.enabled = withDefault<bool>(value, "enabled", true, path);
    result.muted = withDefault<bool>(value, "muted", false, path);
    result.solo = withDefault<bool>(value, "solo", false, path);
    result.outputId = withDefault<Id>(value, "output_id", {}, path);
    result.faderDb = withDefault<double>(value, "fader_db", 0.0, path);
    result.pan = withDefault<double>(value, "pan", 0.0, path);
    if (value.contains("color") && !value.at("color").is_null()) result.color = required<std::string>(value, "color", path);
    if (value.contains("device_ids")) {
        requireArray(value.at("device_ids"), std::string(path) + ".device_ids");
        result.deviceIds = value.at("device_ids").get<std::vector<Id>>();
    }
    if (value.contains("sends")) {
        requireArray(value.at("sends"), std::string(path) + ".sends");
        for (std::size_t i = 0; i < value.at("sends").size(); ++i) result.sends.push_back(readSend(value.at("sends")[i], std::string(path) + ".sends[" + std::to_string(i) + "]"));
    }
    if (value.contains("pre_fader_freeze")) {
        result.preFaderFreeze = readTrackFreeze(value.at("pre_fader_freeze"), std::string(path) + ".pre_fader_freeze");
    }
    result.extensions = readExtensions(value, {"id", "name", "kind", "order", "enabled", "muted", "solo", "output_id", "device_ids", "sends", "fader_db", "pan", "color", "pre_fader_freeze"}, path);
    return result;
}
Json toJson(const SamplePad& value) {
    Json out{{"asset_id", value.assetId}, {"attack_ms", value.attackMs}, {"choke_group", value.chokeGroup},
             {"decay_ms", value.decayMs}, {"end_frame", value.endFrame}, {"fade_in_frames", value.fadeInFrames},
             {"fade_out_frames", value.fadeOutFrames}, {"gain", value.gain}, {"id", value.id},
             {"key", static_cast<unsigned int>(value.key)}, {"loop", value.loop},
             {"loop_end_frame", value.loopEndFrame}, {"loop_start_frame", value.loopStartFrame},
             {"output_track_id", value.outputTrackId}, {"pitch_env_decay_ms", value.pitchEnvDecayMs},
             {"pitch_env_semitones", value.pitchEnvSemitones}, {"release_ms", value.releaseMs},
             {"root_key", static_cast<unsigned int>(value.rootKey)}, {"start_frame", value.startFrame},
             {"sustain", value.sustain}, {"tuning_cents", value.tuningCents}};
    mergeExtensions(out, value.extensions);
    return out;
}
SamplePad readSamplePad(const Json& value, std::string_view path) {
    requireObject(value, path);
    SamplePad result;
    result.id = required<Id>(value, "id", path);
    const auto key = requiredUnsigned(value, "key", 127, path);
    const auto rootKey = requiredUnsigned(value, "root_key", 127, path);
    if (key > std::numeric_limits<std::uint8_t>::max() || rootKey > std::numeric_limits<std::uint8_t>::max()) {
        throw ModelError("invalid MIDI key at " + std::string(path));
    }
    result.key = static_cast<std::uint8_t>(key);
    result.rootKey = static_cast<std::uint8_t>(rootKey);
    result.assetId = required<Id>(value, "asset_id", path);
    result.startFrame = requiredUnsigned(value, "start_frame", std::numeric_limits<std::uint64_t>::max(), path);
    result.endFrame = requiredUnsigned(value, "end_frame", std::numeric_limits<std::uint64_t>::max(), path);
    result.tuningCents = withDefault<double>(value, "tuning_cents", 0.0, path);
    result.gain = withDefault<double>(value, "gain", 1.0, path);
    result.loopStartFrame = withDefaultUnsigned(value, "loop_start_frame", 0, std::numeric_limits<std::uint64_t>::max(), path);
    result.loopEndFrame = withDefaultUnsigned(value, "loop_end_frame", 0, std::numeric_limits<std::uint64_t>::max(), path);
    result.loop = withDefault<bool>(value, "loop", false, path);
    result.fadeInFrames = withDefaultUnsigned(value, "fade_in_frames", 0, std::numeric_limits<std::uint64_t>::max(), path);
    result.fadeOutFrames = withDefaultUnsigned(value, "fade_out_frames", 0, std::numeric_limits<std::uint64_t>::max(), path);
    result.attackMs = withDefault<double>(value, "attack_ms", 0.0, path);
    result.decayMs = withDefault<double>(value, "decay_ms", 0.0, path);
    result.sustain = withDefault<double>(value, "sustain", 1.0, path);
    result.releaseMs = withDefault<double>(value, "release_ms", 0.0, path);
    result.pitchEnvSemitones = withDefault<double>(value, "pitch_env_semitones", 0.0, path);
    result.pitchEnvDecayMs = withDefault<double>(value, "pitch_env_decay_ms", 0.0, path);
    result.chokeGroup = withDefault<std::string>(value, "choke_group", {}, path);
    result.outputTrackId = withDefault<Id>(value, "output_track_id", {}, path);
    result.extensions = readExtensions(value, {"id", "key", "asset_id", "start_frame", "end_frame", "root_key", "tuning_cents", "gain", "loop_start_frame", "loop_end_frame", "loop", "fade_in_frames", "fade_out_frames", "attack_ms", "decay_ms", "sustain", "release_ms", "pitch_env_semitones", "pitch_env_decay_ms", "choke_group", "output_track_id"}, path);
    return result;
}

Json toJson(const Device& value) {
    Json out{{"algorithm_version", value.algorithmVersion}, {"asset_ids", value.assetIds}, {"id", value.id},
             {"kind", value.kind}, {"parameters", value.parameters}, {"seed", value.seed},
             {"sidechain_pre_fader", value.sidechainPreFader}, {"sidechain_track_id", value.sidechainTrackId}};
    rejectExtensionCollision(value.extensions, "pads");
    if (!value.pads.empty()) {
        Json pads = Json::array();
        for (const auto& pad : value.pads) pads.push_back(toJson(pad)); // vector order is explicit pad reorder state
        out["pads"] = std::move(pads);
    }
    if (value.external) {
        rejectExtensionCollision(value.extensions, "external");
        out["external"] = externalBindingToJson(*value.external);
    }
    mergeExtensions(out, value.extensions);
    return out;
}
Device readDevice(const Json& value, std::string_view path, std::uint32_t onWireSchemaVersion) {
    requireObject(value, path);
    Device result;
    result.id = required<Id>(value, "id", path);
    result.kind = required<std::string>(value, "kind", path);
    result.algorithmVersion = static_cast<std::uint32_t>(withDefaultUnsigned(value, "algorithm_version", 1, std::numeric_limits<std::uint32_t>::max(), path));
    result.seed = withDefaultUnsigned(value, "seed", 0, std::numeric_limits<std::uint64_t>::max(), path);
    if (value.contains("parameters")) result.parameters = required<std::map<std::string, double, std::less<>>>(value, "parameters", path);
    if (value.contains("asset_ids")) result.assetIds = required<std::vector<Id>>(value, "asset_ids", path);
    result.sidechainTrackId = withDefault<Id>(value, "sidechain_track_id", {}, path);
    result.sidechainPreFader = withDefault<bool>(value, "sidechain_pre_fader", true, path);
    if (value.contains("pads")) {
        requireArray(value.at("pads"), std::string(path) + ".pads");
        for (std::size_t i = 0; i < value.at("pads").size(); ++i) result.pads.push_back(readSamplePad(value.at("pads")[i], std::string(path) + ".pads[" + std::to_string(i) + "]"));
    }
    if (result.kind == "external") {
        if (onWireSchemaVersion != 3)
            throw ModelError("external device requires snapshot schema_version 3");
        if (!value.contains("external"))
            throw ModelError("invalid project JSON at " + std::string(path) + ".external: missing binding");
        try {
            result.external = externalBindingFromJson(value.at("external"));
        } catch (const std::exception& error) {
            throw ModelError("invalid project JSON at " + std::string(path) + ".external: " + error.what());
        }
        result.extensions = readExtensions(value, {"id", "kind", "algorithm_version", "seed", "parameters", "asset_ids", "sidechain_track_id", "sidechain_pre_fader", "pads", "external"}, path);
    } else {
        // A non-external device may still carry an opaque legacy extension
        // named "external", including in a mixed schema-v3 snapshot.
        result.extensions = readExtensions(value, {"id", "kind", "algorithm_version", "seed", "parameters", "asset_ids", "sidechain_track_id", "sidechain_pre_fader", "pads"}, path);
    }
    return result;
}

Json toJson(const NamedOutput& value) {
    Json out{{"channels", value.channels}, {"id", value.id}, {"name", value.name}};
    mergeExtensions(out, value.extensions);
    return out;
}
NamedOutput readOutput(const Json& value, std::string_view path) {
    requireObject(value, path);
    NamedOutput result;
    result.id = required<Id>(value, "id", path);
    result.name = required<std::string>(value, "name", path);
    result.channels = static_cast<std::uint16_t>(withDefaultUnsigned(value, "channels", 2, 65535, path));
    result.extensions = readExtensions(value, {"id", "name", "channels"}, path);
    return result;
}

Json toJson(const ExpressionPoint& value) {
    Json out{{"offset", musicalTimeJson(value.offset)}, {"value", value.value}};
    mergeExtensions(out, value.extensions);
    return out;
}
ExpressionPoint readExpressionPoint(const Json& value, std::string_view path) {
    requireObject(value, path);
    ExpressionPoint result;
    result.offset = readMusicalTime(required<Json>(value, "offset", path), std::string(path) + ".offset");
    result.value = required<double>(value, "value", path);
    result.extensions = readExtensions(value, {"offset", "value"}, path);
    return result;
}

Json toJson(const Note& value) {
    Json pitch = Json::array(), pressure = Json::array(), timbre = Json::array();
    for (const auto& point : value.pitchExpression) pitch.push_back(toJson(point));
    for (const auto& point : value.pressureExpression) pressure.push_back(toJson(point));
    for (const auto& point : value.timbreExpression) timbre.push_back(toJson(point));
    Json out{{"cents", value.cents}, {"id", value.id}, {"length", musicalTimeJson(value.length)},
             {"pitch", static_cast<unsigned int>(value.pitch)}, {"pitch_expression", std::move(pitch)},
             {"pressure_expression", std::move(pressure)}, {"start", musicalTimeJson(value.start)},
             {"timbre_expression", std::move(timbre)}, {"velocity", value.velocity}};
    rejectExtensionCollision(value.extensions, "channel");
    if (value.channel != 0) out["channel"] = static_cast<unsigned int>(value.channel);
    mergeExtensions(out, value.extensions);
    return out;
}
std::string midiControlKindName(MidiControlKind kind) {
    switch (kind) {
    case MidiControlKind::controlChange: return "cc";
    case MidiControlKind::pitchBend: return "pitch_bend";
    }
    throw ModelError("invalid MidiControlKind value");
}
MidiControlKind readMidiControlKind(const Json& value, std::string_view path) {
    if (!value.is_string()) typeError(path, "cc or pitch_bend");
    const auto name = value.get<std::string>();
    if (name == "cc") return MidiControlKind::controlChange;
    if (name == "pitch_bend") return MidiControlKind::pitchBend;
    throw ModelError("invalid project JSON at " + std::string(path) + ": unknown MIDI control kind '" + name + "'");
}
Json toJson(const MidiControlPoint& value) {
    Json out{{"at", musicalTimeJson(value.at)}, {"channel", static_cast<unsigned int>(value.channel)},
             {"controller", static_cast<unsigned int>(value.controller)}, {"id", value.id},
             {"kind", midiControlKindName(value.kind)}, {"value", static_cast<unsigned int>(value.value)}};
    mergeExtensions(out, value.extensions);
    return out;
}
MidiControlPoint readMidiControlPoint(const Json& value, std::string_view path) {
    requireObject(value, path);
    MidiControlPoint result;
    result.id = required<Id>(value, "id", path);
    result.at = readMusicalTime(required<Json>(value, "at", path), std::string(path) + ".at", true);
    result.kind = readMidiControlKind(required<Json>(value, "kind", path), std::string(path) + ".kind");
    result.channel = static_cast<std::uint8_t>(exactUnsignedInteger(required<Json>(value, "channel", path), 15, std::string(path) + ".channel"));
    result.controller = static_cast<std::uint8_t>(exactUnsignedInteger(required<Json>(value, "controller", path), 127, std::string(path) + ".controller"));
    const auto valueMaximum = result.kind == MidiControlKind::controlChange ? 127U : 16383U;
    result.value = static_cast<std::uint16_t>(exactUnsignedInteger(required<Json>(value, "value", path), valueMaximum, std::string(path) + ".value"));
    if (result.kind == MidiControlKind::pitchBend && result.controller != 0)
        throw ModelError("invalid project JSON at " + std::string(path) + ".controller: pitch bend controller must be zero");
    result.extensions = readExtensions(value, {"id", "at", "kind", "channel", "controller", "value"}, path);
    return result;
}
std::vector<MidiControlPoint> readMidiControlArray(const Json& object, const char* key, std::string_view path) {
    std::vector<MidiControlPoint> result;
    if (!object.contains(key)) return result;
    requireArray(object.at(key), std::string(path) + "." + key);
    result.reserve(object.at(key).size());
    for (std::size_t i = 0; i < object.at(key).size(); ++i)
        result.push_back(readMidiControlPoint(object.at(key)[i], std::string(path) + "." + key + "[" + std::to_string(i) + "]"));
    return result;
}
std::vector<ExpressionPoint> readExpressionArray(const Json& object, const char* key, std::string_view path) {
    std::vector<ExpressionPoint> result;
    if (!object.contains(key)) return result;
    requireArray(object.at(key), std::string(path) + "." + key);
    for (std::size_t i = 0; i < object.at(key).size(); ++i) result.push_back(readExpressionPoint(object.at(key)[i], std::string(path) + "." + key + "[" + std::to_string(i) + "]"));
    return result;
}
Note readNote(const Json& value, std::string_view path) {
    requireObject(value, path);
    Note result;
    result.id = required<Id>(value, "id", path);
    result.start = readMusicalTime(required<Json>(value, "start", path), std::string(path) + ".start");
    result.length = readMusicalTime(required<Json>(value, "length", path), std::string(path) + ".length");
    const auto pitch = requiredUnsigned(value, "pitch", 127, path);
    if (pitch > std::numeric_limits<std::uint8_t>::max()) throw ModelError("invalid MIDI pitch at " + std::string(path));
    result.pitch = static_cast<std::uint8_t>(pitch);
    result.cents = withDefault<double>(value, "cents", 0.0, path);
    result.velocity = required<double>(value, "velocity", path);
    result.pitchExpression = readExpressionArray(value, "pitch_expression", path);
    result.pressureExpression = readExpressionArray(value, "pressure_expression", path);
    const auto channel = withDefaultUnsigned(value, "channel", 0, 15, path);
    if (channel > std::numeric_limits<std::uint8_t>::max()) throw ModelError("invalid MIDI channel at " + std::string(path));
    result.channel = static_cast<std::uint8_t>(channel);
    result.timbreExpression = readExpressionArray(value, "timbre_expression", path);
    result.extensions = readExtensions(value, {"id", "start", "length", "pitch", "cents", "velocity", "pitch_expression", "pressure_expression", "timbre_expression", "channel"}, path);
    return result;
}

Json toJson(const Pattern& value) {
    Json notes = idOrderedArray(value.notes, [](const Note& note) { return toJson(note); });
    Json out{{"id", value.id}, {"loop_duration", musicalTimeJson(value.loopDuration)},
             {"name", value.name}, {"notes", std::move(notes)}};
    rejectExtensionCollision(value.extensions, "midi_controls");
    if (!value.midiControls.empty()) {
        Json controls = Json::array();
        for (const auto& point : value.midiControls) controls.push_back(toJson(point));
        out["midi_controls"] = std::move(controls); // time order and equal-time vector order are meaningful
    }
    mergeExtensions(out, value.extensions);
    return out;
}
Pattern readPattern(const Json& value, std::string_view path) {
    requireObject(value, path);
    Pattern result;
    result.id = required<Id>(value, "id", path);
    result.name = required<std::string>(value, "name", path);
    result.loopDuration = value.contains("loop_duration") ? readMusicalTime(value.at("loop_duration"), std::string(path) + ".loop_duration") : MusicalTime{};
    if (value.contains("notes")) {
        requireArray(value.at("notes"), std::string(path) + ".notes");
        for (std::size_t i = 0; i < value.at("notes").size(); ++i) result.notes.push_back(readNote(value.at("notes")[i], std::string(path) + ".notes[" + std::to_string(i) + "]"));
    }
    result.midiControls = readMidiControlArray(value, "midi_controls", path);
    result.extensions = readExtensions(value, {"id", "name", "notes", "loop_duration", "midi_controls"}, path);
    return result;
}

Json toJson(const Clip& value) {
    Json out{{"absolute_duration_frames", value.absoluteDurationFrames}, {"absolute_frame_anchor", value.absoluteFrameAnchor},
             {"asset_id", value.assetId}, {"gain", value.gain}, {"id", value.id}, {"length", musicalTimeJson(value.length)},
             {"loop", value.loop}, {"pattern_id", value.patternId}, {"source_end_frame", value.sourceEndFrame},
             {"source_offset", musicalTimeJson(value.sourceOffset)}, {"source_start_frame", value.sourceStartFrame},
             {"start", musicalTimeJson(value.start)}, {"timebase", timebaseName(value.timebase)},
             {"track_id", value.trackId}, {"transpose", value.transpose}};
    rejectExtensionCollision(value.extensions, "playback_mask");
    if (!value.playbackMask.empty()) {
        Json groups = Json::array();
        for (const auto& group : value.playbackMask) groups.push_back(toJson(group));
        out["playback_mask"] = std::move(groups);
    }
    mergeExtensions(out, value.extensions);
    return out;
}
Clip readClip(const Json& value, std::string_view path) {
    requireObject(value, path);
    Clip result;
    result.id = required<Id>(value, "id", path);
    result.trackId = required<Id>(value, "track_id", path);
    result.start = readMusicalTime(required<Json>(value, "start", path), std::string(path) + ".start");
    result.length = readMusicalTime(required<Json>(value, "length", path), std::string(path) + ".length");
    try { result.timebase = readTimebase(required<Json>(value, "timebase", path), std::string(path) + ".timebase"); }
    catch (const std::exception& error) { throw ModelError(error.what()); }
    result.patternId = withDefault<Id>(value, "pattern_id", {}, path);
    result.assetId = withDefault<Id>(value, "asset_id", {}, path);
    result.sourceStartFrame = withDefaultUnsigned(value, "source_start_frame", 0,
        std::numeric_limits<std::uint64_t>::max(), path);
    result.sourceEndFrame = withDefaultUnsigned(value, "source_end_frame", 0,
        std::numeric_limits<std::uint64_t>::max(), path);
    result.loop = withDefault<bool>(value, "loop", false, path);
    result.transpose = withDefault<std::int32_t>(value, "transpose", 0, path);
    result.gain = withDefault<double>(value, "gain", 1.0, path);
    result.sourceOffset = value.contains("source_offset") ? readMusicalTime(value.at("source_offset"), std::string(path) + ".source_offset") : MusicalTime{};
    result.absoluteFrameAnchor = withDefaultUnsigned(value, "absolute_frame_anchor", 0,
        std::numeric_limits<std::uint64_t>::max(), path);
    result.absoluteDurationFrames = withDefaultUnsigned(value, "absolute_duration_frames", 0,
        std::numeric_limits<std::uint64_t>::max(), path);
    if (value.contains("playback_mask")) {
        const auto& groups = value.at("playback_mask");
        requireArray(groups, std::string(path) + ".playback_mask");
        if (groups.empty() || groups.size() > maxPlaybackMaskGroupsPerClip) {
            throw ModelError("invalid project JSON at " + std::string(path) + ".playback_mask: group count exceeds limit or is empty");
        }
        result.playbackMask.reserve(groups.size());
        for (std::size_t i = 0; i < groups.size(); ++i) {
            result.playbackMask.push_back(readClipPlaybackMask(
                groups[i], std::string(path) + ".playback_mask[" + std::to_string(i) + "]"));
        }
    }
    result.extensions = readExtensions(value, {"id", "track_id", "start", "length", "timebase", "pattern_id", "asset_id", "source_start_frame", "source_end_frame", "loop", "transpose", "gain", "source_offset", "absolute_frame_anchor", "absolute_duration_frames", "playback_mask"}, path);
    return result;
}

Json toJson(const ParameterAddress& value) {
    return Json{{"device_id", value.deviceId}, {"key", value.key}};
}
ParameterAddress readAddress(const Json& value, std::string_view path) {
    requireObject(value, path);
    return {required<Id>(value, "device_id", path), required<std::string>(value, "key", path)};
}

Json toJson(const AutomationPoint& value) {
    Json out{{"at", musicalTimeJson(value.at)}, {"value", value.value}};
    mergeExtensions(out, value.extensions);
    return out;
}
AutomationPoint readAutomationPoint(const Json& value, std::string_view path) {
    requireObject(value, path);
    AutomationPoint result;
    result.at = readMusicalTime(required<Json>(value, "at", path), std::string(path) + ".at");
    result.value = required<double>(value, "value", path);
    result.extensions = readExtensions(value, {"at", "value"}, path);
    return result;
}
Json toJson(const Automation& value) {
    Json points = Json::array();
    for (const auto& point : value.points) points.push_back(toJson(point));
    Json out{{"id", value.id}, {"interpolation", value.interpolation}, {"points", std::move(points)}, {"target", toJson(value.target)}};
    mergeExtensions(out, value.extensions);
    return out;
}
Automation readAutomation(const Json& value, std::string_view path) {
    requireObject(value, path);
    Automation result;
    result.id = required<Id>(value, "id", path);
    result.target = readAddress(required<Json>(value, "target", path), std::string(path) + ".target");
    result.interpolation = withDefault<std::string>(value, "interpolation", "linear", path);
    if (value.contains("points")) {
        requireArray(value.at("points"), std::string(path) + ".points");
        for (std::size_t i = 0; i < value.at("points").size(); ++i) result.points.push_back(readAutomationPoint(value.at("points")[i], std::string(path) + ".points[" + std::to_string(i) + "]"));
    }
    result.extensions = readExtensions(value, {"id", "target", "interpolation", "points"}, path);
    return result;
}

Json toJson(const Modulation& value) {
    Json out{{"amount", value.amount}, {"bipolar", value.bipolar}, {"id", value.id}, {"mapping", value.mapping},
             {"source_device_id", value.sourceDeviceId}, {"target", toJson(value.target)}};
    rejectExtensionCollision(value.extensions, "source_port");
    if (value.sourcePort != "out") out["source_port"] = value.sourcePort;
    mergeExtensions(out, value.extensions);
    return out;
}
Modulation readModulation(const Json& value, std::string_view path) {
    requireObject(value, path);
    Modulation result;
    result.id = required<Id>(value, "id", path);
    result.sourceDeviceId = required<Id>(value, "source_device_id", path);
    result.target = readAddress(required<Json>(value, "target", path), std::string(path) + ".target");
    result.amount = required<double>(value, "amount", path);
    result.bipolar = withDefault<bool>(value, "bipolar", true, path);
    result.mapping = withDefault<std::string>(value, "mapping", "linear", path);
    result.sourcePort = withDefault<std::string>(value, "source_port", "out", path);
    result.extensions = readExtensions(value, {"id", "source_device_id", "source_port", "target", "amount", "bipolar", "mapping"}, path);
    return result;
}

Json toJson(const Asset& value) {
    Json out{{"channels", value.channels}, {"content_hash", value.contentHash}, {"frames", value.frames},
             {"id", value.id}, {"media_type", value.mediaType}, {"sample_rate", value.sampleRate}, {"uri", value.uri}};
    mergeExtensions(out, value.extensions);
    return out;
}
Asset readAsset(const Json& value, std::string_view path) {
    requireObject(value, path);
    Asset result;
    result.id = required<Id>(value, "id", path);
    result.contentHash = withDefault<std::string>(value, "content_hash", {}, path);
    result.mediaType = withDefault<std::string>(value, "media_type", {}, path);
    result.uri = withDefault<std::string>(value, "uri", {}, path);
    result.sampleRate = static_cast<std::uint32_t>(withDefaultUnsigned(value, "sample_rate", 0, std::numeric_limits<std::uint32_t>::max(), path));
    result.channels = static_cast<std::uint16_t>(withDefaultUnsigned(value, "channels", 0, 65535, path));
    result.frames = withDefaultUnsigned(value, "frames", 0, std::numeric_limits<std::uint64_t>::max(), path);
    result.extensions = readExtensions(value, {"id", "content_hash", "media_type", "uri", "sample_rate", "channels", "frames"}, path);
    return result;
}

template <typename T, typename Reader>
std::vector<T> readArray(const Json& object, const char* key, std::string_view path, Reader reader) {
    std::vector<T> result;
    if (!object.contains(key)) return result;
    requireArray(object.at(key), std::string(path) + "." + key);
    for (std::size_t i = 0; i < object.at(key).size(); ++i) result.push_back(reader(object.at(key)[i], std::string(path) + "." + key + "[" + std::to_string(i) + "]"));
    return result;
}

void normalizeAbsoluteClipCoordinates(Project& project) {
    const TimelineClock clock(project);
    for (Clip& clip : project.clips) {
        if (clip.timebase != ClipTimebase::absolute) continue;
        if (clip.absoluteDurationFrames == 0) continue; // structural validation reports this
        if (clip.absoluteDurationFrames >
            std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
            throw ModelError("absolute clip frame interval overflows uint64: " + clip.id);
        }
        const auto start = clock.time_at_frame(clip.absoluteFrameAnchor);
        const auto end = clock.time_at_frame(
            clip.absoluteFrameAnchor + clip.absoluteDurationFrames);
        if (!start || !end || !(*start < *end)) {
            throw ModelError("absolute clip frame interval cannot be represented on the project timeline: " +
                             clip.id);
        }
        clip.start = *start;
        clip.length = *end - *start;
    }
}

} // namespace

nlohmann::json toJson(const Project& project) {
    const auto result = validate(project);
    if (!result.ok()) {
        const auto& first = result.issues.front();
        throw ModelError("cannot encode invalid project at " + first.path + " (" + first.code + "): " + first.message);
    }
    Json tempo = Json::array(), meter = Json::array();
    for (const auto& item : project.tempoMap) tempo.push_back(toJson(item));
    for (const auto& item : project.timeSignatureMap) meter.push_back(toJson(item));
    Json outputs = idOrderedArray(project.outputs, [](const NamedOutput& item) { return toJson(item); });
    Json tracks = idOrderedArray(project.tracks, [](const Track& item) { return toJson(item); });
    Json devices = idOrderedArray(project.devices, [](const Device& item) { return toJson(item); });
    Json patterns = idOrderedArray(project.patterns, [](const Pattern& item) { return toJson(item); });
    Json clips = idOrderedArray(project.clips, [](const Clip& item) { return toJson(item); });
    Json automation = idOrderedArray(project.automation, [](const Automation& item) { return toJson(item); });
    Json modulations = idOrderedArray(project.modulations, [](const Modulation& item) { return toJson(item); });
    Json assets = idOrderedArray(project.assets, [](const Asset& item) { return toJson(item); });
    Json out{{"assets", std::move(assets)}, {"automation", std::move(automation)}, {"clips", std::move(clips)},
             {"devices", std::move(devices)}, {"id", project.id}, {"modulations", std::move(modulations)},
             {"name", project.name}, {"outputs", std::move(outputs)}, {"parent_revision_id", project.parentRevisionId},
             {"patterns", std::move(patterns)}, {"revision_id", project.revisionId}, {"sample_rate", project.sampleRate},
             {"schema_version", snapshotSchemaVersion(project)}, {"tempo_map", std::move(tempo)},
             {"time_signature_map", std::move(meter)}, {"tracks", std::move(tracks)}};
    mergeExtensions(out, project.extensions);
    return out;
}

namespace {

Project readProjectJson(const Json& json, bool normalizeAbsoluteCoordinates) {
    try {
        requireObject(json, "$");
        Project result;
        result.id = required<Id>(json, "id", "$");
        result.name = withDefault<std::string>(json, "name", {}, "$");
        const auto onWireSchemaVersion = exactUnsignedInteger(
            required<Json>(json, "schema_version", "$"), 3, "$.schema_version");
        if (onWireSchemaVersion != 1 && onWireSchemaVersion != 2 && onWireSchemaVersion != 3) {
            throw ModelError("unsupported snapshot schema_version");
        }
        result.schemaVersion = currentSchemaVersion;
        result.sampleRate = static_cast<std::uint32_t>(withDefaultUnsigned(
            json, "sample_rate", 48000, std::numeric_limits<std::uint32_t>::max(), "$"));
        result.revisionId = withDefault<std::string>(json, "revision_id", {}, "$");
        result.parentRevisionId = withDefault<std::string>(json, "parent_revision_id", {}, "$");
        result.tempoMap = readArray<TempoPoint>(json, "tempo_map", "$", readTempoPoint);
        result.timeSignatureMap = readArray<TimeSignaturePoint>(json, "time_signature_map", "$", readTimeSignaturePoint);
        result.outputs = readArray<NamedOutput>(json, "outputs", "$", readOutput);
        result.tracks = readArray<Track>(json, "tracks", "$", readTrack);
        result.devices = readArray<Device>(json, "devices", "$",
            [&](const Json& item, std::string_view path) { return readDevice(item, path, static_cast<std::uint32_t>(onWireSchemaVersion)); });
        result.patterns = readArray<Pattern>(json, "patterns", "$", readPattern);
        result.clips = readArray<Clip>(json, "clips", "$", readClip);
        result.automation = readArray<Automation>(json, "automation", "$", readAutomation);
        result.modulations = readArray<Modulation>(json, "modulations", "$", readModulation);
        result.assets = readArray<Asset>(json, "assets", "$", readAsset);
        result.extensions = readExtensions(json, {"id", "name", "schema_version", "sample_rate", "revision_id", "parent_revision_id", "tempo_map", "time_signature_map", "outputs", "tracks", "devices", "patterns", "clips", "automation", "modulations", "assets"}, "$");
        if (onWireSchemaVersion != snapshotSchemaVersion(result)) {
            throw ModelError("snapshot schema_version does not match playback-mask, freeze, or external binding fields");
        }
        const auto validInput = validate(result);
        if (!validInput.ok()) {
            const auto& first = validInput.issues.front();
            throw ModelError("invalid project at " + first.path + " (" + first.code + "): " + first.message);
        }
        const bool hasAbsoluteClips = normalizeAbsoluteCoordinates &&
            std::any_of(result.clips.begin(), result.clips.end(),
                [](const Clip& clip) { return clip.timebase == ClipTimebase::absolute; });
        if (hasAbsoluteClips) {
            try {
                normalizeAbsoluteClipCoordinates(result);
            } catch (const ModelError&) {
                throw;
            } catch (const std::exception& error) {
                throw ModelError("cannot derive absolute clip coordinates: " +
                                 std::string(error.what()));
            }
            const auto normalized = validate(result);
            if (!normalized.ok()) {
                const auto& first = normalized.issues.front();
                throw ModelError("invalid normalized project at " + first.path + " (" +
                                 first.code + "): " + first.message);
            }
        }
        return result;
    } catch (const ModelError&) {
        throw;
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON: " + std::string(error.what()));
    }
}

} // namespace

Project fromJson(const nlohmann::json& json) {
    return readProjectJson(json, true);
}

std::string encodeProject(const Project& project, int indent) {
    return toJson(project).dump(indent, ' ', false, Json::error_handler_t::strict);
}

Project decodeProject(std::string_view jsonText) {
    try {
        return fromJson(Json::parse(jsonText.begin(), jsonText.end()));
    } catch (const ModelError&) {
        throw;
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON: " + std::string(error.what()));
    }
}

Project decodeProjectSnapshot(std::string_view jsonText) {
    try {
        return readProjectJson(Json::parse(jsonText.begin(), jsonText.end()), false);
    } catch (const ModelError&) {
        throw;
    } catch (const std::exception& error) {
        throw ModelError("invalid project JSON: " + std::string(error.what()));
    }
}

} // namespace divisi
