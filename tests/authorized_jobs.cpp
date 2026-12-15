#include <divisi/authorized_jobs.hpp>
#include <divisi/demo.hpp>
#include <divisi/script.hpp>

#include "p5_fixture.hpp"

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace divisi;
using Json = nlohmann::json;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-authorized-jobs-" + std::to_string(stamp));
        root_ = path_ / "project";
        std::filesystem::create_directories(root_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& base() const noexcept { return path_; }
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    [[nodiscard]] std::filesystem::path output() const { return path_ / "chosen-output"; }
private:
    std::filesystem::path path_;
    std::filesystem::path root_;
};

[[nodiscard]] Project snapshot() {
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "rev.authorized.jobs.test";
    return project;
}

[[nodiscard]] std::shared_ptr<const JobAuthority> authority(
    std::optional<std::filesystem::path> directory, bool script,
    const std::shared_ptr<JobRevocation>& revocation) {
    auto issued = JobAuthority::issueForTrustedGate(std::move(directory), script, revocation);
    if (!issued) throw std::runtime_error("could not issue test authority");
    return *issued;
}

[[nodiscard]] Json renderParams(std::string name = "render-one") {
    return Json{{"branch", "main"}, {"revision", "rev.authorized.jobs.test"},
                {"start_frame", 0}, {"end_frame", 256}, {"name", std::move(name)}};
}

[[nodiscard]] Json scriptParams(std::string source, Json context = Json::object()) {
    return Json{{"branch", "main"}, {"base_revision", "rev.authorized.jobs.test"},
                {"source", std::move(source)}, {"context", std::move(context)}};
}

constexpr std::string_view kValidGenerator = R"PY(
def generate(context):
    return [{"op": "track.update", "track_id": "demo.kick",
             "fields": {"name": context["name"]}}]
)PY";
constexpr std::string_view kInvalidGenerator = R"PY(
def generate(context):
    return [{"op": "not.a.real.operation"}]
)PY";
#if defined(DIVISI_SCRIPT_PYTHON)
[[nodiscard]] bool scriptSandboxAvailable() {
    static const ScriptResult probe = proposeScriptOperations(
        "def generate(context):\n    return []\n", true);
    if (probe.error == ScriptError::isolationUnavailable) {
        REQUIRE(probe.operations.is_null());
        const char* required = std::getenv("DIVISI_REQUIRE_SCRIPT_SANDBOX");
        const bool sandboxRequired = required != nullptr && std::string_view(required) == "1";
        REQUIRE_FALSE_MESSAGE(sandboxRequired,
                              "Required script sandbox unavailable: trusted uv venv, bubblewrap, "
                              "or user namespaces could not support isolation; no script was executed.");
        MESSAGE("Skipping sandbox-dependent authorized-job assertions: script isolation unavailable "
                "(trusted uv venv, bubblewrap, or user namespaces); no script was executed.");
        return false;
    }
    REQUIRE_MESSAGE(probe.ok(), "Unexpected error probing authorized-job script isolation: ",
                    static_cast<unsigned>(probe.error));
    REQUIRE(probe.operations.is_array());
    REQUIRE(probe.operations.empty());
    return true;
}
#endif

} // namespace

TEST_CASE("trusted job scopes are independent and disabled by default") {
    TemporaryDirectory temporary;
    auto revocation = std::make_shared<JobRevocation>();
    const auto disabled = authority(std::nullopt, false, revocation);
    Project project = snapshot();

    const auto renderWithoutSession = runAuthorizedRenderJob(
        project, temporary.root(), disabled, false, renderParams());
    CHECK(renderWithoutSession.code == "PERMISSION_DENIED");
    const auto renderWithoutGate = runAuthorizedRenderJob(
        project, temporary.root(), disabled, true, renderParams());
    CHECK(renderWithoutGate.code == "PERMISSION_DENIED");

    const auto executeWithoutSession = runAuthorizedScriptProposalJob(
        project, disabled, false, true, scriptParams(std::string(kValidGenerator)));
    CHECK(executeWithoutSession.code == "PERMISSION_DENIED");
    const auto executeWithoutBranchWrite = runAuthorizedScriptProposalJob(
        project, disabled, true, false, scriptParams(std::string(kValidGenerator)));
    CHECK(executeWithoutBranchWrite.code == "PERMISSION_DENIED");
    const auto executeWithoutGate = runAuthorizedScriptProposalJob(
        project, disabled, true, true, scriptParams(std::string(kValidGenerator)));
    CHECK(executeWithoutGate.code == "PERMISSION_DENIED");
    CHECK_FALSE(std::filesystem::exists(temporary.output()));
}

