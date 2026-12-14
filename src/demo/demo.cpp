#include <divisi/demo.hpp>

#include <divisi/effects.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace divisi {
namespace {

constexpr std::string_view kChordBusId = kDemoChordBusTrackId;
constexpr std::string_view kMasterId = kDemoMasterTrackId;
constexpr std::string_view kStereoOutputId = "demo.stereo_out";
const MusicalTime kSongLength{static_cast<std::int64_t>(kDemoBarCount * 4), 1};

[[nodiscard]] std::string make_id(std::string_view prefix, std::string_view suffix) {
    std::string result;
    result.reserve(prefix.size() + suffix.size() + 1);
    result.append(prefix);
    result.push_back('.');
    result.append(suffix);
    return result;
}

[[nodiscard]] Track make_track(std::string_view id, std::string_view name, TrackKind kind,
                               std::int32_t order, std::string_view output_id) {
    Track track;
    track.id = id;
    track.name = name;
    track.kind = kind;
    track.order = order;
    track.outputId = output_id;
    return track;
}

[[nodiscard]] Device make_device(
    std::string_view id, std::string_view kind, std::uint64_t seed,
    std::initializer_list<std::pair<std::string_view, double>> parameters = {}) {
    Device device;
    device.id = id;
    device.kind = kind;
    device.algorithmVersion = kind == "synth" ? 2U : 1U;
    device.seed = seed;
    for (const auto& [key, value] : parameters) {
        device.parameters.emplace(key, value);
    }
    return device;
}

[[nodiscard]] constexpr double waveform_value(SynthWaveform waveform) noexcept {
    return static_cast<double>(static_cast<std::uint8_t>(waveform));
}

[[nodiscard]] Device make_synth(std::string_view id, std::uint64_t seed,
                                SynthWaveform waveform, double level, double unison,
                                double detune_cents, double stereo_width, double attack_ms,
                                double decay_ms, double sustain, double release_ms,
                                double sub_level = 0.0, double sub_octaves = 1.0,
                                double oscillator2_level = 0.0,
                                SynthWaveform oscillator2_waveform = SynthWaveform::saw,
                                double pitch_env_semitones = 0.0,
                                double pitch_env_decay_ms = 120.0) {
    return make_device(id, "synth", seed,
                       {{"level", level},
                        {"unison", unison},
                        {"detune_cents", detune_cents},
                        {"stereo_width", stereo_width},
                        {"attack_ms", attack_ms},
                        {"decay_ms", decay_ms},
                        {"sustain", sustain},
                        {"release_ms", release_ms},
                        {"sub_level", sub_level},
                        {"sub_octaves", sub_octaves},
                        {"oscillator2_level", oscillator2_level},
                        {"waveform", waveform_value(waveform)},
                        {"oscillator2_waveform", waveform_value(oscillator2_waveform)},
                        {"pitch_env_semitones", pitch_env_semitones},
                        {"pitch_env_decay_ms", pitch_env_decay_ms}});
}

[[nodiscard]] Note make_note(std::string id, MusicalTime start, MusicalTime length,
                             std::uint8_t pitch, double velocity) {
    Note note;
    note.id = std::move(id);
    note.start = start;
    note.length = length;
    note.pitch = pitch;
    note.velocity = velocity;
    return note;
}

void add_note(Pattern& pattern, std::string id, MusicalTime start, MusicalTime length,
              std::uint8_t pitch, double velocity) {
    pattern.notes.push_back(make_note(std::move(id), start, length, pitch, velocity));
}

void sort_notes(Pattern& pattern) {
    std::stable_sort(pattern.notes.begin(), pattern.notes.end(),
                     [](const Note& left, const Note& right) {
                         if (left.start == right.start) {
                             return left.id < right.id;
                         }
                         return left.start < right.start;
                     });
}

void attach_pattern(Project& project, Track& track, Pattern pattern) {
    sort_notes(pattern);
    const std::string pattern_id = pattern.id;
    Clip clip;
    clip.id = make_id(pattern_id, "clip");
    clip.trackId = track.id;
    clip.start = MusicalTime{0, 1};
    clip.length = kSongLength;
    clip.timebase = ClipTimebase::musical;
    clip.patternId = pattern_id;
    project.patterns.push_back(std::move(pattern));
    project.clips.push_back(std::move(clip));
}

[[nodiscard]] Pattern make_pattern(std::string_view id, std::string_view name) {
    Pattern pattern;
    pattern.id = id;
    pattern.name = name;
    pattern.loopDuration = kSongLength;
    return pattern;
}

struct ChordFrame {
    std::int64_t startQuarter;
    std::int64_t lengthQuarter;
    std::array<std::uint8_t, 4> mid;
    std::uint8_t sub;
    std::array<std::uint8_t, 2> upper;
};

// F#m–D–A–E. The bar-16 F#m chord is deliberately held across the bar-17
// selection boundary, where its reverb tail is also audible.
constexpr std::array<ChordFrame, 16> kHarmony{{
    {0, 8, {54, 57, 61, 66}, 30, {78, 85}},
    {8, 8, {50, 54, 57, 62}, 26, {74, 81}},
    {16, 8, {57, 61, 64, 69}, 33, {76, 85}},
    {24, 8, {52, 56, 59, 64}, 28, {76, 83}},
    {32, 8, {54, 57, 61, 66}, 30, {78, 85}},
    {40, 8, {50, 54, 57, 62}, 26, {74, 81}},
    {48, 8, {57, 61, 64, 69}, 33, {76, 85}},
    {56, 4, {52, 56, 59, 64}, 28, {76, 83}},
    {60, 8, {54, 57, 61, 66}, 30, {78, 85}},
    {68, 8, {50, 54, 57, 62}, 26, {74, 81}},
    {76, 8, {57, 61, 64, 69}, 33, {76, 85}},
    {84, 8, {52, 56, 59, 64}, 28, {76, 83}},
    {92, 8, {54, 57, 61, 66}, 30, {78, 85}},
    {100, 8, {50, 54, 57, 62}, 26, {74, 81}},
    {108, 8, {57, 61, 64, 69}, 33, {76, 85}},
    {116, 12, {52, 56, 59, 64}, 28, {76, 83}},
}};

void fill_harmony(Pattern& mid, Pattern& upper, Pattern& sub) {
    for (const ChordFrame& frame : kHarmony) {
        const MusicalTime start{frame.startQuarter, 1};
        const MusicalTime length{frame.lengthQuarter, 1};
        const bool crossing = frame.startQuarter == 60;
        for (std::size_t voice = 0; voice < frame.mid.size(); ++voice) {
            std::string id;
            if (crossing && voice == 0) {
                id = "demo.mid_saw.crossing_bar16_fsharp";
            } else {
                id = "demo.mid_saw.chord_" + std::to_string(frame.startQuarter) +
                     "_voice_" + std::to_string(voice);
            }
            add_note(mid, std::move(id), start, length, frame.mid[voice], 0.68);
        }
        for (std::size_t voice = 0; voice < frame.upper.size(); ++voice) {
            add_note(upper,
                     "demo.upper_saw.harmony_" + std::to_string(frame.startQuarter) +
                         "_voice_" + std::to_string(voice),
                     start, length, frame.upper[voice], 0.36);
        }
        add_note(sub, "demo.sub.root_" + std::to_string(frame.startQuarter), start, length,
                 frame.sub, 0.82);
    }
}

void fill_upper_hook(Pattern& upper) {
    // Very high but quiet saw answers let the kick filter move real upper harmonics
    // while the lower sustained chord voicings remain intact.
    constexpr std::array<std::array<std::uint8_t, 3>, 8> kHook{{
        {{78, 81, 85}}, {{81, 85, 88}}, {{74, 78, 81}}, {{78, 81, 86}},
        {{76, 81, 85}}, {{81, 85, 88}}, {{76, 80, 83}}, {{80, 83, 88}},
    }};
    for (std::int64_t bar = 16; bar < 24; ++bar) {
        const std::int64_t barStart = bar * 4;
        const auto& phrase = kHook[static_cast<std::size_t>(bar - 16)];
        add_note(upper, "demo.upper_saw.drop_hook_" + std::to_string(bar) + "_a",
                 MusicalTime{barStart, 1} + MusicalTime{1, 2}, MusicalTime{1, 2},
                 static_cast<std::uint8_t>(phrase[0] + 24), 0.30);
        add_note(upper, "demo.upper_saw.drop_hook_" + std::to_string(bar) + "_b",
                 MusicalTime{barStart, 1} + MusicalTime{7, 4}, MusicalTime{1, 2},
                 static_cast<std::uint8_t>(phrase[1] + 24), 0.28);
        add_note(upper, "demo.upper_saw.drop_hook_" + std::to_string(bar) + "_c",
                 MusicalTime{barStart, 1} + MusicalTime{3, 1}, MusicalTime{3, 4},
                 static_cast<std::uint8_t>(phrase[2] + 24), 0.32);
    }
}

void fill_kick(Pattern& pattern) {
    const auto hit = [&pattern](std::int64_t bar, std::string_view tag, MusicalTime offset,
                                double velocity, MusicalTime length) {
        const std::string id = "demo.kick.hit_" + std::to_string(bar) + "_" +
                               std::string{tag};
        add_note(pattern, id, MusicalTime{bar * 4, 1} + offset, length, 34, velocity);
    };
    for (std::int64_t bar = 0; bar < static_cast<std::int64_t>(kDemoBarCount); ++bar) {
        if (bar < 4) {
            hit(bar, "downbeat", MusicalTime{0, 1}, 0.62, MusicalTime{1, 2});
        } else if (bar < 8) {
            hit(bar, "beat1", MusicalTime{0, 1}, 0.68, MusicalTime{1, 2});
            hit(bar, "beat3", MusicalTime{2, 1}, 0.62, MusicalTime{1, 2});
        } else if (bar < 14) {
            hit(bar, "beat1", MusicalTime{0, 1}, 0.72, MusicalTime{1, 2});
            if (bar % 2 == 0) {
                hit(bar, "beat3", MusicalTime{2, 1}, 0.64, MusicalTime{1, 2});
            }
        } else if (bar < 16) {
            hit(bar, "downbeat", MusicalTime{0, 1}, 0.74, MusicalTime{1, 2});
            hit(bar, "pickup", MusicalTime{7, 2}, 0.60, MusicalTime{3, 8});
        } else if (bar < 24) {
            // Sparse half-time drop kicks leave space for the beat-three snare
            // and long chord. Syncopated offbeats are deliberately shorter.
            switch (bar - 16) {
            case 0:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.88, MusicalTime{1, 2});
                hit(bar, "sync_2_and", MusicalTime{3, 2}, 0.72, MusicalTime{3, 8});
                break;
            case 1:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.82, MusicalTime{1, 2});
                hit(bar, "sync_4_and", MusicalTime{7, 2}, 0.68, MusicalTime{3, 8});
                break;
            case 2:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.90, MusicalTime{1, 2});
                break;
            case 3:
                hit(bar, "sync_1_and", MusicalTime{1, 2}, 0.72, MusicalTime{3, 8});
                hit(bar, "sync_3_and", MusicalTime{5, 2}, 0.66, MusicalTime{3, 8});
                break;
            case 4:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.90, MusicalTime{1, 2});
                hit(bar, "sync_2_and", MusicalTime{3, 2}, 0.70, MusicalTime{3, 8});
                break;
            case 5:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.82, MusicalTime{1, 2});
                break;
            case 6:
                hit(bar, "downbeat", MusicalTime{0, 1}, 0.88, MusicalTime{1, 2});
                hit(bar, "sync_4_and", MusicalTime{7, 2}, 0.68, MusicalTime{3, 8});
                break;
            case 7:
                hit(bar, "sync_1_and", MusicalTime{1, 2}, 0.70, MusicalTime{3, 8});
                hit(bar, "sync_3_and", MusicalTime{5, 2}, 0.66, MusicalTime{3, 8});
                break;
            }
        } else if (bar < 28) {
            hit(bar, "downbeat", MusicalTime{0, 1}, 0.58, MusicalTime{1, 2});
            if (bar == 27) {
                hit(bar, "pickup", MusicalTime{7, 2}, 0.46, MusicalTime{3, 8});
            }
        } else {
            const double fade = std::max(0.28, 0.60 - 0.08 * static_cast<double>(bar - 28));
            hit(bar, "downbeat", MusicalTime{0, 1}, fade, MusicalTime{1, 2});
            if (bar % 2 == 0) {
                hit(bar, "beat3", MusicalTime{2, 1}, fade * 0.82, MusicalTime{1, 2});
            }
        }
    }
}

