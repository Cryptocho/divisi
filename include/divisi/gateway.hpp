#pragma once

#include <divisi/session.hpp>
#include <divisi/authorized_jobs.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

inline constexpr std::uint32_t localGatewayApiVersion = 1;

/// Media and representation support explicitly negotiated at handshake.
struct GatewayCapabilities {
    bool audio{false};
    bool image{false};
    bool structuredData{true};
    bool localFileRefs{false};
    /// Optional client opt-in; remains false for legacy handshakes.
    bool inlineMedia{false};
};

/// Every non-default capability is explicitly provisioned by trusted host code.
/// This is never accepted from a socket request.
struct GatewayScope {
    std::set<Permission> permissions;
    std::set<std::string, std::less<>> readableBranches;
    std::set<std::string, std::less<>> writableBranches;
    std::set<std::string, std::less<>> mergeTargets;
    GatewayCapabilities media;
    /// Trusted host-supplied job capability; never accepted in RPC params.
    std::shared_ptr<const JobAuthority> jobAuthority;
    /// The grant owner retains this same revocation handle and calls revoke().
    std::shared_ptr<JobRevocation> jobRevocation;
    /// Trusted-host live-edit scope; never accepted in RPC handshake parameters.
    std::shared_ptr<const LiveEditScope> liveEditScope;
    bool sharedMonitor{false};
};

enum class GatewayActivityKind : std::uint8_t {
    connected, rpcResponse, focusUpdated, focusCleared, disconnected
};

/// Stages distinguish an accepted background job from status and actual result delivery.
enum class GatewayActivityStage : std::uint8_t {
    rpcResponse, jobAccepted, jobStatus, resultDelivered
};

enum class GatewayModalityDelivery : std::uint8_t {
    notRequested, metricsOnly, generatedNotDelivered, localReferenceProvided, chunksDelivered
};

struct GatewayModalityActivity {
    GatewayModalityDelivery audioDelivery{GatewayModalityDelivery::notRequested};
    GatewayModalityDelivery imageDelivery{GatewayModalityDelivery::notRequested};
    /// False means never attested, not a claim that the user did not hear it.
    bool heard{false};
    /// True only when structured numeric metrics are present in the actual result.
    bool metricsDelivered{false};
};

struct GatewayFocusRecord {
    std::string branch;
    std::string revision;
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::optional<std::string> trackId;
};

/// Safe host-facing activity; never contains credentials, authority objects or file paths.
struct GatewayActivityEvent {
    GatewayActivityKind kind{GatewayActivityKind::rpcResponse};
    std::string clientId;
    std::string sessionId;
    std::uint64_t projectEpoch{};
    std::uint64_t sequence{}; // monotonically increasing within sessionId
    std::uint64_t timestampUnixMs{};
    bool hostGrant{false};
    std::string activityIdentity{"anonymous"}; // host grant identity or fixed anonymous label
    std::set<Permission> permissions;
    std::set<std::string, std::less<>> readableBranches;
    std::set<std::string, std::less<>> writableBranches;
    std::set<std::string, std::less<>> mergeTargets;
    GatewayCapabilities capabilities;
    bool sharedMonitor{false};
    std::string method;
    /// Originating operation for owner-verified job/status/chunk attribution; method stays the RPC.
    std::optional<std::string> sourceMethod;
    GatewayActivityStage stage{GatewayActivityStage::rpcResponse};
    bool success{true};
    /// Error code, or DISCONNECTED/GRANT_REVOKED/PROJECT_REPLACED/SERVICE_STOPPED on close.
    std::string code;
    std::string branch;
    std::string revision;
    std::optional<GatewayFocusRecord> focus;
    /// Present only for Session-validated committed edits under a host live scope.
    std::optional<LiveEditChange> liveEditChange;
    GatewayModalityActivity modalityActivity;
};

using GatewayActivityHandler = std::function<void(GatewayActivityEvent)>;

/// Called synchronously on revoke/project replacement/service stop for every
/// released scope (including anonymous connections and offline grants). Ordinary
/// transport disconnects use GatewayClientConnectionHandler instead.
/// `reason` is GRANT_REVOKED, PROJECT_REPLACED, or SERVICE_STOPPED. Must promptly
/// enqueue terminal cleanup; it must not call Session inline.
using GatewayClientReleaseHandler = std::function<void(
    std::string clientId, std::string reason, std::uint64_t projectEpoch)>;

/// Typed terminal release for hosts that must distinguish reconnectable grant
/// identities from anonymous, connection-scoped identities. `reconnectable` is
/// true only for host-issued grants; the legacy release handler is still called.
/// Must promptly enqueue cleanup and never call Session inline.
using GatewayClientTerminalHandler = std::function<void(
    std::string clientId, std::string reason, std::uint64_t projectEpoch,
    bool reconnectable)>;

/// Admission check for a handshake. It may run while Gateway lifecycle locks are
/// held, so it must be prompt, memory-only, and must not call back into Gateway.
/// False rejects the handshake before registering it.
using GatewayClientConnectionAdmissionHandler =
    std::function<bool(std::string_view clientId, std::uint64_t projectEpoch,
                       bool reconnectable)>;

/// Connection-count updates for one Session client. `generation` is monotonic
/// within a gateway lifetime; a zero count for a host grant is a transient
/// disconnect, while anonymous identities are unresumable. Hosts must ignore
/// stale generations and enqueue
/// transient cleanup on the Session owner thread. It may run while Gateway
/// lifecycle locks are held, so it must be prompt, enqueue-only, memory-only,
/// and must not re-enter the Gateway.
struct GatewayClientConnectionEvent {
    std::string clientId;
    std::uint64_t projectEpoch{};
    std::uint64_t generation{};
    std::size_t activeConnections{};
    bool reconnectable{false}; // true only for a host-issued stable grant
};
using GatewayClientConnectionHandler =
    std::function<void(GatewayClientConnectionEvent event)>;