TEST_CASE("export authority rejects untrusted folders, traversal, and changed directory identity") {
    TemporaryDirectory temporary;
    auto revocation = std::make_shared<JobRevocation>();
    const auto invalidRelative = JobAuthority::issueForTrustedGate(
        std::filesystem::path("relative-output"), false, revocation);
    CHECK_FALSE(invalidRelative.has_value());
    const auto invalidMissing = JobAuthority::issueForTrustedGate(
        temporary.base() / "missing", false, revocation);
    CHECK_FALSE(invalidMissing.has_value());

    std::filesystem::create_directory(temporary.output());
    const auto trusted = authority(temporary.output(), false, revocation);
    const Project project = snapshot();
    for (const std::string badName : {"../escape", "child/name", "child\\name", ".."}) {
        const auto result = runAuthorizedRenderJob(
            project, temporary.root(), trusted, true, renderParams(badName));
        CHECK(result.code == "INVALID_PARAMS");
    }
    CHECK_FALSE(std::filesystem::exists(temporary.base() / "escape"));

    const auto moved = temporary.output().string() + ".moved";
    std::filesystem::rename(temporary.output(), moved);
    std::filesystem::create_directory(temporary.output());
    const auto replaced = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, renderParams());
    CHECK(replaced.code == "AUTHORITY_INVALID");
    CHECK(std::filesystem::is_empty(temporary.output()));
}

TEST_CASE("authorized renders preserve external dependency diagnostics and affected IDs") {
    TemporaryDirectory temporary;
    std::filesystem::create_directory(temporary.output());
    auto revocation = std::make_shared<JobRevocation>();
    const auto trusted = authority(temporary.output(), false, revocation);
    Project project = test::p5::makeProject(true, false);
    project.revisionId = "rev.authorized.jobs.test";
    constexpr std::string_view deviceId = "device.p5.synthetic.effect";
    constexpr std::string_view trackId = "track.p5.synthetic.audio";

    const auto result = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, renderParams("missing-plugin"));
    CHECK(result.code == "UNRESOLVED_DEPENDENCY");
    CHECK_FALSE(result.published);
    CHECK(result.message.find(deviceId) != std::string::npos);
    CHECK(result.message.find(trackId) != std::string::npos);
    CHECK(result.result.at("affected_device_ids") == Json::array({std::string(deviceId)}));
    CHECK(result.result.at("affected_track_ids") == Json::array({std::string(trackId)}));
    CHECK(result.message.find(temporary.output().string()) == std::string::npos);
    CHECK(result.result.dump().find(temporary.output().string()) == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(temporary.output() / "missing-plugin"));
}