void fill_snare(Pattern& pattern) {
    for (std::int64_t bar = 4; bar < static_cast<std::int64_t>(kDemoBarCount); ++bar) {
        const bool drop = bar >= 16 && bar < 24;
        const double velocity = drop ? 0.92 : (bar < 16 ? 0.58 : 0.44);
        if (bar < 24 || bar >= 28 || bar == 27) {
            add_note(pattern, "demo.snare.backbeat_beat3_" + std::to_string(bar),
                     MusicalTime{bar * 4 + 2, 1}, MusicalTime{3, 8}, 50, velocity);
        }
        if (drop && (bar == 16 || bar == 19 || bar == 22)) {
            add_note(pattern, "demo.snare.prebeat3_ghost_" + std::to_string(bar),
                     MusicalTime{bar * 4, 1} + MusicalTime{3, 2}, MusicalTime{1, 8},
                     50, 0.38);
        }
        if (drop && (bar == 19 || bar == 23)) {
            add_note(pattern, "demo.snare.fill_1_" + std::to_string(bar),
                     MusicalTime{bar * 4, 1} + MusicalTime{11, 4}, MusicalTime{1, 8},
                     50, 0.32);
            add_note(pattern, "demo.snare.fill_2_" + std::to_string(bar),
                     MusicalTime{bar * 4, 1} + MusicalTime{7, 2}, MusicalTime{1, 8},
                     50, 0.48);
        }
        if (bar == 15) {
            for (std::int64_t sixteenth = 0; sixteenth < 4; ++sixteenth) {
                add_note(pattern, "demo.snare.build_roll_15_" +
                                      std::to_string(sixteenth),
                         MusicalTime{60, 1} + MusicalTime{sixteenth, 4},
                         MusicalTime{1, 8}, 50, 0.28 + 0.08 * sixteenth);
            }
        }
    }
}

