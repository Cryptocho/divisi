#pragma once

#include <divisi/model.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

/// Control-thread, non-real-time result for the reverse dependency closure of a
/// track's pre-fader audio tap. sourceTrackIds includes the selected track.
/// Shared sampler/drum pad state and cross-track modulation edges are included;
/// blocked addresses cover catalog controls even when their defaults are implicit.
struct FreezeDependencyClosure {
    bool supported{false};
    std::vector<Id> sourceTrackIds;
    std::vector<ParameterAddress> blockedLiveParameterAddresses;
    std::string failureReason;
    std::vector<Id> failureIds;
};

/// Deterministic inputs needed to render and bind a pre-fader freeze. The digest
/// is lowercase SHA-256 over normalized signal-affecting project values; source
/// revision and asset paths are intentionally not part of it.
struct FreezeCandidateInputs {
    FreezeDependencyClosure closure;
    std::string dependencyHash;
};

/// Rebuild the dependency closure for targetTrackId. This performs no file I/O
/// and is not safe to call from a real-time audio callback.
[[nodiscard]] FreezeDependencyClosure deriveFreezeDependencyClosure(
    const Project& project, std::string_view targetTrackId);

/// Compute normalized pre-fader source inputs using the caller's actual render
/// algorithm version and seed (for example, the seed selected in EngineConfig).
/// New bindings use the default current dependency schema; pass legacy schema 1
/// only when validating an already-persisted version-1 binding.
/// Unsupported or incomplete topologies return a reason and relevant IDs rather
/// than producing a misleading digest. This performs no file I/O.
[[nodiscard]] FreezeCandidateInputs computeFreezeCandidateInputs(
    const Project& project, std::string_view targetTrackId,
    std::uint32_t algorithmVersion, std::uint64_t renderSeed,
    std::uint32_t dependencySchemaVersion = currentTrackFreezeSchemaVersion);

struct FreezeBindingStatus {
    bool current{false};
    std::string reason;
    std::vector<Id> sourceTrackIds;
    std::vector<ParameterAddress> blockedLiveParameterAddresses;
    std::vector<Id> failureIds;
};

/// Check a binding already attached to the selected track. Validates its
/// dependency digest and in-project asset metadata, but cannot inspect managed
/// asset bytes; the media/repository layer must verify the PCM content hash.
[[nodiscard]] FreezeBindingStatus checkFreezeBinding(
    const Project& project, std::string_view targetTrackId,
    const TrackFreeze& binding);

/// Convenience overload; reports a missing-binding failure when the selected
/// track has no preFaderFreeze value.
[[nodiscard]] FreezeBindingStatus checkFreezeBinding(
    const Project& project, std::string_view targetTrackId);

/// Cheap pure control-thread query for render paths that need original graph
/// state rather than a cached frozen asset. This is only a policy hint: callers
/// still validate the binding/asset in Engine/media code. A source-only render,
/// carry/restart, or explicit probe can force the original source path.
[[nodiscard]] bool requiresOriginalFreezeSources(
    const Project& project, std::uint32_t rate, std::uint64_t renderSeed,
    std::optional<std::uint64_t> exclusiveEnd,
    bool forceOriginalForFrozen = false) noexcept;

} // namespace divisi