TEST_CASE("render uses the real export path and returns only a bounded path-free summary") {
    TemporaryDirectory temporary;
    std::filesystem::create_directory(temporary.output());
    auto revocation = std::make_shared<JobRevocation>();
    const auto trusted = authority(temporary.output(), false, revocation);
    const Project project = snapshot();
    std::size_t progressCount = 0;
    const auto rendered = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, renderParams("中文交付"), {},
        [&progressCount](const AuthorizedJobProgress&) { ++progressCount; });

    REQUIRE(rendered.ok());
    CHECK(rendered.published);
    CHECK(rendered.result.at("revision") == project.revisionId);
    CHECK(rendered.result.at("name") == "中文交付");
    CHECK(rendered.result.at("published") == true);
    CHECK(rendered.result.at("artifact_count") == 1);
    REQUIRE(rendered.result.at("artifacts").size() == 1U);
    CHECK(rendered.result.at("artifacts")[0].at("file_name") == "mix.wav");
    CHECK(progressCount > 0U);
    CHECK(std::filesystem::is_regular_file(temporary.output() / "中文交付" / "manifest.json"));
    CHECK(rendered.result.dump().find(temporary.output().string()) == std::string::npos);

    const auto duplicate = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, renderParams("中文交付"));
    CHECK_FALSE(duplicate.ok());
    CHECK_FALSE(duplicate.published);
    CHECK(std::filesystem::is_regular_file(temporary.output() / "中文交付" / "mix.wav"));
}
TEST_CASE("M1 16-second window with stems is inside preroll and WAV quotas") {
    TemporaryDirectory temporary;
    std::filesystem::create_directory(temporary.output());
    auto revocation = std::make_shared<JobRevocation>();
    const auto trusted = authority(temporary.output(), false, revocation);
    const Project project = snapshot();

    Json m1Window = renderParams("m1-stems");
    m1Window["start_frame"] = 1'536'000U; // 32 seconds at 48 kHz.
    m1Window["end_frame"] = 2'304'000U;   // 48 seconds; the selected window is 16 seconds.
    m1Window["stems"] = "both";
    m1Window["buses"] = true;
    m1Window["returns"] = true;
    const auto rendered = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, m1Window);
    REQUIRE(rendered.ok());
    CHECK(rendered.published);
    CHECK(rendered.result.at("shape").at("start_frame") == 1'536'000U);
    CHECK(rendered.result.at("shape").at("end_frame") == 2'304'000U);
    CHECK(rendered.result.at("artifact_count").get<std::size_t>() > 1U);
    CHECK(std::filesystem::is_regular_file(temporary.output() / "m1-stems" / "mix.wav"));
    CHECK(std::filesystem::is_regular_file(temporary.output() / "m1-stems" / "manifest.json"));

    Json tooMuchPreroll = renderParams("too-much-preroll");
    tooMuchPreroll["start_frame"] = 14'400'001U; // More than the 300-second preroll cap.
    tooMuchPreroll["end_frame"] = 14'400'257U;
    const auto prerollRejected = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, tooMuchPreroll);
    CHECK(prerollRejected.code == "INVALID_PARAMS");
    CHECK_FALSE(prerollRejected.published);

    Json tooLongSelection = renderParams("too-long-selection");
    tooLongSelection["end_frame"] = 1'440'001U; // More than 30 selected seconds.
    const auto selectionRejected = runAuthorizedRenderJob(
        project, temporary.root(), trusted, true, tooLongSelection);
    CHECK(selectionRejected.code == "INVALID_PARAMS");
    CHECK_FALSE(selectionRejected.published);
    CHECK_FALSE(std::filesystem::exists(temporary.output() / "too-much-preroll"));
    CHECK_FALSE(std::filesystem::exists(temporary.output() / "too-long-selection"));
}


TEST_CASE("explicit cancellation and shared grant revocation abort render before publication") {
    TemporaryDirectory temporary;
    std::filesystem::create_directory(temporary.output());
    Project project = snapshot();

    auto cancelledGrant = std::make_shared<JobRevocation>();
    const auto cancelAuthority = authority(temporary.output(), false, cancelledGrant);
    const auto cancelledName = renderParams("caller-cancelled");
    std::stop_source callerStop;
    const auto cancelled = runAuthorizedRenderJob(
        project, temporary.root(), cancelAuthority, true, cancelledName, callerStop.get_token(),
        [&callerStop](const AuthorizedJobProgress& update) {
            if (update.phase == AuthorizedJobProgress::Phase::loadingAssets) callerStop.request_stop();
        });
    CHECK(cancelled.code == "CANCELLED");
    CHECK_FALSE(cancelled.published);
    CHECK_FALSE(std::filesystem::exists(temporary.output() / "caller-cancelled"));

    auto revokedGrant = std::make_shared<JobRevocation>();
    const auto revokeAuthority = authority(temporary.output(), false, revokedGrant);
    const auto revokeName = renderParams("grant-revoked");
    const auto revoked = runAuthorizedRenderJob(
        project, temporary.root(), revokeAuthority, true, revokeName, {},
        [&revokedGrant](const AuthorizedJobProgress& update) {
            if (update.phase == AuthorizedJobProgress::Phase::loadingAssets) revokedGrant->revoke();
        });
    CHECK(revoked.code == "PERMISSION_REVOKED");
    CHECK_FALSE(revoked.published);
    CHECK_FALSE(std::filesystem::exists(temporary.output() / "grant-revoked"));
}

