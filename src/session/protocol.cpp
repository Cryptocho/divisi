#include "session_internal.hpp"

#include <divisi/commands.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace divisi {
namespace {

using Json = nlohmann::json;

struct RpcFault final : std::runtime_error {
    int rpcCode;
    std::string domainCode;
    Json data;

    RpcFault(int jsonRpcCode, const std::string& message, std::string code = {}, Json details = Json::object())
        : std::runtime_error(message), rpcCode(jsonRpcCode),
          domainCode(std::move(code)), data(std::move(details)) {}
};

[[noreturn]] void paramsFault(const std::string& message) {
    throw RpcFault(-32602, message);
}

[[noreturn]] void domainFault(std::string code, const std::string& message,
                              Json data = Json::object()) {
    throw RpcFault(-32000, message, std::move(code), std::move(data));
}

[[nodiscard]] Json errorResponse(const Json& id, const RpcFault& fault) {
    Json error{{"code", fault.rpcCode}, {"message", fault.what()}};
    if (!fault.domainCode.empty() || !fault.data.empty()) {
        Json data = fault.data.is_object() ? fault.data : Json{{"details", fault.data}};
        if (!fault.domainCode.empty()) data["code"] = fault.domainCode;
        error["data"] = std::move(data);
    }
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}};
}

[[nodiscard]] Json successResponse(const Json& id, Json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

[[nodiscard]] std::string stringParam(const Json& params, std::string_view key,
                                      bool required = true, std::string fallback = {}) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) {
        if (required) paramsFault("missing required string parameter '" + std::string(key) + "'");
        return fallback;
    }
    if (!it->is_string()) paramsFault("parameter '" + std::string(key) + "' must be a string");
    const auto value = it->get<std::string>();
    if (required && value.empty()) paramsFault("parameter '" + std::string(key) + "' must not be empty");
    return value;
}

[[nodiscard]] std::size_t sizeParam(const Json& params, std::string_view key,
                                    std::size_t fallback, std::size_t maximum) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) return fallback;
    if (!it->is_number_unsigned() && !it->is_number_integer()) {
        paramsFault("parameter '" + std::string(key) + "' must be a non-negative integer");
    }
    if (it->is_number_integer() && it->get<std::int64_t>() < 0) {
        paramsFault("parameter '" + std::string(key) + "' must be non-negative");
    }
    const auto value = it->get<std::uint64_t>();
    if (value > maximum) paramsFault("parameter '" + std::string(key) + "' exceeds the supported limit");
    return static_cast<std::size_t>(value);
}

[[nodiscard]] bool boolParam(const Json& params, std::string_view key, bool fallback) {
    const auto it = params.find(std::string(key));
    if (it == params.end()) return fallback;
    if (!it->is_boolean()) paramsFault("parameter '" + std::string(key) + "' must be a boolean");
    return it->get<bool>();
}

[[nodiscard]] Json requireParams(const Json& request) {
    const auto it = request.find("params");
    if (it == request.end()) return Json::object();
    if (!it->is_object()) paramsFault("params must be a JSON object");
    return *it;
}

[[nodiscard]] Json changeArray(const std::vector<history::Change>& changes) {
    Json result = Json::array();
    for (const auto& change : changes) result.push_back(history::changeToJson(change));
    return result;
}

