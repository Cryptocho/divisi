#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace divisi {
/// MIDI input source slots reserved by the live runtime. Direct Engine callers
/// may use the sentinel to target all sources of a performance class.
inline constexpr std::uint8_t kMidiSourceSlotCount = 64;
inline constexpr std::uint8_t kUnspecifiedMidiSourceSlot = 0xffU;

[[nodiscard]] constexpr std::size_t midiSourceIndex(std::uint8_t sourceSlot) noexcept {
    return sourceSlot < kMidiSourceSlotCount ? sourceSlot : kMidiSourceSlotCount;
}

/// Interleaved logical stereo value used by DSP nodes.
struct Stereo {
    float l{};
    float r{};
};


/// How normalized controls are interpreted by device adapters.
enum class ParamMapping { linear, logarithmic, exponential };

/// Physical value domain exposed to editors and automation.
enum class ParamValueType { continuous, discrete, toggle };

/// Stable, physical-unit description of a device parameter.
struct ParamSpec {
    std::string key;
    std::string name;
    std::string unit;
    double min{};
    double max{1.0};
    double defaultValue{};
    bool automatable{true};
    bool requiresRebuild{false};
    bool readOnly{false};
    ParamMapping mapping{ParamMapping::linear};
    ParamValueType valueType{ParamValueType::continuous};
    double smoothingMs{0.0};
};

} // namespace divisi
