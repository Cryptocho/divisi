#pragma once

#include <divisi/modular.hpp>

#include <nlohmann/json_fwd.hpp>

#include <optional>
#include <string>
#include <vector>

namespace divisi {

/// One path-addressed error returned by the strict modular patch codec.
struct ModularCodecIssue {
    std::string path;
    std::string code;
    std::string message;
};

/// Successful decode contains a bounded, compiler-validated graph. A failed
/// decode never returns a partial graph.
struct ModularPatchDecodeResult {
    std::optional<modular::PatchGraph> graph;
    std::vector<ModularCodecIssue> issues;
    [[nodiscard]] bool ok() const noexcept { return graph.has_value() && issues.empty(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Strictly parses version-1 graph JSON. Rejects unknown/missing fields, unsafe
/// sizes, invalid parameters/ports, disconnected or cyclic graphs, and missing
/// required edges. No partial result is returned on error.
[[nodiscard]] ModularPatchDecodeResult parseModularPatch(const nlohmann::json& value);

/// Emits canonical version-1 JSON: nodes ordered by ID, connections ordered by
/// source/port/destination/port, with all node parameters materialized.
/// Throws std::invalid_argument if the graph is not safe and compiler-valid.
[[nodiscard]] nlohmann::json modularPatchToJson(const modular::PatchGraph& graph);

} // namespace divisi