TEST_CASE("script proposals are sandboxed, validated against the pinned snapshot, and never committed") {
#if defined(DIVISI_SCRIPT_PYTHON)
    if (!scriptSandboxAvailable()) return;
#endif
    auto revocation = std::make_shared<JobRevocation>();
    const auto trusted = authority(std::nullopt, true, revocation);
    const Project project = snapshot();
    const auto originalTrack = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const Track& track) { return track.id == "demo.kick"; });
    REQUIRE(originalTrack != project.tracks.end());
    const std::string originalName = originalTrack->name;

    const auto invalid = runAuthorizedScriptProposalJob(
        project, trusted, true, true, scriptParams(std::string(kInvalidGenerator)));
    const auto valid = runAuthorizedScriptProposalJob(
        project, trusted, true, true,
        scriptParams(std::string(kValidGenerator), Json{{"name", "脚本候选名称"}}));
#if defined(DIVISI_SCRIPT_PYTHON)
    CHECK(invalid.code == "INVALID_PROPOSAL");
    CHECK_FALSE(invalid.ok());
    CHECK(invalid.result.is_object());
    CHECK(invalid.result.empty());
    REQUIRE(valid.ok());
    CHECK(valid.result.at("base_revision") == project.revisionId);
    CHECK(valid.result.at("operation_count") == 1U);
    REQUIRE(valid.result.at("proposed_ops").is_array());
    CHECK(valid.result.at("proposed_ops")[0].at("fields").at("name") == "脚本候选名称");
#else
    CHECK(invalid.code == "SCRIPT_FAILED");
    CHECK_FALSE(invalid.ok());
    CHECK(invalid.result.is_object());
    CHECK(invalid.result.empty());
    CHECK(valid.code == "SCRIPT_FAILED"); // Disabled presets fail closed without Python.
    CHECK_FALSE(valid.ok());
    CHECK(valid.result.is_object());
    CHECK(valid.result.empty());
#endif
    CHECK(project.revisionId == "rev.authorized.jobs.test");
    const auto afterTrack = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const Track& track) { return track.id == "demo.kick"; });
    REQUIRE(afterTrack != project.tracks.end());
    CHECK(afterTrack->name == originalName);
}

TEST_CASE("script base revision mismatch and revocation prevent proposal exposure") {
    auto revocation = std::make_shared<JobRevocation>();
    const auto trusted = authority(std::nullopt, true, revocation);
    const Project project = snapshot();

    Json stale = scriptParams(std::string(kValidGenerator));
    stale["base_revision"] = "rev.other";
    const auto staleResult = runAuthorizedScriptProposalJob(project, trusted, true, true, stale);
    CHECK(staleResult.code == "REVISION_MISMATCH");
    CHECK(staleResult.result.is_object());
    CHECK(staleResult.result.empty());
    auto callerCancellation = std::stop_source{};
    const auto callerCancelled = runAuthorizedScriptProposalJob(
        project, trusted, true, true, scriptParams(std::string(kValidGenerator)),
        callerCancellation.get_token(), [&callerCancellation](const AuthorizedJobProgress& update) {
            if (update.phase == AuthorizedJobProgress::Phase::proposing) callerCancellation.request_stop();
        });
    CHECK(callerCancelled.code == "CANCELLED");
    CHECK(callerCancelled.result.is_object());
    CHECK(callerCancelled.result.empty());

    auto inFlightRevocation = std::make_shared<JobRevocation>();
    const auto inFlightAuthority = authority(std::nullopt, true, inFlightRevocation);
    const auto revokedWhileProposing = runAuthorizedScriptProposalJob(
        project, inFlightAuthority, true, true, scriptParams(std::string(kValidGenerator)), {},
        [&inFlightRevocation](const AuthorizedJobProgress& update) {
            if (update.phase == AuthorizedJobProgress::Phase::proposing) inFlightRevocation->revoke();
        });
    CHECK(revokedWhileProposing.code == "PERMISSION_REVOKED");
    CHECK(revokedWhileProposing.result.is_object());
    CHECK(revokedWhileProposing.result.empty());

    revocation->revoke();
    const auto revoked = runAuthorizedScriptProposalJob(
        project, trusted, true, true, scriptParams(std::string(kValidGenerator)));
    CHECK(revoked.code == "PERMISSION_REVOKED");
    CHECK(revoked.result.is_object());
    CHECK(revoked.result.empty());
}
