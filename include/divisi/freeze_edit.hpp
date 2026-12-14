#pragma once

#include <divisi/model.hpp>
#include <divisi/session.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>

namespace divisi {

struct TrackFreezeRequest {
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::uint32_t algorithmVersion{1};
    std::uint64_t seed{0xD1A1515EEDULL};
    /// Explicit post-program tail in project-rate frames. No master quiet-threshold
    /// is used to extend or shorten this bound.
    std::uint64_t tailFrames{};
    /// Caller marks an intentionally hard-truncated tail; this is never inferred
    /// from a master-bus level or a quietness threshold.
    bool tailTruncated{false};
};

struct FreezeEditError {
    enum class Code {
        invalidRequest,
        unsupportedTopology,
        missingInput,
        renderFailure,
        cancelled,
        invalidArtifact,
        staleSnapshot,
        permissionDenied,
        staleRevision,
        gestureConflict,
        dependencyConflict,
        repositoryFailure,
    } code{Code::renderFailure};
    std::string message;
};

/// Opaque, single-use result of an offline freeze preparation. The validated
/// private artifact and its snapshot/dependency identity cannot be supplied by
/// generic JSON or forged by constructing this type.
class PreparedTrackFreeze final {
public:
    PreparedTrackFreeze() noexcept = default;
    ~PreparedTrackFreeze();
    PreparedTrackFreeze(PreparedTrackFreeze&&) noexcept;
    PreparedTrackFreeze& operator=(PreparedTrackFreeze&&) noexcept;
    PreparedTrackFreeze(const PreparedTrackFreeze&) = delete;
    PreparedTrackFreeze& operator=(const PreparedTrackFreeze&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept;
    [[nodiscard]] std::string_view branch() const noexcept;
    [[nodiscard]] std::string_view expectedHead() const noexcept;
    [[nodiscard]] std::string_view trackId() const noexcept;
    [[nodiscard]] std::string_view dependencyHash() const noexcept;
    [[nodiscard]] std::uint32_t sampleRate() const noexcept;
    [[nodiscard]] std::uint64_t programEndFrame() const noexcept;
    [[nodiscard]] std::uint64_t audibleTailFrames() const noexcept;
    [[nodiscard]] bool tailTruncated() const noexcept;

private:
    struct Impl;
    explicit PreparedTrackFreeze(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    friend std::expected<PreparedTrackFreeze, FreezeEditError> prepare_track_freeze(
        const Project&, const std::filesystem::path&, const TrackFreezeRequest&,
        std::stop_token);
    friend class Session;
};

/// Render the real project-rate pre-fader tap from frame zero through all
/// contributing arrangement material and a fixed explicit tail. Reference-only
/// inputs are rejected by the dependency check and excluded by the non-reference
/// audio projection; unrelated reference assets are never decoded. This function
/// is suitable for a worker thread and never calls Session, Qt, or a device.
/// `managedRoot` is used only to verify/decode eligible managed inputs and to
/// create a private, disposable staging directory below that root.
[[nodiscard]] std::expected<PreparedTrackFreeze, FreezeEditError>
prepare_track_freeze(const Project& snapshot,
                     const std::filesystem::path& managedRoot,
                     const TrackFreezeRequest& request,
                     std::stop_token stop = {});

} // namespace divisi
