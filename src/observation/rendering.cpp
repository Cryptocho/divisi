#include "rendering.hpp"

#include <divisi/analysis.hpp>
#include <divisi/engine.hpp>
#include <divisi/external.hpp>
#include <divisi/freeze.hpp>
#include <divisi/media.hpp>
#include <divisi/observation_views.hpp>
#include <divisi/timeline_clock.hpp>

#include <cairo/cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace divisi::observation::detail {
namespace {

constexpr std::uint32_t kRenderBlockFrames = 512;

struct OfflineFaultCheck {
    bool faulted{};
    bool queueOverflow{};
    std::uint8_t code{};
};

[[nodiscard]] OfflineFaultCheck drainOfflineFaults(Engine& engine, std::uint64_t& dropsSeen) noexcept {
    OfflineFaultCheck result;
    EngineFault fault;
    while (engine.consume_fault(fault)) {
        if (!result.faulted) result.code = fault.code;
        result.faulted = true;
    }
    const std::uint64_t dropped = engine.dropped_faults();
    result.queueOverflow = dropped > dropsSeen;
    dropsSeen = dropped;
    return result;
}

[[nodiscard]] std::string offlineFaultMessage(const OfflineFaultCheck& fault) {
    std::string message = "offline DSP fault detected";
    if (fault.code != 0)
        message += " (code " + std::to_string(static_cast<unsigned>(fault.code)) + ")";
    if (fault.queueOverflow) message += " (fault queue overflow)";
    return message;
}


void rejectObservationCacheAssets(const Project& project, const std::filesystem::path& root) {
    std::error_code error;
    const auto canonicalRoot = std::filesystem::canonical(root, error);
    if (error) return;
    error.clear();
    const auto cache = std::filesystem::canonical(canonicalRoot / ".observation-cache", error);
    const bool cacheExists = !error;
    for (const auto& asset : project.assets) {
        const std::filesystem::path uri(asset.uri);
        for (const auto& component : uri) {
            if (component == ".observation-cache")
                throw std::runtime_error("project assets may not reference private observation artifacts");
        }
        error.clear();
        const auto resolved = std::filesystem::canonical(uri.is_absolute() ? uri : canonicalRoot / uri, error);
        if (!error && cacheExists && isWithin(cache, resolved))
            throw std::runtime_error("project assets may not reference private observation artifacts");
    }
}

[[nodiscard]] long double beatValue(const MusicalTime& time) noexcept {
    if (time.denominator == 0) return 0.0L;
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

[[nodiscard]] Json musicalRange(const TimelineClock& clock, std::uint64_t startFrame,
                                std::uint64_t endFrame) {
    if (!clock.time_at_frame(startFrame) || !clock.time_at_frame(endFrame))
        throw std::overflow_error("observation frame range cannot be represented on the project timeline");
    const auto start = clock.at_frame(startFrame);
    const auto end = clock.at_frame(endFrame);
    const auto startBar = clock.bar_at_qn(start.qn);
    const auto endBar = clock.bar_at_qn(end.qn);
    const auto position = [](const TimelineClock::Position& time,
                             const TimelineClock::BarPosition& bar) {
        return Json{{"qn", static_cast<double>(time.qn)}, {"bar", bar.bar}, {"beat", bar.beat},
                    {"fraction", static_cast<double>(bar.fraction)}, {"bpm", time.bpm}};
    };
    return Json{{"space", "quarter_notes"}, {"sample_rate", clock.sample_rate()},
                {"frame_start", startFrame}, {"frame_end", endFrame},
                {"start", position(start, startBar)}, {"end", position(end, endBar)}};
}

[[nodiscard]] std::string errorText(const MediaError& error) {
    return error.message.empty() ? "media operation failed" : error.message;
}

struct OriginalSourcesChoice {
    bool required{};
    std::string reason;
};

[[nodiscard]] OriginalSourcesChoice chooseOriginalSources(
    const Project& project, std::uint32_t sampleRate, std::uint64_t renderSeed,
    std::optional<std::uint64_t> exclusiveEnd, std::string_view forcedReason) {
    OriginalSourcesChoice choice;
    choice.required = requiresOriginalFreezeSources(
        project, sampleRate, renderSeed, exclusiveEnd, !forcedReason.empty());
    if (!choice.required) return choice;
    const auto appendReason = [&choice](std::string_view reason) {
        if (reason.empty()) return;
        if (!choice.reason.empty()) choice.reason.push_back(';');
        choice.reason.append(reason);
    };
    for (const Track& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const TrackFreeze& binding = *track.preFaderFreeze;
        if (binding.sampleRate != sampleRate) appendReason("sample_rate_mismatch");
        if (binding.seed != renderSeed) appendReason("render_seed_mismatch");
        if (exclusiveEnd && *exclusiveEnd < binding.programEndFrame)
            appendReason("finite_end_before_frozen_program_end");
    }
    appendReason(forcedReason);
    if (choice.reason.empty()) appendReason("frozen_source_render_required");
    return choice;
}

[[nodiscard]] bool soloChangesFrozenSourceInputs(
    const Project& project, std::span<const std::string> soloTrackIds) {
    for (const Track& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const FreezeDependencyClosure closure = deriveFreezeDependencyClosure(project, track.id);
        if (!closure.supported) return !soloTrackIds.empty();
        for (const std::string& soloTrackId : soloTrackIds) {
            if (soloTrackId != track.id &&
                std::find(closure.sourceTrackIds.begin(), closure.sourceTrackIds.end(), soloTrackId) !=
                    closure.sourceTrackIds.end()) return true;
        }
    }
    return false;
}

[[nodiscard]] bool isInternalSourceTap(const Project& project, std::string_view tapId) {
    if (tapId.ends_with("/dry")) return true;
    const std::size_t slash = tapId.find('/');
    const std::string_view nodeId = tapId.substr(0, slash);
    return std::any_of(project.devices.begin(), project.devices.end(),
        [nodeId](const Device& device) { return device.id == nodeId; });
}

} // namespace

class OfflineRenderer {
    struct ProbeCapture {
        std::string id;
        ProbeValueKind kind{ProbeValueKind::stereo};
        ProbeHandle handle{};
        std::uint64_t count{};
        std::uint64_t droppedFrames{};
        double leftPeak{};
        double rightPeak{};
        double leftSquareSum{};
        double rightSquareSum{};
        double scalarMin{std::numeric_limits<double>::infinity()};
        double scalarMax{-std::numeric_limits<double>::infinity()};
        double scalarSum{};
        double scalarSquareSum{};
        std::vector<ProbeSample> preview;
        std::vector<ProbeSample> envelopePoints;
    };

    struct RenderedWindow {
        DecodedAssets decodedAssets;
        std::vector<AudioAssetView> assetViews;
        std::unique_ptr<Engine> engine;
        std::vector<Stereo> pcm;
        std::vector<ProbeCapture> probes;
        bool scalarPrimary{};
        std::optional<std::size_t> primaryProbeIndex;
        std::uint32_t sampleRate{};
        std::uint64_t startFrame{};
        std::uint64_t endFrame{};
        std::uint32_t delayCompensationFrames{};
        bool renderingOriginalSources{};
        std::string originalSourcesReason;
    };

    struct SignalSelection {
        std::string kind;
        std::string tapId;
        std::string probeId;
        std::vector<std::string> soloTrackIds;
        bool probe{};
    };

public:
    OfflineRenderer(const RenderInput& input, const ObservationProviderOptions& options,
                    RenderBridge& bridge)
        : job_(input), options_(options), bridge_(bridge) {}

    [[nodiscard]] RenderResult execute() {
        Json result;
        if (job_.method == "listen") result = renderListen(job_);
        else if (job_.method == "observe") result = renderObserve(job_);
        else if (job_.method == "analyze") result = renderAnalyze(job_);
        else if (job_.method == "compare") result = renderCompare(job_);
        else throw std::runtime_error("unsupported observation render method");
        return {std::move(result), std::move(audition_)};
    }

private:
    [[nodiscard]] std::uint32_t chosenSampleRate(const Json& params,
                                                  const Project& project) const {
        if (const auto sampleRate = unsignedInteger(params, "sample_rate"))
            return static_cast<std::uint32_t>(*sampleRate);
        return std::clamp(project.sampleRate, options_.minimumSampleRate,
                          options_.maximumSampleRate);
    }

    [[nodiscard]] Json provenance(const RenderInput& job, std::uint32_t sampleRate,
                                  std::uint64_t startFrame, std::uint64_t endFrame,
                                  std::string signalPoint, std::string mediaMode,
                                  double gainDb,
                                  std::optional<std::uint32_t> delayCompensationFrames,
                                  bool renderingOriginalSources,
                                  std::string_view originalSourcesReason) const {
        Json value{{"observation_id", job.id}, {"project_id", job.snapshot.id},
                   {"revision", job.snapshot.revisionId},
                   {"branch", stringValue(job.params, "branch")},
                   {"sample_rate", sampleRate}, {"frame_start", startFrame},
                   {"frame_end", endFrame}, {"signal_point", std::move(signalPoint)},
                   {"channels", 2}, {"channel_layout", "stereo"},
                   {"delay_compensation_frames", delayCompensationFrames
                        ? Json(*delayCompensationFrames) : Json(nullptr)},
                   {"gain_db", gainDb},
                   {"render_mode", "offline"}, {"media_mode", std::move(mediaMode)}};
        value["rendering_original_sources"] = renderingOriginalSources;
        value["original_sources_reason"] = originalSourcesReason.empty()
            ? Json(nullptr) : Json(originalSourcesReason);
        if (!job.snapshot.revisionId.empty()) value["candidate_revision"] = job.snapshot.revisionId;
        return value;
    }

    const RenderInput& job_;
    const ObservationProviderOptions& options_;
    RenderBridge& bridge_;
    std::shared_ptr<const AuditionGroup> audition_;

    [[nodiscard]] SignalSelection chooseSignal(const Json& params, const Project& project) const {
        const Json& signal = params.at("signal");
        SignalSelection selected;
        selected.kind = stringValue(signal, "kind");
        if (selected.kind == "master") {
            selected.tapId = "master";
        } else if (selected.kind == "track") {
            if (signal.contains("track_ids")) {
                selected.tapId = "master";
                for (const auto& id : signal.at("track_ids")) {
                    selected.soloTrackIds.push_back(id.get<std::string>());
                }
            } else {
                selected.tapId = stringValue(signal, "track_id");
                if (boolean(signal, "solo", false)) selected.soloTrackIds.push_back(selected.tapId);
            }
        } else if (selected.kind == "bus") {
            selected.tapId = stringValue(signal, "bus_id");
            if (boolean(signal, "solo", false)) selected.soloTrackIds.push_back(selected.tapId);
        } else if (selected.kind == "device") {
            const std::string deviceId = stringValue(signal, "device_id");
            selected.tapId = stringValue(signal, "stage") == "before" ? deviceId + "/dry" : deviceId;
            if (boolean(signal, "solo", false)) {
                for (const auto& track : project.tracks) {
                    if (std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) != track.deviceIds.end()) {
                        selected.soloTrackIds.push_back(track.id);
                        break;
                    }
                }
            }
        } else if (selected.kind == "probe") {
            selected.probe = true;
            selected.probeId = stringValue(signal, "probe_id");
        }
        return selected;
    }
    [[nodiscard]] bool selectsReferenceSource(const Project& project,
                                               const SignalSelection& selected,
                                               const Json& params) const {
        if (isReferenceSourceId(project, selected.tapId) ||
            (selected.probe && isReferenceSourceId(project, selected.probeId))) return true;
        for (const std::string& id : selected.soloTrackIds) {
            if (isReferenceSourceId(project, id)) return true;
        }
        if (params.contains("taps")) {
            for (const Json& item : params.at("taps")) {
                if (item.is_string() && isReferenceSourceId(project, item.get<std::string>())) return true;
            }
        }
        return false;
    }
    void validateSourceSnapshot(const Project& project) const {
        const ValidationResult validation = validate(project);
        if (validation.ok()) return;
        const ValidationIssue& issue = validation.issues.front();
        throw std::runtime_error("offline graph compile failed: " + issue.path + ": " + issue.message);
    }

