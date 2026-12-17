#include <divisi/catalog.hpp>

#include <divisi/effects.hpp>
#include <divisi/modular.hpp>
#include <divisi/model.hpp>

#include <divisi/sampler.hpp>
#include <divisi/synth.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace divisi {
namespace {

DeviceRole roleFor(std::string_view kind) noexcept {
    if (kind == "envelope" || kind == "lfo" || kind == "macro") return DeviceRole::modulator;
    if (kind == "synth" || kind == "sampler" || kind == "drums" || kind == "modular") return DeviceRole::instrument;
    return DeviceRole::effect;
}

std::vector<DeviceSpec> makeDevices() {
    std::vector<DeviceSpec> result;
    const auto effects = effect_catalog();
    result.reserve(4 + effects.size());
    result.push_back({"synth", "Polyphonic Synth", DeviceRole::instrument});
    result.push_back({"sampler", "Sampler", DeviceRole::instrument});
    result.push_back({"drums", "Drum Rack", DeviceRole::instrument});
    result.push_back({"modular", "Modular", DeviceRole::instrument});
    for (const auto& effect : effects)
        result.push_back({effect.deviceKind, effect.name, roleFor(effect.deviceKind)});
    std::sort(result.begin(), result.end(), [](const DeviceSpec& a, const DeviceSpec& b) {
        return a.kind < b.kind;
    });
    result.erase(std::unique(result.begin(), result.end(), [](const DeviceSpec& a, const DeviceSpec& b) {
        return a.kind == b.kind;
    }), result.end());
    return result;
}

const std::vector<DeviceSpec>& devicesStorage() {
    static const std::vector<DeviceSpec> devices = makeDevices();
    return devices;
}

const EffectDescriptor* effectDescriptor(std::string_view deviceKind) noexcept {
    for (const auto& effect : effect_catalog()) if (effect.deviceKind == deviceKind) return &effect;
    return nullptr;
}

std::vector<CatalogModulationSource> makeModulationSources() {
    std::vector<CatalogModulationSource> result;
    for (const auto& source : synth_modulation_source_specs()) {
        if (source.scope != SynthModScope::global) continue;
        result.push_back({"synth", source.key, source.name, source.unit,
                          static_cast<std::uint32_t>(source.id), source.min, source.max});
    }
    const auto effects = effect_catalog();
    for (const auto& source : modulation_source_catalog()) {
        const auto effect = std::find_if(effects.begin(), effects.end(), [&](const EffectDescriptor& item) {
            return item.kind == source.kind;
        });
        if (effect == effects.end()) continue;
        result.push_back({effect->deviceKind, source.key, source.name, source.unit,
                          static_cast<std::uint32_t>(source.id), source.min, source.max});
    }
    std::sort(result.begin(), result.end(), [](const CatalogModulationSource& a, const CatalogModulationSource& b) {
        if (a.deviceKind != b.deviceKind) return a.deviceKind < b.deviceKind;
        return a.key < b.key;
    });
    result.erase(std::unique(result.begin(), result.end(), [](const CatalogModulationSource& a, const CatalogModulationSource& b) {
        return a.deviceKind == b.deviceKind && a.key == b.key;
    }), result.end());
    return result;
}

const std::vector<CatalogModulationSource>& modulationSourcesStorage() {
    static const std::vector<CatalogModulationSource> sources = makeModulationSources();
    return sources;
}

} // namespace

std::span<const DeviceSpec> catalog_devices() {
    const auto& values = devicesStorage();
    return {values.data(), values.size()};
}

const DeviceSpec* catalog_device(std::string_view kind) {
    const auto& values = devicesStorage();
    const auto found = std::lower_bound(values.begin(), values.end(), kind,
        [](const DeviceSpec& item, std::string_view name) { return item.kind < name; });
    return found != values.end() && found->kind == kind ? &*found : nullptr;
}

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
    if (const auto* descriptor = effectDescriptor(kind)) return effect_parameters(descriptor->kind);
    return {};
}

const ParamSpec* catalog_parameter(std::string_view kind, std::string_view key) noexcept {
    for (const auto& spec : catalog_parameters(kind)) if (spec.key == key) return &spec;
    return nullptr;
}

