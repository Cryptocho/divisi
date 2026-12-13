#include <divisi/engine.hpp>

#include <divisi/demo.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

const divisi::Device* device(const divisi::Project& project, std::string_view id) {
    return divisi::findDevice(project, id);
}

const divisi::Pattern* pattern(const divisi::Project& project, std::string_view id) {
    return divisi::findPattern(project, id);
}

bool same_note_data(const divisi::Project& left, const divisi::Project& right) {
    if (left.patterns.size() != right.patterns.size()) {
        return false;
    }
    for (std::size_t p = 0; p < left.patterns.size(); ++p) {
        const auto& a = left.patterns[p];
        const auto& b = right.patterns[p];
        if (a.id != b.id || a.notes.size() != b.notes.size()) {
            return false;
        }
        for (std::size_t n = 0; n < a.notes.size(); ++n) {
            const auto& x = a.notes[n];
            const auto& y = b.notes[n];
            if (x.id != y.id || !(x.start == y.start) || !(x.length == y.length) ||
                x.pitch != y.pitch || x.cents != y.cents || x.velocity != y.velocity) {
                return false;
            }
        }
    }
    return true;
}

struct RenderMetrics {
    bool ok{};
    std::string error;
    double peak{};
    double masterRms{};
    double chordRms{};
    double kickRms{};
    double snareRms{};
    double hatRms{};
    double subRms{};
    double chordHighRms{};
    double minCutoff{std::numeric_limits<double>::infinity()};
    double maxCutoff{};
    double maxEnvelope{};
};

