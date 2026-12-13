#pragma once

#include <divisi/model.hpp>

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace divisi {

/// One failed operation or batch-level model validation issue.
struct OperationIssue {
    std::string path;
    std::string code;
    std::string message;
    std::optional<std::size_t> opIndex;
};

/// A successful result has a complete candidate; a failed result never does.
struct OperationResult {
    std::optional<Project> candidate;
    std::vector<OperationIssue> issues;
    [[nodiscard]] bool ok() const noexcept { return candidate.has_value() && issues.empty(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Stable physical-unit catalog for supported device kinds and parameters.
[[nodiscard]] nlohmann::json deviceCatalog();

/// Applies a JSON array of stable-ID operations to a private project copy.
/// The batch is atomic: no candidate is returned unless every operation and
/// final control-domain validation succeeds. Engine/DSP compilation belongs to
/// Session after this function returns success.
[[nodiscard]] OperationResult applyOperations(const Project& original,
                                               const nlohmann::json& ops);

} // namespace divisi
