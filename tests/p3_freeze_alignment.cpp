#include <divisi/delivery.hpp>
#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/freeze_edit.hpp>
#include <divisi/media.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint64_t kFramesPerQuarter = kSampleRate / 2U;
constexpr std::uint64_t kComparisonFrames = 768'000;
constexpr std::uint64_t kComparisonStart = 64U * kFramesPerQuarter; // bar 17, inclusive
constexpr std::uint64_t kComparisonEnd = kComparisonStart + kComparisonFrames;
constexpr std::uint64_t kProgramEnd = 128U * kFramesPerQuarter; // 32 bars
constexpr std::string_view kFreezeTrack = kDemoMidSawTrackId;
constexpr std::string_view kSourceFilterId = "test.demo.mid_saw.prefader_filter";

class ScratchProject final {
public:
    ScratchProject() {
        static std::atomic_uint64_t sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() /
            ("divisi-p3-freeze-alignment-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".divisi");
    }
    ~ScratchProject() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }
    ScratchProject(const ScratchProject&) = delete;
    ScratchProject& operator=(const ScratchProject&) = delete;
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
private:
    std::filesystem::path root_;
};

[[nodiscard]] std::vector<std::uint8_t> readBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open test artifact");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] const ExportArtifact* midiArtifact(const ExportResult& result) {
    const auto found = std::find_if(result.manifest.artifacts.begin(), result.manifest.artifacts.end(),
        [](const ExportArtifact& artifact) { return artifact.kind == ExportArtifactKind::midi; });
    return found == result.manifest.artifacts.end() ? nullptr : &*found;
}

[[nodiscard]] ExportResult exportMidi(const Project& project,
                                     const std::filesystem::path& root,
                                     std::string_view name) {
    ExportPlan plan;
    plan.destination = root / std::string(name);
    plan.startFrame = 0;
    plan.endFrame = kProgramEnd;
    plan.stereoMix = false;
    plan.midi = true;
    const auto exported = export_snapshot(project, root, plan);
    REQUIRE_MESSAGE(exported.has_value(), (exported ? "" : exported.error().message));
    return std::move(*exported);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error") || !response["error"].is_object()) return {};
    const Json data = response["error"].value("data", Json::object());
    return data.is_object() ? data.value("code", std::string{}) : std::string{};
}

[[nodiscard]] std::string commitEdit(Session& session, const ClientContext& client,
                                     std::string_view baseRevision, Json ops,
                                     std::string_view key) {
    const Json staged = session.dispatch({
        {"jsonrpc", "2.0"}, {"id", std::string(key) + "-edit"}, {"method", "edit"},
        {"params", {{"branch", "main"}, {"base_revision", baseRevision},
                    {"idempotency_key", std::string(key) + "-stage"},
                    {"label", std::string(key)}, {"ops", std::move(ops)}}}}, client);
    REQUIRE_MESSAGE(staged.contains("result"), staged.dump());
    const std::string transaction = staged.at("result").at("transaction_id").get<std::string>();
    const Json committed = session.dispatch({
        {"jsonrpc", "2.0"}, {"id", std::string(key) + "-commit"}, {"method", "commit"},
        {"params", {{"branch", "main"}, {"transaction_id", transaction},
                    {"expected_head", baseRevision},
                    {"idempotency_key", std::string(key) + "-commit-key"}}}}, client);
    REQUIRE_MESSAGE(committed.contains("result"), committed.dump());
    return committed.at("result").at("revision").get<std::string>();
}

void appendPrefaderFilter(Project& project) {
    Track* source = findTrack(project, kFreezeTrack);
    REQUIRE(source != nullptr);
    Device filter;
    filter.id = std::string(kSourceFilterId);
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"resonance", 0.70710678},
                         {"mode", 4.0}, {"depth_octaves", 0.0},
                         {"attack_ms", 2.0}, {"release_ms", 150.0}};
    source->deviceIds.push_back(filter.id);
    project.devices.push_back(std::move(filter));
}

[[nodiscard]] const Note* crossingNote(const Project& project) {
    const Pattern* source = findPattern(project, "demo.mid_saw.pattern");
    if (source == nullptr) return nullptr;
    const auto note = std::find_if(source->notes.begin(), source->notes.end(), [](const Note& item) {
        return item.id == "demo.mid_saw.crossing_bar16_fsharp";
    });
    return note == source->notes.end() ? nullptr : &*note;
}