RenderMetrics render_selection(divisi::DemoVariant variant) {
    using namespace divisi;
    RenderMetrics metrics;
    const Project project = make_demo_project(variant);
    EngineConfig config;
    config.sampleRate = kDemoSampleRate;
    config.maxFrames = 256;
    auto engine = Engine::compile(project, config, {}, &metrics.error);
    if (!engine) {
        return metrics;
    }

    const TapHandle masterTap = engine->find_tap(kDemoMasterTrackId);
    const TapHandle chordTap = engine->find_tap(kDemoChordBusTrackId);
    const TapHandle kickTap = engine->find_tap(kDemoKickTrackId);
    const TapHandle snareTap = engine->find_tap(kDemoSnareTrackId);
    const TapHandle hatTap = engine->find_tap(kDemoHatTrackId);
    const TapHandle subTap = engine->find_tap(kDemoSubTrackId);
    const ParameterHandle cutoff = engine->find_parameter("demo.chord_bus.filter", "cutoff");
    if (!masterTap || !chordTap || !kickTap || !snareTap || !hatTap || !subTap ||
        !cutoff) {
        metrics.error = "missing fixture tap or cutoff handle";
        return metrics;
    }

    constexpr std::uint64_t kFramesPerQuarter = kDemoSampleRate / 2;
    constexpr std::uint64_t kStartFrame =
        static_cast<std::uint64_t>(kDemoSelectionStartQuarter) * kFramesPerQuarter;
    constexpr std::uint64_t kSelectionFrames =
        static_cast<std::uint64_t>(kDemoSelectionEndQuarter - kDemoSelectionStartQuarter) *
        kFramesPerQuarter;
    if (!engine->seek(kStartFrame)) {
        metrics.error = "engine seek to selection start failed";
        return metrics;
    }

    std::array<float, 256> left{};
    std::array<float, 256> right{};
    double masterPower = 0.0;
    double chordPower = 0.0;
    double kickPower = 0.0;
    double snarePower = 0.0;
    double hatPower = 0.0;
    double subPower = 0.0;
    double chordHighPower = 0.0;
    double previousChordLeft = 0.0;
    double previousChordRight = 0.0;
    double highPassLeft = 0.0;
    double highPassRight = 0.0;
    std::uint64_t rendered = 0;
    while (rendered < kSelectionFrames) {
        const auto frames = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(config.maxFrames, kSelectionFrames - rendered));
        if (!engine->render(left.data(), right.data(), frames)) {
            metrics.error = "engine render failed";
            return metrics;
        }
        const auto master = engine->tap_buffer(masterTap);
        const auto chord = engine->tap_buffer(chordTap);
        const auto kick = engine->tap_buffer(kickTap);
        const auto snare = engine->tap_buffer(snareTap);
        const auto hat = engine->tap_buffer(hatTap);
        const auto sub = engine->tap_buffer(subTap);
        if (master.size() != frames || chord.size() != frames || kick.size() != frames ||
            snare.size() != frames || hat.size() != frames || sub.size() != frames) {
            metrics.error = "engine tap frame count mismatch";
            return metrics;
        }
        for (std::size_t i = 0; i < frames; ++i) {
            const double l = left[i];
            const double r = right[i];
            metrics.peak = std::max(metrics.peak, std::max(std::abs(l), std::abs(r)));
            masterPower += l * l + r * r;
            chordPower += chord[i].l * chord[i].l + chord[i].r * chord[i].r;
            kickPower += kick[i].l * kick[i].l + kick[i].r * kick[i].r;
            snarePower += snare[i].l * snare[i].l + snare[i].r * snare[i].r;
            subPower += sub[i].l * sub[i].l + sub[i].r * sub[i].r;
            hatPower += hat[i].l * hat[i].l + hat[i].r * hat[i].r;
            constexpr double kHighPassPole = 0.72; // roughly a 2.5 kHz analysis split
            const double chordLeft = chord[i].l;
            const double chordRight = chord[i].r;
            highPassLeft = chordLeft - previousChordLeft + kHighPassPole * highPassLeft;
            highPassRight = chordRight - previousChordRight + kHighPassPole * highPassRight;
            previousChordLeft = chordLeft;
            previousChordRight = chordRight;
            chordHighPower += highPassLeft * highPassLeft + highPassRight * highPassRight;
        }
        const double target = engine->parameter_target(cutoff);
        metrics.minCutoff = std::min(metrics.minCutoff, target);
        metrics.maxCutoff = std::max(metrics.maxCutoff, target);
        metrics.maxEnvelope = std::max(
            metrics.maxEnvelope, engine->modulation_source_value("demo.chord_bus.envelope"));
        rendered += frames;
    }
    const double denominator = 2.0 * static_cast<double>(rendered);
    metrics.masterRms = std::sqrt(masterPower / denominator);
    metrics.chordRms = std::sqrt(chordPower / denominator);
    metrics.kickRms = std::sqrt(kickPower / denominator);
    metrics.snareRms = std::sqrt(snarePower / denominator);
    metrics.hatRms = std::sqrt(hatPower / denominator);
    metrics.chordHighRms = std::sqrt(chordHighPower / denominator);
    metrics.subRms = std::sqrt(subPower / denominator);
    metrics.ok = true;
    return metrics;
}

} // namespace

