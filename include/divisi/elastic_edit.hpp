#pragma once

#include <divisi/elastic.hpp>
#include <divisi/model.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace divisi {

/// Explicit offline stretch intent. Musical-duration mode preserves the source
/// across each tempo-map segment between startQn and startQn + musicalDuration.
/// Bounded offline processing rejects looped clips; requests always reference
/// the original trimmed PCM, never an earlier baked output.
/// Hard worker caps are 10M source/target frames, 20M intermediate frames, and
/// 64 tempo knots; callers may lower these through `limits`.
enum class ElasticEditMode : std::uint8_t { fixedDuration, durationRatio, musicalDuration };

struct ElasticEditRequest {
    std::string branch;
    std::string expectedHead;
    std::string clipId;
    ElasticEditMode mode{ElasticEditMode::fixedDuration};
    /// Used by fixedDuration; the result always has exactly this many project frames.
    std::uint64_t fixedDurationFrames{};
    /// Used by durationRatio; relative to original source, constrained to [0.5,2].
    double durationRatio{1.0};
    /// Optional musical anchor. If omitted, derive only from the frozen clip's
    /// true start frame; it is never implicitly treated as QN zero.
    std::optional<MusicalTime> startQn;
    /// Positive target span in quarter notes; used by musicalDuration.
    MusicalTime musicalDuration{};
    std::string label{"Bake elastic edit to current tempo"};
    elastic::Options limits{};
};

/// Describes exact absolute endpoints and the tempo-map knot fit. Knot source
/// coordinates are relative to the project-rate, trimmed source buffer; stored
/// sourceStartFrame/sourceEndFrame remain original-file coordinates.
struct ElasticEditPlan {
    ElasticEditMode mode{ElasticEditMode::fixedDuration};
    std::uint32_t sampleRate{};
    std::string sourceAssetId;
    std::string sourceContentHash;
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t sourceProjectFrames{};
    std::uint64_t targetStartFrame{};
    MusicalTime startQn{};
    MusicalTime endQn{};
    /// The exact requested QN duration in musical mode; absent for frame/ratio modes.
    std::optional<MusicalTime> targetQn;
    std::uint64_t targetEndFrame{};
    std::vector<elastic::FrameKnot> knots;
    bool noOp{false};
    bool identity{false};
    bool currentRelativeBake{true};
};

struct ElasticEditError {
    std::string code;
    std::string message;
};

/// Parsed path-free contents of the versioned `divisi.elastic_edit` clip extension.
struct ElasticEditProvenance {
    std::uint32_t schemaVersion{1};
    ElasticEditMode mode{ElasticEditMode::fixedDuration};
    std::string sourceAssetId; // immutable retained source asset used for re-edits/restores
    std::string originalSourceAssetId; // ID originally attached to the source clip
    std::string sourceContentHash;
    std::uint32_t sourceSampleRate{};
    std::uint16_t sourceChannels{};
    std::uint64_t sourceAssetFrames{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t sourceProjectFrames{};
    std::uint64_t targetStartFrame{};
    std::uint64_t targetEndFrame{};
    MusicalTime startQn{};
    MusicalTime endQn{};
    std::optional<MusicalTime> targetQn;
    std::vector<elastic::FrameKnot> knots;
};

/// Parse the versioned, path-free recipe. An absent/unknown recipe fails closed.
[[nodiscard]] std::expected<ElasticEditProvenance, ElasticEditError>
read_elastic_edit_provenance(const Clip& clip);

/// Re-evaluate the persisted rational QN endpoints and interior tempo knots
/// through the same TimelineClock used for preparation.
[[nodiscard]] std::expected<bool, ElasticEditError> elastic_edit_recipe_is_stale(
    const Project& currentProject, const Clip& clip);

/// Pure preflight, useful for showing an exact plan before background rendering.
[[nodiscard]] std::expected<ElasticEditPlan, ElasticEditError> plan_elastic_edit(
    const Project& authorizedSnapshot, const ElasticEditRequest& request);

class PreparedElasticEdit final {
public:
    PreparedElasticEdit(PreparedElasticEdit&&) noexcept;
    PreparedElasticEdit& operator=(PreparedElasticEdit&&) noexcept;
    PreparedElasticEdit(const PreparedElasticEdit&) = delete;
    PreparedElasticEdit& operator=(const PreparedElasticEdit&) = delete;
    ~PreparedElasticEdit();

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool no_op() const noexcept;
    [[nodiscard]] const ElasticEditPlan& plan() const;

private:
    struct Impl;
    explicit PreparedElasticEdit(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend std::expected<PreparedElasticEdit, ElasticEditError> prepare_elastic_edit(
        const Project&, const std::filesystem::path&, const ElasticEditRequest&, std::stop_token);
    friend class Session;
};

using ElasticEditResult = std::expected<PreparedElasticEdit, ElasticEditError>;

/// Renders only from the authorized immutable project snapshot and its managed
/// project root. This routine accepts no source path or processor command; stop
/// requests cancel the bounded offline worker.
[[nodiscard]] ElasticEditResult prepare_elastic_edit(
    const Project& authorizedSnapshot, const std::filesystem::path& managedProjectRoot,
    const ElasticEditRequest& request, std::stop_token stop = {});

struct RestoreElasticEditRequest {
    std::string branch;
    std::string expectedHead;
    std::string clipId;
    std::string label{"Restore original audio source"};
};

} // namespace divisi
