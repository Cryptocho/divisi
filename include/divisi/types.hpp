#pragma once

#include <string>

namespace divisi {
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
