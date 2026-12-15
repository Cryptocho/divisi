#include <divisi/gateway.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <iterator>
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
#include <tuple>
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

Json capabilityMissingError(const Json& id, std::string capability) {
    auto response = rpcError(id, -32006, "method requires a capability not negotiated", "CAPABILITY_MISSING");
    response["error"]["data"]["capability"] = std::move(capability);
    return response;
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
        throw std::invalid_argument("all legacy handshake capability flags are required booleans");
    }
    if (const auto inlineMedia = found->find("inline_media"); inlineMedia != found->end()) {
        if (!inlineMedia->is_boolean()) throw std::invalid_argument("inline_media must be a boolean");
        declared.inlineMedia = inlineMedia->get<bool>();
    }
    const auto scopeCaps = scope ? scope->media : GatewayCapabilities{true, true, true, true, false};
    if (!declared.structuredData || !server.structuredData || !scopeCaps.structuredData) {
        throw std::invalid_argument("structured_data is required for JSON-RPC");
    }
    const auto allow = [&](bool client, bool host, bool scopeFlag) { return client && host && scopeFlag; };
    return {allow(declared.audio, server.audio, scopeCaps.audio),
            allow(declared.image, server.image, scopeCaps.image),
            allow(declared.structuredData, server.structuredData, scopeCaps.structuredData),
            allow(declared.localFileRefs, server.localFileRefs, scopeCaps.localFileRefs),
            allow(declared.inlineMedia, server.inlineMedia, scopeCaps.inlineMedia)};
}

Json capabilitiesJson(const GatewayCapabilities& capabilities) {
    return {{"audio", capabilities.audio}, {"image", capabilities.image},
            {"structured_data", capabilities.structuredData},
            {"local_file_refs", capabilities.localFileRefs},
            {"inline_media", capabilities.inlineMedia}};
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

std::uint64_t paramUnsigned64(const Json& params, std::string_view key) {
    if (!params.is_object()) throw std::invalid_argument("params must be an object");
    const auto found = params.find(key);
    if (found == params.end() || (!found->is_number_unsigned() && !found->is_number_integer())) {
        throw std::invalid_argument(std::string(key) + " must be a non-negative integer");
    }
    if (found->is_number_unsigned()) return found->get<std::uint64_t>();
    const auto value = found->get<std::int64_t>();
    if (value < 0) throw std::invalid_argument(std::string(key) + " must be a non-negative integer");
    return static_cast<std::uint64_t>(value);
}

std::size_t inlineChunkBudget(const GatewayOptions& options) {
    const auto budget = std::min(options.maxFrameBytes, options.maxQueuedResponseBytesPerClient);
    return budget > 4096 ? ((budget - 4096) * 3 / 4) : 0;
}

bool isForbiddenMethod(std::string_view method) {
    return method == "script" || method.starts_with("script.") ||
           method == "python" || method.starts_with("python.") ||
           method == "export" || method.starts_with("export.") || method.ends_with(".export") ||
           method == "saveAs" || method == "save_as" ||
           method.ends_with(".saveAs") || method.ends_with(".save_as");
}

bool isObservationMethod(std::string_view method) {
    return method == "listen" || method == "observe" ||
           method == "analyze" || method == "compare";
}

bool isTapMethod(std::string_view method) {
    return method == "tap.start" || method == "tap.poll" || method == "tap.cancel";
}

bool isMetricObject(const Json& value) {
    if (value.is_number()) return true;
    if (value.is_array()) {
        return std::any_of(value.begin(), value.end(), [](const Json& item) { return isMetricObject(item); });
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (isMetricObject(it.value())) return true;
        }
    }
    return false;
}

bool isErrorPayloadField(std::string_view key) {
    return key == "error" || key == "errors" || key == "error_data" ||
           key == "failure" || key == "failures";
}

bool containsStructuredMetrics(const Json& value) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (isErrorPayloadField(it.key())) continue;
            if ((it.key() == "metrics" || it.key() == "level") && isMetricObject(it.value())) return true;
            if (containsStructuredMetrics(it.value())) return true;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) if (containsStructuredMetrics(item)) return true;
    }
    return false;
}

std::optional<std::size_t> base64DecodedLength(std::string_view data) {
    if (data.empty()) return std::size_t{0};
    if (data.size() % 4 != 0) return std::nullopt;
    std::size_t padding = 0;
    if (data.back() == '=') ++padding;
    if (data.size() > 1 && data[data.size() - 2] == '=') ++padding;
    for (std::size_t i = 0; i < data.size() - padding; ++i) {
        const auto ch = static_cast<unsigned char>(data[i]);
        const bool valid = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                           (ch >= '0' && ch <= '9') || ch == '+' || ch == '/';
        if (!valid) return std::nullopt;
    }
    for (std::size_t i = data.size() - padding; i < data.size(); ++i) {
        if (data[i] != '=') return std::nullopt;
    }
    return data.size() / 4 * 3 - padding;
}

std::string_view deliveryName(GatewayModalityDelivery delivery) {
    switch (delivery) {
    case GatewayModalityDelivery::notRequested: return "not_requested";
    case GatewayModalityDelivery::metricsOnly: return "metrics_only";
    case GatewayModalityDelivery::generatedNotDelivered: return "generated_not_delivered";
    case GatewayModalityDelivery::localReferenceProvided: return "local_reference_provided";
    case GatewayModalityDelivery::chunksDelivered: return "chunks_delivered";
    }
    return "not_requested";
}

void recordDelivery(GatewayModalityDelivery& current, GatewayModalityDelivery next) {
    if (next == GatewayModalityDelivery::notRequested) return;
    if (current == GatewayModalityDelivery::chunksDelivered ||
        current == GatewayModalityDelivery::localReferenceProvided) return;
    if (next == GatewayModalityDelivery::chunksDelivered ||
        next == GatewayModalityDelivery::localReferenceProvided ||
        current == GatewayModalityDelivery::notRequested ||
        current == GatewayModalityDelivery::metricsOnly) current = next;
}

bool isPathField(std::string_view key) {
    return key == "path" || key == "file_path" || key == "absolute_path" ||
           key == "artifact_path" || key == "source_path" || key == "directory";
}

bool isBinaryField(std::string_view key) {
    return key == "data_base64" || key == "base64" || key == "bytes" ||
           key == "binary_data";
}

bool isNonNegativeInteger(const Json& value) {
    if (value.is_number_unsigned()) return true;
    return value.is_number_integer() && value.get<std::int64_t>() >= 0;
}

void scrubAbsolutePathText(Json& value) {
    if (!value.is_string()) return;
    std::string text = value.get<std::string>();
    const auto uri = text.find("file://");
    if (uri != std::string::npos) {
        text.replace(uri, std::string::npos, "[redacted]");
        value = std::move(text);
        return;
    }
    std::size_t slash = text.find('/');
    while (slash != std::string::npos) {
        if (slash == 0 || std::isspace(static_cast<unsigned char>(text[slash - 1])) ||
            text[slash - 1] == ':' || text[slash - 1] == '=' ||
            text[slash - 1] == '(' || text[slash - 1] == '"') {
            text.replace(slash, std::string::npos, "[redacted]");
            value = std::move(text);
            return;
        }
        slash = text.find('/', slash + 1);
    }
}

void sanitizeJsonPaths(Json& value, const GatewayCapabilities& capabilities,
                       GatewayModalityActivity& modality, bool allowInlineChunk = false,
                       bool trustedObservationResult = false,
                       bool allowLegacyMedia = false,
                       bool allowSingleResultWrapper = false,
                       bool singleResultWrapperContext = false,
                       bool legacyMediaContext = false,
                       bool artifactListContext = false) {
    if (value.is_object()) {
        const auto mimeIt = value.find("mime_type");
        const auto mimeAlt = value.find("mime");
        const Json* mimeValue = mimeIt != value.end() ? &*mimeIt :
                                (mimeAlt != value.end() ? &*mimeAlt : nullptr);
        const std::string mime = mimeValue && mimeValue->is_string()
            ? mimeValue->get<std::string>() : std::string{};
        const bool conflictingMime = mimeIt != value.end() && mimeAlt != value.end() &&
            (!mimeIt->is_string() || !mimeAlt->is_string() || *mimeIt != *mimeAlt);
        const bool audio = mime.starts_with("audio/");
        const bool image = mime.starts_with("image/");
        const auto pathIt = value.find("path");
        const bool hasPath = pathIt != value.end() && pathIt->is_string() && !pathIt->get<std::string>().empty();
        const auto artifactIdIt = value.find("artifact_id");
        bool hasArtifactId = false;
        if (artifactIdIt != value.end() && artifactIdIt->is_string()) {
            const auto& artifactId = artifactIdIt->get_ref<const std::string&>();
            hasArtifactId = !artifactId.empty() && artifactId.size() <= maxIdentityBytes &&
                            artifactId != "." && artifactId != ".." &&
                            artifactId.find_first_of("/\\\r\n") == std::string::npos &&
                            artifactId.find('\0') == std::string::npos;
        }
        const bool trustedDescriptor = !conflictingMime && trustedObservationResult &&
                                       hasArtifactId &&
                                       (legacyMediaContext || artifactListContext) && (audio || image);
        const bool allowedPath = hasPath && trustedDescriptor && capabilities.localFileRefs &&
                                 ((audio && capabilities.audio) || (image && capabilities.image));
        const bool hasArtifact = hasPath || hasArtifactId || value.contains("sha256") ||
                                 value.contains("size_bytes") || value.contains("bytes") ||
                                 value.contains("data_base64");
        if (trustedDescriptor && hasArtifact) {
            if (audio) {
                recordDelivery(modality.audioDelivery, allowedPath ?
                    GatewayModalityDelivery::localReferenceProvided :
                    GatewayModalityDelivery::generatedNotDelivered);
            } else if (image) {
                recordDelivery(modality.imageDelivery, allowedPath ?
                    GatewayModalityDelivery::localReferenceProvided :
                    GatewayModalityDelivery::generatedNotDelivered);
            }
        }
        for (auto it = value.begin(); it != value.end();) {
            if (it.key() == "bytes" && isNonNegativeInteger(it.value()) &&
                (audio || image || artifactListContext)) {
                ++it;
                continue;
            }
            if (isPathField(it.key()) && !(it.key() == "path" && allowedPath)) {
                it = value.erase(it);
                continue;
            }
            if (isBinaryField(it.key())) {
                if (!allowInlineChunk) it = value.erase(it);
                else ++it;
                continue;
            }
            if (it.key() != "path") {
                const bool childTrustedObservationResult =
                    trustedObservationResult && !isErrorPayloadField(it.key());
                const bool childLegacyMedia = childTrustedObservationResult &&
                    (legacyMediaContext || (allowLegacyMedia && it.key() == "media") ||
                     (singleResultWrapperContext && it.key() == "media"));
                const bool childSingleResultWrapper =
                    childTrustedObservationResult && allowSingleResultWrapper && it.key() == "result";
                const bool childArtifactList =
                    it.key() == "artifacts" || it.key() == "views";
                sanitizeJsonPaths(it.value(), capabilities, modality, allowInlineChunk,
                                  childTrustedObservationResult, false, false,
                                  childSingleResultWrapper, childLegacyMedia, childArtifactList);
            }
            ++it;
        }
    } else if (value.is_array()) {
        for (auto& item : value) {
            sanitizeJsonPaths(item, capabilities, modality, allowInlineChunk,
                              trustedObservationResult, false, false,
                              false, legacyMediaContext, artifactListContext);
        }
    } else {
        scrubAbsolutePathText(value);
    }
}
GatewayCapabilities deliveryCapabilities(GatewayCapabilities negotiated,
                                         const ClientContext& client) {
    negotiated.audio = negotiated.audio && client.audioMediaAllowed;
    negotiated.image = negotiated.image && client.imageMediaAllowed;
    negotiated.inlineMedia = negotiated.inlineMedia && client.inlineMediaAllowed;
    negotiated.localFileRefs = negotiated.localFileRefs && client.localFileRefsAllowed;
    return negotiated;
}