[[nodiscard]] std::vector<std::string> affectedTracks(const Project& before,
                                                       const Project& after,
                                                       const std::vector<history::Change>& changes) {
    std::set<std::string, std::less<>> affected;
    const auto addProject = [&](const Project& project, const history::ChangeSelector& selector) {
        using history::ChangeEntity;
        const auto addPattern = [&](std::string_view patternId) {
            for (const auto& clip : project.clips) {
                if (clip.patternId == patternId) affected.insert(clip.trackId);
            }
        };
        switch (selector.entity) {
        case ChangeEntity::track:
            if (findTrack(project, selector.id)) affected.insert(selector.id);
            break;
        case ChangeEntity::device:
            for (const auto& track : project.tracks) {
                if (std::find(track.deviceIds.begin(), track.deviceIds.end(), selector.id) != track.deviceIds.end()) {
                    affected.insert(track.id);
                }
            }
            break;
        case ChangeEntity::clip:
            if (const auto* clip = findClip(project, selector.id)) affected.insert(clip->trackId);
            break;
        case ChangeEntity::pattern:
            addPattern(selector.id);
            break;
        case ChangeEntity::note:
            if (!selector.parentId.empty()) addPattern(selector.parentId);
            break;
        case ChangeEntity::automation:
            for (const auto& automation : project.automation) {
                if (automation.id == selector.id) {
                    for (const auto& track : project.tracks) {
                        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), automation.target.deviceId) != track.deviceIds.end()) {
                            affected.insert(track.id);
                        }
                    }
                }
            }
            break;
        case ChangeEntity::modulation:
            for (const auto& modulation : project.modulations) {
                if (modulation.id == selector.id) {
                    for (const auto& track : project.tracks) {
                        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), modulation.target.deviceId) != track.deviceIds.end()) {
                            affected.insert(track.id);
                        }
                    }
                }
            }
            break;
        case ChangeEntity::send:
            for (const auto& track : project.tracks) {
                for (const auto& send : track.sends) if (send.id == selector.id) affected.insert(track.id);
            }
            break;
        default:
            break;
        }
    };
    for (const auto& change : changes) {
        addProject(before, change.selector);
        addProject(after, change.selector);
    }
    return {affected.begin(), affected.end()};
}

[[nodiscard]] Json stringArray(const std::vector<std::string>& values) {
    return Json(values);
}

[[nodiscard]] Json serializeAffected(const Project& before, const Project& after,
                                     const std::vector<history::Change>& changes) {
    return stringArray(affectedTracks(before, after, changes));
}

[[nodiscard]] bool hasMutationKey(std::string_view method) {
    return method == "branch" || method == "edit" || method == "commit" ||
           method == "merge" || method == "rewind" || method == "undo" || method == "redo";
}

