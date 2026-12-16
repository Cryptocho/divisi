#include "protocol_internal.hpp"

#include <divisi/live.hpp>

#include <algorithm>

namespace divisi::protocol_detail {
[[nodiscard]] Json tapPageJson(std::string_view tapId, std::uint64_t offset,
                               const LiveTapCapturePage& page);
[[nodiscard]] std::string tapStateName(LiveTapCaptureState state);
} // namespace divisi::protocol_detail

namespace divisi {
bool Session::Impl::dispatchTap(const DispatchRequest& request, nlohmann::json& response) {
    using namespace protocol_detail;
    const auto& id = request.id;
    const auto method = request.method;
    const auto& params = request.params;
    const auto& client = request.client;
    if (method == "tap.start") {
        if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
        if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
            domainFault("PERMISSION_DENIED", "Live tap requires sharedMonitor and an audio media grant");
        }
        for (auto it = tapCaptures.begin(); it != tapCaptures.end();) {
            if ((it->second.cancelRequested || it->second.ownerReleased) &&
                (it->second.terminalReleased ||
                 options.liveInspector->release_live_tap_capture(it->second.liveCaptureId))) {
                it = tapCaptures.erase(it);
            } else {
                ++it;
            }
        }
        const auto branch = stringParam(params, "branch");
        const auto revision = stringParam(params, "revision");
        const auto sourceId = stringParam(params, "source_id");
        const auto duration = sizeParam(params, "duration_ms", 1000, 5000);
        if (duration == 0) paramsFault("duration_ms must be between 1 and 5000");
        if (!canReadRevisionFromBranch(client, branch, revision)) {
            domainFault("PERMISSION_DENIED", "client cannot monitor this branch revision");
        }
        const auto metadata = repository->projectMetadata();
        const auto currentHead = repository->head(branch).headRevision;
        if (revision != currentHead) {
            domainFault("STALE_REVISION", "Live tap requires the exact current branch revision",
                        {{"branch", branch}, {"requested_revision", revision},
                         {"current_head", currentHead}});
        }
        const auto liveContext = options.liveInspector->active_live_tap_context();
        const auto& graph = liveContext.graph;
        if (graph.compiling || graph.request != graph.activeRequest ||
            graph.activeProjectId != metadata.projectId || graph.activeBranch != branch ||
            graph.activeRevision != revision || graph.requestedProjectId != metadata.projectId ||
            graph.requestedBranch != branch || graph.requestedRevision != revision) {
            domainFault("STALE_REVISION", "Live graph is not on the requested project revision");
        }
        const auto descriptors = options.liveInspector->live_probe_descriptors();
        if (descriptors.size() > 16'384) {
            domainFault("RESOURCE_LIMIT", "Live probe descriptor list exceeds its bound");
        }
        const bool sourcePredeclared = std::any_of(
            descriptors.begin(), descriptors.end(), [&](const LiveProbeDescriptor& descriptor) {
                return descriptor.sourceId == sourceId;
            });
        const auto expectedSetupRequest = graph.request + (sourcePredeclared ? 0U : 1U);
        LiveTapCaptureRequest captureRequest;
        captureRequest.sourceId = sourceId;
        captureRequest.expectedProjectId = metadata.projectId;
        captureRequest.expectedBranch = branch;
        captureRequest.expectedRevision = revision;
        captureRequest.durationMs = static_cast<std::uint32_t>(duration);
        std::uint64_t liveCaptureId = 0;
        if (!options.liveInspector->begin_live_tap_capture(captureRequest, liveCaptureId)) {
            domainFault("BUSY", "Live rejected the bounded tap capture request");
        }
        LiveTapCapturePage page;
        const bool pageAvailable =
            options.liveInspector->read_live_tap_capture(liveCaptureId, 0, 1, page);
        const auto setupGraph = options.liveInspector->active_live_tap_context().graph;
        if (!pageAvailable || page.status.projectId != metadata.projectId ||
            page.status.branch != branch || page.status.revision != revision ||
            page.status.sourceId != sourceId || setupGraph.request != expectedSetupRequest ||
            setupGraph.requestedProjectId != metadata.projectId ||
            setupGraph.requestedBranch != branch || setupGraph.requestedRevision != revision ||
            setupGraph.activeProjectId != metadata.projectId ||
            setupGraph.activeBranch != branch || setupGraph.activeRevision != revision ||
            (setupGraph.activeRequest != graph.activeRequest &&
             setupGraph.activeRequest != expectedSetupRequest)) {
            options.liveInspector->cancel_live_tap_capture(liveCaptureId);
            TapCapture cleanup{newId("tap-cleanup"), client.clientId, metadata.projectId,
                               repository->root().lexically_normal().generic_string(),
                               branch, revision, sourceId, liveCaptureId};
            cleanup.cancelRequested = true;
            cleanup.cancelAccepted = true;
            cleanup.ownerReleased = true;
            if (!options.liveInspector->release_live_tap_capture(liveCaptureId)) {
                tapCaptures.emplace(cleanup.id, std::move(cleanup));
            }
            domainFault("STALE_REVISION", "Live graph does not match the authorized tap target");
        }
        const auto tapId = newId("tap");
        TapCapture capture{tapId, client.clientId, metadata.projectId,
                           repository->root().lexically_normal().generic_string(),
                           branch, revision, sourceId, liveCaptureId};
        capture.setupRequest = setupGraph.request;
        capture.setupActiveRequest = graph.activeRequest;
        capture.lastStatusPage = tapPageJson(tapId, 0, page);
        if (!page.samples.empty()) capture.initialPage = capture.lastStatusPage;
        tapCaptures.emplace(tapId, std::move(capture));
        response = successResponse(id, {
            {"tap_id", tapId}, {"state", tapStateName(page.status.state)},
            {"project_id", page.status.projectId}, {"branch", page.status.branch},
            {"revision", page.status.revision}, {"source_id", page.status.sourceId},
        });
    } else if (method == "tap.poll") {
        if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
        const auto tapId = stringParam(params, "tap_id");
        const auto found = tapCaptures.find(tapId);
        if (found == tapCaptures.end() || found->second.clientId != client.clientId) {
            domainFault("NOT_FOUND", "Live tap capture is unavailable");
        }
        if (found->second.ownerReleased) {
            if (options.liveInspector->release_live_tap_capture(found->second.liveCaptureId)) {
                tapCaptures.erase(found);
            }
            domainFault("NOT_FOUND", "Live tap capture is unavailable");
        }
        const auto capture = found->second;
        const auto stopCapture = [&] {
            found->second.cancelRequested = true;
            found->second.cancelAccepted =
                options.liveInspector->cancel_live_tap_capture(capture.liveCaptureId);
            found->second.ownerReleased = true;
            found->second.initialPage.reset();
            if (options.liveInspector->release_live_tap_capture(capture.liveCaptureId)) {
                tapCaptures.erase(found);
            }
        };
        if (!client.trustedUser && !(client.sharedMonitor && client.audioMediaAllowed)) {
            stopCapture();
            domainFault("PERMISSION_DENIED", "Live tap authorization was revoked");
        }
        const auto offset = sizeParam(params, "offset", 0, 262144);
        const auto limit = sizeParam(params, "limit", 1024, 4096);
        if (limit == 0) paramsFault("limit must be between 1 and 4096");
        if (capture.cancelRequested) {
            Json result = capture.lastStatusPage.value_or(Json::object());
            if (!result.is_object()) result = Json::object();
            const auto capturedFrames = result.value("captured_frames", std::uint64_t{0});
            bool released = capture.terminalReleased;
            if (!released) {
                released = options.liveInspector->release_live_tap_capture(capture.liveCaptureId);
                if (released) found->second.terminalReleased = true;
            }
            result["tap_id"] = tapId;
            result["state"] = released
                ? (capture.cancelAccepted ? "cancelled" : "complete")
                : "cancelling";
            result["done"] = released;
            result["samples"] = Json::array();
            result["offset"] = capturedFrames;
            result["next_offset"] = capturedFrames;
            result["captured_frames"] = capturedFrames;
            result["active_overrides"] = Json::array();
            result["active_overrides_truncated"] = false;
            if (released) tapCaptures.erase(found);
            else found->second.lastStatusPage = result;
            response = successResponse(id, std::move(result));
        } else {
            const auto currentProject = repository->projectMetadata().projectId;
            const auto currentRoot = repository->root().lexically_normal().generic_string();
            const auto currentHead = repository->head(capture.branch).headRevision;
            if (currentProject != capture.projectId || currentRoot != capture.projectRoot ||
                currentHead != capture.revision ||
                !canReadRevisionFromBranch(client, capture.branch, capture.revision)) {
                stopCapture();
                domainFault("STALE_REVISION", "Live tap target or authorization changed");
            }
            LiveTapCapturePage statusPage;
            if (!options.liveInspector->read_live_tap_capture(
                    capture.liveCaptureId, 0, 1, statusPage)) {
                stopCapture();
                domainFault("STALE_REVISION", "Live tap capture is no longer available");
            }
            if (statusPage.status.projectId != capture.projectId ||
                statusPage.status.branch != capture.branch ||
                statusPage.status.revision != capture.revision ||
                statusPage.status.sourceId != capture.sourceId) {
                stopCapture();
                domainFault("STALE_REVISION", "Live graph changed during tap capture");
            }
            const auto liveContext = options.liveInspector->active_live_tap_context();
            const auto& graph = liveContext.graph;
            const bool graphIdentityMatches =
                graph.request == capture.setupRequest &&
                graph.requestedProjectId == capture.projectId &&
                graph.requestedBranch == capture.branch &&
                graph.requestedRevision == capture.revision &&
                graph.activeProjectId == capture.projectId &&
                graph.activeBranch == capture.branch &&
                graph.activeRevision == capture.revision;
            const bool graphReady = graphIdentityMatches && !graph.compiling &&
                                    graph.activeRequest == capture.setupRequest;
            const bool setupPreparing = graphIdentityMatches &&
                statusPage.status.state == LiveTapCaptureState::preparing &&
                graph.activeRequest == capture.setupActiveRequest;
            const bool terminalPage =
                statusPage.status.state == LiveTapCaptureState::complete ||
                statusPage.status.state == LiveTapCaptureState::cancelled ||
                statusPage.status.state == LiveTapCaptureState::failed;
            const bool setupTerminal = graphIdentityMatches && terminalPage &&
                (graph.activeRequest == capture.setupActiveRequest ||
                 graph.activeRequest == capture.setupRequest);
            if (!graphReady && !setupPreparing && !setupTerminal) {
                stopCapture();
                domainFault("STALE_REVISION", "Live tap setup or graph target changed");
            }
            if (setupPreparing && !graphReady && !setupTerminal) {
                statusPage.samples.clear();
                statusPage.nextOffset = offset;
                auto result = tapPageJson(tapId, offset, statusPage);
                result["done"] = false;
                result["next_offset"] = offset;
                result["samples"] = Json::array();
                found->second.lastStatusPage = result;
                response = successResponse(id, std::move(result));
            } else {
                LiveTapCapturePage page;
                if (offset == 0 && limit == 1) {
                    page = std::move(statusPage);
                } else if (!options.liveInspector->read_live_tap_capture(
                               capture.liveCaptureId, offset,
                               static_cast<std::uint32_t>(limit), page)) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live tap capture is no longer available");
                }
                if (page.status.projectId != capture.projectId ||
                    page.status.branch != capture.branch ||
                    page.status.revision != capture.revision ||
                    page.status.sourceId != capture.sourceId) {
                    stopCapture();
                    domainFault("STALE_REVISION", "Live graph changed during tap capture");
                }
                const bool done = page.status.state == LiveTapCaptureState::complete ||
                                  page.status.state == LiveTapCaptureState::cancelled ||
                                  page.status.state == LiveTapCaptureState::failed;
                auto result = tapPageJson(tapId, offset, page);
                if (offset == 0 && page.samples.empty() && found->second.initialPage) {
                    Json firstPage = std::move(*found->second.initialPage);
                    found->second.initialPage.reset();
                    const auto freshStatus = tapPageJson(tapId, 0, page);
                    for (const auto* key : {
                             "state", "done", "project_id", "branch", "revision", "source_id",
                             "kind", "sample_rate", "first_timeline_frame",
                             "first_monotonic_frame", "last_timeline_frame",
                             "last_monotonic_frame", "loop_pass_start", "loop_pass_end",
                             "requested_frames", "captured_frames", "lost_frames",
                             "dropped_frames", "truncated", "end_reason", "active_overrides",
                             "active_overrides_truncated"}) {
                        firstPage[key] = freshStatus.at(key);
                    }
                    firstPage["offset"] = 0;
                    firstPage["next_offset"] = 1;
                    firstPage["samples"] = result.at("samples");
                    result = std::move(firstPage);
                } else if (offset == 0) {
                    found->second.initialPage.reset();
                }
                const auto nextOffset = result.value("next_offset", page.nextOffset);
                const auto capturedFrames = page.status.capturedFrames;
                found->second.lastStatusPage = result;
                if (done && nextOffset >= capturedFrames &&
                    options.liveInspector->release_live_tap_capture(capture.liveCaptureId)) {
                    tapCaptures.erase(found);
                }
                response = successResponse(id, std::move(result));
            }
        }
    } else if (method == "tap.cancel") {
        if (!options.liveInspector) domainFault("CAPABILITY_MISSING", "Live tap inspector is unavailable");
        const auto tapId = stringParam(params, "tap_id");
        const auto found = tapCaptures.find(tapId);
        if (found == tapCaptures.end() || found->second.clientId != client.clientId) {
            domainFault("NOT_FOUND", "Live tap capture is unavailable");
        }
        if (found->second.ownerReleased) {
            if (found->second.terminalReleased ||
                options.liveInspector->release_live_tap_capture(found->second.liveCaptureId)) {
                tapCaptures.erase(found);
            }
            domainFault("NOT_FOUND", "Live tap capture is unavailable");
        }
        auto& capture = found->second;
        if (!capture.terminalReleased) {
            capture.cancelRequested = true;
            capture.initialPage.reset();
            const auto liveId = capture.liveCaptureId;
            capture.cancelAccepted = options.liveInspector->cancel_live_tap_capture(liveId);
            if (options.liveInspector->release_live_tap_capture(liveId)) {
                capture.terminalReleased = true;
            }
        }
        response = successResponse(id, {
            {"tap_id", tapId}, {"cancelled", capture.cancelAccepted},
            {"state", capture.cancelAccepted ? "cancelled" : "complete"},
        });
    } else {
        return false;
    }
    return true;
}
} // namespace divisi

