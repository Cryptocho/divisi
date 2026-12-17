#pragma once

#include <divisi/types.hpp>

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

struct Project;

enum class DeviceRole : std::uint8_t { instrument, effect, modulator };

struct CatalogAutomationIssue {
    std::string path;
    std::string code;
    std::string message;
};

/// Stable public device kind and display metadata. IDs are schema values, not UI labels.
struct DeviceSpec {
    std::string_view kind;
    std::string_view name;
    DeviceRole role{DeviceRole::effect};
};

/// Global kind-local modulation output metadata. Per-note synth sources are
/// internal feed-forward routes and are deliberately not graph source ports.
struct CatalogModulationSource {
    std::string_view deviceKind;
    std::string_view key;
    std::string_view name;
    std::string_view unit;
    std::uint32_t runtimeId{};
    double min{};
    double max{1.0};
};

/// Static metadata from all built-in device modules; no engine/session dependency.
[[nodiscard]] std::span<const DeviceSpec> catalog_devices();
[[nodiscard]] const DeviceSpec* catalog_device(std::string_view kind);
[[nodiscard]] std::span<const ParamSpec> catalog_parameters(std::string_view kind) noexcept;
/// Returns nullptr for unsupported device kinds or unknown parameter keys.
[[nodiscard]] const ParamSpec* catalog_parameter(std::string_view kind,
                                                  std::string_view key) noexcept;
/// Enforces the stable catalog's numeric domain, including integer-valued
/// discrete and toggle controls.
[[nodiscard]] bool catalog_parameter_value_valid(const ParamSpec& spec,
                                                  double value) noexcept;
/// Validate built-in automation targets and values. Non-catalog devices (such
/// as external placeholders) remain the responsibility of their own layer.
[[nodiscard]] std::vector<CatalogAutomationIssue>
validate_catalog_automation(const Project& project);
/// Resolve a kind-local numeric handle for realtime consumers; never hashes strings.
[[nodiscard]] bool catalog_parameter_id(std::string_view kind, std::string_view key,
                                         std::uint32_t& runtimeId) noexcept;
[[nodiscard]] std::string_view catalog_parameter_key(std::string_view kind,
                                                       std::uint32_t runtimeId) noexcept;

/// Source metadata is gathered from DSP modules and includes only global ports.
/// These control-thread views remain valid for process life.
[[nodiscard]] std::span<const CatalogModulationSource> catalog_modulation_sources();
[[nodiscard]] std::span<const CatalogModulationSource>
catalog_modulation_sources(std::string_view deviceKind);
[[nodiscard]] const CatalogModulationSource* catalog_modulation_source(
    std::string_view deviceKind, std::string_view key);
[[nodiscard]] bool catalog_modulation_source_id(std::string_view deviceKind,
                                                 std::string_view key,
                                                 std::uint32_t& runtimeId);
[[nodiscard]] std::string_view catalog_modulation_source_key(
    std::string_view deviceKind, std::uint32_t runtimeId);
/// Stable ID for the modular instrument's ordinary output-level parameter.
enum class ModularParameterId : std::uint32_t { level = 0x1001 };

enum class MasteringParameterField : std::uint8_t {
    thresholdDbfs,
    ratio,
    attackMs,
    releaseMs,
    maximumReductionDb,
    width,
    lowMonoHz,
    lowMonoAmount,
    bandEnabled,
    bandCenterHz,
    bandGainDb,
    bandQ,
    bandThresholdDbfs,
    bandDynamicRangeDb,
    bypass,
};

/// Kind-local runtime parameter ID mapped to a typed MasteringSettings member.
/// `band` is 0..2 for band fields and zero for scalar fields.
struct MasteringParameterBinding {
    MasteringParameterField field{MasteringParameterField::thresholdDbfs};
    std::uint8_t band{};
};

[[nodiscard]] bool mastering_parameter_binding(
    std::uint32_t runtimeId, MasteringParameterBinding& binding) noexcept;

/// Node-level catalog projection used by the Studio UI. Metadata is sourced
/// from modular::port_descriptor and modular::parameter_specs.
[[nodiscard]] nlohmann::json modularNodeCatalog();

/// Parent control used by legacy sparse synth snapshots when a new child
/// oscillator-2 key is absent. Only apply to synth parameter lookups.
[[nodiscard]] inline constexpr std::string_view
legacy_synth_parent_key(std::string_view key) noexcept {
    if (key == "osc2_unison") return "unison";
    if (key == "osc2_detune_cents") return "detune_cents";
    if (key == "osc2_stereo_width") return "stereo_width";
    return {};
}
} // namespace divisi