    [[nodiscard]] std::vector<std::uint64_t> previewOffsets(std::uint64_t frameCount,
                                                             std::size_t requested) const {
        const std::size_t count = std::min<std::uint64_t>(requested, frameCount);
        std::vector<std::uint64_t> offsets;
        offsets.reserve(count);
        if (count == 0) return offsets;
        if (count == 1) {
            offsets.push_back(0);
            return offsets;
        }
        for (std::size_t index = 0; index < count; ++index) {
            offsets.push_back(static_cast<std::uint64_t>(
                (static_cast<long double>(index) * static_cast<long double>(frameCount - 1)) /
                static_cast<long double>(count - 1)));
        }
        return offsets;
    }
    [[nodiscard]] bool isEnvelopeProbe(const Project& project, std::string_view id) const {
        if (id.ends_with("/envelope") || id.ends_with("/envelope2")) return true;
        if (id.ends_with("/out") && id.size() > 4) {
            const std::string deviceId(id.substr(0, id.size() - 4));
            const Device* device = findDevice(project, deviceId);
            return device && device->kind == "envelope";
        }
        return false;
    }

    template <class Sample>
    [[nodiscard]] Json probeSampleJson(const Sample& sample, ProbeValueKind kind,
                                       std::string_view sourceId) const {
        Json value = kind == ProbeValueKind::stereo
            ? Json::array({sample.stereo.l, sample.stereo.r}) : Json(sample.value);
        Json result{{"timeline_frame", sample.timelineFrame},
                    {"monotonic_frame", sample.monotonicFrame},
                    {"value", std::move(value)}};
        if (sourceId.find("/voice/") != std::string_view::npos) {
            result["voice_token"] = sample.voiceToken;
            result["channel"] = sample.channel;
            result["pitch"] = sample.pitch;
            result["active"] = sample.active;
            if constexpr (requires { sample.phase; }) result["phase"] = sample.phase;
        }
        return result;
    }

    [[nodiscard]] Json probeCaptureJson(const ProbeCapture& capture,
                                        std::uint32_t sampleRate, std::uint64_t startFrame,
                                        std::uint64_t endFrame,
                                        std::uint32_t delayCompensationFrames,
                                        bool renderingOriginalSources,
                                        std::string_view originalSourcesReason) const {
        Json summary;
        if (capture.kind == ProbeValueKind::stereo) {
            const double divisor = static_cast<double>(std::max<std::uint64_t>(1, capture.count));
            summary = {{"left_peak", capture.leftPeak}, {"right_peak", capture.rightPeak},
                       {"left_rms", std::sqrt(capture.leftSquareSum / divisor)},
                       {"right_rms", std::sqrt(capture.rightSquareSum / divisor)}};
        } else if (capture.count != 0) {
            const double divisor = static_cast<double>(capture.count);
            summary = {{"minimum", capture.scalarMin}, {"maximum", capture.scalarMax},
                       {"mean", capture.scalarSum / divisor},
                       {"rms", std::sqrt(capture.scalarSquareSum / divisor)}};
        } else {
            summary = Json::object();
        }
        Json result{{"probe_id", capture.id},
                    {"kind", capture.kind == ProbeValueKind::stereo ? "stereo" : "scalar"},
                    {"sample_rate", sampleRate}, {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", capture.count}, {"dropped_frames", capture.droppedFrames},
                    {"gain_applied", false}, {"summary", std::move(summary)}};
        result["delay_compensation_frames"] = delayCompensationFrames;
        result["rendering_original_sources"] = renderingOriginalSources;
        result["original_sources_reason"] = originalSourcesReason.empty()
            ? Json(nullptr) : Json(originalSourcesReason);
        if (!capture.preview.empty()) {
            Json preview = Json::array();
            for (const auto& sample : capture.preview) {
                preview.push_back(probeSampleJson(sample, capture.kind, capture.id));
            }
            result["sample_preview"] = std::move(preview);
        }
        return result;
    }
    [[nodiscard]] Json envelopeOutput(const Project& project, const RenderedWindow& rendered) const {
        Json probes = Json::array();
        for (const auto& capture : rendered.probes) {
            if (capture.kind != ProbeValueKind::scalar || !isEnvelopeProbe(project, capture.id)) continue;
            Json points = Json::array();
            for (const auto& sample : capture.envelopePoints) {
                points.push_back({{"frame", sample.timelineFrame}, {"timeline_frame", sample.timelineFrame},
                                  {"monotonic_frame", sample.monotonicFrame}, {"value", sample.value}});
            }
            probes.push_back({{"probe_id", capture.id}, {"unit", "normalized"},
                              {"algorithm_version", "graph-probe-v1"},
                              {"delay_compensation_frames", rendered.delayCompensationFrames},
                              {"rendering_original_sources", rendered.renderingOriginalSources},
                              {"original_sources_reason", rendered.originalSourcesReason.empty()
                                  ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                              {"points", std::move(points)}, {"gain_applied", false},
                              {"dropped_frames", capture.droppedFrames}});
        }
        if (probes.empty()) {
            throw std::runtime_error("outputs.envelope requires a requested supported scalar envelope probe");
        }
        return Json{{"probes", std::move(probes)}};
    }
    [[nodiscard]] RenderedWindow renderWindow(const RenderInput& job,
                                              const Project& project, const Json& params,
                                              std::uint32_t sampleRate, std::uint64_t startFrame,
                                              std::uint64_t endFrame,
                                              std::uint64_t totalAssetFrameLimit) {
        const std::uint64_t frameCount = endFrame - startFrame;
        if (frameCount == 0 || frameCount > options_.maximumDurationSeconds * sampleRate ||
            frameCount > options_.maximumTapAudioBytes / sizeof(Stereo)) {
            throw std::runtime_error("analysis window exceeds the bounded frame or PCM limit");
        }
        if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
        RenderedWindow rendered;
        rendered.sampleRate = sampleRate;
        rendered.startFrame = startFrame;
        rendered.endFrame = endFrame;
        rendered.pcm.resize(static_cast<std::size_t>(frameCount));
        const SignalSelection selected = chooseSignal(params, project);

        rejectObservationCacheAssets(project, job.root);
        validateSourceSnapshot(project);
        const bool includeReferences = boolean(params, "include_reference", false);
        std::optional<NonReferenceAudioProjection> projection;
        if (!includeReferences && !selectsReferenceSource(project, selected, params)) {
            projection = make_non_reference_audio_projection(project);
        }
        const Project& renderProject = projection && projection->project
            ? *projection->project : project;
        const AssetLoadOptions assetOptions{
             0U, options_.maxFramesPerAsset, totalAssetFrameLimit, false};
        auto decoded = projection
            ? load_project_assets(std::span<const Asset>(projection->assets), job.root, assetOptions)
            : load_project_assets(project, job.root, assetOptions);
        if (!decoded) throw std::runtime_error("asset preparation failed: " + errorText(decoded.error()));
        rendered.decodedAssets = std::move(*decoded);
        rendered.assetViews = make_audio_asset_views(rendered.decodedAssets);
        if (!bridge_.cooperate()) throw std::runtime_error("cancelled");

        std::vector<std::string> probeIds;
        std::set<std::string, std::less<>> uniqueProbeIds;
        if (selected.probe) {
            probeIds.push_back(selected.probeId);
            uniqueProbeIds.insert(selected.probeId);
        }
        if (params.contains("taps")) {
            for (const auto& item : params.at("taps")) {
                const std::string id = item.get<std::string>();
                if (uniqueProbeIds.insert(id).second) probeIds.push_back(id);
            }
        }
        if (probeIds.size() > options_.maximumProbeSources) {
            throw std::runtime_error("requested Graph probe count exceeds the configured limit");
        }
        std::vector<std::string_view> soloViews;
        soloViews.reserve(selected.soloTrackIds.size());
        for (const auto& id : selected.soloTrackIds) soloViews.emplace_back(id);
        std::vector<std::string_view> probeViews;
        probeViews.reserve(probeIds.size());
        for (const auto& id : probeIds) probeViews.emplace_back(id);
        std::string_view requestedTapView;
        EngineCompileOptions compileOptions;
        compileOptions.soloTrackIds = soloViews;
        compileOptions.includeReferenceTracks = includeReferences;
        compileOptions.assets = rendered.assetViews;
        compileOptions.probeSources = probeViews;
        if (!selected.probe && selected.tapId != "master") {
            requestedTapView = selected.tapId;
            compileOptions.requestedTapIds =
                std::span<const std::string_view>(&requestedTapView, 1);
        }
        EngineConfig config;
        config.sampleRate = static_cast<double>(sampleRate);
        config.maxFrames = kRenderBlockFrames;
        config.seed = unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        std::string forcedOriginalReason;
        if (soloChangesFrozenSourceInputs(project, selected.soloTrackIds)) {
            forcedOriginalReason = "solo_changes_frozen_source_inputs";
        }
        if (selected.probe || !probeIds.empty() || isInternalSourceTap(project, selected.tapId)) {
            if (!forcedOriginalReason.empty()) forcedOriginalReason.push_back(';');
            forcedOriginalReason += "internal_source_observation";
        }
        const OriginalSourcesChoice originalSources = chooseOriginalSources(
            project, sampleRate, config.seed, endFrame, forcedOriginalReason);
        compileOptions.renderOriginalSources = originalSources.required;
        rendered.renderingOriginalSources = originalSources.required;
        rendered.originalSourcesReason = originalSources.reason;
        std::string compileError;
        rendered.engine = Engine::compile(renderProject, config, compileOptions, &compileError);
        if (!rendered.engine) throw std::runtime_error("offline graph compile failed: " + compileError);
        rendered.delayCompensationFrames = rendered.engine->latency_frames();
        if (!bridge_.cooperate()) throw std::runtime_error("cancelled");

        const auto offsets = previewOffsets(frameCount,
            static_cast<std::size_t>(unsignedInteger(params, "tap_preview_points").value_or(0)));
        const bool wantsEnvelope = params.contains("outputs") && params.at("outputs").is_array() &&
            std::any_of(params.at("outputs").begin(), params.at("outputs").end(),
                [](const Json& item) { return item.is_string() && item.get<std::string>() == "envelope"; });
        const auto envelopeOffsets = wantsEnvelope ? previewOffsets(frameCount, 512) :
            std::vector<std::uint64_t>{};
        rendered.probes.reserve(probeIds.size());
        for (const auto& id : probeIds) {
            if (!rendered.engine->probe_supported(id)) {
                throw std::runtime_error("requested Graph probe is unsupported: " + id);
            }
            const ProbeHandle handle = rendered.engine->find_probe(id);
            if (!handle || !rendered.engine->subscribe_probe(handle)) {
                throw std::runtime_error("could not subscribe to requested Graph probe: " + id);
            }
            ProbeCapture capture;
            capture.id = id;
            capture.handle = handle;
            const ProbeBlockView initial = rendered.engine->probe_buffer(handle);
            capture.kind = initial.kind;
            capture.preview.reserve(offsets.size());
            if (capture.kind == ProbeValueKind::scalar && isEnvelopeProbe(project, id)) {
                capture.envelopePoints.reserve(envelopeOffsets.size());
            }
            if (selected.probe && id == selected.probeId) {
                rendered.primaryProbeIndex = rendered.probes.size();
                rendered.scalarPrimary = capture.kind == ProbeValueKind::scalar;
            }
            rendered.probes.push_back(std::move(capture));
        }
        if (!selected.probe) {
            const TapHandle tap = rendered.engine->find_tap(selected.tapId);
            if (!tap) throw std::runtime_error("requested engine tap is unavailable: " + selected.tapId);
        }

        if (!rendered.engine->prepare_playback(0, endFrame)) {
            throw std::runtime_error("offline engine playback preparation failed");
        }
        std::vector<float> left(kRenderBlockFrames);
        std::vector<float> right(kRenderBlockFrames);
        std::uint64_t faultDropsSeen{};
        std::uint64_t remaining = startFrame;
        std::uint64_t prerollRendered = 0;
        while (remaining > 0) {
            if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, kRenderBlockFrames));
            const bool renderedBlock = rendered.engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*rendered.engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline preroll render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            // Pre-roll is outside the requested window; consume each probe block
            // so Engine does not count it as dropped when the next block arrives.
            for (const auto& capture : rendered.probes) {
                static_cast<void>(rendered.engine->probe_buffer(capture.handle));
            }
            remaining -= frames;
            prerollRendered += frames;
            if ((prerollRendered % (kRenderBlockFrames * 64ULL)) < kRenderBlockFrames || remaining == 0) {
                bridge_.progress(0.05 + 0.15 * static_cast<double>(prerollRendered) /
                    static_cast<double>(std::max<std::uint64_t>(1, startFrame)));
            }
        }

        const std::string channel = stringValue(params, "channel", "stereo");
        const double gain = std::pow(10.0, number(params, "gain_db").value_or(0.0) / 20.0);
        const TapHandle selectedTap = selected.probe ? TapHandle{} : rendered.engine->find_tap(selected.tapId);
        std::uint64_t renderedFrames = 0;
        while (renderedFrames < frameCount) {
            if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                frameCount - renderedFrames, kRenderBlockFrames));
            const bool renderedBlock = rendered.engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*rendered.engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline engine render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            std::vector<ProbeBlockView> probeBlocks;
            probeBlocks.reserve(rendered.probes.size());
            for (auto& capture : rendered.probes) {
                const ProbeBlockView block = rendered.engine->probe_buffer(capture.handle);
                if (!block.subscribed || block.samples.size() != frames ||
                    block.kind != capture.kind || block.droppedFrames != 0) {
                    throw std::runtime_error("offline Graph probe did not provide a complete sample block");
                }
                capture.droppedFrames += block.droppedFrames;
                for (std::size_t index = 0; index < block.samples.size(); ++index) {
                    const ProbeSample& sample = block.samples[index];
                    if (capture.preview.size() < offsets.size() &&
                        offsets[capture.preview.size()] == renderedFrames + index) {
                        capture.preview.push_back(sample);
                    }
                    if (capture.envelopePoints.size() < envelopeOffsets.size() &&
                        !envelopeOffsets.empty() &&
                        envelopeOffsets[capture.envelopePoints.size()] == renderedFrames + index) {
                        capture.envelopePoints.push_back(sample);
                    }
                    if (capture.kind == ProbeValueKind::stereo) {
                        const double l = std::abs(static_cast<double>(sample.stereo.l));
                        const double r = std::abs(static_cast<double>(sample.stereo.r));
                        if (!std::isfinite(l) || !std::isfinite(r)) {
                            throw std::runtime_error("Graph probe produced non-finite stereo samples");
                        }
                        capture.leftPeak = std::max(capture.leftPeak, l);
                        capture.rightPeak = std::max(capture.rightPeak, r);
                        capture.leftSquareSum += l * l;
                        capture.rightSquareSum += r * r;
                    } else {
                        const double value = sample.value;
                        if (!std::isfinite(value)) throw std::runtime_error("Graph probe produced non-finite scalar samples");
                        capture.scalarMin = std::min(capture.scalarMin, value);
                        capture.scalarMax = std::max(capture.scalarMax, value);
                        capture.scalarSum += value;
                        capture.scalarSquareSum += value * value;
                    }
                    ++capture.count;
                }
                probeBlocks.push_back(block);
            }

