#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>

namespace divisi {

/// Failure categories intentionally do not include script output or exception text.
enum class ScriptError : std::uint8_t {
    none,
    notAuthorized,
    invalidRequest,
    isolationUnavailable,
    cancelled,
    timedOut,
    resourceLimit,
    scriptFailed,
    invalidProposal,
    launchFailed,
};

/// Limits may be tightened by a trusted caller; implementation hard-caps all values.
struct ScriptLimits {
    std::size_t maxSourceBytes{16U * 1024U};
    std::size_t maxContextBytes{256U * 1024U};
    std::size_t maxOutputBytes{64U * 1024U};
    std::size_t maxOperations{256U};
    std::chrono::milliseconds wallTime{2500};
    std::uint32_t cpuSeconds{1};
    std::size_t memoryBytes{128U * 1024U * 1024U};
};

/// A script can only propose a JSON operation array. The result is not applied,
/// staged, committed, or passed to a host API; the caller must revalidate it.
struct ScriptResult {
    ScriptError error{ScriptError::none};
    std::string message;
    nlohmann::json operations{nullptr};

    [[nodiscard]] bool ok() const noexcept { return error == ScriptError::none; }
    explicit operator bool() const noexcept { return ok(); }
};

/// Deployment preflight only: checks trusted runtime configuration without launching.
/// It is neither authorization nor a guarantee that namespaces will work; proposal
/// execution still fails closed.
[[nodiscard]] bool scriptSandboxConfigured() noexcept;

/// Runs an explicitly authorized pure Python generator in a fail-closed Linux
/// bubblewrap sandbox. Enabled only when trusted deployment defines
/// DIVISI_SCRIPT_PYTHON as the absolute interpreter path of a valid uv venv;
/// without it, authorized requests return isolationUnavailable. Source defines
/// `generate(context)` and returns JSON operation objects only; this API accepts
/// no filesystem paths, asset handles, or host callbacks. Commands must revalidate
/// the returned proposal before any staging or application.
[[nodiscard]] ScriptResult proposeScriptOperations(
    std::string_view source,
    bool explicitlyAuthorized,
    const nlohmann::json& context = nlohmann::json::object(),
    std::stop_token stop = {},
    ScriptLimits limits = {});

} // namespace divisi
