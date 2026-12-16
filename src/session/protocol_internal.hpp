#pragma once

#include "session_internal.hpp"

#include <divisi/live.hpp>

#include <stdexcept>
#include <string_view>

namespace divisi {
namespace protocol_detail {
using Json = nlohmann::json;

struct RpcFault final : std::runtime_error {
    int rpcCode;
    std::string domainCode;
    Json data;

    RpcFault(int jsonRpcCode, const std::string& message, std::string code = {},
             Json details = Json::object());
};

[[noreturn]] void paramsFault(const std::string& message);
[[noreturn]] void domainFault(std::string code, const std::string& message,
                              Json data = Json::object());
[[nodiscard]] Json errorResponse(const Json& id, const RpcFault& fault);
[[nodiscard]] Json successResponse(const Json& id, Json result);
[[nodiscard]] std::string stringParam(const Json& params, std::string_view key,
                                      bool required = true, std::string fallback = {});
[[nodiscard]] std::size_t sizeParam(const Json& params, std::string_view key,
                                    std::size_t fallback, std::size_t maximum);
[[nodiscard]] bool boolParam(const Json& params, std::string_view key, bool fallback);

[[nodiscard]] std::set<ParameterAddress> computeSemanticallyChangedTargets(
    const Project& before, const Project& after,
    const std::vector<history::Change>& changes,
    std::set<ParameterAddress>* explicitControlTargets = nullptr);
[[nodiscard]] std::set<ParameterAddress> computeSemanticallyChangedTargets(
    const Project& before, const Project& after);
[[nodiscard]] std::string lowerAscii(std::string value);
[[nodiscard]] Json inspectLiveTapDescriptors(const LiveTapContext& context,
                                             const std::vector<LiveProbeDescriptor>& descriptors,
                                             const Json& params,
                                             std::string_view branch,
                                             std::string_view revision);
[[nodiscard]] Json findLiveTapDescriptors(const LiveTapContext& context,
                                          const std::vector<LiveProbeDescriptor>& descriptors,
                                          const Json& params,
                                          std::string_view branch,
                                          std::string_view revision);
} // namespace protocol_detail
} // namespace divisi
