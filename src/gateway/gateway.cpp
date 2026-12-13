#include <divisi/gateway.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <poll.h>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace divisi {
namespace {
using Json = nlohmann::json;

constexpr std::string_view socketName = "gateway.sock";
constexpr std::size_t maxIdentityBytes = 128;
constexpr std::size_t maxMonitorPoll = 100;

std::string randomHex(std::size_t bytes = 24) {
    std::vector<unsigned char> data(bytes);
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto amount = ::getrandom(data.data() + offset, data.size() - offset, 0);
        if (amount > 0) {
            offset += static_cast<std::size_t>(amount);
            continue;
        }
        if (amount < 0 && errno == EINTR) continue;
        std::random_device random;
        for (; offset < data.size(); ++offset) data[offset] = static_cast<unsigned char>(random());
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(data.size() * 2);
    for (const auto byte : data) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return result;
}

Json rpcError(const Json& id, int code, std::string message, std::string dataCode = {}) {
    Json error{{"code", code}, {"message", std::move(message)}};
    if (!dataCode.empty()) error["data"] = {{"code", std::move(dataCode)}};
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}};
}

Json rpcResult(const Json& id, Json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

Json idFor(const Json& request) {
    if (!request.is_object()) return nullptr;
    const auto found = request.find("id");
    if (found == request.end() || found->is_array() || found->is_object()) return nullptr;
    return *found;
}

bool validRpcRequest(const Json& request) {
    if (!request.is_object()) return false;
    const auto version = request.find("jsonrpc");
    const auto method = request.find("method");
    return version != request.end() && version->is_string() && *version == "2.0" &&
           method != request.end() && method->is_string() && !method->get_ref<const std::string&>().empty();
}

bool isNotification(const Json& request) {
    return request.is_object() && !request.contains("id");
}

bool capabilityValue(const Json& object, std::string_view key, bool& result) {
    const auto found = object.find(key);
    if (found == object.end() || !found->is_boolean()) return false;
    result = found->get<bool>();
    return true;
}

GatewayCapabilities negotiatedCapabilities(const Json& request, const GatewayCapabilities& server,
                                           const GatewayScope* scope) {
    const auto found = request.find("capabilities");
    if (found == request.end() || !found->is_object()) throw std::invalid_argument("capabilities must be an object");
    GatewayCapabilities declared;
    if (!capabilityValue(*found, "audio", declared.audio) ||
        !capabilityValue(*found, "image", declared.image) ||
        !capabilityValue(*found, "structured_data", declared.structuredData) ||
        !capabilityValue(*found, "local_file_refs", declared.localFileRefs)) {
        throw std::invalid_argument("all handshake capability flags are required booleans");
    }
    const auto scopeCaps = scope ? scope->media : GatewayCapabilities{true, true, true, true};
    if (!declared.structuredData || !server.structuredData || !scopeCaps.structuredData) {
        throw std::invalid_argument("structured_data is required for JSON-RPC");
    }
    const auto allow = [&](bool client, bool host, bool scopeFlag) { return client && host && scopeFlag; };
    return {allow(declared.audio, server.audio, scopeCaps.audio),
            allow(declared.image, server.image, scopeCaps.image),
            allow(declared.structuredData, server.structuredData, scopeCaps.structuredData),
            allow(declared.localFileRefs, server.localFileRefs, scopeCaps.localFileRefs)};
}

Json capabilitiesJson(const GatewayCapabilities& capabilities) {
    return {{"audio", capabilities.audio}, {"image", capabilities.image},
            {"structured_data", capabilities.structuredData},
            {"local_file_refs", capabilities.localFileRefs}};
}

std::string methodFrom(const Json& request) {
    return request.at("method").get<std::string>();
}

std::string paramString(const Json& params, std::string_view key, bool required = true) {
    if (!params.is_object()) throw std::invalid_argument("params must be an object");
    const auto found = params.find(key);
    if (found == params.end() || !found->is_string()) {
        if (!required && found == params.end()) return {};
        throw std::invalid_argument(std::string(key) + " must be a string");
    }
    return found->get<std::string>();
}

std::size_t paramLimit(const Json& params, std::string_view key, std::size_t fallback) {
    const auto found = params.find(key);
    if (found == params.end()) return fallback;
    if (!found->is_number_unsigned() && !found->is_number_integer()) {
        throw std::invalid_argument(std::string(key) + " must be a non-negative integer");
    }
    std::uint64_t raw = 0;
    if (found->is_number_unsigned()) {
        raw = found->get<std::uint64_t>();
    } else {
        const auto signedValue = found->get<std::int64_t>();
        if (signedValue < 0) throw std::invalid_argument(std::string(key) + " must be between 1 and 100");
        raw = static_cast<std::uint64_t>(signedValue);
    }
    if (raw == 0 || raw > maxMonitorPoll) {
        throw std::invalid_argument(std::string(key) + " must be between 1 and 100");
    }
    return static_cast<std::size_t>(raw);
}

std::uint64_t paramSequence(const Json& params) {
    const auto found = params.find("after_sequence");
    if (found == params.end()) return 0;
    if (!found->is_number_unsigned() && !found->is_number_integer()) {
        throw std::invalid_argument("after_sequence must be a non-negative integer");
    }
    if (found->is_number_unsigned()) return found->get<std::uint64_t>();
    const auto signedValue = found->get<std::int64_t>();
    if (signedValue < 0) throw std::invalid_argument("after_sequence must be a non-negative integer");
    return static_cast<std::uint64_t>(signedValue);
}

bool isForbiddenMethod(std::string_view method) {
    return method == "execute" || method.starts_with("execute.") || method.ends_with(".execute") ||
           method == "script" || method.starts_with("script.") ||
           method == "python" || method.starts_with("python.") ||
           method == "export" || method.starts_with("export.") || method.ends_with(".export") ||
           method == "saveAs" || method == "save_as" ||
           method.ends_with(".saveAs") || method.ends_with(".save_as");
}
std::optional<std::string> missingMediaCapability(const Json& value,
                                                  const GatewayCapabilities& capabilities) {
    if (value.is_object()) {
        const auto media = value.find("media");
        if (media != value.end() && media->is_object()) {
            const auto mime = media->value("mime_type", std::string{});
            const bool hasPath = media->contains("path") && media->at("path").is_string();
            if (hasPath && !capabilities.localFileRefs) return "local_file_refs";
            if (mime.starts_with("audio/") && !capabilities.audio) return "audio";
            if (mime.starts_with("image/") && !capabilities.image) return "image";
        }
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (auto missing = missingMediaCapability(it.value(), capabilities)) return missing;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            if (auto missing = missingMediaCapability(item, capabilities)) return missing;
        }
    }
    return std::nullopt;
}