bool catalog_parameter_value_valid(const ParamSpec& spec, double value) noexcept {
    return std::isfinite(value) && value >= spec.min && value <= spec.max &&
           (spec.valueType == ParamValueType::continuous || std::floor(value) == value);
}

std::vector<CatalogAutomationIssue> validate_catalog_automation(const Project& project) {
    std::vector<CatalogAutomationIssue> issues;
    for (std::size_t laneIndex = 0; laneIndex < project.automation.size(); ++laneIndex) {
        const Automation& lane = project.automation[laneIndex];
        const auto device = std::find_if(project.devices.begin(), project.devices.end(),
            [&](const Device& item) { return item.id == lane.target.deviceId; });
        if (device == project.devices.end() || !catalog_device(device->kind)) continue;

        const std::string address = lane.target.deviceId + "/" + lane.target.key;
        const std::string targetPath = "automation[" + std::to_string(laneIndex) + "].target";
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
    if (kind == "synth") return synth_parameter_key(static_cast<SynthParameter>(runtimeId));
    if (kind == "sampler" || kind == "drums")
        return sampler_parameter_key(static_cast<SamplerParameter>(runtimeId));
    const auto* descriptor = effectDescriptor(kind);
    if (!descriptor) return {};
    const auto key = parameter_key(static_cast<ParameterId>(runtimeId));
    return catalog_parameter(kind, key) ? key : std::string_view{};
}

std::span<const CatalogModulationSource> catalog_modulation_sources() {
    const auto& values = modulationSourcesStorage();
    return {values.data(), values.size()};
}

std::span<const CatalogModulationSource> catalog_modulation_sources(std::string_view deviceKind) {
    const auto& values = modulationSourcesStorage();
    const auto first = std::lower_bound(values.begin(), values.end(), deviceKind,
        [](const CatalogModulationSource& item, std::string_view name) { return item.deviceKind < name; });
    const auto last = std::upper_bound(first, values.end(), deviceKind,
        [](std::string_view name, const CatalogModulationSource& item) { return name < item.deviceKind; });
    return {first == values.end() ? nullptr : &*first, static_cast<std::size_t>(last - first)};
}

const CatalogModulationSource* catalog_modulation_source(std::string_view deviceKind,
                                                          std::string_view key) {
    const auto sources = catalog_modulation_sources(deviceKind);
    const auto found = std::find_if(sources.begin(), sources.end(), [key](const CatalogModulationSource& item) {
        return item.key == key;
    });
    return found == sources.end() ? nullptr : &*found;
}

bool catalog_modulation_source_id(std::string_view deviceKind, std::string_view key,
                                 std::uint32_t& runtimeId) {
    const auto* source = catalog_modulation_source(deviceKind, key);
    if (!source) return false;
    runtimeId = source->runtimeId;
    return true;
}

std::string_view catalog_modulation_source_key(std::string_view deviceKind,
                                                std::uint32_t runtimeId) {
    const auto sources = catalog_modulation_sources(deviceKind);
    const auto found = std::find_if(sources.begin(), sources.end(), [runtimeId](const CatalogModulationSource& item) {
        return item.runtimeId == runtimeId;
    });
    return found == sources.end() ? std::string_view{} : found->key;
}
bool mastering_parameter_binding(std::uint32_t runtimeId,
                                 MasteringParameterBinding& binding) noexcept {
    const auto bind = [&](MasteringParameterField field, std::uint8_t band = 0) {
        binding = {field, band};
        return true;
    };
    switch (runtimeId) {
    case static_cast<std::uint32_t>(ParameterId::mastering_threshold_dbfs): return bind(MasteringParameterField::thresholdDbfs);
    case static_cast<std::uint32_t>(ParameterId::mastering_ratio): return bind(MasteringParameterField::ratio);
    case static_cast<std::uint32_t>(ParameterId::mastering_attack_ms): return bind(MasteringParameterField::attackMs);
    case static_cast<std::uint32_t>(ParameterId::mastering_release_ms): return bind(MasteringParameterField::releaseMs);
    case static_cast<std::uint32_t>(ParameterId::mastering_maximum_reduction_db): return bind(MasteringParameterField::maximumReductionDb);
    case static_cast<std::uint32_t>(ParameterId::mastering_width): return bind(MasteringParameterField::width);
    case static_cast<std::uint32_t>(ParameterId::mastering_low_mono_hz): return bind(MasteringParameterField::lowMonoHz);
    case static_cast<std::uint32_t>(ParameterId::mastering_low_mono_amount): return bind(MasteringParameterField::lowMonoAmount);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_enabled): return bind(MasteringParameterField::bandEnabled, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_center_hz): return bind(MasteringParameterField::bandCenterHz, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_gain_db): return bind(MasteringParameterField::bandGainDb, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_q): return bind(MasteringParameterField::bandQ, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_threshold_dbfs): return bind(MasteringParameterField::bandThresholdDbfs, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band1_dynamic_range_db): return bind(MasteringParameterField::bandDynamicRangeDb, 0);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_enabled): return bind(MasteringParameterField::bandEnabled, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_center_hz): return bind(MasteringParameterField::bandCenterHz, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_gain_db): return bind(MasteringParameterField::bandGainDb, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_q): return bind(MasteringParameterField::bandQ, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_threshold_dbfs): return bind(MasteringParameterField::bandThresholdDbfs, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band2_dynamic_range_db): return bind(MasteringParameterField::bandDynamicRangeDb, 1);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_enabled): return bind(MasteringParameterField::bandEnabled, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_center_hz): return bind(MasteringParameterField::bandCenterHz, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_gain_db): return bind(MasteringParameterField::bandGainDb, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_q): return bind(MasteringParameterField::bandQ, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_threshold_dbfs): return bind(MasteringParameterField::bandThresholdDbfs, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_band3_dynamic_range_db): return bind(MasteringParameterField::bandDynamicRangeDb, 2);
    case static_cast<std::uint32_t>(ParameterId::mastering_bypass): return bind(MasteringParameterField::bypass);
    default: return false;
    }
}

