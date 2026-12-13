#include <divisi/script.hpp>

#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace {
using nlohmann::json;
using namespace divisi;

constexpr std::string_view kChineseGenerator = R"PY(
def generate(context):
    return [{"op": "track.create", "track": {
        "id": "track.script", "name": context["名称"], "kind": "audio"
    }}]
)PY";

#if defined(DIVISI_SCRIPT_PYTHON)
[[nodiscard]] bool scriptSandboxAvailable() {
    static const auto probe = proposeScriptOperations(
        "def generate(context):\n    return []\n", true);
    if (probe.error == ScriptError::isolationUnavailable) {
        REQUIRE(probe.operations.is_null());
        const char* required = std::getenv("DIVISI_REQUIRE_SCRIPT_SANDBOX");
        const bool sandboxRequired = required != nullptr && std::string_view(required) == "1";
        REQUIRE_FALSE_MESSAGE(sandboxRequired,
                              "Required script sandbox unavailable: trusted uv venv, bubblewrap, "
                              "or user namespaces could not support isolation; no script was executed.");
        MESSAGE("Skipping sandbox-dependent assertions: script isolation unavailable "
                "(trusted uv venv, bubblewrap, or user namespaces); no script was executed.");
        return false;
    }
    REQUIRE_MESSAGE(probe.ok(), "Unexpected error probing script isolation: ",
                    static_cast<unsigned>(probe.error));
    REQUIRE(probe.operations.is_array());
    REQUIRE(probe.operations.empty());
    return true;
}
#endif

} // namespace

TEST_CASE("script proposal execution requires explicit authorization") {
    const auto denied = proposeScriptOperations(
        "def generate(context):\n    while True: pass\n", false);
    CHECK(denied.error == ScriptError::notAuthorized);
    CHECK(denied.operations.is_null());
}

TEST_CASE("script request validation and pre-cancellation do not depend on isolation") {
    const auto pathContext = proposeScriptOperations(kChineseGenerator, true,
                                                      json{{"source_path", "/host/file"}});
    CHECK(pathContext.error == ScriptError::invalidRequest);
    CHECK(pathContext.operations.is_null());

    ScriptLimits shortSource;
    shortSource.maxSourceBytes = 8U;
    const auto tooLong = proposeScriptOperations(kChineseGenerator, true, json::object(), {}, shortSource);
    CHECK(tooLong.error == ScriptError::invalidRequest);
    CHECK(tooLong.operations.is_null());

    const json oversizedContext{{"caption", std::string(300U * 1024U, 'x')}};
    const auto contextRejected = proposeScriptOperations(kChineseGenerator, true, oversizedContext);
    CHECK(contextRejected.error == ScriptError::invalidRequest);
    CHECK(contextRejected.operations.is_null());

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = proposeScriptOperations(kChineseGenerator, true, json::object(),
                                                    cancellation.get_token());
    CHECK(cancelled.error == ScriptError::cancelled);
    CHECK(cancelled.operations.is_null());
}

TEST_CASE("script sandbox preflight is deployment-only, not an authorization") {
#if defined(DIVISI_SCRIPT_PYTHON)
    const bool sandboxAvailable = scriptSandboxAvailable();
    const bool configured = scriptSandboxConfigured();
    if (sandboxAvailable) CHECK(configured);
    const char* required = std::getenv("DIVISI_REQUIRE_SCRIPT_SANDBOX");
    if (required != nullptr && std::string_view(required) == "1") CHECK(configured);
#else
    CHECK_FALSE(scriptSandboxConfigured());
#endif
    const auto denied = proposeScriptOperations(kChineseGenerator, false);
    CHECK(denied.error == ScriptError::notAuthorized);
}

#if defined(DIVISI_SCRIPT_TEST_MISSING_RUNTIME)
TEST_CASE("invalid optional runtime fails preflight without launching") {
    CHECK_FALSE(scriptSandboxConfigured());
    const auto unavailable = proposeScriptOperations(kChineseGenerator, true);
    CHECK(unavailable.error == ScriptError::isolationUnavailable);
    CHECK(unavailable.operations.is_null());
}
#endif

#if defined(DIVISI_SCRIPT_PYTHON)
TEST_CASE("configured uv venv returns UTF-8 JSON operations") {
    if (!scriptSandboxAvailable()) return;
    const auto proposal = proposeScriptOperations(kChineseGenerator, true,
                                                   json{{"名称", "中文音轨"}});
    REQUIRE(proposal.ok());
    REQUIRE(proposal.operations.is_array());
    REQUIRE(proposal.operations.size() == 1U);
    CHECK(proposal.operations[0]["op"] == "track.create");
    CHECK(proposal.operations[0]["track"]["name"] == "中文音轨");
}

