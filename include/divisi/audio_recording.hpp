#pragma once

#include <divisi/audio_take.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace divisi {

/// Path-free projection of a take available for explicit Studio recovery.
struct AudioTakeSummary {
    std::string takeId;
    std::string projectId;
    std::string sessionIdentity;
    std::string branch;
    std::string expectedHead;
    std::uint64_t sessionEpoch{};
    AudioTakeMode mode{AudioTakeMode::record};
    AudioTakeRange requestedRange{};
    AudioTakeRange actualRange{};
    AudioTakeState state{AudioTakeState::idle};
    AudioTakeReason reason{AudioTakeReason::none};
    std::uint32_t sampleRate{};
    std::uint64_t capturedFrames{};
    std::uint64_t droppedFrames{};
    bool partial{false};
    bool recovered{false};
    std::vector<AudioTakeRoute> routes;
    std::vector<AudioTakeGap> gaps;
    bool unknownResidual{false};
    std::optional<std::uint64_t> residualFromFrame;
};

/// Sanitized warning for an unavailable private take entry. No path is exposed.
struct AudioTakeDiagnostic {
    std::optional<std::string> takeId;
    std::string message;
};

struct AudioTakeListResult {
    bool ok{false};
    std::string code;
    std::string message;
    std::vector<AudioTakeSummary> takes;
    std::vector<AudioTakeDiagnostic> diagnostics;
};

/// Full caller-supplied identity for a destructive discard; stale views fail closed.
struct AudioTakeDiscard {
    std::string takeId;
    std::string projectId;
    std::string sessionIdentity;
    std::uint64_t sessionEpoch{};
    std::string branch;
    /// Fresh current branch HEAD confirmed immediately before local discard.
    std::string expectedHead;
    /// Original capture base from the pending row. Empty preserves the prior
    /// API meaning that the original base is the same as expectedHead.
    std::string takeBaseRevision;
};

/// Explicit trusted-user acceptance of a recovered or incomplete recording.
struct AudioTakeAcceptance {
    std::string takeId;
    std::string projectId;
    std::string sessionIdentity;
    std::uint64_t sessionEpoch{};
    std::string branch;
    std::string expectedHead;
    bool acceptPartial{false};
    bool acceptRecovered{false};
};

/// Pure pre-arm placement check. Returns no value when the request can be
/// represented; otherwise returns an actionable error. It opens no devices,
/// touches no storage, and validates the explicit start/end project-frame
/// window without shifting it by placementDelayFrames; runtime anchors retain
/// the request's separately confirmed compensation.
[[nodiscard]] std::optional<std::string> validate_audio_take_placement(
    const Project& project, const AudioTakeRequest& request);

} // namespace divisi
