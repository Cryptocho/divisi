#include <divisi/history.hpp>

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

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
                "sends", "fader_db", "pan", "color"};
    case ChangeEntity::send:
        return {"id", "target_track_id", "gain", "pre_fader", "sidechain"};
    case ChangeEntity::device:
        return {"id", "kind", "algorithm_version", "seed", "parameters", "asset_ids",
                "sidechain_track_id", "sidechain_pre_fader"};
    case ChangeEntity::pattern: return {"id", "name", "loop_duration", "notes"};
    case ChangeEntity::note:
        return {"id", "start", "length", "pitch", "cents", "velocity", "pitch_expression",
                "pressure_expression", "timbre_expression"};
    case ChangeEntity::clip:
        return {"id", "track_id", "start", "length", "timebase", "pattern_id", "asset_id",
                "source_start_frame", "source_end_frame", "loop", "transpose", "gain", "source_offset",
                "absolute_frame_anchor", "absolute_duration_frames"};
    case ChangeEntity::automation: return {"id", "target", "interpolation", "points"};
    case ChangeEntity::modulation:
        return {"id", "source_device_id", "target", "amount", "bipolar", "mapping"};
    case ChangeEntity::asset:
        return {"id", "content_hash", "media_type", "uri", "sample_rate", "channels", "frames"};
    }
    return Set{};
}

ChangeSelector selector(ChangeEntity entity, std::string id, std::string field,
                        std::string key = {}, std::string parent = {}) {
    return {entity, std::move(id), std::move(field), std::move(key), std::move(parent), std::nullopt, std::nullopt};
}

void addChange(std::vector<Change>& changes, ChangeSelector address,
               const Json* before, const Json* after) {
    const bool same = before && after ? *before == *after : before == after;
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
    for (const auto& field : known) {
        if (field == "id" || field == "at" || field == "revision_id" || field == "parent_revision_id") continue;
        if (entity == ChangeEntity::project &&
            (field == "tempo_map" || field == "time_signature_map" || field == "outputs" ||
             field == "tracks" || field == "devices" || field == "patterns" || field == "clips" ||
             field == "automation" || field == "modulations" || field == "assets")) continue;

        if ((entity == ChangeEntity::track && field == "sends") ||
            (entity == ChangeEntity::pattern && field == "notes") ||
            (entity == ChangeEntity::automation && field == "points") ||
            ((entity == ChangeEntity::note) && (field == "pitch_expression" || field == "pressure_expression" || field == "timbre_expression"))) continue;
        const Json* left = memberOrNull(before, field);
        const Json* right = memberOrNull(after, field);
        if (!left && !right) continue;
        if (entity == ChangeEntity::device && field == "parameters") {
            diffMapField(changes, entity, id, parent, field, left ? *left : Json::object(), right ? *right : Json::object());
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
            addChange(changes, selector(entity, id, field, {}, parent), left, right);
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

bool selectorOverlap(const ChangeSelector& a, const ChangeSelector& b) {
    if (a.entity != b.entity) {
        // Replacing/removing a container invalidates field changes to its
        // stable-ID children. A subsequent model validation catches external
        // references (clips, routes, automation targets) across collections.
        if (a.entity == ChangeEntity::pattern && a.field == "$entity" &&
            b.entity == ChangeEntity::note && b.parentId == a.id) return true;
        if (b.entity == ChangeEntity::pattern && b.field == "$entity" &&
            a.entity == ChangeEntity::note && a.parentId == b.id) return true;
        if (a.entity == ChangeEntity::track && a.field == "$entity" &&
            b.entity == ChangeEntity::send && b.parentId == a.id) return true;
        if (b.entity == ChangeEntity::track && b.field == "$entity" &&
            a.entity == ChangeEntity::send && a.parentId == b.id) return true;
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
        return intervalOverlap(a, b);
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
    if (address.entity == ChangeEntity::send || address.entity == ChangeEntity::note) {
        const char* parentsName = address.entity == ChangeEntity::send ? "tracks" : "patterns";
        const char* childrenName = address.entity == ChangeEntity::send ? "sends" : "notes";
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
    if (address.field == "parameters") {
        if (!object->contains("parameters") || !object->at("parameters").is_object()) (*object)["parameters"] = Json::object();
        if (change.after) (*object)["parameters"][address.key] = *change.after;
        else (*object)["parameters"].erase(address.key);
        return;
    }
    setNested(*object, address.field, change.after);
}

bool sameOutcome(const Change& a, const Change& b) {
    return a.selector.entity == b.selector.entity && a.selector.id == b.selector.id &&
           a.selector.parentId == b.selector.parentId && a.selector.field == b.selector.field &&
           a.selector.key == b.selector.key && a.after == b.after;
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
    return leftPattern != leftPatterns.end() && rightPattern != rightPatterns.end() &&
           leftPattern->second == rightPattern->second;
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
    }
    throw std::invalid_argument("unknown history entity");
}

ChangeEntity parseEntityName(const std::string& name) {
    for (const auto entity : {ChangeEntity::project, ChangeEntity::tempoPoint, ChangeEntity::timeSignaturePoint,
                              ChangeEntity::output, ChangeEntity::track, ChangeEntity::send, ChangeEntity::device,
                              ChangeEntity::pattern, ChangeEntity::note, ChangeEntity::clip, ChangeEntity::automation,
                              ChangeEntity::modulation, ChangeEntity::asset}) {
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
                sameOutcome(candidateChange, currentChange)) continue;
            result.conflicts.push_back({candidateChange.selector, candidateChange.before,
                                        currentChange.after, candidateChange.after,
                                        isDeletion(candidateChange) ? "delete_modified_object" : "overlapping_edit"});
            break;
        }
    }
    std::vector<bool> forcedDependency(result.candidateChanges.size(), false);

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
    for (std::size_t i = 0; i < toApply.size(); ++i) {
        const Change& change = *toApply[i];
        bool alreadyConflicted = false;
        for (const auto& existing : result.conflicts) {
            if (existing.selector == change.selector) { alreadyConflicted = true; break; }
        }
        if (alreadyConflicted) continue;

        const Change* conflictingCurrent = nullptr;
        for (const auto& ours : currentChanges) {
            if (selectorOverlap(change.selector, ours.selector)) {
                if (sameOutcome(change, ours)) continue;
                conflictingCurrent = &ours;
                break;
            }
        }
        if (conflictingCurrent && !(explicitChoices[i] && decisions[i] == SelectionDecision::takeCandidate)) {
            result.conflicts.push_back({change.selector, change.before, conflictingCurrent->after,
                                        change.after, isDeletion(change) ? "delete_modified_object" : "overlapping_edit"});
            continue;
        }
        if (conflictingCurrent && sameOutcome(change, *conflictingCurrent)) continue;

        try {
            applyChange(merged, change);
            result.applied.push_back(change.selector);
        } catch (const std::exception& error) {
            result.errors.push_back({change.selector, "patch_error", error.what()});
            result.project = current;
            result.applied.clear();
            return result;
        }
    }

    try {
        Project applied = divisi::fromJson(merged);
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

MergeResult reverse(const Project& current, const Project& before, const Project& after,
                    const MergeOptions& options) {
    return merge(after, current, before, options);
}

MergeResult forward(const Project& current, const Project& before, const Project& after,
                    const MergeOptions& options) {
    return merge(before, current, after, options);
}

} // namespace divisi::history
