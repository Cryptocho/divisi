#pragma once

#include <divisi/observation.hpp>
#include "observation_internal.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace divisi::observation::detail {

struct RenderInput {
    std::string_view method;
    const std::string& id;
    const std::string& groupId;
    const std::string& projectId;
    const Project& snapshot;
    std::span<const Project> memberSnapshots;
    std::span<const Json> memberSpecs;
    std::span<const std::string> memberObservationIds;
    const std::filesystem::path& root;
    const Json& params;
    std::stop_token stopToken;
};

struct ArtifactDescriptor {
    std::string id;
    std::uint64_t bytes{};
    std::string sha256;
};

/// Artifacts are allocated and registered by the job owner, which retains
/// responsibility for their lifetime, access checks, and cleanup.
class RenderBridge {
public:
    virtual ~RenderBridge() = default;
    [[nodiscard]] virtual bool cooperate() = 0;
    virtual void progress(double value) = 0;
    [[nodiscard]] virtual std::filesystem::path allocatePath(std::string_view extension) = 0;
    virtual void writeBytes(const std::filesystem::path& path,
                            std::span<const std::uint8_t> bytes) = 0;
    [[nodiscard]] virtual ArtifactDescriptor registerFile(
        const std::filesystem::path& path, std::string_view mimeType,
        Json metadata) = 0;
};

struct RenderResult {
    Json value;
    std::shared_ptr<const AuditionGroup> audition;
};

class RenderError final : public std::runtime_error {
public:
    RenderError(const std::string& message, std::string code, Json data)
        : std::runtime_error(message), code_(std::move(code)), data_(std::move(data)) {}

    [[nodiscard]] const std::string& code() const noexcept { return code_; }
    [[nodiscard]] const Json& data() const noexcept { return data_; }

private:
    std::string code_;
    Json data_;
};

[[nodiscard]] RenderResult renderOffline(
    const RenderInput& input, const ObservationProviderOptions& options,
    RenderBridge& bridge);

} // namespace divisi::observation::detail
