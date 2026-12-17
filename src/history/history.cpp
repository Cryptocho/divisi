#include <divisi/history.hpp>
#include <divisi/timeline_clock.hpp>

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <tuple>

namespace divisi::history {
namespace {

using Json = nlohmann::json;
using ObjectMap = std::map<std::string, Json, std::less<>>;

std::string musicalTimeKey(const Json& value) {
    const auto n = value.at("numerator").get<std::int64_t>();
    const auto d = value.at("denominator").get<std::int64_t>();
    return MusicalTime{n, d}.toString();
}

MusicalTime parseMusicalTimeKey(std::string_view text) {
    const auto slash = text.find('/');
    if (slash == std::string_view::npos) throw std::invalid_argument("invalid rational selector time");
    std::int64_t numerator = 0;
    std::int64_t denominator = 0;
    const char* const begin = text.begin();
    const char* const separator = begin + slash;
    const char* const end = begin + text.size();
    const auto [nEnd, nError] = std::from_chars(begin, separator, numerator);
    const auto [dEnd, dError] = std::from_chars(separator + 1, end, denominator);
    if (nError != std::errc{} || nEnd != separator || dError != std::errc{} || dEnd != end) {
        throw std::invalid_argument("invalid rational selector time");
    }
    return {numerator, denominator};
}

std::optional<MusicalTime> jsonTime(const Json& value) {
    if (value.is_null()) return std::nullopt;
    return MusicalTime{value.at("numerator").get<std::int64_t>(), value.at("denominator").get<std::int64_t>()};
}

Json timeJson(const MusicalTime& time) {
    return Json{{"denominator", time.denominator}, {"numerator", time.numerator}};
}

void refreshAbsoluteClipDisplayFields(Project& project) {
    const bool hasAbsoluteClip = std::any_of(project.clips.begin(), project.clips.end(),
        [](const Clip& clip) { return clip.timebase == ClipTimebase::absolute; });
    if (!hasAbsoluteClip) return;

    const TimelineClock clock(project, 0);
    for (auto& clip : project.clips) {
        if (clip.timebase != ClipTimebase::absolute) continue;
        if (clip.absoluteDurationFrames == 0)
            throw std::invalid_argument("absolute-time clips require a positive frame duration");
        if (clip.absoluteDurationFrames >
            std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor)
            throw std::overflow_error("absolute clip frame interval overflows uint64");
        const auto start = clock.time_at_frame(clip.absoluteFrameAnchor);
        const auto end = clock.time_at_frame(clip.absoluteFrameAnchor + clip.absoluteDurationFrames);
        if (!start || !end || !(*start < *end))
            throw std::invalid_argument("absolute clip frame interval cannot be represented on the merged timeline");
        clip.start = *start;
        clip.length = *end - *start;
    }
}

std::string itemId(const Json& item, std::string_view key = "id") {
    return item.at(std::string(key)).get<std::string>();
}

ObjectMap byId(const Json& array, std::string_view key = "id") {
    ObjectMap result;
    for (const auto& item : array) result.emplace(itemId(item, key), item);
    return result;
}

ObjectMap byTime(const Json& array, std::string_view key) {
    ObjectMap result;
    for (const auto& item : array) result.emplace(musicalTimeKey(item.at(std::string(key))), item);
    return result;
}

std::set<std::string, std::less<>> knownFields(ChangeEntity entity) {
    using Set = std::set<std::string, std::less<>>;
    switch (entity) {
    case ChangeEntity::project:
        return {"id", "name", "schema_version", "sample_rate", "revision_id", "parent_revision_id",
                "tempo_map", "time_signature_map", "outputs", "tracks", "devices", "patterns", "clips",
                "automation", "modulations", "assets"};
    case ChangeEntity::tempoPoint: return {"at", "bpm"};
    case ChangeEntity::timeSignaturePoint: return {"at", "numerator", "denominator"};
    case ChangeEntity::output: return {"id", "name", "channels"};
    case ChangeEntity::track:
        return {"id", "name", "kind", "order", "enabled", "muted", "solo", "output_id", "device_ids",
                "sends", "fader_db", "pan", "color", "pre_fader_freeze"};
    case ChangeEntity::send:
        return {"id", "target_track_id", "gain", "pre_fader", "sidechain"};
    case ChangeEntity::device:
        return {"id", "kind", "algorithm_version", "seed", "parameters", "asset_ids",
                "sidechain_track_id", "sidechain_pre_fader", "pads"};
    case ChangeEntity::pad:
        return {"id", "key", "asset_id", "start_frame", "end_frame", "root_key", "tuning_cents",
                "gain", "loop_start_frame", "loop_end_frame", "loop", "fade_in_frames",
                "fade_out_frames", "attack_ms", "decay_ms", "sustain", "release_ms",
                "pitch_env_semitones", "pitch_env_decay_ms", "choke_group", "output_track_id"};
    case ChangeEntity::pattern: return {"id", "name", "loop_duration", "notes", "midi_controls"};
    case ChangeEntity::note:
        return {"id", "start", "length", "pitch", "channel", "cents", "velocity", "pitch_expression",
                "pressure_expression", "timbre_expression"};
    case ChangeEntity::clip:
        return {"id", "track_id", "start", "length", "timebase", "pattern_id", "asset_id",
                "source_start_frame", "source_end_frame", "loop", "transpose", "gain", "source_offset",
                "absolute_frame_anchor", "absolute_duration_frames", "playback_mask"};
    case ChangeEntity::automation: return {"id", "target", "interpolation", "points"};
    case ChangeEntity::modulation:
        return {"id", "source_device_id", "source_port", "target", "amount", "bipolar", "mapping"};
    case ChangeEntity::asset:
        return {"id", "content_hash", "media_type", "uri", "sample_rate", "channels", "frames"};
    }
    return Set{};
}

ChangeSelector selector(ChangeEntity entity, std::string id, std::string field,
                        std::string key = {}, std::string parent = {}) {
    return {entity, std::move(id), std::move(field), std::move(key), std::move(parent), std::nullopt, std::nullopt};
}

bool sameExactJson(const Json& left, const Json& right) {
    return left.dump(-1, ' ', false, Json::error_handler_t::strict) ==
           right.dump(-1, ' ', false, Json::error_handler_t::strict);
}

void addChange(std::vector<Change>& changes, ChangeSelector address,
               const Json* before, const Json* after, bool exactJson = false) {
    const bool same = before && after
        ? (exactJson ? sameExactJson(*before, *after) : *before == *after)
        : before == after;
    if (same) return;
    Change change;
    change.selector = std::move(address);
    if (before) change.before = *before;
    if (after) change.after = *after;
    changes.push_back(std::move(change));
}

const Json* memberOrNull(const Json& object, std::string_view key) {
    const auto found = object.find(std::string(key));
    return found == object.end() ? nullptr : &*found;
}

void diffMapField(std::vector<Change>& changes, ChangeEntity entity, const std::string& id,
                  const std::string& parent, const std::string& field,
                  const Json& before, const Json& after) {
    ObjectMap lhs;
    ObjectMap rhs;
    if (before.is_object()) for (auto it = before.begin(); it != before.end(); ++it) lhs.emplace(it.key(), it.value());
    if (after.is_object()) for (auto it = after.begin(); it != after.end(); ++it) rhs.emplace(it.key(), it.value());
    std::set<std::string, std::less<>> keys;
    for (const auto& [key, value] : lhs) { (void)value; keys.insert(key); }
    for (const auto& [key, value] : rhs) { (void)value; keys.insert(key); }
    for (const auto& key : keys) {
        const auto left = lhs.find(key);
        const auto right = rhs.find(key);
        addChange(changes, selector(entity, id, field, key, parent),
                  left == lhs.end() ? nullptr : &left->second,
                  right == rhs.end() ? nullptr : &right->second);
    }
}
void diffStableIds(std::vector<Change>& changes, ChangeEntity entity, const std::string& id,
                   const std::string& parent, const std::string& field,
                   const Json& before, const Json& after) {
    std::set<std::string, std::less<>> lhs;
    std::set<std::string, std::less<>> rhs;
    if (before.is_array()) for (const auto& value : before) lhs.insert(value.get<std::string>());
    if (after.is_array()) for (const auto& value : after) rhs.insert(value.get<std::string>());
    std::set<std::string, std::less<>> keys = lhs;
    keys.insert(rhs.begin(), rhs.end());
    const Json present = true;
    for (const auto& key : keys) {
        addChange(changes, selector(entity, id, field, key, parent),
                  lhs.contains(key) ? &present : nullptr,
                  rhs.contains(key) ? &present : nullptr);
    }
}
Json padOrder(const Json& pads) {
    Json order = Json::array();
    if (pads.is_array()) for (const auto& pad : pads) order.push_back(pad.at("id"));
    return order;
}
Json stableIdOrder(const Json& ids) {
    return ids.is_array() ? ids : Json::array();
}



std::vector<MusicalTime> automationSupport(const Json& beforePoints, const Json& afterPoints,
                                           const std::string& pointKey) {
    std::set<MusicalTime> times;
    for (const auto* points : {&beforePoints, &afterPoints}) {
        if (!points->is_array()) continue;
        for (const auto& point : *points) times.insert(jsonTime(point.at("at")).value());
    }
    const MusicalTime at = parseMusicalTimeKey(pointKey);
    std::optional<MusicalTime> previous;
    std::optional<MusicalTime> next;
    bool found = false;
    for (const auto& time : times) {
        if (time == at) {
            found = true;
            continue;
        }
        if (time < at) previous = time;
        else if (!next) next = time;
    }
    if (!found) return {at, at};
    return {previous.value_or(at), next.value_or(at)};
}

void diffTimedPoints(std::vector<Change>& changes, ChangeEntity entity, const std::string& id,
                     const std::string& parent, const std::string& field,
                     const Json& before, const Json& after, std::string_view timeField,
                     bool automationIntervals) {
    const Json empty = Json::array();
    const Json& lhsArray = before.is_array() ? before : empty;
    const Json& rhsArray = after.is_array() ? after : empty;
    const ObjectMap lhs = byTime(lhsArray, timeField);
    const ObjectMap rhs = byTime(rhsArray, timeField);
    std::set<std::string, std::less<>> keys;
    for (const auto& [key, value] : lhs) { (void)value; keys.insert(key); }
    for (const auto& [key, value] : rhs) { (void)value; keys.insert(key); }
    for (const auto& key : keys) {
        const auto left = lhs.find(key);
        const auto right = rhs.find(key);
        ChangeSelector address = selector(entity, id, field, key, parent);
        if (automationIntervals) {
            const auto support = automationSupport(lhsArray, rhsArray, key);
            address.intervalStart = support[0];
            address.intervalEnd = support[1];
        }
        addChange(changes, std::move(address),
                  left == lhs.end() ? nullptr : &left->second,
                  right == rhs.end() ? nullptr : &right->second);
    }
}

void diffCollection(std::vector<Change>& changes, ChangeEntity entity, const std::string& parent,
                   const Json& before, const Json& after);

void diffObject(std::vector<Change>& changes, ChangeEntity entity, const std::string& id,
                const std::string& parent, const Json& before, const Json& after) {
    const auto known = knownFields(entity);
    const bool absoluteClipDisplay = entity == ChangeEntity::clip &&
        before.value("timebase", std::string{}) == "absolute" &&
        after.value("timebase", std::string{}) == "absolute";
    for (const auto& field : known) {
        if (field == "id" || field == "at" || field == "schema_version" ||
            field == "revision_id" || field == "parent_revision_id") continue;
        // Frame anchor/duration are authoritative for absolute clips.
        if (absoluteClipDisplay && (field == "start" || field == "length")) continue;
        if (entity == ChangeEntity::project &&
            (field == "tempo_map" || field == "time_signature_map" || field == "outputs" ||
             field == "tracks" || field == "devices" || field == "patterns" || field == "clips" ||
             field == "automation" || field == "modulations" || field == "assets")) continue;

        if ((entity == ChangeEntity::track && field == "sends") ||
            (entity == ChangeEntity::device && field == "pads") ||
            (entity == ChangeEntity::pattern && field == "notes") ||
            (entity == ChangeEntity::automation && field == "points") ||
            ((entity == ChangeEntity::note) && (field == "pitch_expression" || field == "pressure_expression" || field == "timbre_expression"))) continue;
        const Json* left = memberOrNull(before, field);
        const Json* right = memberOrNull(after, field);
        if (!left && !right) continue;
        if (entity == ChangeEntity::device && field == "parameters") {
            diffMapField(changes, entity, id, parent, field, left ? *left : Json::object(), right ? *right : Json::object());
        } else if (entity == ChangeEntity::device && field == "asset_ids") {
            diffStableIds(changes, entity, id, parent, field,
                          left ? *left : Json::array(), right ? *right : Json::array());
        } else if ((entity == ChangeEntity::automation || entity == ChangeEntity::modulation) && field == "target") {
            const Json empty = Json::object();
            const Json& l = left ? *left : empty;
            const Json& r = right ? *right : empty;
            for (const auto& targetField : {"device_id", "key"}) {
                const Json* targetLeft = memberOrNull(l, targetField);
                const Json* targetRight = memberOrNull(r, targetField);
                addChange(changes, selector(entity, id, std::string("target.") + targetField, {}, parent), targetLeft, targetRight);
            }
        } else {
            addChange(changes, selector(entity, id, field, {}, parent), left, right,
                      entity == ChangeEntity::pattern && field == "midi_controls");
        }
    }

    std::set<std::string, std::less<>> extensionKeys;
    for (auto it = before.begin(); it != before.end(); ++it) if (!known.contains(it.key())) extensionKeys.insert(it.key());
    for (auto it = after.begin(); it != after.end(); ++it) if (!known.contains(it.key())) extensionKeys.insert(it.key());
    for (const auto& key : extensionKeys) {
        const Json* left = memberOrNull(before, key);
        const Json* right = memberOrNull(after, key);
        addChange(changes, selector(entity, id, "$extensions", key, parent), left, right);
    }

    if (entity == ChangeEntity::track) {
        const Json empty = Json::array();
        diffCollection(changes, ChangeEntity::send, id,
                       memberOrNull(before, "sends") ? before.at("sends") : empty,
                       memberOrNull(after, "sends") ? after.at("sends") : empty);
    } else if (entity == ChangeEntity::device) {
        const Json empty = Json::array();
        const Json& beforePads = memberOrNull(before, "pads") ? before.at("pads") : empty;
        const Json& afterPads = memberOrNull(after, "pads") ? after.at("pads") : empty;
        diffCollection(changes, ChangeEntity::pad, id, beforePads, afterPads);
        const Json beforeOrder = padOrder(beforePads);
        const Json afterOrder = padOrder(afterPads);
        addChange(changes, selector(ChangeEntity::device, id, "pads/order"), &beforeOrder, &afterOrder);
        const Json beforeAssets = memberOrNull(before, "asset_ids") ? before.at("asset_ids") : empty;
        const Json afterAssets = memberOrNull(after, "asset_ids") ? after.at("asset_ids") : empty;
        const Json beforeAssetOrder = stableIdOrder(beforeAssets);
        const Json afterAssetOrder = stableIdOrder(afterAssets);
        addChange(changes, selector(ChangeEntity::device, id, "asset_ids/order"),
                  &beforeAssetOrder, &afterAssetOrder);
    } else if (entity == ChangeEntity::pattern) {
        const Json empty = Json::array();
        diffCollection(changes, ChangeEntity::note, id,
                       memberOrNull(before, "notes") ? before.at("notes") : empty,
                       memberOrNull(after, "notes") ? after.at("notes") : empty);
    } else if (entity == ChangeEntity::automation) {
        const Json empty = Json::array();
        diffTimedPoints(changes, entity, id, parent, "points",
                        memberOrNull(before, "points") ? before.at("points") : empty,
                        memberOrNull(after, "points") ? after.at("points") : empty, "at", true);
    } else if (entity == ChangeEntity::note) {
        const Json empty = Json::array();
        for (const auto& field : {"pitch_expression", "pressure_expression", "timbre_expression"}) {
            diffTimedPoints(changes, entity, id, parent, field,
                            memberOrNull(before, field) ? before.at(field) : empty,
                            memberOrNull(after, field) ? after.at(field) : empty, "offset", false);
        }
    }
}

void diffCollection(std::vector<Change>& changes, ChangeEntity entity, const std::string& parent,
                   const Json& before, const Json& after) {
    const ObjectMap lhs = byId(before);
    const ObjectMap rhs = byId(after);
    std::set<std::string, std::less<>> ids;
    for (const auto& [id, value] : lhs) { (void)value; ids.insert(id); }
    for (const auto& [id, value] : rhs) { (void)value; ids.insert(id); }
    for (const auto& id : ids) {
        const auto left = lhs.find(id);
        const auto right = rhs.find(id);
        if (left == lhs.end() || right == rhs.end()) {
            addChange(changes, selector(entity, id, "$entity", {}, parent),
                      left == lhs.end() ? nullptr : &left->second,
                      right == rhs.end() ? nullptr : &right->second);
        } else {
            diffObject(changes, entity, id, parent, left->second, right->second);
        }
    }
}

void diffTimeCollection(std::vector<Change>& changes, ChangeEntity entity,
                        const Json& before, const Json& after, std::string_view atField) {
    const ObjectMap lhs = byTime(before, atField);
    const ObjectMap rhs = byTime(after, atField);
    std::set<std::string, std::less<>> ids;
    for (const auto& [id, value] : lhs) { (void)value; ids.insert(id); }
    for (const auto& [id, value] : rhs) { (void)value; ids.insert(id); }
    for (const auto& id : ids) {
        const auto left = lhs.find(id);
        const auto right = rhs.find(id);
        if (left == lhs.end() || right == rhs.end()) {
            addChange(changes, selector(entity, id, "$entity"),
                      left == lhs.end() ? nullptr : &left->second,
                      right == rhs.end() ? nullptr : &right->second);
        } else {
            diffObject(changes, entity, id, {}, left->second, right->second);
        }
    }
}

std::string collectionName(ChangeEntity entity) {
    switch (entity) {
    case ChangeEntity::output: return "outputs";
    case ChangeEntity::track: return "tracks";
    case ChangeEntity::device: return "devices";
    case ChangeEntity::pattern: return "patterns";
    case ChangeEntity::clip: return "clips";
    case ChangeEntity::automation: return "automation";
    case ChangeEntity::modulation: return "modulations";
    case ChangeEntity::asset: return "assets";
    default: return {};
    }
}


bool intervalOverlap(const ChangeSelector& a, const ChangeSelector& b) {
    const bool aPoint = a.intervalStart && a.intervalEnd && *a.intervalStart == *a.intervalEnd;
    const bool bPoint = b.intervalStart && b.intervalEnd && *b.intervalStart == *b.intervalEnd;
    if (aPoint || bPoint) {
        if (aPoint && bPoint) return *a.intervalStart == *b.intervalStart;
        const auto contains = [](const ChangeSelector& range, const MusicalTime& time) {
            return (!range.intervalStart || !(time < *range.intervalStart)) &&
                   (!range.intervalEnd || time < *range.intervalEnd);
        };
        return aPoint ? contains(b, *a.intervalStart) : contains(a, *b.intervalStart);
    }
    if (a.intervalStart && b.intervalEnd && !(*a.intervalStart < *b.intervalEnd)) return false;
    if (b.intervalStart && a.intervalEnd && !(*b.intervalStart < *a.intervalEnd)) return false;
    return true;
}

std::optional<MusicalTime> automationSupportEndpointTouch(
    const ChangeSelector& a, const ChangeSelector& b) {
    const bool aPoint = a.intervalStart && a.intervalEnd && *a.intervalStart == *a.intervalEnd;
    const bool bPoint = b.intervalStart && b.intervalEnd && *b.intervalStart == *b.intervalEnd;
    if (aPoint && bPoint) return std::nullopt;
    if (aPoint) {
        const MusicalTime& point = *a.intervalStart;
        if ((b.intervalStart && point == *b.intervalStart) ||
            (b.intervalEnd && point == *b.intervalEnd)) return point;
        return std::nullopt;
    }
    if (bPoint) {
        const MusicalTime& point = *b.intervalStart;
        if ((a.intervalStart && point == *a.intervalStart) ||
            (a.intervalEnd && point == *a.intervalEnd)) return point;
        return std::nullopt;
    }
    if (intervalOverlap(a, b)) return std::nullopt;
    if (a.intervalEnd && b.intervalStart && *a.intervalEnd == *b.intervalStart)
        return a.intervalEnd;
    if (b.intervalEnd && a.intervalStart && *b.intervalEnd == *a.intervalStart)
        return b.intervalEnd;
    return std::nullopt;
}

bool automationSupportOverlap(const ChangeSelector& a, const ChangeSelector& b) {
    const bool aPoint = a.intervalStart && a.intervalEnd && *a.intervalStart == *a.intervalEnd;
    const bool bPoint = b.intervalStart && b.intervalEnd && *b.intervalStart == *b.intervalEnd;
    if (!aPoint && !bPoint) {
        if (intervalOverlap(a, b)) return true;
        const auto sharedEndpoint = automationSupportEndpointTouch(a, b);
        return sharedEndpoint &&
               (a.key == sharedEndpoint->toString() || b.key == sharedEndpoint->toString());
    }
    if (aPoint && bPoint) return *a.intervalStart == *b.intervalStart;
    const auto containsCurveEndpoint = [](const ChangeSelector& range, const MusicalTime& time) {
        return (!range.intervalStart || !(time < *range.intervalStart)) &&
               (!range.intervalEnd || !(*range.intervalEnd < time));
    };
    return aPoint ? containsCurveEndpoint(b, *a.intervalStart)
                  : containsCurveEndpoint(a, *b.intervalStart);
}

bool automationOverlapCoveredByExactKeyConflict(
    const Change& left, const Change& right,
    const std::vector<Change>& leftBranch, const std::vector<Change>& rightBranch) {
    // If both branches changed the shared key, report its exact-key conflict
    // without also blocking an adjacent insertion needed for partial merge.
    const ChangeSelector& a = left.selector;
    const ChangeSelector& b = right.selector;
    if (a.entity != ChangeEntity::automation || b.entity != ChangeEntity::automation ||
        a.field != "points" || b.field != "points" || a.id != b.id ||
        a.parentId != b.parentId || a.key.empty() || b.key.empty() || a.key == b.key) {
        return false;
    }
    const auto boundary = automationSupportEndpointTouch(a, b);
    if (!boundary) return false;
    const std::string boundaryKey = boundary->toString();
    const auto branchChangesKey = [&](const std::vector<Change>& changes) {
        return std::any_of(changes.begin(), changes.end(), [&](const Change& change) {
            const ChangeSelector& selector = change.selector;
            return selector.entity == ChangeEntity::automation && selector.field == "points" &&
                   selector.id == a.id && selector.parentId == a.parentId &&
                   selector.key == boundaryKey;
        });
    };
    return (a.key == boundaryKey && branchChangesKey(rightBranch)) ||
           (b.key == boundaryKey && branchChangesKey(leftBranch));
}

std::optional<ChangeEntity> nestedParentEntity(ChangeEntity entity) {
    switch (entity) {
    case ChangeEntity::note: return ChangeEntity::pattern;
    case ChangeEntity::send: return ChangeEntity::track;
    case ChangeEntity::pad: return ChangeEntity::device;
    default: return std::nullopt;
    }
}

bool selectorOverlap(const ChangeSelector& a, const ChangeSelector& b) {
    if (a.entity != b.entity) {
        // Replacing/removing a container invalidates field changes to its
        // stable-ID children. A subsequent model validation catches external
        // references (clips, routes, automation targets) across collections.
        const auto aParent = nestedParentEntity(b.entity);
        if (aParent && a.entity == *aParent && a.field == "$entity" &&
            b.parentId == a.id) return true;
        const auto bParent = nestedParentEntity(a.entity);
        if (bParent && b.entity == *bParent && b.field == "$entity" &&
            a.parentId == b.id) return true;
        return false;
    }
    if (a.id != b.id || a.parentId != b.parentId) return false;
    if (a.field == "$entity" || b.field == "$entity") return true;
    if (a.entity == ChangeEntity::automation &&
        ((a.field == "points" && (b.field == "interpolation" || b.field == "target.device_id" || b.field == "target.key")) ||
         (b.field == "points" && (a.field == "interpolation" || a.field == "target.device_id" || a.field == "target.key")))) {
        return true;
    }
    if (a.field == "*" || b.field == "*") return true;
    if (a.entity == ChangeEntity::automation && a.field == "points" && b.field == "points") {
        // The keyed point is the same logical edit even if its support differs
        // between branches. Touching curve supports conflict only when their
        // shared boundary is an edited key; range selections stay half-open.
        if (!a.key.empty() && a.key == b.key) return true;
        return automationSupportOverlap(a, b);
    }
    if (a.field != b.field) return false;
    return a.key.empty() || b.key.empty() || a.key == "*" || b.key == "*" || a.key == b.key;
}

bool selectionMatches(const ChangeSelector& selection, const ChangeSelector& candidate) {
    if (selection.id != "*" && selection.id != candidate.id) return false;
    if (selection.parentId != candidate.parentId && !selection.parentId.empty()) return false;
    if (selection.entity != candidate.entity && selection.id != "*") return false;
    if (selection.field.empty() || selection.field == "*" || selection.field == "$entity") return true;
    if (selection.field != candidate.field) {
        if (!(selection.entity == ChangeEntity::automation && selection.field == "points" && candidate.field == "points")) return false;
    }
    if (selection.entity == ChangeEntity::automation && selection.field == "points") {
        // Point selectors always carry both an exact beat key and the affected
        // interval. A keyed selector is exact; only an unkeyed selector is a
        // range selection.
        if (!selection.key.empty() && selection.key != "*") return selection.key == candidate.key;
        if (selection.intervalStart || selection.intervalEnd) return intervalOverlap(selection, candidate);
    }
    return selection.key.empty() || selection.key == "*" || selection.key == candidate.key;
}


Json* findArray(Json& root, const ChangeSelector& address) {
    if (address.entity == ChangeEntity::tempoPoint) return &root["tempo_map"];
    if (address.entity == ChangeEntity::timeSignaturePoint) return &root["time_signature_map"];
    const auto name = collectionName(address.entity);
    if (!name.empty()) return &root[name];
    if (address.entity == ChangeEntity::send || address.entity == ChangeEntity::note ||
        address.entity == ChangeEntity::pad) {
        const char* parentsName = address.entity == ChangeEntity::send ? "tracks" :
                                  address.entity == ChangeEntity::note ? "patterns" : "devices";
        const char* childrenName = address.entity == ChangeEntity::send ? "sends" :
                                   address.entity == ChangeEntity::note ? "notes" : "pads";
        auto& parents = root[parentsName];
        auto parent = std::find_if(parents.begin(), parents.end(), [&](const Json& item) {
            return item.value("id", std::string{}) == address.parentId;
        });
        if (parent == parents.end()) throw std::runtime_error("missing parent object " + address.parentId);
        if (!parent->contains(childrenName)) (*parent)[childrenName] = Json::array();
        return &(*parent)[childrenName];
    }
    throw std::runtime_error("selector does not address a collection");
}

std::string collectionIdentity(const Json& item, const ChangeSelector& address) {
    if (address.entity == ChangeEntity::tempoPoint || address.entity == ChangeEntity::timeSignaturePoint) {
        return musicalTimeKey(item.at("at"));
    }
    return item.at("id").get<std::string>();
}

void sortCollection(Json& array, ChangeEntity entity) {
    if (!array.is_array()) return;
    if (entity == ChangeEntity::pad) return; // Device pad order is explicit and ID-addressed.
    if (entity == ChangeEntity::tempoPoint || entity == ChangeEntity::timeSignaturePoint) {
        std::sort(array.begin(), array.end(), [](const Json& a, const Json& b) {
            return jsonTime(a.at("at")).value() < jsonTime(b.at("at")).value();
        });
    } else {
        std::sort(array.begin(), array.end(), [](const Json& a, const Json& b) {
            return a.value("id", std::string{}) < b.value("id", std::string{});
        });
    }
}

Json* mutableObjectForSelector(Json& root, const ChangeSelector& address) {
    if (address.entity == ChangeEntity::project) return &root;
    if (address.entity == ChangeEntity::tempoPoint || address.entity == ChangeEntity::timeSignaturePoint) {
        auto& array = *findArray(root, address);
        auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
            return collectionIdentity(item, address) == address.id;
        });
        return found == array.end() ? nullptr : &*found;
    }
    auto& array = *findArray(root, address);
    auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
        return collectionIdentity(item, address) == address.id;
    });
    return found == array.end() ? nullptr : &*found;
}

