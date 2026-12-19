#include <divisi/engine.hpp>
#include <divisi/freeze.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>

namespace {
using namespace divisi;

Track track(std::string id, TrackKind kind) {
    Track result;
    result.id = std::move(id);
    result.kind = kind;
    return result;
}
Device limiter(std::string id, double lookahead) {
    Device result;
    result.id = std::move(id);
    result.kind = "limiter";
    result.parameters = {{"lookahead_frames", lookahead}, {"ceiling_db", 0.0}};
    return result;
}
} // namespace

TEST_CASE("P3 frozen kernel: a moved musical mask preserves mixed-rate [2,5) loop phase and holes") {
    Project p;
    p.id = "kernel.mask";
    p.tracks = {track("audio", TrackKind::audio), track("out", TrackKind::master)};
    p.tracks.back().deviceIds = {"limit"};
    p.devices = {limiter("limit", 37)};
    constexpr std::array<Stereo, 6> pcm{{{}, {}, {0.2F, -0.2F}, {0.4F, -0.4F}, {0.6F, -0.6F}, {}}};
    p.assets.push_back({"pcm", "test", "audio/wav", "memory:test", 44100, 2, pcm.size(), {}});
    Clip clip;
    clip.id = "clip";
    clip.trackId = "audio";
    clip.assetId = "pcm";
    clip.start = {1, 40000}; // old anchor = 0.6 project frames; rounds to 1 at both rates
    clip.sourceStartFrame = 2;
    clip.sourceEndFrame = 5;
    clip.loop = true;
    clip.playbackMask.push_back(makeClipPlaybackMask(p, clip, "take1", {{1, 2}, {4, 5}}));
    clip.playbackMask.push_back(makeClipPlaybackMask(p, clip, "take2", {{4, 6}}));
    clip.start = {7, 48000}; // new anchor at render frame 7
    p.clips.push_back(clip);
    const AudioAssetView view{"pcm", pcm.data(), pcm.size(), 44100};
    EngineCompileOptions options;
    options.assets = {&view, 1};
    EngineConfig config;
    config.sampleRate = 96000;
    auto engine = Engine::compile(p, config, options);
    REQUIRE(engine);
    const auto audio = engine->find_track("audio");
    const auto initialReads = engine->track_execution_stats(audio).clipReads; // compile preroll
    REQUIRE(engine->prepare_playback(0, 32));
    std::array<float, 32> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 32));
    for (unsigned i = 0; i < 25; ++i) {
        const auto position = std::fmod(i * 44100.0 / 96000, 3.0);
        const auto index = static_cast<unsigned>(position);
        const auto a = pcm[2 + index].l, b = pcm[2 + (index + 1) % 3].l;
        const bool masked = (i >= 1 && i < 3) || (i >= 7 && i < 11);
        const float expected = masked ? 0 : a + (b - a) * static_cast<float>(position - index);
        CHECK(left[7 + i] == doctest::Approx(expected).epsilon(1e-7));
        CHECK(right[7 + i] == doctest::Approx(-expected).epsilon(1e-7));
    }
    CHECK(engine->track_execution_stats(audio).clipReads - initialReads == 19);
    p.devices[0].parameters["lookahead_frames"] = 0;
    auto zero = Engine::compile(p, config, options);
    REQUIRE(zero);
    REQUIRE(zero->seek(9));
    std::array<float, 21> suffix{}, spare{};
    REQUIRE(zero->render(suffix.data(), spare.data(), 21));
    for (unsigned i = 0; i < suffix.size(); ++i) CHECK(suffix[i] == left[i + 9]);
}