nlohmann::json modularNodeCatalog() {
    using namespace modular;
    const std::array<std::pair<NodeKind, std::string_view>, 6> kinds{{
        {NodeKind::oscillator, "oscillator"}, {NodeKind::envelope, "envelope"},
        {NodeKind::filter, "filter"}, {NodeKind::mixer, "mixer"},
        {NodeKind::vca, "vca"}, {NodeKind::output, "output"},
    }};
    const auto displayName = [](NodeKind kind) -> std::string_view {
        switch (kind) {
        case NodeKind::oscillator: return "Oscillator";
        case NodeKind::envelope: return "Envelope";
        case NodeKind::filter: return "Filter";
        case NodeKind::mixer: return "Mixer";
        case NodeKind::vca: return "VCA";
        case NodeKind::output: return "Output";
        }
        return {};
    };
    const auto portType = [](PortType type) -> std::string_view {
        return type == PortType::audio ? "audio" : "control";
    };
    nlohmann::json result = nlohmann::json::object();
    for (const auto& [kind, key] : kinds) {
        nlohmann::json inputs = nlohmann::json::array();
        nlohmann::json outputs = nlohmann::json::array();
        for (std::uint16_t index = 0; index <= std::numeric_limits<std::uint8_t>::max(); ++index) {
            PortDescriptor descriptor{};
            if (port_descriptor(kind, PortDirection::input, static_cast<std::uint8_t>(index), descriptor)) {
                inputs.push_back({{"index", index}, {"name", std::string(descriptor.name)},
                                  {"type", std::string(portType(descriptor.type))}, {"required", descriptor.required}});
            }
            if (port_descriptor(kind, PortDirection::output, static_cast<std::uint8_t>(index), descriptor)) {
                outputs.push_back({{"index", index}, {"name", std::string(descriptor.name)},
                                   {"type", std::string(portType(descriptor.type))}});
            }
        }
        nlohmann::json parameters = nlohmann::json::array();
        for (const auto& spec : parameter_specs(kind)) {
            parameters.push_back({{"key", std::string(spec.key)}, {"name", std::string(spec.key)},
                                  {"unit", std::string(spec.unit)}, {"min", spec.minimum},
                                  {"max", spec.maximum}, {"defaultValue", spec.defaultValue}});
        }
        result[std::string(key)] = {{"name", std::string(displayName(kind))},
                                    {"inputs", std::move(inputs)}, {"outputs", std::move(outputs)},
                                    {"parameters", std::move(parameters)}};
    }
    return result;
}

} // namespace divisi