void patchCollectionEntity(Json& root, const Change& change) {
    auto& array = *findArray(root, change.selector);
    auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
        return collectionIdentity(item, change.selector) == change.selector.id;
    });
    if (!change.after) {
        if (found != array.end()) array.erase(found);
    } else if (found == array.end()) {
        array.push_back(*change.after);
    } else {
        *found = *change.after;
    }
    sortCollection(array, change.selector.entity);
}

void setNested(Json& object, std::string_view path, const std::optional<Json>& value) {
    const auto dot = path.find('.');
    if (dot == std::string_view::npos) {
        if (value) object[std::string(path)] = *value;
        else object.erase(std::string(path));
        return;
    }
    const auto head = std::string(path.substr(0, dot));
    const auto tail = path.substr(dot + 1);
    if (!object.contains(head) || !object.at(head).is_object()) object[head] = Json::object();
    setNested(object[head], tail, value);
}

void patchTimedPoint(Json& root, const Change& change) {
    const bool expression = change.selector.entity == ChangeEntity::note;
    Json* object = mutableObjectForSelector(root, change.selector);
    if (!object) throw std::runtime_error("missing object selected by " + selectorKey(change.selector));
    const std::string field = expression ? change.selector.field : "points";
    if (!object->contains(field) || !object->at(field).is_array()) (*object)[field] = Json::array();
    auto& array = (*object)[field];
    const char* timeField = expression ? "offset" : "at";
    auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
        return musicalTimeKey(item.at(timeField)) == change.selector.key;
    });
    if (!change.after) {
        if (found != array.end()) array.erase(found);
    } else if (found == array.end()) {
        array.push_back(*change.after);
    } else {
        *found = *change.after;
    }
    std::sort(array.begin(), array.end(), [timeField](const Json& a, const Json& b) {
        return jsonTime(a.at(timeField)).value() < jsonTime(b.at(timeField)).value();
    });
}

