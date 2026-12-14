#include <divisi/delivery.hpp>
#include <divisi/engine.hpp>
#include <divisi/media.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>


#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace divisi;

constexpr std::uint32_t kLookahead = 37;
constexpr std::uint64_t kFenceEnd = 20;
constexpr std::uint64_t kFenceStart = 10;

struct AudioFixture {
    Project project;
    std::vector<Stereo> samples;
    EngineConfig config{48'000.0, 64, 0x13579bdfULL};
};

[[nodiscard]] AudioFixture audio_fixture(std::uint64_t frames,
                                         std::optional<std::uint64_t> futureOnset = {}) {
    AudioFixture fixture;
    fixture.samples.assign(static_cast<std::size_t>(frames), Stereo{0.2F, 0.2F});
    if (futureOnset && *futureOnset < frames)
        fixture.samples[static_cast<std::size_t>(*futureOnset)] = {1.5F, 1.5F};

    fixture.project.id = "p3.pdc.media";
    fixture.project.name = "PDC media finite-fence fixture";
    fixture.project.sampleRate = 48'000;
    fixture.project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    fixture.project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}}};

    Asset asset;
    asset.id = "pdc.audio.asset";
    asset.mediaType = "audio/pcm";
    asset.uri = "pdc-audio-fixture";
    asset.sampleRate = 48'000;
    asset.channels = 2;
    asset.frames = frames;
    fixture.project.assets.push_back(asset);

    Track source;
    source.id = "pdc.source";
    source.kind = TrackKind::audio;
    source.order = 0;
    source.outputId = "pdc.master";
    Track master;
    master.id = "pdc.master";
    master.kind = TrackKind::master;
    master.order = 100;
    master.deviceIds = {"pdc.limiter"};
    fixture.project.tracks = {source, master};

    Device limiter;
    limiter.id = "pdc.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", kLookahead}};
    fixture.project.devices.push_back(limiter);

    Clip clip;
    clip.id = "pdc.audio.clip";
    clip.trackId = source.id;
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = asset.id;
    clip.sourceEndFrame = frames;
    clip.absoluteFrameAnchor = 0;
    clip.absoluteDurationFrames = frames;
    fixture.project.clips.push_back(clip);
    return fixture;
}

[[nodiscard]] std::unique_ptr<Engine> compile_audio(const AudioFixture& fixture,
                                                     std::string& error) {
    const AudioAssetView view{"pdc.audio.asset", fixture.samples.data(),
                              fixture.samples.size(), 48'000};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&view, 1);
    return Engine::compile(fixture.project, fixture.config, options, &error);
}

[[nodiscard]] std::vector<Stereo> render_frames(Engine& engine,
                                                 std::uint64_t frames,
                                                 std::uint32_t blockFrames) {
    std::vector<Stereo> output(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames);
    std::vector<float> right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        if (!engine.render(left.data(), right.data(), count))
            throw std::runtime_error("Engine rejected PDC test render block");
        for (std::uint32_t frame = 0; frame < count; ++frame)
            output[static_cast<std::size_t>(written + frame)] = {left[frame], right[frame]};
        written += count;
    }
    return output;
}

struct CancelPreroll {
    std::stop_source* stop{};
    std::uint32_t calls{};
};

void cancel_after_first_preroll(void* opaque, const OfflineProgress& progress) {
    auto& state = *static_cast<CancelPreroll*>(opaque);
    if (progress.preRollFrames != 0 && state.calls++ == 0) state.stop->request_stop();
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-p3-pdc-media-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] Project empty_master_project() {
    Project project;
    project.id = "p3.pdc.empty";
    project.name = "PDC empty graph";
    project.sampleRate = 48'000;
    Track master;
    master.id = "pdc.empty.master";
    master.kind = TrackKind::master;
    project.tracks.push_back(master);
    return project;
}

} // namespace

