#pragma once

#include <divisi/audition.hpp>
#include <divisi/session.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <span>

namespace divisi {


struct ObservationProviderStats {
    bool realtimePressure{};
    std::size_t configuredWorkers{};
    std::size_t effectiveConcurrency{};
    std::size_t queuedJobs{};
    std::size_t activeJobs{};
    std::size_t runningJobs{};
    std::size_t pressureWaiters{};
    std::uint64_t pressureWaits{};
    std::uint64_t pressureLimitedJobs{};
};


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
    std::chrono::seconds maximumJobRuntime{std::chrono::minutes{5}};
    std::size_t maximumProbeSources{16};
    std::size_t maximumProbePreviewPoints{512};
    std::uint64_t maximumTapAudioBytes{128ULL * 1024ULL * 1024ULL};
    std::uint64_t maximumArtifactBytes{256ULL * 1024ULL * 1024ULL};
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

    [[nodiscard]] nlohmann::json submitGroup(
        std::string_view method, const nlohmann::json& params,
        std::span<const Project> immutableSnapshots,
        const std::filesystem::path& projectRoot,
        const ClientContext& client) override;

    /// Called only by a trusted host control poll, never an audio callback.
    void setRealtimePressure(bool pressured) noexcept;
    [[nodiscard]] ObservationProviderStats stats() const noexcept;
    /// Trusted in-process audition lease. It is scoped to this job, client and root.
    [[nodiscard]] std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
    auditionGroup(std::string_view jobId, const ClientContext& client,
                  const std::filesystem::path& projectRoot) const override;
    void revokeClient(std::string_view clientId) override;

    /// Request cancellation of all jobs and join workers. Idempotent; after
    /// shutdown() new submissions return an unavailable error. Destructor calls it.
    void shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