void applyChange(Json& root, const Change& change) {
    const auto& address = change.selector;
    if (address.field == "$entity") {
        patchCollectionEntity(root, change);
        return;
    }
    if (address.field == "points" || address.field == "pitch_expression" ||
        address.field == "pressure_expression" || address.field == "timbre_expression") {
        patchTimedPoint(root, change);
        return;
    }
    Json* object = mutableObjectForSelector(root, address);
    if (!object) throw std::runtime_error("missing object selected by " + selectorKey(address));
    if (address.field == "$extensions") {
        if (change.after) (*object)[address.key] = *change.after;
        else object->erase(address.key);
        return;
    }
    if (address.field == "asset_ids") {
        Json& bindings = (*object)["asset_ids"];
        if (!bindings.is_array()) bindings = Json::array();
        std::vector<std::string> ids;
        for (const auto& value : bindings) {
            const std::string id = value.get<std::string>();
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
        }
        const auto found = std::find(ids.begin(), ids.end(), address.key);
        if (change.after && change.after->get<bool>()) {
            if (found == ids.end()) ids.push_back(address.key);
        } else if (found != ids.end()) {
            ids.erase(found);
        }
        bindings = Json::array();
        for (const auto& id : ids) bindings.push_back(id);
        return;
    }
    if (address.entity == ChangeEntity::device &&
        (address.field == "pads/order" || address.field == "asset_ids/order")) {
        if (!change.after || !change.after->is_array()) throw std::runtime_error("stable-ID order selector requires an ID array");
        const char* field = address.field == "pads/order" ? "pads" : "asset_ids";
        if (!object->contains(field) || !object->at(field).is_array()) (*object)[field] = Json::array();
        Json& items = (*object)[field];
        ObjectMap byStableId;
        if (address.field == "pads/order") byStableId = byId(items);
        else for (const auto& item : items) byStableId.emplace(item.get<std::string>(), item);
        std::set<std::string, std::less<>> orderedIds;
        Json ordered = Json::array();
        for (const auto& value : *change.after) {
            const std::string id = value.get<std::string>();
            if (!orderedIds.insert(id).second) throw std::runtime_error("stable-ID order contains a duplicate ID: " + id);
            const auto found = byStableId.find(id);
            if (found == byStableId.end()) throw std::runtime_error("stable-ID order depends on missing ID: " + id);
            ordered.push_back(found->second);
        }
        for (const auto& item : items) {
            const std::string id = address.field == "pads/order" ? itemId(item) : item.get<std::string>();
            if (orderedIds.insert(id).second) ordered.push_back(item);
        }
        *object->find(field) = std::move(ordered);
        return;
    }
    if (address.field == "parameters") {
        if (!object->contains("parameters") || !object->at("parameters").is_object()) (*object)["parameters"] = Json::object();
        if (change.after) (*object)["parameters"][address.key] = *change.after;
        else (*object)["parameters"].erase(address.key);
        return;
    }
    setNested(*object, address.field, change.after);
}

void insertStableIdInOrder(Json& targetIds, const std::vector<std::string>& referenceIds,
                           const std::string& id) {
    if (!targetIds.is_array() ||
        std::find(targetIds.begin(), targetIds.end(), id) != targetIds.end()) return;
    const auto position = std::find(referenceIds.begin(), referenceIds.end(), id);
    auto insertion = targetIds.end();
    auto previous = position;
    while (previous != referenceIds.begin()) {
        --previous;
        const auto found = std::find(targetIds.begin(), targetIds.end(), *previous);
        if (found != targetIds.end()) {
            insertion = found + 1;
            break;
        }
    }
    if (insertion == targetIds.end()) {
        for (auto next = position; next != referenceIds.end(); ++next) {
            const auto found = std::find(targetIds.begin(), targetIds.end(), *next);
            if (found != targetIds.end()) {
                insertion = found;
                break;
            }
        }
    }
    targetIds.insert(insertion, id);
}

bool restoreDeviceForSelectedPad(Json& merged, const Change& deletion,
                                 const ChangeSelector& address) {
    if (address.entity != ChangeEntity::pad) return false;
    auto& devices = merged["devices"];
    const auto present = std::find_if(devices.begin(), devices.end(), [&](const Json& item) {
        return item.value("id", std::string{}) == address.parentId;
    });
    if (present != devices.end()) return true;
    if (!deletion.before || !deletion.before->is_object() ||
        deletion.before->value("id", std::string{}) != address.parentId) return false;
    devices.push_back(*deletion.before);
    sortCollection(devices, ChangeEntity::device);
    return true;
}

bool sameOutcome(const Change& a, const Change& b) {
    if (a.selector.entity != b.selector.entity || a.selector.id != b.selector.id ||
        a.selector.parentId != b.selector.parentId || a.selector.field != b.selector.field ||
        a.selector.key != b.selector.key || a.after.has_value() != b.after.has_value()) return false;
    if (!a.after) return true;
    const bool exactControls = a.selector.entity == ChangeEntity::pattern &&
                               a.selector.field == "midi_controls";
    return exactControls ? sameExactJson(*a.after, *b.after) : *a.after == *b.after;
}

