#include <divisi/catalog.hpp>

#include <divisi/effects.hpp>
#include <divisi/model.hpp>
#include <divisi/sampler.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {
namespace {

const EffectDescriptor* effectDescriptor(std::string_view deviceKind) noexcept {
    for (const auto& effect : effect_catalog())
        if (effect.deviceKind == deviceKind) return &effect;
    return nullptr;
}

} // namespace

std::span<const ParamSpec> catalog_parameters(std::string_view kind) noexcept {
    if (kind == "synth") return synthParameterSpecs();
    if (kind == "sampler" || kind == "drums") return samplerParameterSpecs();
    if (kind == "modular") {
        static const std::array<ParamSpec, 1> parameters{{
            {"level", "Level", "ratio", 0.0, 2.0, 1.0, true, false, false,
             ParamMapping::linear, ParamValueType::continuous, 0.0},
        }};
        return parameters;
    }
    if (const auto* descriptor = effectDescriptor(kind))
        return effect_parameters(descriptor->kind);
    return {};
}

const ParamSpec* catalog_parameter(std::string_view kind,
                                   std::string_view key) noexcept {
    for (const auto& spec : catalog_parameters(kind))
        if (spec.key == key) return &spec;
    return nullptr;
}

bool catalog_parameter_value_valid(const ParamSpec& spec, double value) noexcept {
    return std::isfinite(value) && value >= spec.min && value <= spec.max &&
           (spec.valueType == ParamValueType::continuous || std::floor(value) == value);
}

std::vector<CatalogAutomationIssue> validate_catalog_automation(
    const Project& project) {
    std::vector<CatalogAutomationIssue> issues;
    for (std::size_t laneIndex = 0; laneIndex < project.automation.size(); ++laneIndex) {
        const Automation& lane = project.automation[laneIndex];
        const auto device = std::find_if(project.devices.begin(), project.devices.end(),
            [&](const Device& item) { return item.id == lane.target.deviceId; });
        if (device == project.devices.end() || device->kind == "external" ||
            catalog_parameters(device->kind).empty()) {
            continue;
        }

        const std::string address = lane.target.deviceId + "/" + lane.target.key;
        const std::string targetPath =
            "automation[" + std::to_string(laneIndex) + "].target";
        const ParamSpec* spec = catalog_parameter(device->kind, lane.target.key);
        if (!spec) {
            issues.push_back({targetPath, "capability_missing",
                              "automation targets unknown parameter " + address});
            continue;
        }
        if (spec->readOnly) {
            issues.push_back({targetPath, "not_automatable",
                              "automation targets read-only parameter " + address});
            continue;
        }
        if (!spec->automatable) {
            issues.push_back({targetPath, "not_automatable",
                              "automation targets non-automatable parameter " + address});
            continue;
        }
        for (std::size_t pointIndex = 0; pointIndex < lane.points.size(); ++pointIndex) {
            const double value = lane.points[pointIndex].value;
            if (!std::isfinite(value)) continue; // structural validation reports this
            if (catalog_parameter_value_valid(*spec, value)) continue;
            const bool nonIntegerDiscrete =
                spec->valueType != ParamValueType::continuous && std::floor(value) != value;
            issues.push_back({
                "automation[" + std::to_string(laneIndex) + "].points[" +
                    std::to_string(pointIndex) + "].value",
                "out_of_range",
                nonIntegerDiscrete
                    ? "automation discrete value must be an integer for " + address
                    : "automation value out of range for " + address});
        }
    }
    return issues;
}

bool catalog_parameter_id(std::string_view kind, std::string_view key,
                          std::uint32_t& runtimeId) noexcept {
    if (kind == "modular") {
        if (key != "level") return false;
        runtimeId = static_cast<std::uint32_t>(ModularParameterId::level);
        return true;
    }
    if (kind == "synth") {
        SynthParameter id{};
        if (!synth_parameter_id(key, id)) return false;
        runtimeId = static_cast<std::uint32_t>(id);
        return true;
    }
    if (kind == "sampler" || kind == "drums") {
        SamplerParameter id{};
        if (!sampler_parameter_id(key, id)) return false;
        runtimeId = static_cast<std::uint32_t>(id);
        return true;
    }
    const auto* descriptor = effectDescriptor(kind);
    if (!descriptor) return false;
    ParameterId id{};
    if (!parameter_id(descriptor->kind, key, id)) return false;
    runtimeId = static_cast<std::uint32_t>(id);
    return true;
}

std::string_view catalog_parameter_key(std::string_view kind,
                                       std::uint32_t runtimeId) noexcept {
    if (kind == "modular") {
        return runtimeId == static_cast<std::uint32_t>(ModularParameterId::level)
            ? std::string_view{"level"} : std::string_view{};
    }
    if (kind == "synth")
        return synth_parameter_key(static_cast<SynthParameter>(runtimeId));
    if (kind == "sampler" || kind == "drums")
        return sampler_parameter_key(static_cast<SamplerParameter>(runtimeId));
    const auto* descriptor = effectDescriptor(kind);
    if (!descriptor) return {};
    const auto key = parameter_key(static_cast<ParameterId>(runtimeId));
    return catalog_parameter(kind, key) ? key : std::string_view{};
}

} // namespace divisi
