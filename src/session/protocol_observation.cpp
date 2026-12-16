#include "protocol_internal.hpp"

#include <divisi/authorized_jobs.hpp>

#include <algorithm>
#include <optional>
#include <span>

namespace divisi::protocol_detail {
[[nodiscard]] bool requestedMediaGranted(std::string_view method, const Json& params,
                                         const ClientContext& client);
} // namespace divisi::protocol_detail

namespace divisi {
bool Session::Impl::dispatchObservation(const DispatchRequest& request,
                                        nlohmann::json& response) {
    using namespace protocol_detail;
    const auto& id = request.id;
    const auto method = request.method;
    const auto& params = request.params;
    const auto& client = request.client;
    if (method == "compare") {
        if (!permitted(client, Permission::observe)) {
            domainFault("PERMISSION_DENIED", "client cannot compare project observations");
        }
        if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
        if (!requestedMediaGranted("compare", params, client)) {
            domainFault("PERMISSION_DENIED", "requested observation media or representation was not negotiated");
        }
        if (boolParam(params, "audition_group", false) && !client.trustedUser) {
            domainFault("PERMISSION_DENIED", "only trusted Studio can request an audition group");
        }
        const auto members = params.find("members");
        if (members == params.end() || !members->is_array() ||
            members->size() < 2 || members->size() > 3) {
            paramsFault("compare members must contain two or three snapshot references");
        }
        Json normalized = params;
        Json normalizedMembers = Json::array();
        std::vector<Project> snapshots;
        snapshots.reserve(members->size());
        std::optional<std::uint32_t> commonRate;
        for (const auto& member : *members) {
            if (!member.is_object()) paramsFault("each compare member must be an object");
            for (const auto key : {"member_id", "preview", "committed", "project", "project_json", "path"}) {
                if (member.contains(key)) paramsFault("compare member contains a server-owned or forbidden field");
            }
            const auto chosen = chooseSnapshot(request, member);
            if (commonRate && *commonRate != chosen.project.sampleRate) {
                paramsFault("compare members must use one common native sample rate");
            }
            commonRate = chosen.project.sampleRate;
            const auto memberId = newId("member");
            Json normalizedMember{{"member_id", memberId}, {"branch", chosen.branch},
                                  {"revision", chosen.revision}, {"preview", chosen.preview},
                                  {"committed", !chosen.preview}};
            if (chosen.preview) {
                normalizedMember["base_revision"] = chosen.baseRevision;
                normalizedMember["transaction_id"] = chosen.transactionId;
            }
            normalizedMembers.push_back(std::move(normalizedMember));
            snapshots.push_back(chosen.project);
        }
        normalized["members"] = std::move(normalizedMembers);
        auto result = options.observations->submitGroup(
            "compare", normalized,
            std::span<const Project>(snapshots.data(), snapshots.size()),
            repository->root(), client);
        response = successResponse(id, std::move(result));
    } else if (method == "render" || method == "execute") {
        if (!options.observations) domainFault("CAPABILITY_MISSING", "no authorized job provider is installed");
        const bool hasAuthority = client.jobAuthority && !client.jobAuthority->revoked();
        if (!hasAuthority) domainFault("PERMISSION_DENIED", "a current trusted job authority is required");
        if (method == "render") {
            if (!permitted(client, Permission::render) || !client.jobAuthority->exportAllowed()) {
                domainFault("PERMISSION_DENIED", "client lacks render permission or export grant");
            }
            const auto chosen = chooseSnapshot(request, params);
            if (chosen.preview) paramsFault("render requires a committed snapshot");
            Json normalized = params;
            normalized["branch"] = chosen.branch;
            normalized["revision"] = chosen.revision;
            auto result = options.observations->submit(
                method, normalized, chosen.project, repository->root(), client);
            response = successResponse(id, std::move(result));
        } else {
            if (!permitted(client, Permission::execute) || !client.jobAuthority->scriptAllowed()) {
                domainFault("PERMISSION_DENIED", "client lacks execute permission or script grant");
            }
            const auto branch = stringParam(params, "branch");
            if (!canWrite(client, branch)) {
                domainFault("PERMISSION_DENIED", "client cannot propose operations for this branch");
            }
            const auto baseRevision = stringParam(params, "base_revision");
            const auto currentHead = repository->head(branch).headRevision;
            if (baseRevision != currentHead) {
                domainFault("STALE_REVISION", "execute base_revision must pin the current branch head",
                            {{"branch", branch}, {"base_revision", baseRevision},
                             {"current_head", currentHead}});
            }
            const auto snapshot = repository->loadRevision(baseRevision);
            auto result = options.observations->submit(
                method, params, snapshot, repository->root(), client);
            response = successResponse(id, std::move(result));
        }
    } else if (method == "media.chunk") {
        if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
        const bool actionGrant = client.jobAuthority && !client.jobAuthority->revoked() &&
            ((permitted(client, Permission::render) && client.jobAuthority->exportAllowed()) ||
             (permitted(client, Permission::execute) && client.jobAuthority->scriptAllowed()));
        if (!permitted(client, Permission::observe) && !actionGrant) {
            domainFault("PERMISSION_DENIED", "client has no authorized media job scope");
        }
        if (!client.trustedUser &&
            (!client.inlineMediaAllowed ||
             (!client.audioMediaAllowed && !client.imageMediaAllowed))) {
            domainFault("PERMISSION_DENIED", "inline media delivery was not negotiated for this client");
        }
        Project jobScope;
        jobScope.id = repository->projectMetadata().projectId;
        auto result = options.observations->submit(
            method, params, jobScope, repository->root(), client);
        const auto providerError = result.is_object() ? result.find("error") : result.end();
        if (providerError != result.end() && providerError->is_object()) {
            const auto code = providerError->value("code", std::string{});
            if (!code.empty()) {
                std::string safeMessage;
                if (code == "NOT_FOUND" || code == "ARTIFACT_UNAVAILABLE") {
                    safeMessage = "media artifact is unavailable";
                } else if (code == "FORBIDDEN") {
                    safeMessage = "media artifact is not available to this client";
                } else if (code == "INVALID_PARAMS") {
                    safeMessage = "invalid media chunk request";
                } else if (code == "UNSUPPORTED_MEDIA") {
                    safeMessage = "media artifact format is not streamable";
                } else {
                    domainFault("MEDIA_CHUNK_FAILED", "media chunk request failed");
                }
                domainFault(code, safeMessage);
            }
        }
        response = successResponse(id, std::move(result));
    } else if (method == "listen" || method == "observe" || method == "analyze" ||
               method == "observation.status" || method == "observation.cancel" ||
               method == "observation.get") {
        const bool controls = method == "observation.status" ||
                              method == "observation.cancel" ||
                              method == "observation.get";
        const bool authorityControl = client.jobAuthority && !client.jobAuthority->revoked() &&
            ((permitted(client, Permission::render) && client.jobAuthority->exportAllowed()) ||
             (permitted(client, Permission::execute) && client.jobAuthority->scriptAllowed()));
        if (!permitted(client, Permission::observe) && !(controls && authorityControl)) {
            domainFault("PERMISSION_DENIED", "client cannot request or control this observation job");
        }
        if (!options.observations) domainFault("CAPABILITY_MISSING", "no observation job provider is installed");
        nlohmann::json result;
        if (controls) {
            // Owner + project/root scope is checked by the provider; no branch is resubmitted.
            Project jobScope;
            jobScope.id = repository->projectMetadata().projectId;
            result = options.observations->submit(method, params, jobScope, repository->root(), client);
        } else {
            if (!requestedMediaGranted(method, params, client)) {
                domainFault("PERMISSION_DENIED", "requested observation media or representation was not negotiated");
            }
            if (method == "analyze" && params.contains("transaction_id")) {
                paramsFault("analyze uses committed snapshots; use a compare preview member");
            }
            const auto chosen = chooseSnapshot(request, params);
            if (chosen.preview) paramsFault("offline analysis does not accept staged previews");
            Json normalized = params;
            normalized["branch"] = chosen.branch;
            normalized["revision"] = chosen.revision;
            // Provider receives only the exact detached authorized snapshot; it must not re-enter Session.
            result = options.observations->submit(
                method, normalized, chosen.project, repository->root(), client);
        }
        response = successResponse(id, std::move(result));
    } else {
        return false;
    }
    return true;
}
} // namespace divisi