TEST_CASE("offline PDC fences a future onset at E even when the selected interval is shorter than L") {
    AudioFixture future = audio_fixture(kFenceEnd + 1, kFenceEnd);
    AudioFixture baseline = audio_fixture(kFenceEnd + 1);
    baseline.samples[static_cast<std::size_t>(kFenceEnd)] = {};
    std::string error;
    auto fencedEngine = compile_audio(future, error);
    REQUIRE_MESSAGE(fencedEngine != nullptr, error);
    auto baselineEngine = compile_audio(baseline, error);
    REQUIRE_MESSAGE(baselineEngine != nullptr, error);
    CHECK(fencedEngine->latency_frames() == kLookahead);

    OfflineRenderOptions options;
    options.startFrame = kFenceStart;
    options.endFrame = kFenceEnd;
    options.blockFrames = 7; // Deliberately split the short [S,E) interval oddly.
    options.captureSamples = true;
    options.captureTaps = {"pdc.source", "pdc.master"};
    const auto fenced = render_offline(*fencedEngine, options);
    const auto noFuture = render_offline(*baselineEngine, options);
    REQUIRE(fenced);
    REQUIRE(noFuture);
    CHECK(fenced->delayCompensationFrames == kLookahead);
    CHECK(fenced->selectedFrames == kFenceEnd - kFenceStart);
    CHECK(fenced->stats.frames == kFenceEnd - kFenceStart);
    CHECK(fenced->samples.size() == kFenceEnd - kFenceStart); // no L padding
    REQUIRE(fenced->taps.at("pdc.source").size() == fenced->samples.size());
    REQUIRE(fenced->taps.at("pdc.master").size() == fenced->samples.size());
    REQUIRE(noFuture->samples.size() == fenced->samples.size());
    for (std::size_t frame = 0; frame < fenced->samples.size(); ++frame) {
        CHECK(fenced->samples[frame].l == noFuture->samples[frame].l);
        CHECK(fenced->samples[frame].r == noFuture->samples[frame].r);
        CHECK(fenced->taps.at("pdc.source")[frame].l ==
              noFuture->taps.at("pdc.source")[frame].l);
    }

    auto continuousEngine = compile_audio(future, error);
    REQUIRE_MESSAGE(continuousEngine != nullptr, error);
    REQUIRE(continuousEngine->prepare_playback(0, std::nullopt));
    const auto continuous = render_frames(*continuousEngine, kFenceEnd, 5);
    // In continuous context the real limiter can see the large sample at E and
    // attenuates earlier frames inside its 37-frame lookahead window.
    CHECK(std::abs(continuous[static_cast<std::size_t>(kFenceStart)].l) <
          std::abs(fenced->samples.front().l) * 0.8F);
}

TEST_CASE("fixed and threshold tails keep the finite fence and aligned source taps") {
    AudioFixture fixture = audio_fixture(kFenceEnd + 1, kFenceEnd);
    std::string error;

    auto fixedEngine = compile_audio(fixture, error);
    REQUIRE_MESSAGE(fixedEngine != nullptr, error);
    OfflineRenderOptions fixed;
    fixed.startFrame = kFenceStart;
    fixed.endFrame = kFenceEnd;
    fixed.blockFrames = 6;
    fixed.captureSamples = true;
    fixed.captureTaps = {"pdc.source", "pdc.master"};
    fixed.tail.mode = TailMode::fixed;
    fixed.tail.fixedFrames = 9;
    const auto fixedResult = render_offline(*fixedEngine, fixed);
    REQUIRE(fixedResult);
    CHECK(fixedResult->delayCompensationFrames == kLookahead);
    CHECK(fixedResult->selectedFrames == kFenceEnd - kFenceStart);
    CHECK(fixedResult->tailFrames == 9);
    CHECK(fixedResult->stats.frames == kFenceEnd - kFenceStart + 9);
    CHECK(fixedResult->samples.size() == fixedResult->stats.frames);
    CHECK(fixedResult->taps.at("pdc.source").size() == fixedResult->stats.frames);
    CHECK(fixedResult->taps.at("pdc.master").size() == fixedResult->stats.frames);
    CHECK(fixedResult->taps.at("pdc.source")[kFenceEnd - kFenceStart].l == 0.0F);

    auto thresholdEngine = compile_audio(fixture, error);
    REQUIRE_MESSAGE(thresholdEngine != nullptr, error);
    OfflineRenderOptions threshold;
    threshold.startFrame = kFenceStart;
    threshold.endFrame = kFenceEnd;
    threshold.blockFrames = 5;
    threshold.captureSamples = true;
    threshold.captureTaps = {"pdc.source"};
    threshold.tail.mode = TailMode::threshold;
    threshold.tail.thresholdDbfs = 0.0;
    threshold.tail.quietFrames = 3;
    threshold.tail.maxFrames = 32;
    const auto thresholdResult = render_offline(*thresholdEngine, threshold);
    REQUIRE(thresholdResult);
    CHECK(thresholdResult->selectedFrames == kFenceEnd - kFenceStart);
    CHECK(thresholdResult->tailFrames == 3);
    CHECK(thresholdResult->stats.frames == kFenceEnd - kFenceStart + 3);
    CHECK(thresholdResult->samples.size() == thresholdResult->stats.frames);
    CHECK(thresholdResult->taps.at("pdc.source").size() == thresholdResult->stats.frames);
    CHECK_FALSE(thresholdResult->tailLimitReached);
}