bool isDeletion(const Change& change) {
    return change.selector.field == "$entity" && !change.after;
}

bool patternExists(const Project& project, const std::string& id) {
    return std::any_of(project.patterns.begin(), project.patterns.end(), [&](const Pattern& pattern) { return pattern.id == id; });
}
bool patternContentEqual(const Project& left, const Project& right, const std::string& id) {
    const auto leftPatterns = byId(divisi::toJson(left).at("patterns"));
    const auto rightPatterns = byId(divisi::toJson(right).at("patterns"));
    const auto leftPattern = leftPatterns.find(id);
    const auto rightPattern = rightPatterns.find(id);
    if (leftPattern == leftPatterns.end() || rightPattern == rightPatterns.end()) return false;
    const Json* leftControls = memberOrNull(leftPattern->second, "midi_controls");
    const Json* rightControls = memberOrNull(rightPattern->second, "midi_controls");
    if ((leftControls == nullptr) != (rightControls == nullptr)) return false;
    if (leftControls && !sameExactJson(*leftControls, *rightControls)) return false;
    Json leftWithoutControls = leftPattern->second;
    Json rightWithoutControls = rightPattern->second;
    leftWithoutControls.erase("midi_controls");
    rightWithoutControls.erase("midi_controls");
    return leftWithoutControls == rightWithoutControls;
}
const Asset* findAssetById(const Project& project, const std::string& id) {
    const auto found = std::find_if(project.assets.begin(), project.assets.end(),
                                    [&](const Asset& asset) { return asset.id == id; });
    return found == project.assets.end() ? nullptr : &*found;
}

bool sameAssetObject(const Asset& left, const Asset& right) {
    return left.id == right.id && left.contentHash == right.contentHash &&
           left.mediaType == right.mediaType && left.uri == right.uri &&
           left.sampleRate == right.sampleRate && left.channels == right.channels &&
           left.frames == right.frames && left.extensions.rawValues == right.extensions.rawValues;
}

bool sameResolvedAsset(const Asset& left, const Asset& right) {
    if (left.contentHash != right.contentHash) return false;
    if (!left.contentHash.empty()) return true;
    return left.uri == right.uri && left.mediaType == right.mediaType &&
           left.sampleRate == right.sampleRate && left.channels == right.channels &&
           left.frames == right.frames;
}

bool deviceHasAsset(const Project& project, const std::string& deviceId,
                    const std::string& assetId) {
    const Device* device = findDevice(project, deviceId);
    return device && std::find(device->assetIds.begin(), device->assetIds.end(), assetId) != device->assetIds.end();
}



int selectorSpecificity(const ChangeSelector& selection) {
    int score = selection.id == "*" ? 0 : 100;
    if (!selection.field.empty() && selection.field != "*" && selection.field != "$entity") score += 20;
    if (!selection.key.empty() && selection.key != "*") score += 50;
    else if (selection.intervalStart || selection.intervalEnd) score += 30;
    return score;
}

bool selectionDecision(const MergeOptions& options, const ChangeSelector& address,
                       SelectionDecision& decision, bool& explicitChoice) {
    int bestSpecificity = -1;
    bool matched = false;
    explicitChoice = false;
    for (const auto& item : options.selections) {
        if (!selectionMatches(item.selector, address)) continue;
        const int specificity = selectorSpecificity(item.selector);
        if (!matched || specificity > bestSpecificity) {
            matched = true;
            bestSpecificity = specificity;
            decision = item.decision;
        } else if (specificity == bestSpecificity &&
                   item.decision == SelectionDecision::keepCurrent) {
            // Contradictory choices at the same specificity must fail closed.
            decision = SelectionDecision::keepCurrent;
        }
    }
    explicitChoice = matched;
    if (matched) return decision == SelectionDecision::takeCandidate;
    return options.selectAll;
}

std::string clipTakeId(const Json& clip) {
    const auto provenance = clip.find("audio_take_provenance");
    if (provenance == clip.end()) return {};
    Json decoded;
    const Json* value = &*provenance;
    if (value->is_string()) {
        try {
            decoded = Json::parse(value->get<std::string>());
            value = &decoded;
        } catch (const std::exception&) {
            return {};
        }
    }
    if (!value->is_object() || !value->contains("take_id") ||
        !value->at("take_id").is_string()) return {};
    return value->at("take_id").get<std::string>();
}

std::set<std::string, std::less<>> maskTakeIds(const std::optional<Json>& value) {
    std::set<std::string, std::less<>> result;
    if (!value || !value->is_array()) return result;
    for (const auto& group : *value) {
        if (!group.is_object() || !group.contains("take_id") ||
            !group.at("take_id").is_string()) continue;
        const auto id = group.at("take_id").get<std::string>();
        if (!id.empty()) result.insert(id);
    }
    return result;
}

void collectClipAsset(const Json& clip, std::set<std::string, std::less<>>& ids) {
    if (!clip.is_object() || !clip.contains("asset_id") || !clip.at("asset_id").is_string()) return;
    const auto id = clip.at("asset_id").get<std::string>();
    if (!id.empty()) ids.insert(id);
}

std::string freezeAssetId(const Json& track) {
    if (!track.is_object() || !track.contains("pre_fader_freeze") ||
        !track.at("pre_fader_freeze").is_object()) return {};
    const Json& freeze = track.at("pre_fader_freeze");
    return freeze.value("asset_id", std::string{});
}

void addAtomicConflict(MergeResult& result, const Change& change, std::string reason) {
    const auto existing = std::find_if(result.conflicts.begin(), result.conflicts.end(),
        [&](const MergeConflict& conflict) {
            return conflict.selector == change.selector && conflict.reason == reason;
        });
    if (existing == result.conflicts.end()) {
        result.conflicts.push_back({change.selector, change.before, std::nullopt, change.after,
                                    std::move(reason)});
    }
}

void requireAtomicSelection(const std::set<std::size_t>& members,
                            const std::vector<Change>& changes,
                            const MergeOptions& options,
                            std::vector<bool>& forcedDependency,
                            MergeResult& result, const std::string& reason) {
    bool selectedAny = false;
    bool explicitlyKept = false;
    for (const auto index : members) {
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, changes[index].selector,
                                                decision, explicitChoice);
        selectedAny = selectedAny || selected;
        explicitlyKept = explicitlyKept ||
            (explicitChoice && decision == SelectionDecision::keepCurrent);
    }
    if (!selectedAny) return;
    if (explicitlyKept) {
        for (const auto index : members) addAtomicConflict(result, changes[index], reason);
        return;
    }
    for (const auto index : members) forcedDependency[index] = true;
}

void collectTakeGroups(const std::vector<Change>& changes,
                       std::map<std::string, std::set<std::size_t>, std::less<>>& groups,
                       std::map<std::string, std::set<std::string, std::less<>>, std::less<>>& assets) {
    for (std::size_t i = 0; i < changes.size(); ++i) {
        const Change& change = changes[i];
        if (change.selector.entity == ChangeEntity::clip &&
            change.selector.field == "playback_mask") {
            for (const auto& id : maskTakeIds(change.before)) groups[id].insert(i);
            for (const auto& id : maskTakeIds(change.after)) groups[id].insert(i);
        } else if (change.selector.entity == ChangeEntity::clip &&
                   change.selector.field == "$entity") {
            for (const auto* clip : {change.before ? &*change.before : nullptr,
                                     change.after ? &*change.after : nullptr}) {
                if (!clip || !clip->is_object()) continue;
                const std::string id = clipTakeId(*clip);
                if (id.empty()) continue;
                groups[id].insert(i);
                collectClipAsset(*clip, assets[id]);
            }
        }
    }
    for (const auto& [takeId, ids] : assets) {
        const auto group = groups.find(takeId);
        if (group == groups.end()) continue;
        for (std::size_t i = 0; i < changes.size(); ++i) {
            if (changes[i].selector.entity == ChangeEntity::asset &&
                ids.contains(changes[i].selector.id)) group->second.insert(i);
        }
    }
}

void collectFreezeGroups(const std::vector<Change>& changes,
                         std::map<std::string, std::set<std::size_t>, std::less<>>& groups,
                         std::map<std::string, std::set<std::string, std::less<>>, std::less<>>& assets) {
    for (std::size_t i = 0; i < changes.size(); ++i) {
        const Change& change = changes[i];
        if (change.selector.entity != ChangeEntity::track) continue;
        std::string assetId;
        if (change.selector.field == "pre_fader_freeze" && change.after &&
            change.after->is_object()) {
            assetId = change.after->value("asset_id", std::string{});
        } else if (change.selector.field == "$entity" && change.after &&
                   change.after->is_object()) {
            assetId = freezeAssetId(*change.after);
        }
        if (assetId.empty()) continue;
        groups[change.selector.id].insert(i);
        assets[change.selector.id].insert(std::move(assetId));
    }
    for (const auto& [trackId, ids] : assets) {
        const auto group = groups.find(trackId);
        if (group == groups.end()) continue;
        for (std::size_t i = 0; i < changes.size(); ++i) {
            if (changes[i].selector.entity == ChangeEntity::asset &&
                ids.contains(changes[i].selector.id)) group->second.insert(i);
        }
    }
}

bool isClipSourceEndpoint(const Change& change) {
    return change.selector.entity == ChangeEntity::clip &&
        (change.selector.field == "source_start_frame" ||
         change.selector.field == "source_end_frame");
}

bool isClipPlaybackMask(const Change& change) {
    return change.selector.entity == ChangeEntity::clip &&
           change.selector.field == "playback_mask";
}

bool sameClip(const ChangeSelector& left, const ChangeSelector& right) {
    return left.entity == ChangeEntity::clip && right.entity == ChangeEntity::clip &&
           left.id == right.id && left.parentId == right.parentId;
}

void addPlaybackMaskRaceConflicts(const std::vector<Change>& candidateChanges,
                                  const std::vector<Change>& currentChanges,
                                  const std::vector<std::set<std::size_t>>& takeGroups,
                                  const MergeOptions& options,
                                  const std::vector<bool>& forcedDependency,
                                  MergeResult& result) {
    for (std::size_t i = 0; i < candidateChanges.size(); ++i) {
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, candidateChanges[i].selector,
                                                decision, explicitChoice);
        if ((!selected && !forcedDependency[i]) ||
            (explicitChoice && decision == SelectionDecision::keepCurrent)) continue;
        const Change& candidate = candidateChanges[i];
        for (const Change& current : currentChanges) {
            if (!sameClip(candidate.selector, current.selector)) continue;
            const bool race =
                (isClipPlaybackMask(candidate) && isClipSourceEndpoint(current)) ||
                (isClipSourceEndpoint(candidate) && isClipPlaybackMask(current));
            if (!race) continue;
            if (isClipPlaybackMask(candidate)) {
                bool foundGroup = false;
                for (const auto& group : takeGroups) {
                    if (!group.contains(i)) continue;
                    foundGroup = true;
                    for (const auto member : group) {
                        addAtomicConflict(result, candidateChanges[member],
                                          "playback_mask_source_boundary_conflict");
                    }
                }
                if (!foundGroup) {
                    addAtomicConflict(result, candidate,
                                      "playback_mask_source_boundary_conflict");
                }
            } else {
                addAtomicConflict(result, candidate,
                                  "playback_mask_source_boundary_conflict");
            }
        }
    }
}

