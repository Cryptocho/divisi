#include <divisi/engine.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace divisi;

constexpr std::uint32_t kRate = 48'000;
constexpr double kBpm = 120.0;

[[nodiscard]] Project emptyProject(std::string id) {
    Project project;
    project.id = std::move(id);
    project.name = "P3 PDC black-box fixture";
    project.sampleRate = kRate;
    project.tempoMap = {{MusicalTime{0, 1}, kBpm, {}}};
    return project;
}

[[nodiscard]] Track makeTrack(std::string id, TrackKind kind, std::int32_t order,
                              std::string output = {}, std::vector<std::string> devices = {}) {
    Track track;
    track.id = std::move(id);
    track.name = track.id;
    track.kind = kind;
    track.order = order;
    track.outputId = std::move(output);
    track.deviceIds = std::move(devices);
    return track;
}

[[nodiscard]] Device makeLimiter(std::string id, std::uint32_t lookahead,
                                 double ceilingDb = -1.0) {
    Device device;
    device.id = std::move(id);
    device.kind = "limiter";
    device.parameters = {{"lookahead_frames", static_cast<double>(lookahead)},
                         {"ceiling_db", ceilingDb}};
    return device;
}

[[nodiscard]] Device makeSynth(std::string id) {
    Device device;
    device.id = std::move(id);
    device.kind = "synth";
    device.seed = 0x51A7E123ULL;
    device.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                         {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                         {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                         {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    return device;
}

[[nodiscard]] Note makeNote(std::string id, MusicalTime start, MusicalTime length,
                            std::uint8_t pitch = 60, double velocity = 1.0) {
    Note note;
    note.id = std::move(id);
    note.start = start;
    note.length = length;
    note.pitch = pitch;
    note.velocity = velocity;
    return note;
}

struct Fixture {
    Project project;
    std::vector<std::vector<Stereo>> pcm;
};

void addAudioAsset(Fixture& fixture, std::string assetId, std::vector<Stereo> samples) {
    Asset asset;
    asset.id = assetId;
    asset.contentHash = "p3-pdc-fixture";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:" + assetId;
    asset.sampleRate = kRate;
    asset.channels = 2;
    asset.frames = samples.size();
    fixture.project.assets.push_back(std::move(asset));
    fixture.pcm.push_back(std::move(samples));
}

void addAudioClip(Fixture& fixture, std::string assetId, std::string trackId,
                  std::vector<Stereo> samples, std::uint64_t timelineFrames) {
    addAudioAsset(fixture, assetId, std::move(samples));
    Clip clip;
    clip.id = assetId + ".clip";
    clip.trackId = std::move(trackId);
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = std::move(assetId);
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = fixture.pcm.back().size();
    clip.absoluteFrameAnchor = 0;
    clip.absoluteDurationFrames = timelineFrames;
    fixture.project.clips.push_back(std::move(clip));
}

[[nodiscard]] Fixture makeMuteRoutingFixture(bool childMuted, bool preSend) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.mute-routing");
    Track master = makeTrack("mute.master", TrackKind::master, 100);
    Track parent = makeTrack("mute.parent", TrackKind::bus, 20, master.id,
                             {"mute.parent.limiter"});
    Track active = makeTrack("mute.active", TrackKind::audio, 0, parent.id);
    Track child = makeTrack("mute.child", TrackKind::audio, 1, parent.id,
                            {"mute.child.limiter"});
    child.muted = childMuted;
    if (preSend) {
        Send send;
        send.id = "mute.child.pre-send";
        send.targetTrackId = parent.id;
        send.gain = 1.0;
        send.preFader = true;
        child.sends.push_back(send);
    }
    fixture.project.tracks = {master, parent, active, child};
    fixture.project.devices = {makeLimiter("mute.parent.limiter", 37),
                               makeLimiter("mute.child.limiter", 2'048)};
    constexpr std::uint64_t sourceFrames = 4'096;
    addAudioClip(fixture, "mute.active.asset", active.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.1F, -0.1F}), sourceFrames);
    addAudioClip(fixture, "mute.child.asset", child.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.4F, 0.4F}), sourceFrames);
    return fixture;
}

[[nodiscard]] std::vector<AudioAssetView> makeAssetViews(const Project& project,
                                                          const Fixture& fixture) {
    std::vector<AudioAssetView> views;
    views.reserve(fixture.pcm.size());
    for (std::size_t index = 0; index < fixture.pcm.size(); ++index) {
        const Asset& asset = project.assets[index];
        views.push_back({asset.id, fixture.pcm[index].data(), fixture.pcm[index].size(), kRate});
    }
    return views;
}

[[nodiscard]] std::unique_ptr<Engine> compileFixture(
    const Fixture& fixture, std::uint32_t maxFrames = 256,
    std::span<const std::string_view> probeIds = {}, bool monitorOnly = false,
    std::string* error = nullptr,
    std::span<const std::string_view> requestedTapIds = {}) {
    EngineConfig config;
    config.sampleRate = kRate;
    config.maxFrames = maxFrames;
    EngineCompileOptions options;
    const auto views = makeAssetViews(fixture.project, fixture);
    options.assets = views;
    options.probeSources = probeIds;
    options.requestedTapIds = requestedTapIds;
    options.monitorOnly = monitorOnly;
    return Engine::compile(fixture.project, config, options, error);
}

[[nodiscard]] std::unique_ptr<Engine> compileProject(
    const Project& project, const Fixture& fixture, std::uint32_t maxFrames = 256,
    std::span<const std::string_view> probeIds = {}, bool monitorOnly = false,
    std::string* error = nullptr,
    std::span<const std::string_view> requestedTapIds = {}) {
    EngineConfig config;
    config.sampleRate = kRate;
    config.maxFrames = maxFrames;
    EngineCompileOptions options;
    const auto views = makeAssetViews(project, fixture);
    options.assets = views;
    options.probeSources = probeIds;
    options.requestedTapIds = requestedTapIds;
    options.monitorOnly = monitorOnly;
    return Engine::compile(project, config, options, error);
}

[[nodiscard]] std::unique_ptr<Engine> compileMuteRoutingFixture(
    const Fixture& fixture, bool muteByOption, std::string* error = nullptr) {
    EngineConfig config;
    config.sampleRate = kRate;
    config.maxFrames = 128;
    EngineCompileOptions options;
    const auto views = makeAssetViews(fixture.project, fixture);
    options.assets = views;
    const std::array<std::string_view, 1> mutedTrackIds{"mute.child"};
    if (muteByOption) options.mutedTrackIds = mutedTrackIds;
    return Engine::compile(fixture.project, config, options, error);
}

[[nodiscard]] std::vector<Stereo> renderFrames(Engine& engine, std::uint64_t frames,
                                                std::uint32_t blockFrames) {
    std::vector<Stereo> result(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), count));
        for (std::uint32_t index = 0; index < count; ++index)
            result[static_cast<std::size_t>(written + index)] = {left[index], right[index]};
        written += count;
    }
    return result;
}
[[nodiscard]] std::vector<Stereo> renderMonitorFrames(Engine& engine,
                                                       std::uint64_t frames,
                                                       std::uint32_t blockFrames) {
    std::vector<Stereo> result(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render_monitor(left.data(), right.data(), count));
        for (std::uint32_t index = 0; index < count; ++index)
            result[static_cast<std::size_t>(written + index)] = {left[index], right[index]};
        written += count;
    }
    return result;
}

[[nodiscard]] std::vector<Stereo> renderPrepared(Engine& engine, std::uint64_t start,
                                                 std::uint64_t exclusiveEnd,
                                                 std::uint32_t blockFrames) {
    REQUIRE(engine.prepare_playback(start, exclusiveEnd));
    return renderFrames(engine, exclusiveEnd - start, blockFrames);
}

struct Capture {
    std::vector<Stereo> master;
    std::vector<std::vector<Stereo>> taps;
};

[[nodiscard]] Capture renderWithTaps(Engine& engine, std::uint64_t frames,
                                     std::uint32_t blockFrames,
                                     std::span<const TapHandle> tapHandles) {
    Capture capture;
    capture.master.resize(static_cast<std::size_t>(frames));
    capture.taps.resize(tapHandles.size());
    for (auto& tap : capture.taps) tap.resize(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), count));
        for (std::uint32_t index = 0; index < count; ++index)
            capture.master[static_cast<std::size_t>(written + index)] = {left[index], right[index]};
        for (std::size_t tapIndex = 0; tapIndex < tapHandles.size(); ++tapIndex) {
            const auto values = engine.tap_buffer(tapHandles[tapIndex]);
            REQUIRE(values.size() == count);
            std::copy(values.begin(), values.end(),
                      capture.taps[tapIndex].begin() + static_cast<std::ptrdiff_t>(written));
        }
        written += count;
    }
    return capture;
}

[[nodiscard]] double residualRms(std::span<const Stereo> lhs, std::span<const Stereo> rhs) {
    if (lhs.size() != rhs.size() || lhs.empty()) return std::numeric_limits<double>::infinity();
    long double sum = 0.0L;
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        const long double dl = static_cast<long double>(lhs[index].l) - rhs[index].l;
        const long double dr = static_cast<long double>(lhs[index].r) - rhs[index].r;
        sum += dl * dl + dr * dr;
    }
    return std::sqrt(static_cast<double>(sum / (2.0L * lhs.size())));
}

[[nodiscard]] float maxAbs(std::span<const Stereo> samples) {
    float result = 0.0F;
    for (const Stereo sample : samples)
        result = std::max(result, std::max(std::abs(sample.l), std::abs(sample.r)));
    return result;
}

