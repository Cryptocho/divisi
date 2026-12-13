#pragma once

#include <divisi/model.hpp>

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <utility>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

/// Coarse capabilities are further constrained by the branch sets below.
enum class Permission {
    readProject,
    createBranch,
    writeBranch,
    writeMain,
    merge,
    rewind,
    importAssets,
    observe,
};

/// Supplied by an in-process caller or trusted transport adapter; Session never
/// authenticates a socket itself. Untrusted clients must receive explicit scope.
struct ClientContext {
    std::string clientId;
    bool trustedUser{false};
    std::set<Permission> permissions;
    std::set<std::string, std::less<>> readableBranches;
    std::set<std::string, std::less<>> writableBranches;
    std::set<std::string, std::less<>> mergeTargets;

    [[nodiscard]] static ClientContext trustedStudio();
};

struct SessionOptions;
class ObservationProvider;

struct SessionState {
    std::filesystem::path projectRoot;
    std::filesystem::path assetRoot;
    std::string projectId;
    std::string projectName;
    std::string activeBranch;
    std::string headRevision;
    std::string currentRevision;
    bool dirty{false}; // commits are durable immediately; true only for a gesture preview
};

struct BranchSnapshot {
    std::string name;
    std::string headRevision;
    std::string author;
    std::int64_t createdAtUnixMs{};
};

struct SessionResult {
    bool ok{false};
    std::string code;
    std::string message;
    std::string branch;
    std::string revisionId;
    std::string transactionId;
    std::string target;
    std::string gestureToken;
    std::uint64_t generation{};
};

struct GestureToken {
    std::string value;
    std::uint64_t generation{};
    [[nodiscard]] explicit operator bool() const noexcept { return !value.empty(); }
};

enum class SessionEventKind {
    projectOpened,
    branchChanged,
    revisionCommitted,
    gestureBegan,
    gestureChanged,
    gestureEnded,
    gestureCancelled,
    requestFailed,
};

struct SessionEvent {
    SessionEventKind kind{SessionEventKind::revisionCommitted};
    std::string clientId;
    std::string branch;
    std::string revisionId;
    std::string transactionId;
    std::string target;
    std::uint64_t generation{};
    std::string code;
    std::string message;
};

using SessionObserver = std::function<void(const SessionEvent&)>;
using SubscriptionId = std::uint64_t;
class LiveSink;

/// Session delegates long observations to an injected provider; it must return
/// promptly with a completed result or a task-id response, never block dispatch
/// on an offline render. The provider owns cancellation/progress of its jobs.
class ObservationProvider {
public:
    virtual ~ObservationProvider() = default;
    [[nodiscard]] virtual nlohmann::json submit(std::string_view method,
                                                const nlohmann::json& params,
                                                const Project& immutableSnapshot,
                                                const std::filesystem::path& projectRoot,
                                                const ClientContext& client) = 0;
};

struct SessionOptions {
    std::shared_ptr<ObservationProvider> observations;
    LiveSink* live{}; // non-owning; must outlive Session
    /// Optional compiler hook for test/integration injection. Returning an error
    /// rejects candidate before any staged or durable state changes; absent uses Engine::compile.
    std::function<std::optional<std::string>(const Project&)> compileCandidate;
};


/// Single serialized control service. Create/open and all methods must run on
/// the owning control thread; transport adapters enqueue requests onto it.
class Session final {
public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) noexcept;
    Session& operator=(Session&&) noexcept;
    ~Session();

    [[nodiscard]] static std::unique_ptr<Session> createNew(
        const std::filesystem::path& root, Project initialProject,
        SessionOptions options = {});
    [[nodiscard]] static std::unique_ptr<Session> createDemo(
        const std::filesystem::path& root, SessionOptions options = {});
    /// Reopen a durable repository at root; no project JSON is independently written.
    [[nodiscard]] static std::unique_ptr<Session> open(
        const std::filesystem::path& root, SessionOptions options = {});

    /// Versioned JSON-RPC 2.0 method subset; transport framing/authentication are outside Session.
    [[nodiscard]] nlohmann::json dispatch(const nlohmann::json& request,
                                          const ClientContext& client);

    /// Immutable-at-call-time value snapshot; no mutable reference into Session escapes.
    [[nodiscard]] Project snapshot(const ClientContext& client,
                                  std::string_view branch = {},
                                  std::string_view revision = {}) const;
    [[nodiscard]] std::string snapshotJson(const ClientContext& client,
                                           std::string_view branch = {},
                                           std::string_view revision = {}) const;
    [[nodiscard]] SessionState state(const ClientContext& client) const;
    [[nodiscard]] std::filesystem::path projectRoot() const;
    [[nodiscard]] std::filesystem::path assetRoot() const;
    [[nodiscard]] std::vector<BranchSnapshot> branches(const ClientContext& client) const;
    [[nodiscard]] nlohmann::json diff(const ClientContext& client, std::string_view branch,
                                      std::string_view baseRevision,
                                      std::string_view candidateRevision,
                                      std::size_t offset = 0, std::size_t limit = 100) const;
    [[nodiscard]] bool canUndo(const ClientContext& client, std::string_view branch = {}) const;
    [[nodiscard]] bool canRedo(const ClientContext& client, std::string_view branch = {}) const;

    /// Selects the trusted Studio view branch; it does not change any repository head.
    [[nodiscard]] SessionResult selectBranch(std::string_view branch,
                                             const ClientContext& client);
    /// Commits are durable immediately; save() reports the current durable head.
    [[nodiscard]] SessionResult save(const ClientContext& client);

    /// Explicitly unsupported until Journal can atomically copy full history and assets.
    [[nodiscard]] SessionResult saveAs(const std::filesystem::path& destination,
                                      const ClientContext& client);
    /// Undo/redo append reverse/forward commits; published history is never removed.
    [[nodiscard]] SessionResult undo(const ClientContext& client,
                                    std::string_view branch = {});
    [[nodiscard]] SessionResult redo(const ClientContext& client,
                                    std::string_view branch = {});

    /// Gesture begin claims a target generation immediately. Previews are live-only;
    /// end rebases over unrelated commits and writes one transaction when non-no-op.
    [[nodiscard]] std::pair<GestureToken, SessionResult> beginGesture(
        const ClientContext& client, std::string_view branch,
        const ParameterAddress& target, double initialValue);
    [[nodiscard]] SessionResult changeGesture(const ClientContext& client,
                                              std::string_view token, double value);
    [[nodiscard]] SessionResult cancelGesture(const ClientContext& client,
                                              std::string_view token);
    [[nodiscard]] SessionResult endGesture(const ClientContext& client,
                                           std::string_view token,
                                           std::string label = "Manual parameter gesture");

    [[nodiscard]] SubscriptionId subscribe(SessionObserver observer);
    void unsubscribe(SubscriptionId id);
    /// Transport disconnect releases only temporary gestures; staged edits remain resumable.
    [[nodiscard]] SessionResult releaseClient(std::string_view clientId);

private:
    struct Impl;
    explicit Session(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
