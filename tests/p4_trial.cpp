#include <divisi/faust_lab.hpp>
#include <divisi/media.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>
#include <divisi/trial_lab.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace {
using Json = nlohmann::json;

void require(bool value, std::string_view message) {
    if (!value) throw std::runtime_error(std::string(message));
}

[[nodiscard]] std::string_view trialErrorCodeName(divisi::TrialLabErrorCode code) noexcept {
    using divisi::TrialLabErrorCode;
    switch (code) {
    case TrialLabErrorCode::invalidRequest: return "invalidRequest";
    case TrialLabErrorCode::unsupportedSelection: return "unsupportedSelection";
    case TrialLabErrorCode::missingAsset: return "missingAsset";
    case TrialLabErrorCode::staleSnapshot: return "staleSnapshot";
    case TrialLabErrorCode::notAuthorized: return "notAuthorized";
    case TrialLabErrorCode::faustFailure: return "faustFailure";
    case TrialLabErrorCode::referenceFailure: return "referenceFailure";
    case TrialLabErrorCode::cancelled: return "cancelled";
    case TrialLabErrorCode::resourceLimit: return "resourceLimit";
    case TrialLabErrorCode::artifactFailure: return "artifactFailure";
    }
    return "unknown";
}

[[nodiscard]] std::string safeTrialErrorSummary(const divisi::TrialLabError& error) {
    std::string summary(trialErrorCodeName(error.code));
    // These Faust messages are fixed status text; omit other free-form diagnostics
    // which could contain project paths or identifiers.
    if (error.code != divisi::TrialLabErrorCode::faustFailure &&
        error.code != divisi::TrialLabErrorCode::resourceLimit) return summary;
    if (error.message.size() > 160U ||
        error.message.find_first_of("/\\\r\n") != std::string::npos) return summary;
    if (std::any_of(error.message.begin(), error.message.end(), [](unsigned char c) {
            return c < 0x20U || c == 0x7fU;
        })) return summary;
    summary += ": ";
    summary += error.message;
    return summary;
}

struct Scratch {
    std::filesystem::path root;
    std::filesystem::path sourceShort;
    std::filesystem::path sourceCandidate;
    std::filesystem::path sourceReference;
    std::filesystem::path pack;
    std::filesystem::path unpacked;

    Scratch() {
        root = std::filesystem::temp_directory_path() /
            ("divisi-p4-trial-" + std::to_string(static_cast<unsigned long long>(::getpid())));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        sourceShort = root / "short.wav";
        sourceCandidate = root / "candidate.wav";
        sourceReference = root / "reference.wav";
        pack = root / "trial.divisipack";
        unpacked = root / "unpacked.divisi";
    }
    ~Scratch() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    [[nodiscard]] std::filesystem::path project() const { return root / "project.divisi"; }
};

void writeWav(const std::filesystem::path& path, const std::vector<divisi::Stereo>& samples) {
    auto result = divisi::WavWriter::open(path, divisi::WavOptions{
        .sampleRate = 48'000, .encoding = divisi::WavEncoding::float32,
        .maxFrames = samples.size(), .overwrite = false,
    });
    require(result.has_value(), "fixture WAV writer open failed");
    auto writer = std::move(*result);
    const auto written = writer.write(samples);
    require(written.has_value(), "fixture WAV write failed");
    const auto closed = writer.close();
    require(closed.has_value(), "fixture WAV close failed");
}

[[nodiscard]] std::vector<divisi::Stereo> signal(std::size_t frames, bool reference) {
    std::vector<divisi::Stereo> result;
    result.reserve(frames);
    std::uint32_t state = 0x1234abcdU;
    for (std::size_t frame = 0; frame < frames; ++frame) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        const double noise = (static_cast<double>(state) / 4294967295.0 - 0.5) * 0.08;
        const double time = static_cast<double>(frame) / 48'000.0;
        const double envelope = 0.35 + 0.65 * std::sin(3.141592653589793 *
            static_cast<double>(frame) / static_cast<double>(frames));
        const double low = 0.18 * std::sin(2.0 * 3.141592653589793 * 173.0 * time);
        const double mid = 0.055 * std::sin(2.0 * 3.141592653589793 * 867.0 * time);
        const double high = reference
            ? 0.16 * std::sin(2.0 * 3.141592653589793 * 6'000.0 * time) : 0.0;
        const float sample = static_cast<float>((low + mid + high + noise) * envelope);
        result.push_back({sample, sample * 0.91F});
    }
    return result;
}