void fill_hat(Pattern& pattern) {
    for (std::int64_t bar = 8; bar < static_cast<std::int64_t>(kDemoBarCount); ++bar) {
        const bool drop = bar >= 16 && bar < 24;
        const bool breakdown = bar >= 24 && bar < 28;
        const std::int64_t hits = (bar < 16 || drop || bar >= 28) ? 8 : 4;
        for (std::int64_t hit = 0; hit < hits; ++hit) {
            if (drop && ((bar % 2 == 0 && hit == 0) ||
                         (bar % 4 == 1 && hit == 4) ||
                         ((bar == 19 || bar == 23) && hit == 7))) {
                continue;
            }
            const MusicalTime swing = (hit % 2 == 1) ? MusicalTime{1, 32}
                                                       : MusicalTime{0, 1};
            const double accent = (hit % 2 == 0) ? 0.68 : 0.52;
            const double section = drop ? 0.62 : (breakdown ? 0.34 : 0.44);
            const std::uint8_t pitch = (drop && hit == 7 && bar % 2 == 1) ? 46 : 42;
            const MusicalTime hitAt = MusicalTime{bar * 4, 1} +
                                      MusicalTime{hit, 2} + swing;
            add_note(pattern, "demo.hat.hit_" + std::to_string(bar) + "_" +
                                  std::to_string(hit),
                     hitAt, pitch == 46 ? MusicalTime{1, 2} : MusicalTime{1, 8},
                     pitch, section * accent);
        }
        if (bar == 19 || bar == 23) {
            add_note(pattern, "demo.hat.fill_16th_a_" + std::to_string(bar),
                     MusicalTime{bar * 4, 1} + MusicalTime{13, 4}, MusicalTime{1, 16},
                     42, 0.42);
            add_note(pattern, "demo.hat.fill_16th_b_" + std::to_string(bar),
                     MusicalTime{bar * 4, 1} + MusicalTime{7, 2}, MusicalTime{1, 16},
                     42, 0.52);
        }
        if (bar == 15) {
            for (std::int64_t sixteenth = 0; sixteenth < 8; ++sixteenth) {
                add_note(pattern, "demo.hat.build_roll_15_" +
                                      std::to_string(sixteenth),
                         MusicalTime{60, 1} + MusicalTime{sixteenth, 8},
                         MusicalTime{1, 16}, 42, 0.30 + 0.025 * sixteenth);
            }
        }
    }
}