TEST_CASE("script runner exposes no filesystem or import builtins") {
    if (!scriptSandboxAvailable()) return;
    const auto fileAccess = proposeScriptOperations(
        "def generate(context):\n    open('host-file', 'w')\n    return []\n", true);
    CHECK(fileAccess.error == ScriptError::scriptFailed);
    CHECK(fileAccess.operations.is_null());

    const auto importAccess = proposeScriptOperations(
        "def generate(context):\n    __import__('socket')\n    return []\n", true);
    CHECK(importAccess.error == ScriptError::scriptFailed);
    CHECK(importAccess.operations.is_null());
}

TEST_CASE("script proposals must be arrays of typed operations without paths") {
    if (!scriptSandboxAvailable()) return;
    const auto nonArray = proposeScriptOperations(
        "def generate(context):\n    return {'op': 'track.create'}\n", true);
    CHECK(nonArray.error == ScriptError::invalidProposal);

    const auto missingType = proposeScriptOperations(
        "def generate(context):\n    return [{'name': 'bad'}]\n", true);
    CHECK(missingType.error == ScriptError::invalidProposal);

    const auto pathProposal = proposeScriptOperations(
        "def generate(context):\n    return [{'op': 'asset.import', 'source_path': '/host/file'}]\n", true);
    CHECK(pathProposal.error == ScriptError::invalidProposal);
}

TEST_CASE("script operation count and output are bounded") {
    if (!scriptSandboxAvailable()) return;
    const auto tooMany = proposeScriptOperations(
        "def generate(context):\n    return [{'op': 'track.create'} for _ in range(300)]\n", true);
    CHECK(tooMany.error == ScriptError::invalidProposal);

    const auto tooMuchOutput = proposeScriptOperations(
        "def generate(context):\n    return [{'op': 'test.large', 'value': 'x' * 90000}]\n", true);
    CHECK(tooMuchOutput.error == ScriptError::resourceLimit);
    CHECK(tooMuchOutput.operations.is_null());
}

TEST_CASE("script CPU, wall and memory consumption are bounded") {
    if (!scriptSandboxAvailable()) return;
    ScriptLimits wallLimit;
    wallLimit.wallTime = std::chrono::milliseconds(250);
    wallLimit.cpuSeconds = 2U;
    const auto timedOut = proposeScriptOperations(
        "def generate(context):\n    while True: pass\n", true, json::object(), {}, wallLimit);
    CHECK(timedOut.error == ScriptError::timedOut);

    ScriptLimits cpuLimit;
    cpuLimit.cpuSeconds = 1U;
    cpuLimit.wallTime = std::chrono::milliseconds(3000);
    const auto cpuBound = proposeScriptOperations(
        "def generate(context):\n    while True: pass\n", true, json::object(), {}, cpuLimit);
    CHECK(cpuBound.error == ScriptError::resourceLimit);

    ScriptLimits memoryLimit;
    memoryLimit.wallTime = std::chrono::milliseconds(2500);
    const auto tooLarge = proposeScriptOperations(
        "def generate(context):\n    return [0] * 100000000\n", true, json::object(), {}, memoryLimit);
    const bool memoryWasBounded = tooLarge.error == ScriptError::scriptFailed ||
                                  tooLarge.error == ScriptError::resourceLimit;
    CHECK(memoryWasBounded);
    CHECK(tooLarge.operations.is_null());
}

TEST_CASE("cancelled script subprocess is stopped and reaped") {
    if (!scriptSandboxAvailable()) return;
    std::stop_source cancellation;
    std::jthread requestStop([&cancellation] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancellation.request_stop();
    });
    const auto result = proposeScriptOperations(
        "def generate(context):\n    while True: pass\n", true, json::object(), cancellation.get_token());
    CHECK(result.error == ScriptError::cancelled);
    CHECK(result.operations.is_null());
}
#else
TEST_CASE("script execution is unavailable without a trusted venv definition") {
    const auto unavailable = proposeScriptOperations(kChineseGenerator, true,
                                                       json{{"名称", "中文音轨"}});
    CHECK(unavailable.error == ScriptError::isolationUnavailable);
    CHECK(unavailable.operations.is_null());
}
#endif