Json mediaCapabilityError(const Json& id, std::string capability) {
    auto response = rpcError(id, -32006, "response media exceeds negotiated client capabilities",
                             "CAPABILITY_MISSING");
    response["error"]["data"]["capability"] = std::move(capability);
    return response;
}
Json capabilityRequiredError(const Json& id, std::string capability) {
    auto response = rpcError(id, -32006, "method requires a capability not negotiated",
                             "CAPABILITY_MISSING");
    response["error"]["data"]["capability"] = std::move(capability);
    return response;
}

bool isObservationMethod(std::string_view method) {
    return method == "listen" || method == "observe" || method == "observation.status" ||
           method == "observation.cancel" || method == "observation.get";
}

std::optional<std::string> methodCapabilityMissing(std::string_view method,
                                                   const GatewayCapabilities& capabilities) {
    if (method == "listen") {
        if (!capabilities.audio) return "audio";
        if (!capabilities.localFileRefs) return "local_file_refs";
    } else if (method == "observe") {
        if (!capabilities.image) return "image";
        if (!capabilities.localFileRefs) return "local_file_refs";
    } else if (method == "observation.get" && !capabilities.localFileRefs) {
        return "local_file_refs";
    }
    return std::nullopt;
}

void verifyRuntimeDirectory(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute()) throw std::invalid_argument("runtimeDirectory must be absolute");
    if (path.filename().empty() || path == path.root_path()) {
        throw std::invalid_argument("runtimeDirectory must name a private directory, not a filesystem root");
    }
    struct stat status{};
    if (::lstat(path.c_str(), &status) != 0) {
        throw std::runtime_error("runtimeDirectory does not exist: " + std::string(std::strerror(errno)));
    }
    if (!S_ISDIR(status.st_mode) || S_ISLNK(status.st_mode)) {
        throw std::runtime_error("runtimeDirectory must be a real directory, not a symlink");
    }
    if (status.st_uid != ::getuid()) throw std::runtime_error("runtimeDirectory is not owned by the current user");
    if ((status.st_mode & 0077) != 0) throw std::runtime_error("runtimeDirectory must have mode 0700 or stricter");
    if ((status.st_mode & 0300) != 0300) throw std::runtime_error("runtimeDirectory must be accessible by its owner");
}

void setNonBlocking(int fd) {
    const auto flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        throw std::runtime_error("failed to set socket nonblocking: " + std::string(std::strerror(errno)));
    }
}

ClientContext defaultClient(std::string clientId) {
    ClientContext context;
    context.clientId = std::move(clientId);
    context.trustedUser = false;
    context.permissions = {Permission::readProject, Permission::createBranch,
                           Permission::writeBranch, Permission::rewind, Permission::observe};
    context.readableBranches.insert("main");
    return context;
}
std::string_view permissionName(Permission permission) {
    switch (permission) {
    case Permission::readProject: return "readProject";
    case Permission::createBranch: return "createBranch";
    case Permission::writeBranch: return "writeBranch";
    case Permission::writeMain: return "writeMain";
    case Permission::merge: return "merge";
    case Permission::rewind: return "rewind";
    case Permission::importAssets: return "importAssets";
    case Permission::observe: return "observe";
    }
    return "unknown";
}

Json scopeJson(const ClientContext& client, bool sharedMonitor) {
    Json permissions = Json::array();
    Json readable = Json::array();
    Json writable = Json::array();
    Json mergeTargets = Json::array();
    for (const auto permission : client.permissions) permissions.push_back(std::string(permissionName(permission)));
    for (const auto& branch : client.readableBranches) readable.push_back(branch);
    for (const auto& branch : client.writableBranches) writable.push_back(branch);
    for (const auto& branch : client.mergeTargets) mergeTargets.push_back(branch);
    return {{"trusted_user", client.trustedUser}, {"permissions", std::move(permissions)},
            {"readable_branches", std::move(readable)},
            {"writable_branches", std::move(writable)}, {"merge_targets", std::move(mergeTargets)},
            {"shared_monitor", sharedMonitor}};
}

