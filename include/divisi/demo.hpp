#pragma once

#include <divisi/model.hpp>

#include <cstdint>
#include <string_view>

namespace divisi {

/// The three audition cases share one note arrangement and differ only in the
/// chord track's kick-sidechain treatment. `dry` has no sidechain modulation;
/// `volume` ducks chord gain; `filter` modulates the chord low-pass cutoff.
enum class DemoVariant { dry, volume, filter };

inline constexpr std::uint32_t kDemoSampleRate = 48'000;
inline constexpr double kDemoTempoBpm = 120.0;
inline constexpr std::uint32_t kDemoBarCount = 32;
inline constexpr std::uint32_t kDemoSelectionFirstBar = 17; // inclusive, 1-based
inline constexpr std::uint32_t kDemoSelectionEndBar = 25;   // exclusive, 1-based
inline constexpr std::int64_t kDemoSelectionStartQuarter = 64;
inline constexpr std::int64_t kDemoSelectionEndQuarter = 96;

// Stable fixture identities, suitable for renders/taps and track exclusion.
inline constexpr std::string_view kDemoKickTrackId = "demo.kick";
inline constexpr std::string_view kDemoSnareTrackId = "demo.snare";
inline constexpr std::string_view kDemoHatTrackId = "demo.hat";
inline constexpr std::string_view kDemoSubTrackId = "demo.sub";
inline constexpr std::string_view kDemoMidSawTrackId = "demo.mid_saw";
inline constexpr std::string_view kDemoUpperSawTrackId = "demo.upper_saw";
inline constexpr std::string_view kDemoPluckTrackId = "demo.pluck";
inline constexpr std::string_view kDemoReferenceTrackId = "demo.reference";
inline constexpr std::string_view kDemoChordBusTrackId = "demo.chord_bus";
inline constexpr std::string_view kDemoReverbTrackId = "demo.reverb_return";
inline constexpr std::string_view kDemoMasterTrackId = "demo.master";

[[nodiscard]] std::string_view demo_variant_name(DemoVariant variant) noexcept;

/// Build the deterministic, fully editable 32-bar M1 demo. Notes are MIDI in
/// Project/Pattern data, while drums are individual seeded synth voices (not a
/// premixed backing file). The 8-bar audition region is [17:1,25:1), or
/// [64,96) quarter notes. Setting includePluck=false leaves the separate Pluck
/// track in place but muted, without altering chord MIDI.
[[nodiscard]] Project make_demo_project(DemoVariant variant = DemoVariant::filter,
                                        bool includePluck = true);

} // namespace divisi