[[nodiscard]] bool sameMidiSources(const Project& before, const Project& after) {
    if (before.patterns.size() != after.patterns.size() || before.clips.size() != after.clips.size())
        return false;
    const auto sameExpression = [](const std::vector<ExpressionPoint>& x,
                                   const std::vector<ExpressionPoint>& y) {
        if (x.size() != y.size()) return false;
        for (std::size_t point = 0; point < x.size(); ++point) {
            if (x[point].offset != y[point].offset || x[point].value != y[point].value)
                return false;
        }
        return true;
    };
    for (std::size_t index = 0; index < before.patterns.size(); ++index) {
        const Pattern& left = before.patterns[index];
        const Pattern& right = after.patterns[index];
        if (left.id != right.id || left.loopDuration != right.loopDuration ||
            left.notes.size() != right.notes.size() || left.midiControls.size() != right.midiControls.size())
            return false;
        for (std::size_t noteIndex = 0; noteIndex < left.notes.size(); ++noteIndex) {
            const Note& a = left.notes[noteIndex];
            const Note& b = right.notes[noteIndex];
            if (a.id != b.id || a.start != b.start || a.length != b.length ||
                a.pitch != b.pitch || a.channel != b.channel || a.cents != b.cents ||
                a.velocity != b.velocity ||
                !sameExpression(a.pitchExpression, b.pitchExpression) ||
                !sameExpression(a.pressureExpression, b.pressureExpression) ||
                !sameExpression(a.timbreExpression, b.timbreExpression)) return false;
        }
        for (std::size_t controlIndex = 0; controlIndex < left.midiControls.size(); ++controlIndex) {
            const MidiControlPoint& a = left.midiControls[controlIndex];
            const MidiControlPoint& b = right.midiControls[controlIndex];
            if (a.id != b.id || a.at != b.at || a.channel != b.channel || a.kind != b.kind ||
                a.controller != b.controller || a.value != b.value) return false;
        }
    }
    for (std::size_t index = 0; index < before.clips.size(); ++index) {
        const Clip& a = before.clips[index];
        const Clip& b = after.clips[index];
        if (a.id != b.id || a.trackId != b.trackId || a.start != b.start || a.length != b.length ||
            a.timebase != b.timebase || a.patternId != b.patternId || a.assetId != b.assetId ||
            a.sourceStartFrame != b.sourceStartFrame || a.sourceEndFrame != b.sourceEndFrame ||
            a.loop != b.loop || a.transpose != b.transpose || a.gain != b.gain ||
            a.sourceOffset != b.sourceOffset || a.absoluteFrameAnchor != b.absoluteFrameAnchor ||
            a.absoluteDurationFrames != b.absoluteDurationFrames) return false;
    }
    return true;
}

struct TapPower {
    long double power{};
    std::uint64_t frames{};
    double peak{};
    void add(Stereo sample) {
        const double left = sample.l;
        const double right = sample.r;
        power += static_cast<long double>(left * left + right * right);
        ++frames;
        peak = std::max(peak, std::max(std::abs(left), std::abs(right)));
    }
    [[nodiscard]] double rms() const {
        return frames == 0 ? 0.0 : std::sqrt(static_cast<double>(power / (2.0L * frames)));
    }
};

struct RenderWindow {
    std::vector<Stereo> master;
    std::vector<Stereo> sourcePre;
    TapPower sourcePrePower;
    TapPower bus;
    TapPower reverbReturn;
    double masterPeak{};
    double minModulatedCutoff{std::numeric_limits<double>::infinity()};
    double maxModulatedCutoff{};
};
[[nodiscard]] RenderWindow renderWindow(Engine& engine, std::uint64_t startFrame,
                                        std::uint64_t frames, std::uint32_t blockFrames) {

    REQUIRE(startFrame >= 2);
    REQUIRE(frames == kComparisonFrames);
    REQUIRE(startFrame + frames == kComparisonEnd);
    const std::uint64_t captureStart = startFrame - 2U;
    constexpr std::uint64_t guardFrames = 4;
    const std::uint64_t captureFrames = frames + guardFrames;
    REQUIRE(engine.prepare_playback(captureStart));

    const TapHandle sourcePre = engine.find_tap(std::string(kFreezeTrack) + "/pre");
    const TapHandle bus = engine.find_tap(kDemoChordBusTrackId);
    const TapHandle returned = engine.find_tap(kDemoReverbTrackId);
    const ParameterHandle modulatedCutoff = engine.find_parameter("demo.chord_bus.filter", "cutoff");
    REQUIRE(sourcePre);
    REQUIRE(bus);
    REQUIRE(returned);
    REQUIRE(modulatedCutoff);

    RenderWindow result;
    result.master.resize(static_cast<std::size_t>(captureFrames));
    result.sourcePre.resize(static_cast<std::size_t>(captureFrames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t cursor = 0;
    while (cursor < captureFrames) {
        const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            blockFrames, captureFrames - cursor));
        REQUIRE(engine.render(left.data(), right.data(), amount));
        const auto preBlock = engine.tap_buffer(sourcePre);
        const auto busBlock = engine.tap_buffer(bus);
        const auto returnBlock = engine.tap_buffer(returned);
        REQUIRE(preBlock.size() == amount);
        REQUIRE(busBlock.size() == amount);
        REQUIRE(returnBlock.size() == amount);
        for (std::uint32_t sample = 0; sample < amount; ++sample) {
            const std::size_t outputIndex = static_cast<std::size_t>(cursor + sample);
            const Stereo masterSample{left[sample], right[sample]};
            result.master[outputIndex] = masterSample;
            result.sourcePre[outputIndex] = preBlock[sample];
            result.sourcePrePower.add(preBlock[sample]);
            result.masterPeak = std::max(result.masterPeak,
                std::max(std::abs(static_cast<double>(masterSample.l)),
                         std::abs(static_cast<double>(masterSample.r))));
            result.bus.add(busBlock[sample]);
            result.reverbReturn.add(returnBlock[sample]);
            if (!std::isfinite(preBlock[sample].l) || !std::isfinite(preBlock[sample].r) ||
                !std::isfinite(masterSample.l) || !std::isfinite(masterSample.r) ||
                !std::isfinite(busBlock[sample].l) || !std::isfinite(busBlock[sample].r) ||
                !std::isfinite(returnBlock[sample].l) || !std::isfinite(returnBlock[sample].r)) {
                FAIL("render contains non-finite audio");
            }
        }
        const double target = engine.parameter_target(modulatedCutoff);
        result.minModulatedCutoff = std::min(result.minModulatedCutoff, target);
        result.maxModulatedCutoff = std::max(result.maxModulatedCutoff, target);
        cursor += amount;
    }
    CHECK(engine.frame_position() == captureStart + captureFrames);
    return result;
}