[[nodiscard]] Fixture makeUnequalPathFixture(std::uint32_t aLatency, std::uint32_t busLatency) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.paths");
    Track master = makeTrack("pdc.master", TrackKind::master, 100);
    Track sumBus = makeTrack("pdc.sum", TrackKind::bus, 20, master.id, {"pdc.sum.limiter"});
    Track returnBus = makeTrack("pdc.return", TrackKind::bus, 21, master.id,
                                {"pdc.return.limiter"});
    Track sourceA = makeTrack("pdc.a", TrackKind::audio, 0, sumBus.id, {"pdc.a.limiter"});
    Track sourceB = makeTrack("pdc.b", TrackKind::audio, 1, sumBus.id);
    Send direct;
    direct.id = "pdc.a.direct";
    direct.targetTrackId = master.id;
    direct.gain = 0.25;
    direct.preFader = true;
    sourceA.sends.push_back(direct);
    Send returnSend;
    returnSend.id = "pdc.a.to-return";
    returnSend.targetTrackId = returnBus.id;
    returnSend.gain = 0.5;
    returnSend.preFader = true;
    sourceA.sends.push_back(returnSend);
    fixture.project.tracks = {master, sumBus, returnBus, sourceA, sourceB};
    fixture.project.devices = {makeLimiter("pdc.a.limiter", aLatency),
                               makeLimiter("pdc.sum.limiter", busLatency),
                               makeLimiter("pdc.return.limiter", 0)};

    std::vector<Stereo> a(512), b(512);
    a[63] = {0.05F, -0.05F};
    a[64] = {0.10F, -0.10F};
    a[65] = {0.15F, -0.15F};
    b[63] = {0.20F, 0.08F};
    b[64] = {0.10F, 0.04F};
    b[65] = {0.05F, 0.02F};
    addAudioClip(fixture, "pdc.a.asset", sourceA.id, std::move(a), 512);
    addAudioClip(fixture, "pdc.b.asset", sourceB.id, std::move(b), 512);
    return fixture;
}