TEST_CASE("demo is an editable 32-bar 120 BPM M1 project") {
    using namespace divisi;
    const Project project = make_demo_project();

    CHECK(project.sampleRate == kDemoSampleRate);
    REQUIRE(project.tempoMap.size() == 1);
    CHECK(project.tempoMap.front().bpm == kDemoTempoBpm);
    REQUIRE(project.timeSignatureMap.size() == 1);
    CHECK(project.timeSignatureMap.front().numerator == 4);
    CHECK(project.timeSignatureMap.front().denominator == 4);
    CHECK(project.clips.size() >= 8);
    CHECK(project.patterns.size() >= 8);
    CHECK(project.assets.empty()); // no premixed backing or external sample dependency
    CHECK(validate(project).ok());

    const auto* kick = findTrack(project, kDemoKickTrackId);
    const auto* sub = findTrack(project, kDemoSubTrackId);
    const auto* mid = findTrack(project, kDemoMidSawTrackId);
    const auto* upper = findTrack(project, kDemoUpperSawTrackId);
    const auto* pluck = findTrack(project, kDemoPluckTrackId);
    const auto* reference = findTrack(project, kDemoReferenceTrackId);
    const auto* chordBus = findTrack(project, kDemoChordBusTrackId);
    const auto* reverb = findTrack(project, kDemoReverbTrackId);
    const auto* master = findTrack(project, kDemoMasterTrackId);
    REQUIRE(kick != nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(mid != nullptr);
    REQUIRE(upper != nullptr);
    REQUIRE(pluck != nullptr);
    REQUIRE(reference != nullptr);
    REQUIRE(chordBus != nullptr);
    REQUIRE(reverb != nullptr);
    REQUIRE(master != nullptr);
    CHECK(kick->kind == TrackKind::instrument);
    CHECK(sub->kind == TrackKind::instrument);
    CHECK(mid->kind == TrackKind::instrument);
    CHECK(upper->kind == TrackKind::instrument);
    CHECK(pluck->kind == TrackKind::instrument);
    CHECK(sub->outputId == kDemoMasterTrackId); // bypasses chord ducking/filtering
    CHECK(sub->pan == 0.0);
    CHECK(mid->outputId == kDemoChordBusTrackId);
    CHECK(upper->outputId == kDemoChordBusTrackId);
    CHECK(reference->kind == TrackKind::reference);
    CHECK(reference->outputId.empty()); // excluded by the default master render
    CHECK(master->kind == TrackKind::master);

    const auto* midPattern = pattern(project, "demo.mid_saw.pattern");
    REQUIRE(midPattern != nullptr);
    CHECK(std::any_of(midPattern->notes.begin(), midPattern->notes.end(), [](const Note& note) {
        return note.start == MusicalTime{kDemoSelectionStartQuarter - 4, 1} &&
               note.length == MusicalTime{8, 1} && note.id == "demo.mid_saw.crossing_bar16_fsharp";
    }));
    const auto* kickPattern = pattern(project, "demo.kick.pattern");
    const auto* snarePattern = pattern(project, "demo.snare.pattern");
    REQUIRE(kickPattern != nullptr);
    REQUIRE(snarePattern != nullptr);
    for (std::int64_t bar = 16; bar < 24; ++bar) {
        const MusicalTime beatThree{bar * 4 + 2, 1};
        CHECK(std::count_if(snarePattern->notes.begin(), snarePattern->notes.end(),
                            [beatThree](const Note& note) {
                                return note.start == beatThree && note.pitch == 50;
                            }) == 1);
        CHECK(std::none_of(kickPattern->notes.begin(), kickPattern->notes.end(),
                           [beatThree](const Note& note) { return note.start == beatThree; }));
    }
    CHECK(std::any_of(kickPattern->notes.begin(), kickPattern->notes.end(), [](const Note& note) {
        return note.start >= MusicalTime{kDemoSelectionStartQuarter, 1} &&
               note.start < MusicalTime{kDemoSelectionEndQuarter, 1} &&
               note.start.denominator > 1 && note.length >= MusicalTime{3, 8};
    }));

    CHECK(kDemoBarCount >= 25);
    CHECK(kDemoSelectionFirstBar == 17);
    CHECK(kDemoSelectionEndBar == 25);
    CHECK(kDemoSelectionEndQuarter - kDemoSelectionStartQuarter == 32);
}

TEST_CASE("dry, volume-ducked, and cutoff variants keep identical MIDI") {
    using namespace divisi;
    const Project dry = make_demo_project(DemoVariant::dry);
    const Project volume = make_demo_project(DemoVariant::volume);
    const Project filter = make_demo_project(DemoVariant::filter);

    CHECK(demo_variant_name(DemoVariant::dry) == "dry");
    CHECK(demo_variant_name(DemoVariant::volume) == "volume");
    CHECK(demo_variant_name(DemoVariant::filter) == "filter");
    CHECK(same_note_data(dry, volume));
    CHECK(same_note_data(dry, filter));
    CHECK(dry.revisionId != volume.revisionId);
    CHECK(dry.revisionId != filter.revisionId);
    CHECK(volume.revisionId != filter.revisionId);

    const auto* dryFilter = device(dry, "demo.chord_bus.filter");
    const auto* volumeFilter = device(volume, "demo.chord_bus.filter");
    const auto* filterFilter = device(filter, "demo.chord_bus.filter");
    const auto* dryGain = device(dry, "demo.chord_bus.gain");
    const auto* volumeGain = device(volume, "demo.chord_bus.gain");
    const auto* filterGain = device(filter, "demo.chord_bus.gain");
    const auto* dryEnvelope = device(dry, "demo.chord_bus.envelope");
    const auto* volumeEnvelope = device(volume, "demo.chord_bus.envelope");
    const auto* filterEnvelope = device(filter, "demo.chord_bus.envelope");
    REQUIRE(dryFilter != nullptr);
    REQUIRE(volumeFilter != nullptr);
    REQUIRE(filterFilter != nullptr);
    REQUIRE(dryGain != nullptr);
    REQUIRE(volumeGain != nullptr);
    REQUIRE(filterGain != nullptr);
    REQUIRE(dryEnvelope != nullptr);
    REQUIRE(volumeEnvelope != nullptr);
    REQUIRE(filterEnvelope != nullptr);

    CHECK(dry.modulations.empty());
    CHECK(volume.modulations.empty());
    CHECK(dryFilter->parameters.at("cutoff") == 12'000.0);
    CHECK(filterFilter->parameters.at("cutoff") == 12'000.0);
    CHECK(filterFilter->parameters.at("mode") == 4.0);
    CHECK(dryFilter->sidechainTrackId.empty());
    CHECK(dryGain->sidechainTrackId.empty());
    CHECK(dryEnvelope->sidechainTrackId.empty());
    CHECK(volumeFilter->sidechainTrackId.empty());
    CHECK(volumeEnvelope->sidechainTrackId == kDemoKickTrackId);

    CHECK(volumeGain->sidechainTrackId == kDemoKickTrackId);
    CHECK(volumeGain->parameters.at("depth_db") == -10.0);
    CHECK(volumeGain->parameters.at("release_ms") == 450.0);
    CHECK(filterGain->sidechainTrackId.empty());
    CHECK(filterGain->parameters.at("depth_db") == 0.0);
    CHECK(filterEnvelope->sidechainTrackId == kDemoKickTrackId);
    CHECK(filterEnvelope->parameters.at("attack_ms") == 2.0);
    CHECK(filterEnvelope->parameters.at("release_ms") == 450.0);
    CHECK(volumeEnvelope->parameters.at("release_ms") == 450.0);
    CHECK(filterFilter->parameters.at("depth_octaves") == 0.0); // modulation applies once
    REQUIRE(filter.modulations.size() == 1);
    const auto& cutoffMod = filter.modulations.front();
    CHECK(cutoffMod.sourceDeviceId == filterEnvelope->id);
    CHECK(cutoffMod.target.deviceId == filterFilter->id);
    CHECK(cutoffMod.target.key == "cutoff");
    CHECK(cutoffMod.amount == -3.0);
    CHECK_FALSE(cutoffMod.bipolar);
    CHECK(cutoffMod.mapping == "octaves");
}

TEST_CASE("procedural drum sources, reverb return, and optional pluck stay editable") {
    using namespace divisi;
    const Project project = make_demo_project(DemoVariant::filter);
    const Project noPluck = make_demo_project(DemoVariant::filter, false);
    CHECK(same_note_data(project, noPluck));
    REQUIRE(findTrack(project, kDemoPluckTrackId) != nullptr);
    REQUIRE(findTrack(noPluck, kDemoPluckTrackId) != nullptr);
    CHECK_FALSE(findTrack(project, kDemoPluckTrackId)->muted);
    CHECK(findTrack(noPluck, kDemoPluckTrackId)->muted);

    const auto* kick = device(project, "demo.kick.synth");
    const auto* snare = device(project, "demo.snare.synth");
    const auto* hat = device(project, "demo.hat.synth");
    REQUIRE(kick != nullptr);
    REQUIRE(snare != nullptr);
    REQUIRE(hat != nullptr);
    CHECK(kick->kind == "synth");
    CHECK(snare->kind == "synth");
    CHECK(hat->kind == "synth");
    CHECK(kick->seed != 0);
    CHECK(snare->seed != 0);
    CHECK(hat->seed != 0);
    CHECK(kick->parameters.at("waveform") == 0.0); // sine, with a downward pitch envelope
    CHECK(kick->parameters.at("pitch_env_semitones") == 24.0);
    CHECK(kick->parameters.at("pitch_env_decay_ms") == 22.0);
    CHECK(kick->parameters.at("level") == 2.0);
    CHECK(snare->parameters.at("waveform") == 4.0); // seeded white noise
    CHECK(hat->parameters.at("waveform") == 4.0);
    CHECK(snare->parameters.at("oscillator2_waveform") == 0.0);
    CHECK(snare->parameters.at("oscillator2_level") == 0.48);
    const auto* snareFilter = device(project, "demo.snare.filter");
    const auto* hatFilter = device(project, "demo.hat.filter");
    REQUIRE(snareFilter != nullptr);
    REQUIRE(hatFilter != nullptr);
    CHECK(snareFilter->parameters.at("cutoff") == 160.0);
    CHECK(snareFilter->parameters.at("mode") == 1.0);
    CHECK(hatFilter->parameters.at("cutoff") == 6'200.0);
    CHECK(hatFilter->parameters.at("mode") == 1.0);
    CHECK(pattern(project, "demo.kick.pattern") != nullptr);
    CHECK(pattern(project, "demo.snare.pattern") != nullptr);
    CHECK(pattern(project, "demo.hat.pattern") != nullptr);
    CHECK(project.assets.empty());

    const auto* chordBus = findTrack(project, kDemoChordBusTrackId);
    REQUIRE(chordBus != nullptr);
    CHECK(std::any_of(chordBus->sends.begin(), chordBus->sends.end(), [](const Send& send) {
        return send.targetTrackId == kDemoReverbTrackId && !send.sidechain && send.gain > 0.0;
    }));
    const auto* reverb = device(project, "demo.reverb_return.reverb");
    REQUIRE(reverb != nullptr);
    CHECK(reverb->kind == "reverb");
    CHECK(reverb->parameters.at("wet") == 1.0);
    CHECK(reverb->parameters.at("room_size") > 0.0);

    const Project repeat = make_demo_project(DemoVariant::filter);
    CHECK(same_note_data(project, repeat));
    CHECK(project.devices.size() == repeat.devices.size());
    for (std::size_t i = 0; i < project.devices.size(); ++i) {
        CHECK(project.devices[i].id == repeat.devices[i].id);
        CHECK(project.devices[i].seed == repeat.devices[i].seed);
    }
}

TEST_CASE("drop renders retain headroom and audible sidechain/half-time dynamics") {
    using namespace divisi;
    const RenderMetrics dry = render_selection(DemoVariant::dry);
    const RenderMetrics volume = render_selection(DemoVariant::volume);
    const RenderMetrics filter = render_selection(DemoVariant::filter);
    REQUIRE_MESSAGE(dry.ok, dry.error);
    REQUIRE_MESSAGE(volume.ok, volume.error);
    REQUIRE_MESSAGE(filter.ok, filter.error);

    MESSAGE("P0 drop peak dry/volume/filter " << dry.peak << " / " << volume.peak
            << " / " << filter.peak << "; chord RMS " << dry.chordRms << " / "
            << volume.chordRms << " / " << filter.chordRms << "; kick/snare/hat RMS "
            << dry.kickRms << " / " << dry.snareRms << " / " << dry.hatRms
            << "; sidechain env volume/filter " << volume.maxEnvelope << " / "
            << filter.maxEnvelope << "; high-band RMS dry/filter " << dry.chordHighRms
            << " / " << filter.chordHighRms << "; filter cutoff " << filter.minCutoff
            << "–" << filter.maxCutoff);
    CHECK(dry.peak < 0.98);
    CHECK(volume.peak < 0.98);
    CHECK(filter.peak < 0.98);
    CHECK(dry.kickRms > 0.02);
    CHECK(dry.snareRms > 0.01);
    CHECK(dry.hatRms > 0.005);
    CHECK(volume.maxEnvelope >= 0.8);
    CHECK(filter.maxEnvelope >= 0.8);
    CHECK(filter.minCutoff < 3'000.0);
    CHECK(volume.chordRms < dry.chordRms * 0.95);
    CHECK(filter.chordHighRms < dry.chordHighRms * 0.90);
    CHECK(std::abs(dry.subRms - filter.subRms) < 1.0e-7);
}