[[nodiscard]] bool revisionAncestor(Repository& repository, std::string_view descendant,
                                    std::string_view candidateAncestor) {
    std::vector<std::string> pending{std::string(descendant)};
    std::set<std::string, std::less<>> visited;
    while (!pending.empty()) {
        auto current = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (current == candidateAncestor) return true;
        try {
            const auto revision = repository.revision(current);
            pending.insert(pending.end(), revision.parents.begin(), revision.parents.end());
        } catch (...) {
            // Invalid parent edges are ignored; no unrelated revision becomes an ancestor.
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::string> commonAncestor(Repository& repository,
                                                         std::string_view first,
                                                         std::string_view second) {
    const auto distances = [&](std::string_view start) {
        std::map<std::string, std::size_t, std::less<>> result;
        std::vector<std::pair<std::string, std::size_t>> pending{{std::string(start), 0}};
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto [current, distance] = pending[i];
            const auto known = result.find(current);
            if (known != result.end() && known->second <= distance) continue;
            result[current] = distance;
            try {
                const auto info = repository.revision(current);
                for (const auto& parent : info.parents) pending.emplace_back(parent, distance + 1);
            } catch (...) {
                // Broken ancestry cannot be selected as a merge base.
            }
        }
        return result;
    };
    const auto left = distances(first);
    const auto right = distances(second);
    std::optional<std::string> best;
    std::size_t bestDistance = std::numeric_limits<std::size_t>::max();
    std::int64_t bestTime = std::numeric_limits<std::int64_t>::min();
    for (const auto& [revisionId, leftDistance] : left) {
        const auto found = right.find(revisionId);
        if (found == right.end()) continue;
        const auto total = leftDistance + found->second;
        std::int64_t created = 0;
        try { created = repository.revision(revisionId).createdAtUnixMs; } catch (...) {}
        if (total < bestDistance || (total == bestDistance && created > bestTime)) {
            best = revisionId;
            bestDistance = total;
            bestTime = created;
        }
    }
    return best;
}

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
            {"id", project.id}, {"name", project.name}, {"schema_version", project.schemaVersion},
            {"sample_rate", project.sampleRate}, {"revision", project.revisionId},
            {"tracks", project.tracks.size()}, {"devices", project.devices.size()},
            {"patterns", project.patterns.size()}, {"clips", project.clips.size()},
            {"automation", project.automation.size()}, {"modulations", project.modulations.size()},
            {"assets", project.assets.size()},
        };
    } else if (object == "project") {
        data = projectJson;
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
            for (const auto& item : data) selected.push_back(selectFields(item, params.at("fields")));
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

[[nodiscard]] Json mergeFailureData(const history::MergeResult& merged) {
    Json data{{"conflicts", Json::array()}, {"errors", Json::array()}};
    for (const auto& conflict : merged.conflicts) {
        data["conflicts"].push_back({
            {"selector", history::selectorToJson(conflict.selector)},
            {"ancestor", conflict.ancestor ? *conflict.ancestor : Json(nullptr)},
            {"current", conflict.current ? *conflict.current : Json(nullptr)},
            {"candidate", conflict.candidate ? *conflict.candidate : Json(nullptr)},
            {"reason", conflict.reason},
        });
    }
    for (const auto& error : merged.errors) {
        data["errors"].push_back({
            {"selector", history::selectorToJson(error.selector)},
            {"code", error.code}, {"message", error.message},
        });
    }
    return data;
}

[[nodiscard]] std::vector<history::ChangeSelection> parseSelections(const Json& params) {
    std::vector<history::ChangeSelection> selections;
    const auto it = params.find("selections");
    if (it == params.end()) return selections;
    if (!it->is_array()) paramsFault("selections must be an array");
    for (const auto& item : *it) {
        if (!item.is_object()) paramsFault("each selection must be an object");
        const auto selectorIt = item.find("selector");
        if (selectorIt == item.end()) paramsFault("selection requires a selector object");
        const auto decision = stringParam(item, "decision");
        history::SelectionDecision parsed;
        if (decision == "takeCandidate") parsed = history::SelectionDecision::takeCandidate;
        else if (decision == "keepCurrent") parsed = history::SelectionDecision::keepCurrent;
        else paramsFault("selection decision must be takeCandidate or keepCurrent");
        selections.push_back({history::selectorFromJson(*selectorIt), parsed});
    }
    return selections;
}

} // namespace

ClientContext ClientContext::trustedStudio() {
    ClientContext context;
    context.clientId = "studio";
    context.trustedUser = true;
    return context;
}