struct GatewayOptions {
    /// Must be an absolute, user-owned, private runtime directory (0700).
    /// The gateway creates its socket here with mode 0600.
    std::filesystem::path runtimeDirectory;
    std::optional<std::uint32_t> allowedPeerUid;
    /// GUI sets true; no credential then fails closed without anonymous fallback.
    bool requireGrant{false};
    /// Optional host-selected anonymous profile; nullopt preserves the P1 CLI scope.
    std::optional<GatewayScope> defaultScope;
    std::uint64_t runtimeEpoch{};
    /// Host-supported modes, intersected with handshake and grant scope.
    GatewayCapabilities capabilities{true, true, true, true, false};
    std::size_t maxFrameBytes{1024U * 1024U};
    std::size_t maxQueuedRequestsPerClient{32};
    /// Per-client outbound bound; minimum accepted value is 512 bytes.
    std::size_t maxQueuedResponseBytesPerClient{1024U * 1024U};
    std::size_t maxConnections{32};
    /// Zero disables bounded monitor storage.
    std::size_t monitorEventCapacity{256};
    /// Session/provider feature availability; all authorized features fail closed.
    bool observationsAvailable{false};
    bool findAvailable{false};
    bool analyzeAvailable{false};
    bool compareAvailable{false};
    bool renderAvailable{false};
    bool executeAvailable{false};
    bool mediaChunkAvailable{false};
    bool tapAvailable{false};
    /// Must enqueue host/UI activity promptly; never call Session or Qt inline.
    GatewayActivityHandler activityHandler;
    /// Synchronous legacy terminal-release notification for all scopes.
    GatewayClientReleaseHandler releaseClientHandler;
    /// Typed terminal cleanup; releaseClientHandler notifications remain.
    GatewayClientTerminalHandler clientTerminalHandler;
    /// Optional bounded-work admission gate for the handshake path.
    GatewayClientConnectionAdmissionHandler clientConnectionAdmissionHandler;
    /// Enqueue-only updates on successful handshake and ordinary disconnect.
    /// Terminal close reasons are delivered through the terminal release handlers.
    GatewayClientConnectionHandler clientConnectionHandler;
};

struct GatewayGrant {
    /// High-entropy bearer token. Never expose it to an untrusted peer except
    /// through an authorized out-of-band host channel.
    std::string token;
    std::string clientIdentity;
    /// Stable, opaque Session owner id for this grant; not a credential.
    std::string clientId;
};

struct GatewayMonitorEvent {
    std::uint64_t sequence{};
    nlohmann::json event;
};

using GatewayCompletion = std::function<void(nlohmann::json response)>;
/// The handler must enqueue the request on Session's serialized owner thread and
/// invoke completion with Session::dispatch's response. It must not call Session
/// directly on the gateway thread and must return promptly after enqueuing work.
/// The per-request stopToken is requested on an explicit JSON-RPC cancellation,
/// peer disconnect, or gateway shutdown; queued host work should check it before
/// dispatching. A peer disconnect is not a terminal client-scope release.
/// Request and client context are passed by value so they can safely be retained
/// by the host queue.
using GatewayDispatchHandler = std::function<void(
    nlohmann::json request, ClientContext client,
    std::stop_token stopToken, GatewayCompletion completion)>;

/// Versioned, same-user Unix-domain JSON-RPC gateway. The gateway owns no Session
/// reference: the host-provided dispatch handler is the only application bridge.
class LocalGateway final {
public:
    LocalGateway(const LocalGateway&) = delete;
    LocalGateway& operator=(const LocalGateway&) = delete;
    LocalGateway(LocalGateway&&) noexcept;
    LocalGateway& operator=(LocalGateway&&) noexcept;
    ~LocalGateway();

    /// Starts listening under options.runtimeDirectory; throws on unsafe paths,
    /// permission failures, or socket setup errors.
    [[nodiscard]] static std::unique_ptr<LocalGateway> start(
        GatewayOptions options, GatewayDispatchHandler dispatch);

    /// Stops accepting, releases client scopes synchronously via releaseClientHandler,
    /// shuts down sockets, and joins gateway threads; it never waits for Session work.
    void stop() noexcept;
    [[nodiscard]] std::filesystem::path socketPath() const;

    /// Issue a reconnect-stable, least-privilege scope for the exact client
    /// identity. The token is bound to the current peer UID. No RPC can issue grants.
    [[nodiscard]] GatewayGrant issueGrant(std::string clientIdentity,
                                           GatewayScope scope);
    /// Immediately rejects new handshakes using token and requests per-request stops.
    /// Synchronously queues releaseClientHandler(clientId, "GRANT_REVOKED", epoch),
    /// including when its client is currently disconnected.
    [[nodiscard]] bool revokeGrant(std::string_view token);
    /// Revoke every host-issued grant, stop its jobs, close its connections, and
    /// synchronously queue unique GRANT_REVOKED client releases.
    [[nodiscard]] std::size_t revokeAllGrants();
    /// Advance the runtime epoch on project replacement; stale/equal epochs fail
    /// closed. Releases all active scopes (including anonymous) and offline grants
    /// with PROJECT_REPLACED and their old epoch before returning.
    [[nodiscard]] bool invalidateProject(std::uint64_t newEpoch);
    [[nodiscard]] std::uint64_t runtimeEpoch() const noexcept;

    /// Append a bounded, replayable event. No clients receive it unless they have
    /// an explicit sharedMonitor grant and poll gateway.monitor.poll.
    void publishMonitorEvent(nlohmann::json event);

private:
    struct Impl;
    explicit LocalGateway(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