struct AlignmentError {
    int lag{};
    double rms{};
    [[nodiscard]] double dbfs() const {
        return rms <= 0.0 ? -std::numeric_limits<double>::infinity() : 20.0 * std::log10(rms);
    }
};

[[nodiscard]] AlignmentError compareRegion(const std::vector<Stereo>& reference,
                                           const std::vector<Stereo>& candidate,
                                           std::uint64_t frameCount) {
    constexpr std::int64_t centerGuard = 2;
    AlignmentError best{0, std::numeric_limits<double>::infinity()};
    for (int lag = -2; lag <= 2; ++lag) {
        long double errorPower = 0.0L;
        for (std::uint64_t index = 0; index < frameCount; ++index) {
            const auto referenceIndex = static_cast<std::int64_t>(centerGuard) +
                                        static_cast<std::int64_t>(index);
            const auto candidateIndex = referenceIndex + lag;
            REQUIRE((referenceIndex >= 0 && candidateIndex >= 0));
            REQUIRE(static_cast<std::size_t>(referenceIndex) < reference.size());
            REQUIRE(static_cast<std::size_t>(candidateIndex) < candidate.size());
            const Stereo a = reference[static_cast<std::size_t>(referenceIndex)];
            const Stereo b = candidate[static_cast<std::size_t>(candidateIndex)];
            const long double left = static_cast<long double>(a.l) - b.l;
            const long double right = static_cast<long double>(a.r) - b.r;
            errorPower += left * left + right * right;
        }
        const double rms = std::sqrt(static_cast<double>(errorPower /
            (2.0L * static_cast<long double>(frameCount))));
        if (rms < best.rms) best = {lag, rms};
    }
    return best;
}