// Trusted merge patching only: public decode remains strict and never repairs a supplied version.
void deriveSnapshotSchemaVersion(Json& root, const Project& current,
                                 const Project& candidate,
                                 const std::vector<ChangeSelector>& appliedChanges) {
    bool hasFeatures = false;
    if (root.contains("clips") && root.at("clips").is_array()) {
        for (const auto& clip : root.at("clips")) {
            if (clip.is_object() && clip.contains("playback_mask") &&
                clip.at("playback_mask").is_array() && !clip.at("playback_mask").empty()) {
                hasFeatures = true;
                break;
            }
        }
    }
    if (!hasFeatures && root.contains("tracks") && root.at("tracks").is_array()) {
        for (const auto& track : root.at("tracks")) {
            if (track.is_object() && track.contains("pre_fader_freeze") &&
                !track.at("pre_fader_freeze").is_null()) {
                hasFeatures = true;
                break;
            }
        }
    }
    std::map<Id, bool, std::less<>> typedExternalDevices;
    for (const Device& device : current.devices)
        if (device.external) typedExternalDevices[device.id] = true;
    for (const ChangeSelector& change : appliedChanges) {
        const bool bindingChanged = change.entity == ChangeEntity::device &&
            (change.field == "$entity" ||
             (change.field == "$extensions" && change.key == "external"));
        if (!bindingChanged) continue;
        const Device* candidateDevice = findDevice(candidate, change.id);
        typedExternalDevices[change.id] = candidateDevice != nullptr && candidateDevice->external.has_value();
    }
    bool hasExternalBinding = false;
    if (root.contains("devices") && root.at("devices").is_array()) {
        for (const auto& device : root.at("devices")) {
            if (!device.is_object() || !device.contains("external") ||
                !device.contains("id") || !device.at("id").is_string()) continue;
            const auto typed = typedExternalDevices.find(device.at("id").get<Id>());
            if (typed != typedExternalDevices.end() && typed->second) {
                hasExternalBinding = true;
                break;
            }
        }
    }
    root["schema_version"] = hasExternalBinding ? 3 : (hasFeatures ? 2 : 1);
}

void addValidationErrors(MergeResult& result, const ValidationResult& validation) {
    const ChangeSelector address{ChangeEntity::project, "project", "$validation", {}, {}, std::nullopt, std::nullopt};
    for (const auto& issue : validation.issues) {
        result.errors.push_back({address, issue.code, issue.path + ": " + issue.message});
    }
}

} // namespace

std::string entityName(ChangeEntity entity) {
    switch (entity) {
    case ChangeEntity::project: return "project";
    case ChangeEntity::tempoPoint: return "tempo_point";
    case ChangeEntity::timeSignaturePoint: return "time_signature_point";
    case ChangeEntity::output: return "output";
    case ChangeEntity::track: return "track";
    case ChangeEntity::send: return "send";
    case ChangeEntity::device: return "device";
    case ChangeEntity::pattern: return "pattern";
    case ChangeEntity::note: return "note";
    case ChangeEntity::clip: return "clip";
    case ChangeEntity::automation: return "automation";
    case ChangeEntity::modulation: return "modulation";
    case ChangeEntity::asset: return "asset";
    case ChangeEntity::pad: return "pad";
    }
    throw std::invalid_argument("unknown history entity");
}

ChangeEntity parseEntityName(const std::string& name) {
    for (const auto entity : {ChangeEntity::project, ChangeEntity::tempoPoint, ChangeEntity::timeSignaturePoint,
                              ChangeEntity::output, ChangeEntity::track, ChangeEntity::send, ChangeEntity::device,
                              ChangeEntity::pattern, ChangeEntity::note, ChangeEntity::clip, ChangeEntity::automation,
                              ChangeEntity::modulation, ChangeEntity::asset, ChangeEntity::pad}) {
        if (entityName(entity) == name) return entity;
    }
    throw std::invalid_argument("unknown history entity name: " + name);
}

nlohmann::json selectorToJson(const ChangeSelector& address) {
    Json result{{"entity", entityName(address.entity)}, {"field", address.field}, {"id", address.id}};
    if (!address.key.empty()) result["key"] = address.key;
    if (!address.parentId.empty()) result["parent_id"] = address.parentId;
    if (address.intervalStart) result["interval_start"] = timeJson(*address.intervalStart);
    if (address.intervalEnd) result["interval_end"] = timeJson(*address.intervalEnd);
    return result;
}

ChangeSelector selectorFromJson(const nlohmann::json& json) {
    if (!json.is_object() || !json.contains("entity") || !json.contains("id") || !json.contains("field")) {
        throw std::invalid_argument("change selector requires entity, id, and field");
    }
    ChangeSelector result;
    result.entity = parseEntityName(json.at("entity").get<std::string>());
    result.id = json.at("id").get<std::string>();
    result.field = json.at("field").get<std::string>();
    result.key = json.value("key", std::string{});
    result.parentId = json.value("parent_id", std::string{});
    if (json.contains("interval_start")) result.intervalStart = jsonTime(json.at("interval_start"));
    if (json.contains("interval_end")) result.intervalEnd = jsonTime(json.at("interval_end"));
    if (result.id.empty() || result.field.empty()) throw std::invalid_argument("change selector id and field cannot be empty");
    return result;
}

std::string selectorKey(const ChangeSelector& address) {
    return selectorToJson(address).dump();
}

nlohmann::json changeToJson(const Change& change) {
    Json result{{"selector", selectorToJson(change.selector)},
                {"before_present", change.before.has_value()},
                {"after_present", change.after.has_value()}};
    if (change.before) result["before"] = *change.before;
    if (change.after) result["after"] = *change.after;
    return result;
}

Change changeFromJson(const nlohmann::json& json) {
    if (!json.is_object() || !json.contains("selector")) throw std::invalid_argument("change requires selector");
    Change result;
    result.selector = selectorFromJson(json.at("selector"));
    const bool beforePresent = json.value("before_present", json.contains("before"));
    const bool afterPresent = json.value("after_present", json.contains("after"));
    if (beforePresent) {
        if (!json.contains("before")) throw std::invalid_argument("change marks missing before value as present");
        result.before = json.at("before");
    }
    if (afterPresent) {
        if (!json.contains("after")) throw std::invalid_argument("change marks missing after value as present");
        result.after = json.at("after");
    }
    return result;
}

std::vector<Change> diff(const Project& before, const Project& after) {
    const Json lhs = divisi::toJson(before);
    const Json rhs = divisi::toJson(after);
    std::vector<Change> changes;
    diffObject(changes, ChangeEntity::project, before.id, {}, lhs, rhs);
    diffTimeCollection(changes, ChangeEntity::tempoPoint, lhs.at("tempo_map"), rhs.at("tempo_map"), "at");
    diffTimeCollection(changes, ChangeEntity::timeSignaturePoint,
                       lhs.at("time_signature_map"), rhs.at("time_signature_map"), "at");
    for (const auto entity : {ChangeEntity::output, ChangeEntity::track, ChangeEntity::device,
                              ChangeEntity::pattern, ChangeEntity::clip, ChangeEntity::automation,
                              ChangeEntity::modulation, ChangeEntity::asset}) {
        const auto name = collectionName(entity);
        diffCollection(changes, entity, {}, lhs.at(name), rhs.at(name));
    }
    std::sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) {
        return selectorKey(a.selector) < selectorKey(b.selector);
    });
    return changes;
}

DiffPage diffPage(const Project& before, const Project& after, std::size_t offset, std::size_t limit) {
    const auto all = diff(before, after);
    DiffPage result;
    result.offset = std::min(offset, all.size());
    result.total = all.size();
    const auto end = std::min(all.size(), result.offset + limit);
    result.changes.assign(all.begin() + static_cast<std::ptrdiff_t>(result.offset),
                          all.begin() + static_cast<std::ptrdiff_t>(end));
    return result;
}

