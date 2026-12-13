#pragma once

#include <divisi/session.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace divisi {

/// Bounds for the independent, non-realtime observation worker pool. Output
/// artifacts are created only below the session's repository root; requests
/// never choose a filesystem path.
struct ObservationProviderOptions {
    std::size_t workerCount{2};
    std::size_t maxQueuedJobs{16};
    std::size_t maxRetainedJobs{96};
    std::chrono::seconds artifactLifetime{std::chrono::minutes{15}};
    std::uint32_t minimumSampleRate{8'000};
    std::uint32_t maximumSampleRate{96'000};
    double maximumDurationSeconds{30.0};
    std::uint64_t maxFramesPerAsset{5'000'000};
    std::uint64_t maxTotalAssetFrames{10'000'000};
    std::uint32_t maximumImageDimension{4096};
    std::uint64_t maximumImagePixels{16'000'000};
};

/// Bounded asynchronous offline observations, independent of the live engine
/// and GUI. Jobs and media references are scoped to the submitting client and
/// the authorized project root. `listen` and `observe` return promptly with an
/// observation ID; status, get, and cancel share the Session provider seam.
class IndependentObservationProvider final : public ObservationProvider {
public:
    explicit IndependentObservationProvider(ObservationProviderOptions options = {});
    ~IndependentObservationProvider() override;

    IndependentObservationProvider(const IndependentObservationProvider&) = delete;
    IndependentObservationProvider& operator=(const IndependentObservationProvider&) = delete;

    [[nodiscard]] nlohmann::json submit(std::string_view method,
                                        const nlohmann::json& params,
                                        const Project& immutableSnapshot,
                                        const std::filesystem::path& projectRoot,
                                        const ClientContext& client) override;

    /// Request cancellation of all jobs and join workers. Idempotent; after
    /// shutdown() new submissions return an unavailable error. Destructor calls it.
    void shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