void addModalityActivity(Json& result, const GatewayModalityActivity& activity) {
    if (!result.is_object()) return;
    Json value = Json::object();
    if (const auto found = result.find("modality_activity");
        found != result.end() && found->is_object()) value = *found;
    value["audio"] = deliveryName(activity.audioDelivery);
    value["image"] = deliveryName(activity.imageDelivery);
    value["metrics"] = activity.metricsDelivered ? "metrics_only" : "not_requested";
    value["metrics_delivered"] = activity.metricsDelivered;
    value["heard"] = false;
    value["listening_confirmed"] = false;
    result["modality_activity"] = std::move(value);
}

void mergeProviderModality(const Json& value, GatewayModalityActivity& activity) {
    if (value.is_object()) {
        if (const auto found = value.find("modality_activity");
            found != value.end() && found->is_object()) {
            const auto merge = [&](std::string_view key, GatewayModalityDelivery& target) {
                const auto state = found->find(key);
                if (state == found->end() || !state->is_string()) return;
                const auto name = state->get<std::string>();
                if (name == "generated" || name == "generated_not_delivered") {
                    recordDelivery(target, GatewayModalityDelivery::generatedNotDelivered);
                } else if (name == "metrics_only") {
                    recordDelivery(target, GatewayModalityDelivery::metricsOnly);
                }
            };
            merge("audio", activity.audioDelivery);
            merge("image", activity.imageDelivery);
        }
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!isErrorPayloadField(it.key())) mergeProviderModality(it.value(), activity);
        }
    } else if (value.is_array()) {
        for (const auto& item : value) mergeProviderModality(item, activity);
    }
}

bool monitorEventVisibleToClient(const Json& value, const ClientContext& client,
                                 std::string_view key = {}) {
    const auto allowedBranch = [&](const Json& branch) {
        return branch.is_string() && client.readableBranches.contains(branch.get<std::string>());
    };
    const auto isRevisionField = [](std::string_view field) {
        return field.find("revision") != std::string_view::npos;
    };
    const bool branchField = key == "branch" || key == "branch_id" || key == "branch_name" ||
                             key == "source_branch" || key == "target_branch" ||
                             key == "active_branch" || key == "merge_target";
    if (branchField && !allowedBranch(value)) return false;
    if ((key == "branches" || key == "readable_branches" || key == "writable_branches" ||
         key == "merge_targets" || key == "branch_names") && value.is_array()) {
        for (const auto& branch : value) if (!allowedBranch(branch)) return false;
    }
    if (value.is_object()) {
        bool hasRevision = false;
        bool hasBoundBranch = false;
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (isRevisionField(it.key()) && !it.value().is_null()) hasRevision = true;
            if ((it.key() == "branch" || it.key() == "branch_id" || it.key() == "branch_name" ||
                 it.key() == "source_branch" || it.key() == "target_branch" ||
                 it.key() == "active_branch" || it.key() == "merge_target") &&
                allowedBranch(it.value())) hasBoundBranch = true;
        }
        if (hasRevision && !hasBoundBranch) return false;
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!monitorEventVisibleToClient(it.value(), client, it.key())) return false;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) if (!monitorEventVisibleToClient(item, client)) return false;
    }
    return true;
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
    context.sharedMonitor = false;
    context.audioMediaAllowed = false;
    context.permissions = {Permission::readProject, Permission::createBranch,
                           Permission::writeBranch, Permission::rewind, Permission::observe};
    context.readableBranches.insert("main");
    return context;
}
std::string_view liveEditOperationName(LiveEditOperation operation) {
    switch (operation) {
    case LiveEditOperation::parameterSet: return "parameter.set";
    case LiveEditOperation::automationPoints: return "automation.points";
    case LiveEditOperation::trackNotes: return "track.notes";
    }
    return {};
}

Json liveEditScopeJson(const LiveEditScope& scope) {
    Json operations = Json::array();
    for (const auto operation : scope.operations) {
        operations.push_back(std::string(liveEditOperationName(operation)));
    }
    const auto timeJson = [](const std::optional<MusicalTime>& time) -> Json {
        if (!time) return nullptr;
        return {{"numerator", time->numerator}, {"denominator", time->denominator}};
    };
    return {{"branch", scope.branch}, {"track_id", scope.trackId},
            {"device_id", scope.deviceId ? Json(*scope.deviceId) : Json(nullptr)},
            {"parameter_id", scope.parameterId ? Json(*scope.parameterId) : Json(nullptr)},
            {"start_qn", timeJson(scope.startQn)}, {"end_qn", timeJson(scope.endQn)},
            {"operations", std::move(operations)}};
}