MergeResult merge(const Project& base, const Project& current, const Project& candidate,
                  const MergeOptions& options) {
    MergeResult result;
    result.project = current;

    const auto baseValidation = validate(base);
    const auto currentValidation = validate(current);
    const auto candidateValidation = validate(candidate);
    if (!baseValidation.ok() || !currentValidation.ok() || !candidateValidation.ok()) {
        if (!baseValidation.ok()) addValidationErrors(result, baseValidation);
        if (!currentValidation.ok()) addValidationErrors(result, currentValidation);
        if (!candidateValidation.ok()) addValidationErrors(result, candidateValidation);
        return result;
    }

    result.candidateChanges = diff(base, candidate);
    for (const auto& selection : options.selections) {
        const bool matched = std::any_of(result.candidateChanges.begin(), result.candidateChanges.end(),
                                         [&](const Change& change) {
                                             return selectionMatches(selection.selector, change.selector);
                                         });
        if (!matched) {
            result.errors.push_back({selection.selector, "selector_not_found",
                                     "selection does not identify a change in the candidate diff"});
        }
    }
    if (!result.errors.empty()) return result;
    const auto currentChanges = diff(base, current);
    for (const auto& candidateChange : result.candidateChanges) {
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, candidateChange.selector, decision, explicitChoice);
        if (selected || (explicitChoice && decision == SelectionDecision::keepCurrent)) continue;
        if (candidateChange.selector.entity != ChangeEntity::automation ||
            candidateChange.selector.field != "points") continue;
        for (const auto& currentChange : currentChanges) {
            if (!selectorOverlap(candidateChange.selector, currentChange.selector) ||
                sameOutcome(candidateChange, currentChange) ||
                automationOverlapCoveredByExactKeyConflict(
                    candidateChange, currentChange, result.candidateChanges, currentChanges)) continue;
            result.conflicts.push_back({candidateChange.selector, candidateChange.before,
                                        currentChange.after, candidateChange.after,
                                        isDeletion(candidateChange) ? "delete_modified_object" : "overlapping_edit"});
            break;
        }
    }
    std::vector<bool> forcedDependency(result.candidateChanges.size(), false);
    std::map<std::string, std::set<std::size_t>, std::less<>> takeGroups;
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> takeAssets;
    collectTakeGroups(result.candidateChanges, takeGroups, takeAssets);
    std::vector<std::set<std::size_t>> takeGroupMembers;
    takeGroupMembers.reserve(takeGroups.size());
    for (const auto& [takeId, members] : takeGroups) {
        (void)takeId;
        takeGroupMembers.push_back(members);
        requireAtomicSelection(members, result.candidateChanges, options,
                               forcedDependency, result, "partial_audio_take_selection");
    }
    std::map<std::string, std::set<std::size_t>, std::less<>> freezeGroups;
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> freezeAssets;
    collectFreezeGroups(result.candidateChanges, freezeGroups, freezeAssets);
    for (const auto& [trackId, members] : freezeGroups) {
        (void)trackId;
        requireAtomicSelection(members, result.candidateChanges, options,
                               forcedDependency, result, "partial_freeze_asset_selection");
    }
    addPlaybackMaskRaceConflicts(result.candidateChanges, currentChanges,
                                 takeGroupMembers, options, forcedDependency, result);


    // A copied Pattern is an entity-level dependency of a clip rebind. If the
    // source pattern changed on the current branch since the fork, report a
    // conflict rather than silently switching that clip to a stale copy.
    for (std::size_t i = 0; i < result.candidateChanges.size(); ++i) {
        const auto& change = result.candidateChanges[i];
        if (change.selector.entity != ChangeEntity::clip || change.selector.field != "pattern_id" || !change.after ||
            !change.after->is_string()) continue;
        SelectionDecision clipDecision = SelectionDecision::takeCandidate;
        bool clipExplicitChoice = false;
        if (!selectionDecision(options, change.selector, clipDecision, clipExplicitChoice) ||
            (clipExplicitChoice && clipDecision == SelectionDecision::keepCurrent)) continue;
        const std::string copyId = change.after->get<std::string>();
        if (copyId.empty() || patternExists(base, copyId) || !patternExists(candidate, copyId)) continue;
        const std::string sourceId = change.before && change.before->is_string() ? change.before->get<std::string>() : std::string{};
        bool sourceChanged = false;
        for (const auto& currentChange : currentChanges) {
            if ((currentChange.selector.entity == ChangeEntity::pattern && currentChange.selector.id == sourceId) ||
                (currentChange.selector.entity == ChangeEntity::note && currentChange.selector.parentId == sourceId)) {
                sourceChanged = true;
                break;
            }
        }
        bool copyExplicitlySelected = false;
        for (const auto& dependency : result.candidateChanges) {
            if (dependency.selector.entity != ChangeEntity::pattern || dependency.selector.id != copyId ||
                dependency.selector.field != "$entity" || !dependency.after) continue;
            SelectionDecision patternDecision = SelectionDecision::takeCandidate;
            bool patternExplicitChoice = false;
            const bool patternSelected = selectionDecision(options, dependency.selector,
                                                           patternDecision, patternExplicitChoice);
            copyExplicitlySelected = patternSelected && patternExplicitChoice &&
                                     patternDecision == SelectionDecision::takeCandidate;
            break;
        }
        if (sourceChanged && !copyExplicitlySelected) {
            result.conflicts.push_back({change.selector, change.before, change.before, change.after,
                                        "pattern_copy_source_changed"});
            continue;
        }
        std::size_t dependencyIndex = result.candidateChanges.size();
        for (std::size_t j = 0; j < result.candidateChanges.size(); ++j) {
            const auto& dependency = result.candidateChanges[j];
            if (dependency.selector.entity == ChangeEntity::pattern && dependency.selector.id == copyId &&
                dependency.selector.field == "$entity" && dependency.after) {
                dependencyIndex = j;
                break;
            }
        }
        if (dependencyIndex < result.candidateChanges.size()) {
            if (patternExists(current, copyId) && !patternContentEqual(current, candidate, copyId)) {
                SelectionDecision patternDecision = SelectionDecision::takeCandidate;
                bool patternExplicitChoice = false;
                const Change& dependency = result.candidateChanges[dependencyIndex];
                const bool patternSelected = selectionDecision(options, dependency.selector,
                                                               patternDecision, patternExplicitChoice);
                if (!patternSelected || !patternExplicitChoice ||
                    patternDecision != SelectionDecision::takeCandidate) {
                    result.conflicts.push_back({change.selector, change.before, change.after,
                                                change.after, "pattern_copy_dependency_conflict"});
                    continue;
                }
                forcedDependency[dependencyIndex] = true;
            } else if (!patternExists(current, copyId)) {
                forcedDependency[dependencyIndex] = true;
            }
        }
    }
    const auto candidateChangeIndex = [&](ChangeEntity entity, const std::string& id,
                                          const std::string& field, const std::string& key = {},
                                          const std::string& parentId = {}) {
        for (std::size_t index = 0; index < result.candidateChanges.size(); ++index) {
            const auto& item = result.candidateChanges[index];
            if (item.selector.entity == entity && item.selector.id == id &&
                item.selector.field == field && item.selector.key == key &&
                item.selector.parentId == parentId) return index;
        }
        return result.candidateChanges.size();
    };
    std::map<std::string, ChangeSelector, std::less<>> recoveringDevices;
    for (const auto& padChange : result.candidateChanges) {
        if (padChange.selector.entity != ChangeEntity::pad ||
            (padChange.selector.field == "$entity" && !padChange.after)) continue;
        SelectionDecision padDecision = SelectionDecision::takeCandidate;
        bool padExplicit = false;
        if (!selectionDecision(options, padChange.selector, padDecision, padExplicit) ||
            !padExplicit || padDecision != SelectionDecision::takeCandidate) continue;
        const auto deletedDevice = std::find_if(currentChanges.begin(), currentChanges.end(),
                                                [&](const Change& change) {
            return change.selector.entity == ChangeEntity::device &&
                   change.selector.id == padChange.selector.parentId &&
                   change.selector.field == "$entity" && !change.after;
        });
        if (deletedDevice == currentChanges.end()) continue;
        recoveringDevices.try_emplace(padChange.selector.parentId, padChange.selector);
    }
    for (std::size_t i = 0; i < result.candidateChanges.size(); ++i) {
        const auto& change = result.candidateChanges[i];
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, change.selector, decision, explicitChoice);
        if (!selected || (explicitChoice && decision == SelectionDecision::keepCurrent)) continue;

        if (change.selector.entity == ChangeEntity::pad && change.selector.field == "$entity" && change.after) {
            const auto order = candidateChangeIndex(ChangeEntity::device, change.selector.parentId, "pads/order");
            if (order < result.candidateChanges.size()) forcedDependency[order] = true;
        } else if (change.selector.entity == ChangeEntity::device && change.selector.field == "pads/order" &&
                   change.after && change.after->is_array()) {
            const Device* currentDevice = findDevice(current, change.selector.id);
            if (!currentDevice && recoveringDevices.contains(change.selector.id))
                currentDevice = findDevice(base, change.selector.id);
            for (const auto& value : *change.after) {
                const std::string padId = value.get<std::string>();
                const bool exists = currentDevice &&
                    std::any_of(currentDevice->pads.begin(), currentDevice->pads.end(),
                                [&](const SamplePad& pad) { return pad.id == padId; });
                if (exists) continue;
                const auto padIndex = candidateChangeIndex(ChangeEntity::pad, padId, "$entity", {}, change.selector.id);
                if (padIndex == result.candidateChanges.size()) {
                    result.errors.push_back({change.selector, "pad_order_missing_dependency",
                                             "selected pad order requires candidate pad " + padId});
                    continue;
                }
                SelectionDecision padDecision = SelectionDecision::takeCandidate;
                bool padExplicit = false;
                const bool padSelected = selectionDecision(options, result.candidateChanges[padIndex].selector,
                                                           padDecision, padExplicit);
                if (padExplicit && padDecision == SelectionDecision::keepCurrent) {
                    result.conflicts.push_back({change.selector, change.before, std::nullopt, change.after,
                                                "pad_order_dependency_conflict"});
                } else if (padSelected || !padExplicit) {
                    forcedDependency[padIndex] = true;
                }
            }
        } else if (change.selector.entity == ChangeEntity::device &&
                   change.selector.field == "asset_ids" && change.after && change.after->get<bool>()) {
            const auto order = candidateChangeIndex(ChangeEntity::device, change.selector.id, "asset_ids/order");
            if (order < result.candidateChanges.size()) forcedDependency[order] = true;
        } else if (change.selector.entity == ChangeEntity::device &&
                   change.selector.field == "asset_ids/order" && change.after && change.after->is_array()) {
            const Device* currentDevice = findDevice(current, change.selector.id);
            if (!currentDevice && recoveringDevices.contains(change.selector.id))
                currentDevice = findDevice(base, change.selector.id);
            for (const auto& value : *change.after) {
                const std::string assetId = value.get<std::string>();
                const bool exists = currentDevice &&
                    std::find(currentDevice->assetIds.begin(), currentDevice->assetIds.end(), assetId) != currentDevice->assetIds.end();
                if (exists) continue;
                const auto binding = candidateChangeIndex(ChangeEntity::device, change.selector.id,
                                                           "asset_ids", assetId);
                if (binding == result.candidateChanges.size()) {
                    result.errors.push_back({change.selector, "asset_order_missing_dependency",
                                             "selected asset order requires candidate binding " + assetId});
                    continue;
                }
                SelectionDecision bindingDecision = SelectionDecision::takeCandidate;
                bool bindingExplicit = false;
                const bool bindingSelected = selectionDecision(options, result.candidateChanges[binding].selector,
                                                               bindingDecision, bindingExplicit);
                if (bindingExplicit && bindingDecision == SelectionDecision::keepCurrent) {
                    result.conflicts.push_back({change.selector, change.before, std::nullopt, change.after,
                                                "asset_order_dependency_conflict"});
                } else if (bindingSelected || !bindingExplicit) {
                    forcedDependency[binding] = true;
                }
            }
        }
    }
    struct AssetUse {
        std::string assetId;
        std::string deviceId;
        bool needsDeviceBinding{false};
        ChangeSelector source;
    };
    std::vector<AssetUse> assetUses;
    std::set<std::tuple<std::string, std::string, bool>> seenAssetUses;
    const auto addAssetUse = [&](std::string assetId, std::string deviceId, bool needsBinding,
                                 const ChangeSelector& source) {
        if (assetId.empty()) return;
        const auto useKey = std::make_tuple(selectorKey(source), assetId, needsBinding);
        if (seenAssetUses.insert(useKey).second) {
            assetUses.push_back({std::move(assetId), std::move(deviceId), needsBinding, source});
        }
    };
    for (std::size_t i = 0; i < result.candidateChanges.size(); ++i) {
        const auto& change = result.candidateChanges[i];
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, change.selector, decision, explicitChoice);
        if ((!selected && !forcedDependency[i]) ||
            (explicitChoice && decision == SelectionDecision::keepCurrent)) continue;
        const auto& address = change.selector;
        if (address.entity == ChangeEntity::pad) {
            if (address.field == "$entity" && change.after && change.after->is_object()) {
                addAssetUse(change.after->value("asset_id", std::string{}), address.parentId, true, address);
            } else if (address.field == "asset_id" && change.after && change.after->is_string()) {
                addAssetUse(change.after->get<std::string>(), address.parentId, true, address);
            }
        } else if (address.entity == ChangeEntity::clip && address.field == "$entity" &&
                   change.after && change.after->is_object()) {
            addAssetUse(change.after->value("asset_id", std::string{}), {}, false, address);
        } else if (address.entity == ChangeEntity::clip && address.field == "asset_id" &&
                   change.after && change.after->is_string()) {
            addAssetUse(change.after->get<std::string>(), {}, false, address);
        } else if (address.entity == ChangeEntity::track &&
                   address.field == "pre_fader_freeze" && change.after &&
                   change.after->is_object()) {
            addAssetUse(change.after->value("asset_id", std::string{}), {}, false, address);
        } else if (address.entity == ChangeEntity::track && address.field == "$entity" &&
                   change.after && change.after->is_object()) {
            addAssetUse(freezeAssetId(*change.after), {}, false, address);
        } else if (address.entity == ChangeEntity::device && address.field == "asset_ids" &&
                   change.after && change.after->is_boolean() && change.after->get<bool>()) {
            addAssetUse(address.key, address.id, false, address);
        } else if (address.entity == ChangeEntity::device && address.field == "$entity" &&
                   change.after && change.after->is_object()) {
            const std::string deviceId = address.id;
            if (change.after->contains("asset_ids") && change.after->at("asset_ids").is_array()) {
                for (const auto& assetId : change.after->at("asset_ids")) {
                    addAssetUse(assetId.get<std::string>(), deviceId, false, address);
                }
            }
            if (change.after->contains("pads") && change.after->at("pads").is_array()) {
                for (const auto& pad : change.after->at("pads")) {
                    addAssetUse(pad.value("asset_id", std::string{}), deviceId, false, address);
                }
            }
        } else if (address.entity == ChangeEntity::asset && change.after) {
            addAssetUse(address.id, {}, false, address);
        }
    }

    for (const auto& use : assetUses) {
        const Asset* candidateAsset = findAssetById(candidate, use.assetId);
        if (!candidateAsset) {
            result.errors.push_back({use.source, "missing_candidate_asset",
                                     "candidate reference requires asset " + use.assetId});
            continue;
        }
        const Asset* currentAsset = findAssetById(current, use.assetId);
        const Asset* baseAsset = findAssetById(base, use.assetId);
        if (!currentAsset) {
            if (baseAsset) {
                result.conflicts.push_back({use.source, use.assetId, std::nullopt, use.assetId,
                                            "asset_deleted_on_current"});
                continue;
            }
            const auto addition = candidateChangeIndex(ChangeEntity::asset, use.assetId, "$entity");
            if (addition == result.candidateChanges.size()) {
                result.errors.push_back({use.source, "missing_asset_dependency",
                                         "asset " + use.assetId + " is absent from current and has no candidate addition"});
                continue;
            }
            SelectionDecision assetDecision = SelectionDecision::takeCandidate;
            bool assetExplicit = false;
            selectionDecision(options, result.candidateChanges[addition].selector, assetDecision, assetExplicit);
            if (assetExplicit && assetDecision == SelectionDecision::keepCurrent) {
                result.conflicts.push_back({use.source, std::nullopt, std::nullopt, use.assetId,
                                            "asset_dependency_kept_current"});
                continue;
            }
            forcedDependency[addition] = true;
        } else if (!sameResolvedAsset(*currentAsset, *candidateAsset)) {
            const bool currentIsBase = baseAsset && sameAssetObject(*currentAsset, *baseAsset);
            if (currentIsBase) {
                bool foundCandidateAssetChange = false;
                bool blocked = false;
                for (std::size_t i = 0; i < result.candidateChanges.size(); ++i) {
                    const auto& assetChange = result.candidateChanges[i];
                    if (assetChange.selector.entity != ChangeEntity::asset ||
                        assetChange.selector.id != use.assetId) continue;
                    foundCandidateAssetChange = true;
                    SelectionDecision assetDecision = SelectionDecision::takeCandidate;
                    bool assetExplicit = false;
                    selectionDecision(options, assetChange.selector, assetDecision, assetExplicit);
                    if (assetExplicit && assetDecision == SelectionDecision::keepCurrent) {
                        blocked = true;
                        break;
                    }
                    forcedDependency[i] = true;
                }
                if (!foundCandidateAssetChange || blocked) {
                    result.conflicts.push_back({use.source, use.assetId, use.assetId, use.assetId,
                                                "asset_resolution_conflict"});
                    continue;
                }
            } else {
                result.conflicts.push_back({use.source, use.assetId, use.assetId, use.assetId,
                                            "asset_resolution_conflict"});
                continue;
            }
        }

        const bool bindingAlreadyPresent = deviceHasAsset(current, use.deviceId, use.assetId) ||
            (recoveringDevices.contains(use.deviceId) &&
             deviceHasAsset(base, use.deviceId, use.assetId));
        if (use.needsDeviceBinding && !bindingAlreadyPresent) {
            const auto binding = candidateChangeIndex(ChangeEntity::device, use.deviceId,
                                                       "asset_ids", use.assetId);
            if (binding == result.candidateChanges.size() ||
                !result.candidateChanges[binding].after ||
                !result.candidateChanges[binding].after->is_boolean() ||
                !result.candidateChanges[binding].after->get<bool>()) {
                result.conflicts.push_back({use.source, std::nullopt, std::nullopt, use.assetId,
                                            "asset_binding_missing"});
                continue;
            }
            SelectionDecision bindingDecision = SelectionDecision::takeCandidate;
            bool bindingExplicit = false;
            selectionDecision(options, result.candidateChanges[binding].selector,
                              bindingDecision, bindingExplicit);
            if (bindingExplicit && bindingDecision == SelectionDecision::keepCurrent) {
                result.conflicts.push_back({use.source, std::nullopt, std::nullopt, use.assetId,
                                            "asset_binding_kept_current"});
                continue;
            }
            forcedDependency[binding] = true;
            const auto assetOrder = candidateChangeIndex(ChangeEntity::device, use.deviceId, "asset_ids/order");
            if (assetOrder < result.candidateChanges.size()) forcedDependency[assetOrder] = true;
        }
    }
    if (!result.errors.empty()) return result;

    std::vector<const Change*> toApply;
    std::vector<bool> explicitChoices;
    std::vector<SelectionDecision> decisions;
    for (std::size_t i = 0; i < result.candidateChanges.size(); ++i) {
        const auto& change = result.candidateChanges[i];
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, change.selector, decision, explicitChoice);
        if (!selected && !forcedDependency[i]) continue;
        if (explicitChoice && decision == SelectionDecision::keepCurrent) continue;
        toApply.push_back(&change);
        explicitChoices.push_back(explicitChoice);
        decisions.push_back(decision);
    }

    Json merged = divisi::toJson(current);
    std::vector<const Change*> deferredOrders;

    for (std::size_t i = 0; i < toApply.size(); ++i) {
        const Change& change = *toApply[i];
        bool alreadyConflicted = false;
        for (const auto& existing : result.conflicts) {
            if (existing.selector == change.selector) { alreadyConflicted = true; break; }
        }
        if (alreadyConflicted) continue;

        const Change* conflictingCurrent = nullptr;
        for (const auto& ours : currentChanges) {
            if (!selectorOverlap(change.selector, ours.selector) ||
                sameOutcome(change, ours) ||
                automationOverlapCoveredByExactKeyConflict(
                    change, ours, result.candidateChanges, currentChanges)) continue;
            conflictingCurrent = &ours;
            break;
        }
        if (conflictingCurrent && change.selector.entity == ChangeEntity::asset) {
            const Asset* currentAsset = findAssetById(current, change.selector.id);
            const Asset* candidateAsset = findAssetById(candidate, change.selector.id);
            if (currentAsset && candidateAsset && sameResolvedAsset(*currentAsset, *candidateAsset)) continue;
        }

        if (conflictingCurrent && !(explicitChoices[i] && decisions[i] == SelectionDecision::takeCandidate)) {
            result.conflicts.push_back({change.selector, change.before, conflictingCurrent->after,
                                        change.after, isDeletion(change) ? "delete_modified_object" : "overlapping_edit"});
            continue;
        }
        if (conflictingCurrent && sameOutcome(change, *conflictingCurrent)) continue;
        if (change.selector.entity == ChangeEntity::device &&
            (change.selector.field == "pads/order" || change.selector.field == "asset_ids/order")) {
            deferredOrders.push_back(toApply[i]);
            continue;
        }

        try {
            const bool deletingPadAlreadyRemovedWithItsDevice =
                change.selector.entity == ChangeEntity::pad &&
                change.selector.field == "$entity" && !change.after &&
                conflictingCurrent &&
                conflictingCurrent->selector.entity == ChangeEntity::device &&
                conflictingCurrent->selector.field == "$entity" &&
                !conflictingCurrent->after &&
                !recoveringDevices.contains(change.selector.parentId) &&
                std::none_of(merged.at("devices").begin(), merged.at("devices").end(),
                             [&](const Json& device) {
                    return device.value("id", std::string{}) == change.selector.parentId;
                });
            if (deletingPadAlreadyRemovedWithItsDevice) {
                result.applied.push_back(change.selector);
                continue;
            }
            const bool takingPadOverDeviceDelete =
                change.selector.entity == ChangeEntity::pad && conflictingCurrent &&
                explicitChoices[i] && decisions[i] == SelectionDecision::takeCandidate &&
                conflictingCurrent->selector.entity == ChangeEntity::device &&
                conflictingCurrent->selector.field == "$entity" && !conflictingCurrent->after &&
                recoveringDevices.contains(change.selector.parentId);
            if (takingPadOverDeviceDelete) {
                if (!restoreDeviceForSelectedPad(merged, *conflictingCurrent, change.selector)) {
                    result.conflicts.push_back({change.selector, change.before,
                                                conflictingCurrent->after, change.after,
                                                "missing_pad_recovery_base"});
                    continue;
                }
            }
            applyChange(merged, change);
            result.applied.push_back(change.selector);
        } catch (const std::exception& error) {
            result.errors.push_back({change.selector, "patch_error", error.what()});
            result.project = current;
            result.applied.clear();
            return result;
        }
    }
    for (const Change* orderChange : deferredOrders) {
        try {
            applyChange(merged, *orderChange);
            result.applied.push_back(orderChange->selector);
        } catch (const std::exception& error) {
            result.errors.push_back({orderChange->selector, "pad_order_dependency_error", error.what()});
            result.project = current;
            result.applied.clear();
            return result;
        }
    }

    for (const auto& deletion : result.candidateChanges) {
        if (deletion.selector.entity != ChangeEntity::device ||
            deletion.selector.field != "$entity" || deletion.after) continue;
        SelectionDecision decision = SelectionDecision::takeCandidate;
        bool explicitChoice = false;
        const bool selected = selectionDecision(options, deletion.selector, decision, explicitChoice);
        bool keepCurrent = explicitChoice && decision == SelectionDecision::keepCurrent;
        if (selected && !(explicitChoice && decision == SelectionDecision::takeCandidate)) {
            keepCurrent = std::any_of(currentChanges.begin(), currentChanges.end(),
                                      [&](const Change& ours) {
                return selectorOverlap(deletion.selector, ours.selector) &&
                       !sameOutcome(deletion, ours);
            });
        }
        if (keepCurrent)
            recoveringDevices.try_emplace(deletion.selector.id, deletion.selector);
    }

    for (const auto& [deviceId, recoverySelector] : recoveringDevices) {
        const bool deviceExists = std::any_of(merged.at("devices").begin(),
                                              merged.at("devices").end(),
                                              [&](const Json& device) {
            return device.value("id", std::string{}) == deviceId;
        });
        if (!deviceExists) continue;
        auto& tracks = merged["tracks"];
        std::size_t ownerCount = 0;
        for (auto& track : tracks) {
            const auto& ids = track.at("device_ids");
            if (std::find(ids.begin(), ids.end(), deviceId) != ids.end())
                ++ownerCount;
        }
        if (ownerCount > 1) {
            result.conflicts.push_back({recoverySelector, std::nullopt, std::nullopt, std::nullopt,
                                        "multiple_pad_parent_owners"});
            result.project = current;
            result.applied.clear();
            return result;
        }
        if (ownerCount == 1) continue;

        const auto ancestorOwner = std::find_if(base.tracks.begin(), base.tracks.end(),
                                                [&](const Track& track) {
            return std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) !=
                   track.deviceIds.end();
        });
        if (ancestorOwner == base.tracks.end()) {
            result.conflicts.push_back({recoverySelector, std::nullopt, std::nullopt, std::nullopt,
                                        "missing_pad_parent_owner"});
            result.project = current;
            result.applied.clear();
            return result;
        }
        bool ownerWasRemoved = false;
        for (std::size_t i = 0; i < toApply.size(); ++i) {
            const auto& selected = *toApply[i];
            if (selected.selector.entity != ChangeEntity::track ||
                selected.selector.field != "device_ids" ||
                selected.selector.id != ancestorOwner->id ||
                !selected.after || !selected.after->is_array() ||
                !explicitChoices[i] ||
                decisions[i] != SelectionDecision::takeCandidate) continue;
            if (std::find(selected.after->begin(), selected.after->end(), deviceId) ==
                selected.after->end()) {
                ownerWasRemoved = true;
                break;
            }
        }
        if (ownerWasRemoved) {
            result.conflicts.push_back({recoverySelector, std::nullopt, std::nullopt, std::nullopt,
                                        "missing_pad_parent_owner"});
            result.project = current;
            result.applied.clear();
            return result;
        }
        const auto owner = std::find_if(tracks.begin(), tracks.end(), [&](const Json& track) {
            return track.value("id", std::string{}) == ancestorOwner->id;
        });
        if (owner == tracks.end()) {
            result.conflicts.push_back({recoverySelector, std::nullopt, std::nullopt, std::nullopt,
                                        "missing_pad_parent_owner"});
            result.project = current;
            result.applied.clear();
            return result;
        }
        insertStableIdInOrder((*owner)["device_ids"], ancestorOwner->deviceIds, deviceId);
    }


    try {
        deriveSnapshotSchemaVersion(merged, current, candidate, result.applied);
        Project applied = divisi::fromJson(merged);
        refreshAbsoluteClipDisplayFields(applied);
        const auto validation = validate(applied);
        if (!validation.ok()) {
            addValidationErrors(result, validation);
            result.project = current;
            result.applied.clear();
            return result;
        }
        result.project = std::move(applied);
    } catch (const std::exception& error) {
        result.errors.push_back({ChangeSelector{ChangeEntity::project, "project", "$validation", {}, {}, std::nullopt, std::nullopt},
                                 "dependency_or_validation_error", error.what()});
        result.project = current;
        result.applied.clear();
    }
    return result;
}