nlohmann::json Session::Impl::dispatch(const nlohmann::json& request,
                                      const ClientContext& client) {
    requireOwnerThread();
    Json id = nullptr;
    std::string method;
    Json params = Json::object();
    try {
        if (!request.is_object()) throw RpcFault(-32600, "JSON-RPC request must be an object");
        if (!request.contains("jsonrpc") || !request.at("jsonrpc").is_string() ||
            request.at("jsonrpc") != "2.0") {
            throw RpcFault(-32600, "jsonrpc must be '2.0'");
        }
        if (!request.contains("id") || request.at("id").is_object() ||
            request.at("id").is_array() || request.at("id").is_boolean()) {
            throw RpcFault(-32600, "request id must be a string, number, or null");
        }
        id = request.at("id");
        if (!request.contains("method") || !request.at("method").is_string()) {
            throw RpcFault(-32600, "method must be a string");
        }
        method = request.at("method").get<std::string>();
        params = requireParams(request);
        if (client.clientId.empty()) throw RpcFault(-32602, "client context requires a stable clientId");
    } catch (const RpcFault& error) {
        return errorResponse(id, error);
    } catch (const std::exception& error) {
        return errorResponse(id, RpcFault(-32600, error.what()));
    }

    const bool mutation = hasMutationKey(method);
    std::string key;
    std::pair<std::string, std::string> idempotencyKey;
    std::string fingerprint;
    if (mutation) {
        try {
            key = stringParam(params, "idempotency_key");
            idempotencyKey = {client.clientId, key};
            fingerprint = method + "\n" + params.dump();
            if (const auto existing = idempotency.find(idempotencyKey); existing != idempotency.end()) {
                if (existing->second.fingerprint != fingerprint) {
                    return errorResponse(id, RpcFault(-32000,
                        "idempotency key was already used with a different request",
                        "IDEMPOTENCY_KEY_REUSED"));
                }
                auto replay = existing->second.response;
                replay["id"] = id;
                return replay;
            }
        } catch (const RpcFault& error) {
            return errorResponse(id, error);
        }
    }
    const auto requestedBranch = [&](std::string_view key) {
        const auto name = stringParam(params, key, false, {});
        if (name.empty() && !client.trustedUser) {
            paramsFault("parameter '" + std::string(key) + "' is required for an untrusted client");
        }
        return resolveBranch(name, client);
    };

    Json response;
    try {
        if (method == "branch") {
            if (!permitted(client, Permission::createBranch)) {
                domainFault("PERMISSION_DENIED", "client cannot create a candidate branch");
            }
            const auto name = stringParam(params, "name");
            const bool isPrivate = boolParam(params, "private", true);
            if (!isPrivate && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "untrusted clients may create only private branches");
            }
            std::string fromRevision = stringParam(params, "from_revision", false, {});
            const auto sourceBranchParam = stringParam(params, "source_branch", false, {});
            if (fromRevision.empty()) {
                if (!sourceBranchParam.empty()) {
                    if (!canRead(client, sourceBranchParam)) {
                        domainFault("PERMISSION_DENIED", "client cannot read the source branch");
                    }
                    fromRevision = repository->head(sourceBranchParam).headRevision;
                } else if (client.trustedUser) {
                    fromRevision = repository->head(activeBranch).headRevision;
                } else {
                    paramsFault("from_revision or source_branch is required for an untrusted client");
                }
            }
            if (!canReadRevision(client, fromRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read the requested branch base");
            }
            const auto created = repository->createBranch(name, fromRevision, author(client));
            branchOwners[name] = isPrivate ? client.clientId : std::string{};
            queueEvent({SessionEventKind::branchChanged, client.clientId, name,
                        created.headRevision, {}, {}, 0, {}, {}});
            response = successResponse(id, {
                {"branch", created.name}, {"from_revision", fromRevision},
                {"head_revision", created.headRevision}, {"private", isPrivate},
            });
        } else if (method == "edit") {
            const auto branch = requestedBranch("branch");
            if (!canWrite(client, branch)) domainFault("PERMISSION_DENIED", "client cannot edit this branch");
            const auto baseRevision = stringParam(params, "base_revision");
            const auto head = repository->head(branch);
            if (head.headRevision != baseRevision) {
                domainFault("STALE_REVISION", "edit base does not match the current branch head",
                            {{"branch", branch}, {"current_head", head.headRevision},
                             {"base_revision", baseRevision}});
            }
            if (!params.contains("ops") || !params.at("ops").is_array()) paramsFault("ops must be a JSON array");
            const auto before = repository->loadRevision(baseRevision);
            const auto applied = applyOperations(before, params.at("ops"));
            if (!applied.ok()) {
                Json issues = Json::array();
                std::string domainCode = "INVALID_EDIT";
                for (const auto& issue : applied.issues) {
                    issues.push_back({
                        {"path", issue.path}, {"code", issue.code}, {"message", issue.message},
                        {"op_index", issue.opIndex ? Json(*issue.opIndex) : Json(nullptr)},
                    });
                    if (issue.code == "capability_missing") domainCode = "CAPABILITY_MISSING";
                }
                domainFault(domainCode, "operation batch was rejected without changing the project",
                            {{"issues", std::move(issues)}});
            }
            auto candidate = *applied.candidate;
            if (const auto compileError = compile(candidate)) {
                const bool unresolved = compileError->find("asset loading failed") != std::string::npos;
                domainFault(unresolved ? "UNRESOLVED_DEPENDENCY" : "INVALID_EDIT",
                            "candidate failed engine compilation: " + *compileError,
                            {{"base_revision", baseRevision}});
            }
            std::vector<std::pair<std::string, std::uint64_t>> capturedGenerations;
            for (const auto& operation : params.at("ops")) {
                if (!operation.is_object() || operation.value("op", std::string{}) != "parameter.set") continue;
                if (!operation.contains("target") || !operation.at("target").is_string()) continue;
                ParameterAddress target;
                try { target = parseParameterAddress(operation.at("target").get<std::string>()); }
                catch (const std::exception& error) { paramsFault(error.what()); }
                const auto address = formatParameterAddress(target);
                for (const auto& [gestureId, gesture] : gestures) {
                    (void)gestureId;
                    if (gesture.branch == branch && gesture.target == target) {
                        domainFault("HUMAN_OVERRIDE", "target is currently controlled by a human gesture",
                                    {{"target", address}, {"generation", gesture.generation}});
                    }
                }
                const auto captured = generationFor(branch, target);
                capturedGenerations.emplace_back(captured.first, captured.second);
            }
            const auto label = stringParam(params, "label", false, "Agent edit");
            const auto idValue = newId("tx");
            auto changes = history::diff(before, candidate);
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(before, candidate, changes);
            StagedTransaction staged;
            staged.id = idValue;
            staged.clientId = client.clientId;
            staged.branch = branch;
            staged.baseRevision = baseRevision;
            staged.label = label;
            staged.before = before;
            staged.candidate = std::move(candidate);
            staged.generations = std::move(capturedGenerations);
            staged.changes = changedJson;
            transactions.emplace(idValue, std::move(staged));
            response = successResponse(id, {
                {"transaction_id", idValue}, {"branch", branch}, {"base_revision", baseRevision},
                {"changes", changedJson}, {"affected_tracks", tracks}, {"warnings", Json::array()},
            });
        } else if (method == "commit") {
            const auto branch = requestedBranch("branch");
            if (!canWrite(client, branch)) domainFault("PERMISSION_DENIED", "client cannot commit to this branch");
            const auto transactionId = stringParam(params, "transaction_id");
            const auto expectedHead = stringParam(params, "expected_head");
            const auto transactionIt = transactions.find(transactionId);
            if (transactionIt == transactions.end()) domainFault("NOT_FOUND", "staged transaction does not exist");
            const auto& staged = transactionIt->second;
            if (staged.clientId != client.clientId && !client.trustedUser) {
                domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
            }
            if (staged.branch != branch) paramsFault("transaction branch does not match request branch");
            const auto head = repository->head(branch);
            if (expectedHead != head.headRevision || staged.baseRevision != expectedHead) {
                domainFault("STALE_REVISION", "branch head changed since the edit was staged",
                            {{"branch", branch}, {"current_head", head.headRevision},
                             {"expected_head", expectedHead}, {"base_revision", staged.baseRevision}});
            }
            std::string conflictTarget;
            if (!generationsMatch(staged, &conflictTarget)) {
                std::uint64_t generation = 0;
                const auto found = generations.find({branch, conflictTarget});
                if (found != generations.end()) generation = found->second;
                domainFault("HUMAN_OVERRIDE", "a human gesture superseded this staged parameter edit",
                            {{"targets", Json::array({{{"target", conflictTarget}, {"generation", generation}}})}});
            }
            auto candidate = staged.candidate;
            auto before = staged.before;
            const auto changes = history::diff(before, candidate);
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(before, candidate, changes);
            auto result = commitCandidate(client, branch, expectedHead, std::move(candidate),
                                          before, staged.label);
            if (!result.ok) {
                Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
                if (!result.target.empty()) {
                    data["targets"] = Json::array({{{"target", result.target}, {"generation", result.generation}}});
                }
                domainFault(result.code.empty() ? "INVALID_EDIT" : result.code,
                            result.message, std::move(data));
            }
            transactions.erase(transactionIt);
            response = successResponse(id, {
                {"transaction_id", transactionId}, {"branch", branch},
                {"revision", result.revisionId}, {"changes", changedJson},
                {"affected_tracks", tracks}, {"warnings", Json::array()},
            });
        } else if (method == "merge") {
            const auto sourceBranch = stringParam(params, "source_branch");
            const auto sourceRevision = stringParam(params, "source_revision");
            const auto targetBranch = requestedBranch("target_branch");
            if (!canRead(client, sourceBranch) || !canRead(client, targetBranch)) {
                domainFault("PERMISSION_DENIED", "client cannot read one of the merge branches");
            }
            if (!canMerge(client, targetBranch)) domainFault("PERMISSION_DENIED", "client cannot merge into the target branch");
            if (!canReadRevision(client, sourceRevision) ||
                !revisionAncestor(*repository, repository->head(sourceBranch).headRevision, sourceRevision)) {
                domainFault("PERMISSION_DENIED", "source_revision is not visible on the selected source branch");
            }
            const auto expectedHead = stringParam(params, "expected_head");
            const auto targetHead = repository->head(targetBranch).headRevision;
            if (expectedHead != targetHead) {
                domainFault("STALE_REVISION", "target branch head changed before merge",
                            {{"branch", targetBranch}, {"current_head", targetHead},
                             {"expected_head", expectedHead}});
            }
            auto baseRevision = stringParam(params, "base_revision", false, {});
            if (baseRevision.empty()) {
                const auto ancestor = commonAncestor(*repository, targetHead, sourceRevision);
                if (!ancestor) domainFault("CONFLICT", "branches have no common ancestor");
                baseRevision = *ancestor;
            } else if (!revisionAncestor(*repository, targetHead, baseRevision) ||
                       !revisionAncestor(*repository, sourceRevision, baseRevision)) {
                paramsFault("base_revision must be a common ancestor of target and source revisions");
            }
            if (!canReadRevision(client, baseRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read the merge base");
            }
            const auto base = repository->loadRevision(baseRevision);
            const auto current = repository->loadRevision(targetHead);
            const auto candidate = repository->loadRevision(sourceRevision);
            const auto selections = parseSelections(params);
            auto merged = selections.empty()
                ? history::merge(base, current, candidate)
                : history::selectiveMerge(base, current, candidate, selections);
            if (!merged.ok()) {
                domainFault("CONFLICT", "merge has unresolved conflicts or dependencies",
                            mergeFailureData(merged));
            }
            const auto changes = history::diff(current, merged.project);
            const auto changedJson = changeArray(changes);
            const auto tracks = serializeAffected(current, merged.project, changes);
            auto result = commitCandidate(client, targetBranch, expectedHead,
                                          std::move(merged.project), current,
                                          stringParam(params, "label", false, "Merge " + sourceBranch),
                                          {sourceRevision}, true, true);
            if (!result.ok) {
                Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
                if (!result.target.empty()) {
                    data["targets"] = Json::array({{{"target", result.target}, {"generation", result.generation}}});
                }
                domainFault(result.code.empty() ? "INVALID_EDIT" : result.code,
                            result.message, std::move(data));
            }
            Json applied = Json::array();
            for (const auto& selector : merged.applied) applied.push_back(history::selectorToJson(selector));
            response = successResponse(id, {
                {"branch", targetBranch}, {"source_branch", sourceBranch},
                {"source_revision", sourceRevision}, {"base_revision", baseRevision},
                {"revision", result.revisionId}, {"changes", changedJson},
                {"applied", std::move(applied)}, {"affected_tracks", tracks},
            });
        } else if (method == "rewind") {
            if (!permitted(client, Permission::createBranch) ||
                !permitted(client, Permission::rewind)) {
                domainFault("PERMISSION_DENIED", "client cannot create a rewind branch");
            }
            const auto revision = stringParam(params, "revision");
            if (!canReadRevision(client, revision)) domainFault("PERMISSION_DENIED", "client cannot read the rewind revision");
            auto name = stringParam(params, "name", false, {});
            if (name.empty()) name = newId("rewind");
            const auto created = repository->createBranch(name, revision, author(client));
            branchOwners[name] = client.clientId;
            queueEvent({SessionEventKind::branchChanged, client.clientId, name,
                        created.headRevision, {}, {}, 0, {}, {}});
            response = successResponse(id, {
                {"branch", name}, {"revision", created.headRevision}, {"rewound_from", revision},
            });
        } else if (method == "history") {
            const auto branch = requestedBranch("branch");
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
            const auto branch = requestedBranch("branch");
            const auto revision = stringParam(params, "revision", false, {});
            if (!canRead(client, branch) ||
                (!revision.empty() && !canReadRevision(client, revision))) {
                domainFault("PERMISSION_DENIED", "client cannot read the requested branch or revision");
            }
            const auto project = loadAuthorized(client, branch, revision);
            response = successResponse(id, inspectSnapshot(project, params, branch,
                revision.empty() ? project.revisionId : revision));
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
            const auto branch = requestedBranch("branch");
            const auto baseRevision = stringParam(params, "base_revision");
            const auto candidateRevision = stringParam(params, "candidate_revision");
            if (!canRead(client, branch)) domainFault("PERMISSION_DENIED", "client cannot read this branch");
            if (!canReadRevision(client, baseRevision) || !canReadRevision(client, candidateRevision)) {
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
            const auto branch = requestedBranch("branch");
            const bool isRedo = method == "redo";
            auto result = undoOrRedo(client, branch, isRedo);
            if (!result.ok) domainFault(result.code, result.message,
                {{"branch", result.branch}, {"revision", result.revisionId}});
            response = successResponse(id, {{"branch", result.branch}, {"revision", result.revisionId}});
        } else if (method == "listen" || method == "observe" ||
                   method == "observation.status" || method == "observation.cancel" ||
                   method == "observation.get") {
            if (!permitted(client, Permission::observe)) domainFault("PERMISSION_DENIED", "client cannot request observations");
            if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
            nlohmann::json result;
            if (method == "observation.status" || method == "observation.cancel" ||
                method == "observation.get") {
                // Job controls are scoped by the provider's owner ID plus project identity/root,
                // not by a branch the caller must resubmit.
                Project jobScope;
                jobScope.id = repository->projectMetadata().projectId;
                result = options.observations->submit(method, params, jobScope, repository->root(), client);
            } else {
                const auto branch = requestedBranch("branch");
                const auto revision = stringParam(params, "revision", false, {});
                if (!canRead(client, branch) ||
                    (!revision.empty() && !canReadRevision(client, revision))) {
                    domainFault("PERMISSION_DENIED", "client cannot observe this branch or revision");
                }
                const auto snapshot = loadAuthorized(client, branch, revision);
                // The provider receives a detached authorized snapshot and root; it must not re-enter Session.
                result = options.observations->submit(method, params, snapshot, repository->root(), client);
            }
            response = successResponse(id, std::move(result));
        } else {
            return errorResponse(id, RpcFault(-32601, "method not found"));
        }
    } catch (const RpcFault& error) {
        response = errorResponse(id, error);
        if (!error.domainCode.empty()) {
            queueEvent({SessionEventKind::requestFailed, client.clientId, {}, {}, {}, {}, 0,
                        error.domainCode, error.what()});
        }
    } catch (const std::exception& error) {
        response = errorResponse(id, RpcFault(-32000, error.what(), "INTERNAL_ERROR"));
        queueEvent({SessionEventKind::requestFailed, client.clientId, {}, {}, {}, {}, 0,
                    "INTERNAL_ERROR", error.what()});
    } catch (...) {
        response = errorResponse(id, RpcFault(-32603, "unknown Session dispatch error"));
    }
    if (mutation) idempotency[idempotencyKey] = IdempotencyEntry{fingerprint, response};
    return response;
}

nlohmann::json Session::dispatch(const nlohmann::json& request,
                                 const ClientContext& client) {
    impl_->requireOwnerThread();
    auto response = impl_->dispatch(request, client);
    impl_->notifyPending();
    return response;
}

} // namespace divisi
