#include "protocol_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/catalog.hpp>
#include <divisi/external.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace divisi {
namespace protocol_detail {
[[nodiscard]] Json changeArray(const std::vector<history::Change>& changes);
[[nodiscard]] Json externalDependencyIdsJson(const ExternalDependencyIds& ids);
[[nodiscard]] Json serializeAffected(const Project& before, const Project& after,
                                     const std::vector<history::Change>& changes);
[[nodiscard]] bool revisionAncestor(Repository& repository, std::string_view descendant,
                                    std::string_view candidateAncestor);
[[nodiscard]] std::optional<std::string> commonAncestor(Repository& repository,
                                                         std::string_view first,
                                                         std::string_view second);
[[nodiscard]] Json mergeFailureData(const history::MergeResult& merged);
[[nodiscard]] std::vector<history::ChangeSelection> parseSelections(const Json& params);
[[nodiscard]] std::string rewindTargetBranch(const Json& params);
[[nodiscard]] std::string validateLiveEditOperations(const LiveEditScope& scope,
                                                      const Project& before,
                                                      const Json& operations);
[[nodiscard]] Json liveEditChangeJson(const LiveEditChange& change);
template <class ImplType>
[[nodiscard]] Json reverseHistoricalEdit(ImplType& session,
                                         const ClientContext& client,
                                         std::string_view branch,
                                         std::string_view expectedHead,
                                         std::string_view targetRevision,
                                         std::string label);
} // namespace protocol_detail

