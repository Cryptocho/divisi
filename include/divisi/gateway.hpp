#pragma once

#include <divisi/session.hpp>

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
};

/// Every non-default capability is explicitly provisioned by trusted host code.
/// This is never accepted from a socket request.
struct GatewayScope {
    std::set<Permission> permissions;
    std::set<std::string, std::less<>> readableBranches;
    std::set<std::string, std::less<>> writableBranches;
    std::set<std::string, std::less<>> mergeTargets;
    GatewayCapabilities media;
    bool sharedMonitor{false};
};

struct GatewayOptions {
    /// Must be an absolute, user-owned, private runtime directory (0700).
    /// The gateway creates its socket here with mode 0600.
    std::filesystem::path runtimeDirectory;
    std::optional<std::uint32_t> allowedPeerUid;
    /// Host-supported media/representation modes, intersected with handshake.
    GatewayCapabilities capabilities{true, true, true, true};
    std::size_t maxFrameBytes{1024U * 1024U};
    std::size_t maxQueuedRequestsPerClient{32};
    /// Per-client outbound bound; minimum accepted value is 512 bytes.
    std::size_t maxQueuedResponseBytesPerClient{1024U * 1024U};
    std::size_t maxConnections{32};
    /// Zero disables monitor storage. Events are replayed through
    /// gateway.monitor.poll only to explicitly granted clients.
    std::size_t monitorEventCapacity{256};
    /// Observation RPC methods are installed only if Session has a provider.
    bool observationsAvailable{false};
};

struct GatewayGrant {
    /// High-entropy bearer token. Never expose it to an untrusted peer except
    /// through an authorized out-of-band host channel.
    std::string token;
    std::string clientIdentity;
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
/// dispatching. Request and client context are passed by value so they can safely
/// be retained by the host queue.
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

    /// Stops accepting, shuts down all client sockets, and joins gateway threads.
    /// It does not wait for already-enqueued host callbacks to run.
    void stop() noexcept;
    [[nodiscard]] std::filesystem::path socketPath() const;

    /// Issue a reconnect-stable, least-privilege scope for the exact client
    /// identity. The token is bound to the current peer UID. No RPC can issue grants.
    [[nodiscard]] GatewayGrant issueGrant(std::string clientIdentity,
                                           GatewayScope scope);
    /// Immediately rejects new handshakes using token; active connections are
    /// disconnected and their per-request stop tokens requested.
    [[nodiscard]] bool revokeGrant(std::string_view token);

    /// Append a bounded, replayable event. No clients receive it unless they have
    /// an explicit sharedMonitor grant and poll gateway.monitor.poll.
    void publishMonitorEvent(nlohmann::json event);

private:
    struct Impl;
    explicit LocalGateway(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