[[nodiscard]] Project makeLatencyFixture(std::vector<Stereo>& sourceA,
                                         std::vector<Stereo>& sourceB) {
    Project project;
    project.id = "test.p3.freeze-alignment.pdc";
    project.name = "P3 freeze alignment PDC paths";
    project.sampleRate = kSampleRate;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}}};

    Track a;
    a.id = "alignment.a";
    a.kind = TrackKind::audio;
    a.order = 0;
    a.outputId = "alignment.bus";
    a.deviceIds = {"alignment.source37"};
    Track b;
    b.id = "alignment.b";
    b.kind = TrackKind::audio;
    b.order = 1;
    b.outputId = "alignment.bus";
    Track bus;
    bus.id = "alignment.bus";
    bus.kind = TrackKind::bus;
    bus.order = 2;
    bus.outputId = "alignment.master";
    bus.deviceIds = {"alignment.bus11"};
    Track master;
    master.id = "alignment.master";
    master.kind = TrackKind::master;
    master.order = 3;
    project.tracks = {a, b, bus, master};

    Device sourceLimiter;
    sourceLimiter.id = "alignment.source37";
    sourceLimiter.kind = "limiter";
    sourceLimiter.parameters = {{"lookahead_frames", 37.0}, {"ceiling_db", 0.0}};
    Device busLimiter;
    busLimiter.id = "alignment.bus11";
    busLimiter.kind = "limiter";
    busLimiter.parameters = {{"lookahead_frames", 11.0}, {"ceiling_db", 0.0}};
    project.devices = {sourceLimiter, busLimiter};

    constexpr std::uint64_t frames = 2'048;
    sourceA.assign(frames, Stereo{});
    sourceB.assign(frames, Stereo{});
    sourceA[128] = {0.125F, -0.25F};
    sourceA[777] = {-0.25F, 0.125F};
    sourceB[128] = {0.0625F, -0.125F};
    sourceB[777] = {0.125F, -0.0625F};
    project.assets = {
        Asset{"alignment.asset.a", "test-a", "audio/wav", "memory:alignment-a", kSampleRate, 2, frames, {}},
        Asset{"alignment.asset.b", "test-b", "audio/wav", "memory:alignment-b", kSampleRate, 2, frames, {}},
    };
    const auto addClip = [frames](Project& destination, std::string id, std::string trackId,
                            std::string assetId) {
        Clip clip;
        clip.id = std::move(id);
        clip.trackId = std::move(trackId);
        clip.assetId = std::move(assetId);
        clip.timebase = ClipTimebase::absolute;
        clip.absoluteFrameAnchor = 0;
        clip.absoluteDurationFrames = frames;
        clip.sourceStartFrame = 0;
        clip.sourceEndFrame = frames;
        destination.clips.push_back(std::move(clip));
    };
    addClip(project, "alignment.clip.a", "alignment.a", "alignment.asset.a");
    addClip(project, "alignment.clip.b", "alignment.b", "alignment.asset.b");
    return project;
}

[[nodiscard]] std::vector<Stereo> renderLatencyFixture(const Project& project,
                                                       std::span<const AudioAssetView> assets,
                                                       std::uint32_t callbackFrames) {
    EngineConfig config;
    config.sampleRate = kSampleRate;
    config.maxFrames = 256;
    EngineCompileOptions options;
    options.assets = assets;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine, error);
    CHECK(engine->latency_frames() == 48);
    CHECK(engine->tap_latency(engine->find_tap("alignment.a")) == 37);
    CHECK(engine->tap_latency(engine->find_tap("alignment.b")) == 0);
    CHECK(engine->tap_latency(engine->find_tap("alignment.bus")) == 48);
    CHECK(engine->tap_latency(engine->find_tap("alignment.master")) == 48);
    REQUIRE(engine->prepare_playback(0, 2'048));

    std::vector<Stereo> result(2'048);
    std::vector<float> left(callbackFrames), right(callbackFrames);
    std::uint64_t cursor = 0;
    while (cursor < result.size()) {
        const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            callbackFrames, result.size() - cursor));
        REQUIRE(engine->render(left.data(), right.data(), amount));
        const auto a = engine->tap_buffer(engine->find_tap("alignment.a"));
        const auto b = engine->tap_buffer(engine->find_tap("alignment.b"));
        REQUIRE(a.size() == amount);
        REQUIRE(b.size() == amount);
        for (std::uint32_t index = 0; index < amount; ++index) {
            result[static_cast<std::size_t>(cursor + index)] = {left[index], right[index]};
            CHECK(std::abs(left[index]) < 1.0F);
            CHECK(std::abs(right[index]) < 1.0F);
            if (cursor + index == 128U) {
                CHECK(a[index].l == doctest::Approx(0.125F).epsilon(1e-6));
                CHECK(a[index].r == doctest::Approx(-0.25F).epsilon(1e-6));
                CHECK(b[index].l == doctest::Approx(0.0625F).epsilon(1e-6));
                CHECK(b[index].r == doctest::Approx(-0.125F).epsilon(1e-6));
                CHECK(left[index] == doctest::Approx(0.1875F).epsilon(1e-6));
                CHECK(right[index] == doctest::Approx(-0.375F).epsilon(1e-6));
            }
        }
        cursor += amount;
    }
    CHECK(engine->frame_position() == result.size());
    return result;
}

} // namespace