TEST_CASE("P3 frozen kernel: pre-fader stem absorbs incoming audio and retains only its verified tail") {
    Project p;
    p.id = "kernel.freeze";
    p.tracks = {track("input", TrackKind::audio), track("bound", TrackKind::audio), track("out", TrackKind::master)};
    p.tracks[0].muted = true; // main route silent, pre-fader send still feeds the bound track
    p.tracks[0].sends.push_back({"input.send", "bound", 1.0, true, {}, false});
    p.tracks[0].deviceIds = {"upstream"};
    p.tracks[1].deviceIds = {"source"};
    p.tracks[2].deviceIds = {"master.limit"};
    p.devices = {limiter("upstream", 5), limiter("source", 37), limiter("master.limit", 11)};
    std::array<Stereo, 32> raw{};
    raw[0] = {0.125F, -0.25F};
    raw[22] = {0.875F, -0.75F}; // must never appear after an early live stop
    raw[31] = {0.25F, -0.125F};
    p.assets.push_back({"pcm", std::string(64, 'a'), "audio/wav", "memory:pcm", 48000, 2, raw.size(), {}});
    Clip clip;
    clip.id = "clip";
    clip.trackId = "input";
    clip.assetId = "pcm";
    clip.sourceEndFrame = raw.size();
    clip.timebase = ClipTimebase::absolute;
    clip.absoluteDurationFrames = raw.size();
    p.clips.push_back(clip);
    std::array<Stereo, 36> stem{};
    std::copy(raw.begin(), raw.end(), stem.begin());
    stem[32] = {0.0625F, -0.125F};
    stem[35] = {0.03125F, -0.0625F};
    TrackFreeze binding;
    binding.schemaVersion = currentTrackFreezeSchemaVersion;
    binding.sourceRevision = "rev1";
    binding.assetId = "stem";
    binding.contentHash = std::string(64, 'b');
    binding.seed = EngineConfig{}.seed;
    binding.sampleRate = 48000;
    binding.programEndFrame = raw.size();
    binding.tailFrames = stem.size() - raw.size();
    const auto inputs = computeFreezeCandidateInputs(p, "bound", 1, binding.seed);
    REQUIRE_MESSAGE(inputs.closure.supported, inputs.closure.failureReason);
    binding.dependencyHash = inputs.dependencyHash;
    p.assets.push_back({"stem", binding.contentHash, "audio/wav", "memory:stem", 48000, 2, stem.size(), {}});
    p.tracks[1].preFaderFreeze = binding;
    std::array<AudioAssetView, 2> views{{{"pcm", raw.data(), raw.size(), 48000},
                                        {"stem", stem.data(), stem.size(), 48000}}};
    EngineCompileOptions options;
    options.assets = views;
    std::string error;
    auto engine = Engine::compile(p, {}, options, &error);
    REQUIRE_MESSAGE(engine, error);
    CHECK(engine->latency_frames() == 11); // muted post-fader input adds no latency
    const TapHandle masterTap = engine->find_tap("out");
    REQUIRE(masterTap);
    CHECK(engine->tap_latency(masterTap) == 11);
    CHECK(engine->tap_latency(engine->find_tap("bound/pre")) == 0);
    CHECK_FALSE(engine->find_tap("bound/dry"));
    CHECK_FALSE(engine->find_device("source"));
    CHECK_FALSE(engine->accepts_live_performance(engine->find_track("input")));
    CHECK_FALSE(engine->enqueue_parameter(engine->find_parameter("upstream", "ceiling_db"), 0, -5));
    CHECK_FALSE(engine->set_loop({0, 20}));
    CHECK_FALSE(engine->set_loop({0, 32, LoopMode::carryEffectTails}));
    CHECK_FALSE(engine->prepare_playback(0, 21));
    std::array<float, 64> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(left[0] == raw[0].l); // no duplicate input sum
    engine->stop(true);
    REQUIRE(engine->render_monitor(left.data(), right.data(), 48));
    for (unsigned i = 0; i < 48; ++i) CHECK(left[i] == 0.0F);
    REQUIRE(engine->seek(22)); // unbounded seek inside a freeze stays on PCM
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(left[0] == raw[22].l);
    REQUIRE(engine->prepare_playback(30, 32));
    REQUIRE(engine->render(left.data(), right.data(), 2));
    CHECK(left[1] == raw[31].l);
    engine->stop(true);
    REQUIRE(engine->render_monitor(left.data(), right.data(), 6));
    CHECK(left[0] == stem[32].l);
    CHECK(left[3] == stem[35].l);
    CHECK(left[4] == 0);
    CHECK(engine->frame_position() == 32);
    const auto stats = engine->track_execution_stats(engine->find_track("bound"));
    CHECK(stats.frozen);
    CHECK(stats.activeDevices == 0);
    CHECK(stats.deviceCalls == 0);
    CHECK(stats.frozenReads > 0);
    REQUIRE(engine->reset());
    REQUIRE(engine->set_loop({30, 32, LoopMode::restartFromPreRoll}));
    REQUIRE(engine->seek(30));
    REQUIRE(engine->render(left.data(), right.data(), 8));
    for (unsigned i = 0; i < 8; ++i) CHECK(left[i] == raw[30 + i % 2].l);
    REQUIRE(engine->clear_loop());
    constexpr std::array<std::string_view, 1> soloTarget{"bound"}, soloInput{"input"};
    options.soloTrackIds = soloTarget;
    REQUIRE(Engine::compile(p, {}, options));
    options.soloTrackIds = soloInput;
    CHECK_FALSE(Engine::compile(p, {}, options));
    options.soloTrackIds = {};

    auto alternate = EngineConfig{};
    ++alternate.seed;
    CHECK_FALSE(Engine::compile(p, alternate, options));
    alternate = EngineConfig{};
    alternate.sampleRate = 44100;
    CHECK_FALSE(Engine::compile(p, alternate, options));
    alternate.sampleRate = 48000;
    ++alternate.seed;
    options.renderOriginalSources = true;
    auto original = Engine::compile(p, alternate, options, &error);
    REQUIRE_MESSAGE(original, error);
    REQUIRE(original->prepare_playback(0, 21));
    CHECK(original->latency_frames() == 53);
    CHECK(original->find_device("source"));
    CHECK_FALSE(original->track_execution_stats(original->find_track("bound")).frozen);
    --views[1].frames;
    CHECK_FALSE(Engine::compile(p, alternate, options));
    ++views[1].frames;
    p.clips.front().gain = 0.25;
    CHECK_FALSE(Engine::compile(p, alternate, options)); // no bypass of dependency validation
}
