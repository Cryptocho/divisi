#include "protocol_internal.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace divisi::protocol_detail {
[[nodiscard]] Json revisionJson(const RevisionInfo& revision);
[[nodiscard]] Json findSnapshot(const Project& project, const Json& params,
                                std::string_view branch, std::string_view revision);
[[nodiscard]] Json inspectSnapshot(const Project& project, const Json& params,
                                   std::string_view branch, std::string_view revision);
} // namespace divisi::protocol_detail

namespace divisi {
bool Session::Impl::dispatchHistory(const DispatchRequest& request, nlohmann::json& response) {
    using namespace protocol_detail;
    const auto& id = request.id;
    const auto method = request.method;
    const auto& params = request.params;
    const auto& client = request.client;
    if (method == "history") {
        const auto branch = requestedBranch(request, "branch");
        if (!canRead(client, branch)) domainFault("PERMISSION_DENIED", "client cannot read this branch history");
        const auto offset = sizeParam(params, "offset", 0, 100'000);
        const auto limit = sizeParam(params, "limit", 100, 1000);
        std::vector<RevisionInfo> revisions;
        auto current = repository->head(branch).headRevision;
        const auto needed = offset + limit + 1;
        while (!current.empty() && revisions.size() < needed) {
            const auto revision = repository->revision(current);
            revisions.push_back(revision);
            current = revision.parents.empty() ? std::string{} : revision.parents.front();
        }
        Json items = Json::array();
        const auto begin = std::min(offset, revisions.size());
        const auto end = std::min(revisions.size(), begin + limit);
        for (std::size_t i = begin; i < end; ++i) items.push_back(revisionJson(revisions[i]));
        response = successResponse(id, {
            {"branch", branch}, {"offset", offset}, {"total_returned", end - begin},
            {"has_more", revisions.size() > end}, {"revisions", std::move(items)},
        });
    } else if (method == "inspect") {
        const auto chosen = chooseSnapshot(request, params);
        const auto object = stringParam(params, "object", false, "summary");
        Json result;
        if (object == "tap" || object == "taps") {
            const auto context = requireLiveTapContext(request, chosen);
            const auto descriptors = options.liveInspector->live_probe_descriptors();
            if (descriptors.size() > 16'384) domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
            result = inspectLiveTapDescriptors(context, descriptors, params,
                                               chosen.branch, chosen.revision);
        } else {
            result = inspectSnapshot(chosen.project, params, chosen.branch, chosen.revision);
        }
        if (chosen.preview) {
            result["preview"] = true;
            result["base_revision"] = chosen.baseRevision;
            result["transaction_id"] = chosen.transactionId;
        }
        response = successResponse(id, std::move(result));
    } else if (method == "find") {
        const auto chosen = chooseSnapshot(request, params);
        const auto entity = stringParam(params, "entity", false, {});
        Json result;
        if (entity == "tap" || entity == "taps" || entity == "probe") {
            const auto context = requireLiveTapContext(request, chosen);
            const auto descriptors = options.liveInspector->live_probe_descriptors();
            if (descriptors.size() > 16'384) domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
            result = findLiveTapDescriptors(context, descriptors, params,
                                            chosen.branch, chosen.revision);
        } else {
            result = findSnapshot(chosen.project, params, chosen.branch, chosen.revision);
        }
        if (chosen.preview) {
            result["preview"] = true;
            result["base_revision"] = chosen.baseRevision;
            result["transaction_id"] = chosen.transactionId;
        }
        response = successResponse(id, std::move(result));
    } else if (method == "branches") {
        Json entries = Json::array();
        for (const auto& branch : repository->branches()) {
            if (!canRead(client, branch.name)) continue;
            entries.push_back({
                {"name", branch.name}, {"head_revision", branch.headRevision},
                {"author", branch.author}, {"created_at_unix_ms", branch.createdAtUnixMs},
            });
        }
        response = successResponse(id, {{"branches", std::move(entries)}});
    } else if (method == "diff") {
        const auto branch = requestedBranch(request, "branch");
        const auto baseRevision = stringParam(params, "base_revision");
        const auto candidateRevision = stringParam(params, "candidate_revision");
        if (!canRead(client, branch)) domainFault("PERMISSION_DENIED", "client cannot read this branch");
        if (!canReadRevisionFromBranch(client, branch, baseRevision) ||
            !canReadRevisionFromBranch(client, branch, candidateRevision)) {
            domainFault("PERMISSION_DENIED", "client cannot read one of the diff revisions");
        }
        const auto offset = sizeParam(params, "offset", 0, 1'000'000);
        const auto limit = sizeParam(params, "limit", 100, 1000);
        const auto before = repository->loadRevision(baseRevision);
        const auto after = repository->loadRevision(candidateRevision);
        const auto page = history::diffPage(before, after, offset, limit);
        Json changes = Json::array();
        for (const auto& change : page.changes) {
            changes.push_back({
                {"selector", history::selectorToJson(change.selector)},
                {"before", change.before ? *change.before : Json(nullptr)},
                {"after", change.after ? *change.after : Json(nullptr)},
            });
        }
        response = successResponse(id, {
            {"branch", branch}, {"base_revision", baseRevision},
            {"candidate_revision", candidateRevision}, {"offset", page.offset},
            {"total", page.total}, {"has_more", page.hasMore()}, {"changes", std::move(changes)},
        });
    } else if (method == "undo" || method == "redo") {
        const auto branch = requestedBranch(request, "branch");
        const bool isRedo = method == "redo";
        auto result = undoOrRedo(client, branch, isRedo);
        if (!result.ok) domainFault(result.code, result.message,
            {{"branch", result.branch}, {"revision", result.revisionId}});
        response = successResponse(id, {{"branch", result.branch}, {"revision", result.revisionId}});
    } else {
        return false;
    }
    return true;
}
} // namespace divisi

namespace divisi::protocol_detail {
[[nodiscard]] Json revisionJson(const RevisionInfo& revision) {
    return {
        {"revision", revision.id},
        {"parents", revision.parents},
        {"branch", revision.branch},
        {"author", revision.author},
        {"label", revision.label},
        {"created_at_unix_ms", revision.createdAtUnixMs},
    };
}

[[nodiscard]] std::string objectArrayKey(std::string_view object) {
    if (object == "track" || object == "tracks") return "tracks";
    if (object == "device" || object == "devices") return "devices";
    if (object == "pattern" || object == "patterns") return "patterns";
    if (object == "clip" || object == "clips") return "clips";
    if (object == "automation" || object == "automation_lane") return "automation";
    if (object == "modulation" || object == "modulations") return "modulations";
    if (object == "asset" || object == "assets") return "assets";
    if (object == "output" || object == "outputs") return "outputs";
    if (object == "tempo" || object == "tempo_point") return "tempo_map";
    if (object == "time_signature" || object == "time_signature_point") return "time_signature_map";
    return {};
}

[[nodiscard]] Json selectFields(const Json& value, const Json& fields) {
    if (!fields.is_array() || !value.is_object()) paramsFault("fields must be an array of field names");
    Json selected = Json::object();
    for (const auto& field : fields) {
        if (!field.is_string()) paramsFault("each requested field must be a string");
        const auto name = field.get<std::string>();
        if (value.contains(name)) selected[name] = value.at(name);
    }
    return selected;
}
[[nodiscard]] Json objectById(const Json& array, std::string_view id) {
    if (!array.is_array()) return nullptr;
    const auto found = std::find_if(array.begin(), array.end(), [&](const Json& item) {
        return item.is_object() && item.value("id", std::string{}) == std::string(id);
    });
    return found == array.end() ? Json(nullptr) : *found;
}

[[nodiscard]] Json selectorObject(const Json& root, const history::ChangeSelector& selector) {
    using history::ChangeEntity;
    if (selector.entity == ChangeEntity::project) return root;
    if (selector.entity == ChangeEntity::tempoPoint ||
        selector.entity == ChangeEntity::timeSignaturePoint) {
        const auto key = selector.entity == ChangeEntity::tempoPoint ? "tempo_map" : "time_signature_map";
        for (const auto& item : root.value(key, Json::array())) {
            if (!item.is_object() || !item.contains("at")) continue;
            const auto& at = item.at("at");
            if (at.is_object() && at.contains("numerator") && at.contains("denominator") &&
                MusicalTime{at.at("numerator").get<std::int64_t>(),
                            at.at("denominator").get<std::int64_t>()}.toString() == selector.id) {
                return item;
            }
        }
        return nullptr;
    }
    const auto object = [&](std::string_view key) {
        return objectById(root.value(std::string(key), Json::array()), selector.id);
    };
    switch (selector.entity) {
    case ChangeEntity::track: return object("tracks");
    case ChangeEntity::device: {
        auto result = object("devices");
        if (result.is_object() && selector.field == "parameters" && !selector.key.empty()) {
            return result.value("parameters", Json::object()).value(selector.key, Json(nullptr));
        }
        return result;
    }
    case ChangeEntity::pattern: return object("patterns");
    case ChangeEntity::clip: return object("clips");
    case ChangeEntity::automation: return object("automation");
    case ChangeEntity::modulation: return object("modulations");
    case ChangeEntity::asset: return object("assets");
    case ChangeEntity::output: return object("outputs");
    case ChangeEntity::send: {
        auto track = objectById(root.value("tracks", Json::array()), selector.parentId);
        return track.is_object() ? objectById(track.value("sends", Json::array()), selector.id) : Json(nullptr);
    }
    case ChangeEntity::note: {
        auto pattern = objectById(root.value("patterns", Json::array()), selector.parentId);
        return pattern.is_object() ? objectById(pattern.value("notes", Json::array()), selector.id) : Json(nullptr);
    }
    case ChangeEntity::pad: {
        auto device = objectById(root.value("devices", Json::array()), selector.parentId);
        return device.is_object() ? objectById(device.value("pads", Json::array()), selector.id) : Json(nullptr);
    }
    default: return nullptr;
    }
}

[[nodiscard]] std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

[[nodiscard]] Json findSnapshot(const Project& project, const Json& params,
                                std::string_view branch, std::string_view revision) {
    const auto query = stringParam(params, "query", false, {});
    if (query.size() > 256) paramsFault("query exceeds 256 characters");
    auto entityFilter = stringParam(params, "entity", false, {});
    if (entityFilter == "notes" || entityFilter == "sends" || entityFilter == "pads") {
        entityFilter.pop_back();
    } else if (entityFilter == "tracks" || entityFilter == "devices" ||
               entityFilter == "patterns" || entityFilter == "clips" ||
               entityFilter == "assets" || entityFilter == "outputs" ||
               entityFilter == "modulations") {
        entityFilter.pop_back();
    } else if (entityFilter == "automation_lanes" || entityFilter == "automation_lane") {
        entityFilter = "automation";
    }
    if (entityFilter == "tempo") entityFilter = "tempo_point";
    if (entityFilter == "time_signature") entityFilter = "time_signature_point";
    const auto queryLower = lowerAscii(query);
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    const auto root = toJson(project);
    std::size_t total = 0;
    Json page = Json::array();
    const auto appendMatch = [&](Json match) {
        if (total >= offset && page.size() < limit) page.push_back(std::move(match));
        ++total;
    };
    const auto add = [&](history::ChangeEntity entity, std::string id, std::string parent,
                         const Json& object, const std::string& displayEntity = {}) {
        std::string name = object.value("name", std::string{});
        if (name.empty()) name = object.value("label", std::string{});
        if (name.empty()) name = object.value("key", std::string{});
        const auto kind = object.value("kind", std::string{});
        const auto entityName = displayEntity.empty() ? history::entityName(entity) : displayEntity;
        if (!entityFilter.empty() && entityFilter != entityName) return;
        if (!queryLower.empty() &&
            lowerAscii(id + " " + name + " " + kind).find(queryLower) == std::string::npos) return;
        history::ChangeSelector selector;
        selector.entity = entity;
        selector.id = std::move(id);
        selector.parentId = std::move(parent);
        appendMatch({{"selector", history::selectorToJson(selector)},
                     {"entity", entityName}, {"id", selector.id},
                     {"name", name}, {"kind", kind}});
    };
    const auto addArray = [&](std::string_view key, history::ChangeEntity entity) {
        for (const auto& item : root.value(std::string(key), Json::array())) {
            add(entity, item.value("id", std::string{}), {}, item);
        }
    };
    addArray("tracks", history::ChangeEntity::track);
    addArray("devices", history::ChangeEntity::device);
    addArray("patterns", history::ChangeEntity::pattern);
    addArray("clips", history::ChangeEntity::clip);
    addArray("automation", history::ChangeEntity::automation);
    addArray("modulations", history::ChangeEntity::modulation);
    addArray("assets", history::ChangeEntity::asset);
    addArray("outputs", history::ChangeEntity::output);
    for (const auto& device : root.value("devices", Json::array())) {
        const auto deviceId = device.value("id", std::string{});
        for (const auto& pad : device.value("pads", Json::array())) {
            add(history::ChangeEntity::pad, pad.value("id", std::string{}), deviceId, pad);
        }
        const auto parameters = device.value("parameters", Json::object());
        for (auto it = parameters.begin(); it != parameters.end(); ++it) {
            history::ChangeSelector selector{history::ChangeEntity::device, deviceId,
                                               "parameters", it.key(), {}, {}, {}};
            const auto& name = it.key();
            if ((entityFilter.empty() || entityFilter == "parameter") &&
                (queryLower.empty() || lowerAscii(deviceId + " " + name + " " +
                    device.value("kind", std::string{})).find(queryLower) != std::string::npos)) {
                appendMatch({{"selector", history::selectorToJson(selector)},
                             {"entity", "parameter"}, {"id", deviceId + "/" + name},
                             {"name", name}, {"kind", device.value("kind", std::string{})}});
        }
    }
    }
    for (const auto& track : root.value("tracks", Json::array())) {
        const auto trackId = track.value("id", std::string{});
        for (const auto& send : track.value("sends", Json::array())) {
            add(history::ChangeEntity::send, send.value("id", std::string{}), trackId, send);
        }
    }
    for (const auto& pattern : root.value("patterns", Json::array())) {
        const auto patternId = pattern.value("id", std::string{});
        for (const auto& note : pattern.value("notes", Json::array())) {
            add(history::ChangeEntity::note, note.value("id", std::string{}), patternId, note);
        }
    }
    for (const auto& point : root.value("tempo_map", Json::array())) {
        const auto& at = point.at("at");
        const auto time = MusicalTime{at.at("numerator").get<std::int64_t>(),
                                      at.at("denominator").get<std::int64_t>()}.toString();
        add(history::ChangeEntity::tempoPoint, time, {}, point);
    }
    for (const auto& point : root.value("time_signature_map", Json::array())) {
        const auto& at = point.at("at");
        const auto time = MusicalTime{at.at("numerator").get<std::int64_t>(),
                                      at.at("denominator").get<std::int64_t>()}.toString();
        add(history::ChangeEntity::timeSignaturePoint, time, {}, point);
    }
    return {{"branch", branch}, {"revision", revision}, {"query", query},
            {"entity", entityFilter}, {"offset", offset}, {"total", total},
            {"has_more", total > offset + page.size()}, {"matches", std::move(page)}};
}

[[nodiscard]] Json inspectSnapshot(const Project& project, const Json& params,
                                  std::string_view branch, std::string_view revision) {
    const auto object = stringParam(params, "object", false, "summary");
    const auto id = stringParam(params, "id", false, {});
    const auto projectJson = toJson(project);
    Json data;
    std::size_t offset = sizeParam(params, "offset", 0, 1'000'000);
    std::size_t limit = sizeParam(params, "limit", 100, 1000);
    std::size_t total = 1;
    bool hasMore = false;
    if (object == "summary") {
        data = {
            {"id", project.id}, {"name", project.name},
            {"schema_version", snapshotSchemaVersion(project)},
            {"sample_rate", project.sampleRate}, {"revision", project.revisionId},
            {"tracks", project.tracks.size()}, {"devices", project.devices.size()},
            {"patterns", project.patterns.size()}, {"clips", project.clips.size()},
            {"automation", project.automation.size()}, {"modulations", project.modulations.size()},
            {"assets", project.assets.size()},
        };
    } else if (object == "project") {
        data = projectJson;
    } else if (object == "selection") {
        const auto selectors = params.find("selectors");
        if (selectors == params.end() || !selectors->is_array()) {
            paramsFault("inspect selection requires a selectors array");
        }
        if (selectors->size() > 1000) paramsFault("inspect selection exceeds 1000 selectors");
        total = selectors->size();
        const auto begin = std::min(offset, total);
        const auto end = std::min(total, begin + limit);
        data = Json::array();
        for (std::size_t i = begin; i < end; ++i) {
            if (!selectors->at(i).is_object()) paramsFault("each History selector must be an object");
            history::ChangeSelector selector;
            try {
                selector = history::selectorFromJson(selectors->at(i));
            } catch (...) {
                paramsFault("invalid History selector");
            }
            data.push_back({{"selector", history::selectorToJson(selector)},
                            {"object", selectorObject(projectJson, selector)}});
        }
        hasMore = end < total;
    } else if (object == "note" || object == "notes") {
        Json notes = Json::array();
        for (const auto& pattern : projectJson.at("patterns")) {
            for (const auto& note : pattern.value("notes", Json::array())) {
                if (id.empty() || note.value("id", std::string{}) == id) notes.push_back(note);
            }
        }
        total = notes.size();
        if (!id.empty()) {
            data = notes.empty() ? Json(nullptr) : notes.front();
        } else {
            const auto begin = std::min(offset, notes.size());
            const auto end = std::min(notes.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(notes[i]);
            hasMore = end < total;
        }
    } else if (object == "send" || object == "sends") {
        Json sends = Json::array();
        for (const auto& track : projectJson.at("tracks")) {
            for (const auto& send : track.value("sends", Json::array())) {
                if (id.empty() || send.value("id", std::string{}) == id) sends.push_back(send);
            }
        }
        total = sends.size();
        if (!id.empty()) data = sends.empty() ? Json(nullptr) : sends.front();
        else {
            const auto begin = std::min(offset, sends.size());
            const auto end = std::min(sends.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(sends[i]);
            hasMore = end < total;
        }
    } else {
        const auto arrayKey = objectArrayKey(object);
        if (arrayKey.empty() || !projectJson.contains(arrayKey) || !projectJson.at(arrayKey).is_array()) {
            paramsFault("unknown inspect object '" + object + "'");
        }
        const auto& values = projectJson.at(arrayKey);
        Json matches = Json::array();
        for (const auto& value : values) {
            if (id.empty() || value.value("id", std::string{}) == id) matches.push_back(value);
        }
        total = matches.size();
        if (!id.empty()) {
            data = matches.empty() ? Json(nullptr) : matches.front();
        } else {
            const auto begin = std::min(offset, matches.size());
            const auto end = std::min(matches.size(), begin + limit);
            data = Json::array();
            for (std::size_t i = begin; i < end; ++i) data.push_back(matches[i]);
            hasMore = end < total;
        }
    }
    if (params.contains("fields")) {
        if (data.is_array()) {
            Json selected = Json::array();
            for (auto item : data) {
                if (object == "selection" && item.is_object() && item.contains("object") &&
                    item.at("object").is_object()) {
                    item["object"] = selectFields(item.at("object"), params.at("fields"));
                    selected.push_back(std::move(item));
                } else {
                    selected.push_back(selectFields(item, params.at("fields")));
                }
            }
            data = std::move(selected);
        } else if (data.is_object()) {
            data = selectFields(data, params.at("fields"));
        }
    }
    return {
        {"branch", branch}, {"revision", revision}, {"object", object}, {"data", std::move(data)},
        {"offset", offset}, {"total", total}, {"has_more", hasMore},
    };
}

} // namespace divisi::protocol_detail