namespace divisi::protocol_detail {
[[nodiscard]] bool containsString(const Json& object, std::string_view key,
                                  std::string_view value) {
    const auto field = object.find(std::string(key));
    if (field == object.end() || !field->is_array()) return false;
    return std::any_of(field->begin(), field->end(), [&](const Json& item) {
        return item.is_string() && item.get<std::string>() == value;
    });
}

[[nodiscard]] bool mediaDeliveryGranted(const ClientContext& client,
                                        std::string_view mimeType) noexcept {
    if (client.trustedUser) return true;
    const bool modality = mimeType == "audio/wav" ? client.audioMediaAllowed :
                         mimeType == "image/png" ? client.imageMediaAllowed : false;
    return modality && (client.inlineMediaAllowed || client.localFileRefsAllowed);
}

[[nodiscard]] bool requestedMediaGranted(std::string_view method, const Json& params,
                                         const ClientContext& client) {
    const bool audio = method == "listen" ||
        ((method == "analyze" || method == "compare") &&
         containsString(params, "outputs", "audio"));
    const bool image = method == "observe" ||
        ((method == "analyze" || method == "compare") &&
         params.contains("views") && params.at("views").is_array() &&
         !params.at("views").empty());
    return (!audio || mediaDeliveryGranted(client, "audio/wav")) &&
           (!image || mediaDeliveryGranted(client, "image/png"));
}
} // namespace divisi::protocol_detail