bool Session::Impl::dispatchEdit(const DispatchRequest& request, nlohmann::json& response) {
    using namespace protocol_detail;
    const auto& id = request.id;
    const auto method = request.method;
    const auto& params = request.params;
    const auto& client = request.client;
    const auto now = request.now;
    auto& cacheMutationResponse = request.cacheMutationResponse;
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
        const bool baseVisible = sourceBranchParam.empty()
            ? canReadRevision(client, fromRevision)
            : canReadRevisionFromBranch(client, sourceBranchParam, fromRevision);
        if (!baseVisible) {
            domainFault("PERMISSION_DENIED", "client cannot read the requested branch base");
        }
        if (!client.trustedUser) {
            bool readableHead = false;
            if (!sourceBranchParam.empty()) {
                readableHead = repository->head(sourceBranchParam).headRevision == fromRevision;
            } else {
                for (const auto& branch : repository->branches()) {
                    if (canRead(client, branch.name) && branch.headRevision == fromRevision) {
                        readableHead = true;
                        break;
                    }
                }
            }
            if (!readableHead && !permitted(client, Permission::rewind)) {
                domainFault("PERMISSION_DENIED", "rewind permission is required for a historical branch base");
            }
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
        const auto branch = requestedBranch(request, "branch");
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
        if (client.liveEditScope) {
            const auto scopeError = validateLiveEditOperations(
                *client.liveEditScope, before, params.at("ops"));
            if (!scopeError.empty()) {
                domainFault("PERMISSION_DENIED", scopeError);
            }
        }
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
        if (client.liveEditScope) {
            const auto validation = validateLiveEditCandidate(
                *client.liveEditScope, branch, before, candidate);
            if (!validation.allowed) {
                domainFault("PERMISSION_DENIED",
                            validation.reason.empty()
                                ? "candidate is outside the granted live-edit scope"
                                : validation.reason);
            }
        }
        if (const auto conflict = timelineLeaseConflict(branch, before, candidate)) {
            domainFault("HUMAN_OVERRIDE", *conflict,
                        {{"branch", branch}, {"base_revision", baseRevision}});
        }
        if (!(client.trustedUser && client.externalRecoveryAllowed)) {
            const ExternalDependencyIds affected =
                inspectDestructiveExternalDependencyChanges(before, candidate);
            if (!affected.deviceIds.empty()) {
                Json details = externalDependencyIdsJson(affected);
                details["branch"] = branch;
                details["base_revision"] = baseRevision;
                domainFault("UNRESOLVED_DEPENDENCY",
                    "destructive removal of an unresolved external device or its track requires an explicit trusted host recovery grant",
                    std::move(details));
            }
        }
        if (const auto frozen = frozenSourceMutationConflict(before, candidate)) {
            domainFault("FROZEN_SOURCE_LOCKED",
                        "track " + *frozen +
                            " has a pre-fader freeze; explicitly unfreeze it before changing its source closure",
                        {{"branch", branch}, {"base_revision", baseRevision}, {"track_id", *frozen}});
        }
        if (const auto compileError = compile(candidate)) {
            const ExternalDependencyDiagnostic dependency =
                inspectExternalDependencyDiagnostic(candidate, *compileError);
            const bool unresolved = dependency.unresolved ||
                compileError->find("asset loading failed") != std::string::npos ||
                compileError->starts_with("unsupported_device_algorithm_version:");
            Json details{{"base_revision", baseRevision}};
            if (dependency.unresolved) {
                details.update(externalDependencyIdsJson(dependency.affected));
            }
            domainFault(unresolved ? "UNRESOLVED_DEPENDENCY" : "INVALID_EDIT",
                        "candidate failed engine compilation: " + *compileError,
                        std::move(details));
        }
        const auto changes = history::diff(before, candidate);
        std::set<ParameterAddress> explicitControlTargets;
        const auto semanticTargets = computeSemanticallyChangedTargets(
            before, candidate, changes, &explicitControlTargets);
        std::set<ParameterAddress> generationTargets = semanticTargets;
        for (const auto& operation : params.at("ops")) {
            if (!operation.is_object() ||
                operation.value("op", std::string{}) != "parameter.set" ||
                !operation.contains("target") || !operation.at("target").is_string()) continue;
            ParameterAddress target;
            try { target = parseParameterAddress(operation.at("target").get<std::string>()); }
            catch (const std::exception& error) { paramsFault(error.what()); }
            generationTargets.insert(target);
            for (const auto& [gestureId, gesture] : gestures) {
                (void)gestureId;
                if (gesture.branch == branch && gesture.target == target) {
                    domainFault("HUMAN_OVERRIDE", "target is currently controlled by a human gesture",
                                {{"target", formatParameterAddress(target)},
                                 {"generation", gesture.generation}});
                }
            }
        }
        const bool hasNonParameterOperation = std::any_of(
            params.at("ops").begin(), params.at("ops").end(),
            [](const Json& operation) {
                return !operation.is_object() ||
                       operation.value("op", std::string{}) != "parameter.set";
            });
        if (!client.trustedUser) {
            const auto& stageTargets = hasNonParameterOperation
                ? semanticTargets
                : explicitControlTargets;
            for (const auto& [gestureId, gesture] : gestures) {
                (void)gestureId;
                if (gesture.branch == branch && stageTargets.contains(gesture.target)) {
                    domainFault("HUMAN_OVERRIDE", "target is currently controlled by a human gesture",
                                {{"target", gesture.formattedTarget},
                                 {"generation", gesture.generation}});
                }
            }
        }
        std::vector<std::pair<std::string, std::uint64_t>> capturedGenerations;
        std::set<std::string, std::less<>> capturedTargets;
        for (const auto& target : generationTargets) {
            auto captured = generationFor(branch, target);
            if (capturedTargets.insert(captured.first).second) {
                capturedGenerations.push_back(std::move(captured));
            }
        }
        const auto clientTransactionCount = static_cast<std::size_t>(std::count_if(
            transactions.begin(), transactions.end(), [&](const auto& item) {
                return item.second.clientId == client.clientId;
            }));
        if (clientTransactionCount >= transactionLimitPerClient()) {
            domainFault("TRANSACTION_CAPACITY",
                        "client reached the bounded staged-transaction limit");
        }
        if (transactions.size() >= transactionLimitGlobal()) {
            domainFault("TRANSACTION_CAPACITY",
                        "session reached the bounded staged-transaction limit");
        }
        const auto label = stringParam(params, "label", false, "Agent edit");
        const auto idValue = newId("tx");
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
        staged.lastActivity = now;
        transactions.emplace(idValue, std::move(staged));
        response = successResponse(id, {
            {"transaction_id", idValue}, {"branch", branch}, {"base_revision", baseRevision},
            {"changes", changedJson}, {"affected_tracks", tracks}, {"warnings", Json::array()},
        });
    } else if (method == "commit") {
        const auto branch = requestedBranch(request, "branch");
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
        if (transactionIt->second.clientId == client.clientId || client.trustedUser) {
            transactionIt->second.lastActivity = now;
        }
        const auto head = repository->head(branch);
        if (expectedHead != head.headRevision || staged.baseRevision != expectedHead) {
            const auto baseRevision = staged.baseRevision;
            retireTransactionReplay(transactionId);
            transactions.erase(transactionIt);
            cacheMutationResponse = true;
            domainFault("STALE_REVISION", "branch head changed since the edit was staged",
                        {{"branch", branch}, {"current_head", head.headRevision},
                         {"expected_head", expectedHead}, {"base_revision", baseRevision}});
        }
        for (const auto& source : staged.sourcePins) {
            const auto sourceHead = repository->head(source.branch).headRevision;
            if (sourceHead != source.revision) {
                const auto staleBranch = source.branch;
                const auto staleRevision = source.revision;
                retireTransactionReplay(transactionId);
                transactions.erase(transactionIt);
                cacheMutationResponse = true;
                domainFault("STALE_REVISION", "source branch head changed since merge preview",
                            {{"branch", staleBranch}, {"expected_revision", staleRevision},
                             {"current_head", sourceHead}});
            }
        }
        std::string conflictTarget;
        if (!generationsMatch(staged, &conflictTarget)) {
            std::uint64_t generation = 0;
            const auto found = generations.find({branch, conflictTarget});
            if (found != generations.end()) generation = found->second;
            retireTransactionReplay(transactionId);
            transactions.erase(transactionIt);
            cacheMutationResponse = true;
            domainFault("HUMAN_OVERRIDE", "a human gesture superseded this staged parameter edit",
                        {{"targets", Json::array({{{"target", conflictTarget}, {"generation", generation}}})}});
        }
        auto candidate = staged.candidate;
        auto before = staged.before;
        const auto changes = history::diff(before, candidate);
        if (staged.mergePreview) {
            const auto touchedTargets = computeSemanticallyChangedTargets(before, candidate, changes);
            for (const auto& [token, gesture] : gestures) {
                (void)token;
                if (gesture.branch != branch || !touchedTargets.contains(gesture.target)) continue;
                const auto target = gesture.formattedTarget;
                const auto generation = gesture.generation;
                retireTransactionReplay(transactionId);
                transactions.erase(transactionIt);
                cacheMutationResponse = true;
                domainFault("HUMAN_OVERRIDE", "merge preview conflicts with an active human gesture",
                            {{"targets", Json::array({{{"target", target}, {"generation", generation}}})}});
            }
        }
        const auto changedJson = changeArray(changes);
        const auto tracks = serializeAffected(before, candidate, changes);
        const ExternalDependencyIds removedDependencyIds =
            inspectDestructiveExternalDependencyChanges(before, candidate);
        const ExternalDependencyInspection candidateDependencies =
            inspectExternalDependencies(candidate);
        auto result = commitCandidate(client, branch, expectedHead, std::move(candidate),
                                      before, staged.label, staged.additionalParents,
                                      true, staged.mergePreview);
        if (!result.ok) {
            Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
            if (result.code == "UNRESOLVED_DEPENDENCY") {
                if (!result.deviceId.empty() || !result.trackId.empty()) {
                    data.update(externalDependencyIdsJson(removedDependencyIds));
                } else {
                    const ExternalDependencyDiagnostic dependency =
                        inspectExternalDependencyDiagnostic(candidateDependencies, result.message);
                    if (dependency.unresolved)
                        data.update(externalDependencyIdsJson(dependency.affected));
                }
            }
            if (!result.target.empty()) {
                data["targets"] = Json::array({{{"target", result.target}, {"generation", result.generation}}});
            }
            if (result.code == "HUMAN_OVERRIDE") {
                retireTransactionReplay(transactionId);
                transactions.erase(transactionIt);
                cacheMutationResponse = true;
            }
            domainFault(result.code.empty() ? "INVALID_EDIT" : result.code,
                        result.message, std::move(data));
        }
        const bool mergePreview = staged.mergePreview;
        const auto mergeBase = staged.baseRevision;
        Json sourcePins = Json::array();
        for (const auto& source : staged.sourcePins) {
            sourcePins.push_back({{"source_branch", source.branch},
                                  {"source_revision", source.revision}});
        }
        transactions.erase(transactionIt);
        Json commitData{{"transaction_id", transactionId}, {"branch", branch},
                        {"revision", result.revisionId}, {"changes", changedJson},
                        {"affected_tracks", tracks}, {"warnings", Json::array()}};
        if (result.liveEditChange) {
            commitData["live_edit_change"] = liveEditChangeJson(*result.liveEditChange);
        }
        if (mergePreview) {
            commitData["merge"] = true;
            commitData["base_revision"] = mergeBase;
            commitData["sources"] = std::move(sourcePins);
        }
        response = successResponse(id, std::move(commitData));
    } else if (method == "merge" && params.contains("sources")) {
        if (!client.trustedUser) domainFault("PERMISSION_DENIED", "staged multi-source merge is trusted-Studio only");
        if (!boolParam(params, "preview", false)) paramsFault("multi-source merge requires preview:true");
        const auto targetBranch = stringParam(params, "target_branch");
        const auto expectedHead = stringParam(params, "expected_head");
        const auto sourceItems = params.find("sources");
        if (sourceItems == params.end() || !sourceItems->is_array() ||
            sourceItems->empty() || sourceItems->size() > 2) {
            paramsFault("sources must contain one or two contributions");
        }
        const auto targetHead = repository->head(targetBranch).headRevision;
        if (expectedHead != targetHead) {
            domainFault("STALE_REVISION", "target branch head changed before merge preview",
                        {{"branch", targetBranch}, {"current_head", targetHead},
                         {"expected_head", expectedHead}});
        }
        auto current = repository->loadRevision(targetHead);
        std::vector<history::MergeContribution> contributions;
        std::vector<SourcePin> sourcePins;
        std::vector<std::string> additionalParents;
        Json sourceMetadata = Json::array();
        std::set<std::string, std::less<>> seenBranches;
        std::size_t selectorCount = 0;
        for (const auto& source : *sourceItems) {
            if (!source.is_object()) paramsFault("each merge source must be an object");
            const auto sourceBranch = stringParam(source, "source_branch");
            const auto sourceRevision = stringParam(source, "source_revision");
            if (sourceBranch == targetBranch || !seenBranches.insert(sourceBranch).second) {
                paramsFault("merge sources must be distinct from the target and each other");
            }
            if (!canRead(client, sourceBranch) || !canRead(client, targetBranch) ||
                !canReadRevisionFromBranch(client, sourceBranch, sourceRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read one of the selected merge sources");
            }
            const auto sourceHead = repository->head(sourceBranch).headRevision;
            if (sourceHead != sourceRevision) {
                domainFault("STALE_REVISION", "source revision must pin the selected branch head",
                            {{"branch", sourceBranch}, {"expected_revision", sourceRevision},
                             {"current_head", sourceHead}});
            }
            auto baseRevision = stringParam(source, "base_revision", false, {});
            if (baseRevision.empty()) {
                const auto ancestor = commonAncestor(*repository, targetHead, sourceRevision);
                if (!ancestor) domainFault("CONFLICT", "merge sources have no common ancestor");
                baseRevision = *ancestor;
            } else if (!revisionAncestor(*repository, targetHead, baseRevision) ||
                       !revisionAncestor(*repository, sourceRevision, baseRevision)) {
                paramsFault("base_revision must be an ancestor of both selected revisions");
            }
            if (!canReadRevisionFromBranch(client, targetBranch, baseRevision) ||
                !canReadRevisionFromBranch(client, sourceBranch, baseRevision)) {
                domainFault("PERMISSION_DENIED", "client cannot read a selected merge base");
            }
            const auto selections = parseSelections(source);
            if (selections.empty()) paramsFault("each source requires explicit non-empty selections");
            selectorCount += selections.size();
            if (selectorCount > 512) paramsFault("merge proposal exceeds 512 explicit selectors");
            auto base = repository->loadRevision(baseRevision);
            auto candidate = repository->loadRevision(sourceRevision);
            contributions.push_back({std::move(base), std::move(candidate), selections});
            sourcePins.push_back({sourceBranch, sourceRevision});
            additionalParents.push_back(sourceRevision);
            Json selectionsJson = Json::array();
            for (const auto& selection : selections) {
                selectionsJson.push_back({{"selector", history::selectorToJson(selection.selector)},
                                          {"decision", selection.decision == history::SelectionDecision::takeCandidate
                                              ? "takeCandidate" : "keepCurrent"}});
            }
            sourceMetadata.push_back({{"source_branch", sourceBranch},
                                      {"source_revision", sourceRevision},
                                      {"base_revision", baseRevision},
                                      {"selections", std::move(selectionsJson)}});
        }
        auto merged = history::mergeContributions(current, contributions);
        if (!merged.ok()) {
            domainFault("CONFLICT", "multi-source merge has conflicts or invalid dependencies",
                        mergeFailureData(merged));
        }
        const auto changes = history::diff(current, merged.project);
        if (changes.empty()) domainFault("NO_CHANGES", "multi-source merge preview has no selected changes");
        if (changes.size() > 4096) paramsFault("merge preview exceeds the bounded change limit");
        std::vector<std::pair<std::string, std::uint64_t>> capturedGenerations;
        std::set<std::string, std::less<>> capturedTargets;
        for (const auto& target : computeSemanticallyChangedTargets(current, merged.project, changes)) {
            auto captured = generationFor(targetBranch, target);
            if (capturedTargets.insert(captured.first).second) {
                capturedGenerations.push_back(std::move(captured));
            }
        }
        if (capturedGenerations.size() > 1024) {
            paramsFault("merge preview exceeds the bounded gesture dependency limit");
        }
        const auto clientTransactionCount = static_cast<std::size_t>(std::count_if(
            transactions.begin(), transactions.end(), [&](const auto& item) {
                return item.second.clientId == client.clientId;
            }));
        if (clientTransactionCount >= transactionLimitPerClient()) {
            domainFault("TRANSACTION_CAPACITY",
                        "client reached the bounded staged-transaction limit");
        }
        if (transactions.size() >= transactionLimitGlobal()) {
            domainFault("TRANSACTION_CAPACITY",
                        "session reached the bounded staged-transaction limit");
        }
        std::set<std::string, std::less<>> dependencyDevices;
        const auto transactionId = newId("tx");
        const auto changedJson = changeArray(changes);
        const auto tracks = serializeAffected(current, merged.project, changes);
        StagedTransaction staged;
        staged.id = transactionId;
        staged.clientId = client.clientId;
        staged.branch = targetBranch;
        staged.baseRevision = targetHead;
        staged.label = "Collaboration multi-source merge";
        staged.before = current;
        staged.candidate = std::move(merged.project);
        staged.generations = std::move(capturedGenerations);
        staged.additionalParents = std::move(additionalParents);
        staged.sourcePins = std::move(sourcePins);
        staged.dependencyDevices.assign(dependencyDevices.begin(), dependencyDevices.end());
        staged.mergePreview = true;
        staged.changes = changedJson;
        staged.lastActivity = now;
        transactions.emplace(transactionId, std::move(staged));
        response = successResponse(id, {
            {"transaction_id", transactionId}, {"branch", targetBranch},
            {"base_revision", targetHead}, {"preview", true}, {"merge", true},
            {"sources", std::move(sourceMetadata)}, {"changes", changedJson},
            {"affected_tracks", tracks}, {"warnings", Json::array()},
        });
    } else if (method == "discard") {
        const auto branch = stringParam(params, "branch");
        const auto transactionId = stringParam(params, "transaction_id");
        const auto transactionIt = transactions.find(transactionId);
        if (transactionIt == transactions.end()) domainFault("NOT_FOUND", "staged transaction does not exist");
        const auto stagedBranch = transactionIt->second.branch;
        const auto baseRevision = transactionIt->second.baseRevision;
        if (transactionIt->second.clientId != client.clientId && !client.trustedUser) {
            domainFault("PERMISSION_DENIED", "staged transaction belongs to another client");
        }
        if (stagedBranch != branch) paramsFault("transaction branch does not match request branch");
        if (params.contains("base_revision") &&
            stringParam(params, "base_revision") != baseRevision) {
            paramsFault("base_revision does not match the staged transaction");
        }
        retireTransactionReplay(transactionId);
        transactions.erase(transactionIt);
        response = successResponse(id, {{"transaction_id", transactionId}, {"branch", branch},
                                        {"base_revision", baseRevision}, {"discarded", true}});
    } else if (method == "merge") {
        const auto sourceBranch = stringParam(params, "source_branch");
        const auto sourceRevision = stringParam(params, "source_revision");
        const auto targetBranch = requestedBranch(request, "target_branch");
        if (!canRead(client, sourceBranch) || !canRead(client, targetBranch)) {
            domainFault("PERMISSION_DENIED", "client cannot read one of the merge branches");
        }
        if (!canMerge(client, targetBranch)) domainFault("PERMISSION_DENIED", "client cannot merge into the target branch");
        if (!canReadRevisionFromBranch(client, sourceBranch, sourceRevision)) {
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
        if (!canReadRevisionFromBranch(client, targetBranch, baseRevision) ||
            !canReadRevisionFromBranch(client, sourceBranch, baseRevision)) {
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
        const ExternalDependencyIds removedDependencyIds =
            inspectDestructiveExternalDependencyChanges(current, merged.project);
        const ExternalDependencyInspection candidateDependencies =
            inspectExternalDependencies(merged.project);
        auto result = commitCandidate(client, targetBranch, expectedHead,
                                      std::move(merged.project), current,
                                      stringParam(params, "label", false, "Merge " + sourceBranch),
                                      {sourceRevision}, true, true);
        if (!result.ok) {
            Json data{{"branch", result.branch}, {"current_head", result.revisionId}};
            if (result.code == "UNRESOLVED_DEPENDENCY") {
                if (!result.deviceId.empty() || !result.trackId.empty()) {
                    data.update(externalDependencyIdsJson(removedDependencyIds));
                } else {
                    const ExternalDependencyDiagnostic dependency =
                        inspectExternalDependencyDiagnostic(candidateDependencies, result.message);
                    if (dependency.unresolved)
                        data.update(externalDependencyIdsJson(dependency.affected));
                }
            }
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
        if (params.contains("reverse_revision")) {
            if (!client.trustedUser) {
                domainFault("PERMISSION_DENIED",
                            "reverse commit is available only to trusted Studio");
            }
            if (params.contains("revision") || params.contains("name")) {
                paramsFault("reverse rewind cannot also create a branch");
            }
            const auto branch = rewindTargetBranch(params);
            const auto expectedHead = stringParam(params, "expected_head");
            const auto targetRevision = stringParam(params, "reverse_revision");
            const auto label = stringParam(params, "label", false, {});
            response = successResponse(id, reverseHistoricalEdit(
                *this, client, branch, expectedHead, targetRevision, label));
        } else {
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
        }
    } else {
        return false;
    }
    return true;
}
} // namespace divisi

namespace divisi::protocol_detail {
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
[[nodiscard]] std::optional<double> reverseGestureValue(
    const Project& project, const ParameterAddress& target) {
    if (const auto* stored = findParameter(project, target)) return *stored;
    const auto* device = findDevice(project, target.deviceId);
    if (!device) return std::nullopt;
    if (device->kind == "synth") {
        const auto parentKey = legacy_synth_parent_key(target.key);
        if (!parentKey.empty()) {
            const ParameterAddress parent{target.deviceId, std::string(parentKey)};
            if (const auto* value = findParameter(project, parent)) return *value;
        }
    }
    for (const auto& kind : deviceCatalog()) {
        if (kind.value("kind", std::string{}) != device->kind) continue;
        for (const auto& parameter : kind.value("parameters", Json::array())) {
            if (parameter.value("key", std::string{}) == target.key) {
                return parameter.value("default", 0.0);
            }
        }
    }
    return std::nullopt;
}

template <class ImplType>
[[nodiscard]] Json reverseHistoricalEdit(ImplType& session,
                                         const ClientContext& client,
                                         std::string_view branch,
                                         std::string_view expectedHead,
                                         std::string_view targetRevision,
                                         std::string label) {
    const auto branches = session.repository->branches();
    if (std::none_of(branches.begin(), branches.end(), [&](const BranchInfo& item) {
            return item.name == branch;
        })) {
        domainFault("NOT_FOUND", "reverse target branch does not exist",
                    {{"branch", branch}});
    }
    if (!session.canWrite(client, branch)) {
        domainFault("PERMISSION_DENIED", "client cannot write the reverse target branch",
                    {{"branch", branch}});
    }
    const auto currentHead = session.repository->head(branch).headRevision;
    if (expectedHead != currentHead) {
        domainFault("STALE_REVISION", "branch head changed before reverse commit",
                    {{"branch", branch}, {"expected_head", expectedHead},
                     {"current_head", currentHead}, {"reverse_revision", targetRevision}});
    }

    RevisionInfo target;
    try {
        target = session.repository->revision(targetRevision);
    } catch (const std::exception&) {
        domainFault("NOT_FOUND", "reverse target revision does not exist",
                    {{"branch", branch}, {"reverse_revision", targetRevision}});
    }
    const auto targetId = target.id;
    if (!session.branchContainsRevision(branch, targetId)) {
        domainFault("REVISION_NOT_REACHABLE",
                    "reverse target is not reachable from the selected branch history",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"current_head", currentHead}});
    }
    if (target.historyAction != "edit" || target.parents.empty()) {
        domainFault("NOT_REVERSIBLE", "reverse target is not a reversible edit revision",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"history_action", target.historyAction}});
    }

    auto firstParent = currentHead;
    std::set<std::string, std::less<>> visited;
    while (!firstParent.empty() && visited.insert(firstParent).second) {
        const auto revision = session.repository->revision(firstParent);
        if (revision.id == targetId) break;
        if (revision.historyTarget == targetId &&
            (revision.historyAction == "undo" || revision.historyAction == "redo")) {
            if (revision.historyAction == "undo") {
                domainFault("ALREADY_REVERSED",
                            "reverse target was already reversed on this branch",
                            {{"branch", branch}, {"reverse_revision", targetId},
                             {"current_head", currentHead}});
            }
            break;
        }
        firstParent = revision.parents.empty() ? std::string{} : revision.parents.front();
    }

    const auto before = session.repository->loadRevision(target.parents.front());
    const auto after = session.repository->loadRevision(targetId);
    auto current = session.repository->loadRevision(currentHead);
    auto reversed = history::reverse(current, before, after);
    if (!reversed.ok()) {
        auto data = mergeFailureData(reversed);
        data["branch"] = branch;
        data["expected_head"] = expectedHead;
        data["reverse_revision"] = targetId;
        data["current_head"] = currentHead;
        domainFault("UNDO_CONFLICT", "reverse commit conflicts with later changes",
                    std::move(data));
    }
    const auto netChanges = history::diff(current, reversed.project);
    if (netChanges.empty()) {
        domainFault("ALREADY_REVERSED", "reverse target has no remaining changes to revert",
                    {{"branch", branch}, {"reverse_revision", targetId},
                     {"current_head", currentHead}});
    }

    const auto changedTargets = session.semanticallyChangedTargets(current, reversed.project);
    Json gestureTargets = Json::array();
    for (const auto& [token, gesture] : session.gestures) {
        (void)token;
        if (gesture.branch != branch) continue;
        const auto previousValue = reverseGestureValue(current, gesture.target);
        const auto candidateValue = reverseGestureValue(reversed.project, gesture.target);
        if (changedTargets.contains(gesture.target) || !previousValue ||
            *previousValue != gesture.startValue || !candidateValue ||
            *candidateValue != gesture.startValue) {
            gestureTargets.push_back({{"target", gesture.formattedTarget},
                                      {"generation", gesture.generation}});
        }
    }
    if (!gestureTargets.empty()) {
        domainFault("HUMAN_OVERRIDE", "reverse commit conflicts with an active human gesture",
                    {{"branch", branch}, {"current_head", currentHead},
                     {"reverse_revision", targetId},
                     {"targets", std::move(gestureTargets)}});
    }

    if (label.empty()) label = "Reverse " + target.label;
    const auto changes = changeArray(netChanges);
    const auto affectedTracks = serializeAffected(current, reversed.project, netChanges);
    auto commit = session.commitCandidate(client, branch, expectedHead,
        std::move(reversed.project), current, std::move(label), {}, false, false, {},
        "undo", targetId, VerifiedMutationCapability::verifiedHistory);
    if (!commit.ok) {
        Json data{{"branch", branch}, {"reverse_revision", targetId}};
        if (!commit.revisionId.empty()) data["current_head"] = commit.revisionId;
        if (!commit.target.empty()) data["target"] = commit.target;
        if (!commit.gestureToken.empty()) data["gesture_token"] = commit.gestureToken;
        if (commit.generation != 0) data["generation"] = commit.generation;
        domainFault(commit.code.empty() ? "INVALID_EDIT" : commit.code,
                    commit.message, std::move(data));
    }

    auto& undo = session.undoStacks[std::string(branch)];
    auto& redo = session.redoStacks[std::string(branch)];
    const auto undoTarget = std::find(undo.begin(), undo.end(), targetId);
    if (undoTarget != undo.end()) {
        undo.erase(undoTarget);
        if (std::find(redo.begin(), redo.end(), targetId) == redo.end()) {
            redo.emplace_back(targetId);
        }
    }
    return {{"branch", branch}, {"revision", commit.revisionId},
            {"reversed_revision", targetId}, {"reversed_author", target.author},
            {"reversed_label", target.label}, {"changes", changes},
            {"affected_tracks", affectedTracks}};
}

[[nodiscard]] std::string rewindTargetBranch(const Json& params) {
    const auto targetBranch = stringParam(params, "target_branch", false, {});
    const auto branchAlias = stringParam(params, "branch", false, {});
    if (!targetBranch.empty() && !branchAlias.empty() && targetBranch != branchAlias) {
        paramsFault("target_branch and branch must identify the same branch");
    }
    const auto branch = targetBranch.empty() ? branchAlias : targetBranch;
    if (branch.empty()) paramsFault("reverse rewind requires target_branch");
    return branch;
}


} // namespace divisi::protocol_detail

namespace divisi::protocol_detail {
[[nodiscard]] Json changeArray(const std::vector<history::Change>& changes) {
    Json result = Json::array();
    for (const auto& change : changes) result.push_back(history::changeToJson(change));
    return result;
}
[[nodiscard]] Json externalDependencyIdsJson(const ExternalDependencyIds& ids) {
    return Json{{"affected_device_ids", ids.deviceIds},
                {"affected_track_ids", ids.trackIds}};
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
} // namespace divisi::protocol_detail