Json enabledMethods(const ClientContext& client, bool sharedMonitor, bool observationsAvailable,
                    const GatewayCapabilities& capabilities, bool monitorAvailable) {
    const auto has = [&](Permission permission) { return client.permissions.contains(permission); };
    const bool canRead = has(Permission::readProject) || has(Permission::writeBranch) ||
                         has(Permission::writeMain);
    const bool canWrite = has(Permission::writeBranch) || has(Permission::writeMain) ||
                          has(Permission::createBranch);
    const bool canObserve = has(Permission::observe) && observationsAvailable;
    Json methods = Json::array();
    const auto add = [&](std::string_view method, bool allowed) {
        if (allowed) methods.push_back(std::string(method));
    };
    add("branch", has(Permission::createBranch));
    add("edit", canWrite);
    add("commit", canWrite);
    add("merge", has(Permission::merge) && !client.mergeTargets.empty());
    add("rewind", has(Permission::createBranch) && has(Permission::rewind));
    add("history", canRead);
    add("inspect", canRead);
    add("branches", canRead);
    add("diff", canRead);
    add("undo", canWrite);
    add("redo", canWrite);
    add("listen", canObserve && capabilities.audio && capabilities.localFileRefs);
    add("observe", canObserve && capabilities.image && capabilities.localFileRefs);
    add("observation.status", canObserve);
    add("observation.cancel", canObserve);
    add("observation.get", canObserve && capabilities.localFileRefs &&
                          (capabilities.audio || capabilities.image));
    add("gateway.monitor.poll", sharedMonitor && monitorAvailable);
    return methods;
}

void validateIdentity(std::string_view identity) {
    if (identity.empty() || identity.size() > maxIdentityBytes) {
        throw std::invalid_argument("client_identity must contain 1..128 UTF-8 bytes");
    }
    if (identity.find_first_of("\r\n\0", 0, 3) != std::string_view::npos) {
        throw std::invalid_argument("client_identity must not contain control framing characters");
    }
    try {
        (void)Json(std::string(identity)).dump(-1, ' ', false, Json::error_handler_t::strict);
    } catch (...) {
        throw std::invalid_argument("client_identity must be valid UTF-8");
    }
}

} // namespace

struct LocalGateway::Impl {
    struct GrantRecord {
        std::string token;
        std::string clientIdentity;
        uid_t peerUid{};
        ClientContext context;
        GatewayScope scope;
    };
    struct RequestState {
        std::string key;
        Json id;
        bool notification{false};
        std::stop_source cancellation;
        std::atomic<bool> finished{false};
    };


    struct Connection : std::enable_shared_from_this<Connection> {
        explicit Connection(int socketFd, uid_t peer, std::size_t responseLimit)
            : fd(socketFd), peerUid(peer), maxResponseBytes(responseLimit) {}

        std::atomic<int> fd{-1};
        uid_t peerUid{};
        std::size_t maxResponseBytes{};
        std::atomic<bool> closed{false};
        std::atomic<bool> finished{false};
        std::stop_source stop;
        std::mutex socketMutex;
        std::mutex outputMutex;
        std::deque<std::string> output;
        std::size_t outputBytes{};
        std::size_t outputOffset{};
        std::mutex requestsMutex;
        std::map<std::string, std::shared_ptr<RequestState>, std::less<>> requests;
        std::atomic<std::size_t> pendingRequests{0};
        std::string input;
        bool handshaken{false};
        bool sharedMonitor{false};
        std::string grantToken;
        std::string sessionId;
        std::string clientIdentity;
        ClientContext client;
        GatewayCapabilities capabilities;
    };

    struct Worker {
        std::shared_ptr<Connection> connection;
        std::thread thread;
    };

    explicit Impl(GatewayOptions config, GatewayDispatchHandler callback)
        : options(std::move(config)), dispatch(std::move(callback)) {}
    ~Impl() { stop(); }

    GatewayOptions options;
    GatewayDispatchHandler dispatch;
    std::filesystem::path socketPath;
    int listener{-1};
    dev_t socketDevice{};
    ino_t socketInode{};
    std::atomic<bool> running{false};
    std::mutex stopMutex;
    bool stopped{false};
    std::thread acceptThread;
    std::mutex workersMutex;
    std::vector<Worker> workers;
    std::mutex connectionsMutex;
    std::map<std::string, std::shared_ptr<Connection>, std::less<>> connections;
    std::map<std::string, GrantRecord, std::less<>> grants;
    std::mutex monitorMutex;
    std::deque<GatewayMonitorEvent> monitorEvents;
    std::uint64_t nextMonitorSequence{1};