void fill_pluck(Pattern& pattern) {
    // Sparse, quiet arpeggio accents, independently muteable from the harmony.
    constexpr std::array<std::uint8_t, 4> kArpeggio{85, 88, 92, 88};
    for (std::int64_t bar = 8; bar < 32; ++bar) {
        if (bar < 16 && bar % 2 != 0) {
            continue;
        }
        const double velocity = (bar >= 16 && bar < 24) ? 0.29 : 0.18;
        for (std::int64_t beat = 0; beat < 4; ++beat) {
            const MusicalTime at{bar * 4 + beat, 1};
            add_note(pattern, "demo.pluck.note_" + std::to_string(bar) + "_" +
                                  std::to_string(beat),
                     at, MusicalTime{1, 4},
                     kArpeggio[static_cast<std::size_t>(beat)], velocity);
        }
    }
}

void fill_reference(Pattern& pattern) {
    add_note(pattern, "demo.reference.test_tone_a440", MusicalTime{64, 1},
             MusicalTime{16, 1}, 69, 0.35);
    add_note(pattern, "demo.reference.test_tone_a880", MusicalTime{88, 1},
             MusicalTime{4, 1}, 81, 0.35);
}

void add_track_and_device(Project& project, Track track, Device device) {
    track.deviceIds.push_back(device.id);
    project.devices.push_back(std::move(device));
    project.tracks.push_back(std::move(track));
}

} // namespace

