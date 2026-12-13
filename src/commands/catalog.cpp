#include <divisi/catalog.hpp>

#include <divisi/effects.hpp>
#include <divisi/sampler.hpp>
#include <divisi/synth.hpp>

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

namespace divisi {
namespace {

DeviceRole roleFor(std::string_view kind) noexcept {
    if (kind == "envelope" || kind == "lfo" || kind == "macro") return DeviceRole::modulator;
    if (kind == "synth" || kind == "sampler" || kind == "drums") return DeviceRole::instrument;
    return DeviceRole::effect;
}

std::vector<DeviceSpec> makeDevices() {
    std::vector<DeviceSpec> result;
    result.reserve(3 + effect_catalog().size());
    result.push_back({"synth", "Polyphonic Synth", DeviceRole::instrument});
    result.push_back({"sampler", "Sampler", DeviceRole::instrument});
    result.push_back({"drums", "Drum Rack", DeviceRole::instrument});
    for (const auto& effect : effect_catalog())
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
    if (const auto* descriptor = effectDescriptor(kind)) return effect_parameters(descriptor->kind);
    return {};
}

const ParamSpec* catalog_parameter(std::string_view kind, std::string_view key) noexcept {
    for (const auto& spec : catalog_parameters(kind)) if (spec.key == key) return &spec;
    return nullptr;
}

bool catalog_parameter_id(std::string_view kind, std::string_view key,
                          std::uint32_t& runtimeId) noexcept {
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

} // namespace divisi