    void startListening() {
        if (!dispatch) throw std::invalid_argument("gateway dispatch handler is required");
        if (options.maxFrameBytes == 0 || options.maxQueuedRequestsPerClient == 0 ||
            options.maxQueuedResponseBytesPerClient == 0 || options.maxConnections == 0) {
            throw std::invalid_argument("gateway limits must be positive");
        }
        if (options.maxQueuedResponseBytesPerClient < 512) {
            throw std::invalid_argument("response queue limit must be at least 512 bytes");
        }
        verifyRuntimeDirectory(options.runtimeDirectory);
        socketPath = options.runtimeDirectory / socketName;
        if (socketPath.native().size() >= sizeof(sockaddr_un::sun_path)) {
            throw std::invalid_argument("gateway socket path exceeds AF_UNIX path limit");
        }
        struct stat existing{};
        if (::lstat(socketPath.c_str(), &existing) == 0) {
            throw std::runtime_error("gateway socket path already exists; refusing to replace it");
        }
        if (errno != ENOENT) throw std::runtime_error("cannot inspect gateway socket path: " + std::string(std::strerror(errno)));

        listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listener < 0) throw std::runtime_error("cannot create Unix gateway socket: " + std::string(std::strerror(errno)));
        try {
            setNonBlocking(listener);
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            const auto pathText = socketPath.string();
            std::memcpy(address.sun_path, pathText.c_str(), pathText.size() + 1);
            if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
                throw std::runtime_error("cannot bind gateway socket: " + std::string(std::strerror(errno)));
            }
            struct stat bound{};
            if (::lstat(socketPath.c_str(), &bound) != 0 || !S_ISSOCK(bound.st_mode) ||
                bound.st_uid != ::getuid()) {
                throw std::runtime_error("bound gateway socket has unsafe ownership");
            }
            socketDevice = bound.st_dev;
            socketInode = bound.st_ino;
            if (::chmod(socketPath.c_str(), 0600) != 0) {
                throw std::runtime_error("cannot secure gateway socket: " + std::string(std::strerror(errno)));
            }
            if (::listen(listener, 16) != 0) {
                throw std::runtime_error("cannot listen on gateway socket: " + std::string(std::strerror(errno)));
            }
            struct stat status{};
            if (::lstat(socketPath.c_str(), &status) != 0 || !S_ISSOCK(status.st_mode) ||
                status.st_uid != ::getuid() || (status.st_mode & 0777) != 0600 ||
                status.st_dev != socketDevice || status.st_ino != socketInode) {
                throw std::runtime_error("gateway socket ownership or permissions are unsafe");
            }
            running.store(true, std::memory_order_release);
            acceptThread = std::thread([this] { acceptLoop(); });
        } catch (...) {
            if (listener >= 0) {
                ::close(listener);
                listener = -1;
            }
            unlinkOwnedSocket();
            throw;
        }
    }

    void unlinkOwnedSocket() noexcept {
        if (socketPath.empty() || socketInode == 0) return;
        struct stat current{};
        if (::lstat(socketPath.c_str(), &current) == 0 && S_ISSOCK(current.st_mode) &&
            current.st_dev == socketDevice && current.st_ino == socketInode && current.st_uid == ::getuid()) {
            (void)::unlink(socketPath.c_str());
        }
        socketInode = 0;
    }

    static void enqueue(const std::shared_ptr<Connection>& connection, const Json& response) {
        if (!connection || connection->closed.load(std::memory_order_acquire)) return;
        std::string bytes;
        try {
            bytes = response.dump(-1, ' ', false, Json::error_handler_t::strict);
            bytes.push_back('\n');
        } catch (...) {
            bytes = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"response serialization failed\"}}\n";
        }
        bool overflow = false;
        {
            std::lock_guard lock(connection->outputMutex);
            if (connection->closed.load(std::memory_order_relaxed)) return;
            if (bytes.size() > connection->maxResponseBytes ||
                connection->outputBytes > connection->maxResponseBytes - bytes.size()) {
                overflow = true;
            } else {
                connection->outputBytes += bytes.size();
                connection->output.push_back(std::move(bytes));
            }
        }
        if (overflow) requestClose(connection);
    }

    static void finishRequest(const std::shared_ptr<Connection>& connection,
                              const std::shared_ptr<RequestState>& request,
                              std::optional<Json> response = std::nullopt) {
        if (!connection || !request) return;
        const bool cancellationReply = response && response->contains("error") &&
            response->at("error").is_object() &&
            response->at("error").value("code", 0) == -32800;
        {
            std::lock_guard lock(connection->requestsMutex);
            if (request->finished.exchange(true, std::memory_order_acq_rel)) return;
            if (cancellationReply) request->cancellation.request_stop();
            const auto found = connection->requests.find(request->key);
            if (found != connection->requests.end() && found->second == request) {
                connection->requests.erase(found);
            }
        }
        connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
        if (response && !request->notification &&
            (!request->cancellation.stop_requested() || cancellationReply) &&
            (!connection->stop.stop_requested() || cancellationReply)) {
            enqueue(connection, *response);
        }
    }
    static void cancelRequest(const std::shared_ptr<Connection>& connection,
                              const Json& cancel, std::string_view idField) {
        const auto id = idFor(cancel);
        try {
            const auto params = cancel.find("params");
            if (params == cancel.end() || !params->is_object()) throw std::invalid_argument("params must be an object");
            const auto target = params->find(idField);
            if (target == params->end() || target->is_null() || target->is_object() || target->is_array()) {
                throw std::invalid_argument("cancellation request id is missing or invalid");
            }
            const auto key = target->dump();
            std::shared_ptr<RequestState> request;
            {
                std::lock_guard lock(connection->requestsMutex);
                const auto found = connection->requests.find(key);
                if (found != connection->requests.end()) request = found->second;
            }
            const bool cancelled = static_cast<bool>(request);
            if (request) {
                finishRequest(connection, request,
                    rpcError(request->id, -32800, "request cancelled", "REQUEST_CANCELLED"));
            }
            if (!id.is_null()) enqueue(connection, rpcResult(id, {{"cancelled", cancelled}}));
        } catch (...) {
            if (!id.is_null()) enqueue(connection, rpcError(id, -32602, "invalid cancellation request"));
        }
    }

    static void requestClose(const std::shared_ptr<Connection>& connection) noexcept {
        if (!connection) return;
        connection->stop.request_stop();
        std::size_t retired = 0;
        {
            std::lock_guard lock(connection->requestsMutex);
            for (auto& [key, request] : connection->requests) {
                (void)key;
                request->cancellation.request_stop();
                if (!request->finished.exchange(true, std::memory_order_acq_rel)) ++retired;
            }
            connection->requests.clear();
        }
        if (retired != 0) connection->pendingRequests.fetch_sub(retired, std::memory_order_acq_rel);
        std::lock_guard lock(connection->socketMutex);
        const auto fd = connection->fd.load(std::memory_order_relaxed);
        if (fd >= 0) (void)::shutdown(fd, SHUT_RDWR);
    }


    void removeConnection(const std::shared_ptr<Connection>& connection) {
        if (!connection) return;
        std::lock_guard lock(connectionsMutex);
        if (!connection->sessionId.empty()) {
            const auto found = connections.find(connection->sessionId);
            if (found != connections.end() && found->second == connection) connections.erase(found);
        } else {
            for (auto it = connections.begin(); it != connections.end();) {
                if (it->second == connection) it = connections.erase(it);
                else ++it;
            }
        }
    }

    void closeConnection(const std::shared_ptr<Connection>& connection) noexcept {
        if (!connection) return;
        requestClose(connection);
        connection->closed.store(true, std::memory_order_release);
        {
            std::lock_guard lock(connection->socketMutex);
            const auto fd = connection->fd.exchange(-1, std::memory_order_acq_rel);
            if (fd >= 0) {
                (void)::shutdown(fd, SHUT_RDWR);
                ::close(fd);
            }
        }
        removeConnection(connection);
        connection->finished.store(true, std::memory_order_release);
    }

    void acceptLoop() {
        while (running.load(std::memory_order_acquire)) {
            pollfd descriptor{listener, POLLIN, 0};
            const auto polled = ::poll(&descriptor, 1, 100);
            if (polled < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (polled == 0 || !(descriptor.revents & POLLIN)) continue;
            while (running.load(std::memory_order_acquire)) {
                const int clientFd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (clientFd < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (!running.load(std::memory_order_acquire)) break;
                    continue;
                }
                ucred credentials{};
                socklen_t credentialSize = sizeof(credentials);
                if (::getsockopt(clientFd, SOL_SOCKET, SO_PEERCRED, &credentials, &credentialSize) != 0 ||
                    credentialSize != sizeof(credentials) ||
                    static_cast<std::uint32_t>(credentials.uid) != options.allowedPeerUid.value_or(::getuid())) {
                    ::close(clientFd);
                    continue;
                }
                auto connection = std::make_shared<Connection>(clientFd, credentials.uid,
                    options.maxQueuedResponseBytesPerClient);
                connection->sessionId = "pending-" + randomHex(16);
                {
                    std::lock_guard lock(connectionsMutex);
                    if (connections.size() >= options.maxConnections) {
                        ::close(clientFd);
                        connection->fd.store(-1, std::memory_order_release);
                        continue;
                    }
                    connections[connection->sessionId] = connection;
                }
                {
                    std::lock_guard lock(workersMutex);
                    reapFinishedWorkers();
                    workers.push_back({connection, std::thread([this, connection] { connectionLoop(connection); })});
                }
            }
        }
    }

    // Called with workersMutex held by acceptLoop; completed thread objects are joined
    // outside the active worker vector so connection churn remains bounded.
    void reapFinishedWorkers() {
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->connection->finished.load(std::memory_order_acquire)) {
                if (it->thread.joinable()) it->thread.join();
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
    }

    void connectionLoop(const std::shared_ptr<Connection>& connection) {
        try {
            std::array<char, 4096> buffer{};
            bool done = false;
            while (!done && running.load(std::memory_order_acquire) &&
                   !connection->closed.load(std::memory_order_acquire)) {
                short events = POLLIN;
                {
                    std::lock_guard lock(connection->outputMutex);
                    if (!connection->output.empty()) events = static_cast<short>(events | POLLOUT);
                }
                const auto fd = connection->fd.load(std::memory_order_acquire);
                if (fd < 0) break;
                pollfd descriptor{fd, events, 0};
                const auto polled = ::poll(&descriptor, 1, 100);
                if (polled < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (polled == 0) continue;
                if (descriptor.revents & (POLLERR | POLLNVAL | POLLHUP)) break;
                if (descriptor.revents & POLLIN) {
                    while (true) {
                        const auto count = ::recv(fd, buffer.data(), buffer.size(), 0);
                        if (count == 0) { done = true; break; }
                        if (count < 0) {
                            if (errno == EINTR) continue;
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            done = true;
                            break;
                        }
                        connection->input.append(buffer.data(), static_cast<std::size_t>(count));
                        if (connection->input.size() > options.maxFrameBytes &&
                            connection->input.find('\n') == std::string::npos) {
                            done = true;
                            break;
                        }
                        while (true) {
                            const auto newline = connection->input.find('\n');
                            if (newline == std::string::npos) break;
                            if (newline > options.maxFrameBytes) { done = true; break; }
                            std::string frame = connection->input.substr(0, newline);
                            connection->input.erase(0, newline + 1);
                            if (!frame.empty() && frame.back() == '\r') frame.pop_back();
                            if (frame.empty()) { done = true; break; }
                            handleFrame(connection, frame);
                            if (connection->closed.load(std::memory_order_acquire)) { done = true; break; }
                        }
                        if (done) break;
                    }
                }
                if (descriptor.revents & POLLOUT) flushOutput(connection);
                if (descriptor.revents & POLLHUP) done = true;
            }
        } catch (...) {
            // A malformed or disconnected peer is isolated to this socket.
        }
        closeConnection(connection);
    }

    void flushOutput(const std::shared_ptr<Connection>& connection) {
        while (!connection->closed.load(std::memory_order_acquire)) {
            std::lock_guard lock(connection->outputMutex);
            if (connection->output.empty()) return;
            auto& front = connection->output.front();
            const auto remaining = front.size() - connection->outputOffset;
            const auto fd = connection->fd.load(std::memory_order_acquire);
            if (fd < 0) return;
            const auto count = ::send(fd, front.data() + connection->outputOffset, remaining, MSG_NOSIGNAL);
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                requestClose(connection);
                return;
            }
            if (count == 0) return;
            const auto sent = static_cast<std::size_t>(count);
            connection->outputOffset += sent;
            connection->outputBytes -= sent;
            if (connection->outputOffset == front.size()) {
                connection->output.pop_front();
                connection->outputOffset = 0;
            }
        }
    }

    void handleFrame(const std::shared_ptr<Connection>& connection, const std::string& frame) {
        Json request;
        try {
            request = Json::parse(frame);
        } catch (const std::exception&) {
            enqueue(connection, rpcError(nullptr, -32700, "parse error"));
            return;
        }
        const auto id = idFor(request);
        if (!validRpcRequest(request)) {
            enqueue(connection, rpcError(id, -32600, "invalid request"));
            return;
        }
        if (request.contains("id") && !request["id"].is_string() &&
            !request["id"].is_number_integer() && !request["id"].is_number_unsigned() &&
            !request["id"].is_null()) {
            enqueue(connection, rpcError(nullptr, -32600, "invalid request id"));
            return;
        }
        const auto method = methodFrom(request);
        if (!connection->handshaken) {
            if (method != "gateway.handshake" || isNotification(request)) {
                enqueue(connection, rpcError(id, -32002, "gateway.handshake is required before other methods", "HANDSHAKE_REQUIRED"));
                return;
            }
            handshake(connection, request);
            return;
        }
        if (method == "gateway.handshake") {
            enqueue(connection, rpcError(id, -32600, "handshake may only be performed once", "ALREADY_HANDSHAKEN"));
            return;
        }
        if (method == "$/cancelRequest") {
            cancelRequest(connection, request, "id");
            return;
        }
        if (method == "notifications/cancelled") {
            cancelRequest(connection, request, "requestId");
            return;
        }
        if (isForbiddenMethod(method)) {
            enqueue(connection, rpcError(id, -32601, "method not available through the local gateway", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "gateway.monitor.poll") {
            if (!isNotification(request)) pollMonitor(connection, request);
            return;
        }
        if (isObservationMethod(method)) {
            if (!options.observationsAvailable) {
                enqueue(connection, rpcError(id, -32601, "observation provider is not installed", "METHOD_NOT_AVAILABLE"));
                return;
            }
            if (const auto missing = methodCapabilityMissing(method, connection->capabilities)) {
                enqueue(connection, capabilityRequiredError(id, *missing));
                return;
            }
        }
        const auto pending = connection->pendingRequests.fetch_add(1, std::memory_order_acq_rel);
        if (pending >= options.maxQueuedRequestsPerClient) {
            connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
            enqueue(connection, rpcError(id, -32005, "too many queued requests", "QUEUE_FULL"));
            return;
        }
        auto state = std::make_shared<RequestState>();
        state->notification = isNotification(request);
        state->id = id;
        state->key = state->notification ? "notification-" + randomHex(8) : id.dump();
        bool duplicateId = false;
        bool stopping = false;
        {
            std::lock_guard lock(connection->requestsMutex);
            stopping = connection->stop.stop_requested() || connection->closed.load(std::memory_order_acquire);
            duplicateId = !stopping && connection->requests.contains(state->key);
            if (!stopping && !duplicateId) connection->requests.emplace(state->key, state);
        }
        if (stopping) {
            connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
            if (!state->notification) enqueue(connection, rpcError(id, -32002, "gateway is stopping", "STOPPING"));
            return;
        }
        if (duplicateId) {
            connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
            enqueue(connection, rpcError(id, -32600, "request id is already in flight"));
            return;
        }
        std::weak_ptr<Connection> weak = connection;
        const auto capabilities = connection->capabilities;
        GatewayCompletion completion = [weak, state, id, capabilities](Json response) mutable {
            auto live = weak.lock();
            if (!live) return;
            if (!response.is_object() || !response.contains("jsonrpc") ||
                !response["jsonrpc"].is_string() || response["jsonrpc"] != "2.0") {
                response = rpcError(id, -32603, "host dispatch returned an invalid response");
            }
            if (const auto missing = missingMediaCapability(response, capabilities)) {
                response = mediaCapabilityError(id, *missing);
            }
            response["jsonrpc"] = "2.0";
            response["id"] = id;
            finishRequest(live, state, std::move(response));
        };
        try {
            dispatch(request, connection->client, state->cancellation.get_token(), std::move(completion));
        } catch (const std::exception& error) {
            finishRequest(connection, state, rpcError(id, -32603, error.what()));
        } catch (...) {
            finishRequest(connection, state, rpcError(id, -32603, "host dispatch failed"));
        }
    }

    void handshake(const std::shared_ptr<Connection>& connection, const Json& request) {
        const auto id = idFor(request);
        try {
            const auto params = request.find("params");
            if (params == request.end() || !params->is_object()) throw std::invalid_argument("params must be an object");
            const auto version = params->find("api_version");
            if (version == params->end() || !version->is_number_integer() ||
                version->get<std::int64_t>() != localGatewayApiVersion) {
                enqueue(connection, rpcError(id, -32001, "unsupported local gateway API version", "UNSUPPORTED_API_VERSION"));
                return;
            }
            const auto identity = paramString(*params, "client_identity");
            validateIdentity(identity);
            const auto grantIt = params->find("grant");
            const std::string token = grantIt == params->end() ? std::string{} :
                (grantIt->is_string() ? grantIt->get<std::string>() : throw std::invalid_argument("grant must be a string"));

            ClientContext context;
            GatewayCapabilities negotiated;
            bool sharedMonitor = false;
            if (token.empty()) {
                context = defaultClient("gateway-" + randomHex(16));
                negotiated = negotiatedCapabilities(*params, options.capabilities, nullptr);
            } else {
                std::lock_guard lock(connectionsMutex);
                const auto grant = grants.find(token);
                if (grant == grants.end() || grant->second.peerUid != connection->peerUid ||
                    grant->second.clientIdentity != identity) {
                    enqueue(connection, rpcError(id, -32003, "grant is invalid, revoked, or out of scope", "INVALID_GRANT"));
                    return;
                }
                context = grant->second.context;
                negotiated = negotiatedCapabilities(*params, options.capabilities, &grant->second.scope);
                sharedMonitor = grant->second.scope.sharedMonitor;
                connection->grantToken = token;
            }
            connection->clientIdentity = identity;
            connection->client = std::move(context);
            connection->capabilities = negotiated;
            connection->sharedMonitor = sharedMonitor;
            const auto pendingSessionId = connection->sessionId;
            connection->sessionId = "session-" + randomHex(16);
            connection->handshaken = true;
            {
                std::lock_guard lock(connectionsMutex);
                const auto pending = connections.find(pendingSessionId);
                if (pending != connections.end() && pending->second == connection) connections.erase(pending);
                connections[connection->sessionId] = connection;
            }
            const Json methods = enabledMethods(connection->client, sharedMonitor,
                options.observationsAvailable, connection->capabilities,
                options.monitorEventCapacity > 0);
            Json methodVersions = Json::object();
            for (const auto& name : methods) methodVersions[name.get<std::string>()] = 1;
            enqueue(connection, rpcResult(id, {
                {"api_version", localGatewayApiVersion},
                {"protocol", {{"name", "divisi.local-jsonrpc"}, {"version", localGatewayApiVersion},
                              {"framing", "newline-delimited-utf8"}}},
                {"session_id", connection->sessionId}, {"client_id", connection->client.clientId},
                {"capabilities", capabilitiesJson(connection->capabilities)},
                {"scope", scopeJson(connection->client, sharedMonitor)},
                {"methods", methods}, {"method_versions", std::move(methodVersions)},
            }));
        } catch (const std::exception& error) {
            enqueue(connection, rpcError(id, -32602, error.what(), "INVALID_HANDSHAKE"));
        }
    }

    void pollMonitor(const std::shared_ptr<Connection>& connection, const Json& request) {
        const auto id = idFor(request);
        if (!connection->sharedMonitor) {
            enqueue(connection, rpcError(id, -32004, "shared monitoring is not granted", "PERMISSION_DENIED"));
            return;
        }
        if (options.monitorEventCapacity == 0) {
            enqueue(connection, rpcError(id, -32004, "monitor event storage is disabled", "MONITOR_UNAVAILABLE"));
            return;
        }
        try {
            const auto params = request.value("params", Json::object());
            if (!params.is_object()) throw std::invalid_argument("params must be an object");
            const auto after = paramSequence(params);
            const auto limit = paramLimit(params, "limit", 100);
            Json events = Json::array();
            std::uint64_t next = after;
            bool lost = false;
            std::size_t responseBytes = 0;
            const auto responseLimit = options.maxQueuedResponseBytesPerClient;
            const auto idBytes = id.dump(-1, ' ', false, Json::error_handler_t::strict).size();
            const std::size_t responseBudget = responseLimit > 256 && idBytes < responseLimit - 256
                ? responseLimit - 256 - idBytes : 0;
            {
                std::lock_guard lock(monitorMutex);
                if (!monitorEvents.empty() &&
                    after + (after != std::numeric_limits<std::uint64_t>::max() ? 1 : 0) <
                        monitorEvents.front().sequence) {
                    lost = true;
                }
                for (const auto& event : monitorEvents) {
                    if (event.sequence <= after) continue;
                    if (events.size() >= limit) break;
                    const auto encoded = event.event.dump(-1, ' ', false, Json::error_handler_t::strict);
                    const auto itemBytes = encoded.size() + 64;
                    if (itemBytes > responseBudget - std::min(responseBytes, responseBudget)) break;
                    responseBytes += itemBytes;
                    events.push_back({{"sequence", event.sequence}, {"event", event.event}});
                    next = event.sequence;
                }
                if (events.empty() && !monitorEvents.empty() && after < monitorEvents.back().sequence && lost) {
                    next = monitorEvents.front().sequence - 1;
                }
            }
            auto response = rpcResult(id, {{"events", std::move(events)},
                {"next_sequence", next}, {"lost_events", lost}});
            if (const auto missing = missingMediaCapability(response, connection->capabilities)) {
                response = mediaCapabilityError(id, *missing);
            }
            enqueue(connection, response);
        } catch (const std::exception& error) {
            enqueue(connection, rpcError(id, -32602, error.what(), "INVALID_PARAMS"));
        }
    }

    GatewayGrant issueGrant(std::string identity, GatewayScope scope) {
        validateIdentity(identity);
        const auto token = randomHex(32);
        const auto stableClientId = "gateway-grant-" + randomHex(16);
        ClientContext context;
        context.clientId = stableClientId;
        context.trustedUser = false;
        context.permissions = std::move(scope.permissions);
        context.readableBranches = scope.readableBranches;
        context.writableBranches = scope.writableBranches;
        context.mergeTargets = scope.mergeTargets;
        const auto uid = options.allowedPeerUid.value_or(::getuid());
        {
            std::lock_guard lock(connectionsMutex);
            grants.emplace(token, GrantRecord{token, identity, static_cast<uid_t>(uid),
                                               std::move(context), std::move(scope)});
        }
        return {token, std::move(identity)};
    }

    bool revokeGrant(std::string_view token) {
        std::vector<std::shared_ptr<Connection>> victims;
        {
            std::lock_guard lock(connectionsMutex);
            const auto found = grants.find(token);
            if (found == grants.end()) return false;
            grants.erase(found);
            for (const auto& [session, connection] : connections) {
                (void)session;
                if (connection->grantToken == token) victims.push_back(connection);
            }
        }
        for (const auto& connection : victims) requestClose(connection);
        return true;
    }

    void publish(Json event) {
        if (options.monitorEventCapacity == 0) return;
        const auto maximumEventBytes = std::min<std::size_t>(
            {options.maxFrameBytes, options.maxQueuedResponseBytesPerClient / 4, 64U * 1024U});
        if (maximumEventBytes == 0) return;
        try {
            if (event.dump(-1, ' ', false, Json::error_handler_t::strict).size() > maximumEventBytes) return;
        } catch (...) {
            return;
        }
        std::lock_guard lock(monitorMutex);
        if (nextMonitorSequence == std::numeric_limits<std::uint64_t>::max()) return;
        monitorEvents.push_back({nextMonitorSequence++, std::move(event)});
        while (monitorEvents.size() > options.monitorEventCapacity) monitorEvents.pop_front();
    }

    void stop() noexcept {
        std::lock_guard stopLock(stopMutex);
        if (stopped) return;
        stopped = true;
        running.store(false, std::memory_order_release);
        if (listener >= 0) (void)::shutdown(listener, SHUT_RDWR);
        if (acceptThread.joinable()) acceptThread.join();
        if (listener >= 0) {
            ::close(listener);
            listener = -1;
        }
        {
            std::lock_guard lock(connectionsMutex);
            for (const auto& [session, connection] : connections) {
                (void)session;
                requestClose(connection);
            }
        }
        std::vector<Worker> localWorkers;
        {
            std::lock_guard lock(workersMutex);
            localWorkers.swap(workers);
        }
        for (auto& worker : localWorkers) {
            if (worker.thread.joinable() && worker.thread.get_id() != std::this_thread::get_id()) worker.thread.join();
        }
        unlinkOwnedSocket();
    }
};

LocalGateway::LocalGateway(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LocalGateway::LocalGateway(LocalGateway&&) noexcept = default;
LocalGateway& LocalGateway::operator=(LocalGateway&& other) noexcept {
    if (this != &other) {
        stop();
        impl_ = std::move(other.impl_);
    }
    return *this;
}
LocalGateway::~LocalGateway() { stop(); }

std::unique_ptr<LocalGateway> LocalGateway::start(GatewayOptions options,
                                                  GatewayDispatchHandler dispatch) {
    auto impl = std::make_unique<Impl>(std::move(options), std::move(dispatch));
    impl->startListening();
    return std::unique_ptr<LocalGateway>(new LocalGateway(std::move(impl)));
}

void LocalGateway::stop() noexcept {
    if (impl_) impl_->stop();
}

std::filesystem::path LocalGateway::socketPath() const {
    return impl_ ? impl_->socketPath : std::filesystem::path{};
}

GatewayGrant LocalGateway::issueGrant(std::string clientIdentity, GatewayScope scope) {
    if (!impl_ || !impl_->running.load(std::memory_order_acquire)) throw std::runtime_error("gateway is not running");
    return impl_->issueGrant(std::move(clientIdentity), std::move(scope));
}

bool LocalGateway::revokeGrant(std::string_view token) {
    return impl_ && impl_->revokeGrant(token);
}

void LocalGateway::publishMonitorEvent(nlohmann::json event) {
    if (impl_) impl_->publish(std::move(event));
}

} // namespace divisi