TEST_CASE("P3 freeze alignment: verified demo freeze preserves MIDI, bypasses source DSP, and reopens/unfreezes") {
    ScratchProject scratch;
    Project fixture = make_demo_project(DemoVariant::filter);
    appendPrefaderFilter(fixture);
    REQUIRE(validate(fixture).ok());

    const Track* sourceFixture = findTrack(fixture, kFreezeTrack);
    const Track* busFixture = findTrack(fixture, kDemoChordBusTrackId);
    const Track* returnFixture = findTrack(fixture, kDemoReverbTrackId);
    REQUIRE(sourceFixture != nullptr);
    REQUIRE(busFixture != nullptr);
    REQUIRE(returnFixture != nullptr);
    CHECK(sourceFixture->kind == TrackKind::instrument);
    CHECK(sourceFixture->faderDb == doctest::Approx(-3.0));
    const std::vector<std::string> originalDeviceIds = sourceFixture->deviceIds;
    CHECK(sourceFixture->deviceIds.size() == 2);
    CHECK(busFixture->faderDb == doctest::Approx(-1.5));
    CHECK(std::any_of(busFixture->sends.begin(), busFixture->sends.end(), [](const Send& send) {
        return send.targetTrackId == kDemoReverbTrackId && !send.sidechain && send.gain > 0.0;
    }));
    CHECK(findDevice(fixture, "demo.reverb_return.reverb") != nullptr);
    CHECK(std::any_of(fixture.modulations.begin(), fixture.modulations.end(), [](const Modulation& m) {
        return m.sourceDeviceId == "demo.chord_bus.envelope" &&
               m.target.deviceId == "demo.chord_bus.filter" && m.target.key == "cutoff";
    }));
    const Note* originalCrossing = crossingNote(fixture);
    REQUIRE(originalCrossing != nullptr);
    CHECK(originalCrossing->start == MusicalTime{60, 1});
    CHECK(originalCrossing->length == MusicalTime{8, 1});

    auto session = Session::createNew(scratch.root(), std::move(fixture));
    REQUIRE(session != nullptr);
    const ClientContext trusted = ClientContext::trustedStudio();
    const Project original = session->snapshot(trusted, "main");
    const std::string originalHead = session->state(trusted).headRevision;
    REQUIRE(original.revisionId == originalHead);

    const ExportResult originalMidi = exportMidi(original, scratch.root(), "midi-original");
    const ExportArtifact* originalMidiArtifact = midiArtifact(originalMidi);
    REQUIRE(originalMidiArtifact != nullptr);
    const auto originalSmf = readBytes(originalMidi.directory / originalMidiArtifact->fileName);
    REQUIRE(originalSmf.size() > 14);
    CHECK(std::string(originalSmf.begin(), originalSmf.begin() + 4) == "MThd");

    EngineConfig engineConfig;
    engineConfig.sampleRate = original.sampleRate;
    engineConfig.maxFrames = 256;
    engineConfig.seed = EngineConfig{}.seed;
    std::string baselineError;
    auto baselineEngine = Engine::compile(original, engineConfig, {}, &baselineError);
    REQUIRE_MESSAGE(baselineEngine, baselineError);
    CHECK(baselineEngine->schedule().notes.size() > 0);
    const auto baselineSchedule = baselineEngine->schedule();
    const auto scheduledCrossing = std::find_if(baselineSchedule.notes.begin(), baselineSchedule.notes.end(),
        [](const ScheduledNote& note) { return note.noteId == "demo.mid_saw.crossing_bar16_fsharp"; });
    REQUIRE(scheduledCrossing != baselineSchedule.notes.end());
    CHECK(scheduledCrossing->trackId == kFreezeTrack);
    CHECK(scheduledCrossing->startFrame == 60U * kFramesPerQuarter);
    CHECK(scheduledCrossing->endFrame == 68U * kFramesPerQuarter);

    TrackFreezeRequest request;
    request.branch = "main";
    request.expectedHead = originalHead;
    request.trackId = std::string(kFreezeTrack);
    request.algorithmVersion = 1;
    request.seed = engineConfig.seed;
    request.tailFrames = 0;
    auto preparedResult = prepare_track_freeze(original, session->projectRoot(), request);
    REQUIRE_MESSAGE(preparedResult.has_value(), (preparedResult ? "" : preparedResult.error().message));
    PreparedTrackFreeze prepared = std::move(*preparedResult);
    CHECK(prepared.sampleRate() == kSampleRate);
    CHECK(prepared.programEndFrame() == kProgramEnd);
    CHECK(prepared.audibleTailFrames() == 0);
    CHECK_FALSE(prepared.tailTruncated());
    CHECK(prepared.trackId() == kFreezeTrack);
    CHECK_FALSE(prepared.dependencyHash().empty());

    const SessionResult committed = session->commitTrackFreeze(trusted, std::move(prepared));
    REQUIRE_MESSAGE(committed.ok, (committed.code + ": " + committed.message));
    CHECK(committed.trackId == kFreezeTrack);
    const std::string frozenHead = committed.revisionId;
    const Project committedSnapshot = session->snapshot(trusted, "main");
    const Track* committedTrack = findTrack(committedSnapshot, kFreezeTrack);
    REQUIRE(committedTrack != nullptr);
    REQUIRE(committedTrack->preFaderFreeze.has_value());
    CHECK(committedTrack->preFaderFreeze->sampleRate == kSampleRate);
    CHECK(committedTrack->preFaderFreeze->programEndFrame == kProgramEnd);
    CHECK(committedTrack->preFaderFreeze->contentHash.size() == 64);
    CHECK(committedTrack->deviceIds == originalDeviceIds);
    CHECK(sameMidiSources(original, committedSnapshot));

    // Open the durable current head again rather than rendering a detached candidate.
    session.reset();
    session = Session::open(scratch.root());
    REQUIRE(session != nullptr);
    CHECK(session->state(trusted).headRevision == frozenHead);
    const Project frozenProject = session->snapshot(trusted, "main");
    const Track* frozenTrack = findTrack(frozenProject, kFreezeTrack);
    REQUIRE(frozenTrack != nullptr);
    REQUIRE(frozenTrack->preFaderFreeze.has_value());
    CHECK(frozenTrack->preFaderFreeze->assetId == committedTrack->preFaderFreeze->assetId);
    CHECK(findDevice(original, kSourceFilterId) != nullptr);
    CHECK(findDevice(frozenProject, kSourceFilterId) != nullptr);
    CHECK(frozenTrack->deviceIds == findTrack(original, kFreezeTrack)->deviceIds);
    CHECK(sameMidiSources(original, frozenProject));
    REQUIRE(crossingNote(frozenProject) != nullptr);

    const ExportResult frozenMidi = exportMidi(frozenProject, scratch.root(), "midi-frozen");
    const ExportArtifact* frozenMidiArtifact = midiArtifact(frozenMidi);
    REQUIRE(frozenMidiArtifact != nullptr);
    CHECK(readBytes(frozenMidi.directory / frozenMidiArtifact->fileName) == originalSmf);

    // A frozen source effect edit is rejected, while the durable head remains unchanged.
    const Json effectEdit = session->dispatch({
        {"jsonrpc", "2.0"}, {"id", "freeze-source-effect-edit"}, {"method", "edit"},
        {"params", {{"branch", "main"}, {"base_revision", frozenHead},
                    {"idempotency_key", "freeze-source-effect-edit"},
                    {"label", "Forbidden source effect edit"},
                    {"ops", Json::array({{{"op", "parameter.set"},
                        {"target", std::string(kSourceFilterId) + "/cutoff"},
                        {"value", 10'000.0}, {"unit", "Hz"}}})}}}}, trusted);
    std::string rejectedCode = errorCode(effectEdit);
    if (rejectedCode.empty() && effectEdit.contains("result")) {
        const std::string transaction = effectEdit.at("result").at("transaction_id").get<std::string>();
        const Json attemptedCommit = session->dispatch({
            {"jsonrpc", "2.0"}, {"id", "freeze-source-effect-commit"}, {"method", "commit"},
            {"params", {{"branch", "main"}, {"transaction_id", transaction},
                        {"expected_head", frozenHead},
                        {"idempotency_key", "freeze-source-effect-commit"}}}}, trusted);
        rejectedCode = errorCode(attemptedCommit);
    }
    CHECK(rejectedCode == "FROZEN_SOURCE_LOCKED");
    CHECK(session->state(trusted).headRevision == frozenHead);

    // Load the verified managed freeze PCM from the reopened project and compile the actual frozen graph.
    auto decoded = load_project_assets(frozenProject, session->projectRoot());
    REQUIRE_MESSAGE(decoded.has_value(), (decoded ? "" : decoded.error().message));
    const auto assetViews = make_audio_asset_views(*decoded);
    EngineCompileOptions frozenCompileOptions;
    frozenCompileOptions.assets = assetViews;
    std::string frozenCompileError;
    auto frozenEngine = Engine::compile(frozenProject, engineConfig, frozenCompileOptions,
                                        &frozenCompileError);
    REQUIRE_MESSAGE(frozenEngine, frozenCompileError);
    const TrackHandle frozenHandle = frozenEngine->find_track(kFreezeTrack);
    const auto frozenSchedule = frozenEngine->schedule();
    const auto frozenCrossing = std::find_if(frozenSchedule.notes.begin(), frozenSchedule.notes.end(),
        [](const ScheduledNote& note) { return note.noteId == "demo.mid_saw.crossing_bar16_fsharp"; });
    REQUIRE(frozenCrossing != frozenSchedule.notes.end());
    CHECK(frozenCrossing->trackId == kFreezeTrack);
    CHECK(frozenCrossing->startFrame == 60U * kFramesPerQuarter);
    CHECK(frozenCrossing->endFrame == 68U * kFramesPerQuarter);
    CHECK(frozenEngine->track_execution_stats(frozenHandle).frozen);
    CHECK(frozenEngine->track_execution_stats(frozenHandle).activeDevices == 0);
    CHECK(frozenEngine->track_execution_stats(frozenHandle).deviceCalls == 0);
    CHECK(frozenEngine->track_execution_stats(frozenHandle).clipReads == 0);
    CHECK(frozenEngine->track_execution_stats(frozenHandle).frozenReads == 0);
    CHECK_FALSE(frozenEngine->find_device(kSourceFilterId));
    CHECK_FALSE(frozenEngine->find_tap(std::string(kFreezeTrack) + "/dry"));
    CHECK_FALSE(frozenEngine->find_parameter(kSourceFilterId, "cutoff"));

    // A real synth-voice source that exists on the editable track is intentionally unavailable in the frozen graph.
    constexpr std::array<std::string_view, 1> sourceVoiceProbe{
        "demo.mid_saw.synth/voice/0/out"};
    EngineCompileOptions probeOptions = frozenCompileOptions;
    probeOptions.probeSources = sourceVoiceProbe;
    std::string probeError;
    auto fakeVoiceProbe = Engine::compile(frozenProject, engineConfig, probeOptions, &probeError);
    CHECK_FALSE(fakeVoiceProbe);
    CHECK(probeError.find("unsupported probe source") != std::string::npos);

    const RenderWindow originalRender = renderWindow(*baselineEngine, kComparisonStart,
                                                     kComparisonFrames, 256);
    const RenderWindow frozenRender = renderWindow(*frozenEngine, kComparisonStart,
                                                   kComparisonFrames, 256);
    CHECK(originalRender.masterPeak < 0.98);
    CHECK(frozenRender.masterPeak < 0.98);
    CHECK(originalRender.sourcePre.size() == frozenRender.sourcePre.size());
    CHECK(originalRender.sourcePrePower.rms() > 0.0);
    CHECK(frozenRender.sourcePrePower.rms() > 0.0);
    CHECK(originalRender.bus.rms() > 0.0);
    CHECK(frozenRender.bus.rms() > 0.0);
    CHECK(originalRender.reverbReturn.rms() > 0.0);
    CHECK(originalRender.minModulatedCutoff < 3'000.0);
    CHECK(frozenRender.minModulatedCutoff < 3'000.0);
    CHECK(originalRender.maxModulatedCutoff > originalRender.minModulatedCutoff);
    CHECK(frozenRender.maxModulatedCutoff > frozenRender.minModulatedCutoff);

    const AlignmentError masterError = compareRegion(originalRender.master, frozenRender.master,
                                                     kComparisonFrames);
    const AlignmentError preFaderError = compareRegion(originalRender.sourcePre, frozenRender.sourcePre,
                                                       kComparisonFrames);
    CHECK(std::abs(masterError.lag) <= 1);
    CHECK(masterError.dbfs() <= -90.0);
    CHECK(std::abs(preFaderError.lag) <= 1);
    CHECK(preFaderError.dbfs() <= -90.0);

    // Alternate seeks reconstruct from frame zero and remain tied to the same frozen PCM.
    for (const std::uint64_t offset : {257ULL, 64'001ULL}) {
        const std::uint64_t seekFrame = kComparisonStart + offset;
        REQUIRE(frozenEngine->prepare_playback(seekFrame));
        constexpr std::uint32_t seekFrames = 256;
        std::array<float, seekFrames> left{}, right{};
        REQUIRE(frozenEngine->render(left.data(), right.data(), seekFrames));
        CHECK(frozenEngine->frame_position() == seekFrame + seekFrames);
        std::vector<Stereo> seekOutput(seekFrames);
        for (std::uint32_t index = 0; index < seekFrames; ++index)
            seekOutput[index] = {left[index], right[index]};
        std::vector<Stereo> originalSlice(seekFrames);
        const std::size_t selectedIndex = static_cast<std::size_t>(offset + 2U);
        std::copy_n(originalRender.master.begin() + static_cast<std::ptrdiff_t>(selectedIndex),
                    seekFrames, originalSlice.begin());
        const AlignmentError seekError = compareRegion(originalSlice, seekOutput, seekFrames - 4U);
        CHECK(std::abs(seekError.lag) <= 1);
        CHECK(seekError.dbfs() <= -90.0);
    }

    const EngineTrackExecutionStats frozenStats = frozenEngine->track_execution_stats(frozenHandle);
    CHECK(frozenStats.frozen);
    CHECK(frozenStats.activeDevices == 0);
    CHECK(frozenStats.deviceCalls == 0);
    CHECK(frozenStats.clipReads == 0);
    CHECK(frozenStats.dispatchedEvents == 0);
    CHECK(frozenStats.frozenReads > 0);
    const auto busStats = frozenEngine->track_execution_stats(
        frozenEngine->find_track(kDemoChordBusTrackId));
    const auto returnStats = frozenEngine->track_execution_stats(
        frozenEngine->find_track(kDemoReverbTrackId));
    CHECK(busStats.deviceCalls > 0);
    CHECK(returnStats.deviceCalls > 0);

    // The source input, clips, patterns and effect chain stay in the current project.
    const double editedFaderDb = -8.0;
    const std::string editedHead = commitEdit(*session, trusted, frozenHead,
        Json::array({{{"op", "track.update"}, {"track_id", std::string(kFreezeTrack)},
                      {"fields", {{"fader_db", editedFaderDb}}}}}),
        "freeze-human-post-fader-edit");
    const Project editedWhileFrozen = session->snapshot(trusted, "main");
    const Track* editedTrack = findTrack(editedWhileFrozen, kFreezeTrack);
    REQUIRE(editedTrack != nullptr);
    CHECK(editedTrack->faderDb == doctest::Approx(editedFaderDb));
    REQUIRE(editedTrack->preFaderFreeze.has_value());
    CHECK(sameMidiSources(original, editedWhileFrozen));

    const SessionResult unfrozen = session->unfreezeTrack(
        trusted, "main", editedHead, kFreezeTrack);
    REQUIRE_MESSAGE(unfrozen.ok, (unfrozen.code + ": " + unfrozen.message));
    session.reset();
    session = Session::open(scratch.root());
    REQUIRE(session != nullptr);
    const Project restored = session->snapshot(trusted, "main");
    const Track* restoredTrack = findTrack(restored, kFreezeTrack);
    REQUIRE(restoredTrack != nullptr);
    CHECK_FALSE(restoredTrack->preFaderFreeze.has_value());
    CHECK(restoredTrack->faderDb == doctest::Approx(editedFaderDb));
    CHECK(restoredTrack->deviceIds == findTrack(original, kFreezeTrack)->deviceIds);
    CHECK(sameMidiSources(original, restored));
    REQUIRE(crossingNote(restored) != nullptr);

    EngineConfig restoredConfig = engineConfig;
    std::string restoredError;
    auto restoredEngine = Engine::compile(restored, restoredConfig, {}, &restoredError);
    REQUIRE_MESSAGE(restoredEngine, restoredError);
    REQUIRE(restoredEngine->prepare_playback(0));
    std::array<float, 256> restoredLeft{}, restoredRight{};
    REQUIRE(restoredEngine->render(restoredLeft.data(), restoredRight.data(), 256));
    const auto restoredStats = restoredEngine->track_execution_stats(
        restoredEngine->find_track(kFreezeTrack));
    CHECK_FALSE(restoredStats.frozen);
    CHECK(restoredStats.deviceCalls > 0);
    CHECK(restoredStats.dispatchedEvents > 0);
    CHECK(restoredStats.frozenReads == 0);
}

TEST_CASE("P3 freeze alignment: real 37-plus-11-frame PDC stays stable at 64/128/256 callbacks") {
    std::vector<Stereo> sourceA;
    std::vector<Stereo> sourceB;
    const Project project = makeLatencyFixture(sourceA, sourceB);
    const std::array<AudioAssetView, 2> assets{{
        {"alignment.asset.a", sourceA.data(), sourceA.size(), kSampleRate},
        {"alignment.asset.b", sourceB.data(), sourceB.size(), kSampleRate},
    }};

    const auto render64 = renderLatencyFixture(project, assets, 64);
    const auto render128 = renderLatencyFixture(project, assets, 128);
    const auto render256 = renderLatencyFixture(project, assets, 256);
    REQUIRE(render64.size() == render128.size());
    REQUIRE(render64.size() == render256.size());
    CHECK(std::equal(render64.begin(), render64.end(), render128.begin(), [](Stereo a, Stereo b) {
        return a.l == b.l && a.r == b.r;
    }));
    CHECK(std::equal(render64.begin(), render64.end(), render256.begin(), [](Stereo a, Stereo b) {
        return a.l == b.l && a.r == b.r;
    }));
    CHECK(render64[128].l == doctest::Approx(0.1875F).epsilon(1e-6));
    CHECK(render64[128].r == doctest::Approx(-0.375F).epsilon(1e-6));
    CHECK(render64[777].l == doctest::Approx(-0.125F).epsilon(1e-6));
    CHECK(render64[777].r == doctest::Approx(0.0625F).epsilon(1e-6));
    CHECK(std::all_of(render64.begin(), render64.end(), [](Stereo sample) {
        return std::isfinite(sample.l) && std::isfinite(sample.r) &&
               std::abs(sample.l) < 1.0F && std::abs(sample.r) < 1.0F;
    }));
}
