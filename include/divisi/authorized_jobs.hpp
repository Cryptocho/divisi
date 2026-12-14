#pragma once

#include <divisi/model.hpp>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace divisi {

/// Shared, revocable capability state. The trusted grant/project owner retains
/// this handle and calls revoke() on explicit revocation, project replacement,
/// or service shutdown. A disconnected client does not revoke its grant.
class JobRevocation final {
public:
    JobRevocation() = default;
    JobRevocation(const JobRevocation&) = delete;
    JobRevocation& operator=(const JobRevocation&) = delete;

    void revoke() noexcept;
    [[nodiscard]] bool revoked() const noexcept;
    [[nodiscard]] std::stop_token stopToken() const noexcept;

private:
    std::stop_source source_;
};

struct JobAuthorityError {
    enum class Code : std::uint8_t { invalidGrant, invalidExportDirectory } code{Code::invalidGrant};
    /// Deliberately generic; never contains the chosen path.
    std::string message;
};

/// Narrow capability issued by trusted Gate code, never reconstructed from RPC.
/// It contains no general filesystem or interpreter API. The export directory is
/// pinned to its canonical path and inode identity at issuance.
class JobAuthority final {
public:
    /// Trusted grant issuance only. `exportDirectory` must be an absolute existing
    /// user-chosen directory; omit it to disable exports. Script access is granted
    /// only by an explicit trusted UI decision. The issuer retains `revocation`
    /// alongside the grant and uses that same handle to revoke it.
    [[nodiscard]] static std::expected<std::shared_ptr<const JobAuthority>, JobAuthorityError>
    issueForTrustedGate(std::optional<std::filesystem::path> exportDirectory,
                        bool scriptAllowed,
                        std::shared_ptr<JobRevocation> revocation);

    [[nodiscard]] bool exportAllowed() const noexcept;
    [[nodiscard]] bool scriptAllowed() const noexcept;
    [[nodiscard]] bool revoked() const noexcept;

private:
    friend struct AuthorizedJobAccess;
    JobAuthority(std::filesystem::path directory, std::uint64_t device,
                 std::uint64_t inode, bool scriptAllowed,
                 std::shared_ptr<JobRevocation> revocation);

    std::filesystem::path exportDirectory_;
    std::uint64_t exportDevice_{};
    std::uint64_t exportInode_{};
    bool scriptAllowed_{};
    std::shared_ptr<JobRevocation> revocation_;
};

struct AuthorizedJobProgress {
    enum class Phase : std::uint8_t { validating, loadingAssets, rendering, finalizing, publishing, proposing, validatingProposal };
    Phase phase{Phase::validating};
    std::uint64_t completed{};
    std::uint64_t total{};
};
using AuthorizedJobProgressCallback = std::function<void(const AuthorizedJobProgress&)>;

/// Bounded, path-free public reply. `result` contains only a safe render summary
/// or validated proposed operations; `published` distinguishes an export that
/// crossed the atomic publication boundary from cancellation before publication.
struct AuthorizedJobResult {
    bool succeeded{};
    std::string code;
    std::string message;
    nlohmann::json result = nlohmann::json::object();
    bool published{};

    [[nodiscard]] bool ok() const noexcept { return succeeded; }
    explicit operator bool() const noexcept { return ok(); }
};

/// Blocking task bodies for the existing bounded observation worker. Session
/// authorization is intentionally separate from Gate's JobAuthority. The input
/// JSON is a method's params, but does not carry any filesystem path capability.
[[nodiscard]] AuthorizedJobResult runAuthorizedRenderJob(
    const Project& immutableSnapshot,
    const std::filesystem::path& projectRoot,
    const std::shared_ptr<const JobAuthority>& authority,
    bool sessionRenderPermission,
    const nlohmann::json& params,
    std::stop_token stopToken = {},
    AuthorizedJobProgressCallback progress = {});

[[nodiscard]] AuthorizedJobResult runAuthorizedScriptProposalJob(
    const Project& immutableSnapshot,
    const std::shared_ptr<const JobAuthority>& authority,
    bool sessionExecutePermission,
    bool sessionBranchWritePermission,
    const nlohmann::json& params,
    const std::stop_token& stopToken = {},
    const AuthorizedJobProgressCallback& progress = {});

} // namespace divisi