void createBranch(divisi::Session& session, const divisi::ClientContext& client,
                  std::string_view name) {
    const auto response = session.dispatch(Json{
        {"jsonrpc", "2.0"}, {"id", std::string("branch-") + std::string(name)},
        {"method", "branch"}, {"params", {
            {"name", std::string(name)}, {"source_branch", "main"},
            {"idempotency_key", std::string("p4-trial-branch-") + std::string(name)}}},
    }, client);
    require(response.contains("result"), "could not create explicit trial branch: " + response.dump());
}

void changeProjectTempo(divisi::Session& session, const divisi::ClientContext& client,
                        double bpm) {
    const divisi::Project before = session.snapshot(client, "main");
    const std::string key = "p4-trial-tempo-" + std::to_string(static_cast<int>(bpm));
    Json editParams = Json::object();
    editParams["branch"] = "main";
    editParams["base_revision"] = before.revisionId;
    editParams["idempotency_key"] = key + "-stage";
    editParams["ops"] = Json::array({Json{{"op", "tempo.set"}, {"bpm", bpm}}});
    const auto staged = session.dispatch(Json{
        {"jsonrpc", "2.0"}, {"id", key + "-edit"}, {"method", "edit"},
        {"params", std::move(editParams)},
    }, client);
    require(staged.contains("result"), "could not stage project tempo change");
    Json commitParams = Json::object();
    commitParams["branch"] = "main";
    commitParams["transaction_id"] = staged.at("result").at("transaction_id");
    commitParams["expected_head"] = before.revisionId;
    commitParams["idempotency_key"] = key + "-commit";
    const auto committed = session.dispatch(Json{
        {"jsonrpc", "2.0"}, {"id", key + "-commit"}, {"method", "commit"},
        {"params", std::move(commitParams)},
    }, client);
    require(committed.contains("result"), "could not commit project tempo change");
}

[[nodiscard]] divisi::AudioClipImportRequest importRequest(
    const std::filesystem::path& source, divisi::Session& session,
    const divisi::ClientContext& client, std::string branch = "main",
    bool reference = false) {
    divisi::AudioClipImportRequest request;
    request.sourcePath = source;
    request.branch = std::move(branch);
    request.expectedHead = session.snapshot(client, request.branch).revisionId;
    request.referenceTrack = reference;
    return request;
}

[[nodiscard]] const divisi::Clip& clipById(const divisi::Project& project,
                                           std::string_view id) {
    const auto found = std::find_if(project.clips.begin(), project.clips.end(),
        [id](const divisi::Clip& clip) { return clip.id == id; });
    if (found == project.clips.end()) throw std::runtime_error("expected clip was not found");
    return *found;
}