std::string_view demo_variant_name(DemoVariant variant) noexcept {
    switch (variant) {
    case DemoVariant::dry:
        return "dry";
    case DemoVariant::volume:
        return "volume";
    case DemoVariant::filter:
        return "filter";
    }
    return "filter";
}

Project make_demo_project(DemoVariant variant, bool includePluck) {
    Project project;
    project.id = "divisi.m1.demo";
    project.name = "Divisi M1 · Melodic Dubstep Drop";
    project.revisionId = "m1.demo.seeded." + std::string{demo_variant_name(variant)};
    project.sampleRate = kDemoSampleRate;
    project.tempoMap = {{MusicalTime{0, 1}, kDemoTempoBpm, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}}};
    project.outputs.push_back(NamedOutput{std::string{kStereoOutputId}, "Stereo Master", 2, {}});

    // Instrument tracks render independently; every drum is editable synth MIDI,
    // generated from a fixed patch seed instead of a premixed backing asset.
    Track kick = make_track(kDemoKickTrackId, "Kick · sine pitch drop", TrackKind::instrument,
                            0, kMasterId);
    kick.faderDb = -10.0;
    add_track_and_device(
        project, std::move(kick),
        make_synth("demo.kick.synth", 0xD3A0'0001ULL, SynthWaveform::sine,
                   2.0, 1, 0.0, 0.0, 0.1, 185.0, 0.0, 22.0, 0.0, 1.0,
                   0.0, SynthWaveform::sine, 24.0, 22.0));

    Track snare = make_track(kDemoSnareTrackId, "Snare · noise crack + pitched body",
                             TrackKind::instrument, 1, kMasterId);
    snare.faderDb = -8.0;
    const std::string snareSynthId = "demo.snare.synth";
    const std::string snareFilterId = "demo.snare.filter";
    snare.deviceIds = {snareSynthId, snareFilterId};
    project.devices.push_back(
        make_synth(snareSynthId, 0xD3A0'0002ULL, SynthWaveform::noise,
                   1.25, 1, 0.0, 0.0, 0.2, 120.0, 0.0, 24.0,
                   0.10, 1.0, 0.48, SynthWaveform::sine, 12.0, 48.0));
    project.devices.push_back(make_device(
        snareFilterId, "filter", 0xD3A0'0004ULL,
        {{"cutoff", 160.0},
         {"resonance", 0.8},
         {"mode", static_cast<double>(static_cast<std::uint8_t>(FilterMode::high_pass))},
         {"depth_octaves", 0.0}, {"attack_ms", 2.0}, {"release_ms", 150.0}}));
    project.tracks.push_back(std::move(snare));

    Track hat = make_track(kDemoHatTrackId, "Hat · filtered seeded noise", TrackKind::instrument,
                           2, kMasterId);
    hat.faderDb = -7.0;
    const std::string hatSynthId = "demo.hat.synth";
    const std::string hatFilterId = "demo.hat.filter";
    hat.deviceIds = {hatSynthId, hatFilterId};
    project.devices.push_back(
        make_synth(hatSynthId, 0xD3A0'0003ULL, SynthWaveform::noise,
                   1.10, 1, 0.0, 0.0, 0.1, 60.0, 0.0, 24.0,
                   0.0, 1.0, 0.0, SynthWaveform::noise));
    project.devices.push_back(make_device(
        hatFilterId, "filter", 0xD3A0'0005ULL,
        {{"cutoff", 6'200.0},
         {"resonance", 0.70710678},
         {"mode", static_cast<double>(static_cast<std::uint8_t>(FilterMode::high_pass))},
         {"depth_octaves", 0.0}, {"attack_ms", 2.0}, {"release_ms", 150.0}}));
    project.tracks.push_back(std::move(hat));

    Track chordBus = make_track(kChordBusId, "Chord Bus · kick modulation", TrackKind::bus,
                                3, kMasterId);
    chordBus.faderDb = -1.5;
    const std::string envelopeId = "demo.chord_bus.envelope";
    const std::string filterId = "demo.chord_bus.filter";
    Device chordEnvelope = make_device(envelopeId, "envelope", 0xD3A0'000FULL,
                                       {{"attack_ms", 2.0}, {"release_ms", 450.0}});
    if (variant != DemoVariant::dry) {
        chordEnvelope.sidechainTrackId = kDemoKickTrackId;
        chordEnvelope.sidechainPreFader = true;
    }
    chordBus.deviceIds.push_back(chordEnvelope.id);
    project.devices.push_back(std::move(chordEnvelope));

    Device chordFilter = make_device(
        filterId, "filter", 0xD3A0'0010ULL,
        {{"cutoff", 12'000.0},
         {"resonance", 0.70710678},
         {"mode", static_cast<double>(static_cast<std::uint8_t>(FilterMode::low_pass_24))},
         {"depth_octaves", 0.0},
         {"attack_ms", 2.0},
         {"release_ms", 150.0}});
    chordBus.deviceIds.push_back(chordFilter.id);
    project.devices.push_back(std::move(chordFilter));

    Device chordGain = make_device("demo.chord_bus.gain", "gain", 0xD3A0'0011ULL,
                                   {{"gain_db", 0.0},
                                    {"depth_db", variant == DemoVariant::volume ? -10.0 : 0.0},
                                    {"attack_ms", 2.0},
                                    {"release_ms", 450.0}});
    if (variant == DemoVariant::volume) {
        chordGain.sidechainTrackId = kDemoKickTrackId;
        chordGain.sidechainPreFader = true;
    }
    chordBus.deviceIds.push_back(chordGain.id);
    project.devices.push_back(std::move(chordGain));
    if (variant == DemoVariant::filter) {
        project.modulations.push_back(
            Modulation{"demo.mod.kick_to_chord_cutoff", envelopeId,
                       ParameterAddress{filterId, "cutoff"}, -3.0, false, "octaves", {}});
    }

    chordBus.sends.push_back(Send{"demo.chord_bus.to_reverb", std::string{kDemoReverbTrackId},
                                  0.20, false, {}, false});
    project.tracks.push_back(std::move(chordBus));

    Track sub = make_track(kDemoSubTrackId, "Sub · centered sine", TrackKind::instrument,
                           4, kMasterId);
    sub.pan = 0.0;
    sub.faderDb = -1.0;
    add_track_and_device(
        project, std::move(sub),
        make_synth("demo.sub.synth", 0xD3A0'0020ULL, SynthWaveform::sine,
                   0.68, 1, 0.0, 0.0, 18.0, 90.0, 0.88, 180.0,
                   0.0, 1.0, 0.0, SynthWaveform::sine));

    Track midSaw = make_track(kDemoMidSawTrackId, "Mid Saw · sustained chords",
                              TrackKind::instrument, 5, kChordBusId);
    midSaw.pan = 0.0;
    midSaw.faderDb = -3.0;
    add_track_and_device(
        project, std::move(midSaw),
        make_synth("demo.mid_saw.synth", 0xD3A0'0030ULL, SynthWaveform::saw,
                   0.42, 4, 10.0, 0.32, 32.0, 150.0, 0.70, 360.0,
                   0.0, 1.0, 0.20, SynthWaveform::saw));

    Track upperSaw = make_track(kDemoUpperSawTrackId, "Upper Saw · wide bite",
                                TrackKind::instrument, 6, kChordBusId);
    upperSaw.pan = 0.0;
    upperSaw.faderDb = -5.0;
    const std::string upperSynthId = "demo.upper_saw.synth";
    const std::string upperSatId = "demo.upper_saw.saturation";
    const std::string upperFilterId = "demo.upper_saw.high_pass";
    upperSaw.deviceIds = {upperSynthId, upperSatId, upperFilterId};
    project.devices.push_back(
        make_synth(upperSynthId, 0xD3A0'0040ULL, SynthWaveform::saw,
                   1.0, 8, 23.0, 0.86, 28.0, 125.0, 0.56, 280.0,
                   0.0, 1.0, 0.22, SynthWaveform::saw));
    project.devices.push_back(make_device(upperSatId, "saturation", 0xD3A0'0041ULL,
                                          {{"drive_db", 5.0}, {"mix", 0.32},
                                           {"oversample", 0.0}}));
    project.devices.push_back(make_device(
        upperFilterId, "filter", 0xD3A0'0042ULL,
        {{"cutoff", 800.0},
         {"resonance", 0.70710678},
         {"mode", static_cast<double>(static_cast<std::uint8_t>(FilterMode::high_pass))},
         {"depth_octaves", 0.0}, {"attack_ms", 2.0}, {"release_ms", 150.0}}));
    project.tracks.push_back(std::move(upperSaw));

    Track pluck = make_track(kDemoPluckTrackId, "Pluck · optional accent", TrackKind::instrument,
                             7, kChordBusId);
    pluck.muted = !includePluck;
    pluck.faderDb = -10.0;
    add_track_and_device(
        project, std::move(pluck),
        make_synth("demo.pluck.synth", 0xD3A0'0050ULL, SynthWaveform::triangle,
                   0.30, 1, 0.0, 0.0, 2.0, 85.0, 0.0, 75.0,
                   0.0, 1.0, 0.0, SynthWaveform::triangle));

    Track snareCopy = *findTrack(project, kDemoSnareTrackId);
    Track hatCopy = *findTrack(project, kDemoHatTrackId);
    Track kickCopy = *findTrack(project, kDemoKickTrackId);
    Track subCopy = *findTrack(project, kDemoSubTrackId);
    Track midCopy = *findTrack(project, kDemoMidSawTrackId);
    Track upperCopy = *findTrack(project, kDemoUpperSawTrackId);
    Track pluckCopy = *findTrack(project, kDemoPluckTrackId);

    Pattern kickPattern = make_pattern("demo.kick.pattern", "Half-time syncopated drop");
    fill_kick(kickPattern);
    attach_pattern(project, kickCopy, std::move(kickPattern));
    Pattern snarePattern = make_pattern("demo.snare.pattern", "Beat-three backbeat and fills");
    fill_snare(snarePattern);
    attach_pattern(project, snareCopy, std::move(snarePattern));
    Pattern hatPattern = make_pattern("demo.hat.pattern", "Bright swung noise hats with gaps");
    fill_hat(hatPattern);
    attach_pattern(project, hatCopy, std::move(hatPattern));

    Pattern midPattern = make_pattern("demo.mid_saw.pattern", "Long chord progression");
    Pattern upperPattern = make_pattern("demo.upper_saw.pattern", "Wide chord and drop hook");
    Pattern subPattern = make_pattern("demo.sub.pattern", "Centered sub roots");
    fill_harmony(midPattern, upperPattern, subPattern);
    fill_upper_hook(upperPattern);
    attach_pattern(project, midCopy, std::move(midPattern));
    attach_pattern(project, upperCopy, std::move(upperPattern));
    attach_pattern(project, subCopy, std::move(subPattern));

    Pattern pluckPattern = make_pattern("demo.pluck.pattern", "Optional high arpeggio");
    fill_pluck(pluckPattern);
    attach_pattern(project, pluckCopy, std::move(pluckPattern));

    Track reference = make_track(kDemoReferenceTrackId, "Reference · excluded A440 test tone",
                                 TrackKind::reference, 8, {});
    reference.faderDb = 0.0;
    add_track_and_device(
        project, std::move(reference),
        make_synth("demo.reference.synth", 0xD3A0'0060ULL, SynthWaveform::sine,
                   0.18, 1, 0.0, 0.0, 2.0, 0.0, 1.0, 20.0,
                   0.0, 1.0, 0.0, SynthWaveform::sine));
    Pattern referencePattern = make_pattern("demo.reference.pattern", "Excluded A440/A880 markers");
    fill_reference(referencePattern);
    attach_pattern(project, *findTrack(project, kDemoReferenceTrackId),
                   std::move(referencePattern));

    Track reverbReturn = make_track(kDemoReverbTrackId, "Reverb Return · crossing-note tail",
                                    TrackKind::bus, 9, kMasterId);
    reverbReturn.faderDb = 0.0;
    Device reverb = make_device("demo.reverb_return.reverb", "reverb", 0xD3A0'0070ULL,
                                {{"room_size", 0.82}, {"damping", 0.34}, {"wet", 1.0}});
    reverbReturn.deviceIds.push_back(reverb.id);
    project.devices.push_back(std::move(reverb));
    project.tracks.push_back(std::move(reverbReturn));

    Track master = make_track(kMasterId, "Master", TrackKind::master, 10,
                              kStereoOutputId);
    project.tracks.push_back(std::move(master));
    return project;
}

} // namespace divisi
