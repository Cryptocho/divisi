#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

struct Project;

/// Inert, project-supplied metadata only. These values never authorize loading,
/// locating, or executing a module or state blob.
struct ExternalParameterDescriptor {
    std::string key;
    std::string name;
    double minimum{0.0};
    double maximum{1.0};
    double defaultValue{0.0};
    std::string unit;
    bool automatable{false};
    bool operator==(const ExternalParameterDescriptor&) const = default;
};

enum class ExternalDeviceRole { instrument, effect };
enum class ExternalFallbackPolicy { refuse, frozenOnly };

/// A bounded identity snapshot for an unavailable external device. Fingerprints
/// are SHA-256; class/version/format are labels, never paths or load commands.
struct ExternalBinding {
    std::string format;
    std::string classId;
    std::string version;
    std::string moduleFingerprint;
    ExternalDeviceRole role{ExternalDeviceRole::effect};
    std::vector<ExternalParameterDescriptor> parameters;
    std::optional<std::string> stateHash;
    std::uint32_t latencyFrames{0};
    ExternalFallbackPolicy fallbackPolicy{ExternalFallbackPolicy::refuse};
    bool operator==(const ExternalBinding&) const = default;
};

inline constexpr std::size_t maxExternalParameterDescriptors = 256;
inline constexpr std::uint32_t maxExternalLatencyFrames = 7'680'000;

/// Throws std::invalid_argument when any field is outside the bounded inert
/// metadata contract. No filesystem, process, module, or blob access occurs.
void validateExternalBinding(const ExternalBinding& binding);

/// Stable explicit JSON projection used by both the project codec and freeze
/// identity. Descriptor ordering is canonicalized by stable key.
[[nodiscard]] nlohmann::json externalBindingToJson(const ExternalBinding& binding);
[[nodiscard]] ExternalBinding externalBindingFromJson(const nlohmann::json& value);

struct ExternalDeviceImpact {
    std::string deviceId;
    std::vector<std::string> trackIds;
    /// Track IDs with a current PRE-fader dependency digest and matching
    /// in-project stereo PCM metadata; bytes are not checked.
    std::vector<std::string> currentFreezeBindingTrackIds;
    /// Subset whose current binding is also permitted by every affected
    /// external device's frozenOnly policy. This is not consent or byte verification.
    std::vector<std::string> currentFrozenTrackIds;
    bool unresolved{true};
};

struct ExternalTrackImpact {
    std::string trackId;
    std::vector<std::string> externalDeviceIds;
    std::string freezeAssetId;
    /// Integrity status, independent of device fallback policy and PCM byte checks.
    bool freezeBindingCurrent{false};
    /// Requires a current binding and frozenOnly policy on every affected device;
    /// still requires per-operation user approval and media-layer byte verification.
    bool currentFreezeEligible{false};
    std::string freezeReason;
};

struct ExternalDependencyInspection {
    std::vector<ExternalDeviceImpact> devices;
    std::vector<ExternalTrackImpact> tracks;
    [[nodiscard]] bool hasUnresolvedDevices() const noexcept { return !devices.empty(); }
};

struct ExternalDependencyIds {
    std::vector<std::string> deviceIds;
    std::vector<std::string> trackIds;
    [[nodiscard]] bool empty() const noexcept {
        return deviceIds.empty() && trackIds.empty();
    }
};

struct ExternalDependencyDiagnostic {
    bool unresolved{false};
    ExternalDependencyIds affected;
};

/// Lists every external instance and directly affected track. All instances
/// remain unresolved without an installed backend; a current freeze is a
/// separate eligibility signal, never proof that PCM bytes are available.
[[nodiscard]] ExternalDependencyInspection inspectExternalDependencies(const Project& project);

/// Finds external devices/tracks removed or detached by a candidate change.
[[nodiscard]] ExternalDependencyIds inspectDestructiveExternalDependencyChanges(
    const Project& before, const Project& after);

/// Classifies known external-device diagnostics and maps quoted object/asset IDs
/// to only the external dependencies they name.
[[nodiscard]] ExternalDependencyDiagnostic inspectExternalDependencyDiagnostic(
    const Project& project, std::string_view diagnostic);
[[nodiscard]] ExternalDependencyDiagnostic inspectExternalDependencyDiagnostic(
    const ExternalDependencyInspection& inspection, std::string_view diagnostic);

} // namespace divisi