TEST_CASE("offline PDC preroll remains block-cancellable for distant selections") {
    constexpr std::uint64_t startFrame = 50'000;
    AudioFixture fixture = audio_fixture(startFrame + 16);
    std::string error;
    auto engine = compile_audio(fixture, error);
    REQUIRE_MESSAGE(engine != nullptr, error);

    std::stop_source stop;
    CancelPreroll cancel{&stop};
    OfflineRenderCallbacks callbacks{&cancel, nullptr, cancel_after_first_preroll};
    OfflineRenderOptions options;
    options.startFrame = startFrame;
    options.endFrame = startFrame + 10;
    options.blockFrames = 64;
    options.stopToken = stop.get_token();
    const auto rendered = render_offline(*engine, options, nullptr, callbacks);
    REQUIRE(rendered);
    CHECK(rendered->cancelled);
    CHECK(rendered->delayCompensationFrames == kLookahead);
    CHECK(rendered->preRollFrames == 64);
    CHECK(rendered->preRollFrames < startFrame);
    CHECK(rendered->selectedFrames == 0);
}

TEST_CASE("offline zero-latency graph still renders the exact 768000-frame reference range") {
    Project project = empty_master_project();
    EngineConfig config;
    config.sampleRate = 48'000;
    config.maxFrames = 256;
    std::string error;
    auto engine = Engine::compile(project, config, {}, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);

    OfflineRenderOptions options;
    options.endFrame = 768'000;
    options.blockFrames = 256;
    const auto result = render_offline(*engine, options);
    REQUIRE(result);
    CHECK(result->delayCompensationFrames == 0);
    CHECK(result->selectedFrames == 768'000);
    CHECK(result->stats.frames == 768'000);
}

TEST_CASE("MIDI-only delivery reports no audio delay compensation") {
    TemporaryDirectory directory;
    Project project = empty_master_project();
    project.id = "p3.pdc.midi-only";
    project.name = "PDC MIDI-only export";
    Track instrument;
    instrument.id = "pdc.midi.track";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    instrument.outputId = "pdc.empty.master";
    instrument.deviceIds = {"pdc.midi.synth"};
    project.tracks.push_back(instrument);

    Device synth;
    synth.id = "pdc.midi.synth";
    synth.kind = "synth";
    synth.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    project.devices.push_back(synth);
    Pattern pattern;
    pattern.id = "pdc.midi.pattern";
    pattern.loopDuration = MusicalTime{4, 1};
    Note note;
    note.id = "pdc.midi.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{1, 1};
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "pdc.midi.clip";
    clip.trackId = instrument.id;
    clip.length = MusicalTime{4, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    ExportPlan plan;
    plan.destination = directory.path() / "midi-only";
    plan.endFrame = 48'000;
    plan.blockFrames = 64;
    plan.stereoMix = false;
    plan.midi = true;
    const auto exported = export_snapshot(project, directory.path(), plan);
    REQUIRE(exported);
    CHECK(exported->manifest.delayCompensationFrames == 0);
    CHECK_FALSE(exported->manifest.audioRenderedFromOriginalSources);
    CHECK(exported->manifest.artifacts.size() == 1);
    CHECK(exported->manifest.artifacts.front().kind == ExportArtifactKind::midi);
}

TEST_CASE("audio delivery manifest reports the compiled graph latency and aligned stem length") {
    TemporaryDirectory directory;
    AudioFixture fixture = audio_fixture(kFenceEnd + 1, kFenceEnd);
    fixture.project.assets.front().uri = "pdc-audio.wav";
    REQUIRE(write_wav(directory.path() / fixture.project.assets.front().uri,
                      fixture.samples, 48'000));

    ExportPlan plan;
    plan.destination = directory.path() / "pdc-audio-export";
    plan.startFrame = kFenceStart;
    plan.endFrame = kFenceEnd;
    plan.blockFrames = 6;
    plan.dryStems = true;
    const auto exported = export_snapshot(fixture.project, directory.path(), plan);
    REQUIRE(exported.has_value());
    CHECK(exported->manifest.delayCompensationFrames == kLookahead);
    CHECK_FALSE(exported->manifest.audioRenderedFromOriginalSources);
    REQUIRE(exported->manifest.artifacts.size() == 2);
    for (const ExportArtifact& artifact : exported->manifest.artifacts)
        CHECK(artifact.frames == kFenceEnd - kFenceStart);

    std::ifstream manifestFile(exported->directory / "manifest.json");
    REQUIRE(manifestFile.is_open());
    const nlohmann::json manifest = nlohmann::json::parse(manifestFile);
    CHECK(manifest.at("delay_compensation_frames") == kLookahead);
    CHECK(manifest.at("audio_rendered_from_original_sources") == false);

    const auto mix = decode_audio_file(exported->directory / "mix.wav");
    REQUIRE(mix);
    CHECK(mix->samples.size() == kFenceEnd - kFenceStart);
    const auto stem = std::find_if(
        exported->manifest.artifacts.begin(), exported->manifest.artifacts.end(),
        [](const ExportArtifact& artifact) { return artifact.kind == ExportArtifactKind::dryStem; });
    REQUIRE(stem != exported->manifest.artifacts.end());
    const auto dry = decode_audio_file(exported->directory / stem->fileName);
    REQUIRE(dry);
    CHECK(dry->samples.size() == mix->samples.size());
}