            const auto primaryProbeBlock = rendered.primaryProbeIndex
                ? probeBlocks[*rendered.primaryProbeIndex] : ProbeBlockView{};
            std::span<const Stereo> tapFrames;
            if (!selected.probe && selected.tapId != "master") {
                tapFrames = rendered.engine->tap_buffer(selectedTap);
                if (tapFrames.size() != frames) {
                    throw std::runtime_error("engine tap did not provide the requested sample block");
                }
            }
            for (std::uint32_t index = 0; index < frames; ++index) {
                Stereo source{};
                if (selected.probe) {
                    if (primaryProbeBlock.kind == ProbeValueKind::scalar) continue;
                    source = primaryProbeBlock.samples[index].stereo;
                } else if (selected.tapId == "master") {
                    source = {left[index], right[index]};
                } else {
                    source = tapFrames[index];
                }
                Stereo converted{};
                if (channel == "left") converted = {source.l, source.l};
                else if (channel == "right") converted = {source.r, source.r};
                else if (channel == "mid") {
                    const float mid = (source.l + source.r) * 0.5F;
                    converted = {mid, mid};
                } else if (channel == "side") {
                    const float side = (source.l - source.r) * 0.5F;
                    converted = {side, side};
                } else converted = source;
                const double l = static_cast<double>(converted.l) * gain;
                const double r = static_cast<double>(converted.r) * gain;
                if (!std::isfinite(l) || !std::isfinite(r)) {
                    throw std::runtime_error("offline signal produced non-finite PCM");
                }
                rendered.pcm[static_cast<std::size_t>(renderedFrames + index)] =
                    {static_cast<float>(l), static_cast<float>(r)};
            }
            renderedFrames += frames;
            bridge_.progress(0.2 + 0.72 * static_cast<double>(renderedFrames) /
                static_cast<double>(frameCount));
        }
        return rendered;
    }
    [[nodiscard]] Json channelMetricsJson(const analysis::ChannelMetrics& value,
                                         std::string name) const {
        return Json{{"channel", std::move(name)}, {"peak", value.peak}, {"peak_dbfs", value.peakDbfs},
                    {"rms", value.rms}, {"rms_dbfs", value.rmsDbfs},
                    {"true_peak", value.truePeak}, {"true_peak_dbtp", value.truePeakDbtp}};
    }

    [[nodiscard]] Json analysisJson(const analysis::Analysis& value,
                                    std::uint64_t windowStartFrame) const {
        Json result{{"sample_rate", value.sampleRate}, {"frame_count", value.frameCount},
                    {"peak", value.peak}, {"peak_dbfs", value.peakDbfs},
                    {"rms", value.rms}, {"rms_dbfs", value.rmsDbfs},
                    {"true_peak", value.truePeak}, {"true_peak_dbtp", value.truePeakDbtp},
                    {"integrated_lufs", value.integratedLufs ? Json(*value.integratedLufs) : Json(nullptr)},
                    {"left_right_correlation", value.leftRightCorrelation
                        ? Json(*value.leftRightCorrelation) : Json(nullptr)},
                    {"mid_rms", value.midRms}, {"side_rms", value.sideRms},
                    {"side_to_mid_db", value.sideToMidDb}};
        result["channels"] = Json::array({channelMetricsJson(value.channels[0], "left"),
                                           channelMetricsJson(value.channels[1], "right")});
        Json bands = Json::array();
        for (const auto& band : value.bands) {
            bands.push_back({{"low_hz", band.lowHz}, {"high_hz", band.highHz},
                             {"left_power", band.leftPower}, {"right_power", band.rightPower},
                             {"left_dbfs", band.leftDbfs}, {"right_dbfs", band.rightDbfs}});
        }
        result["bands"] = std::move(bands);
        Json levels = Json::array();
        for (const auto& point : value.levels) {
            levels.push_back({{"start_frame", windowStartFrame + point.startFrame},
                              {"end_frame", windowStartFrame + point.endFrame},
                              {"offset_start_frame", point.startFrame},
                              {"offset_end_frame", point.endFrame},
                              {"peak_dbfs", point.peakDbfs}, {"rms_dbfs", point.rmsDbfs},
                              {"crest_factor_db", point.crestFactorDb}});
        }
        result["levels"] = std::move(levels);
        const auto loudnessJson = [windowStartFrame](
            const std::vector<analysis::LoudnessPoint>& points) {
            Json output = Json::array();
            for (const auto& point : points) {
                output.push_back({{"start_frame", windowStartFrame + point.startFrame},
                                  {"end_frame", windowStartFrame + point.endFrame},
                                  {"offset_start_frame", point.startFrame},
                                  {"offset_end_frame", point.endFrame},
                                  {"lufs", point.lufs}});
            }
            return output;
        };
        result["momentary_loudness"] = loudnessJson(value.momentaryLoudness);
        result["short_term_loudness"] = loudnessJson(value.shortTermLoudness);
        return result;
    }

    [[nodiscard]] analysis::AnalysisOptions makeAnalysisOptions(
        const Json& params, std::uint64_t frameCount, bool requireFullSpectrum,
        std::stop_token stopToken) const {
        analysis::AnalysisOptions result;
        result.stopToken = std::move(stopToken);
        if (params.contains("analysis")) {
            const Json& supplied = params.at("analysis");
            if (const auto value = unsignedInteger(supplied, "fft_size")) {
                result.fftSize = static_cast<std::uint32_t>(*value);
            }
            if (const auto value = unsignedInteger(supplied, "fft_hop_size")) {
                result.fftHopSize = static_cast<std::uint32_t>(*value);
            }
            if (const auto value = unsignedInteger(supplied, "level_window_ms")) {
                result.levelWindowMs = static_cast<std::uint32_t>(*value);
            }
        }
        result.includeSpectrum = true;
        if (requireFullSpectrum) {
            const std::uint64_t frames = frameCount == 0 ? 0 :
                1 + (frameCount - 1) / result.fftHopSize;
            const std::uint64_t bins = static_cast<std::uint64_t>(result.fftSize) / 2 + 1;
            if (frames > views::maximumSpectrumFrames ||
                bins > views::maximumSpectrumValues ||
                frames > views::maximumSpectrumValues / bins) {
                throw std::runtime_error("requested spectrum exceeds the bounded observation view limit");
            }
            result.maxSpectrumFrames = static_cast<std::size_t>(frames);
        }
        return result;
    }

    [[nodiscard]] analysis::Analysis analyzeWindow(const RenderInput& job,
                                                   const Json& params,
                                                   std::span<const Stereo> pcm,
                                                   std::uint32_t sampleRate,
                                                   bool requireFullSpectrum) {
        const auto options = makeAnalysisOptions(params, pcm.size(), requireFullSpectrum,
                                                 job.stopToken);
        if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
        auto result = analysis::analyze(analysis::AudioView{pcm, sampleRate}, options);
        if (!result) {
            if (result.error().code == analysis::Error::Code::cancelled) {
                throw std::runtime_error("cancelled");
            }
            throw std::runtime_error("offline analysis failed: " + result.error().message);
        }
        return std::move(*result);
    }

    [[nodiscard]] std::string signalPoint(const Json& params) const {
        if (!params.contains("signal") || !params.at("signal").is_object()) return "master";
        const Json& signal = params.at("signal");
        const std::string kind = stringValue(signal, "kind");
        if (kind == "track") {
            return signal.contains("track_ids") ? "master" : stringValue(signal, "track_id");
        }
        if (kind == "bus") return stringValue(signal, "bus_id");
        if (kind == "device") {
            const std::string id = stringValue(signal, "device_id");
            return stringValue(signal, "stage") == "before" ? id + "/dry" : id;
        }
        if (kind == "probe") return stringValue(signal, "probe_id");
        return "master";
    }

    [[nodiscard]] Json routingOutput(const Project& project) const {
        Json nodes = Json::array();
        Json edges = Json::array();
        bool truncated = false;
        std::string masterId = "master";
        for (const auto& track : project.tracks) {
            if (track.kind == TrackKind::master) {
                masterId = track.id;
                break;
            }
        }
        const auto node = [&nodes, &truncated](Json value) {
            if (nodes.size() >= 20'000) {
                truncated = true;
                return;
            }
            nodes.push_back(std::move(value));
        };
        const auto edge = [&edges, &truncated](std::string from, std::string to,
                                               std::string kind, double gain, bool preFader) {
            if (edges.size() >= 65'536) {
                truncated = true;
                return;
            }
            edges.push_back({{"from_id", std::move(from)}, {"to_id", std::move(to)},
                             {"kind", std::move(kind)}, {"gain", gain},
                             {"pre_fader", preFader}});
        };
        for (const auto& track : project.tracks) {
            std::string kind = "instrument";
            if (track.kind == TrackKind::audio) kind = "audio";
            else if (track.kind == TrackKind::bus) kind = "bus";
            else if (track.kind == TrackKind::master) kind = "master";
            else if (track.kind == TrackKind::reference) kind = "reference";
            node({{"id", track.id}, {"kind", kind}, {"enabled", track.enabled},
                  {"muted", track.muted}, {"solo", track.solo}});
            const std::string target = track.outputId.empty() ? masterId : track.outputId;
            if (track.kind != TrackKind::master) {
                if (track.deviceIds.empty()) {
                    edge(track.id, target, "audio", 1.0, true);
                } else {
                    edge(track.id, track.deviceIds.front(), "audio", 1.0, true);
                    for (std::size_t index = 0; index + 1 < track.deviceIds.size(); ++index) {
                        edge(track.deviceIds[index], track.deviceIds[index + 1], "audio", 1.0, true);
                    }
                    edge(track.deviceIds.back(), target, "audio", 1.0, false);
                }
            } else if (!track.outputId.empty()) {
                edge(track.id, track.outputId, "audio", 1.0, false);
            }
            for (const auto& send : track.sends) {
                edge(track.id, send.targetTrackId, send.sidechain ? "sidechain" : "audio",
                     send.gain, send.preFader);
            }
        }
        for (const auto& device : project.devices) {
            node({{"id", device.id}, {"kind", device.kind}, {"enabled", true},
                  {"muted", false}, {"solo", false}});
            if (!device.sidechainTrackId.empty()) {
                edge(device.sidechainTrackId, device.id, "sidechain", 1.0, device.sidechainPreFader);
            }
        }
        for (const auto& output : project.outputs) {
            node({{"id", output.id}, {"kind", "output"}, {"enabled", true},
                  {"muted", false}, {"solo", false}, {"channels", output.channels}});
        }
        return Json{{"master_track_id", masterId}, {"nodes", std::move(nodes)},
                    {"edges", std::move(edges)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json midiOutput(const Engine& engine, std::uint64_t startFrame,
                                  std::uint64_t endFrame) const {
        Json notes = Json::array();
        bool truncated = false;
        constexpr std::size_t maximumNotes = 100'000;
        const EngineScheduleView schedule = engine.schedule();
        for (const auto& note : schedule.notes) {
            if (note.endFrame <= startFrame || note.startFrame >= endFrame) continue;
            if (notes.size() >= maximumNotes) {
                truncated = true;
                break;
            }
            notes.push_back({{"track_id", note.trackId}, {"clip_id", note.clipId},
                             {"pattern_id", note.patternId}, {"note_id", note.noteId},
                             {"repetition", note.repetition}, {"start_frame", note.startFrame},
                             {"end_frame", note.endFrame},
                             {"start_quarter", static_cast<double>(note.startQuarter)},
                             {"end_quarter", static_cast<double>(note.endQuarter)},
                             {"token", note.token}, {"channel", note.channel}, {"pitch", note.pitch},
                             {"cents", note.cents}, {"velocity", note.velocity}});
        }
        return Json{{"notes", std::move(notes)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json automationOutput(const Project& project, const Engine& engine,
                                        std::uint64_t startFrame, std::uint64_t endFrame) const {
        Json lanes = Json::array();
        bool truncated = false;
        constexpr std::size_t maximumPoints = 100'000;
        std::size_t retained = 0;
        for (const auto& automation : project.automation) {
            Json points = Json::array();
            for (const auto& point : automation.points) {
                const std::uint64_t frame = engine.frame_at(point.at);
                if (frame < startFrame || frame >= endFrame) continue;
                if (retained >= maximumPoints) {
                    truncated = true;
                    break;
                }
                points.push_back({{"frame", frame}, {"quarter", static_cast<double>(beatValue(point.at))},
                                  {"value", point.value}});
                ++retained;
            }
            lanes.push_back({{"automation_id", automation.id},
                             {"target", formatParameterAddress(automation.target)},
                             {"interpolation", automation.interpolation}, {"points", std::move(points)}});
            if (truncated) break;
        }
        return Json{{"lanes", std::move(lanes)}, {"truncated", truncated}};
    }

    [[nodiscard]] Json scalarMetricsJson(const ProbeCapture& capture) const {
        const double divisor = static_cast<double>(std::max<std::uint64_t>(1, capture.count));
        return Json{{"kind", "scalar"}, {"probe_id", capture.id}, {"sample_count", capture.count},
                    {"minimum", capture.scalarMin}, {"maximum", capture.scalarMax},
                    {"mean", capture.scalarSum / divisor},
                    {"rms", std::sqrt(capture.scalarSquareSum / divisor)},
                    {"gain_applied", false}};
    }
    [[nodiscard]] Json writeWavArtifact(std::span<const Stereo> pcm,
                                        std::uint32_t sampleRate, WavEncoding encoding,
                                        std::string_view format, std::uint64_t startFrame,
                                        std::uint64_t endFrame,
                                        std::uint32_t delayCompensationFrames,
                                        bool renderingOriginalSources,
                                        std::string_view originalSourcesReason) {
        const auto path = bridge_.allocatePath(".wav");
        auto opened = WavWriter::open(path, WavOptions{sampleRate, encoding, pcm.size(), false});
        if (!opened) throw std::runtime_error("could not create WAV artifact: " + errorText(opened.error()));
        WavWriter writer = std::move(*opened);
        auto wrote = writer.write(pcm);
        if (!wrote) throw std::runtime_error("WAV artifact write failed: " + errorText(wrote.error()));
        auto closed = writer.close();
        if (!closed) throw std::runtime_error("WAV artifact finalize failed: " + errorText(closed.error()));
        const ArtifactDescriptor artifact = bridge_.registerFile(path, "audio/wav",
            Json{{"format", format}, {"sample_rate", sampleRate},
                 {"delay_compensation_frames", delayCompensationFrames},
                 {"rendering_original_sources", renderingOriginalSources},
                 {"original_sources_reason", originalSourcesReason.empty()
                    ? Json(nullptr) : Json(originalSourcesReason)}});
        return Json{{"artifact_id", artifact.id}, {"mime_type", "audio/wav"},
                    {"bytes", artifact.bytes}, {"sha256", artifact.sha256},
                    {"format", format}, {"sample_rate", sampleRate},
                    {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", pcm.size()},
                    {"delay_compensation_frames", delayCompensationFrames},
                    {"rendering_original_sources", renderingOriginalSources},
                    {"original_sources_reason", originalSourcesReason.empty()
                        ? Json(nullptr) : Json(originalSourcesReason)}};
    }

    [[nodiscard]] Json renderViewArtifacts(const RenderInput& job,
                                            const Project& project, const Json& params,
                                            const RenderedWindow& rendered,
                                            const analysis::Analysis& analysisResult,
                                            std::string_view signal) {
        Json viewsResult = Json::array();
        const std::uint32_t width = static_cast<std::uint32_t>(unsignedInteger(params, "width").value_or(1280));
        const std::uint32_t height = static_cast<std::uint32_t>(unsignedInteger(params, "height").value_or(720));
        const std::string channel = stringValue(params, "channel", "stereo");
        for (const auto& viewValue : params.at("views")) {
            if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
            const std::string viewName = viewValue.get<std::string>();
            views::Request request;
            request.view = viewName;
            request.width = width;
            request.height = height;
            request.sampleRate = rendered.sampleRate;
            request.startFrame = rendered.startFrame;
            request.endFrame = rendered.endFrame;
            request.signal = signal;
            request.channel = channel;
            request.pcm = rendered.pcm;
            request.analysis = &analysisResult;
            request.engine = rendered.engine.get();
            request.stopToken = job.stopToken;
            auto image = views::render(project, request);
            if (!image) throw std::runtime_error("offline view rendering failed: " + image.error().message);
            const auto path = bridge_.allocatePath(".png");
            bridge_.writeBytes(path, image->png);
            const ArtifactDescriptor artifact = bridge_.registerFile(path, "image/png",
                Json{{"view", viewName}, {"width", width}, {"height", height},
                     {"delay_compensation_frames", rendered.delayCompensationFrames},
                     {"rendering_original_sources", rendered.renderingOriginalSources},
                     {"original_sources_reason", rendered.originalSourcesReason.empty()
                        ? Json(nullptr) : Json(rendered.originalSourcesReason)}});
            Json descriptor{{"view", viewName}, {"artifact_id", artifact.id},
                            {"mime_type", "image/png"}, {"bytes", artifact.bytes},
                            {"sha256", artifact.sha256}, {"width", width}, {"height", height},
                            {"delay_compensation_frames", rendered.delayCompensationFrames},
                            {"rendering_original_sources", rendered.renderingOriginalSources},
                            {"original_sources_reason", rendered.originalSourcesReason.empty()
                                ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                            {"coordinate_transform", image->coordinateTransform},
                            {"hotspots", image->hotspots}};
            viewsResult.push_back(descriptor);
        }
        return viewsResult;
    }

    [[nodiscard]] Json renderAnalyze(const RenderInput& job) {
        const Project& project = job.snapshot;
        const Json& params = job.params;
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        const std::uint64_t startFrame = unsignedInteger(params, "start_frame").value();
        const std::uint64_t endFrame = unsignedInteger(params, "end_frame").value();
        const std::uint64_t frameCount = endFrame - startFrame;
        const std::uint64_t effectiveSeed =
            unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        RenderedWindow rendered = renderWindow(job, project, params, sampleRate, startFrame,
                                               endFrame, options_.maxTotalAssetFrames);
        const bool wantMetrics = arrayContains(params, "outputs", "metrics", "metrics");
        const bool wantAudio = arrayContains(params, "outputs", "audio");
        const bool hasViews = params.contains("views") && !params.at("views").empty();
        if (rendered.scalarPrimary && (wantAudio || hasViews)) {
            throw std::runtime_error("scalar Graph probes are data-only and cannot produce audio or PCM views");
        }
        std::optional<analysis::Analysis> analysisResult;
        if (!rendered.scalarPrimary && (wantMetrics || hasViews)) {
            const bool needSpectrum = arrayContains(params, "views", "spectrum") ||
                                      arrayContains(params, "views", "spectrogram");
            analysisResult = analyzeWindow(job, params, rendered.pcm, sampleRate, needSpectrum);
        }

        TimelineClock analysisClock(project, sampleRate);
        Json result{{"observation_id", job.id}, {"job_id", job.id},
                    {"project_id", project.id},
                    {"revision", project.revisionId}, {"render_mode", "offline"},
                    {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                    {"frame_start", startFrame}, {"frame_end", endFrame},
                    {"frame_count", frameCount}, {"pre_roll_frames", startFrame},
                    {"signal", params.at("signal")}, {"signal_point", signalPoint(params)},
                    {"channel", stringValue(params, "channel", "stereo")},
                    {"channel_layout", stringValue(params, "channel", "stereo") == "stereo" ? "stereo" : "dual_mono"},
                    {"channels", 2}, {"gain_db", number(params, "gain_db").value_or(0.0)},
                    {"delay_compensation_frames", rendered.delayCompensationFrames},
                    {"rendering_original_sources", rendered.renderingOriginalSources},
                    {"original_sources_reason", rendered.originalSourcesReason.empty()
                        ? Json(nullptr) : Json(rendered.originalSourcesReason)},
                    {"listening_claim", false}};
        result["musical_range"] = musicalRange(analysisClock, startFrame, endFrame);
        const std::string branch = stringValue(params, "branch");
        if (!branch.empty()) result["branch"] = branch;
        if (!project.revisionId.empty()) result["candidate_revision"] = project.revisionId;
        if (!rendered.scalarPrimary && analysisResult) {
            result["analysis_settings"] = {{"version", "divisi-analysis-v1"},
                {"fft_size", analysisResult->spectrum.fftSize},
                {"fft_hop_size", analysisResult->spectrum.hopSize},
                {"level_window_ms", params.contains("analysis")
                    ? unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100) : 100}};
            if (wantMetrics) result["metrics"] = analysisJson(*analysisResult, startFrame);
        } else if (rendered.scalarPrimary && wantMetrics && rendered.primaryProbeIndex) {
            result["metrics"] = scalarMetricsJson(rendered.probes[*rendered.primaryProbeIndex]);
            result["analysis_settings"] = {{"version", "graph-probe-v1"}};
        }

        Json outputs = Json::object();
        if (arrayContains(params, "outputs", "routing")) outputs["routing"] = routingOutput(project);
        if (arrayContains(params, "outputs", "envelope")) outputs["envelope"] = envelopeOutput(project, rendered);
        if (arrayContains(params, "outputs", "midi")) {
            outputs["midi"] = midiOutput(*rendered.engine, startFrame, endFrame);
        }
        if (arrayContains(params, "outputs", "automation")) {
            outputs["automation"] = automationOutput(project, *rendered.engine, startFrame, endFrame);
        }
        result["outputs"] = std::move(outputs);

        Json artifacts = Json::array();
        if (wantAudio) {
            if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
            const std::string format = stringValue(params, "format", "float32");
            const WavEncoding encoding = parseEncoding(format);
            artifacts.push_back(writeWavArtifact(rendered.pcm, sampleRate, encoding,
                format, startFrame, endFrame, rendered.delayCompensationFrames,
                rendered.renderingOriginalSources, rendered.originalSourcesReason));
        }
        Json viewsResult = Json::array();
        if (hasViews) {
            if (!analysisResult) throw std::runtime_error("PCM views require stereo analysis");
            viewsResult = renderViewArtifacts(job, project, params, rendered, *analysisResult,
                                              signalPoint(params));
            for (const auto& view : viewsResult) artifacts.push_back(view);
        }
        result["views"] = std::move(viewsResult);
        result["artifacts"] = std::move(artifacts);
        Json taps = Json::array();
        for (const auto& capture : rendered.probes) {
            taps.push_back(probeCaptureJson(capture, sampleRate, startFrame, endFrame,
                rendered.delayCompensationFrames, rendered.renderingOriginalSources,
                rendered.originalSourcesReason));
        }
        result["taps"] = std::move(taps);
        Json activity = Json::object();
        if (wantMetrics || arrayContains(params, "outputs", "routing") ||
            arrayContains(params, "outputs", "envelope") || arrayContains(params, "outputs", "midi") ||
            arrayContains(params, "outputs", "automation") || !rendered.probes.empty()) {
            activity["metrics"] = "metrics_only";
        }
        if (wantAudio) activity["audio"] = "generated";
        if (hasViews) activity["image"] = "generated";
        if (!rendered.probes.empty()) activity["taps"] = "metrics_only";
        result["modality_activity"] = std::move(activity);
        result["heard"] = false;
        bridge_.progress(0.98);
        return result;
    }

    [[nodiscard]] Json renderCompare(const RenderInput& job) {
        const Json& params = job.params;
        const std::size_t memberCount = job.memberSnapshots.size();
        const std::uint32_t sampleRate = chosenSampleRate(params, job.memberSnapshots.front());
        const std::uint64_t startFrame = unsignedInteger(params, "start_frame").value();
        const std::uint64_t endFrame = unsignedInteger(params, "end_frame").value();
        const std::uint64_t frameCount = endFrame - startFrame;
        const std::uint64_t effectiveSeed =
            unsignedInteger(params, "seed").value_or(EngineConfig{}.seed);
        if (frameCount > options_.maximumTapAudioBytes / (sizeof(Stereo) * memberCount)) {
            throw std::runtime_error("compare PCM group exceeds the configured bounded byte limit");
        }
        const bool wantMetrics = arrayContains(params, "outputs", "metrics", "metrics");
        const bool wantAudio = arrayContains(params, "outputs", "audio");
        const bool hasViews = params.contains("views") && !params.at("views").empty();
        const bool hasMatch = params.contains("match");
        const bool matchEnabled = hasMatch && boolean(params.at("match"), "enabled", false);
        const bool wantDifference = params.contains("difference");
        const bool wantAudition = boolean(params, "audition_group", false);
        const bool needAnalysis = matchEnabled || wantMetrics || hasViews;
        const std::uint64_t perMemberAssetLimit =
            std::max<std::uint64_t>(1, options_.maxTotalAssetFrames / memberCount);

        std::vector<RenderedWindow> rendered;
        rendered.reserve(memberCount);
        std::optional<bool> scalarGroup;
        for (std::size_t index = 0; index < memberCount; ++index) {
            if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
            try {
                rendered.push_back(renderWindow(job, job.memberSnapshots[index], params,
                    sampleRate, startFrame, endFrame, perMemberAssetLimit));
            } catch (const std::exception& error) {
                const ExternalDependencyDiagnostic dependency =
                    inspectExternalDependencyDiagnostic(job.memberSnapshots[index], error.what());
                if (dependency.unresolved) {
                    throw RenderError(error.what(), "UNRESOLVED_DEPENDENCY", Json{
                        {"affected_device_ids", dependency.affected.deviceIds},
                        {"affected_track_ids", dependency.affected.trackIds},
                    });
                }
                throw;
            }
            if (!scalarGroup) scalarGroup = rendered.back().scalarPrimary;
            else if (*scalarGroup != rendered.back().scalarPrimary) {
                throw std::runtime_error("compare members do not expose the same signal value kind");
            }
        }
        const bool scalarPrimary = scalarGroup.value_or(false);
        if (scalarPrimary && (wantAudio || hasViews || matchEnabled || wantDifference || wantAudition)) {
            throw std::runtime_error("scalar Graph probes support data-only compare, not audio/views/match/difference/audition");
        }

        std::vector<analysis::Analysis> matchAnalyses;
        if (matchEnabled && !scalarPrimary) matchAnalyses.reserve(memberCount);
        Json members = Json::array();
        bool structuredMetrics = wantMetrics;
        for (std::size_t index = 0; index < memberCount; ++index) {
            const Project& project = job.memberSnapshots[index];
            const Json& memberSpec = job.memberSpecs[index];
            RenderedWindow& window = rendered[index];
            const std::string memberId = stringValue(memberSpec, "member_id");
            const std::string branch = stringValue(memberSpec, "branch");
            const bool preview = boolean(memberSpec, "preview", false);
            const std::string revision = preview ? stringValue(memberSpec, "base_revision") :
                                                  stringValue(memberSpec, "revision");
            std::optional<analysis::Analysis> analysisResult;
            TimelineClock memberClock(project, sampleRate);
            if (!scalarPrimary && needAnalysis) {
                const bool needSpectrum = hasViews &&
                    (arrayContains(params, "views", "spectrum") ||
                     arrayContains(params, "views", "spectrogram"));
                analysisResult = analyzeWindow(job, params, window.pcm, sampleRate, needSpectrum);
            }

            Json member{{"member_id", memberId},
                        {"observation_id", job.memberObservationIds[index]},
                        {"project_id", project.id}, {"branch", branch}, {"revision", revision},
                        {"preview", preview}, {"committed", boolean(memberSpec, "committed", !preview)},
                        {"render_mode", "offline"}, {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                        {"frame_start", startFrame}, {"frame_end", endFrame},
                        {"frame_count", frameCount}, {"pre_roll_frames", startFrame},
                        {"signal", params.at("signal")}, {"signal_point", signalPoint(params)},
                        {"channel", stringValue(params, "channel", "stereo")},
                        {"channel_layout", stringValue(params, "channel", "stereo") == "stereo" ? "stereo" : "dual_mono"},
                        {"channels", 2}, {"gain_db", number(params, "gain_db").value_or(0.0)},
                        {"delay_compensation_frames", window.delayCompensationFrames},
                        {"rendering_original_sources", window.renderingOriginalSources},
                        {"original_sources_reason", window.originalSourcesReason.empty()
                            ? Json(nullptr) : Json(window.originalSourcesReason)},
                        {"listening_claim", false}};
            member["musical_range"] = musicalRange(memberClock, startFrame, endFrame);
            if (preview) {
                member["base_revision"] = stringValue(memberSpec, "base_revision");
                member["transaction_id"] = stringValue(memberSpec, "transaction_id");
            }
            if (!revision.empty()) member["candidate_revision"] = revision;

            if (analysisResult) {
                member["analysis_settings"] = {{"version", "divisi-analysis-v1"},
                    {"fft_size", analysisResult->spectrum.fftSize},
                    {"fft_hop_size", analysisResult->spectrum.hopSize},
                    {"level_window_ms", params.contains("analysis")
                        ? unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100) : 100}};
                if (wantMetrics) member["metrics"] = analysisJson(*analysisResult, startFrame);
            } else if (scalarPrimary && wantMetrics && window.primaryProbeIndex) {
                member["metrics"] = scalarMetricsJson(window.probes[*window.primaryProbeIndex]);
                member["analysis_settings"] = {{"version", "graph-probe-v1"}};
            }

            Json outputs = Json::object();
            if (arrayContains(params, "outputs", "routing")) {
                outputs["routing"] = routingOutput(project);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "envelope")) {
                outputs["envelope"] = envelopeOutput(project, window);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "midi")) {
                outputs["midi"] = midiOutput(*window.engine, startFrame, endFrame);
                structuredMetrics = true;
            }
            if (arrayContains(params, "outputs", "automation")) {
                outputs["automation"] = automationOutput(project, *window.engine, startFrame, endFrame);
                structuredMetrics = true;
            }
            member["outputs"] = std::move(outputs);

            Json artifacts = Json::array();
            if (wantAudio) {
                if (!bridge_.cooperate()) throw std::runtime_error("cancelled");
                const std::string format = stringValue(params, "format", "float32");
                Json audio = writeWavArtifact(window.pcm, sampleRate,
                    parseEncoding(format), format, startFrame, endFrame,
                    window.delayCompensationFrames, window.renderingOriginalSources,
                    window.originalSourcesReason);
                audio["member_id"] = memberId;
                artifacts.push_back(audio);
            }
            Json viewsResult = Json::array();
            if (hasViews) {
                if (!analysisResult) throw std::runtime_error("PCM views require stereo analysis");
                viewsResult = renderViewArtifacts(job, project, params, window,
                                                   *analysisResult, signalPoint(params));
                for (auto& view : viewsResult) {
                    view["member_id"] = memberId;
                    artifacts.push_back(view);
                }
            }
            member["views"] = std::move(viewsResult);
            member["artifacts"] = std::move(artifacts);
            Json taps = Json::array();
            for (const auto& capture : window.probes) {
                taps.push_back(probeCaptureJson(capture, sampleRate, startFrame, endFrame,
                    window.delayCompensationFrames, window.renderingOriginalSources,
                    window.originalSourcesReason));
            }
            member["taps"] = std::move(taps);
            members.push_back(std::move(member));

            if (matchEnabled && analysisResult) {
                analysisResult->spectrum = {};
                matchAnalyses.push_back(std::move(*analysisResult));
            }
            bridge_.progress(0.18 + 0.68 * static_cast<double>(index + 1) /
                static_cast<double>(memberCount));
        }

        Json matchResult;
        std::vector<float> matchGains(memberCount, 1.0F);
        if (hasMatch) {
            if (!matchEnabled) {
                Json coefficients = Json::array();
                for (const auto& spec : job.memberSpecs) {
                    coefficients.push_back({{"member_id", stringValue(spec, "member_id")},
                                            {"gain", 1.0}, {"gain_db", 0.0}});
                }
                matchResult = {{"enabled", false}, {"disable_reason", "disabled_by_request"},
                               {"coefficients", std::move(coefficients)}};
            } else {
                analysis::MatchOptions optionsForMatch;
                const Json& request = params.at("match");
                optionsForMatch.truePeakCeilingDbtp =
                    number(request, "true_peak_ceiling_dbtp").value_or(-1.0);
                optionsForMatch.silenceGateLufs =
                    number(request, "silence_gate_lufs").value_or(-70.0);
                optionsForMatch.minimumWindowMs = static_cast<std::uint32_t>(
                    unsignedInteger(request, "minimum_window_ms").value_or(400));
                auto plan = analysis::common_monitor_match(
                    std::span<const analysis::Analysis>(matchAnalyses.data(), matchAnalyses.size()),
                    optionsForMatch);
                if (!plan) throw std::runtime_error("common monitor match failed: " + plan.error().message);
                const auto disableReason = [](analysis::MatchDisableReason reason) -> std::string {
                    switch (reason) {
                    case analysis::MatchDisableReason::none: return "none";
                    case analysis::MatchDisableReason::invalid_input: return "invalid_input";
                    case analysis::MatchDisableReason::too_short: return "too_short";
                    case analysis::MatchDisableReason::silence_or_below_gate: return "silence_or_below_gate";
                    case analysis::MatchDisableReason::invalid_loudness: return "invalid_loudness";
                    }
                    return "invalid_input";
                };
                Json coefficients = Json::array();
                for (std::size_t index = 0; index < plan->inputs.size(); ++index) {
                    const auto& input = plan->inputs[index];
                    matchGains[index] = static_cast<float>(input.gain);
                    coefficients.push_back({{"member_id", stringValue(job.memberSpecs[index], "member_id")},
                        {"input_lufs", input.inputLufs}, {"input_true_peak_dbtp", input.inputTruePeakDbtp},
                        {"gain", input.gain}, {"gain_db", input.gainDb}});
                }
                matchResult = {{"enabled", plan->enabled},
                    {"disable_reason", disableReason(plan->disableReason)}, {"reason", plan->reason},
                    {"target_lufs", plan->targetLufs},
                    {"true_peak_ceiling_dbtp", plan->truePeakCeilingDbtp},
                    {"coefficients", std::move(coefficients)}};
            }
        }

        Json differenceResult;
        if (wantDifference) {
            const Json& request = params.at("difference");
            const std::size_t referenceIndex = static_cast<std::size_t>(
                unsignedInteger(request, "reference_index").value());
            const std::size_t candidateIndex = static_cast<std::size_t>(
                unsignedInteger(request, "candidate_index").value());
            const std::uint64_t referenceStart = unsignedInteger(request, "reference_start_frame").value();
            const std::uint64_t candidateStart = unsignedInteger(request, "candidate_start_frame").value();
            analysis::DifferenceOptions diffOptions;
            diffOptions.referenceStartFrame = referenceStart - startFrame;
            diffOptions.candidateStartFrame = candidateStart - startFrame;
            diffOptions.frameCount = unsignedInteger(request, "frame_count").value();
            diffOptions.candidateGain = number(request, "candidate_gain").value();
            diffOptions.sign = stringValue(request, "sign") == "candidate_minus_reference"
                ? analysis::DifferenceSign::candidateMinusReference
                : analysis::DifferenceSign::referenceMinusCandidate;
            diffOptions.stopToken = job.stopToken;
            if (params.contains("analysis")) {
                diffOptions.windowMs = static_cast<std::uint32_t>(
                    unsignedInteger(params.at("analysis"), "level_window_ms").value_or(100));
            }
            auto difference = analysis::aligned_difference(
                analysis::AudioView{rendered[referenceIndex].pcm, sampleRate},
                analysis::AudioView{rendered[candidateIndex].pcm, sampleRate}, diffOptions);
            if (!difference) {
                if (difference.error().code == analysis::Error::Code::cancelled) {
                    throw std::runtime_error("cancelled");
                }
                throw std::runtime_error("aligned difference failed: " + difference.error().message);
            }
            Json levels = Json::array();
            for (const auto& point : difference->timeSeries) {
                levels.push_back({{"offset_frame", point.startFrame},
                    {"start_frame", referenceStart + point.startFrame},
                    {"end_frame", referenceStart + point.endFrame},
                    {"peak_dbfs", point.peakDbfs}, {"rms_dbfs", point.rmsDbfs}});
            }
            differenceResult = {{"reference_index", referenceIndex}, {"candidate_index", candidateIndex},
                {"reference_start_frame", referenceStart}, {"candidate_start_frame", candidateStart},
                {"frame_count", difference->frameCount}, {"candidate_gain", difference->candidateGain},
                {"sign", stringValue(request, "sign")}, {"peak", difference->peak},
                {"peak_dbfs", difference->peakDbfs}, {"rms", difference->rms},
                {"rms_dbfs", difference->rmsDbfs}, {"time_series", std::move(levels)}};
        }

        if (wantAudition) {
            std::vector<AuditionMember> auditionMembers;
            auditionMembers.reserve(memberCount);
            for (std::size_t index = 0; index < memberCount; ++index) {
                AuditionMember member;
                member.samples = std::move(rendered[index].pcm);
                member.matchGain = matchGains[index];
                auditionMembers.push_back(std::move(member));
            }
            auto audition = make_audition_group(sampleRate, std::move(auditionMembers));
            if (!audition) throw std::runtime_error("could not retain comparison audition group: " + audition.error().message);
            audition_ = std::move(*audition);
        }

        Json result{{"group_id", job.groupId}, {"job_id", job.id},
                    {"observation_id", job.id}, {"project_id", job.projectId},
                    {"sample_rate", sampleRate}, {"seed", effectiveSeed},
                    {"members", std::move(members)}, {"heard", false}};
        if (hasMatch) result["match"] = std::move(matchResult);
        if (wantDifference) result["difference"] = std::move(differenceResult);
        if (wantAudition) result["audition_group_available"] = true;
        Json activity = Json::object();
        if (structuredMetrics || wantMetrics || std::any_of(rendered.begin(), rendered.end(),
            [](const RenderedWindow& member) { return !member.probes.empty(); })) {
            activity["metrics"] = "metrics_only";
        }
        if (wantAudio) activity["audio"] = "generated";
        if (hasViews) activity["image"] = "generated";
        if (std::any_of(rendered.begin(), rendered.end(),
            [](const RenderedWindow& member) { return !member.probes.empty(); })) {
            activity["taps"] = "metrics_only";
        }
        result["modality_activity"] = std::move(activity);
        bridge_.progress(0.98);
        return result;
    }
    [[nodiscard]] Json renderListen(const RenderInput& job) {
        const Project& project = job.snapshot;
        const Json& params = job.params;
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        const double duration = number(params, "duration_seconds").value_or(5.0);
        const auto frameCount = static_cast<std::uint64_t>(std::llround(duration * sampleRate));
        if (frameCount == 0 || frameCount > static_cast<std::uint64_t>(options_.maximumDurationSeconds * sampleRate)) {
            throw std::invalid_argument("listen duration exceeds the configured frame limit");
        }
        std::uint64_t startFrame = unsignedInteger(params, "start_frame").value_or(0);
        if (!params.contains("start_frame")) {
            const double startSeconds = number(params, "start_seconds").value_or(0.0);
            startFrame = static_cast<std::uint64_t>(std::llround(startSeconds * sampleRate));
        }
        if (startFrame > sampleRate * kMaximumStartSeconds ||
            frameCount > std::numeric_limits<std::uint64_t>::max() - startFrame) {
            throw std::invalid_argument("listen frame range exceeds the configured safe limit");
        }
        const std::uint64_t endFrame = startFrame + frameCount;
        TimelineClock listenClock(project, sampleRate);
        const Json listenRange = musicalRange(listenClock, startFrame, endFrame);
        const double gainDb = number(params, "gain_db").value_or(0.0);
        const double gain = std::pow(10.0, gainDb / 20.0);
        const std::string format = stringValue(params, "format", "float32");
        const WavEncoding encoding = parseEncoding(format);
        const std::string signal = stringValue(params, "signal", "master");
        std::vector<std::string> soloIds;
        std::string tapId = "master";

        if (signal == "track") {
            tapId = stringValue(params, "track_id");
            if (boolean(params, "solo", true)) soloIds.push_back(tapId);
        } else if (signal == "tracks" || signal == "solo") {
            tapId = "master";
            for (const auto& item : params.at("track_ids")) soloIds.push_back(item.get<std::string>());
        } else if (signal == "bus") {
            tapId = stringValue(params, "bus_id");
            if (boolean(params, "solo", false)) soloIds.push_back(tapId);
        } else if (signal == "device") {
            const std::string deviceId = stringValue(params, "device_id");
            tapId = stringValue(params, "stage", "after") == "before" ? deviceId + "/dry" : deviceId;
            if (boolean(params, "solo", false)) {
                for (const auto& track : project.tracks) {
                    if (std::find(track.deviceIds.begin(), track.deviceIds.end(), deviceId) != track.deviceIds.end()) {
                        soloIds.push_back(track.id);
                        break;
                    }
                }
            }
        } else if (signal == "tap") {
            const std::string selectedTap = stringValue(params, "tap_id");
            tapId = stringValue(params, "stage", "after") == "before" ? selectedTap + "/dry" : selectedTap;
        }

        rejectObservationCacheAssets(project, job.root);
        validateSourceSnapshot(project);
        const bool includeReferences = boolean(params, "include_reference", false);
        const bool explicitReference = isReferenceSourceId(project, tapId) ||
            std::any_of(soloIds.begin(), soloIds.end(), [this, &project](const std::string& id) {
                return isReferenceSourceId(project, id);
            });
        std::optional<NonReferenceAudioProjection> projection;
        if (!includeReferences && !explicitReference) {
            projection = make_non_reference_audio_projection(project);
        }
        const Project& renderProject = projection && projection->project
            ? *projection->project : project;
        const AssetLoadOptions assetOptions{
            0U, options_.maxFramesPerAsset, options_.maxTotalAssetFrames, false};
        auto decoded = projection
            ? load_project_assets(std::span<const Asset>(projection->assets), job.root, assetOptions)
            : load_project_assets(project, job.root, assetOptions);
        if (!decoded) throw std::runtime_error("asset preparation failed: " + errorText(decoded.error()));
        auto assets = make_audio_asset_views(*decoded);
        std::vector<std::string_view> soloViews;
        soloViews.reserve(soloIds.size());
        for (const auto& id : soloIds) soloViews.emplace_back(id);
        std::string_view requestedTapView;
        EngineCompileOptions compileOptions;
        compileOptions.soloTrackIds = soloViews;
        compileOptions.includeReferenceTracks = includeReferences;
        compileOptions.assets = assets;
        if (tapId != "master") {
            requestedTapView = tapId;
            compileOptions.requestedTapIds =
                std::span<const std::string_view>(&requestedTapView, 1);
        }
        bridge_.progress(0.08);

        EngineConfig config;
        config.sampleRate = static_cast<double>(sampleRate);
        config.maxFrames = kRenderBlockFrames;
        std::string forcedOriginalReason;
        if (soloChangesFrozenSourceInputs(project, soloIds)) {
            forcedOriginalReason = "solo_changes_frozen_source_inputs";
        }
        if (isInternalSourceTap(project, tapId)) {
            if (!forcedOriginalReason.empty()) forcedOriginalReason.push_back(';');
            forcedOriginalReason += "internal_source_observation";
        }
        const OriginalSourcesChoice originalSources = chooseOriginalSources(
            project, sampleRate, config.seed, endFrame, forcedOriginalReason);
        compileOptions.renderOriginalSources = originalSources.required;
        std::string compileError;
        auto engine = Engine::compile(renderProject, config, compileOptions, &compileError);
        if (!engine) throw std::runtime_error("offline graph compile failed: " + compileError);
        const std::uint32_t delayCompensationFrames = engine->latency_frames();
        const TapHandle tap = engine->find_tap(tapId);
        if (!tap) throw std::runtime_error("requested engine tap is unavailable: " + tapId);

        const auto path = bridge_.allocatePath(".wav");
        auto writerResult = WavWriter::open(path, WavOptions{sampleRate, encoding, frameCount, false});
        if (!writerResult) throw std::runtime_error("could not create WAV artifact: " + errorText(writerResult.error()));
        WavWriter writer = std::move(*writerResult);

        if (job.stopToken.stop_requested()) throw std::runtime_error("cancelled");
        if (!engine->clear_loop()) throw std::runtime_error("offline engine could not clear its loop");
        if (!engine->prepare_playback(0, endFrame)) {
            throw std::runtime_error("offline engine playback preparation failed");
        }
        std::vector<float> left(kRenderBlockFrames);
        std::vector<float> right(kRenderBlockFrames);
        std::uint64_t faultDropsSeen{};
        std::uint64_t remaining = startFrame;
        std::uint64_t processed = 0;
        while (remaining > 0) {
            if (job.stopToken.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, kRenderBlockFrames));
            const bool renderedBlock = engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline preroll render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            remaining -= frames;
            processed += frames;
            bridge_.progress(0.1 + 0.2 * static_cast<double>(processed) / std::max<std::uint64_t>(1, startFrame));
        }

        const std::string channel = stringValue(params, "channel", "stereo");
        std::uint64_t rendered = 0;
        while (rendered < frameCount) {
            if (job.stopToken.stop_requested()) throw std::runtime_error("cancelled");
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(frameCount - rendered,
                                                                                    kRenderBlockFrames));
            const bool renderedBlock = engine->render(left.data(), right.data(), frames);
            const OfflineFaultCheck fault = drainOfflineFaults(*engine, faultDropsSeen);
            if (!renderedBlock) throw std::runtime_error("offline render failed");
            if (fault.faulted || fault.queueOverflow)
                throw std::runtime_error(offlineFaultMessage(fault));
            const auto tapFrames = engine->tap_buffer(tap);
            if (tapFrames.size() != frames) throw std::runtime_error("engine tap did not provide the requested block");
            std::array<Stereo, kRenderBlockFrames> output{};
            for (std::uint32_t index = 0; index < frames; ++index) {
                const Stereo source = tapFrames[index];
                Stereo converted{};
                if (channel == "left") converted = {source.l, source.l};
                else if (channel == "right") converted = {source.r, source.r};
                else if (channel == "mid" || channel == "mono") {
                    const float mid = (source.l + source.r) * 0.5F;
                    converted = {mid, mid};
                } else if (channel == "side") {
                    const float side = (source.l - source.r) * 0.5F;
                    converted = {side, side};
                } else converted = source;
                const double l = static_cast<double>(converted.l) * gain;
                const double r = static_cast<double>(converted.r) * gain;
                if (!std::isfinite(l) || !std::isfinite(r)) throw std::runtime_error("engine tap produced non-finite audio");
                output[index] = {static_cast<float>(l), static_cast<float>(r)};
            }
            auto wrote = writer.write(std::span<const Stereo>(output.data(), frames));
            if (!wrote) throw std::runtime_error("WAV write failed: " + errorText(wrote.error()));
            rendered += frames;
            bridge_.progress(0.3 + 0.65 * static_cast<double>(rendered) / frameCount);
        }
        auto closed = writer.close();
        if (!closed) throw std::runtime_error("WAV finalize failed: " + errorText(closed.error()));
        const AudioStats audioStats = writer.stats();
        const double peak = audioStats.peak;
        const double rms = audioStats.rms;
        std::error_code sizeError;
        const auto bytes = std::filesystem::file_size(path, sizeError);
        if (sizeError) throw std::runtime_error("could not inspect WAV artifact size");
        const ArtifactDescriptor artifact = bridge_.registerFile(path, "audio/wav",
            Json{{"format", format}, {"sample_rate", sampleRate},
                 {"delay_compensation_frames", delayCompensationFrames},
                 {"rendering_original_sources", originalSources.required},
                 {"original_sources_reason", originalSources.reason.empty()
                    ? Json(nullptr) : Json(originalSources.reason)}});
        Json result = provenance(job, sampleRate, startFrame, endFrame, tapId,
                                 "audio/wav", gainDb, delayCompensationFrames,
                                 originalSources.required, originalSources.reason);
        result["musical_range"] = listenRange;
        result["channel"] = channel;
        result["channel_layout"] = channel == "stereo" ? "stereo" : "dual_mono";
        result["pre_roll_frames"] = startFrame;
        result["frame_count"] = frameCount;
        result["format"] = format;
        result["level"] = {{"peak", peak}, {"rms", rms}, {"peak_dbfs", peak > 0.0 ? 20.0 * std::log10(peak) : -120.0},
                            {"rms_dbfs", rms > 0.0 ? 20.0 * std::log10(rms) : -120.0}};
        result["media"] = {{"path", path.string()}, {"artifact_id", artifact.id},
                           {"mime_type", "audio/wav"}, {"bytes", bytes},
                           {"sha256", artifact.sha256},
                           {"delay_compensation_frames", delayCompensationFrames},
                           {"rendering_original_sources", originalSources.required},
                           {"original_sources_reason", originalSources.reason.empty()
                                ? Json(nullptr) : Json(originalSources.reason)},
                           {"retained_until_seconds", options_.artifactLifetime.count()}};
        result["selected_tracks"] = soloIds;
        result["listening_claim"] = false;
        bridge_.progress(0.98);
        return result;
    }
    [[nodiscard]] std::string trackColor(const Track& track, std::size_t index) const {
        if (track.color && track.color->size() == 7 && track.color->front() == '#') return *track.color;
        static constexpr std::array<std::string_view, 8> colors{
            "#e59f45", "#61b8a8", "#8577d1", "#db6e70", "#5d9bd1", "#a7b45b", "#d57eb6", "#7bb6d5"};
        return std::string(colors[index % colors.size()]);
    }

    static void setSource(cairo_t* cairo, std::string_view hex, double alpha = 1.0) {
        auto channel = [&](std::size_t offset) {
            const auto digit = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return 0;
            };
            return static_cast<double>(digit(hex[offset]) * 16 + digit(hex[offset + 1])) / 255.0;
        };
        if (hex.size() != 7 || hex.front() != '#') {
            cairo_set_source_rgba(cairo, 0.5, 0.5, 0.5, alpha);
        } else {
            cairo_set_source_rgba(cairo, channel(1), channel(3), channel(5), alpha);
        }
    }

    static void drawText(cairo_t* cairo, std::string_view text, double x, double y,
                         double width, double height, std::string_view color = "#e5e7eb") {
        PangoLayout* layout = pango_cairo_create_layout(cairo);
        PangoFontDescription* font = pango_font_description_from_string("Sans 10");
        pango_layout_set_font_description(layout, font);
        pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
        pango_layout_set_width(layout, static_cast<int>(std::max(0.0, width) * PANGO_SCALE));
        pango_layout_set_height(layout, static_cast<int>(std::max(0.0, height) * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        setSource(cairo, color);
        cairo_move_to(cairo, x, y);
        pango_cairo_show_layout(cairo, layout);
        pango_font_description_free(font);
        g_object_unref(layout);
    }

    [[nodiscard]] Json renderObserve(const RenderInput& job) {
        const Project& project = job.snapshot;
        const Json& params = job.params;
        const int width = static_cast<int>(unsignedInteger(params, "width").value_or(1280));
        const int height = static_cast<int>(unsignedInteger(params, "height").value_or(720));
        std::vector<const Track*> tracks;
        tracks.reserve(project.tracks.size());
        for (const auto& track : project.tracks) tracks.push_back(&track);
        std::stable_sort(tracks.begin(), tracks.end(), [](const Track* a, const Track* b) {
            if (a->order != b->order) return a->order < b->order;
            return a->id < b->id;
        });
        const std::uint32_t sampleRate = chosenSampleRate(params, project);
        TimelineClock tempo(project, sampleRate);
        TimelineClock projectClock(project, project.sampleRate);
        long double endBeat = 16.0L;
        for (const auto& clip : project.clips) {
            long double start = beatValue(clip.start);
            long double end = start + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                start = projectClock.at_frame(clip.absoluteFrameAnchor).qn;
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                if (duration > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
                    throw std::overflow_error("absolute clip range exceeds the project frame domain");
                }
                end = projectClock.at_frame(clip.absoluteFrameAnchor + duration).qn;
            }
            endBeat = std::max(endBeat, end);
        }
        const long double startBeat = number(params, "start_beat").value_or(0.0);
        const long double durationBeats = number(params, "duration_beats").value_or(
            static_cast<double>(std::clamp(endBeat - startBeat, 4.0L, 128.0L)));
        const long double visibleEnd = startBeat + durationBeats;
        const double left = 170.0;
        const double right = static_cast<double>(width) - 24.0;
        const double top = 56.0;
        const double bottom = static_cast<double>(height) - 28.0;
        const double laneHeight = tracks.empty() ? bottom - top : (bottom - top) / static_cast<double>(tracks.size());
        const double pixelsPerBeat = (right - left) / static_cast<double>(durationBeats);
        const std::uint64_t frameStart = tempo.frame_at_qn(startBeat);
        const std::uint64_t frameEnd = tempo.frame_at_qn(visibleEnd);
        if (frameEnd <= frameStart) throw std::invalid_argument("observation window is not representable at the selected sample rate");

        const auto path = bridge_.allocatePath(".png");
        const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (descriptor < 0) throw std::runtime_error("could not create PNG artifact exclusively");
        ::close(descriptor);
        bridge_.progress(0.15);
        cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
        if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(surface);
            throw std::runtime_error("Cairo could not allocate the arrangement image");
        }
        cairo_t* cairo = cairo_create(surface);
        cairo_set_source_rgb(cairo, 0.10, 0.11, 0.13);
        cairo_paint(cairo);
        cairo_rectangle(cairo, left, top, right - left, bottom - top);
        cairo_set_source_rgb(cairo, 0.13, 0.15, 0.18);
        cairo_fill(cairo);
        drawText(cairo, project.name, 24, 18, width - 48, 24, "#f2d6a2");
        drawText(cairo, "Arrangement · revision " + project.revisionId, 24, 36, width - 48, 18, "#9aa4b2");

        for (std::size_t index = 0; index < tracks.size(); ++index) {
            const double y = top + static_cast<double>(index) * laneHeight;
            cairo_set_source_rgb(cairo, index % 2 == 0 ? 0.15 : 0.17,
                                 index % 2 == 0 ? 0.17 : 0.19,
                                 index % 2 == 0 ? 0.20 : 0.22);
            cairo_rectangle(cairo, left, y, right - left, laneHeight);
            cairo_fill(cairo);
            drawText(cairo, tracks[index]->name.empty() ? tracks[index]->id : tracks[index]->name,
                     16, y + std::max(1.0, laneHeight / 2.0 - 7.0), left - 24,
                     std::min(20.0, laneHeight), tracks[index]->enabled ? "#d8dee8" : "#727985");
        }
        const auto firstMeter = tempo.bar_at_qn(startBeat);
        const long double beatLength = 4.0L / firstMeter.denominator;
        long double gridQn = firstMeter.barStart +
            std::ceil((startBeat - firstMeter.barStart) / beatLength) * beatLength;
        gridQn = std::min(gridQn, firstMeter.barEnd);
        Json meterGrid = Json::array();
        while (gridQn < visibleEnd) {
            const auto position = tempo.bar_at_qn(gridQn);
            const bool accent = position.beat == 1;
            const double x = left + static_cast<double>(gridQn - startBeat) * pixelsPerBeat;
            cairo_set_source_rgba(cairo, accent ? 0.62 : 0.40, accent ? 0.65 : 0.43,
                                  accent ? 0.70 : 0.46, accent ? 0.42 : 0.18);
            cairo_set_line_width(cairo, accent ? 1.0 : 0.6);
            cairo_move_to(cairo, x, top);
            cairo_line_to(cairo, x, bottom);
            cairo_stroke(cairo);
            if (accent) drawText(cairo, std::to_string(position.bar), x + 3, 39, 40, 14, "#a7b0bc");
            if (meterGrid.size() >= 16'384) {
                throw std::length_error("arrangement meter grid exceeds the rendering limit");
            }
            meterGrid.push_back({{"qn", static_cast<double>(gridQn)},
                                 {"frame", tempo.frame_at_qn(gridQn)},
                                 {"bar", position.bar}, {"beat", position.beat},
                                 {"numerator", position.numerator},
                                 {"denominator", position.denominator},
                                 {"accent", accent}, {"x", x}});
            long double nextQn = std::min(gridQn + 4.0L / position.denominator, position.barEnd);
            // barEnd already truncates this beat at the next meter change.
            if (!(nextQn > gridQn)) throw std::logic_error("meter grid did not advance");
            gridQn = nextQn;
        }
        std::map<std::string, std::size_t, std::less<>> rowByTrack;
        for (std::size_t index = 0; index < tracks.size(); ++index) rowByTrack.emplace(tracks[index]->id, index);
        for (const auto& clip : project.clips) {
            const auto row = rowByTrack.find(clip.trackId);
            if (row == rowByTrack.end()) continue;
            long double clipStart = beatValue(clip.start);
            long double clipEnd = clipStart + beatValue(clip.length);
            if (clip.timebase == ClipTimebase::absolute) {
                clipStart = projectClock.at_frame(clip.absoluteFrameAnchor).qn;
                const auto duration = clip.absoluteDurationFrames != 0 ? clip.absoluteDurationFrames :
                                      clip.sourceEndFrame > clip.sourceStartFrame ? clip.sourceEndFrame - clip.sourceStartFrame : 0;
                if (duration > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
                    throw std::overflow_error("absolute clip range exceeds the project frame domain");
                }
                clipEnd = projectClock.at_frame(clip.absoluteFrameAnchor + duration).qn;
            }
            if (clipEnd <= startBeat || clipStart >= visibleEnd) continue;
            const long double clippedStart = std::max(clipStart, startBeat);
            const long double clippedEnd = std::min(clipEnd, visibleEnd);
            const double x = left + static_cast<double>(clippedStart - startBeat) * pixelsPerBeat;
            const double clipWidth = std::max(2.0, static_cast<double>(clippedEnd - clippedStart) * pixelsPerBeat);
            const double rowY = top + static_cast<double>(row->second) * laneHeight;
            const double clipHeight = std::max(5.0, std::min(22.0, laneHeight - 8.0));
            const double y = rowY + std::max(3.0, (laneHeight - clipHeight) / 2.0);
            setSource(cairo, trackColor(*tracks[row->second], row->second), 0.95);
            cairo_rectangle(cairo, x, y, clipWidth, clipHeight);
            cairo_fill(cairo);
            std::string label = clip.id;
            if (!clip.patternId.empty()) {
                const auto pattern = std::find_if(project.patterns.begin(), project.patterns.end(),
                    [&](const Pattern& value) { return value.id == clip.patternId; });
                if (pattern != project.patterns.end() && !pattern->name.empty()) label = pattern->name;
            } else if (!clip.assetId.empty()) label = clip.assetId;
            drawText(cairo, label, x + 4, y + 2, clipWidth - 8, clipHeight - 4, "#101318");
        }
        bridge_.progress(0.78);
        cairo_destroy(cairo);
        const cairo_status_t pngStatus = cairo_surface_write_to_png(surface, path.c_str());
        cairo_surface_destroy(surface);
        if (pngStatus != CAIRO_STATUS_SUCCESS) throw std::runtime_error("Cairo failed to write the arrangement PNG");
        std::error_code sizeError;
        const auto bytes = std::filesystem::file_size(path, sizeError);
        if (sizeError || bytes < 8) throw std::runtime_error("arrangement PNG artifact is empty");
        Json lanes = Json::array();
        for (std::size_t index = 0; index < tracks.size(); ++index) {
            lanes.push_back({{"track_id", tracks[index]->id}, {"y", top + static_cast<double>(index) * laneHeight},
                             {"height", laneHeight}});
        }
        const ArtifactDescriptor artifact = bridge_.registerFile(path, "image/png",
            Json{{"view", "arrangement"}, {"width", width}, {"height", height},
                 {"delay_compensation_frames", nullptr},
                 {"rendering_original_sources", false}, {"original_sources_reason", nullptr}});
        Json result = provenance(job, sampleRate, frameStart, frameEnd, "arrangement",
                                 "image/png", 0.0, std::nullopt, false, {});
        result["musical_range"] = musicalRange(tempo, frameStart, frameEnd);
        result["view"] = "arrangement";
        result["media"] = {{"path", path.string()}, {"artifact_id", artifact.id},
                           {"mime_type", "image/png"}, {"bytes", bytes},
                           {"sha256", artifact.sha256}, {"width", width}, {"height", height},
                           {"delay_compensation_frames", nullptr},
                           {"rendering_original_sources", false},
                           {"original_sources_reason", nullptr},
                           {"retained_until_seconds", options_.artifactLifetime.count()}};
        result["coordinate_transform"] = {{"space", "quarter_notes"},
                                           {"sample_rate", sampleRate},
                                           {"frame_start", frameStart}, {"frame_end", frameEnd},
                                           {"start", static_cast<double>(startBeat)},
                                           {"end", static_cast<double>(visibleEnd)},
                                           {"x_origin", left}, {"pixels_per_quarter", pixelsPerBeat},
                                           {"meter_grid", std::move(meterGrid)},
                                           {"lanes", std::move(lanes)}};
        result["listening_claim"] = false;
        bridge_.progress(0.98);
        return result;
    }

};

RenderResult renderOffline(const RenderInput& input, const ObservationProviderOptions& options,
                           RenderBridge& bridge) {
    return OfflineRenderer(input, options, bridge).execute();
}

} // namespace divisi::observation::detail