std::optional<MusicalTime> gatewayTimeFromJson(const Json& value) {
    try {
        if (value.is_number_integer()) return MusicalTime{value.get<std::int64_t>()};
        if (!value.is_object() || !value.contains("numerator") ||
            !value.contains("denominator") ||
            !value.at("numerator").is_number_integer() ||
            !value.at("denominator").is_number_integer()) return std::nullopt;
        return MusicalTime{value.at("numerator").get<std::int64_t>(),
                           value.at("denominator").get<std::int64_t>()};
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<LiveEditChange> parseLiveEditChange(const Json& value,
                                                   const LiveEditScope& scope) {
    if (!value.is_object() || !value.contains("branch") ||
        !value.at("branch").is_string() || value.at("branch") != scope.branch ||
        !value.contains("track_id") || !value.at("track_id").is_string() ||
        value.at("track_id") != scope.trackId ||
        !value.contains("operations") || !value.at("operations").is_array() ||
        value.at("operations").empty()) return std::nullopt;
    const auto optionalId = [&](std::string_view key) -> std::optional<std::string> {
        const auto found = value.find(std::string(key));
        if (found == value.end() || found->is_null()) return std::nullopt;
        if (!found->is_string()) throw std::invalid_argument("invalid live-edit activity id");
        return found->get<std::string>();
    };
    LiveEditChange change;
    change.branch = scope.branch;
    change.trackId = scope.trackId;
    try {
        change.deviceId = optionalId("device_id");
        change.parameterId = optionalId("parameter_id");
    } catch (...) {
        return std::nullopt;
    }
    if (change.deviceId != scope.deviceId || change.parameterId != scope.parameterId) {
        return std::nullopt;
    }
    for (const auto& item : value.at("operations")) {
        if (!item.is_string()) return std::nullopt;
        const auto label = item.get<std::string>();
        std::optional<LiveEditOperation> operation;
        if (label == "parameter.set") operation = LiveEditOperation::parameterSet;
        else if (label == "automation.points") operation = LiveEditOperation::automationPoints;
        else if (label == "track.notes") operation = LiveEditOperation::trackNotes;
        if (!operation || !scope.operations.contains(*operation) ||
            !change.operations.insert(*operation).second) return std::nullopt;
    }
    const auto readTime = [&](std::string_view key, std::optional<MusicalTime>& target) {
        const auto found = value.find(std::string(key));
        if (found == value.end() || found->is_null()) {
            target.reset();
            return true;
        }
        target = gatewayTimeFromJson(*found);
        return target.has_value();
    };
    if (!readTime("start_qn", change.startQn) || !readTime("end_qn", change.endQn) ||
        change.startQn.has_value() != change.endQn.has_value()) return std::nullopt;
    if (scope.startQn && (!change.startQn || !change.endQn)) return std::nullopt;
    if (change.startQn &&
        (change.startQn->numerator < 0 || change.endQn->numerator < 0 ||
         *change.startQn > *change.endQn ||
         (scope.startQn &&
          (*change.startQn < *scope.startQn || *change.endQn > *scope.endQn)))) {
        return std::nullopt;
    }
    return change;
}
GatewayScope clampAnonymousScope(GatewayScope scope) {
    scope.permissions.erase(Permission::writeMain);
    scope.permissions.erase(Permission::merge);
    scope.permissions.erase(Permission::importAssets);
    scope.permissions.erase(Permission::render);
    scope.permissions.erase(Permission::execute);
    scope.permissions.erase(Permission::observe);
    scope.writableBranches.erase("main");
    scope.mergeTargets.clear();
    scope.sharedMonitor = false;
    scope.jobAuthority.reset();
    scope.jobRevocation.reset();
    scope.liveEditScope.reset();
    scope.media = GatewayCapabilities{false, false, true, false, false};
    return scope;
}

ClientContext defaultScopedClient(std::string clientId, const GatewayScope& scope) {
    ClientContext context;
    context.clientId = std::move(clientId);
    context.trustedUser = false;
    context.sharedMonitor = false;
    context.audioMediaAllowed = false;
    context.permissions = scope.permissions;
    context.readableBranches = scope.readableBranches;
    context.writableBranches = scope.writableBranches;
    context.mergeTargets.clear();
    context.liveEditScope = scope.liveEditScope;
    context.jobAuthority.reset();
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
    case Permission::render: return "render";
    case Permission::execute: return "execute";
    }
    return "unknown";
}

Json scopeJson(const ClientContext& client) {
    Json permissions = Json::array();
    Json readable = Json::array();
    Json writable = Json::array();
    Json mergeTargets = Json::array();
    for (const auto permission : client.permissions) permissions.push_back(std::string(permissionName(permission)));
    for (const auto& branch : client.readableBranches) readable.push_back(branch);
    for (const auto& branch : client.writableBranches) writable.push_back(branch);
    for (const auto& branch : client.mergeTargets) mergeTargets.push_back(branch);
    Json liveEdit = nullptr;
    if (client.liveEditScope) liveEdit = liveEditScopeJson(*client.liveEditScope);
    return {{"trusted_user", client.trustedUser}, {"permissions", std::move(permissions)},
            {"readable_branches", std::move(readable)},
            {"writable_branches", std::move(writable)}, {"merge_targets", std::move(mergeTargets)},
            {"live_edit_scope", std::move(liveEdit)},
            {"shared_monitor", client.sharedMonitor},
            {"audio_media_allowed", client.audioMediaAllowed},
            {"image_media_allowed", client.imageMediaAllowed},
            {"inline_media_allowed", client.inlineMediaAllowed},
            {"local_file_refs_allowed", client.localFileRefsAllowed}};
}

bool hasPermission(const ClientContext& client, Permission permission) {
    return client.permissions.contains(permission);
}

bool hasJobAuthority(const ClientContext& client) {
    return client.jobAuthority && !client.jobAuthority->revoked();
}

bool canRender(const ClientContext& client, const GatewayOptions& options) {
    return options.renderAvailable && hasPermission(client, Permission::render) &&
           !client.readableBranches.empty() && hasJobAuthority(client) &&
           client.jobAuthority->exportAllowed();
}

bool canExecute(const ClientContext& client, const GatewayOptions& options) {
    if (client.liveEditScope) return false;
    const bool mainWritable = hasPermission(client, Permission::writeMain) &&
        (client.writableBranches.empty() || client.writableBranches.contains("main"));
    const bool explicitBranchWritable = hasPermission(client, Permission::writeBranch) &&
        !client.writableBranches.empty();
    const bool ownedBranchWritable = hasPermission(client, Permission::writeBranch) &&
        hasPermission(client, Permission::createBranch);
    return options.executeAvailable && hasPermission(client, Permission::execute) &&
           hasJobAuthority(client) && client.jobAuthority->scriptAllowed() &&
           (mainWritable || explicitBranchWritable || ownedBranchWritable);
}

Json enabledMethods(const ClientContext& client, const GatewayCapabilities& capabilities,
                    const GatewayOptions& options) {
    const bool canRead = !client.readableBranches.empty() &&
        (hasPermission(client, Permission::readProject) ||
         hasPermission(client, Permission::writeBranch) ||
         hasPermission(client, Permission::writeMain));
    const bool scopedLiveEdit = static_cast<bool>(client.liveEditScope);
    const bool canWrite = scopedLiveEdit
        ? (hasPermission(client, Permission::writeBranch) ||
           hasPermission(client, Permission::writeMain))
        : (hasPermission(client, Permission::writeBranch) ||
           hasPermission(client, Permission::writeMain) ||
           hasPermission(client, Permission::createBranch));
    const bool canObserve = hasPermission(client, Permission::observe) && options.observationsAvailable;
    const bool canDeliverInlineChunks = capabilities.inlineMedia && client.inlineMediaAllowed &&
        options.mediaChunkAvailable && inlineChunkBudget(options) > 0;
    const bool canDeliverLocalRefs = capabilities.localFileRefs && client.localFileRefsAllowed;
    const bool canDeliverAudio = capabilities.audio && client.audioMediaAllowed &&
        (canDeliverInlineChunks || canDeliverLocalRefs);
    const bool canDeliverImage = capabilities.image && client.imageMediaAllowed &&
        (canDeliverInlineChunks || canDeliverLocalRefs);
    const bool render = canRender(client, options);
    const bool execute = canExecute(client, options);
    const bool canJobControl = canObserve || render || execute;
    Json methods = Json::array();
    const auto add = [&](std::string_view method, bool allowed) {
        if (allowed) methods.push_back(std::string(method));
    };
    add("branch", !scopedLiveEdit && hasPermission(client, Permission::createBranch));
    add("edit", canWrite);
    add("commit", canWrite);
    add("merge", !scopedLiveEdit && hasPermission(client, Permission::merge) && !client.mergeTargets.empty());
    add("rewind", !scopedLiveEdit && hasPermission(client, Permission::createBranch) &&
                  hasPermission(client, Permission::rewind));
    add("history", canRead);
    add("inspect", canRead);
    add("find", canRead && options.findAvailable);
    add("branches", canRead);
    add("diff", canRead);
    add("discard", canWrite);
    add("undo", !scopedLiveEdit && canWrite);
    add("redo", !scopedLiveEdit && canWrite);
    add("listen", canObserve && canDeliverAudio);
    add("observe", canObserve && canDeliverImage);
    add("analyze", canObserve && options.analyzeAvailable);
    add("compare", canObserve && options.compareAvailable);
    add("observation.status", canJobControl);
    add("observation.cancel", canJobControl);
    add("observation.get", canJobControl);
    add("render", render);
    add("execute", execute);
    add("media.chunk", options.mediaChunkAvailable && capabilities.inlineMedia &&
                       client.inlineMediaAllowed && inlineChunkBudget(options) > 0 &&
                       (client.audioMediaAllowed || client.imageMediaAllowed) &&
                       (canObserve || render));
    const bool canTap = options.tapAvailable && client.sharedMonitor && client.audioMediaAllowed;
    add("tap.start", canTap);
    add("tap.poll", canTap);
    add("tap.cancel", canTap);
    const bool canFocus = client.sharedMonitor && options.activityHandler &&
                          !client.readableBranches.empty();
    add("gateway.focus", canFocus);
    add("gateway.monitor.poll", client.sharedMonitor && options.monitorEventCapacity > 0);
    return methods;
}

bool methodAdvertised(std::string_view method, const ClientContext& client,
                      const GatewayCapabilities& capabilities, const GatewayOptions& options) {
    const auto methods = enabledMethods(client, capabilities, options);
    return std::any_of(methods.begin(), methods.end(), [&](const Json& item) {
        return item.is_string() && item.get_ref<const std::string&>() == method;
    });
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

void validateLiveEditGrant(const GatewayScope& grant) {
    if (!grant.liveEditScope) return;
    const auto& scope = *grant.liveEditScope;
    if (scope.branch.empty() || scope.trackId.empty() ||
        !grant.readableBranches.contains(scope.branch)) {
        throw std::invalid_argument("live-edit scope requires a readable exact branch and target track");
    }
    validateIdentity(scope.branch);
    validateIdentity(scope.trackId);
    if (scope.trackId.find('/') != std::string::npos ||
        (scope.deviceId && scope.parameterId &&
         (scope.deviceId->find('/') != std::string::npos ||
          scope.parameterId->find('/') != std::string::npos))) {
        throw std::invalid_argument("live-edit target IDs must be slash-free stable identifiers");
    }
    if (scope.deviceId.has_value() != scope.parameterId.has_value() ||
        (scope.deviceId && (scope.deviceId->empty() || scope.parameterId->empty()))) {
        throw std::invalid_argument("live-edit device and parameter constraints must be supplied together");
    }
    if (scope.deviceId) {
        validateIdentity(*scope.deviceId);
        validateIdentity(*scope.parameterId);
    }
    if (scope.startQn.has_value() != scope.endQn.has_value() ||
        (scope.startQn &&
         (scope.startQn->denominator <= 0 || scope.endQn->denominator <= 0 ||
          scope.startQn->numerator < 0 || scope.endQn->numerator < 0 ||
          *scope.startQn >= *scope.endQn))) {
        throw std::invalid_argument("live-edit QN range must be a valid half-open [start,end) interval");
    }
    if (scope.operations.empty()) {
        throw std::invalid_argument("live-edit scope requires at least one typed operation");
    }
    for (const auto operation : scope.operations) {
        if (operation != LiveEditOperation::parameterSet &&
            operation != LiveEditOperation::automationPoints &&
            operation != LiveEditOperation::trackNotes) {
            throw std::invalid_argument("live-edit scope contains an unsupported operation");
        }
    }
    if ((scope.startQn && scope.operations.contains(LiveEditOperation::parameterSet)) ||
        (scope.deviceId && scope.operations.contains(LiveEditOperation::trackNotes))) {
        throw std::invalid_argument("live-edit constraints conflict with a timeless or untargeted operation");
    }
    if (!grant.writableBranches.empty() || !grant.mergeTargets.empty() ||
        grant.permissions.contains(Permission::createBranch) ||
        grant.permissions.contains(Permission::merge) ||
        grant.permissions.contains(Permission::rewind) ||
        grant.permissions.contains(Permission::execute) ||
        grant.permissions.contains(Permission::importAssets)) {
        throw std::invalid_argument("live-edit grants cannot include broad branch, merge, script, rewind, or asset write authority");
    }
    if (scope.branch == "main") {
        if (!grant.permissions.contains(Permission::writeMain) ||
            grant.permissions.contains(Permission::writeBranch) ||
            !scope.mainWriteOptIn || !scope.confirmedMainWrite) {
            throw std::invalid_argument("main live-edit grants require writeMain, an explicit opt-in, and independent confirmation");
        }
    } else if (!grant.permissions.contains(Permission::writeBranch) ||
               grant.permissions.contains(Permission::writeMain) ||
               scope.mainWriteOptIn || scope.confirmedMainWrite) {
        throw std::invalid_argument("non-main live-edit grants require only writeBranch and no main-write confirmation");
    }
}
} // namespace

struct LocalGateway::Impl {
    struct GrantRecord {
        std::string token;
        std::string clientIdentity;
        uid_t peerUid{};
        std::uint64_t projectEpoch{};
        ClientContext context;
        GatewayScope scope;
    };
    enum class CloseReason : std::uint8_t {
        disconnected, grantRevoked, projectReplaced, serviceStopped
    };

    struct JobSourceRegistry {
        using Key = std::tuple<std::uint64_t, std::string, std::string>;
        struct Entry { std::string sourceMethod; std::uint64_t age{}; };
        static constexpr std::size_t maxEntries = 4096;

        explicit JobSourceRegistry(std::uint64_t initialEpoch) : epoch(initialEpoch) {}

        std::optional<std::string> find(std::uint64_t requestedEpoch,
                                        std::string_view clientId,
                                        std::string_view jobId) {
            std::lock_guard lock(mutex);
            if (stopped || requestedEpoch != epoch) return std::nullopt;
            const auto it = entries.find(Key{requestedEpoch, std::string(clientId), std::string(jobId)});
            if (it == entries.end()) return std::nullopt;
            return it->second.sourceMethod;
        }

        void remember(std::uint64_t requestedEpoch, std::string_view clientId,
                      std::string_view jobId, std::string_view sourceMethod) {
            if (clientId.empty() || jobId.empty() || sourceMethod.empty()) return;
            std::lock_guard lock(mutex);
            if (stopped || requestedEpoch != epoch ||
                revokedClients.contains({requestedEpoch, std::string(clientId)})) return;
            Key key{requestedEpoch, std::string(clientId), std::string(jobId)};
            auto it = entries.find(key);
            if (it != entries.end()) {
                it->second.sourceMethod = sourceMethod;
                it->second.age = nextAge++;
                return;
            }
            if (entries.size() >= maxEntries) {
                const auto oldest = std::min_element(entries.begin(), entries.end(),
                    [](const auto& left, const auto& right) {
                        return left.second.age < right.second.age;
                    });
                if (oldest != entries.end()) entries.erase(oldest);
            }
            entries.emplace(std::move(key), Entry{std::string(sourceMethod), nextAge++});
        }

        void eraseClient(std::uint64_t requestedEpoch, std::string_view clientId) {
            std::lock_guard lock(mutex);
            if (revokedClients.size() >= maxEntries && !revokedClients.empty()) {
                revokedClients.erase(revokedClients.begin());
            }
            revokedClients.emplace(requestedEpoch, std::string(clientId));
            for (auto it = entries.begin(); it != entries.end();) {
                if (std::get<0>(it->first) == requestedEpoch &&
                    std::get<1>(it->first) == clientId) it = entries.erase(it);
                else ++it;
            }
        }

        void resetEpoch(std::uint64_t newEpoch) {
            std::lock_guard lock(mutex);
            entries.clear();
            revokedClients.clear();
            epoch = newEpoch;
            stopped = false;
        }

        void shutdown() {
            std::lock_guard lock(mutex);
            entries.clear();
            revokedClients.clear();
            stopped = true;
        }

        std::mutex mutex;
        std::map<Key, Entry> entries;
        std::set<std::pair<std::uint64_t, std::string>> revokedClients;
        std::uint64_t epoch{};
        std::uint64_t nextAge{1};
        bool stopped{false};
    };

    static bool isJobSubmitMethod(std::string_view method) {
        return method == "listen" || method == "observe" || method == "analyze" ||
               method == "compare" || method == "render" || method == "execute";
    }

    struct RequestState {
        std::string key;
        Json id;
        Json request;
        std::string method;
        mutable std::mutex activityMutex;
        std::optional<std::string> sourceMethod;
        GatewayActivityStage stage{GatewayActivityStage::rpcResponse};
        bool notification{false};
        std::stop_source cancellation;
        GatewayModalityActivity modalityActivity;
        std::atomic<bool> finished{false};
    };

    struct OutboundFrame {
        std::string bytes;
        std::size_t offset{};
        std::vector<GatewayActivityEvent> afterSent;
    };


    struct Connection : std::enable_shared_from_this<Connection> {
        explicit Connection(int socketFd, uid_t peer, std::size_t responseLimit,
                            std::size_t frameLimit)
            : fd(socketFd), peerUid(peer), maxResponseBytes(responseLimit),
              maxFrameBytes(frameLimit) {}

        std::atomic<int> fd{-1};
        uid_t peerUid{};
        std::size_t maxResponseBytes{};
        std::size_t maxFrameBytes{};
        std::atomic<bool> closed{false};
        std::atomic<CloseReason> closeReason{CloseReason::disconnected};
        std::atomic<bool> releaseNotified{false};
        std::atomic<bool> finished{false};
        std::stop_source stop;
        std::mutex socketMutex;
        std::mutex outputMutex;
        std::deque<OutboundFrame> output;
        std::size_t outputBytes{};
        std::mutex requestsMutex;
        std::map<std::string, std::shared_ptr<RequestState>, std::less<>> requests;
        std::atomic<std::size_t> pendingRequests{0};
        std::string input;
        std::atomic<bool> handshaken{false};
        bool lifecycleRegistered{false}; // protected by connectionsMutex
        bool sharedMonitor{false};
        bool hostGrant{false};
        std::string grantToken;
        std::string sessionId;
        std::string clientIdentity;
        std::string activityIdentity{"anonymous"};
        std::uint64_t projectEpoch{};
        std::uint64_t activitySequence{};
        std::optional<GatewayFocusRecord> lastFocus;
        GatewayActivityHandler activityHandler;
        ClientContext client;
        GatewayCapabilities capabilities;
    };

    struct Worker {
        std::shared_ptr<Connection> connection;
        std::thread thread;
    };

    explicit Impl(GatewayOptions config, GatewayDispatchHandler callback)
        : options(std::move(config)), dispatch(std::move(callback)),
          jobSources(std::make_shared<JobSourceRegistry>(options.runtimeEpoch)) {}
    ~Impl() { stop(); }

    GatewayOptions options;
    GatewayDispatchHandler dispatch;
    std::shared_ptr<JobSourceRegistry> jobSources;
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
    using ClientConnectionKey = std::pair<std::uint64_t, std::string>;
    std::map<ClientConnectionKey, std::size_t> activeClientConnections;
    std::uint64_t nextClientConnectionGeneration{};
    std::atomic<std::uint64_t> currentProjectEpoch{};
    std::mutex monitorMutex;
    std::deque<GatewayMonitorEvent> monitorEvents;
    std::uint64_t nextMonitorSequence{1};
    std::string monitorEpoch{"monitor-" + randomHex(16)};

    static std::uint64_t unixMillis() {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    }

    static GatewayActivityEvent activityEvent(const std::shared_ptr<Connection>& connection,
                                              GatewayActivityKind kind) {
        GatewayActivityEvent event;
        event.kind = kind;
        if (!connection) return event;
        event.clientId = connection->client.clientId;
        event.sessionId = connection->sessionId;
        event.projectEpoch = connection->projectEpoch;
        event.timestampUnixMs = unixMillis();
        event.hostGrant = connection->hostGrant;
        event.activityIdentity = connection->hostGrant ? connection->activityIdentity : "anonymous";
        event.permissions = connection->client.permissions;
        event.readableBranches = connection->client.readableBranches;
        event.writableBranches = connection->client.writableBranches;
        event.mergeTargets = connection->client.mergeTargets;
        event.capabilities = connection->capabilities;
        event.sharedMonitor = connection->client.sharedMonitor;
        return event;
    }

    static void publishActivity(const std::shared_ptr<Connection>& connection,
                                GatewayActivityEvent event) noexcept {
        if (!connection || !connection->activityHandler || connection->sessionId.empty()) return;
        event.sequence = ++connection->activitySequence;
        event.timestampUnixMs = unixMillis();
        try {
            connection->activityHandler(std::move(event));
        } catch (...) {
            // Activity projection cannot affect the underlying application result.
        }
    }

    static void markCloseReason(const std::shared_ptr<Connection>& connection,
                                CloseReason reason) noexcept {
        if (!connection) return;
        auto expected = CloseReason::disconnected;
        (void)connection->closeReason.compare_exchange_strong(
            expected, reason, std::memory_order_acq_rel);
    }

    static std::string_view closeReasonName(CloseReason reason) {
        switch (reason) {
        case CloseReason::disconnected: return "DISCONNECTED";
        case CloseReason::grantRevoked: return "GRANT_REVOKED";
        case CloseReason::projectReplaced: return "PROJECT_REPLACED";
        case CloseReason::serviceStopped: return "SERVICE_STOPPED";
        }
        return "DISCONNECTED";
    }

    void notifyClientRelease(const std::string& clientId, std::string_view reason,
                             std::uint64_t epoch, bool reconnectable) noexcept {
        if (clientId.empty()) return;
        if (options.releaseClientHandler) {
            try {
                options.releaseClientHandler(clientId, std::string(reason), epoch);
            } catch (...) {
                // Preserve the typed cleanup path if a legacy callback violates its contract.
            }
        }
        if (options.clientTerminalHandler) {
            try {
                options.clientTerminalHandler(clientId, std::string(reason), epoch, reconnectable);
            } catch (...) {
                // Cleanup notification is best-effort if a host callback violates its contract.
            }
        }
    }

    void startListening() {
        if (!dispatch) throw std::invalid_argument("gateway dispatch handler is required");
        if (options.maxFrameBytes == 0 || options.maxQueuedRequestsPerClient == 0 ||
            options.maxQueuedResponseBytesPerClient == 0 || options.maxConnections == 0) {
            throw std::invalid_argument("gateway limits must be positive");
        }
        if (options.maxQueuedResponseBytesPerClient < 512) {
            throw std::invalid_argument("response queue limit must be at least 512 bytes");
        }
        currentProjectEpoch = options.runtimeEpoch;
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

    static void enqueue(const std::shared_ptr<Connection>& connection, const Json& response,
                        std::vector<GatewayActivityEvent> afterSent = {}) {
        if (!connection || connection->closed.load(std::memory_order_acquire)) return;
        std::string bytes;
        try {
            bytes = response.dump(-1, ' ', false, Json::error_handler_t::strict);
            bytes.push_back('\n');
        } catch (...) {
            bytes = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"response serialization failed\"}}\n";
            afterSent.clear();
        }
        bool overflow = false;
        {
            std::lock_guard lock(connection->outputMutex);
            if (connection->closed.load(std::memory_order_relaxed)) return;
            if (bytes.size() > connection->maxFrameBytes ||
                bytes.size() > connection->maxResponseBytes ||
                connection->outputBytes > connection->maxResponseBytes - bytes.size()) {
                overflow = true;
            } else {
                connection->outputBytes += bytes.size();
                connection->output.push_back({std::move(bytes), 0, std::move(afterSent)});
            }
        }
        if (overflow) requestClose(connection);
    }

    static GatewayActivityEvent rpcActivity(const std::shared_ptr<Connection>& connection,
                                            const RequestState& request, const Json& response) {
        auto event = activityEvent(connection, GatewayActivityKind::rpcResponse);
        std::optional<std::string> sourceMethod;
        GatewayActivityStage stage = GatewayActivityStage::rpcResponse;
        GatewayModalityActivity modalityActivity;
        {
            std::lock_guard lock(request.activityMutex);
            sourceMethod = request.sourceMethod;
            stage = request.stage;
            modalityActivity = request.modalityActivity;
        }
        event.method = request.method;
        event.sourceMethod = std::move(sourceMethod);
        event.stage = stage;
        event.success = response.contains("result") && !response.contains("error");
        event.modalityActivity = modalityActivity;
        if (response.contains("error") && response["error"].is_object()) {
            const auto& error = response["error"];
            if (error.contains("data") && error["data"].is_object() &&
                error["data"].contains("code") && error["data"]["code"].is_string()) {
                const auto code = error["data"]["code"].get<std::string>();
                if (code.size() <= 64 && std::all_of(code.begin(), code.end(), [](unsigned char ch) {
                    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
                })) event.code = code;
            }
            if (event.code.empty() && error.contains("code") && error["code"].is_number_integer()) {
                event.code = std::to_string(error["code"].get<std::int64_t>());
            }
        }
        std::string branch;
        std::string revision;
        if (response.contains("result") && response["result"].is_object()) {
            const auto& result = response["result"];
            if (event.success && result.contains("branch") && result["branch"].is_string())
                branch = result["branch"].get<std::string>();
            if (event.success && result.contains("revision") && result["revision"].is_string())
                revision = result["revision"].get<std::string>();
        }
        if (connection && connection->client.readableBranches.contains(branch) &&
            branch.size() <= maxIdentityBytes && revision.size() <= maxIdentityBytes) {
            event.branch = std::move(branch);
            event.revision = std::move(revision);
        }
        if (event.method == "commit" && event.success && event.hostGrant && connection &&
            connection->client.liveEditScope && !event.branch.empty() && !event.revision.empty() &&
            response.contains("result") && response["result"].is_object() &&
            response["result"].value("branch", std::string{}) ==
                connection->client.liveEditScope->branch &&
            event.branch == connection->client.liveEditScope->branch &&
            event.revision == response["result"].value("revision", std::string{}) &&
            response["result"].contains("live_edit_change")) {
            event.liveEditChange = parseLiveEditChange(
                response["result"]["live_edit_change"], *connection->client.liveEditScope);
        }
        return event;
    }

    static bool isObservationSourceMethod(std::string_view method) {
        return method == "listen" || method == "observe" ||
               method == "analyze" || method == "compare";
    }

    static bool isStructuredObservation(std::string_view method) {
        return method == "listen" || method == "observe" || method == "analyze" ||
               method == "compare" || method == "observation.status" ||
               method == "observation.get" || method == "media.chunk";
    }

    static std::optional<std::string> requestedJobId(std::string_view method, const Json& params) {
        if (method != "observation.status" && method != "observation.get" &&
            method != "observation.cancel" && method != "media.chunk") return std::nullopt;
        if (!params.is_object()) return std::nullopt;
        const auto lookup = [&](std::string_view key) -> std::optional<std::string> {
            const auto found = params.find(key);
            if (found == params.end() || !found->is_string()) return std::nullopt;
            const auto id = found->get<std::string>();
            if (id.empty() || id.size() > maxIdentityBytes) return std::nullopt;
            return id;
        };
        if (method == "media.chunk") return lookup("job_id");
        if (auto id = lookup("observation_id")) return id;
        return lookup("job_id");
    }

    static void rememberAcceptedJobSources(const std::shared_ptr<JobSourceRegistry>& registry,
                                           std::uint64_t projectEpoch, std::string_view clientId,
                                           std::string_view method, const Json& response) {
        if (!registry || !isJobSubmitMethod(method) || !response.contains("result") ||
            response.contains("error") || !response["result"].is_object()) return;
        const auto& result = response["result"];
        if (!result.contains("accepted") || !result["accepted"].is_boolean() ||
            !result["accepted"].get<bool>()) return;
        for (const auto key : {"job_id", "observation_id"}) {
            const auto found = result.find(key);
            if (found == result.end() || !found->is_string()) continue;
            const auto id = found->get<std::string>();
            if (!id.empty() && id.size() <= maxIdentityBytes) {
                registry->remember(projectEpoch, clientId, id, method);
            }
        }
    }

    static bool hasActualDelivery(const GatewayModalityActivity& activity) {
        return activity.metricsDelivered ||
               activity.audioDelivery != GatewayModalityDelivery::notRequested ||
               activity.imageDelivery != GatewayModalityDelivery::notRequested;
    }

    static GatewayActivityStage classifyActivityStage(std::string_view method,
                                                       const Json& response,
                                                       const GatewayModalityActivity& activity) {
        if (!response.contains("result") || response.contains("error")) {
            return GatewayActivityStage::rpcResponse;
        }
        if (method == "media.chunk" || method == "observation.get") {
            return GatewayActivityStage::resultDelivered;
        }
        if (method == "observation.status" || method == "observation.cancel") {
            return hasActualDelivery(activity) ? GatewayActivityStage::resultDelivered :
                                                 GatewayActivityStage::jobStatus;
        }
        if (isJobSubmitMethod(method)) {
            const auto& result = response["result"];
            if (result.is_object() && result.contains("accepted") &&
                result["accepted"].is_boolean() && result["accepted"].get<bool>()) {
                return hasActualDelivery(activity) ? GatewayActivityStage::resultDelivered :
                                                     GatewayActivityStage::jobAccepted;
            }
            if (hasActualDelivery(activity)) return GatewayActivityStage::resultDelivered;
        }
        return GatewayActivityStage::rpcResponse;
    }

    static void enqueueRpcResponse(const std::shared_ptr<Connection>& connection,
                                   const Json& request, const Json& response,
                                   std::vector<GatewayActivityEvent> additional = {}) {
        RequestState state;
        state.request = request;
        state.method = methodFrom(request);
        state.id = idFor(request);
        auto events = std::vector<GatewayActivityEvent>{rpcActivity(connection, state, response)};
        events.insert(events.end(), std::make_move_iterator(additional.begin()),
                      std::make_move_iterator(additional.end()));
        enqueue(connection, response, std::move(events));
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
        if (cancellationReply) {
            std::lock_guard lock(request->activityMutex);
            request->sourceMethod.reset();
            request->stage = GatewayActivityStage::rpcResponse;
            request->modalityActivity = {};
        }
        connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
        if (response && !request->notification &&
            (!request->cancellation.stop_requested() || cancellationReply) &&
            (!connection->stop.stop_requested() || cancellationReply)) {
            auto activity = rpcActivity(connection, *request, *response);
            enqueue(connection, *response, {std::move(activity)});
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


    std::optional<GatewayClientConnectionEvent> removeConnection(
        const std::shared_ptr<Connection>& connection) {
        if (!connection) return std::nullopt;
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
        if (!connection->lifecycleRegistered) return std::nullopt;
        connection->lifecycleRegistered = false;
        const ClientConnectionKey key{connection->projectEpoch, connection->client.clientId};
        auto count = activeClientConnections.find(key);
        if (count == activeClientConnections.end()) return std::nullopt;
        if (count->second > 0) --count->second;
        const auto active = count->second;
        if (active == 0) activeClientConnections.erase(count);
        const auto reason = connection->closeReason.load(std::memory_order_acquire);
        if (reason != CloseReason::disconnected ||
            connection->client.clientId.empty() ||
            nextClientConnectionGeneration == std::numeric_limits<std::uint64_t>::max()) {
            return std::nullopt;
        }
        auto event = GatewayClientConnectionEvent{
            connection->client.clientId, connection->projectEpoch,
            ++nextClientConnectionGeneration, active, connection->hostGrant};
        if (options.clientConnectionHandler) {
            try {
                options.clientConnectionHandler(event);
            } catch (...) {
                // Lifecycle projection cannot interrupt socket teardown.
            }
        }
        return event;
    }

    void closeConnection(const std::shared_ptr<Connection>& connection) noexcept {
        if (!connection || connection->closed.exchange(true, std::memory_order_acq_rel)) return;
        requestClose(connection);
        if (connection->handshaken.load(std::memory_order_acquire)) {
            if (connection->lastFocus) {
                auto event = activityEvent(connection, GatewayActivityKind::focusCleared);
                event.focus = connection->lastFocus;
                publishActivity(connection, std::move(event));
                connection->lastFocus.reset();
            }
            auto event = activityEvent(connection, GatewayActivityKind::disconnected);
            event.code = closeReasonName(connection->closeReason.load(std::memory_order_acquire));
            publishActivity(connection, std::move(event));
        }
        {
            std::lock_guard lock(connection->socketMutex);
            const auto fd = connection->fd.exchange(-1, std::memory_order_acq_rel);
            if (fd >= 0) {
                (void)::shutdown(fd, SHUT_RDWR);
                ::close(fd);
            }
        }
        auto lifecycle = removeConnection(connection);
        connection->finished.store(true, std::memory_order_release);
        if (lifecycle && !lifecycle->reconnectable) {
            jobSources->eraseClient(lifecycle->projectEpoch, lifecycle->clientId);
        }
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
                    options.maxQueuedResponseBytesPerClient, options.maxFrameBytes);
                connection->sessionId = "pending-" + randomHex(16);
                {
                    std::lock_guard lock(connectionsMutex);
                    if (connections.size() >= options.maxConnections) {
                        ::close(clientFd);
                        connection->fd.store(-1, std::memory_order_release);
                        continue;
                    }
                    connection->projectEpoch = currentProjectEpoch;
                    connection->activityHandler = options.activityHandler;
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
            std::vector<GatewayActivityEvent> afterSent;
            bool wouldBlock = false;
            bool failed = false;
            {
                std::lock_guard lock(connection->outputMutex);
                if (connection->output.empty()) return;
                auto& front = connection->output.front();
                const auto remaining = front.bytes.size() - front.offset;
                const auto fd = connection->fd.load(std::memory_order_acquire);
                if (fd < 0) return;
                const auto count = ::send(fd, front.bytes.data() + front.offset, remaining, MSG_NOSIGNAL);
                if (count < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) wouldBlock = true;
                    else failed = true;
                } else if (count == 0) {
                    return;
                } else {
                    const auto sent = static_cast<std::size_t>(count);
                    front.offset += sent;
                    connection->outputBytes -= sent;
                    if (front.offset == front.bytes.size()) {
                        afterSent = std::move(front.afterSent);
                        connection->output.pop_front();
                    }
                }
            }
            if (failed) {
                requestClose(connection);
                return;
            }
            if (wouldBlock) return;
            for (auto& event : afterSent) publishActivity(connection, std::move(event));
        }
    }

    void handleFocus(const std::shared_ptr<Connection>& connection, const Json& request) {
        const auto id = idFor(request);
        const auto fail = [&](const Json& response) {
            if (!isNotification(request)) enqueueRpcResponse(connection, request, response);
        };
        if (!options.activityHandler) {
            fail(rpcError(id, -32601, "focus reporting is unavailable", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (!connection->client.sharedMonitor) {
            fail(rpcError(id, -32004, "shared monitoring is not granted", "PERMISSION_DENIED"));
            return;
        }
        if (isNotification(request)) return;
        try {
            const auto params = request.find("params");
            if (params == request.end() || !params->is_object()) throw std::invalid_argument("params must be an object");
            for (auto it = params->begin(); it != params->end(); ++it) {
                if (it.key() != "branch" && it.key() != "revision" &&
                    it.key() != "start_frame" && it.key() != "end_frame" &&
                    it.key() != "track_id") throw std::invalid_argument("unknown focus parameter");
            }
            GatewayFocusRecord focus;
            focus.branch = paramString(*params, "branch");
            focus.revision = paramString(*params, "revision");
            validateIdentity(focus.branch);
            validateIdentity(focus.revision);
            focus.startFrame = paramUnsigned64(*params, "start_frame");
            focus.endFrame = paramUnsigned64(*params, "end_frame");
            if (focus.endFrame <= focus.startFrame) throw std::invalid_argument("end_frame must be greater than start_frame");
            if (const auto track = params->find("track_id"); track != params->end()) {
                if (!track->is_string()) throw std::invalid_argument("track_id must be a string");
                focus.trackId = track->get<std::string>();
                validateIdentity(*focus.trackId);
            }
            if (!connection->client.readableBranches.contains(focus.branch)) {
                fail(rpcError(id, -32004, "focus branch is outside the readable scope", "PERMISSION_DENIED"));
                return;
            }
            if (connection->stop.stop_requested()) return;
            connection->lastFocus = focus;
            auto focused = activityEvent(connection, GatewayActivityKind::focusUpdated);
            focused.method = "gateway.focus";
            focused.branch = focus.branch;
            focused.revision = focus.revision;
            focused.focus = focus;
            enqueueRpcResponse(connection, request, rpcResult(id, {{"accepted", true}}),
                               {std::move(focused)});
        } catch (const std::exception& error) {
            fail(rpcError(id, -32602, error.what(), "INVALID_PARAMS"));
        }
    }

    static bool validMediaChunkResponse(const Json& params, const Json& result,
                                       const GatewayCapabilities& capabilities,
                                       std::size_t maxBytes,
                                       GatewayModalityActivity& modality,
                                       std::string& missingCapability) {
        try {
            if (!params.is_object() || !result.is_object()) return false;
            for (const auto key : {"job_id", "artifact_id", "offset", "chunk_bytes",
                                   "total_bytes", "mime_type", "sha256", "data_base64",
                                   "done", "next_offset"}) {
                if (!result.contains(key)) return false;
            }
            for (auto it = result.begin(); it != result.end(); ++it) {
                if (it.key() != "job_id" && it.key() != "artifact_id" && it.key() != "offset" &&
                    it.key() != "chunk_bytes" && it.key() != "total_bytes" &&
                    it.key() != "mime_type" && it.key() != "sha256" &&
                    it.key() != "data_base64" && it.key() != "done" &&
                    it.key() != "next_offset") return false;
            }
            if (!params.contains("job_id") || !params["job_id"].is_string() ||
                !params.contains("artifact_id") || !params["artifact_id"].is_string() ||
                !result["job_id"].is_string() || !result["artifact_id"].is_string() ||
                result["job_id"] != params["job_id"] ||
                result["artifact_id"] != params["artifact_id"] ||
                !result["mime_type"].is_string() || !result["sha256"].is_string() ||
                !result["data_base64"].is_string() || !result["done"].is_boolean()) return false;
            const auto requestOffset = paramUnsigned64(params, "offset");
            const auto requestLimit = paramUnsigned64(params, "max_bytes");
            if (requestLimit == 0 || requestLimit > 524288 || requestLimit > maxBytes) return false;
            const auto responseOffset = paramUnsigned64(result, "offset");
            const auto chunkBytes = paramUnsigned64(result, "chunk_bytes");
            const auto totalBytes = paramUnsigned64(result, "total_bytes");
            const auto nextOffset = paramUnsigned64(result, "next_offset");
            if (responseOffset != requestOffset || chunkBytes > requestLimit ||
                chunkBytes > std::numeric_limits<std::uint64_t>::max() - responseOffset ||
                nextOffset != responseOffset + chunkBytes || nextOffset > totalBytes) return false;
            const bool done = result["done"].get<bool>();
            if ((done && nextOffset != totalBytes) || (!done && nextOffset >= totalBytes) ||
                (!done && chunkBytes == 0)) return false;
            const auto decoded = base64DecodedLength(result["data_base64"].get_ref<const std::string&>());
            if (!decoded || *decoded != chunkBytes) return false;
            const auto& digest = result["sha256"].get_ref<const std::string&>();
            if (digest.size() != 64 || !std::all_of(digest.begin(), digest.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                       (ch >= 'A' && ch <= 'F');
            })) return false;
            const auto& mime = result["mime_type"].get_ref<const std::string&>();
            if (mime.starts_with("audio/")) {
                if (!capabilities.audio) { missingCapability = "audio"; return false; }
                modality.audioDelivery = GatewayModalityDelivery::chunksDelivered;
            } else if (mime.starts_with("image/")) {
                if (!capabilities.image) { missingCapability = "image"; return false; }
                modality.imageDelivery = GatewayModalityDelivery::chunksDelivered;
            } else {
                return false;
            }
            return true;
        } catch (...) {
            return false;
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
        const auto reply = [&](const Json& response) {
            if (!isNotification(request)) enqueueRpcResponse(connection, request, response);
        };
        if (!connection->handshaken.load(std::memory_order_acquire)) {
            if (method != "gateway.handshake" || isNotification(request)) {
                reply(rpcError(id, -32002, "gateway.handshake is required before other methods", "HANDSHAKE_REQUIRED"));
                return;
            }
            handshake(connection, request);
            return;
        }
        if (method == "gateway.handshake") {
            reply(rpcError(id, -32600, "handshake may only be performed once", "ALREADY_HANDSHAKEN"));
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
            reply(rpcError(id, -32601, "method not available through the local gateway", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "gateway.focus") {
            handleFocus(connection, request);
            return;
        }
        if (method == "gateway.monitor.poll") {
            if (!isNotification(request)) pollMonitor(connection, request);
            return;
        }
        if (isObservationMethod(method) && !options.observationsAvailable) {
            reply(rpcError(id, -32601, "observation provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "find" && !options.findAvailable) {
            reply(rpcError(id, -32601, "find provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "analyze" && !options.analyzeAvailable) {
            reply(rpcError(id, -32601, "analyze provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "compare" && !options.compareAvailable) {
            reply(rpcError(id, -32601, "compare provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "render" && !options.renderAvailable) {
            reply(rpcError(id, -32601, "render provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "execute" && !options.executeAvailable) {
            reply(rpcError(id, -32601, "execute provider is not installed", "METHOD_NOT_AVAILABLE"));
            return;
        }
        if (method == "media.chunk") {
            if (!options.mediaChunkAvailable || !options.observationsAvailable) {
                reply(rpcError(id, -32601, "media chunk provider is not installed", "METHOD_NOT_AVAILABLE"));
                return;
            }
            if (!connection->client.inlineMediaAllowed) {
                reply(capabilityMissingError(id, "inline_media"));
                return;
            }
            if (!connection->client.audioMediaAllowed && !connection->client.imageMediaAllowed) {
                reply(capabilityMissingError(id, "audio_or_image"));
                return;
            }
            const bool canObserve = hasPermission(connection->client, Permission::observe);
            const bool hasRenderPermission = canRender(connection->client, options);
            if (!canObserve && !hasRenderPermission) {
                reply(rpcError(id, -32004, "media access is not granted", "PERMISSION_DENIED"));
                return;
            }
            try {
                const auto params = request.find("params");
                if (params == request.end() || !params->is_object()) {
                    throw std::invalid_argument("params must be an object");
                }
                for (auto it = params->begin(); it != params->end(); ++it) {
                    if (it.key() != "job_id" && it.key() != "artifact_id" &&
                        it.key() != "offset" && it.key() != "max_bytes") {
                        throw std::invalid_argument("unknown media.chunk parameter");
                    }
                }
                const auto jobId = paramString(*params, "job_id");
                const auto artifactId = paramString(*params, "artifact_id");
                validateIdentity(jobId);
                validateIdentity(artifactId);
                (void)paramUnsigned64(*params, "offset");
                const auto maxBytes = paramUnsigned64(*params, "max_bytes");
                if (maxBytes == 0 || maxBytes > 524288 || maxBytes > inlineChunkBudget(options)) {
                    throw std::invalid_argument("max_bytes exceeds the permitted chunk or frame limit");
                }
            } catch (const std::exception& error) {
                reply(rpcError(id, -32602, error.what(), "INVALID_PARAMS"));
                return;
            }
        }
        if (isTapMethod(method)) {
            if (!options.tapAvailable) {
                reply(rpcError(id, -32601, "live tap inspector is not installed", "METHOD_NOT_AVAILABLE"));
                return;
            }
            if (!connection->client.sharedMonitor) {
                reply(rpcError(id, -32004, "live taps require a shared-monitor grant", "PERMISSION_DENIED"));
                return;
            }
            if (!connection->client.audioMediaAllowed) {
                reply(rpcError(id, -32004, "audio media access is not granted", "PERMISSION_DENIED"));
                return;
            }
            if (!connection->capabilities.audio) {
                reply(capabilityMissingError(id, "audio"));
                return;
            }
        }
        if (!methodAdvertised(method, connection->client, connection->capabilities, options)) {
            reply(rpcError(id, -32601, "method not available for this client scope", "METHOD_NOT_AVAILABLE"));
            return;
        }
        const auto requestParams = request.value("params", Json::object());
        const auto pending = connection->pendingRequests.fetch_add(1, std::memory_order_acq_rel);
        if (pending >= options.maxQueuedRequestsPerClient) {
            connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
            reply(rpcError(id, -32005, "too many queued requests", "QUEUE_FULL"));
            return;
        }
        auto state = std::make_shared<RequestState>();
        state->notification = isNotification(request);
        state->id = id;
        state->request = request;
        state->method = method;
        if (const auto jobId = requestedJobId(method, requestParams)) {
            state->sourceMethod = jobSources->find(connection->projectEpoch,
                connection->client.clientId, *jobId);
        }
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
            reply(rpcError(id, -32002, "gateway is stopping", "STOPPING"));
            return;
        }
        if (duplicateId) {
            connection->pendingRequests.fetch_sub(1, std::memory_order_acq_rel);
            reply(rpcError(id, -32600, "request id is already in flight"));
            return;
        }
        std::weak_ptr<Connection> weak = connection;
        const auto negotiated = connection->capabilities;
        const auto capabilities = deliveryCapabilities(negotiated, connection->client);
        const auto methodName = state->method;
        const auto chunkBudget = inlineChunkBudget(options);
        const auto registry = jobSources;
        const auto clientId = connection->client.clientId;
        const auto projectEpoch = connection->projectEpoch;
        const bool observationsAvailable = options.observationsAvailable;
        const bool clientCanObserve = hasPermission(connection->client, Permission::observe);
        GatewayCompletion completion = [weak, state, id, capabilities, methodName,
                                        params = requestParams, chunkBudget, registry, clientId,
                                        projectEpoch, observationsAvailable,
                                        clientCanObserve](Json response) mutable {
            auto live = weak.lock();
            if (!live) return;
            if (!response.is_object() || !response.contains("jsonrpc") ||
                !response["jsonrpc"].is_string() || response["jsonrpc"] != "2.0") {
                response = rpcError(id, -32603, "host dispatch returned an invalid response");
            }
            {
                std::lock_guard activityLock(state->activityMutex);
                if (state->finished.load(std::memory_order_acquire)) return;
                const bool succeeded = response.contains("result") && !response.contains("error");
                if (succeeded) {
                    auto& result = response["result"];
                    const std::string_view sourceMethod = state->sourceMethod
                        ? std::string_view(*state->sourceMethod) : std::string_view(methodName);
                    const bool observationResultMethod =
                        isObservationSourceMethod(methodName) ||
                        ((methodName == "observation.status" || methodName == "observation.get") &&
                         state->sourceMethod &&
                         isObservationSourceMethod(*state->sourceMethod));
                    const bool trustedObservationResult = observationsAvailable &&
                        clientCanObserve && observationResultMethod;
                    state->modalityActivity.metricsDelivered = trustedObservationResult &&
                                                               containsStructuredMetrics(result);
                    if (methodName == "media.chunk") {
                        std::string missingCapability;
                        if (!validMediaChunkResponse(params, result, capabilities, chunkBudget,
                                                     state->modalityActivity, missingCapability)) {
                            if (!missingCapability.empty()) {
                                response = capabilityMissingError(id, std::move(missingCapability));
                            } else {
                                response = rpcError(id, -32603, "host dispatch returned an invalid media chunk",
                                                    "INVALID_MEDIA_CHUNK");
                            }
                            state->modalityActivity = {};
                        } else {
                            sanitizeJsonPaths(result, capabilities, state->modalityActivity, true);
                        }
                    } else {
                        if (trustedObservationResult) {
                            mergeProviderModality(result, state->modalityActivity);
                        }
                        const bool allowLegacyMedia = trustedObservationResult &&
                            (methodName == "listen" || methodName == "observe");
                        const bool allowSingleResultWrapper = trustedObservationResult &&
                            (methodName == "observation.status" || methodName == "observation.get") &&
                            (sourceMethod == "listen" || sourceMethod == "observe");
                        sanitizeJsonPaths(result, capabilities, state->modalityActivity,
                                          false, trustedObservationResult, allowLegacyMedia,
                                          allowSingleResultWrapper);
                        if (!state->modalityActivity.metricsDelivered) {
                            if (state->modalityActivity.audioDelivery == GatewayModalityDelivery::metricsOnly) {
                                state->modalityActivity.audioDelivery = GatewayModalityDelivery::notRequested;
                            }
                            if (state->modalityActivity.imageDelivery == GatewayModalityDelivery::metricsOnly) {
                                state->modalityActivity.imageDelivery = GatewayModalityDelivery::notRequested;
                            }
                        }
                        if (sourceMethod == "listen" &&
                            state->modalityActivity.audioDelivery == GatewayModalityDelivery::notRequested &&
                            state->modalityActivity.metricsDelivered) {
                            state->modalityActivity.audioDelivery = GatewayModalityDelivery::metricsOnly;
                        }
                        if (sourceMethod == "observe" &&
                            state->modalityActivity.imageDelivery == GatewayModalityDelivery::notRequested &&
                            state->modalityActivity.metricsDelivered) {
                            state->modalityActivity.imageDelivery = GatewayModalityDelivery::metricsOnly;
                        }
                        if (trustedObservationResult && isStructuredObservation(methodName)) {
                            addModalityActivity(result, state->modalityActivity);
                        }
                    }
                    if (isJobSubmitMethod(methodName)) {
                        const bool accepted = response.contains("result") &&
                            response["result"].is_object() &&
                            response["result"].contains("accepted") &&
                            response["result"]["accepted"].is_boolean() &&
                            response["result"]["accepted"].get<bool>();
                        if (accepted) {
                            state->sourceMethod = methodName;
                            if (!state->notification) {
                                rememberAcceptedJobSources(registry, projectEpoch, clientId,
                                                           methodName, response);
                            }
                        } else if (hasActualDelivery(state->modalityActivity)) {
                            state->sourceMethod = methodName;
                        }
                    }
                }
                state->stage = classifyActivityStage(methodName, response, state->modalityActivity);
            }
            if (response.contains("error")) {
                GatewayModalityActivity ignored;
                sanitizeJsonPaths(response, capabilities, ignored);
            }
            response["jsonrpc"] = "2.0";
            response["id"] = id;
            finishRequest(live, state, std::move(response));
        };
        try {
            dispatch(request, connection->client, state->cancellation.get_token(), std::move(completion));
        } catch (...) {
            finishRequest(connection, state, rpcError(id, -32603, "host dispatch failed", "HOST_DISPATCH_FAILED"));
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
            const bool grantProvided = grantIt != params->end();
            const std::string token = !grantProvided ? std::string{} :
                (grantIt->is_string() ? grantIt->get<std::string>() :
                 throw std::invalid_argument("grant must be a string"));
            if (grantProvided && token.empty()) {
                enqueue(connection, rpcError(id, -32003, "grant is invalid, revoked, or out of scope", "INVALID_GRANT"));
                return;
            }
            if (connection->stop.stop_requested()) return;

            ClientContext context;
            GatewayCapabilities negotiated;
            GatewayScope anonymousScope;
            bool invalidInitialGrant = false;
            if (!grantProvided) {
                if (options.requireGrant) {
                    enqueue(connection, rpcError(id, -32003, "a host-issued grant is required", "GRANT_REQUIRED"));
                    return;
                }
                if (options.defaultScope) {
                    anonymousScope = clampAnonymousScope(*options.defaultScope);
                    context = defaultScopedClient("gateway-" + randomHex(16), anonymousScope);
                    negotiated = negotiatedCapabilities(*params, options.capabilities, &anonymousScope);
                } else {
                    context = defaultClient("gateway-" + randomHex(16));
                    negotiated = negotiatedCapabilities(*params, options.capabilities, nullptr);
                }
            } else {
                std::lock_guard lock(connectionsMutex);
                const auto grant = grants.find(token);
                if (connection->projectEpoch != currentProjectEpoch ||
                    grant == grants.end() || grant->second.projectEpoch != currentProjectEpoch ||
                    grant->second.peerUid != connection->peerUid ||
                    grant->second.clientIdentity != identity ||
                    (grant->second.scope.jobRevocation && grant->second.scope.jobRevocation->revoked()) ||
                    (grant->second.scope.jobAuthority && grant->second.scope.jobAuthority->revoked())) {
                    invalidInitialGrant = true;
                } else {
                    context = grant->second.context;
                    negotiated = negotiatedCapabilities(*params, options.capabilities, &grant->second.scope);
                    context.sharedMonitor = grant->second.scope.sharedMonitor;
                    context.jobAuthority = grant->second.scope.jobAuthority;
                    connection->grantToken = token;
                    connection->hostGrant = true;
                    connection->activityIdentity = grant->second.clientIdentity;
                }
            }
            if (invalidInitialGrant) {
                enqueue(connection, rpcError(id, -32003,
                    "grant is invalid, revoked, or out of scope", "INVALID_GRANT"));
                return;
            }
            context.audioMediaAllowed = negotiated.audio;
            context.imageMediaAllowed = negotiated.image;
            context.inlineMediaAllowed = negotiated.inlineMedia;
            context.localFileRefsAllowed = negotiated.localFileRefs;
            std::optional<GatewayClientConnectionEvent> lifecycle;
            const std::string nextSessionId = "session-" + randomHex(16);
            std::string currentMonitorEpoch;
            bool invalidFinalGrant = false;
            bool admissionDenied = false;
            {
                std::scoped_lock lock(connectionsMutex, monitorMutex);
                if (connection->stop.stop_requested() ||
                    connection->projectEpoch != currentProjectEpoch) return;
                if (connection->hostGrant) {
                    const auto grant = grants.find(connection->grantToken);
                    if (grant == grants.end() ||
                        grant->second.projectEpoch != currentProjectEpoch ||
                        grant->second.peerUid != connection->peerUid ||
                        grant->second.clientIdentity != identity ||
                        grant->second.context.clientId != context.clientId ||
                        (grant->second.scope.jobRevocation &&
                         grant->second.scope.jobRevocation->revoked()) ||
                        (grant->second.scope.jobAuthority &&
                         grant->second.scope.jobAuthority->revoked())) {
                        invalidFinalGrant = true;
                    }
                }
                if (!invalidFinalGrant && options.clientConnectionAdmissionHandler &&
                    !options.clientConnectionAdmissionHandler(
                        context.clientId, connection->projectEpoch, connection->hostGrant)) {
                    admissionDenied = true;
                }
                if (!invalidFinalGrant && !admissionDenied) {
                    connection->clientIdentity = identity;
                    connection->client = std::move(context);
                    connection->capabilities = negotiated;
                    connection->sharedMonitor = connection->client.sharedMonitor;
                    const auto pendingSessionId = connection->sessionId;
                    connection->sessionId = nextSessionId;
                    connection->handshaken.store(true, std::memory_order_release);
                    const auto pending = connections.find(pendingSessionId);
                    if (pending != connections.end() && pending->second == connection)
                        connections.erase(pending);
                    connections[connection->sessionId] = connection;
                    if (!connection->client.clientId.empty()) {
                        auto& active = activeClientConnections[
                            ClientConnectionKey{connection->projectEpoch, connection->client.clientId}];
                        ++active;
                        connection->lifecycleRegistered = true;
                        if (nextClientConnectionGeneration != std::numeric_limits<std::uint64_t>::max()) {
                            lifecycle = GatewayClientConnectionEvent{
                                connection->client.clientId, connection->projectEpoch,
                                ++nextClientConnectionGeneration, active, connection->hostGrant};
                        }
                    }
                    currentMonitorEpoch = monitorEpoch;
                    if (lifecycle && options.clientConnectionHandler) {
                        try {
                            options.clientConnectionHandler(std::move(*lifecycle));
                        } catch (...) {
                            // Lifecycle projection cannot affect handshake authorization.
                        }
                    }
                }
            }
            if (invalidFinalGrant) {
                enqueue(connection, rpcError(id, -32003,
                    "grant is invalid, revoked, or out of scope", "INVALID_GRANT"));
                return;
            }
            if (admissionDenied) {
                enqueue(connection, rpcError(id, -32008,
                    "gateway is temporarily draining client cleanup", "RESOURCE_LIMIT"));
                return;
            }
            const Json methods = enabledMethods(connection->client, connection->capabilities, options);
            Json methodVersions = Json::object();
            for (const auto& name : methods) methodVersions[name.get<std::string>()] = 1;
            auto activity = activityEvent(connection, GatewayActivityKind::connected);
            enqueue(connection, rpcResult(id, {
                {"api_version", localGatewayApiVersion},
                {"protocol", {{"name", "divisi.local-jsonrpc"}, {"version", localGatewayApiVersion},
                              {"framing", "newline-delimited-utf8"}}},
                {"session_id", connection->sessionId}, {"client_id", connection->client.clientId},
                {"project_epoch", connection->projectEpoch},
                {"monitor_epoch", std::move(currentMonitorEpoch)},
                {"capabilities", capabilitiesJson(connection->capabilities)},
                {"scope", scopeJson(connection->client)},
                {"methods", methods}, {"method_versions", std::move(methodVersions)},
            }), {std::move(activity)});
        } catch (const std::exception& error) {
            enqueue(connection, rpcError(id, -32602, error.what(), "INVALID_HANDSHAKE"));
        }
    }

    void pollMonitor(const std::shared_ptr<Connection>& connection, const Json& request) {
        const auto id = idFor(request);
        const auto fail = [&](const Json& response) {
            if (!isNotification(request)) enqueueRpcResponse(connection, request, response);
        };
        if (!connection->client.sharedMonitor) {
            fail(rpcError(id, -32004, "shared monitoring is not granted", "PERMISSION_DENIED"));
            return;
        }
        if (options.monitorEventCapacity == 0) {
            fail(rpcError(id, -32004, "monitor event storage is disabled", "MONITOR_UNAVAILABLE"));
            return;
        }
        try {
            const auto params = request.value("params", Json::object());
            if (!params.is_object()) throw std::invalid_argument("params must be an object");
            for (auto it = params.begin(); it != params.end(); ++it) {
                if (it.key() != "after_sequence" && it.key() != "limit") {
                    throw std::invalid_argument("unknown monitor poll parameter");
                }
            }
            const auto after = paramSequence(params);
            const auto limit = paramLimit(params, "limit", 100);
            std::vector<GatewayMonitorEvent> snapshot;
            bool lost = false;
            bool cursorAhead = false;
            bool staleProject = false;
            std::uint64_t highWater = 0;
            std::uint64_t firstSequence = 0;
            std::string currentMonitorEpoch;
            {
                std::scoped_lock lock(connectionsMutex, monitorMutex);
                staleProject = connection->projectEpoch != currentProjectEpoch;
                if (!staleProject) {
                    highWater = nextMonitorSequence == 0 ? 0 : nextMonitorSequence - 1;
                    currentMonitorEpoch = monitorEpoch;
                    if (!monitorEvents.empty()) firstSequence = monitorEvents.front().sequence;
                    cursorAhead = after > highWater;
                    if (!cursorAhead && firstSequence != 0 &&
                        after + 1 < firstSequence) lost = true;
                    if (!cursorAhead) {
                        for (const auto& event : monitorEvents) {
                            if (event.sequence > after) snapshot.push_back(event);
                        }
                    }
                }
            }
            if (staleProject) {
                fail(rpcError(id, -32007, "project epoch changed", "STALE_PROJECT_EPOCH"));
                return;
            }
            Json events = Json::array();
            std::uint64_t next = cursorAhead ? highWater : after;
            std::size_t responseBytes = 0;
            const auto responseLimit = std::min(options.maxQueuedResponseBytesPerClient, options.maxFrameBytes);
            const auto idBytes = id.dump(-1, ' ', false, Json::error_handler_t::strict).size();
            const std::size_t responseBudget = responseLimit > 256 && idBytes < responseLimit - 256
                ? responseLimit - 256 - idBytes : 0;
            GatewayCapabilities noMedia{false, false, true, false, false};
            for (const auto& event : snapshot) {
                if (events.size() >= limit) break;
                if (!monitorEventVisibleToClient(event.event, connection->client)) {
                    next = event.sequence;
                    continue;
                }
                Json safeEvent = event.event;
                GatewayModalityActivity ignored;
                sanitizeJsonPaths(safeEvent, noMedia, ignored);
                const auto encoded = safeEvent.dump(-1, ' ', false, Json::error_handler_t::strict);
                const auto itemBytes = encoded.size() + 64;
                if (itemBytes > responseBudget - std::min(responseBytes, responseBudget)) break;
                responseBytes += itemBytes;
                events.push_back({{"sequence", event.sequence}, {"event", std::move(safeEvent)}});
                next = event.sequence;
            }
            if (!cursorAhead && events.empty() && !snapshot.empty() && lost && firstSequence != 0)
                next = firstSequence - 1;
            auto response = rpcResult(id, {{"events", std::move(events)},
                {"next_sequence", next}, {"lost_events", lost},
                {"cursor_ahead", cursorAhead},
                {"project_epoch", connection->projectEpoch},
                {"monitor_epoch", std::move(currentMonitorEpoch)}});
            GatewayModalityActivity ignored;
            sanitizeJsonPaths(response, noMedia, ignored);
            if (!isNotification(request)) enqueueRpcResponse(connection, request, response);
        } catch (const std::exception& error) {
            fail(rpcError(id, -32602, error.what(), "INVALID_PARAMS"));
        }
    }

    GatewayGrant issueGrant(std::string identity, GatewayScope scope) {
        validateIdentity(identity);
        if (scope.liveEditScope) {
            scope.liveEditScope = std::make_shared<const LiveEditScope>(*scope.liveEditScope);
            validateLiveEditGrant(scope);
        }
        for (const auto& branch : scope.readableBranches) validateIdentity(branch);
        for (const auto& branch : scope.writableBranches) {
            validateIdentity(branch);
            if (!scope.readableBranches.contains(branch)) {
                throw std::invalid_argument("writable branches must also be readable");
            }
        }
        for (const auto& branch : scope.mergeTargets) {
            validateIdentity(branch);
            if (!scope.readableBranches.contains(branch)) {
                throw std::invalid_argument("merge targets must also be readable");
            }
        }
        if (scope.writableBranches.contains("main") &&
            !scope.permissions.contains(Permission::writeMain)) {
            scope.writableBranches.erase("main");
        }
        if (scope.permissions.contains(Permission::writeMain) &&
            !scope.readableBranches.contains("main")) {
            throw std::invalid_argument("writeMain requires explicit readable main scope");
        }
        const bool needsJobAuthority = scope.permissions.contains(Permission::render) ||
                                       scope.permissions.contains(Permission::execute);
        if ((needsJobAuthority && !scope.jobAuthority) ||
            (scope.jobAuthority && !scope.jobRevocation)) {
            throw std::invalid_argument("render/execute grants require a revocable JobAuthority");
        }
        if ((scope.jobAuthority && scope.jobAuthority->revoked()) ||
            (scope.jobRevocation && scope.jobRevocation->revoked())) {
            throw std::invalid_argument("cannot issue a grant with a revoked JobAuthority");
        }
        if (scope.permissions.contains(Permission::execute) &&
            !scope.jobAuthority->scriptAllowed()) {
            throw std::invalid_argument("execute permission requires an explicitly script-enabled JobAuthority");
        }
        if (scope.permissions.contains(Permission::render) &&
            !scope.jobAuthority->exportAllowed()) {
            throw std::invalid_argument("render permission requires an explicitly selected export directory");
        }
        const auto token = randomHex(32);
        const auto stableClientId = "gateway-grant-" + randomHex(16);
        ClientContext context;
        context.clientId = stableClientId;
        context.trustedUser = false;
        context.sharedMonitor = scope.sharedMonitor;
        context.audioMediaAllowed = false;
        context.permissions = scope.permissions;
        context.readableBranches = scope.readableBranches;
        context.writableBranches = scope.writableBranches;
        context.mergeTargets = scope.mergeTargets;
        context.jobAuthority = scope.jobAuthority;
        context.liveEditScope = scope.liveEditScope;
        const auto uid = options.allowedPeerUid.value_or(::getuid());
        {
            std::lock_guard lock(connectionsMutex);
            if (!running.load(std::memory_order_acquire)) {
                throw std::runtime_error("gateway is not accepting new grants");
            }
            grants.emplace(token, GrantRecord{token, identity, static_cast<uid_t>(uid),
                                               currentProjectEpoch, std::move(context), std::move(scope)});
        }
        return {token, std::move(identity), stableClientId};
    }

    std::size_t revokeScopes(std::string_view reason, CloseReason closeReason,
                             bool closeAllConnections,
                             std::optional<std::uint64_t> nextEpoch = std::nullopt,
                             bool* epochAdvanced = nullptr) {
        if (epochAdvanced) *epochAdvanced = false;
        std::map<std::pair<std::string, std::uint64_t>, bool> releases;
        const auto rememberRelease = [&releases](const std::string& clientId,
                                                  std::uint64_t epoch,
                                                  bool reconnectable) {
            auto [found, inserted] = releases.emplace(std::pair{clientId, epoch}, reconnectable);
            if (!inserted) found->second = found->second || reconnectable;
        };
        std::set<const JobRevocation*> seenRevocations;
        std::set<std::string, std::less<>> revokedTokens;
        std::vector<std::shared_ptr<JobRevocation>> revocations;
        std::vector<std::shared_ptr<Connection>> victims;
        const auto collectLocked = [&] {
            for (const auto& [token, grant] : grants) {
                revokedTokens.insert(token);
                if (!grant.context.clientId.empty()) {
                    rememberRelease(grant.context.clientId, grant.projectEpoch, true);
                }
                if (grant.scope.jobRevocation &&
                    seenRevocations.insert(grant.scope.jobRevocation.get()).second) {
                    revocations.push_back(grant.scope.jobRevocation);
                }
            }
            grants.clear();
            for (const auto& [session, connection] : connections) {
                (void)session;
                if (!closeAllConnections && !revokedTokens.contains(connection->grantToken)) continue;
                if (!connection->client.clientId.empty() &&
                    !connection->releaseNotified.exchange(true, std::memory_order_acq_rel)) {
                    rememberRelease(connection->client.clientId, connection->projectEpoch,
                                    connection->hostGrant);
                }
                markCloseReason(connection, closeReason);
                victims.push_back(connection);
            }
        };
        if (nextEpoch) {
            // Generate the new opaque epoch before taking lifecycle locks. The
            // project and monitor epochs then change atomically with respect to
            // handshakes, grant issuance, and monitor polls.
            std::string nextMonitorEpoch = "monitor-" + randomHex(16);
            std::scoped_lock lock(connectionsMutex, monitorMutex);
            if (*nextEpoch <= currentProjectEpoch) return 0;
            currentProjectEpoch = *nextEpoch;
            if (epochAdvanced) *epochAdvanced = true;
            collectLocked();
            monitorEvents.clear();
            nextMonitorSequence = 1;
            monitorEpoch = std::move(nextMonitorEpoch);
            jobSources->resetEpoch(*nextEpoch);
        } else {
            std::lock_guard lock(connectionsMutex);
            collectLocked();
        }
        for (const auto& connection : victims) requestClose(connection);
        for (const auto& revocation : revocations) revocation->revoke();
        for (const auto& [identity, reconnectable] : releases) {
            const auto& [clientId, epoch] = identity;
            if (reason == "GRANT_REVOKED") jobSources->eraseClient(epoch, clientId);
            notifyClientRelease(clientId, reason, epoch, reconnectable);
        }
        if (reason == "SERVICE_STOPPED") jobSources->shutdown();
        return releases.size();
    }

    bool revokeGrant(std::string_view token) {
        std::vector<std::shared_ptr<Connection>> victims;
        std::shared_ptr<JobRevocation> revocation;
        std::string clientId;
        std::uint64_t projectEpoch = 0;
        {
            std::lock_guard lock(connectionsMutex);
            const auto found = grants.find(token);
            if (found == grants.end()) return false;
            clientId = found->second.context.clientId;
            projectEpoch = found->second.projectEpoch;
            revocation = found->second.scope.jobRevocation;
            grants.erase(found);
            for (const auto& [session, connection] : connections) {
                (void)session;
                if (connection->grantToken == token) {
                    markCloseReason(connection, CloseReason::grantRevoked);
                    connection->releaseNotified.store(true, std::memory_order_release);
                    victims.push_back(connection);
                }
            }
        }
        for (const auto& connection : victims) requestClose(connection);
        if (revocation) revocation->revoke();
        jobSources->eraseClient(projectEpoch, clientId);
        notifyClientRelease(clientId, "GRANT_REVOKED", projectEpoch, true);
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

    std::size_t revokeAllGrants() {
        return revokeScopes("GRANT_REVOKED", CloseReason::grantRevoked, false);
    }

    bool invalidateProject(std::uint64_t newEpoch) {
        if (!running.load(std::memory_order_acquire)) return false;
        bool advanced = false;
        (void)revokeScopes("PROJECT_REPLACED", CloseReason::projectReplaced,
                           true, newEpoch, &advanced);
        return advanced;
    }

    std::uint64_t runtimeEpoch() const noexcept {
        return currentProjectEpoch.load(std::memory_order_acquire);
    }

    void stop() noexcept {
        std::lock_guard stopLock(stopMutex);
        if (stopped) return;
        stopped = true;
        std::map<std::pair<std::string, std::uint64_t>, bool> releases;
        const auto rememberRelease = [&releases](const std::string& clientId,
                                                  std::uint64_t epoch,
                                                  bool reconnectable) {
            auto [found, inserted] = releases.emplace(std::pair{clientId, epoch}, reconnectable);
            if (!inserted) found->second = found->second || reconnectable;
        };
        std::set<const JobRevocation*> seenRevocations;
        std::vector<std::shared_ptr<JobRevocation>> revocations;
        std::vector<std::shared_ptr<Connection>> activeConnections;
        try {
            {
                std::lock_guard lock(connectionsMutex);
                running.store(false, std::memory_order_release);
                for (const auto& [token, grant] : grants) {
                    (void)token;
                    if (!grant.context.clientId.empty()) {
                        rememberRelease(grant.context.clientId, grant.projectEpoch, true);
                    }
                    if (grant.scope.jobRevocation &&
                        seenRevocations.insert(grant.scope.jobRevocation.get()).second) {
                        revocations.push_back(grant.scope.jobRevocation);
                    }
                }
                grants.clear();
                for (const auto& [session, connection] : connections) {
                    (void)session;
                    if (!connection->client.clientId.empty() &&
                        !connection->releaseNotified.exchange(true, std::memory_order_acq_rel)) {
                        rememberRelease(connection->client.clientId, connection->projectEpoch,
                                        connection->hostGrant);
                    }
                    markCloseReason(connection, CloseReason::serviceStopped);
                    activeConnections.push_back(connection);
                }
            }
            for (const auto& connection : activeConnections) requestClose(connection);
            for (const auto& revocation : revocations) revocation->revoke();
            jobSources->shutdown();
            for (const auto& [identity, reconnectable] : releases) {
                const auto& [clientId, epoch] = identity;
                notifyClientRelease(clientId, "SERVICE_STOPPED", epoch, reconnectable);
            }
        } catch (...) {
            running.store(false, std::memory_order_release);
            std::vector<std::shared_ptr<Connection>> victims;
            try {
                std::lock_guard lock(connectionsMutex);
                victims.reserve(connections.size());
                for (const auto& [session, connection] : connections) {
                    (void)session;
                    markCloseReason(connection, CloseReason::serviceStopped);
                    victims.push_back(connection);
                }
            } catch (...) {
                // The ordinary stop path below still joins any worker that can exit.
            }
            for (const auto& connection : victims) requestClose(connection);
        }
        if (listener >= 0) (void)::shutdown(listener, SHUT_RDWR);
        if (acceptThread.joinable()) acceptThread.join();
        if (listener >= 0) {
            ::close(listener);
            listener = -1;
        }
        // Catch any connection accepted concurrently with the initial stop snapshot.
        try {
            (void)revokeScopes("SERVICE_STOPPED", CloseReason::serviceStopped, true);
        } catch (...) {
            std::vector<std::shared_ptr<Connection>> victims;
            try {
                std::lock_guard lock(connectionsMutex);
                victims.reserve(connections.size());
                for (const auto& [session, connection] : connections) {
                    (void)session;
                    markCloseReason(connection, CloseReason::serviceStopped);
                    victims.push_back(connection);
                }
            } catch (...) {
                // Keep shutdown progressing without doing socket I/O under the lock.
            }
            for (const auto& connection : victims) requestClose(connection);
        }
        {
            std::lock_guard lock(monitorMutex);
            monitorEvents.clear();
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

std::size_t LocalGateway::revokeAllGrants() {
    return impl_ ? impl_->revokeAllGrants() : 0;
}

bool LocalGateway::invalidateProject(std::uint64_t newEpoch) {
    return impl_ && impl_->invalidateProject(newEpoch);
}

std::uint64_t LocalGateway::runtimeEpoch() const noexcept {
    return impl_ ? impl_->runtimeEpoch() : 0;
}

void LocalGateway::publishMonitorEvent(nlohmann::json event) {
    if (impl_) impl_->publish(std::move(event));
}

} // namespace divisi