MergeResult selectiveMerge(const Project& base, const Project& current, const Project& candidate,
                           const std::vector<ChangeSelection>& selections) {
    MergeOptions options;
    options.selectAll = false;
    options.selections = selections;
    return merge(base, current, candidate, options);
}

MergeResult mergeContributions(const Project& current,
                               const std::vector<MergeContribution>& contributions) {
    MergeResult result;
    result.project = current;
    const ChangeSelector requestSelector{ChangeEntity::project, current.id, "$contributions",
                                         {}, {}, std::nullopt, std::nullopt};
    if (contributions.empty() || contributions.size() > 2) {
        result.errors.push_back({requestSelector, "invalid_contribution_count",
                                 "multi-source merge requires one or two contributions"});
        return result;
    }

    struct SourcePlan {
        MergeResult staged;
        std::vector<Change> intents;
    };
    std::vector<SourcePlan> plans;
    plans.reserve(contributions.size());
    for (const auto& contribution : contributions) {
        if (contribution.selections.empty()) {
            result.errors.push_back({requestSelector, "explicit_selection_required",
                                     "each contribution must provide explicit change selections"});
            continue;
        }
        if (contribution.base.id != current.id || contribution.candidate.id != current.id) {
            result.errors.push_back({requestSelector, "project_id_mismatch",
                                     "all contribution snapshots must belong to the target project"});
            continue;
        }
        SourcePlan plan;
        plan.staged = selectiveMerge(contribution.base, current, contribution.candidate,
                                     contribution.selections);
        if (!plan.staged.ok()) {
            result.conflicts.insert(result.conflicts.end(), plan.staged.conflicts.begin(),
                                    plan.staged.conflicts.end());
            result.errors.insert(result.errors.end(), plan.staged.errors.begin(),
                                 plan.staged.errors.end());
            plans.push_back(std::move(plan));
            continue;
        }
        for (const auto& appliedSelector : plan.staged.applied) {
            const auto change = std::find_if(plan.staged.candidateChanges.begin(),
                                             plan.staged.candidateChanges.end(),
                                             [&](const Change& item) {
                                                 return item.selector == appliedSelector ||
                                                     (item.selector.entity == appliedSelector.entity &&
                                                      item.selector.id == appliedSelector.id &&
                                                      item.selector.field == appliedSelector.field &&
                                                      item.selector.key == appliedSelector.key &&
                                                      item.selector.parentId == appliedSelector.parentId);
                                             });
            if (change == plan.staged.candidateChanges.end()) {
                result.errors.push_back({appliedSelector, "missing_selected_change",
                                         "selected merge result has no corresponding candidate change"});
                continue;
            }
            plan.intents.push_back(*change);
        }
        plans.push_back(std::move(plan));
    }
    if (!result.errors.empty() || !result.conflicts.empty()) {
        result.project = current;
        result.applied.clear();
        return result;
    }

    const auto overlapsAcrossSources = [&](std::size_t leftSource, std::size_t rightSource,
                                           const Change& leftChange, const Change& rightChange) {
        const ChangeSelector& left = leftChange.selector;
        const ChangeSelector& right = rightChange.selector;
        if (selectorOverlap(left, right) &&
            !automationOverlapCoveredByExactKeyConflict(
                leftChange, rightChange, plans[leftSource].intents, plans[rightSource].intents)) {
            return true;
        }
        const bool globallyNested = left.entity == right.entity &&
                                    nestedParentEntity(left.entity).has_value();
        if (globallyNested && left.id == right.id && left.parentId != right.parentId) return true;
        const bool identityReplacement = left.entity != right.entity && left.id == right.id &&
            (left.field == "$entity" || right.field == "$entity");
        return identityReplacement;
    };
    const auto equivalentAssetIntent = [&](std::size_t leftSource, std::size_t rightSource,
                                           const Change& left, const Change& right) {
        if (left.selector.entity != ChangeEntity::asset || right.selector.entity != ChangeEntity::asset ||
            left.selector.id != right.selector.id) return false;
        const Asset* leftAsset = findAssetById(contributions[leftSource].candidate, left.selector.id);
        const Asset* rightAsset = findAssetById(contributions[rightSource].candidate, right.selector.id);
        return leftAsset && rightAsset && sameResolvedAsset(*leftAsset, *rightAsset);
    };
    for (std::size_t leftSource = 0; leftSource < plans.size(); ++leftSource) {
        for (std::size_t rightSource = leftSource + 1; rightSource < plans.size(); ++rightSource) {
            for (const auto& left : plans[leftSource].intents) {
                for (const auto& right : plans[rightSource].intents) {
                    if (!overlapsAcrossSources(leftSource, rightSource, left, right) ||
                        sameOutcome(left, right) ||
                        equivalentAssetIntent(leftSource, rightSource, left, right)) continue;
                    result.conflicts.push_back({left.selector, left.before, left.after, right.after,
                                                left.selector.entity == ChangeEntity::automation &&
                                                        left.selector.field == "points"
                                                    ? "multi_source_automation_conflict"
                                                    : "multi_source_conflict"});
                }
            }
        }
    }
    std::optional<ChangeSelector> recoverySelector;
    if (plans.size() == 2) {
        for (const auto& plan : plans) {
            const auto recovery = std::find_if(plan.intents.begin(), plan.intents.end(),
                                               [&](const Change& change) {
                return change.selector.entity == ChangeEntity::pad &&
                       !findDevice(current, change.selector.parentId) &&
                       findDevice(plan.staged.project, change.selector.parentId);
            });
            if (recovery != plan.intents.end()) {
                recoverySelector = recovery->selector;
                break;
            }
        }
    }
    if (recoverySelector) {
        const auto firstThenSecond = selectiveMerge(
            contributions[1].base, plans[0].staged.project,
            contributions[1].candidate, contributions[1].selections);
        const auto secondThenFirst = selectiveMerge(
            contributions[0].base, plans[1].staged.project,
            contributions[0].candidate, contributions[0].selections);
        if (!firstThenSecond.ok() || !secondThenFirst.ok() ||
            divisi::toJson(firstThenSecond.project) != divisi::toJson(secondThenFirst.project)) {
            result.conflicts.push_back({*recoverySelector, std::nullopt, std::nullopt, std::nullopt,
                                        "multi_source_conflict"});
            result.project = current;
            result.applied.clear();
            return result;
        }
    }

    const auto assetReferences = [](const std::vector<Change>& intents) {
        std::map<std::string, ChangeSelector, std::less<>> references;
        const auto add = [&](const std::string& id, const ChangeSelector& selector) {
            if (!id.empty()) references.try_emplace(id, selector);
        };
        for (const auto& change : intents) {
            const auto& address = change.selector;
            if (address.entity == ChangeEntity::pad) {
                if (address.field == "$entity" && change.after && change.after->is_object()) {
                    add(change.after->value("asset_id", std::string{}), address);
                } else if (address.field == "asset_id" && change.after && change.after->is_string()) {
                    add(change.after->get<std::string>(), address);
                }
            } else if (address.entity == ChangeEntity::clip) {
                if (address.field == "$entity" && change.after && change.after->is_object()) {
                    add(change.after->value("asset_id", std::string{}), address);
                } else if (address.field == "asset_id" && change.after && change.after->is_string()) {
                    add(change.after->get<std::string>(), address);
                }
            } else if (address.entity == ChangeEntity::track &&
                       address.field == "pre_fader_freeze" && change.after &&
                       change.after->is_object()) {
                add(change.after->value("asset_id", std::string{}), address);
            } else if (address.entity == ChangeEntity::track &&
                       address.field == "$entity" && change.after &&
                       change.after->is_object()) {
                add(freezeAssetId(*change.after), address);
            } else if (address.entity == ChangeEntity::device && address.field == "asset_ids" &&
                       change.after && change.after->is_boolean() && change.after->get<bool>()) {
                add(address.key, address);
            } else if (address.entity == ChangeEntity::device && address.field == "$entity" &&
                       change.after && change.after->is_object()) {
                if (change.after->contains("asset_ids") && change.after->at("asset_ids").is_array()) {
                    for (const auto& assetId : change.after->at("asset_ids")) add(assetId.get<std::string>(), address);
                }
                if (change.after->contains("pads") && change.after->at("pads").is_array()) {
                    for (const auto& pad : change.after->at("pads")) {
                        add(pad.value("asset_id", std::string{}), address);
                    }
                }
            }
        }
        return references;
    };
    for (std::size_t leftSource = 0; leftSource < plans.size(); ++leftSource) {
        for (std::size_t rightSource = leftSource + 1; rightSource < plans.size(); ++rightSource) {
            const auto leftReferences = assetReferences(plans[leftSource].intents);
            const auto rightReferences = assetReferences(plans[rightSource].intents);
            std::set<std::string, std::less<>> leftAssetChanges;
            std::set<std::string, std::less<>> rightAssetChanges;
            for (const auto& change : plans[leftSource].intents) {
                if (change.selector.entity == ChangeEntity::asset) leftAssetChanges.insert(change.selector.id);
            }
            for (const auto& change : plans[rightSource].intents) {
                if (change.selector.entity == ChangeEntity::asset) rightAssetChanges.insert(change.selector.id);
            }
            std::set<std::string, std::less<>> toCompare;
            for (const auto& [id, selector] : leftReferences) {
                (void)selector;
                if (rightReferences.contains(id) || rightAssetChanges.contains(id)) toCompare.insert(id);
            }
            for (const auto& [id, selector] : rightReferences) {
                (void)selector;
                if (leftAssetChanges.contains(id)) toCompare.insert(id);
            }
            for (const auto& id : leftAssetChanges) {
                if (rightAssetChanges.contains(id)) toCompare.insert(id);
            }
            for (const auto& id : toCompare) {
                const Asset* leftAsset = findAssetById(contributions[leftSource].candidate, id);
                const Asset* rightAsset = findAssetById(contributions[rightSource].candidate, id);
                if ((!leftAsset && !rightAsset) ||
                    (leftAsset && rightAsset && sameResolvedAsset(*leftAsset, *rightAsset))) continue;
                ChangeSelector selector{ChangeEntity::asset, id, "$resolution", {}, {},
                                        std::nullopt, std::nullopt};
                if (const auto found = leftReferences.find(id); found != leftReferences.end()) {
                    selector = found->second;
                } else if (const auto found = rightReferences.find(id); found != rightReferences.end()) {
                    selector = found->second;
                } else {
                    const auto change = std::find_if(plans[leftSource].intents.begin(),
                                                     plans[leftSource].intents.end(),
                                                     [&](const Change& item) {
                                                         return item.selector.entity == ChangeEntity::asset &&
                                                                item.selector.id == id;
                                                     });
                    if (change != plans[leftSource].intents.end()) selector = change->selector;
                }
                const std::optional<Json> leftValue = leftAsset
                    ? std::optional<Json>(Json{{"content_hash", leftAsset->contentHash}})
                    : std::nullopt;
                const std::optional<Json> rightValue = rightAsset
                    ? std::optional<Json>(Json{{"content_hash", rightAsset->contentHash}})
                    : std::nullopt;
                result.conflicts.push_back({selector, std::nullopt, leftValue, rightValue,
                                            "multi_source_asset_resolution_conflict"});
            }
        }
    }
    if (!result.conflicts.empty()) {
        result.project = current;
        result.applied.clear();
        return result;
    }

    Project working = current;
    for (const auto& contribution : contributions) {
        const MergeResult staged = selectiveMerge(contribution.base, working,
                                                  contribution.candidate, contribution.selections);
        if (!staged.ok()) {
            result.conflicts.insert(result.conflicts.end(), staged.conflicts.begin(), staged.conflicts.end());
            result.errors.insert(result.errors.end(), staged.errors.begin(), staged.errors.end());
            result.project = current;
            result.applied.clear();
            return result;
        }
        working = staged.project;
    }
    result.project = std::move(working);
    result.candidateChanges = diff(current, result.project);
    for (const auto& change : result.candidateChanges) result.applied.push_back(change.selector);
    return result;
}

MergeResult reverse(const Project& current, const Project& before, const Project& after,
                    const MergeOptions& options) {
    return merge(after, current, before, options);
}

MergeResult forward(const Project& current, const Project& before, const Project& after,
                    const MergeOptions& options) {
    return merge(before, current, after, options);
}

} // namespace divisi::history
