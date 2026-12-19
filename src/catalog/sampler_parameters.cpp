#include <divisi/sampler.hpp>

#include <array>
#include <cstddef>

namespace divisi {
std::span<const ParamSpec> samplerParameterSpecs() noexcept {
    static const std::array<ParamSpec, 2> specs{{
        {"level", "Level", "linear", 0.0, 4.0, 1.0, true, false, false,
         ParamMapping::linear, ParamValueType::continuous, 5.0},
        {"velocity_sensitivity", "Velocity sensitivity", "linear", 0.0, 2.0, 1.0,
         true, false, false, ParamMapping::linear, ParamValueType::continuous, 0.0},
    }};
    return specs;
}

bool sampler_parameter_id(std::string_view key, SamplerParameter& parameterId) noexcept {
    const auto specs = samplerParameterSpecs();
    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (specs[i].key == key) {
            parameterId = static_cast<SamplerParameter>(i);
            return true;
        }
    }
    return false;
}

std::string_view sampler_parameter_key(SamplerParameter parameterId) noexcept {
    const auto index = static_cast<std::size_t>(parameterId);
    const auto specs = samplerParameterSpecs();
    return index < specs.size() ? std::string_view(specs[index].key) : std::string_view{};
}
} // namespace divisi