void testPreparationGuards(divisi::Session& session, const divisi::ClientContext& client,
                           const Scratch& scratch, const divisi::SessionResult& shortImport) {
    const divisi::Project mainSnapshot = session.snapshot(client, "main");
    divisi::FaustTrialRequest request;
    request.branch = "main";
    request.expectedHead = mainSnapshot.revisionId;
    request.trackId = shortImport.trackId;
    request.clipId = shortImport.clipId;
    request.source = "gain = hslider(\"gain\", 1, 0, 2, 0.01); process = _ * gain, _ * gain;";
    request.explicitlyAuthorized = true;
    const auto mainResult = divisi::prepare_faust_trial(mainSnapshot, session.projectRoot(), request);
    require(!mainResult && mainResult.error().code == divisi::TrialLabErrorCode::invalidRequest,
            "Faust prepare must reject main before compiling or creating authority");

    divisi::FaustTrialRequest mismatch = request;
    mismatch.branch = "trial-mismatch";
    createBranch(session, client, mismatch.branch);
    const divisi::Project trialSnapshot = session.snapshot(client, mismatch.branch);
    mismatch.expectedHead = trialSnapshot.revisionId;
    mismatch.preset = divisi::FaustLabPreset{1, std::string(64, '0'), {{"gain", 0.5}}};
    const auto mismatchResult = divisi::prepare_faust_trial(
        trialSnapshot, session.projectRoot(), mismatch);
    require(!mismatchResult && mismatchResult.error().code == divisi::TrialLabErrorCode::faustFailure,
            "source-mismatched Faust preset must fail closed");

    std::stop_source cancellation;
    cancellation.request_stop();
    divisi::FaustTrialRequest cancelled = mismatch;
    cancelled.preset.reset();
    const auto cancelledResult = divisi::prepare_faust_trial(
        trialSnapshot, session.projectRoot(), cancelled, cancellation.get_token());
    require(!cancelledResult && cancelledResult.error().code == divisi::TrialLabErrorCode::cancelled,
            "pre-cancelled Faust work must not run");

    divisi::Project transformedSnapshot = trialSnapshot;
    divisi::findClip(transformedSnapshot, mismatch.clipId)->gain = 0.75;
    const auto transformed = divisi::prepare_faust_trial(
        transformedSnapshot, session.projectRoot(), mismatch);
    require(!transformed && transformed.error().code == divisi::TrialLabErrorCode::unsupportedSelection,
            "clip gain transforms must be rejected rather than printed ambiguously");

    divisi::Project ambiguousSnapshot = trialSnapshot;
    auto* ambiguousClip = divisi::findClip(ambiguousSnapshot, mismatch.clipId);
    --ambiguousClip->sourceEndFrame;
    const auto ambiguous = divisi::prepare_faust_trial(
        ambiguousSnapshot, session.projectRoot(), mismatch);
    require(!ambiguous && ambiguous.error().code == divisi::TrialLabErrorCode::unsupportedSelection,
            "mismatched source/time duration must be rejected");

    divisi::Project badProvenanceSnapshot = trialSnapshot;
    const auto* sourceClip = divisi::findClip(badProvenanceSnapshot, mismatch.clipId);
    auto badAsset = std::find_if(badProvenanceSnapshot.assets.begin(), badProvenanceSnapshot.assets.end(),
        [sourceClip](const divisi::Asset& asset) { return sourceClip && asset.id == sourceClip->assetId; });
    require(badAsset != badProvenanceSnapshot.assets.end(), "source asset missing from provenance fixture");
    badAsset->contentHash[0] = badAsset->contentHash[0] == '0' ? '1' : '0';
    const auto badProvenance = divisi::prepare_faust_trial(
        badProvenanceSnapshot, session.projectRoot(), mismatch);
    require(!badProvenance && badProvenance.error().code == divisi::TrialLabErrorCode::missingAsset,
            "corrupted asset provenance must be rejected");

    // An explicit independent reference and one candidate are the only inputs
    // handed to the analyzer; no project-wide discovery or arrangement render.
    const auto candidateImport = session.importAudioClip(
        client, importRequest(scratch.sourceCandidate, session, client));
    require(candidateImport.ok, "candidate clip fixture import failed");
    const auto referenceImport = session.importAudioClip(
        client, importRequest(scratch.sourceReference, session, client, "main", true));
    require(referenceImport.ok, "reference clip fixture import failed");
    createBranch(session, client, "trial-reference");
    const divisi::Project referenceSnapshot = session.snapshot(client, "trial-reference");
    divisi::ReferenceTrialRequest searchRequest;
    searchRequest.branch = "trial-reference";
    searchRequest.expectedHead = referenceSnapshot.revisionId;
    searchRequest.referenceClipId = referenceImport.clipId;
    searchRequest.candidateClipIds = {candidateImport.clipId};
    searchRequest.options.maximumAlignmentOffsetMs = 0;
    const divisi::analysis::BeatRange firstBeat{0.0, 1.0, 24'000.0};
    searchRequest.referenceFirstDownbeatFrame = 0;
    searchRequest.referenceBeatRange = firstBeat;
    searchRequest.candidateAlignments[candidateImport.clipId] =
        divisi::ReferenceClipAlignment{0, firstBeat, std::nullopt};
    changeProjectTempo(session, client, 240.0);
    createBranch(session, client, "trial-reference-bpm");
    const divisi::Project bpmSnapshot = session.snapshot(client, "trial-reference-bpm");
    const auto& referenceAt120 = clipById(referenceSnapshot, referenceImport.clipId);
    const auto& referenceAt240 = clipById(bpmSnapshot, referenceImport.clipId);
    require(referenceAt120.timebase == divisi::ClipTimebase::absolute &&
            referenceAt240.timebase == divisi::ClipTimebase::absolute &&
            referenceAt120.absoluteFrameAnchor == referenceAt240.absoluteFrameAnchor &&
            referenceAt120.absoluteDurationFrames == referenceAt240.absoluteDurationFrames,
            "BPM edits must preserve the imported absolute clip frame interval");
    auto bpmRequest = searchRequest;
    bpmRequest.branch = "trial-reference-bpm";
    bpmRequest.expectedHead = bpmSnapshot.revisionId;
    const auto bpmSearch = divisi::prepare_reference_trial(
        bpmSnapshot, session.projectRoot(), bpmRequest);
    require(bpmSearch.has_value(),
            "absolute imported clips must remain analyzable after a BPM change");
    divisi::Project gainedSnapshot = referenceSnapshot;
    divisi::findClip(gainedSnapshot, referenceImport.clipId)->gain = 0.75;
    divisi::findClip(gainedSnapshot, candidateImport.clipId)->gain = 0.5;
    const auto gainedSearch = divisi::prepare_reference_trial(
        gainedSnapshot, session.projectRoot(), searchRequest);
    require(gainedSearch.has_value(),
            "reference analysis must honor finite static clip gains without rejecting selection");
    const auto& gainedMatch = gainedSearch->report().search.rankedCandidates.front();
    require(gainedMatch.alignment && gainedMatch.alignment->downbeatAnchored &&
            gainedMatch.alignment->candidateMinusReferenceFrames == 0 &&
            gainedMatch.confidence > 0.0,
            "reference anchors and beat-range controls must reach analysis with gained clips");
    divisi::Project loopedSnapshot = referenceSnapshot;
    divisi::findClip(loopedSnapshot, candidateImport.clipId)->loop = true;
    const auto loopedSearch = divisi::prepare_reference_trial(
        loopedSnapshot, session.projectRoot(), searchRequest);
    require(!loopedSearch &&
            loopedSearch.error().code == divisi::TrialLabErrorCode::unsupportedSelection,
            "looped clips must remain rejected until playback-duration loop rendering is modeled");
    auto adjustedRequest = searchRequest;
    adjustedRequest.options.maximumAlignmentOffsetMs = 1'000;
    adjustedRequest.candidateAlignments[candidateImport.clipId].alignmentAdjustmentFrames = 960;
    const auto adjustedSearch = divisi::prepare_reference_trial(
        referenceSnapshot, session.projectRoot(), adjustedRequest);
    require(adjustedSearch.has_value(),
            "explicit manual alignment adjustment must be accepted on selected candidates");
    const auto& adjustedMatch = adjustedSearch->report().search.rankedCandidates.front();
    require(adjustedMatch.alignment &&
            adjustedMatch.alignment->candidateMinusReferenceFrames == 960,
            "manual alignment adjustment must change the returned candidate frame offset");
    auto search = divisi::prepare_reference_trial(
        referenceSnapshot, session.projectRoot(), searchRequest);
    require(search.has_value(), "explicit reference selection failed to analyze");
    auto& forgedReport = const_cast<divisi::ReferenceTrialReport&>(search->report());
    forgedReport.search.rankedCandidates.front().confidence += 0.01;
    const auto forgedApply = session.applyReferenceTrial(client, std::move(*search),
        candidateImport.clipId, candidateImport.trackId, referenceSnapshot.revisionId);
    require(!forgedApply.ok && forgedApply.code == "INVALID_TRIAL",
            "forged reference confidence must not grant proposal authority");

    createBranch(session, client, "trial-reference-stale");
    const divisi::Project staleReferenceSnapshot = session.snapshot(client, "trial-reference-stale");
    divisi::ReferenceTrialRequest staleSearchRequest = searchRequest;
    staleSearchRequest.branch = "trial-reference-stale";
    staleSearchRequest.expectedHead = staleReferenceSnapshot.revisionId;
    auto staleProposal = divisi::prepare_reference_trial(
        staleReferenceSnapshot, session.projectRoot(), staleSearchRequest);
    require(staleProposal.has_value(), "stale-head reference proposal fixture failed");
    const auto changedReferenceHead = session.importAudioClip(client,
        importRequest(scratch.sourceCandidate, session, client, "trial-reference-stale"));
    require(changedReferenceHead.ok, "stale reference head fixture edit failed");
    const auto staleReferenceApply = session.applyReferenceTrial(client, std::move(*staleProposal),
        candidateImport.clipId, candidateImport.trackId, staleReferenceSnapshot.revisionId);
    require(!staleReferenceApply.ok && staleReferenceApply.code == "STALE_REVISION",
            "reference proposal must reject a stale trial branch head");

    auto verifiedSearch = divisi::prepare_reference_trial(
        referenceSnapshot, session.projectRoot(), searchRequest);
    require(verifiedSearch.has_value(), "explicit reference selection could not be repeated");
    const auto& report = verifiedSearch->report();
    require(report.search.referenceId == referenceImport.clipId &&
            report.search.algorithmVersion == 2 &&
            report.search.rankedCandidates.size() == 1U &&
            report.search.rankedCandidates.front().candidateId == candidateImport.clipId,
            "reference report escaped the explicit selected clip IDs");
    const auto& match = report.search.rankedCandidates.front();
    require(match.alignment && match.alignment->candidateMinusReferenceFrames == 0,
            "fixed synthetic fixture must report exact zero-offset selection alignment");
    require(match.usableForTimbreProposal && !match.timbreProposal.bands.empty(),
            "deterministic aligned synthetic fixture must yield a bounded mastering proposal");
    require(match.confidence > 0.0 && match.confidence <= 1.0,
            "reference match must expose a bounded evidence confidence");
    require(std::all_of(match.timbreProposal.bands.begin(), match.timbreProposal.bands.end(),
        [](const divisi::analysis::TimbreBandSuggestion& band) {
            return band.centerHz >= 20.0 && band.centerHz <= 20'000.0 &&
                   band.gainDb >= -6.0 && band.gainDb <= 6.0 &&
                   band.q >= 0.25 && band.q <= 4.0;
        }), "reference preview band parameters must honor mastering catalog bounds");
    const auto applied = session.applyReferenceTrial(client, std::move(*verifiedSearch),
        candidateImport.clipId, candidateImport.trackId, referenceSnapshot.revisionId);
    require(applied.ok && !applied.deviceId.empty(),
            "explicit usable reference proposal must create a catalog mastering device");
    const divisi::Project afterApply = session.snapshot(client, "trial-reference");
    const auto device = std::find_if(afterApply.devices.begin(), afterApply.devices.end(),
        [&](const divisi::Device& item) { return item.id == applied.deviceId; });
    require(device != afterApply.devices.end() && device->kind == "mastering",
            "reference apply must use the normal mastering device.create path");
    const auto undone = session.undo(client, "trial-reference");
    require(undone.ok, "reference mastering apply must be undoable");
    const divisi::Project afterUndo = session.snapshot(client, "trial-reference");
    require(std::none_of(afterUndo.devices.begin(), afterUndo.devices.end(),
        [&](const divisi::Device& item) { return item.id == applied.deviceId; }),
        "undo must remove the explicitly applied mastering device");
    const auto redone = session.redo(client, "trial-reference");
    require(redone.ok, "reference mastering apply must be redoable");
    const divisi::Project afterRedo = session.snapshot(client, "trial-reference");
    require(std::any_of(afterRedo.devices.begin(), afterRedo.devices.end(),
        [&](const divisi::Device& item) { return item.id == applied.deviceId; }),
        "redo must restore the explicitly applied mastering device");
}

void testPreparedFlow(divisi::Session& session, const divisi::ClientContext& client,
                      const Scratch& scratch, const divisi::SessionResult& imported,
                      bool runtimeReady) {
    createBranch(session, client, "trial-stale");
    const divisi::Project staleSnapshot = session.snapshot(client, "trial-stale");
    divisi::FaustTrialRequest request;
    request.branch = "trial-stale";
    request.expectedHead = staleSnapshot.revisionId;
    request.trackId = imported.trackId;
    request.clipId = imported.clipId;
    request.source = "gain = hslider(\"gain\", 1, 0, 2, 0.01); process = _ * gain, _ * gain;";
    request.explicitlyAuthorized = true;
    request.limits.maxFrames = 4096;
    if (runtimeReady) {
        auto stalePrepared = divisi::prepare_faust_trial(
            staleSnapshot, session.projectRoot(), request);
        if (!stalePrepared) {
            throw std::runtime_error("verified Faust test could not prepare on a trial branch [" +
                safeTrialErrorSummary(stalePrepared.error()) + "]");
        }
        require(stalePrepared->report().stateRoundTripVerified &&
                stalePrepared->report().sourceSha256 == stalePrepared->report().preset.sourceSha256 &&
                !stalePrepared->report().faustVersion.empty() &&
                !stalePrepared->report().cxxVersion.empty() &&
                !stalePrepared->report().bubblewrapVersion.empty() &&
                !stalePrepared->report().parameters.empty() && !stalePrepared->preview().empty(),
                "successful Faust prepare must expose source, dependency versions, and state-round-trip verified controls");
        auto decimalPreset = stalePrepared->report().preset;
        require(!decimalPreset.parameters.empty(), "verified source preset has no parameters");
        decimalPreset.parameters.front().value = 1.2;
        const auto canonicalOnePointTwo = divisi::canonicalFaustLabValue(1.2);
        require(canonicalOnePointTwo.has_value(), "1.2 must be representable as a bounded Faust control");
        request.preset = decimalPreset;
        const auto movedHeadImport = session.importAudioClip(
            client, importRequest(scratch.sourceShort, session, client, "trial-stale"));
        require(movedHeadImport.ok, "stale-head fixture edit failed");
        const auto staleCommit = session.commitFaustTrial(
            client, std::move(*stalePrepared), request.expectedHead);
        require(!staleCommit.ok && staleCommit.code == "STALE_REVISION",
                "prepared Faust print must reject a changed trial branch head");

        createBranch(session, client, "trial-print");
        const divisi::Project printSnapshot = session.snapshot(client, "trial-print");
        request.branch = "trial-print";
        request.expectedHead = printSnapshot.revisionId;
        auto prepared = divisi::prepare_faust_trial(printSnapshot, session.projectRoot(), request);
        if (!prepared) {
            throw std::runtime_error("verified Faust print could not prepare [" +
                safeTrialErrorSummary(prepared.error()) + "]");
        }
        require(!prepared->report().preset.parameters.empty() &&
                prepared->report().preset.parameters.front().value == *canonicalOnePointTwo,
                "decimal 1.2 preset must be canonicalized to the verified float32 state");
        const std::string originalAssetId = imported.assetId;
        const auto printed = session.commitFaustTrial(
            client, std::move(*prepared), request.expectedHead);
        require(printed.ok && printed.clipId == imported.clipId && !printed.assetId.empty() &&
                printed.assetId != originalAssetId && !printed.contentHash.empty(),
                "print must replace the selected clip with a managed PCM asset");
        const divisi::Project printedSnapshot = session.snapshot(client, "trial-print");
        const auto recipe = divisi::read_faust_trial_recipe(clipById(printedSnapshot, imported.clipId));
        require(recipe && recipe->stateRoundTripVerified && recipe->originalAssetId == originalAssetId &&
                recipe->frozenAssetSha256 == printed.contentHash && recipe->source == request.source &&
                !recipe->faustVersion.empty() && !recipe->cxxVersion.empty() &&
                !recipe->bubblewrapVersion.empty() &&
                !recipe->preset.parameters.empty() &&
                recipe->preset.parameters.front().value == *canonicalOnePointTwo,
                "printed clip must retain verified tool versions, canonical preset, and inert source metadata");
        divisi::Clip legacyClip = clipById(printedSnapshot, imported.clipId);
        Json legacyRecipe = Json::parse(legacyClip.extensions.rawValues.at("trial_faust"));
        legacyRecipe.erase("bubblewrap_version");
        legacyClip.extensions.rawValues["trial_faust"] = legacyRecipe.dump();
        const auto legacyDecoded = divisi::read_faust_trial_recipe(legacyClip);
        require(legacyDecoded && legacyDecoded->bubblewrapVersion.empty() &&
                legacyDecoded->source == recipe->source,
                "legacy Faust recipe without newly recorded bubblewrap version must remain readable and inert");
        const auto undone = session.undo(client, "trial-print");
        require(undone.ok && clipById(session.snapshot(client, "trial-print"), imported.clipId).assetId == originalAssetId,
                "undo of printed trial must restore the original managed clip");
        const auto redone = session.redo(client, "trial-print");
        require(redone.ok && clipById(session.snapshot(client, "trial-print"), imported.clipId).assetId == printed.assetId,
                "redo of printed trial must restore the managed print");
        require(session.selectBranch("trial-print", client).ok, "could not select the print trial branch");
        require(session.save(client).ok, "printed trial save failed");
    }
}

} // namespace

