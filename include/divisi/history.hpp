#pragma once

#include <divisi/model.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace divisi::history {

/// Entity and field names in selectors are stable protocol values (snake_case
/// entity names; model JSON field names for fields), never array positions.
enum class ChangeEntity {
    project,
    tempoPoint,
    timeSignaturePoint,
    output,
    track,
    send,
    device,
    pattern,
    note,
    clip,
    automation,
    modulation,
    asset,
    pad,
};
/// Machine-readable address for a logical change. `id` is the stable object ID
/// (or canonical rational time for tempo/signature points); `parentId` scopes
/// nested objects such as notes, sends, and device-owned pads. `key` addresses
/// map/curve entries. Pad and asset-binding orders use the stable-ID fields
/// `pads/order` and `asset_ids/order`; neither order is identified by an index.
/// Automation point changes carry their affected half-open interval so clients
/// can select and display interval conflicts without relying on array indices.
struct ChangeSelector {
    ChangeEntity entity{ChangeEntity::project};
    std::string id;
    std::string field{"$entity"};
    std::string key;
    std::string parentId;
    std::optional<MusicalTime> intervalStart;
    std::optional<MusicalTime> intervalEnd;

    bool operator==(const ChangeSelector&) const = default;
};

[[nodiscard]] std::string entityName(ChangeEntity entity);
[[nodiscard]] ChangeEntity parseEntityName(const std::string& name);
[[nodiscard]] nlohmann::json selectorToJson(const ChangeSelector& selector);
[[nodiscard]] ChangeSelector selectorFromJson(const nlohmann::json& json);
/// Canonical stable identifier suitable for UI selection, RPC payloads, and
/// persistence. It is derived only from selector fields.
[[nodiscard]] std::string selectorKey(const ChangeSelector& selector);

struct Change {
    ChangeSelector selector;
    std::optional<nlohmann::json> before;
    std::optional<nlohmann::json> after;
};

[[nodiscard]] nlohmann::json changeToJson(const Change& change);
[[nodiscard]] Change changeFromJson(const nlohmann::json& json);

struct DiffPage {
    std::vector<Change> changes;
    std::size_t offset{0};
    std::size_t total{0};
    [[nodiscard]] bool hasMore() const noexcept { return offset + changes.size() < total; }
};

/// Stable-ID, fieldwise diff. Revision/parent-revision metadata is deliberately
/// excluded; collection order is not identity (except ordered device chains).
[[nodiscard]] std::vector<Change> diff(const Project& before, const Project& after);
[[nodiscard]] DiffPage diffPage(const Project& before, const Project& after,
                                std::size_t offset, std::size_t limit);

enum class SelectionDecision { takeCandidate, keepCurrent };
struct ChangeSelection {
    ChangeSelector selector;
    SelectionDecision decision{SelectionDecision::takeCandidate};
};

/// One explicitly selected branch contribution to a net merge.
struct MergeContribution {
    Project base;
    Project candidate;
    std::vector<ChangeSelection> selections;
};

struct MergeOptions {
    /// When true, merge every non-conflicting candidate change. When false,
    /// only selectors listed in `selections` are considered.
    bool selectAll{true};
    /// An explicit takeCandidate decision also resolves a same-field conflict;
    /// keepCurrent records an intentional omission. Selectors may identify an
    /// exact change, a wildcard field (`*`), or an overlapping automation span.
    std::vector<ChangeSelection> selections;
};

struct MergeConflict {
    ChangeSelector selector;
    std::optional<nlohmann::json> ancestor;
    std::optional<nlohmann::json> current;
    std::optional<nlohmann::json> candidate;
    std::string reason;
};

struct MergeError {
    ChangeSelector selector;
    std::string code;
    std::string message;
};

struct MergeResult {
    /// Contains current plus safely-applied changes. Never commit while
    /// `conflicts` or `errors` are non-empty.
    Project project;
    std::vector<Change> candidateChanges;
    std::vector<ChangeSelector> applied;
    std::vector<MergeConflict> conflicts;
    std::vector<MergeError> errors;
    [[nodiscard]] bool ok() const noexcept { return conflicts.empty() && errors.empty(); }
};

/// Three-way fieldwise merge: base=common ancestor, current=ours, candidate=theirs.
/// Unselected candidate edits remain absent; conflicts are explicit and never
/// silently overwrite current edits. Project dependency/graph validation is run
/// before any resulting snapshot is exposed as a successful merge.
[[nodiscard]] MergeResult merge(const Project& base, const Project& current,
                                const Project& candidate,
                                const MergeOptions& options = {});
[[nodiscard]] MergeResult selectiveMerge(const Project& base, const Project& current,
                                         const Project& candidate,
                                         const std::vector<ChangeSelection>& selections);

/// Combine one or two independently based, explicitly selected contributions
/// into a single net snapshot. Identical selected values coalesce; differing
/// or overlapping choices block the whole result. No implicit select-all mode.
[[nodiscard]] MergeResult mergeContributions(const Project& current,
                                             const std::vector<MergeContribution>& contributions);

/// Revert one committed transition by applying its inverse as a three-way
/// patch. Unrelated later edits survive; overlapping later edits are conflicts.
/// Arguments are (current, stateBeforeTransaction, stateAfterTransaction).
[[nodiscard]] MergeResult reverse(const Project& current, const Project& before,
                                  const Project& after,
                                  const MergeOptions& options = {});
/// Reapply a committed transition after undo, preserving unrelated edits made
/// since its original base. Arguments are (current, stateBefore, stateAfter).
[[nodiscard]] MergeResult forward(const Project& current, const Project& before,
                                  const Project& after,
                                  const MergeOptions& options = {});


} // namespace divisi::history