[[nodiscard]] Fixture makeAutomationFixture(std::uint32_t latency) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.automation");
    Track master = makeTrack("auto.master", TrackKind::master, 100);
    Track audio = makeTrack("auto.track", TrackKind::audio, 0, master.id,
                            {"auto.gain", "auto.limiter"});
    fixture.project.tracks = {master, audio};
    Device gain;
    gain.id = "auto.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    fixture.project.devices = {gain, makeLimiter("auto.limiter", latency)};
    Automation automation;
    automation.id = "auto.gain.step";
    automation.target = {gain.id, "gain_db"};
    automation.interpolation = "step";
    automation.points = {{MusicalTime{0, 1}, 0.0, {}},
                         {MusicalTime{64, 24'000}, -6.0, {}},
                         {MusicalTime{512, 24'000}, -6.0, {}}};
    fixture.project.automation.push_back(std::move(automation));
    std::vector<Stereo> input(256, Stereo{0.1F, -0.05F});
    addAudioClip(fixture, "auto.asset", audio.id, std::move(input), 256);
    return fixture;
}

[[nodiscard]] Fixture makeModulationFixture(std::uint32_t latency, bool detectorSend,
                                            bool modulationEnabled = true) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.modulation");
    Track master = makeTrack("mod.master", TrackKind::master, 100);
    Track kick = makeTrack("mod.kick", TrackKind::audio, 0, master.id,
                           {"mod.kick.limiter"});
    Track target = makeTrack("mod.target", TrackKind::audio, 1, master.id,
                             {"mod.envelope", "mod.gain"});
    fixture.project.tracks = {master, kick, target};
    Device envelope;
    envelope.id = "mod.envelope";
    envelope.kind = "envelope";
    envelope.parameters = {{"attack_ms", 1.0}, {"release_ms", 8.0}};
    if (!detectorSend) envelope.sidechainTrackId = kick.id;
    Device gain;
    gain.id = "mod.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    fixture.project.devices = {makeLimiter("mod.kick.limiter", latency), envelope, gain};
    if (detectorSend) {
        Send detector;
        detector.id = "mod.kick.detector";
        detector.targetTrackId = target.id;
        detector.preFader = true;
        detector.sidechain = true;
        kick.sends.push_back(detector);
        fixture.project.tracks[1] = kick;
    }
    if (modulationEnabled) {
        fixture.project.modulations.push_back({"mod.env-to-gain", envelope.id,
                                               {gain.id, "gain_db"}, -12.0, false,
                                               "linear", {}, "out"});
    }
    std::vector<Stereo> kickInput(512);
    for (std::size_t frame = 128; frame < 192; ++frame)
        kickInput[frame] = {0.25F, 0.25F};
    std::vector<Stereo> targetInput(512, Stereo{0.08F, -0.04F});
    addAudioClip(fixture, "mod.kick.asset", kick.id, std::move(kickInput), 512);
    addAudioClip(fixture, "mod.target.asset", target.id, std::move(targetInput), 512);
    return fixture;
}

[[nodiscard]] Fixture makeDrumLaneFixture(std::uint32_t kickBusLatency) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.drum-lanes");
    Track master = makeTrack("drum.master", TrackKind::master, 100);
    Track drums = makeTrack("drum.rack", TrackKind::instrument, 0, master.id, {"drum.rack.dev"});
    Track kickBus = makeTrack("drum.kick.bus", TrackKind::bus, 10, master.id,
                              {"drum.kick.limiter"});
    Track snareBus = makeTrack("drum.snare.bus", TrackKind::bus, 11, master.id);
    fixture.project.tracks = {master, drums, kickBus, snareBus};
    Device rack;
    rack.id = "drum.rack.dev";
    rack.kind = "drums";
    SamplePad kick;
    kick.id = "drum.kick.pad";
    kick.key = 36;
    kick.assetId = "drum.kick.asset";
    kick.endFrame = 128;
    kick.rootKey = 36;
    kick.outputTrackId = kickBus.id;
    SamplePad snare;
    snare.id = "drum.snare.pad";
    snare.key = 38;
    snare.assetId = "drum.snare.asset";
    snare.endFrame = 128;
    snare.rootKey = 38;
    snare.outputTrackId = snareBus.id;
    rack.pads = {kick, snare};
    rack.assetIds = {kick.assetId, snare.assetId};
    fixture.project.devices = {rack, makeLimiter("drum.kick.limiter", kickBusLatency)};

    Pattern pattern;
    pattern.id = "drum.pattern";
    pattern.loopDuration = MusicalTime{8, 1};
    pattern.notes = {makeNote("drum.kick.note", MusicalTime{128, 24'000}, MusicalTime{1, 2}, 36),
                     makeNote("drum.snare.note", MusicalTime{128, 24'000}, MusicalTime{1, 2}, 38)};
    fixture.project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "drum.pattern.clip";
    clip.trackId = drums.id;
    clip.length = MusicalTime{8, 1};
    clip.patternId = pattern.id;
    fixture.project.clips.push_back(clip);

    addAudioAsset(fixture, "drum.kick.asset", std::vector<Stereo>(128, Stereo{0.1F, 0.1F}));
    addAudioAsset(fixture, "drum.snare.asset", std::vector<Stereo>(128, Stereo{0.2F, -0.1F}));
    return fixture;
}

[[nodiscard]] Fixture makeLoopFixture(std::uint64_t loopEnd, std::uint32_t latency) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.loop");
    Track master = makeTrack("loop.master", TrackKind::master, 100);
    Track audio = makeTrack("loop.audio", TrackKind::audio, 0, master.id,
                            {"loop.limiter"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("loop.limiter", latency, -6.0)};
    std::vector<Stereo> input(static_cast<std::size_t>(loopEnd + 1));
    for (std::uint64_t frame = 0; frame < loopEnd; ++frame) {
        const float value = static_cast<float>((frame * 17U) % 31U + 1U) * 0.01F;
        input[static_cast<std::size_t>(frame)] = {value, -0.5F * value};
    }
    input[static_cast<std::size_t>(loopEnd)] = {2.0F, -2.0F};
    addAudioClip(fixture, "loop.asset", audio.id, std::move(input), loopEnd + 1);
    return fixture;
}
[[nodiscard]] Fixture makeCarryTailFixture(std::uint64_t loopEnd, std::uint32_t latency) {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.carry-tail");
    Track master = makeTrack("carry.master", TrackKind::master, 100);
    Track audio = makeTrack("carry.audio", TrackKind::audio, 0, master.id,
                            {"carry.limiter", "carry.reverb"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("carry.limiter", latency)};
    Device reverb;
    reverb.id = "carry.reverb";
    reverb.kind = "reverb";
    reverb.parameters = {{"room_size", 0.65}, {"damping", 0.25}, {"wet", 0.4}};
    fixture.project.devices.push_back(reverb);
    std::vector<Stereo> input(static_cast<std::size_t>(loopEnd));
    input[0] = {0.25F, 0.125F};
    addAudioClip(fixture, "carry.asset", audio.id, std::move(input), loopEnd);
    return fixture;
}

[[nodiscard]] Fixture makeStopFixture() {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.stop");
    Track master = makeTrack("stop.master", TrackKind::master, 100);
    Track audio = makeTrack("stop.audio", TrackKind::audio, 0, master.id,
                            {"stop.limiter", "stop.reverb"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("stop.limiter", 37)};
    Device reverb;
    reverb.id = "stop.reverb";
    reverb.kind = "reverb";
    reverb.parameters = {{"room_size", 0.65}, {"damping", 0.25}, {"wet", 0.4}};
    fixture.project.devices.push_back(reverb);
    std::vector<Stereo> input(256);
    input[16] = {0.25F, 0.25F};
    addAudioClip(fixture, "stop.asset", audio.id, std::move(input), 256);
    return fixture;
}

} // namespace

TEST_CASE("P3 PDC compensates 37-frame source and 11-frame bus before direct, return and bus sums") {
    constexpr std::uint64_t frames = 256;
    const Fixture zeroFixture = makeUnequalPathFixture(0, 0);
    const Fixture pdcFixture = makeUnequalPathFixture(37, 11);

    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        std::string error;
        auto reference = compileFixture(zeroFixture, blockFrames, {}, false, &error);
        REQUIRE_MESSAGE(reference != nullptr, error);
        auto pdc = compileFixture(pdcFixture, blockFrames, {}, false, &error);
        REQUIRE_MESSAGE(pdc != nullptr, error);
        CHECK(reference->latency_frames() == 0);
        CHECK(pdc->latency_frames() == 48);

        const TapHandle sourceDry = pdc->find_tap("pdc.a/dry");
        const TapHandle sourcePost = pdc->find_tap("pdc.a");
        const TapHandle sourceDeviceInput = pdc->find_tap("pdc.a.limiter/dry");
        const TapHandle sourceDeviceOutput = pdc->find_tap("pdc.a.limiter");
        const TapHandle sumTap = pdc->find_tap("pdc.sum");
        const TapHandle masterTap = pdc->find_tap("pdc.master");
        REQUIRE(sourceDry);
        REQUIRE(sourcePost);
        REQUIRE(sourceDeviceInput);
        REQUIRE(sourceDeviceOutput);
        REQUIRE(sumTap);
        REQUIRE(masterTap);
        CHECK(pdc->tap_latency(sourceDry) == 0);
        CHECK(pdc->tap_latency(sourceDeviceInput) == 0);
        CHECK(pdc->tap_latency(sourcePost) == 37);
        CHECK(pdc->tap_latency(sourceDeviceOutput) == 37);
        CHECK(pdc->tap_latency(sumTap) == 48);
        CHECK(pdc->tap_latency(masterTap) == 48);

        REQUIRE(reference->prepare_playback(0, frames));
        REQUIRE(pdc->prepare_playback(0, frames));
        const std::array<TapHandle, 6> tapHandles{
            sourceDry, sourcePost, sourceDeviceInput, sourceDeviceOutput, sumTap, masterTap};
        const Capture captured = renderWithTaps(*pdc, frames, blockFrames, tapHandles);
        const auto expectedReference = renderFrames(*reference, frames, blockFrames);

        CHECK(maxAbs(captured.master) > 0.01F);
        CHECK(residualRms(captured.master, expectedReference) < 1.0e-7);
        const std::array<float, 3> expectedMaster{0.2875F, 0.275F, 0.3125F};
        const std::array<float, 3> expectedMasterRight{-0.0075F, -0.135F, -0.2425F};
        const std::array<float, 3> expectedSource{0.05F, 0.10F, 0.15F};
        const std::array<float, 3> expectedSourceRight{-0.05F, -0.10F, -0.15F};
        const std::array<float, 3> expectedBus{0.25F, 0.20F, 0.20F};
        const std::array<float, 3> expectedBusRight{0.03F, -0.06F, -0.13F};
        for (std::size_t offset = 0; offset < 3; ++offset) {
            const std::size_t frame = 63 + offset;
            CHECK(captured.master[frame].l == doctest::Approx(expectedMaster[offset]).epsilon(1.0e-6));
            CHECK(captured.master[frame].r == doctest::Approx(expectedMasterRight[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[0][frame].l == doctest::Approx(expectedSource[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[0][frame].r == doctest::Approx(expectedSourceRight[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[1][frame].l == doctest::Approx(expectedSource[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[2][frame].l == doctest::Approx(expectedSource[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[3][frame].l == doctest::Approx(expectedSource[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[4][frame].l == doctest::Approx(expectedBus[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[4][frame].r == doctest::Approx(expectedBusRight[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[5][frame].l == doctest::Approx(expectedMaster[offset]).epsilon(1.0e-6));
            CHECK(captured.taps[5][frame].r == doctest::Approx(expectedMasterRight[offset]).epsilon(1.0e-6));
        }
        CHECK(pdc->frame_position() == frames);
    }
}

TEST_CASE("P3 PDC keeps scheduled step automation sample-exact at f-1, f and f+1") {
    constexpr std::uint64_t end = 256;
    const Fixture zeroFixture = makeAutomationFixture(0);
    const Fixture pdcFixture = makeAutomationFixture(37);
    constexpr float attenuated = 0.1F * 0.5011872336F;
    const std::array<std::string_view, 2> probes{"auto.track", "auto.master"};

    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        std::string error;
        auto reference = compileFixture(zeroFixture, blockFrames, probes, false, &error);
        REQUIRE_MESSAGE(reference != nullptr, error);
        auto pdc = compileFixture(pdcFixture, blockFrames, probes, false, &error);
        REQUIRE_MESSAGE(pdc != nullptr, error);
        CHECK(pdc->latency_frames() == 37);
        const ProbeHandle masterProbe = pdc->find_probe("auto.master");
        REQUIRE(masterProbe);
        REQUIRE(pdc->subscribe_probe(masterProbe));

        const auto expected = renderPrepared(*reference, 0, end, blockFrames);
        const auto actual = renderPrepared(*pdc, 0, end, blockFrames);
        CHECK(maxAbs(actual) > 0.02F);
        CHECK(residualRms(actual, expected) < 1.0e-7);
        CHECK(actual[63].l == doctest::Approx(0.1F).epsilon(1.0e-6));
        CHECK(actual[64].l == doctest::Approx(attenuated).epsilon(1.0e-5));
        CHECK(actual[65].l == doctest::Approx(attenuated).epsilon(1.0e-5));
        CHECK(actual[63].r == doctest::Approx(-0.05F).epsilon(1.0e-6));
        CHECK(actual[64].r == doctest::Approx(-0.05F * 0.5011872336F).epsilon(1.0e-5));

        const ProbeBlockView view = pdc->probe_buffer(masterProbe);
        REQUIRE(view.subscribed);
        REQUIRE(view.samples.size() == blockFrames);
        const std::uint64_t firstFrame = end - blockFrames;
        CHECK(view.firstTimelineFrame == firstFrame);
        CHECK(view.firstMonotonicFrame == firstFrame);
        for (std::size_t offset = 0; offset < view.samples.size(); ++offset) {
            const std::uint64_t frame = firstFrame + offset;
            CHECK(view.samples[offset].timelineFrame == frame);
            CHECK(view.samples[offset].monotonicFrame == frame);
        }
    }
}
TEST_CASE("P3 PDC late probe reads report unsubscribe instead of stale aligned samples") {
    const Fixture fixture = makeAutomationFixture(37);
    const std::array<std::string_view, 1> probeIds{"auto.master"};
    auto engine = compileFixture(fixture, 64, probeIds);
    REQUIRE(engine);
    const ProbeHandle handle = engine->find_probe("auto.master");
    REQUIRE(handle);
    REQUIRE(engine->subscribe_probe(handle));
    REQUIRE(engine->prepare_playback(0));
    const auto first = renderFrames(*engine, 64, 64);
    CHECK(maxAbs(first) > 0.04F);
    const ProbeBlockView before = engine->probe_buffer(handle);
    REQUIRE(before.subscribed);
    REQUIRE(before.samples.size() == 64);
    CHECK(before.samples.back().timelineFrame == 63);

    REQUIRE(engine->unsubscribe_probe(handle));
    std::array<float, 1> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 1));
    const ProbeBlockView after = engine->probe_buffer(handle);
    CHECK_FALSE(after.subscribed);
    CHECK(after.samples.empty());
    ProbeSample late{};
    CHECK(engine->probe_sample(handle, 64, late) == ProbeSampleStatus::unsubscribed);
}


TEST_CASE("P3 PDC aligns cross-track modulation and detector sends without adding detector audio") {
    const Fixture directZero = makeModulationFixture(0, false);
    const Fixture directPdc = makeModulationFixture(37, false);
    const Fixture sendPdc = makeModulationFixture(37, true);
    const Fixture noModulation = makeModulationFixture(0, false, false);
    constexpr std::uint64_t frames = 512;
    const std::array<std::string_view, 2> probes{"mod.envelope/out", "mod.target"};

    std::string error;
    auto reference = compileFixture(directZero, 256, probes, false, &error);
    REQUIRE_MESSAGE(reference != nullptr, error);
    auto pdc = compileFixture(directPdc, 256, probes, false, &error);
    REQUIRE_MESSAGE(pdc != nullptr, error);
    auto send = compileFixture(sendPdc, 256, probes, false, &error);
    REQUIRE_MESSAGE(send != nullptr, error);
    auto unmodulated = compileFixture(noModulation, 256, {}, false, &error);
    REQUIRE_MESSAGE(unmodulated != nullptr, error);
    CHECK(pdc->latency_frames() == 37);

    const ProbeHandle envelopeProbe = pdc->find_probe("mod.envelope/out");
    REQUIRE(envelopeProbe);
    REQUIRE(pdc->subscribe_probe(envelopeProbe));
    REQUIRE(reference->prepare_playback(0, frames));
    REQUIRE(pdc->prepare_playback(0, frames));
    REQUIRE(send->prepare_playback(0, frames));
    REQUIRE(unmodulated->prepare_playback(0, frames));
    const auto referenceMaster = renderFrames(*reference, frames, 256);
    const auto pdcMaster = renderFrames(*pdc, frames, 256);
    const auto sendMaster = renderFrames(*send, frames, 256);
    const auto noModMaster = renderFrames(*unmodulated, frames, 256);
    CHECK(maxAbs(pdcMaster) > 0.1F);
    CHECK(residualRms(pdcMaster, referenceMaster) < 1.0e-6);
    CHECK(residualRms(sendMaster, pdcMaster) < 1.0e-6);
    CHECK(residualRms(noModMaster, pdcMaster) > 1.0e-3);


    auto pdcTargetEngine = compileFixture(directPdc, 256, {}, false, &error);
    REQUIRE_MESSAGE(pdcTargetEngine != nullptr, error);
    REQUIRE(pdcTargetEngine->prepare_playback(0, frames));
    const TapHandle pdcTargetTap = pdcTargetEngine->find_tap("mod.target");
    REQUIRE(pdcTargetTap);
    std::vector<Stereo> targetAudio(static_cast<std::size_t>(frames));
    std::vector<float> left(256), right(256);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(256, frames - written));
        REQUIRE(pdcTargetEngine->render(left.data(), right.data(), count));
        const auto tap = pdcTargetEngine->tap_buffer(pdcTargetTap);
        REQUIRE(tap.size() == count);
        std::copy(tap.begin(), tap.end(), targetAudio.begin() + static_cast<std::ptrdiff_t>(written));
        written += count;
    }
    CHECK(std::abs(targetAudio[256].l) < 0.079F);

    const ProbeBlockView envelope = pdc->probe_buffer(envelopeProbe);
    REQUIRE(envelope.subscribed);
    REQUIRE(envelope.samples.size() == 256);
    CHECK(envelope.samples.front().timelineFrame == 256);
    CHECK(envelope.samples.front().monotonicFrame == 256);
    CHECK(envelope.samples.back().timelineFrame == 511);
    CHECK(envelope.samples.back().value > 0.0F);
}

TEST_CASE("P3 PDC excludes disabled clips, devices, routes, detectors and modulators") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.disabled");
    Track master = makeTrack("disabled.master", TrackKind::master, 100);
    Track source = makeTrack("disabled.source", TrackKind::audio, 0, master.id,
                             {"disabled.envelope", "disabled.limiter"});
    source.enabled = false;
    source.solo = true;
    Track target = makeTrack("disabled.target", TrackKind::audio, 1, master.id,
                             {"disabled.target.envelope", "disabled.target.gain",
                              "disabled.target.gain2", "disabled.target.gain3",
                              "disabled.target.limiter"});
    Send audioSend;
    audioSend.id = "disabled.source.audio";
    audioSend.targetTrackId = master.id;
    audioSend.preFader = true;
    source.sends.push_back(audioSend);
    Send detectorSend;
    detectorSend.id = "disabled.source.detector";
    detectorSend.targetTrackId = target.id;
    detectorSend.preFader = true;
    detectorSend.sidechain = true;
    source.sends.push_back(detectorSend);
    // Keep the disabled device after more devices than there are tracks. PDC
    // probe alignment indexes devices, not tracks.
    fixture.project.tracks = {master, target, source};

    Device sourceEnvelope;
    sourceEnvelope.id = "disabled.envelope";
    sourceEnvelope.kind = "envelope";
    sourceEnvelope.parameters = {{"attack_ms", 0.1}, {"release_ms", 1.0}};
    Device targetEnvelope;
    targetEnvelope.id = "disabled.target.envelope";
    targetEnvelope.kind = "envelope";
    targetEnvelope.sidechainTrackId = source.id;
    targetEnvelope.sidechainPreFader = true;
    targetEnvelope.parameters = {{"attack_ms", 0.1}, {"release_ms", 1.0}};
    Device targetGain;
    targetGain.id = "disabled.target.gain";
    targetGain.kind = "gain";
    targetGain.parameters = {{"gain_db", 0.0}};
    Device targetGain2 = targetGain;
    targetGain2.id = "disabled.target.gain2";
    Device targetGain3 = targetGain;
    targetGain3.id = "disabled.target.gain3";
    Device targetLimiter = makeLimiter("disabled.target.limiter", 17);
    fixture.project.devices = {sourceEnvelope, makeLimiter("disabled.limiter", 37),
                               targetEnvelope, targetGain, targetGain2, targetGain3,
                               targetLimiter};
    fixture.project.modulations.push_back(
        {"disabled.source.modulation", sourceEnvelope.id,
         {targetGain.id, "gain_db"}, -12.0, false, "linear", {}, "out"});
    fixture.project.modulations.push_back(
        {"disabled.target.modulation", targetEnvelope.id,
         {targetGain.id, "gain_db"}, -6.0, false, "linear", {}, "out"});

    addAudioClip(fixture, "disabled.source.asset", source.id,
                 std::vector<Stereo>(512, Stereo{0.8F, 0.8F}), 512);
    addAudioClip(fixture, "disabled.target.asset", target.id,
                 std::vector<Stereo>(512, Stereo{0.1F, 0.1F}), 512);
    Fixture silentSource = fixture;
    std::fill(silentSource.pcm.front().begin(), silentSource.pcm.front().end(), Stereo{});
    const std::array<std::string_view, 1> probeIds{"disabled.envelope/out"};

    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        std::string error;
        auto expected = compileFixture(silentSource, blockFrames, probeIds, false, &error);
        REQUIRE_MESSAGE(expected != nullptr, error);
        auto actual = compileFixture(fixture, blockFrames, probeIds, false, &error);
        REQUIRE_MESSAGE(actual != nullptr, error);
        CHECK(expected->latency_frames() == 17);
        CHECK(actual->latency_frames() == 17);
        const ProbeHandle disabledProbe = actual->find_probe("disabled.envelope/out");
        REQUIRE(disabledProbe);
        REQUIRE(actual->subscribe_probe(disabledProbe));
        const ParameterHandle disabledAttack =
            actual->find_parameter("disabled.envelope", "attack_ms");
        REQUIRE(disabledAttack);

        const TapHandle sourceDry = actual->find_tap("disabled.source/dry");
        const TapHandle sourcePost = actual->find_tap("disabled.source");
        const TapHandle deviceDry = actual->find_tap("disabled.envelope/dry");
        const TapHandle deviceOut = actual->find_tap("disabled.envelope");
        const TrackHandle sourceHandle = actual->find_track(source.id);
        REQUIRE(sourceDry);
        REQUIRE(sourcePost);
        REQUIRE(deviceDry);
        REQUIRE(deviceOut);
        REQUIRE(sourceHandle);
        CHECK(actual->tap_latency(sourceDry) == 0);
        CHECK(actual->tap_latency(deviceOut) == 0);
        REQUIRE(actual->prepare_playback(0, 256));
        REQUIRE(expected->prepare_playback(0, 256));
        REQUIRE(actual->enqueue_parameter(disabledAttack, 0, 1.0));
        const std::array<TapHandle, 4> tapHandles{sourceDry, sourcePost, deviceDry, deviceOut};
        const Capture captured = renderWithTaps(*actual, 256, blockFrames, tapHandles);
        const auto expectedMaster = renderFrames(*expected, 256, blockFrames);
        CHECK(maxAbs(captured.master) > 0.05F);
        CHECK(residualRms(captured.master, expectedMaster) == 0.0);
        CHECK(maxAbs(captured.taps[0]) == 0.0F);
        CHECK(maxAbs(captured.taps[1]) == 0.0F);
        CHECK(maxAbs(captured.taps[2]) == 0.0F);
        CHECK(maxAbs(captured.taps[3]) == 0.0F);
        CHECK(actual->track_execution_stats(sourceHandle).deviceCalls == 0);
        CHECK(actual->track_execution_stats(sourceHandle).clipReads == 0);
        const ProbeBlockView probe = actual->probe_buffer(disabledProbe);
        REQUIRE(probe.subscribed);
        REQUIRE(probe.samples.size() == blockFrames);
        CHECK(std::all_of(probe.samples.begin(), probe.samples.end(),
                          [](const ProbeSample& sample) { return sample.value == 0.0F; }));
        CHECK(actual->parameter_target(disabledAttack) == doctest::Approx(1.0));
    }

    Fixture inactiveLimiter;
    inactiveLimiter.project = emptyProject("p3.pdc.disabled-only-limiter");
    Track inactiveMaster = makeTrack("disabled.only.master", TrackKind::master, 100);
    Track disabled = makeTrack("disabled.only.track", TrackKind::audio, 0, inactiveMaster.id,
                               {"disabled.only.limiter"});
    disabled.enabled = false;
    inactiveLimiter.project.tracks = {inactiveMaster, disabled};
    inactiveLimiter.project.devices = {makeLimiter("disabled.only.limiter", 37)};
    auto first = compileFixture(inactiveLimiter);
    auto second = compileFixture(inactiveLimiter);
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first->latency_frames() == 0);
    CHECK(first->prepare_live_performance_state_transfer_from(
        second->performance_state_metadata()));
}

TEST_CASE("P3 PDC skips excluded reference DSP and solo but keeps explicitly included taps aligned") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.reference");
    Track master = makeTrack("reference.master", TrackKind::master, 100);
    Track reference = makeTrack("reference.track", TrackKind::reference, 0, {},
                                {"reference.limiter"});
    reference.solo = true;
    Track audio = makeTrack("reference.audio", TrackKind::audio, 1, master.id);
    fixture.project.tracks = {master, reference, audio};
    fixture.project.devices = {makeLimiter("reference.limiter", 37)};
    std::vector<Stereo> referenceSamples(256), audioSamples(256);
    referenceSamples[64] = {0.2F, -0.2F};
    audioSamples[32] = {0.1F, -0.1F};
    addAudioClip(fixture, "reference.asset", reference.id, std::move(referenceSamples), 256);
    addAudioClip(fixture, "reference.audio.asset", audio.id, std::move(audioSamples), 256);

    const auto compile = [&](bool includeReference, std::string& error) {
        EngineConfig config;
        config.sampleRate = kRate;
        config.maxFrames = 128;
        EngineCompileOptions options;
        const auto views = makeAssetViews(fixture.project, fixture);
        options.assets = views;
        options.includeReferenceTracks = includeReference;
        return Engine::compile(fixture.project, config, options, &error);
    };
    for (const std::uint32_t blockFrames : {64U, 128U}) {
        std::string error;
        auto excluded = compile(false, error);
        REQUIRE_MESSAGE(excluded != nullptr, error);
        auto excludedClone = compile(false, error);
        REQUIRE_MESSAGE(excludedClone != nullptr, error);
        auto included = compile(true, error);
        REQUIRE_MESSAGE(included != nullptr, error);
        CHECK(excluded->latency_frames() == 0);
        CHECK(included->latency_frames() == 37);
        CHECK(excluded->prepare_live_performance_state_transfer_from(
            excludedClone->performance_state_metadata()));

        const TapHandle excludedRef = excluded->find_tap("reference.track");
        const TapHandle excludedRefDry = excluded->find_tap("reference.track/dry");
        const TapHandle excludedDevice = excluded->find_tap("reference.limiter");
        const TapHandle excludedDeviceDry = excluded->find_tap("reference.limiter/dry");
        const TapHandle includedRef = included->find_tap("reference.track");
        const TapHandle includedRefDry = included->find_tap("reference.track/dry");
        const TapHandle includedDevice = included->find_tap("reference.limiter");
        const TapHandle includedDeviceDry = included->find_tap("reference.limiter/dry");
        REQUIRE(excludedRef);
        REQUIRE(excludedRefDry);
        REQUIRE(excludedDevice);
        REQUIRE(excludedDeviceDry);
        REQUIRE(includedRef);
        REQUIRE(includedRefDry);
        REQUIRE(includedDevice);
        REQUIRE(includedDeviceDry);
        CHECK(excluded->tap_latency(excludedRef) == 0);
        CHECK(excluded->tap_latency(excludedDevice) == 0);
        CHECK(included->tap_latency(includedRefDry) == 0);
        CHECK(included->tap_latency(includedDeviceDry) == 0);
        CHECK(included->tap_latency(includedRef) == 37);
        CHECK(included->tap_latency(includedDevice) == 37);

        REQUIRE(excluded->prepare_playback(0, 128));
        REQUIRE(included->prepare_playback(0, 128));
        const std::array<TapHandle, 4> excludedTaps{
            excludedRef, excludedRefDry, excludedDevice, excludedDeviceDry};
        const std::array<TapHandle, 4> includedTaps{
            includedRef, includedRefDry, includedDevice, includedDeviceDry};
        const Capture excludedCapture = renderWithTaps(*excluded, 128, blockFrames, excludedTaps);
        const Capture includedCapture = renderWithTaps(*included, 128, blockFrames, includedTaps);
        CHECK(excludedCapture.master[32].l == doctest::Approx(0.1F).epsilon(1.0e-6));
        CHECK(excludedCapture.master[32].r == doctest::Approx(-0.1F).epsilon(1.0e-6));
        CHECK(maxAbs(excludedCapture.taps[0]) == 0.0F);
        CHECK(maxAbs(excludedCapture.taps[1]) == 0.0F);
        CHECK(maxAbs(excludedCapture.taps[2]) == 0.0F);
        CHECK(maxAbs(excludedCapture.taps[3]) == 0.0F);
        CHECK(includedCapture.master[64].l == doctest::Approx(0.2F).epsilon(1.0e-6));
        CHECK(includedCapture.master[64].r == doctest::Approx(-0.2F).epsilon(1.0e-6));
        CHECK(includedCapture.taps[0][64].l == doctest::Approx(0.2F).epsilon(1.0e-6));
        CHECK(includedCapture.taps[1][64].l == doctest::Approx(0.2F).epsilon(1.0e-6));
        CHECK(includedCapture.taps[2][64].l == doctest::Approx(0.2F).epsilon(1.0e-6));
        CHECK(includedCapture.taps[3][64].l == doctest::Approx(0.2F).epsilon(1.0e-6));
    }
}

TEST_CASE("P3 PDC independently aligns scheduled drum lanes into the master") {
    const Fixture zeroFixture = makeDrumLaneFixture(0);
    const Fixture pdcFixture = makeDrumLaneFixture(37);
    constexpr std::uint64_t frames = 256;
    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        std::string error;
        auto reference = compileFixture(zeroFixture, blockFrames, {}, false, &error);
        REQUIRE_MESSAGE(reference != nullptr, error);
        auto pdc = compileFixture(pdcFixture, blockFrames, {}, false, &error);
        REQUIRE_MESSAGE(pdc != nullptr, error);
        CHECK(pdc->latency_frames() == 37);
        const TapHandle kickBus = pdc->find_tap("drum.kick.bus");
        const TapHandle snareBus = pdc->find_tap("drum.snare.bus");
        REQUIRE(kickBus);
        REQUIRE(snareBus);
        REQUIRE(pdc->prepare_playback(0, frames));
        const std::array<TapHandle, 2> tapHandles{kickBus, snareBus};
        const Capture pdcCapture = renderWithTaps(*pdc, frames, blockFrames, tapHandles);
        const auto& actual = pdcCapture.master;
        const auto expected = renderPrepared(*reference, 0, frames, blockFrames);
        CHECK(maxAbs(actual) > 0.1F);
        CHECK(residualRms(actual, expected) < 1.0e-6);

        const auto& kickOutput = pdcCapture.taps[0];
        const auto& snareOutput = pdcCapture.taps[1];
        CHECK(kickOutput[127].l == 0.0F);
        CHECK(kickOutput[127].r == 0.0F);
        CHECK(snareOutput[127].l == 0.0F);
        CHECK(snareOutput[127].r == 0.0F);
        for (const std::size_t frame : {128U, 129U}) {
            CHECK(kickOutput[frame].r > 0.05F);
            CHECK(snareOutput[frame].r < -0.05F);
            CHECK(std::abs(kickOutput[frame].r + snareOutput[frame].r) < 1.0e-6F);
            CHECK(std::abs(actual[frame].r) < 1.0e-6F); // intentional, correctly aligned cancellation
            CHECK(std::abs(actual[frame].l) > 0.1F);
        }
        CHECK(pdc->frame_position() == frames);
    }
}

TEST_CASE("P3 PDC seek reconstructs impulse neighbors at 64/128/256-frame callback sizes") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.seek");
    Track master = makeTrack("seek.master", TrackKind::master, 100);
    Track audio = makeTrack("seek.audio", TrackKind::audio, 0, master.id,
                            {"seek.limiter"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("seek.limiter", 37)};
    std::vector<Stereo> input(384);
    input[63] = {0.125F, -0.125F};
    input[64] = {0.25F, -0.25F};
    input[65] = {0.375F, -0.375F};
    addAudioClip(fixture, "seek.asset", audio.id, std::move(input), 384);

    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        auto engine = compileFixture(fixture, blockFrames);
        REQUIRE(engine);
        REQUIRE(engine->prepare_playback(0, 384));
        const auto whole = renderFrames(*engine, 384, blockFrames);
        CHECK(maxAbs(whole) > 0.3F);
        for (const std::uint64_t start : {63ULL, 64ULL, 65ULL}) {
            REQUIRE(engine->seek(start));
            CHECK(engine->frame_position() == start);
            const auto suffix = renderFrames(*engine, 3, blockFrames);
            for (std::size_t index = 0; index < suffix.size(); ++index) {
                CHECK(suffix[index].l == doctest::Approx(whole[start + index].l).epsilon(1.0e-7));
                CHECK(suffix[index].r == doctest::Approx(whole[start + index].r).epsilon(1.0e-7));
            }
        }
    }
}

TEST_CASE("P3 PDC crop fence excludes a strong future note even when the crop is shorter than L") {
    constexpr std::uint64_t end = 12;
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.crop");
    Track master = makeTrack("crop.master", TrackKind::master, 100);
    Track instrument = makeTrack("crop.instrument", TrackKind::instrument, 0, master.id,
                                 {"crop.synth", "crop.limiter"});
    fixture.project.tracks = {master, instrument};
    Device synth = makeSynth("crop.synth");
    fixture.project.devices = {synth, makeLimiter("crop.limiter", 37, -6.0)};
    std::vector<Stereo> input(64);
    input[end - 1] = {0.1F, -0.1F};
    input[end] = {2.0F, -2.0F};
    addAudioClip(fixture, "crop.asset", instrument.id, std::move(input), 64);
    Pattern pattern;
    pattern.id = "crop.pattern";
    pattern.loopDuration = MusicalTime{8, 1};
    pattern.notes.push_back(makeNote("crop.future.note", MusicalTime{static_cast<std::int64_t>(end), 24'000},
                                     MusicalTime{1, 2}, 60));
    fixture.project.patterns.push_back(pattern);
    Clip midi;
    midi.id = "crop.midi.clip";
    midi.trackId = instrument.id;
    midi.length = MusicalTime{8, 1};
    midi.patternId = pattern.id;
    fixture.project.clips.push_back(midi);

    std::string error;
    auto fenced = compileFixture(fixture, 64, {}, false, &error);
    REQUIRE_MESSAGE(fenced != nullptr, error);
    CHECK(fenced->latency_frames() == 37);
    REQUIRE(fenced->prepare_playback(0, end)); // E-S=12 < L=37 is valid.
    const auto cropped = renderFrames(*fenced, end, 64);
    REQUIRE(cropped.size() == end);
    CHECK(cropped[end - 1].l == doctest::Approx(0.1F).epsilon(1.0e-6));
    CHECK(cropped[end - 1].r == doctest::Approx(-0.1F).epsilon(1.0e-6));
    CHECK(fenced->frame_position() == end);

    auto continuous = compileFixture(fixture, 64, {}, false, &error);
    REQUIRE_MESSAGE(continuous != nullptr, error);
    REQUIRE(continuous->prepare_playback(0, end + 1));
    const auto withFuture = renderFrames(*continuous, end + 1, 64);
    CHECK(std::abs(withFuture[end - 1].l) < 0.1F);
    CHECK(std::abs(withFuture[end].l) > 0.1F);
}

TEST_CASE("P3 monitor-only engines never leak arrangement audio") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.monitor");
    Track master = makeTrack("monitor.master", TrackKind::master, 100);
    Track audio = makeTrack("monitor.audio", TrackKind::audio, 0, master.id,
                            {"monitor.limiter"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("monitor.limiter", 37)};
    std::vector<Stereo> input(256, Stereo{0.2F, -0.1F});
    addAudioClip(fixture, "monitor.asset", audio.id, std::move(input), 256);

    auto engine = compileFixture(fixture, 128, {}, true);
    REQUIRE(engine);
    CHECK(engine->latency_frames() == 37);
    std::array<float, 128> left{}, right{};
    CHECK_FALSE(engine->render(left.data(), right.data(), left.size()));
    for (int block = 0; block < 2; ++block) {
        REQUIRE(engine->render_monitor(left.data(), right.data(), left.size()));
        CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
        CHECK(std::all_of(right.begin(), right.end(), [](float value) { return value == 0.0F; }));
    }
}

TEST_CASE("P3 PDC stop(false) clears pending signal while stop(true) retains audible effect tails") {
    const Fixture fixture = makeStopFixture();
    std::string error;
    auto preserve = compileFixture(fixture, 128, {}, false, &error);
    REQUIRE_MESSAGE(preserve != nullptr, error);
    auto clear = compileFixture(fixture, 128, {}, false, &error);
    REQUIRE_MESSAGE(clear != nullptr, error);
    REQUIRE(preserve->prepare_playback(0));
    REQUIRE(clear->prepare_playback(0));
    const auto beforePreserve = renderFrames(*preserve, 128, 128);
    const auto beforeClear = renderFrames(*clear, 128, 128);
    CHECK(maxAbs(beforePreserve) > 0.05F);
    CHECK(residualRms(beforePreserve, beforeClear) == 0.0);
    const std::uint64_t preserveStart = preserve->frame_position();
    const std::uint64_t clearStart = clear->frame_position();
    CHECK(preserveStart == 128);
    CHECK(clearStart == 128);
    preserve->stop(true);
    clear->stop(false);
    const auto preservedTail = renderMonitorFrames(*preserve, 4'096, 128);
    const auto clearedTail = renderMonitorFrames(*clear, 4'096, 128);
    CHECK(maxAbs(preservedTail) > 1.0e-5F);
    CHECK(maxAbs(clearedTail) == 0.0F);
    CHECK(preserve->frame_position() == preserveStart + 37);
    CHECK(clear->frame_position() == clearStart);
    CHECK(preserve->monotonic_frame_position() == 4'224);
    CHECK(clear->monotonic_frame_position() == 4'224);
}

TEST_CASE("P3 PDC restart loops preserve short and odd-length cycles without cross-boundary lookahead") {
    for (const std::uint64_t loopEnd : {5ULL, 5'003ULL}) {
        const Fixture fixture = makeLoopFixture(loopEnd, 37);
        constexpr std::uint32_t blockFrames = 128;
        auto engine = compileFixture(fixture, blockFrames);
        REQUIRE(engine);
        CHECK(engine->latency_frames() == 37);
        REQUIRE(engine->prepare_playback(0));
        REQUIRE(engine->set_loop({0, loopEnd, LoopMode::restartFromPreRoll}));
        const std::uint64_t repeats = loopEnd < 64 ? 100 : 2;
        const std::uint64_t outputFrames = loopEnd * repeats + 3;
        const auto actual = renderFrames(*engine, outputFrames, blockFrames);
        REQUIRE(actual.size() == outputFrames);
        const auto& input = fixture.pcm.front();
        for (std::uint64_t frame = 0; frame < outputFrames; ++frame) {
            const std::uint64_t sourceFrame = frame % loopEnd;
            CHECK(actual[frame].l == doctest::Approx(input[sourceFrame].l).epsilon(1.0e-6));
            CHECK(actual[frame].r == doctest::Approx(input[sourceFrame].r).epsilon(1.0e-6));
        }
        CHECK(engine->frame_position() == 3);
        CHECK(engine->monotonic_frame_position() == outputFrames);
        const std::uint64_t carryFrames = loopEnd < 64 ? 3'003 : loopEnd * 2 + 3;
        const Fixture carryZeroFixture = makeCarryTailFixture(loopEnd, 0);
        const Fixture carryPdcFixture = makeCarryTailFixture(loopEnd, 37);
        auto carryReference = compileFixture(carryZeroFixture, blockFrames);
        auto carry = compileFixture(carryPdcFixture, blockFrames);
        REQUIRE(carryReference);
        REQUIRE(carry);
        CHECK(carry->latency_frames() == 37);
        REQUIRE(carryReference->prepare_playback(0));
        REQUIRE(carry->prepare_playback(0));
        REQUIRE(carryReference->set_loop({0, loopEnd, LoopMode::carryEffectTails}));
        REQUIRE(carry->set_loop({0, loopEnd, LoopMode::carryEffectTails}));
        const auto carriedReference = renderFrames(*carryReference, carryFrames, blockFrames);
        const auto carried = renderFrames(*carry, carryFrames, blockFrames);
        CHECK(maxAbs(carried) > 0.1F);
        CHECK(residualRms(carried, carriedReference) < 1.0e-6);
        float wetTailPeak = 0.0F;
        for (std::uint64_t frame = loopEnd; frame < carryFrames; ++frame) {
            if (frame % loopEnd == 0) continue; // no direct loop-start impulse here.
            wetTailPeak = std::max(wetTailPeak, std::max(std::abs(carried[frame].l),
                                                         std::abs(carried[frame].r)));
        }
        CHECK(wetTailPeak > 1.0e-5F);
        CHECK(carry->frame_position() == carryFrames % loopEnd);
        CHECK(carry->monotonic_frame_position() == carryFrames);
    }
}

TEST_CASE("P3 PDC validates limiter lookahead bounds and reports the actual graph latency") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.bounds");
    Track master = makeTrack("bounds.master", TrackKind::master, 100);
    Track audio = makeTrack("bounds.audio", TrackKind::audio, 0, master.id,
                            {"bounds.limiter"});
    fixture.project.tracks = {master, audio};
    fixture.project.devices = {makeLimiter("bounds.limiter", 0)};
    std::vector<Stereo> input(64, Stereo{0.05F, -0.025F});
    addAudioClip(fixture, "bounds.asset", audio.id, std::move(input), 64);
    auto zeroLatency = compileFixture(fixture, 64);
    REQUIRE(zeroLatency);
    const auto zeroReference = renderPrepared(*zeroLatency, 0, 64, 64);
    CHECK(maxAbs(zeroReference) > 0.04F);

    for (const std::uint32_t duration : {0U, 1U, 37U, 2'048U}) {
        Project project = fixture.project;
        for (Device& device : project.devices)
            if (device.id == "bounds.limiter")
                device.parameters["lookahead_frames"] = static_cast<double>(duration);
        auto engine = compileProject(project, fixture, 64);
        REQUIRE(engine);
        CHECK(engine->latency_frames() == duration);
        if (duration == 2'048U) {
            REQUIRE(engine->prepare_playback(0, 64)); // finite window is shorter than D.
            const auto output = renderFrames(*engine, 64, 64);
            CHECK(maxAbs(output) > 0.04F);
            CHECK(residualRms(output, zeroReference) < 1.0e-7);
            CHECK(engine->frame_position() == 64);
        }
    }
    for (const double invalid : {-1.0, 2'049.0, 1.5}) {
        Project project = fixture.project;
        project.devices.front().parameters["lookahead_frames"] = invalid;
        std::string error;
        CHECK(compileProject(project, fixture, 64, {}, false, &error) == nullptr);
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("P3 PDC derives shared route latency from master and explicitly observed taps") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.effective-routes");
    Track master = makeTrack("routing.master", TrackKind::master, 100);
    Track muted = makeTrack("routing.muted", TrackKind::audio, 1, master.id,
                            {"routing.muted.limiter"});
    muted.muted = true;
    Track soloExcluded = makeTrack("routing.solo-excluded", TrackKind::audio, 2, master.id,
                                   {"routing.solo-excluded.limiter"});
    Track mutedBus = makeTrack("routing.muted.bus", TrackKind::bus, 20, master.id);
    mutedBus.muted = true;
    Track disconnected = makeTrack("routing.disconnected", TrackKind::audio, 3,
                                   mutedBus.id, {"routing.disconnected.limiter"});
    Track main = makeTrack("routing.main", TrackKind::audio, 0, master.id);
    fixture.project.tracks = {master, mutedBus, main, muted, soloExcluded, disconnected};
    fixture.project.devices = {
        makeLimiter("routing.muted.limiter", 2'048),
        makeLimiter("routing.solo-excluded.limiter", 2'048),
        makeLimiter("routing.disconnected.limiter", 2'048),
    };
    constexpr std::uint64_t sourceFrames = 8'192;
    addAudioClip(fixture, "routing.main.asset", main.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.2F, -0.1F}), sourceFrames);
    addAudioClip(fixture, "routing.muted.asset", muted.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.6F, 0.6F}), sourceFrames);
    addAudioClip(fixture, "routing.solo.asset", soloExcluded.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.4F, 0.4F}), sourceFrames);
    addAudioClip(fixture, "routing.disconnected.asset", disconnected.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.8F, 0.8F}), sourceFrames);

    Fixture directFixture = fixture;
    for (Device& device : directFixture.project.devices)
        device.parameters["lookahead_frames"] = 0.0;
    const auto views = makeAssetViews(fixture.project, fixture);
    const std::array<std::string_view, 1> soloIds{main.id};
    EngineConfig config;
    config.sampleRate = kRate;
    config.maxFrames = 128;
    EngineCompileOptions options;
    options.assets = views;
    options.soloTrackIds = soloIds;
    std::string error;
    auto actual = Engine::compile(fixture.project, config, options, &error);
    REQUIRE_MESSAGE(actual != nullptr, error);
    auto direct = Engine::compile(directFixture.project, config, options, &error);
    REQUIRE_MESSAGE(direct != nullptr, error);
    CHECK(actual->latency_frames() == 0);
    auto actualClone = Engine::compile(fixture.project, config, options, &error);
    REQUIRE_MESSAGE(actualClone != nullptr, error);
    CHECK(actual->prepare_live_performance_state_transfer_from(
        actualClone->performance_state_metadata()));
    CHECK(actual->can_apply_live_performance_state_transfer_from(*actualClone));
    const TapHandle mutedPost = actual->find_tap("routing.muted");
    REQUIRE(mutedPost);
    for (const std::string_view id : {
             "routing.muted.limiter", "routing.solo-excluded.limiter",
             "routing.disconnected.limiter"}) {
        CHECK_FALSE(actual->find_tap(id));
    }
    REQUIRE(actual->prepare_playback(0));
    REQUIRE(direct->prepare_playback(0));
    constexpr std::uint64_t renderedFrames = 8'192;
    const std::array<TapHandle, 1> mutedPostTaps{mutedPost};
    const Capture actualCapture =
        renderWithTaps(*actual, renderedFrames, 128, mutedPostTaps);
    const auto directMaster = renderFrames(*direct, renderedFrames, 128);
    CHECK(residualRms(actualCapture.master, directMaster) == 0.0);
    CHECK(maxAbs(actualCapture.taps.front()) == 0.0F);
    for (const std::string_view id : {
             "routing.muted", "routing.solo-excluded", "routing.disconnected"}) {
        const TrackHandle track = actual->find_track(id);
        REQUIRE(track);
        CHECK(actual->track_execution_stats(track).deviceCalls == 0);
    }

    std::string requestedPost = "routing.muted";
    std::string requestedPre = "routing.muted/pre";
    std::string requestedDeviceDry = "routing.muted.limiter/dry";
    std::string requestedDeviceOutput = "routing.muted.limiter";
    const std::array<std::string_view, 4> requestedTaps{
        requestedPost, requestedPre, requestedDeviceDry, requestedDeviceOutput};
    options.requestedTapIds = requestedTaps;
    auto observed = Engine::compile(fixture.project, config, options, &error);
    REQUIRE_MESSAGE(observed != nullptr, error);
    requestedPost = requestedPre = requestedDeviceDry = requestedDeviceOutput = "changed";
    CHECK(observed->latency_frames() == 2'048);
    const TapHandle observedMutedPost = observed->find_tap("routing.muted");
    const TapHandle mutedPre = observed->find_tap("routing.muted/pre");
    const TapHandle limiterDry = observed->find_tap("routing.muted.limiter/dry");
    const TapHandle limiterOutput = observed->find_tap("routing.muted.limiter");
    REQUIRE(observedMutedPost);
    REQUIRE(mutedPre);
    REQUIRE(limiterDry);
    REQUIRE(limiterOutput);
    CHECK(observed->tap_latency(observedMutedPost) == 2'048);
    CHECK(observed->tap_latency(mutedPre) == 2'048);
    CHECK(observed->tap_latency(limiterDry) == 0);
    CHECK(observed->tap_latency(limiterOutput) == 2'048);
    REQUIRE(observed->prepare_playback(0));
    REQUIRE(observed->set_loop({0, 4'096, LoopMode::restartFromPreRoll}));
    const std::array<TapHandle, 4> observedTaps{
        observedMutedPost, mutedPre, limiterDry, limiterOutput};
    const Capture observedCapture =
        renderWithTaps(*observed, renderedFrames, 128, observedTaps);
    CHECK(residualRms(observedCapture.master, directMaster) == 0.0);
    CHECK(maxAbs(observedCapture.taps[0]) == 0.0F);
    CHECK(maxAbs(observedCapture.taps[1]) > 0.5F);
    CHECK(maxAbs(observedCapture.taps[2]) > 0.5F);
    CHECK(maxAbs(observedCapture.taps[3]) > 0.5F);
    CHECK(observed->latency_frames() == 2'048);
}

TEST_CASE("P3 PDC muted post-fader track does not delay parent, but pre-send does") {
    const Fixture modelMuted = makeMuteRoutingFixture(true, false);
    const Fixture modelMutedPre = makeMuteRoutingFixture(true, true);
    std::string error;
    auto modelMute = compileMuteRoutingFixture(modelMuted, false, &error);
    REQUIRE_MESSAGE(modelMute != nullptr, error);
    auto modelMutePre = compileMuteRoutingFixture(modelMutedPre, false, &error);
    REQUIRE_MESSAGE(modelMutePre != nullptr, error);
    const TapHandle parentTap = modelMute->find_tap("mute.parent");
    const TapHandle parentPreTap = modelMutePre->find_tap("mute.parent");
    REQUIRE(parentTap);
    REQUIRE(parentPreTap);
    CHECK(modelMute->latency_frames() == 37);
    CHECK(modelMute->tap_latency(parentTap) == 37);
    CHECK(modelMutePre->latency_frames() == 2'085);
    CHECK(modelMutePre->tap_latency(parentPreTap) == 2'085);
}

TEST_CASE("P3 PDC mutedTrackIds mute post and pre sends without solo") {
    const Fixture optionMuted = makeMuteRoutingFixture(false, false);
    const Fixture optionMutedPre = makeMuteRoutingFixture(false, true);
    std::string error;
    auto optionMute = compileMuteRoutingFixture(optionMuted, true, &error);
    REQUIRE_MESSAGE(optionMute != nullptr, error);
    auto optionMutePre = compileMuteRoutingFixture(optionMutedPre, true, &error);
    REQUIRE_MESSAGE(optionMutePre != nullptr, error);
    const TapHandle parentTap = optionMute->find_tap("mute.parent");
    const TapHandle parentPreTap = optionMutePre->find_tap("mute.parent");
    REQUIRE(parentTap);
    REQUIRE(parentPreTap);
    CHECK(optionMute->latency_frames() == 37);
    CHECK(optionMute->tap_latency(parentTap) == 37);
    CHECK(optionMutePre->latency_frames() == 37);
    CHECK(optionMutePre->tap_latency(parentPreTap) == 37);
}

TEST_CASE("P3 PDC excludes muted post-fader detector dependencies but keeps pre-fader input") {
    const auto makeDetectorFixture = [](bool directSidechain, bool preFader,
                                        bool modelMuted, bool connectSidechain) {
        Fixture fixture;
        fixture.project = emptyProject("p3.pdc.muted-detector");
        Track master = makeTrack("detector.master", TrackKind::master, 100,
                                 {}, {"detector.compressor", "detector.limiter"});
        Track active = makeTrack("detector.active", TrackKind::audio, 0, master.id);
        Track source = makeTrack("detector.source", TrackKind::audio, 1, master.id,
                                 {"detector.source.limiter"});
        source.muted = modelMuted;
        if (connectSidechain && !directSidechain) {
            Send send;
            send.id = "detector.source.send";
            send.targetTrackId = master.id;
            send.preFader = preFader;
            send.sidechain = true;
            source.sends.push_back(send);
        }
        fixture.project.tracks = {master, active, source};

        Device compressor;
        compressor.id = "detector.compressor";
        compressor.kind = "compressor";
        compressor.parameters = {{"threshold_db", -60.0}, {"ratio", 20.0},
                                 {"attack_ms", 0.1}, {"release_ms", 50.0},
                                 {"makeup_db", 0.0}};
        if (connectSidechain && directSidechain) {
            compressor.sidechainTrackId = source.id;
            compressor.sidechainPreFader = preFader;
        }
        fixture.project.devices = {
            compressor,
            makeLimiter("detector.limiter", 1'024),
            makeLimiter("detector.source.limiter", 1'024),
        };
        constexpr std::uint64_t sourceFrames = 4'096;
        addAudioClip(fixture, "detector.active.asset", active.id,
                     std::vector<Stereo>(sourceFrames, Stereo{0.8F, 0.8F}),
                     sourceFrames);
        addAudioClip(fixture, "detector.source.asset", source.id,
                     std::vector<Stereo>(sourceFrames, Stereo{0.5F, 0.5F}),
                     sourceFrames);
        return fixture;
    };

    const std::array<std::string_view, 1> observedSourcePre{"detector.source/pre"};
    const auto compile = [&](const Fixture& fixture, bool muteByOption) {
        EngineConfig config;
        config.sampleRate = kRate;
        config.maxFrames = 128;
        EngineCompileOptions options;
        const auto views = makeAssetViews(fixture.project, fixture);
        options.assets = views;
        options.requestedTapIds = observedSourcePre;
        const std::array<std::string_view, 1> mutedTrackIds{"detector.source"};
        if (muteByOption) options.mutedTrackIds = mutedTrackIds;
        std::string error;
        auto engine = Engine::compile(fixture.project, config, options, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        return engine;
    };
    const auto checkLatency = [&](Engine& engine, std::uint32_t expected) {
        const TapHandle sourcePre = engine.find_tap("detector.source/pre");
        const TapHandle masterTap = engine.find_tap("detector.master");
        REQUIRE(sourcePre);
        REQUIRE(masterTap);
        CHECK(engine.tap_latency(sourcePre) == 1'024);
        CHECK(engine.latency_frames() == expected);
        CHECK(engine.tap_latency(masterTap) == expected);
    };

    for (const bool directSidechain : {false, true}) {
        for (const bool preFader : {false, true}) {
            const Fixture modelMuted =
                makeDetectorFixture(directSidechain, preFader, true, true);
            auto modelMuteEngine = compile(modelMuted, false);
            checkLatency(*modelMuteEngine, preFader ? 2'048 : 1'024);

            const Fixture optionMuted =
                makeDetectorFixture(directSidechain, preFader, false, true);
            auto optionMuteEngine = compile(optionMuted, true);
            checkLatency(*optionMuteEngine, preFader ? 2'048 : 1'024);
        }
    }

    const Fixture noDetector =
        makeDetectorFixture(false, false, true, false);
    auto noDetectorEngine = compile(noDetector, false);
    REQUIRE(noDetectorEngine->prepare_playback(0));
    const auto noDetectorOutput = renderFrames(*noDetectorEngine, 256, 128);
    for (const bool directSidechain : {false, true}) {
        const Fixture configuredZero =
            makeDetectorFixture(directSidechain, false, true, true);
        auto zeroDetectorEngine = compile(configuredZero, false);
        REQUIRE(zeroDetectorEngine->prepare_playback(0));
        const auto zeroDetectorOutput = renderFrames(*zeroDetectorEngine, 256, 128);
        CHECK(maxAbs(zeroDetectorOutput) > maxAbs(noDetectorOutput));
    }
}

TEST_CASE("P3 PDC closes incidental taps from already-retained source prefixes") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.incidental-tap-closure");
    Track master = makeTrack("incidental.master", TrackKind::master, 100);
    Track active = makeTrack("incidental.active", TrackKind::audio, 0, master.id,
                             {"incidental.active.limiter"});
    Track source = makeTrack("incidental.source", TrackKind::audio, 1,
                             "incidental.bus", {"incidental.source.gain"});
    Track bus = makeTrack("incidental.bus", TrackKind::bus, 20,
                          "incidental.disabled");
    Track disabled = makeTrack("incidental.disabled", TrackKind::bus, 30, master.id);
    disabled.enabled = false;
    Track unrelated = makeTrack("incidental.unrelated", TrackKind::audio, 2,
                                disabled.id, {"incidental.unrelated.limiter"});
    fixture.project.tracks = {master, active, source, bus, disabled, unrelated};
    Device gain;
    gain.id = "incidental.source.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    fixture.project.devices = {
        makeLimiter("incidental.active.limiter", 37), gain,
        makeLimiter("incidental.unrelated.limiter", 2'048),
    };
    constexpr std::uint64_t sourceFrames = 1'024;
    addAudioClip(fixture, "incidental.active.asset", active.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.1F, -0.1F}), sourceFrames);
    addAudioClip(fixture, "incidental.source.asset", source.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.4F, 0.4F}), sourceFrames);
    addAudioClip(fixture, "incidental.unrelated.asset", unrelated.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.8F, 0.8F}), sourceFrames);

    const auto compile = [&](bool observeSourceDry) {
        EngineConfig config;
        config.sampleRate = kRate;
        config.maxFrames = 128;
        EngineCompileOptions options;
        const auto views = makeAssetViews(fixture.project, fixture);
        options.assets = views;
        const std::array<std::string_view, 1> roots{"incidental.source/dry"};
        if (observeSourceDry) options.requestedTapIds = roots;
        std::string error;
        auto engine = Engine::compile(fixture.project, config, options, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        return engine;
    };
    auto ordinary = compile(false);
    auto observed = compile(true);
    CHECK(ordinary->latency_frames() == 37);
    CHECK(observed->latency_frames() == 37);
    const TapHandle ordinaryBus = ordinary->find_tap("incidental.bus");
    const TapHandle observedBus = observed->find_tap("incidental.bus");
    REQUIRE(ordinaryBus);
    REQUIRE(observedBus);
    CHECK_FALSE(ordinary->find_tap("incidental.unrelated.limiter"));
    CHECK_FALSE(observed->find_tap("incidental.unrelated.limiter"));
    REQUIRE(ordinary->prepare_playback(0));
    REQUIRE(observed->prepare_playback(0));
    const std::array<TapHandle, 1> ordinaryTaps{ordinaryBus};
    const std::array<TapHandle, 1> observedTaps{observedBus};
    const Capture ordinaryCapture = renderWithTaps(*ordinary, 512, 128, ordinaryTaps);
    const Capture observedCapture = renderWithTaps(*observed, 512, 128, observedTaps);
    CHECK(maxAbs(ordinaryCapture.taps.front()) > 0.3F);
    CHECK(maxAbs(observedCapture.taps.front()) > 0.3F);
    CHECK(residualRms(ordinaryCapture.taps.front(), observedCapture.taps.front()) == 0.0);
}

TEST_CASE("P3 PDC reports pruned audible taps unavailable until requested as roots") {
    Fixture fixture;
    fixture.project = emptyProject("p3.pdc.pruned-tap");
    Track master = makeTrack("pruned.master", TrackKind::master, 100);
    Track audible = makeTrack("pruned.audible", TrackKind::audio, 0, master.id,
                              {"pruned.master.limiter"});
    Track disabledBus = makeTrack("pruned.disabled.bus", TrackKind::bus, 30, master.id);
    disabledBus.enabled = false;
    Track bus = makeTrack("pruned.bus", TrackKind::bus, 20, disabledBus.id);
    Track source = makeTrack("pruned.source", TrackKind::audio, 1, bus.id,
                             {"pruned.source.gain", "pruned.source.limiter"});
    fixture.project.tracks = {master, disabledBus, bus, audible, source};
    Device prunedGain;
    prunedGain.id = "pruned.source.gain";
    prunedGain.kind = "gain";
    prunedGain.parameters = {{"gain_db", 0.0}};
    fixture.project.devices = {
        makeLimiter("pruned.master.limiter", 37),
        prunedGain,
        makeLimiter("pruned.source.limiter", 2'048),
    };
    constexpr std::uint64_t sourceFrames = 4'096;
    addAudioClip(fixture, "pruned.audible.asset", audible.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.2F, -0.1F}), sourceFrames);
    addAudioClip(fixture, "pruned.source.asset", source.id,
                 std::vector<Stereo>(sourceFrames, Stereo{0.5F, 0.5F}), sourceFrames);

    std::string error;
    auto unrequested = compileFixture(fixture, 128, {}, false, &error);
    REQUIRE_MESSAGE(unrequested != nullptr, error);
    CHECK(unrequested->latency_frames() == 37);
    CHECK_FALSE(unrequested->find_tap("pruned.bus"));
    CHECK_FALSE(unrequested->find_tap("pruned.source"));
    CHECK_FALSE(unrequested->find_tap("pruned.source.limiter"));
    const TapHandle intentionallyDisabled = unrequested->find_tap("pruned.disabled.bus");
    REQUIRE(intentionallyDisabled);
    auto controlled = compileFixture(fixture, 128);
    REQUIRE(controlled);
    const ParameterHandle hiddenGain =
        controlled->find_parameter("pruned.source.gain", "gain_db");
    REQUIRE(hiddenGain);
    REQUIRE(controlled->enqueue_parameter(hiddenGain, 0, -6.0));
    std::array<float, 128> controlLeft{}, controlRight{};
    REQUIRE(controlled->render(controlLeft.data(), controlRight.data(), controlLeft.size()));
    CHECK(controlled->parameter_target(hiddenGain) == doctest::Approx(-6.0));
    REQUIRE(unrequested->prepare_playback(0));

    const std::array<std::string_view, 1> requestedIds{"pruned.bus"};
    auto requested = compileFixture(fixture, 128, {}, false, &error, requestedIds);
    REQUIRE_MESSAGE(requested != nullptr, error);
    CHECK(requested->latency_frames() == 2'048);
    const TapHandle busTap = requested->find_tap("pruned.bus");
    REQUIRE(busTap);
    CHECK(requested->tap_latency(busTap) == 2'048);
    REQUIRE(requested->prepare_playback(0));

    constexpr std::uint64_t renderedFrames = 4'096;
    const auto unrequestedMaster = renderFrames(*unrequested, renderedFrames, 128);
    const std::array<TapHandle, 1> taps{busTap};
    const Capture requestedCapture =
        renderWithTaps(*requested, renderedFrames, 128, taps);
    CHECK(residualRms(unrequestedMaster, requestedCapture.master) == 0.0);
    CHECK(maxAbs(requestedCapture.taps.front()) > 0.4F);
}

TEST_CASE("P3 PDC-pruned MIDI tracks do not dispatch arrangement or live voices") {
    Project project = emptyProject("p3.pdc.pruned-midi");
    Track master = makeTrack("test.master", TrackKind::master, 100);
    Track voiceTrack = makeTrack("test.voice", TrackKind::instrument, 0, master.id,
                                 {"test.synth", "pruned.midi.limiter"});
    Track disabledBus = makeTrack("pruned.midi.bus", TrackKind::bus, 20, master.id);
    disabledBus.enabled = false;
    voiceTrack.outputId = disabledBus.id;
    project.tracks = {master, voiceTrack, disabledBus};
    project.devices = {makeSynth("test.synth"),
                       makeLimiter("pruned.midi.limiter", 2'048)};
    Pattern pattern;
    pattern.id = "pruned.midi.pattern";
    pattern.loopDuration = MusicalTime{32, 1};
    pattern.notes = {
        makeNote("pruned.midi.note", MusicalTime{0, 1}, MusicalTime{4, 1})};
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "pruned.midi.clip";
    clip.trackId = voiceTrack.id;
    clip.length = MusicalTime{32, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    EngineConfig config;
    config.maxFrames = 128;
    std::string error;
    auto engine = Engine::compile(project, config, {}, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    CHECK(engine->latency_frames() == 0);
    const TrackHandle voice = engine->find_track("test.voice");
    REQUIRE(voice);
    CHECK_FALSE(engine->accepts_live_performance(voice));
    CHECK_FALSE(engine->find_tap("test.voice"));

    PerformanceEvent event;
    event.frameOffset = 0;
    event.track = voice;
    event.token = 1;
    event.kind = PerformanceEventKind::noteOn;
    event.pitch = 60;
    event.velocity = 0.8F;
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&event, 1)));
    CHECK_FALSE(engine->has_live_performance_for_track(voice));
    CHECK(engine->track_execution_stats(voice).dispatchedEvents == 0);
    CHECK(engine->track_execution_stats(voice).deviceCalls == 0);
}