int main() {
    try {
        Scratch scratch;
        const auto shortSamples = signal(64, false);
        const auto candidateSamples = signal(24'000, false);
        const auto referenceSamples = signal(24'000, true);
        writeWav(scratch.sourceShort, shortSamples);
        writeWav(scratch.sourceCandidate, candidateSamples);
        writeWav(scratch.sourceReference, referenceSamples);

        auto session = divisi::Session::createDemo(scratch.project());
        require(session != nullptr, "could not create trial test repository");
        const divisi::ClientContext client = divisi::ClientContext::trustedStudio();
        auto imported = session->importAudioClip(client, importRequest(scratch.sourceShort, *session, client));
        require(imported.ok, "short test clip import failed");
        testPreparationGuards(*session, client, scratch, imported);

        const auto dependencies = divisi::inspectFaustLabDependencies();
        const bool runtimeReady = dependencies.ready();
        if (!runtimeReady) {
            std::cout << "SKIP: Faust/bwrap worker dependencies are not all available; "
                         "guard and local reference-selection tests passed\n";
            return 77;
        }
        testPreparedFlow(*session, client, scratch, imported, true);
        session.reset();
        session = divisi::Session::open(scratch.project());
        require(session != nullptr, "saved trial project did not reopen");
        const auto reopenedSnapshot = session->snapshot(client, "trial-print");
        const auto reopenedRecipe = divisi::read_faust_trial_recipe(
            clipById(reopenedSnapshot, imported.clipId));
        require(reopenedRecipe && reopenedRecipe->source.find("process =") != std::string::npos &&
                !reopenedRecipe->faustVersion.empty() && !reopenedRecipe->cxxVersion.empty() &&
                !reopenedRecipe->bubblewrapVersion.empty(),
                "reopening must recover inert Faust recipe data without compiling it");
        divisi::PackOptions packOptions;
        packOptions.branches = {"trial-print"};
        packOptions.includeHistory = true;
        const auto packed = divisi::createPack(scratch.project(), scratch.pack, packOptions);
        require(packed.portable, "trial pack was not portable");
        session.reset();
        const auto unpacked = divisi::unpackPack(packed.artifact, scratch.unpacked);
        require(unpacked.portable, "trial pack did not unpack portably");
        session = divisi::Session::open(scratch.unpacked);
        require(session != nullptr, "packed trial project did not open");
        const auto packedSnapshot = session->snapshot(client, "trial-print");
        const auto packedRecipe = divisi::read_faust_trial_recipe(
            clipById(packedSnapshot, imported.clipId));
        require(packedRecipe && packedRecipe->source == reopenedRecipe->source &&
                packedRecipe->frozenAssetSha256 == reopenedRecipe->frozenAssetSha256 &&
                packedRecipe->faustVersion == reopenedRecipe->faustVersion &&
                packedRecipe->cxxVersion == reopenedRecipe->cxxVersion &&
                packedRecipe->bubblewrapVersion == reopenedRecipe->bubblewrapVersion,
                "pack/reopen must preserve frozen print, tool-version provenance, and inert recipe data");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "P4 trial flow failed: " << error.what() << '\n';
        return 1;
    }
}
