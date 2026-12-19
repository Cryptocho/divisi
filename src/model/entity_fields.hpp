#pragma once

#include <span>
#include <string_view>

namespace divisi::detail::wire_fields {

// Canonical serialized property names. Keep these lists independent from
// command aliases and version-specific properties.
inline constexpr std::string_view project[]{
    "assets", "automation", "clips", "devices", "id", "modulations",
    "name", "outputs", "parent_revision_id", "patterns", "revision_id", "sample_rate",
    "schema_version", "tempo_map", "time_signature_map", "tracks"
};
inline constexpr std::string_view tempoPoint[]{
    "at", "bpm"
};
inline constexpr std::string_view timeSignaturePoint[]{
    "at", "denominator", "numerator"
};
inline constexpr std::string_view output[]{
    "channels", "id", "name"
};
inline constexpr std::string_view track[]{
    "color", "device_ids", "enabled", "fader_db", "id", "kind", "muted",
    "name", "order", "output_id", "pan", "pre_fader_freeze", "sends", "solo"
};
inline constexpr std::string_view send[]{
    "gain", "id", "pre_fader", "sidechain", "target_track_id"
};
inline constexpr std::string_view device[]{
    "algorithm_version", "asset_ids", "id", "kind", "pads", "parameters",
    "seed", "sidechain_pre_fader", "sidechain_track_id"
};
inline constexpr std::string_view samplePad[]{
    "attack_ms", "asset_id", "choke_group", "decay_ms", "end_frame",
    "fade_in_frames", "fade_out_frames", "gain", "id", "key", "loop", "loop_end_frame",
    "loop_start_frame", "output_track_id", "pitch_env_decay_ms", "pitch_env_semitones",
    "release_ms", "root_key", "start_frame", "sustain", "tuning_cents"
};
inline constexpr std::string_view pattern[]{
    "id", "loop_duration", "midi_controls", "name", "notes"
};
inline constexpr std::string_view note[]{
    "cents", "channel", "id", "length", "pitch", "pitch_expression",
    "pressure_expression", "start", "timbre_expression", "velocity"
};
inline constexpr std::string_view clip[]{
    "absolute_duration_frames", "absolute_frame_anchor", "asset_id", "gain",
    "id", "length", "loop", "pattern_id", "playback_mask", "source_end_frame",
    "source_offset", "source_start_frame", "start", "timebase", "track_id", "transpose"
};
inline constexpr std::string_view automation[]{
    "id", "interpolation", "points", "target"
};
inline constexpr std::string_view modulation[]{
    "amount", "bipolar", "id", "mapping", "source_device_id",
    "source_port", "target"
};
inline constexpr std::string_view asset[]{
    "channels", "content_hash", "frames", "id", "media_type", "sample_rate",
    "uri"
};
inline constexpr std::string_view expressionPoint[]{
    "offset", "value"
};
inline constexpr std::string_view midiControlPoint[]{
    "at", "channel", "controller", "id", "kind", "value"
};
inline constexpr std::string_view automationPoint[]{
    "at", "value"
};

constexpr bool contains(std::span<const std::string_view> fields,
                        std::string_view key) noexcept {
    for (const auto field : fields)
        if (field == key) return true;
    return false;
}

} // namespace divisi::detail::wire_fields