namespace divisi::protocol_detail {
[[nodiscard]] std::string tapStateName(LiveTapCaptureState state) {
    switch (state) {
    case LiveTapCaptureState::preparing: return "preparing";
    case LiveTapCaptureState::capturing: return "capturing";
    case LiveTapCaptureState::complete: return "complete";
    case LiveTapCaptureState::cancelled: return "cancelled";
    case LiveTapCaptureState::failed: return "failed";
    }
    return "failed";
}

[[nodiscard]] std::string tapEndReasonName(LiveTapCaptureEndReason reason) {
    switch (reason) {
    case LiveTapCaptureEndReason::none: return "none";
    case LiveTapCaptureEndReason::durationReached: return "duration_reached";
    case LiveTapCaptureEndReason::sampleLimit: return "sample_limit";
    case LiveTapCaptureEndReason::cancelled: return "cancelled";
    case LiveTapCaptureEndReason::projectChanged: return "project_changed";
    case LiveTapCaptureEndReason::revisionChanged: return "revision_changed";
    case LiveTapCaptureEndReason::unsupportedSource: return "unsupported_source";
    case LiveTapCaptureEndReason::compileFailed: return "compile_failed";
    case LiveTapCaptureEndReason::sourceUnavailable: return "source_unavailable";
    }
    return "failed";
}

[[nodiscard]] std::string tapKindName(ProbeValueKind kind) {
    return kind == ProbeValueKind::stereo ? "stereo" : "scalar";
}

[[nodiscard]] Json tapPageJson(std::string_view tapId, std::uint64_t offset,
                               const LiveTapCapturePage& page) {
    const auto& status = page.status;
    Json samples = Json::array();
    for (const auto& sample : page.samples) {
        samples.push_back({
            {"timeline_frame", sample.timelineFrame},
            {"monotonic_frame", sample.monotonicFrame},
            {"stereo", {{"left", sample.stereo.l}, {"right", sample.stereo.r}}},
            {"value", sample.value}, {"channel", sample.channel},
            {"pitch", sample.pitch}, {"active", sample.active},
        });
    }
    Json overrides = Json::array();
    constexpr std::size_t maxOverrides = 256;
    const auto overrideCount = std::min(status.activeOverrides.size(), maxOverrides);
    for (std::size_t i = 0; i < overrideCount; ++i) {
        const auto& item = status.activeOverrides[i];
        overrides.push_back({
            {"branch", item.target.branch},
            {"device_id", item.target.address.deviceId},
            {"key", item.target.address.key},
            {"generation", item.generation}, {"value", item.value},
        });
    }
    const bool overridesTruncated = status.activeOverrides.size() > maxOverrides;
    const bool done = status.state == LiveTapCaptureState::complete ||
                      status.state == LiveTapCaptureState::cancelled ||
                      status.state == LiveTapCaptureState::failed;
    return {
        {"tap_id", tapId}, {"state", tapStateName(status.state)}, {"done", done},
        {"offset", offset}, {"next_offset", page.nextOffset},
        {"project_id", status.projectId}, {"branch", status.branch},
        {"revision", status.revision}, {"source_id", status.sourceId},
        {"kind", tapKindName(status.kind)}, {"sample_rate", status.sampleRate},
        {"first_timeline_frame", status.firstTimelineFrame},
        {"first_monotonic_frame", status.firstMonotonicFrame},
        {"last_timeline_frame", status.lastTimelineFrame},
        {"last_monotonic_frame", status.lastMonotonicFrame},
        {"loop_pass_start", status.loopPassStart}, {"loop_pass_end", status.loopPassEnd},
        {"requested_frames", status.requestedFrames},
        {"captured_frames", status.capturedFrames}, {"lost_frames", status.lostFrames},
        {"dropped_frames", status.droppedFrames}, {"truncated", status.truncated},
        {"delay_compensation_frames", status.delayCompensationFrames},
        {"end_reason", tapEndReasonName(status.endReason)},
        {"active_overrides", std::move(overrides)}, {"samples", std::move(samples)},
        {"active_overrides_truncated", overridesTruncated},
    };
}

[[nodiscard]] Json tapContextJson(const LiveTapContext& context) {
    const auto transportName = [&] {
        switch (context.transport.state) {
        case LiveTransportSnapshot::State::stopped: return "stopped";
        case LiveTransportSnapshot::State::playing: return "playing";
        case LiveTransportSnapshot::State::paused: return "paused";
        }
        return "stopped";
    }();
    Json loop = nullptr;
    if (context.transport.loop) {
        loop = {{"start_frame", context.transport.loop->startFrame},
                {"end_frame", context.transport.loop->endFrame}};
    }
    Json overrides = Json::array();
    constexpr std::size_t maxOverrides = 256;
    const auto overrideCount = std::min(context.activeOverrides.size(), maxOverrides);
    for (std::size_t i = 0; i < overrideCount; ++i) {
        const auto& item = context.activeOverrides[i];
        overrides.push_back({
            {"branch", item.target.branch},
            {"device_id", item.target.address.deviceId},
            {"key", item.target.address.key},
            {"generation", item.generation}, {"value", item.value},
        });
    }
    const bool overridesTruncated = context.activeOverrides.size() > maxOverrides;
    return {
        {"project_id", context.graph.activeProjectId},
        {"branch", context.graph.activeBranch},
        {"revision", context.graph.activeRevision},
        {"delay_compensation_frames", context.graph.delayCompensationFrames},
        {"rendering_original_sources", context.graph.renderingOriginalSources},
        {"transport", {{"state", transportName},
                       {"timeline_frame", context.transport.timelineFrame},
                       {"monotonic_frame", context.transport.monotonicFrame},
                       {"loop", std::move(loop)}, {"loop_pass", context.transport.loopPass}}},
        {"active_overrides", std::move(overrides)},
        {"active_overrides_truncated", overridesTruncated},
    };
}

[[nodiscard]] Json inspectLiveTapDescriptors(const LiveTapContext& context,
                                             const std::vector<LiveProbeDescriptor>& descriptors,
                                             const Json& params,
                                             std::string_view branch,
                                             std::string_view revision) {
    const auto id = stringParam(params, "id", false, {});
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    Json matches = Json::array();
    for (const auto& descriptor : descriptors) {
        if (!id.empty() && descriptor.sourceId != id) continue;
        matches.push_back({{"source_id", descriptor.sourceId},
                           {"kind", tapKindName(descriptor.kind)}});
    }
    const auto total = matches.size();
    Json data;
    bool hasMore = false;
    if (!id.empty()) {
        data = matches.empty() ? Json(nullptr) : matches.front();
    } else {
        const auto begin = std::min(offset, total);
        const auto end = std::min(total, begin + limit);
        data = Json::array();
        for (std::size_t i = begin; i < end; ++i) data.push_back(std::move(matches[i]));
        hasMore = end < total;
    }
    return {{"branch", branch}, {"revision", revision}, {"object", "tap"},
            {"data", std::move(data)}, {"offset", offset}, {"total", total},
            {"has_more", hasMore}, {"live", tapContextJson(context)}};
}

[[nodiscard]] Json findLiveTapDescriptors(const LiveTapContext& context,
                                           const std::vector<LiveProbeDescriptor>& descriptors,
                                           const Json& params,
                                           std::string_view branch,
                                           std::string_view revision) {
    const auto query = stringParam(params, "query", false, {});
    if (query.size() > 256) paramsFault("query exceeds 256 characters");
    const auto lowered = lowerAscii(query);
    const auto offset = sizeParam(params, "offset", 0, 1'000'000);
    const auto limit = sizeParam(params, "limit", 100, 1000);
    Json matches = Json::array();
    for (const auto& descriptor : descriptors) {
        const auto kind = tapKindName(descriptor.kind);
        if (!lowered.empty() &&
            lowerAscii(descriptor.sourceId + " " + kind).find(lowered) == std::string::npos) continue;
        matches.push_back({{"source_id", descriptor.sourceId}, {"kind", kind}});
    }
    const auto total = matches.size();
    const auto begin = std::min(offset, total);
    const auto end = std::min(total, begin + limit);
    Json page = Json::array();
    for (std::size_t i = begin; i < end; ++i) page.push_back(std::move(matches[i]));
    return {{"branch", branch}, {"revision", revision}, {"entity", "tap"},
            {"offset", offset}, {"total", total}, {"has_more", end < total},
            {"matches", std::move(page)}, {"live", tapContextJson(context)}};
}

} // namespace divisi::protocol_detail
