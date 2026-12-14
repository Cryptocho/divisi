#include <divisi/demo.hpp>
#include <divisi/live.hpp>
#include <divisi/observation.hpp>
#include <divisi/pipewire.hpp>
#include "../../src/pipewire/timing_histogram.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint32_t kQuantum = 128;
constexpr std::uint64_t kSelectionStartFrame = 64ULL * (kSampleRate / 2U);
constexpr std::uint64_t kSelectionEndFrame = 96ULL * (kSampleRate / 2U);
constexpr std::string_view kBranch = "performance";
constexpr std::string_view kRevision = "performance-demo";
constexpr std::string_view kGestureDevice = "demo.snare.filter";
constexpr std::string_view kGestureKey = "resonance";
constexpr std::uint32_t kObservationQueueCapacity = 4;

struct Arguments {
    std::string mode;
    std::uint32_t warmupSeconds{};
    std::uint32_t durationSeconds{};
    std::uint32_t iterations{};
};

std::uint32_t parseUnsigned(std::string_view value, std::string_view option) {
    std::size_t consumed = 0;
    const unsigned long parsed = std::stoul(std::string(value), &consumed, 10);
    if (consumed != value.size() || parsed > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("invalid value for " + std::string(option));
    }
    return static_cast<std::uint32_t>(parsed);
}

Arguments parseArguments(int argc, char** argv) {
    Arguments result;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        const auto takeValue = [&](std::string_view name) -> std::string_view {
            if (index + 1 >= argc) throw std::invalid_argument("missing value for " + std::string(name));
            return argv[++index];
        };
        if (argument == "--mode") result.mode = takeValue(argument);
        else if (argument == "--warmup-seconds")
            result.warmupSeconds = parseUnsigned(takeValue(argument), argument);
        else if (argument == "--duration-seconds")
            result.durationSeconds = parseUnsigned(takeValue(argument), argument);
        else if (argument == "--iterations")
            result.iterations = parseUnsigned(takeValue(argument), argument);
        else if (argument == "--describe") result.mode = "describe";
        else if (argument == "--help") {
            std::cout << "usage: divisi-performance --describe | --mode realtime|concurrent|resources|pressure "
                         "[--warmup-seconds N] [--duration-seconds N] [--iterations N]\n";
            std::exit(0);
        } else {
            throw std::invalid_argument("unknown argument: " + std::string(argument));
        }
    }
    if (result.mode.empty()) throw std::invalid_argument("--mode is required");
    if (result.mode != "describe" && result.mode != "realtime" &&
        result.mode != "concurrent" && result.mode != "resources" &&
        result.mode != "pressure") {
        throw std::invalid_argument("mode must be describe, realtime, concurrent, resources, or pressure");
    }
    return result;
}

void requirePrivatePipeWire() {
    const char* marker = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    const char* bus = std::getenv("DIVISI_PRIVATE_BUS");
    const char* remote = std::getenv("PIPEWIRE_REMOTE");
    const char* rootValue = std::getenv("DIVISI_PRIVATE_ROOT");
    const char* runtimeValue = std::getenv("XDG_RUNTIME_DIR");
    const char* pipewireRuntimeValue = std::getenv("PIPEWIRE_RUNTIME_DIR");
    if (marker == nullptr || std::string_view(marker) != "1" ||
        bus == nullptr || std::string_view(bus) != "1" ||
        remote == nullptr || std::string_view(remote) != "pipewire-0" ||
        rootValue == nullptr || runtimeValue == nullptr || pipewireRuntimeValue == nullptr) {
        throw std::runtime_error("real-time modes must run only via tests/pipewire/run-private.sh");
    }
    const std::filesystem::path root(rootValue);
    const std::filesystem::path runtime(runtimeValue);
    if (!root.is_absolute() || runtime != root / "runtime" ||
        std::filesystem::path(pipewireRuntimeValue) != runtime ||
        !std::filesystem::is_directory(runtime) ||
        !std::filesystem::is_regular_file(root / "pipewire.conf")) {
        throw std::runtime_error("private PipeWire runtime paths are not isolated");
    }
}

void validateRunPreset(const Arguments& args) {
    if (args.mode == "describe") return;
    const char* approval = std::getenv("DIVISI_PERF_LONG_RUN");
    const bool fullRunAuthorized = approval != nullptr && std::string_view(approval) == "1";
    if (args.mode == "realtime") {
        if (args.warmupSeconds > 60U || args.durationSeconds > 1800U)
            throw std::invalid_argument("realtime run exceeds the 60s warmup/1800s measurement maximum");
        if (!fullRunAuthorized && (args.warmupSeconds > 2U || args.durationSeconds > 10U))
            throw std::invalid_argument("long realtime run is opt-in; set DIVISI_PERF_LONG_RUN=1 when intending to run the full workload");
    } else if (args.mode == "concurrent") {
        if (args.warmupSeconds > 10U || args.durationSeconds > 600U)
            throw std::invalid_argument("concurrent run exceeds the 10s warmup/600s measurement maximum");
        if (!fullRunAuthorized && (args.warmupSeconds > 2U || args.durationSeconds > 10U))
            throw std::invalid_argument("long concurrent run is opt-in; set DIVISI_PERF_LONG_RUN=1 when intending to run the full workload");
    } else if (args.mode == "resources") {
        if (args.iterations > 100U)
            throw std::invalid_argument("resource run is bounded at 100 candidates");
        if (!fullRunAuthorized && args.iterations > 3U)
            throw std::invalid_argument("100-candidate resource run is opt-in; set DIVISI_PERF_LONG_RUN=1 when intending to run the full workload");
    } else if (args.mode == "pressure") {
        if (args.warmupSeconds != 0U || args.durationSeconds != 0U || args.iterations != 0U)
            throw std::invalid_argument("pressure is a fixed deterministic smoke check");
    }
}

std::uint64_t sinceNs(Clock::time_point start, Clock::time_point end) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
}


Json projectDescription() {
    const divisi::Project project = divisi::make_demo_project(divisi::DemoVariant::filter, true);
    return Json{{"project_json", divisi::toJson(project).dump()},
                {"project_id", project.id},
                {"revision_id", project.revisionId},
                {"variant", "filter"},
                {"sample_rate", divisi::kDemoSampleRate},
                {"tempo_bpm", divisi::kDemoTempoBpm},
                {"bars", divisi::kDemoBarCount},
                {"selection_start_quarter", divisi::kDemoSelectionStartQuarter},
                {"selection_end_quarter", divisi::kDemoSelectionEndQuarter}};
}

class LiveFixture {
public:
    LiveFixture() : project_(std::make_shared<const divisi::Project>(
                        divisi::make_demo_project(divisi::DemoVariant::filter, true))) {}
    LiveFixture(const LiveFixture&) = delete;
    LiveFixture& operator=(const LiveFixture&) = delete;
    ~LiveFixture() {
        output_.stop();
    }

    void start() {
        divisi::PipeWireConfig config;
        config.device_id = "divisi-test-sink";
        config.sample_rate = kSampleRate;
        config.quantum = kQuantum;
        if (!output_.start(config, &LiveFixture::processCallback, &live_)) {
            throw std::runtime_error("private PipeWire start failed: " + output_.last_error());
        }
        if (!waitFor([&] { return output_.state() == divisi::PipeWireState::streaming; }, 10s)) {
            throw std::runtime_error("private PipeWire stream did not reach streaming state: " +
                                     output_.last_error());
        }

        divisi::LiveCommittedSnapshot snapshot;
        snapshot.project = project_;
        snapshot.branch = std::string(kBranch);
        snapshot.revision = std::string(kRevision);
        snapshot.compileOptions.engine.sampleRate = kSampleRate;
        snapshot.compileOptions.engine.maxFrames = kQuantum;
        if (!live_.publish_committed_snapshot(std::move(snapshot))) {
            throw std::runtime_error("LiveRuntime rejected the standard demo snapshot");
        }
        if (!waitFor([&] {
                const auto status = live_.graph_status();
                return status.activeRevision == kRevision && !status.compiling;
            }, 30s)) {
            throw std::runtime_error("LiveRuntime did not activate the demo graph");
        }

        const auto previousRequest = live_.graph_status().request;
        const divisi::LoopRegion loop{kSelectionStartFrame, kSelectionEndFrame,
                                      divisi::LoopMode::restartFromPreRoll};
        if (!live_.set_loop(loop)) throw std::runtime_error("LiveRuntime rejected the demo loop");
        if (!waitFor([&] {
                const auto status = live_.graph_status();
                return status.request != previousRequest && status.activeRequest == status.request &&
                       status.activeRevision == kRevision && !status.compiling;
            }, 30s)) {
            throw std::runtime_error("LiveRuntime did not prepare the demo playback loop");
        }
        if (!live_.play()) throw std::runtime_error("LiveRuntime rejected play()");
        if (!waitFor([&] {
                return live_.transport().state == divisi::LiveTransportSnapshot::State::playing;
            }, 10s)) {
            throw std::runtime_error("LiveRuntime did not enter playing state");
        }
    }

    [[nodiscard]] divisi::LiveRuntime& live() noexcept { return live_; }
    [[nodiscard]] divisi::PipeWireOutput& output() noexcept { return output_; }
    [[nodiscard]] const divisi::Project& project() const noexcept { return *project_; }

private:
    static bool processCallback(void* context, float* left, float* right,
                                std::uint32_t frames, std::uint32_t sampleRate) noexcept {
        return static_cast<divisi::LiveRuntime*>(context)->process(left, right, frames, sampleRate);
    }

    template <class Predicate>
    static bool waitFor(Predicate predicate, std::chrono::milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        while (Clock::now() < deadline) {
            if (predicate()) return true;
            std::this_thread::sleep_for(1ms);
        }
        return predicate();
    }

    std::shared_ptr<const divisi::Project> project_;
    divisi::LiveRuntime live_;
    divisi::PipeWireOutput output_;
};

struct XrunRecorder {
    Json events = Json::array();
    std::uint64_t previousSampleNs{};
    std::int64_t minimumDelayFrames{std::numeric_limits<std::int64_t>::max()};
    std::int64_t maximumDelayFrames{std::numeric_limits<std::int64_t>::min()};
    bool sawStateError{};

    static std::uint64_t delta(std::uint64_t current, std::uint64_t previous) {
        return current >= previous ? current - previous : 0;
    }

    void append(std::string_view category, std::uint64_t count,
                std::uint64_t atNs, std::string detail = {}) {
        if (count == 0) return;
        Json event{{"category", category}, {"count", count},
                   {"observed_at_monotonic_ns", atNs},
                   {"observation_window_start_ns", previousSampleNs},
                   {"observation_window_end_ns", atNs}};
        if (!detail.empty()) event["detail"] = std::move(detail);
        events.push_back(std::move(event));
    }

    void observe(const divisi::PipeWireStats& current, const divisi::PipeWireStats& previous,
                 Clock::time_point start, Clock::time_point sampleTime,
                 std::string_view error = {}) {
        const std::uint64_t atNs = sinceNs(start, sampleTime);
        const auto overrunDelta = delta(current.callback_overruns, previous.callback_overruns);
        const auto bufferDelta = delta(current.unavailable_buffers, previous.unavailable_buffers);
        const auto localDelta = delta(current.xruns, previous.xruns);
        append("callback_overrun", overrunDelta, atNs);
        append("unavailable_pipewire_buffer", bufferDelta, atNs);
        const std::uint64_t attributed = overrunDelta + bufferDelta;
        append("other_local_xrun_or_callback_failure",
               localDelta > attributed ? localDelta - attributed : 0, atNs,
               std::string(error));
        append("pipewire_xrun_recovery", delta(current.pipewire_xruns, previous.pipewire_xruns),
               atNs);
        if (current.device_delay_frames != 0 || current.callbacks != 0) {
            minimumDelayFrames = std::min(minimumDelayFrames, current.device_delay_frames);
            maximumDelayFrames = std::max(maximumDelayFrames, current.device_delay_frames);
        }
        if (current.state == divisi::PipeWireState::error && !sawStateError) {
            append("pipewire_state_error", 1, atNs, std::string(error));
            sawStateError = true;
        }
        previousSampleNs = atNs;
    }

    [[nodiscard]] Json delayJson(std::uint32_t sampleRate,
                                 std::int64_t finalDelayFrames) const {
        Json result{{"final_frames", finalDelayFrames},
                    {"final_ms", sampleRate == 0 ? 0.0 :
                        1000.0 * static_cast<double>(finalDelayFrames) / sampleRate}};
        if (minimumDelayFrames != std::numeric_limits<std::int64_t>::max()) {
            result["observed_min_frames"] = minimumDelayFrames;
            result["observed_max_frames"] = maximumDelayFrames;
            result["observed_min_ms"] = 1000.0 * static_cast<double>(minimumDelayFrames) / sampleRate;
            result["observed_max_ms"] = 1000.0 * static_cast<double>(maximumDelayFrames) / sampleRate;
        }
        return result;
    }
};

Json callbackDurationHistogramJson(const divisi::PipeWireStats& stats) {
    Json buckets = Json::array();
    std::uint64_t samples = 0;
    for (std::size_t index = 0; index < stats.callback_duration_buckets.size(); ++index) {
        const std::uint64_t count = stats.callback_duration_buckets[index];
        samples += count;
        if (count == 0) continue;
        Json bucket{{"index", index}, {"count", count}};
        if (index < divisi::PipeWireStats::callback_duration_range_buckets) {
            const std::uint64_t lower =
                index * divisi::PipeWireStats::callback_duration_bucket_width_ns;
            bucket["lower_ns"] = lower;
            bucket["upper_ns"] = lower +
                divisi::PipeWireStats::callback_duration_bucket_width_ns - 1U;
        } else {
            bucket["lower_ns"] = divisi::PipeWireStats::callback_duration_range_buckets *
                divisi::PipeWireStats::callback_duration_bucket_width_ns;
            bucket["upper_ns"] = nullptr;
            bucket["overflow"] = true;
        }
        buckets.push_back(std::move(bucket));
    }
    return Json{{"sample_count", samples},
                {"bucket_width_ns", divisi::PipeWireStats::callback_duration_bucket_width_ns},
                {"range_bucket_count", divisi::PipeWireStats::callback_duration_range_buckets},
                {"overflow_bucket_index", divisi::PipeWireStats::callback_duration_range_buckets},
                {"nonzero_buckets", std::move(buckets)},
                {"count_assignment",
                 "each sample is assigned by its fine histogram bucket's conservative upper bound; fixed maximum 257 nonzero buckets"}};
}

struct RealtimePressureFeedback {
    bool pressured{};
    std::uint32_t highP99Ticks{};
    std::uint32_t lowRecoveryTicks{};
    std::uint64_t sampledTicks{};
    std::uint64_t transitions{};
    std::uint64_t xrunTriggeredTransitions{};
    std::uint64_t p99TriggeredTransitions{};
    std::uint64_t recoveryTransitions{};

    std::optional<std::string> observe(const divisi::PipeWireStats& current,
                                       const divisi::PipeWireStats& previous) {
        ++sampledTicks;
        const bool newCounterEvent =
            current.xruns > previous.xruns ||
            current.callback_overruns > previous.callback_overruns ||
            current.pipewire_xruns > previous.pipewire_xruns;
        const auto highThresholdNs =
            divisi::pipewire_detail::block_budget_fraction_floor_ns(
                current.last_block_frames, current.sample_rate, 4U, 5U);
        const auto lowThresholdNs =
            divisi::pipewire_detail::block_budget_fraction_ceil_ns(
                current.last_block_frames, current.sample_rate, 3U, 5U);
        const bool highP99 = highThresholdNs != 0 &&
                             current.p99_callback_ns > highThresholdNs;
        const bool lowP99 = lowThresholdNs != 0 &&
                            current.p99_callback_ns < lowThresholdNs;
        if (!pressured) {
            if (newCounterEvent) {
                pressured = true;
                highP99Ticks = 0;
                lowRecoveryTicks = 0;
                ++transitions;
                ++xrunTriggeredTransitions;
                return "new_xrun_or_overrun_counter";
            }
            highP99Ticks = highP99 ? highP99Ticks + 1U : 0U;
            if (highP99Ticks >= 3U) {
                pressured = true;
                highP99Ticks = 0;
                lowRecoveryTicks = 0;
                ++transitions;
                ++p99TriggeredTransitions;
                return "p99_above_80_percent_for_3_ticks";
            }
            return std::nullopt;
        }

        highP99Ticks = 0;
        if (newCounterEvent) {
            lowRecoveryTicks = 0;
            return std::nullopt;
        }
        lowRecoveryTicks = lowP99 ? lowRecoveryTicks + 1U : 0U;
        if (lowRecoveryTicks >= 10U) {
            pressured = false;
            lowRecoveryTicks = 0;
            ++transitions;
            ++recoveryTransitions;
            return "no_new_errors_and_p99_below_60_percent_for_10_ticks";
        }
        return std::nullopt;
    }
};
template <class Stats>
Json observationProviderStatsJson(const Stats& stats) {
    return Json{{"realtime_pressure", stats.realtimePressure},
                {"configured_workers", stats.configuredWorkers},
                {"effective_concurrency", stats.effectiveConcurrency},
                {"queued_jobs", stats.queuedJobs},
                {"active_jobs", stats.activeJobs},
                {"running_jobs", stats.runningJobs},
                {"pressure_waiters", stats.pressureWaiters},
                {"pressure_waits", stats.pressureWaits},
                {"pressure_limited_jobs", stats.pressureLimitedJobs}};
}

Json liveCounterDelta(const divisi::LiveStats& before, const divisi::LiveStats& after) {
    return Json{{"rendered_callbacks", after.renderedCallbacks - before.renderedCallbacks},
                {"rendered_frames", after.renderedFrames - before.renderedFrames},
                {"dropped_manual_events", after.droppedManualEvents - before.droppedManualEvents},
                {"graph_adoptions", after.graphAdoptions - before.graphAdoptions},
                {"render_failures", after.renderFailures - before.renderFailures},
                {"parameter_events_applied", after.parameterEventsApplied - before.parameterEventsApplied},
                {"last_parameter_applied_monotonic_frame", after.lastParameterAppliedMonotonicFrame}};
}

Json realtimeRun(const Arguments& args) {
    LiveFixture fixture;
    fixture.start();
    auto& output = fixture.output();
    auto& live = fixture.live();

    const auto warmupEnd = Clock::now() + std::chrono::seconds(args.warmupSeconds);
    while (Clock::now() < warmupEnd) {
        if (output.state() != divisi::PipeWireState::streaming) {
            throw std::runtime_error("PipeWire stream left streaming state during warmup: " +
                                     output.last_error());
        }
        std::this_thread::sleep_for(100ms);
    }

    const divisi::LiveStats liveBefore = live.stats();
    output.reset_stats();
    const auto measurementStart = Clock::now();
    auto previous = output.stats();
    XrunRecorder xrunRecorder;
    xrunRecorder.observe(previous, previous, measurementStart, measurementStart);
    auto nextSample = measurementStart;
    const auto measurementEnd = measurementStart + std::chrono::seconds(args.durationSeconds);
    while (Clock::now() < measurementEnd) {
        nextSample += 100ms;
        std::this_thread::sleep_until(std::min(nextSample, measurementEnd));
        const auto current = output.stats();
        const auto sampleTime = Clock::now();
        xrunRecorder.observe(current, previous, measurementStart, sampleTime, output.last_error());
        previous = current;
        if (current.state != divisi::PipeWireState::streaming) break;
    }
    const auto measurementFinish = Clock::now();
    const auto finalStats = output.stats();
    const auto liveAfter = live.stats();
    const std::uint32_t realtimeBlockFrames = finalStats.last_block_frames != 0
        ? finalStats.last_block_frames : finalStats.quantum;
    const double blockBudgetNs = finalStats.sample_rate == 0 ? 0.0 :
        static_cast<double>(realtimeBlockFrames) * 1'000'000'000.0 / finalStats.sample_rate;
    const double p99Ratio = blockBudgetNs == 0.0 ? 0.0 : finalStats.p99_callback_ns / blockBudgetNs;
    const auto p99SeventyPercentCeilNs =
        divisi::pipewire_detail::block_budget_fraction_ceil_ns(
            realtimeBlockFrames, finalStats.sample_rate, 7U, 10U);
    const bool p99BelowSeventyPercent = p99SeventyPercentCeilNs != 0 &&
        finalStats.p99_callback_ns < p99SeventyPercentCeilNs;
    const bool settingsMatch = finalStats.sample_rate == kSampleRate &&
                               finalStats.quantum == kQuantum && realtimeBlockFrames == kQuantum;
    return Json{
        {"mode", "realtime"},
        {"required_settings", {{"sample_rate", kSampleRate}, {"quantum", kQuantum}}},
        {"negotiated", {{"sample_rate", finalStats.sample_rate},
                         {"quantum", finalStats.quantum},
                         {"last_block_frames", finalStats.last_block_frames},
                         {"device", "divisi-test-sink"},
                         {"settings_match", settingsMatch}}},
        {"warmup_seconds", args.warmupSeconds},
        {"requested_measurement_seconds", args.durationSeconds},
        {"actual_measurement_seconds", std::chrono::duration<double>(measurementFinish - measurementStart).count()},
        {"warmup_stats_reset", true},
        {"pipewire_stats", {{"callbacks", finalStats.callbacks},
                             {"frames_processed", finalStats.frames_processed},
                             {"local_xruns", finalStats.xruns},
                             {"callback_overruns", finalStats.callback_overruns},
                             {"pipewire_xruns", finalStats.pipewire_xruns},
                             {"unavailable_buffers", finalStats.unavailable_buffers},
                             {"last_callback_ns", finalStats.last_callback_ns},
                             {"p99_callback_ns", finalStats.p99_callback_ns},
                             {"p99_callback_ms", finalStats.p99_callback_ns / 1'000'000.0},
                             {"p99_9_callback_ns", finalStats.p999_callback_ns},
                             {"p99_9_callback_ms", finalStats.p999_callback_ns / 1'000'000.0},
                             {"max_callback_ns", finalStats.max_callback_ns},
                             {"max_callback_ms", finalStats.max_callback_ns / 1'000'000.0},
                             {"callback_duration_percentile_semantics", "p99/p99.9 use nearest-rank ceil(p*n), return zero with no callbacks, and return the exact max when their rank is the last sample; otherwise they are conservative histogram upper bounds with <=1/256 rank-value error. Both estimates are capped at max_callback_ns and maintain p99 <= p99.9 <= max."},
                             {"callback_duration_histogram", callbackDurationHistogramJson(finalStats)},
                             {"block_budget_ns", blockBudgetNs},
                             {"p99_fraction_of_block_budget", p99Ratio},
                             {"p99_70_percent_threshold_ceil_ns", p99SeventyPercentCeilNs},
                             {"p99_below_70_percent_budget", p99BelowSeventyPercent}}},
        {"output_device_delay", xrunRecorder.delayJson(finalStats.sample_rate,
                                                        finalStats.device_delay_frames)},
        {"xrun_timestamp_semantics", "counter changes are timestamped at first control-thread poll; each entry includes the poll observation window, not an RT callback event timestamp"},
        {"xrun_events", xrunRecorder.events},
        {"live_counter_delta", liveCounterDelta(liveBefore, liveAfter)},
        {"pipewire_error", output.last_error()}};
}

bool waitForAppliedValue(divisi::LiveRuntime& live, const divisi::LiveParameterTarget& target,
                         double expected, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        const auto snapshots = live.parameter_snapshots();
        const auto found = std::find_if(snapshots.begin(), snapshots.end(), [&](const auto& item) {
            return item.target.branch == target.branch &&
                   item.target.address.deviceId == target.address.deviceId &&
                   item.target.address.key == target.address.key;
        });
        if (found != snapshots.end() && std::abs(found->effectiveValue - expected) <= 1.0e-6) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

struct PendingGesture {
    std::uint64_t sequence{};
    double value{};
    Clock::time_point submittedAt{};
    std::uint64_t submittedFrame{};
};

struct GestureMeasurements {
    std::vector<std::uint64_t> latenciesNs;
    std::vector<std::uint64_t> frameDeltas;
    std::uint64_t submitted{};
    std::uint64_t enqueueRejected{};
    std::uint64_t missed{};
    std::uint64_t coalescedUnobserved{};
    std::uint64_t timedOut{};
    std::uint64_t endOfWindowUnobserved{};
    std::uint64_t skippedScheduleSlots{};
    std::uint64_t observerSamples{};
    std::uint64_t maxObserverIntervalNs{};
    std::deque<PendingGesture> pending;
};

void sampleAppliedGestures(divisi::LiveRuntime& live,
                           const divisi::LiveParameterTarget& target,
                           GestureMeasurements& measurements,
                           Clock::time_point& lastObserver) {
    ++measurements.observerSamples;
    const auto snapshots = live.parameter_snapshots();
    const auto observedAt = Clock::now();
    const std::uint64_t intervalNs = sinceNs(lastObserver, observedAt);
    measurements.maxObserverIntervalNs = std::max(measurements.maxObserverIntervalNs, intervalNs);
    lastObserver = observedAt;
    const auto found = std::find_if(snapshots.begin(), snapshots.end(), [&](const auto& item) {
        return item.target.branch == target.branch &&
               item.target.address.deviceId == target.address.deviceId &&
               item.target.address.key == target.address.key;
    });
    if (found != snapshots.end() && !measurements.pending.empty()) {
        const auto match = std::find_if(measurements.pending.begin(), measurements.pending.end(),
            [&](const PendingGesture& pending) {
                return std::abs(found->effectiveValue - pending.value) <= 1.0e-6;
            });
        if (match != measurements.pending.end()) {
            const auto skipped = static_cast<std::uint64_t>(
                std::distance(measurements.pending.begin(), match));
            measurements.missed += skipped;
            measurements.coalescedUnobserved += skipped;
            const std::uint64_t latencyNs = sinceNs(match->submittedAt, observedAt);
            measurements.latenciesNs.push_back(latencyNs);
            const auto observedFrame = live.transport().monotonicFrame;
            if (observedFrame >= match->submittedFrame)
                measurements.frameDeltas.push_back(observedFrame - match->submittedFrame);
            measurements.pending.erase(measurements.pending.begin(), std::next(match));
        }
    }
    while (!measurements.pending.empty() &&
           observedAt - measurements.pending.front().submittedAt > 500ms) {
        ++measurements.missed;
        ++measurements.timedOut;
        measurements.pending.pop_front();
    }
}

Json percentileSummary(std::vector<std::uint64_t> values, std::string_view unit,
                       double scale) {
    if (values.empty()) return Json{{"sample_count", 0}, {"unit", unit}};
    std::sort(values.begin(), values.end());
    const auto percentile = [&](double p) {
        const std::size_t index = static_cast<std::size_t>(std::ceil(p * values.size())) - 1U;
        return static_cast<double>(values[std::min(index, values.size() - 1U)]) / scale;
    };
    return Json{{"sample_count", values.size()}, {"unit", unit},
                {"p50", percentile(0.50)}, {"p95", percentile(0.95)},
                {"p99", percentile(0.99)},
                {"max", static_cast<double>(values.back()) / scale}};
}

struct TempRepository {
    std::filesystem::path root;
    bool removed{};

    TempRepository() {
        const auto stamp = Clock::now().time_since_epoch().count();
        root = std::filesystem::current_path() / "build" / "Bench" /
               ("performance-observation-" + std::to_string(::getpid()) + "-" +
                std::to_string(stamp));
        std::filesystem::create_directories(root);
        root = std::filesystem::absolute(root);
    }
    ~TempRepository() {
        if (!removed) {
            std::error_code ignored;
            std::filesystem::remove_all(root, ignored);
        }
    }
    bool cleanup() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        removed = !error && !std::filesystem::exists(root);
        return removed;
    }
};

struct CacheMetrics {
    std::uint64_t files{};
    std::uint64_t bytes{};
};

CacheMetrics cacheMetrics(const std::filesystem::path& root) {
    CacheMetrics result;
    const auto cache = root / ".observation-cache";
    std::error_code error;
    if (!std::filesystem::exists(cache, error)) return result;
    for (std::filesystem::recursive_directory_iterator it(cache, error), end;
         !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        ++result.files;
        result.bytes += it->file_size(error);
        if (error) error.clear();
    }
    return result;
}

struct ProcMetrics {
    std::optional<std::uint64_t> rssKb;
    std::optional<std::uint64_t> threadCount;
    std::optional<std::uint64_t> fdCount;
    std::uint64_t childProcessCount{};
};

std::optional<std::uint64_t> statusValue(std::string_view key) {
    std::ifstream status("/proc/self/status");
    std::string name;
    while (status >> name) {
        if (name == key) {
            std::uint64_t value{};
            status >> value;
            return value;
        }
        std::string rest;
        std::getline(status, rest);
    }
    return std::nullopt;
}

std::uint64_t childProcessCount() {
    std::uint64_t count = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator it("/proc", error), end; !error && it != end;
         it.increment(error)) {
        const std::string pidText = it->path().filename().string();
        if (pidText.empty() || !std::all_of(pidText.begin(), pidText.end(),
                                            [](unsigned char c) { return std::isdigit(c); })) continue;
        std::ifstream stat(it->path() / "stat");
        std::string line;
        std::getline(stat, line);
        const std::size_t close = line.rfind(')');
        if (close == std::string::npos || close + 2 >= line.size()) continue;
        std::istringstream fields(line.substr(close + 2));
        char state{};
        long parent{};
        fields >> state >> parent;
        if (parent == static_cast<long>(::getpid())) ++count;
    }
    return count;
}

ProcMetrics processMetrics() {
    ProcMetrics result;
    result.rssKb = statusValue("VmRSS:");
    result.threadCount = statusValue("Threads:");
    std::error_code error;
    const auto fds = std::filesystem::directory_iterator("/proc/self/fd", error);
    if (!error) {
        std::uint64_t count = 0;
        for (auto it = fds; it != std::filesystem::directory_iterator{}; it.increment(error)) {
            if (error) break;
            ++count;
        }
        if (!error) result.fdCount = count;
    }
    result.childProcessCount = childProcessCount();
    return result;
}

Json processMetricsJson(const ProcMetrics& value) {
    Json result{{"child_process_count", value.childProcessCount}};
    result["rss_kb"] = value.rssKb ? Json(*value.rssKb) : Json(nullptr);
    result["thread_count"] = value.threadCount ? Json(*value.threadCount) : Json(nullptr);
    result["open_fd_count"] = value.fdCount ? Json(*value.fdCount) : Json(nullptr);
    return result;
}
Json engineGraphLifecycleJson(const divisi::EngineGraphLifecycleSnapshot& current,
                              const divisi::EngineGraphLifecycleSnapshot& baseline) {
    const std::uint64_t created = current.totalCreated >= baseline.totalCreated
        ? current.totalCreated - baseline.totalCreated : 0;
    const std::uint64_t destroyed = current.totalDestroyed >= baseline.totalDestroyed
        ? current.totalDestroyed - baseline.totalDestroyed : 0;
    const std::int64_t liveDelta = current.liveGraphs >= baseline.liveGraphs
        ? static_cast<std::int64_t>(current.liveGraphs - baseline.liveGraphs)
        : -static_cast<std::int64_t>(baseline.liveGraphs - current.liveGraphs);
    return Json{{"process_wide_scope", true},
                {"baseline_live_graphs", baseline.liveGraphs},
                {"live_graphs", current.liveGraphs},
                {"live_graph_delta", liveDelta},
                {"total_created_delta", created},
                {"total_destroyed_delta", destroyed},
                {"created_destroyed_balanced", created == destroyed},
                {"returned_to_baseline", current.liveGraphs == baseline.liveGraphs}};
}


Json cacheMetricsJson(const CacheMetrics& value) {
    return Json{{"artifact_count", value.files}, {"artifact_bytes", value.bytes}};
}

std::uint64_t parseFrames(const Json& result) {
    if (result.contains("frame_count") && result.at("frame_count").is_number_integer())
        return result.at("frame_count").get<std::uint64_t>();
    if (result.contains("frames") && result.at("frames").is_number_integer())
        return result.at("frames").get<std::uint64_t>();
    return 0;
}

bool renderedArtifactExists(const Json& result) {
    if (!result.contains("media") || !result.at("media").is_object() ||
        !result.at("media").contains("path")) return false;
    const std::filesystem::path path = result.at("media").at("path").get<std::string>();
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && !error &&
           std::filesystem::file_size(path, error) > 44U && !error;
}

divisi::ClientContext observerClient(std::string id) {
    divisi::ClientContext client;
    client.clientId = std::move(id);
    client.permissions.insert(divisi::Permission::observe);
    client.audioMediaAllowed = true;
    client.localFileRefsAllowed = true;
    return client;
}

divisi::Project candidateProject(std::uint64_t sequence) {
    divisi::Project project = divisi::make_demo_project(divisi::DemoVariant::filter, true);
    project.revisionId = "performance-candidate-" + std::to_string(sequence);
    if (auto* filter = divisi::findDevice(project, kGestureDevice)) {
        filter->parameters[std::string(kGestureKey)] =
            0.5 + static_cast<double>(sequence % 1000U) * 0.01;
    }
    return project;
}

Json acceptedJob(divisi::IndependentObservationProvider& provider, const divisi::Project& project,
                 const std::filesystem::path& root, const divisi::ClientContext& client,
                 double durationSeconds, std::optional<double> startSeconds = std::nullopt) {
    Json params{{"signal", "master"}, {"duration_seconds", durationSeconds},
                {"sample_rate", kSampleRate}, {"format", "float32"},
                {"branch", kBranch}, {"revision", project.revisionId}};
    if (startSeconds) params["start_seconds"] = *startSeconds;
    return provider.submit("listen", params, project, root, client);
}

Json waitTerminal(divisi::IndependentObservationProvider& provider, const std::string& id,
                  const divisi::Project& project, const std::filesystem::path& root,
                  const divisi::ClientContext& client, std::chrono::milliseconds timeout,
                  const std::function<void()>& onPoll = {}) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        Json status = provider.submit("observation.status", {{"observation_id", id}},
                                      project, root, client);
        if (status.contains("error")) throw std::runtime_error("observation status: " + status.dump());
        const std::string state = status.value("state", "failed");
        if (state == "completed" || state == "failed" || state == "cancelled") return status;
        if (onPoll) onPoll();
        std::this_thread::sleep_for(5ms);
    }
    throw std::runtime_error("observation job did not reach a terminal state before timeout");
}

Json getResult(divisi::IndependentObservationProvider& provider, const std::string& id,
               const divisi::Project& project, const std::filesystem::path& root,
               const divisi::ClientContext& client) {
    const Json response = provider.submit("observation.get", {{"observation_id", id}},
                                          project, root, client);
    if (!response.contains("result")) throw std::runtime_error("observation.get failed: " + response.dump());
    return response.at("result");
}

struct QueueBackpressureResult {
    Json report;
    std::uint64_t acceptedJobs{};
    std::uint64_t cancelledJobs{};
    std::uint64_t cancelledWithoutArtifact{};
    divisi::EngineGraphLifecycleSnapshot blockerRunningGraphs{};
    divisi::EngineGraphLifecycleSnapshot afterIdleGraphs{};
};

QueueBackpressureResult runQueueBackpressureProbe(
    divisi::IndependentObservationProvider& provider,
    const std::filesystem::path& root,
    const divisi::ClientContext& client,
    const divisi::EngineGraphLifecycleSnapshot& graphBaseline) {
    constexpr std::uint32_t queueCapacity = kObservationQueueCapacity;
    QueueBackpressureResult result;
    auto blocker = candidateProject(700'000U);
    blocker.revisionId = "performance-backpressure-blocker";
    Json blockerAccepted = acceptedJob(provider, blocker, root, client, 30.0, 600.0);
    if (!blockerAccepted.value("accepted", false))
        throw std::runtime_error("backpressure blocker submission failed: " + blockerAccepted.dump());
    ++result.acceptedJobs;
    const std::string blockerId = blockerAccepted.at("observation_id").get<std::string>();

    const auto runningDeadline = Clock::now() + 10s;
    bool blockerGraphReady = false;
    while (Clock::now() < runningDeadline) {
        const Json status = provider.submit("observation.status", {{"observation_id", blockerId}},
                                            blocker, root, client);
        if (status.contains("error"))
            throw std::runtime_error("backpressure blocker status failed: " + status.dump());
        const std::string state = status.value("state", "failed");
        if (state == "failed" || state == "cancelled" || state == "completed")
            throw std::runtime_error("backpressure blocker terminated before queue saturation: " +
                                     status.dump());
        const auto graphSnapshot = divisi::Engine::process_graph_lifecycle_snapshot();
        if (state == "running" && graphSnapshot.liveGraphs > graphBaseline.liveGraphs) {
            result.blockerRunningGraphs = graphSnapshot;
            blockerGraphReady = true;
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    if (!blockerGraphReady)
        throw std::runtime_error("backpressure blocker never held an active Engine graph");

    struct QueuedJob {
        std::string id;
        divisi::Project project;
    };
    std::vector<QueuedJob> queued;
    queued.reserve(queueCapacity + 1U);
    for (std::uint32_t index = 0; index < queueCapacity; ++index) {
        auto project = candidateProject(700'001U + index);
        project.revisionId = "performance-backpressure-queued-" + std::to_string(index);
        Json accepted = acceptedJob(provider, project, root, client, 30.0);
        if (!accepted.value("accepted", false))
            throw std::runtime_error("bounded backpressure queue rejected before capacity: " +
                                     accepted.dump());
        ++result.acceptedJobs;
        queued.push_back({accepted.at("observation_id").get<std::string>(),
                          std::move(project)});
        accepted = Json::object();
    }

    auto overflowProject = candidateProject(700'010U);
    overflowProject.revisionId = "performance-backpressure-overflow";
    Json overflow = acceptedJob(provider, overflowProject, root, client, 30.0);
    const bool overflowAccepted = overflow.value("accepted", false);
    std::string overflowCode;
    if (overflow.contains("error"))
        overflowCode = overflow.at("error").value("code", "");
    if (overflowAccepted) {
        ++result.acceptedJobs;
        queued.push_back({overflow.at("observation_id").get<std::string>(),
                          std::move(overflowProject)});
    }
    const bool overflowRejectedAsBusy = !overflowAccepted && overflowCode == "BUSY";

    for (QueuedJob& job : queued) {
        const Json cancellation = provider.submit("observation.cancel", {{"observation_id", job.id}},
                                                   job.project, root, client);
        if (!cancellation.value("cancelled", false))
            throw std::runtime_error("queued backpressure job was not cancellable: " + cancellation.dump());
        const Json terminal = waitTerminal(provider, job.id, job.project, root, client, 5s);
        if (terminal.value("state", "") != "cancelled")
            throw std::runtime_error("queued backpressure job did not release: " + terminal.dump());
        ++result.cancelledJobs;
        if (!std::filesystem::exists(root / ".observation-cache" / (job.id + ".wav")))
            ++result.cancelledWithoutArtifact;
    }
    const Json blockerCancellation = provider.submit(
        "observation.cancel", {{"observation_id", blockerId}}, blocker, root, client);
    if (!blockerCancellation.value("cancelled", false))
        throw std::runtime_error("running backpressure blocker was not cancellable");
    const Json blockerTerminal = waitTerminal(provider, blockerId, blocker, root, client, 10s);
    if (blockerTerminal.value("state", "") != "cancelled")
        throw std::runtime_error("backpressure blocker did not terminate cancelled: " +
                                 blockerTerminal.dump());
    ++result.cancelledJobs;
    if (!std::filesystem::exists(root / ".observation-cache" / (blockerId + ".wav")))
        ++result.cancelledWithoutArtifact;
    result.afterIdleGraphs = divisi::Engine::process_graph_lifecycle_snapshot();

    result.report = Json{{"provider_queue_capacity", queueCapacity},
                         {"single_worker_blocker_reached_running_graph", blockerGraphReady},
                         {"queued_candidates_accepted", queueCapacity},
                         {"overflow_error_code", overflowCode},
                         {"overflow_rejected_as_busy", overflowRejectedAsBusy},
                         {"overflow_was_accepted", overflowAccepted},
                         {"queued_jobs_cancelled", result.cancelledJobs -
                                                        static_cast<std::uint64_t>(1)},
                         {"blocker_cancelled", true},
                         {"cancelled_without_partial_artifact", result.cancelledWithoutArtifact},
                         {"engine_graphs_while_blocked",
                          engineGraphLifecycleJson(result.blockerRunningGraphs, graphBaseline)},
                         {"engine_graphs_after_queue_drained",
                          engineGraphLifecycleJson(result.afterIdleGraphs, graphBaseline)},
                         {"backpressure_observable", overflowRejectedAsBusy}};
    queued.clear();
    blocker = {};
    overflowProject = {};
    blockerAccepted = Json::object();
    overflow = Json::object();
    return result;
}

Json resourceRun(const Arguments& args) {
    TempRepository repository;
    const auto initialProcess = processMetrics();
    const auto graphBaseline = divisi::Engine::process_graph_lifecycle_snapshot();
    std::uint64_t graphBalanceFailures = 0;
    std::uint64_t maximumLiveGraphs = graphBaseline.liveGraphs;
    Json graphIdleCheckpoints = Json::array();
    Json checkpoints = Json::array();
    std::uint64_t completed = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t failed = 0;
    std::uint64_t cancelledWithoutArtifact = 0;
    std::uint64_t totalRenderedFrames = 0;
    std::uint64_t verifiedArtifacts = 0;
    std::uint64_t submitted = 0;
    std::string firstId;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> rssSamples;
    std::uint64_t maxCacheFiles = 0;
    std::uint64_t maxCacheBytes = 0;
    const std::uint32_t retentionCap = 8;
    ProcMetrics afterProviderShutdown;
    CacheMetrics cacheBeforeRootCleanup;
    std::uint64_t warmupRssKb = 0;
    bool warmupRssAvailable = false;
    bool firstHandleEvicted = false;
    bool rootCleaned = false;
    std::uint64_t queueProbeAccepted = 0;
    std::uint64_t queueProbeCancelled = 0;
    std::uint64_t queueProbeCancelledWithoutArtifact = 0;
    bool queueProbeOverflowRejected = false;
    bool queueProbeNoPartialArtifacts = true;
    QueueBackpressureResult queueProbeResult;
    divisi::EngineGraphLifecycleSnapshot graphAfterProviderDrop{};

    {
        divisi::ObservationProviderOptions options;
        options.workerCount = 1;
        options.maxQueuedJobs = kObservationQueueCapacity;
        options.maxRetainedJobs = retentionCap;
        options.artifactLifetime = 1h;
        divisi::IndependentObservationProvider provider(options);
        const auto client = observerClient("performance-resource-owner");
        const auto recordIdleGraph = [&](std::string_view stage, std::uint64_t candidateIndex) {
            const auto snapshot = divisi::Engine::process_graph_lifecycle_snapshot();
            maximumLiveGraphs = std::max(maximumLiveGraphs, snapshot.liveGraphs);
            Json check = engineGraphLifecycleJson(snapshot, graphBaseline);
            check["stage"] = stage;
            if (candidateIndex != 0) check["candidate_index"] = candidateIndex;
            if (!check.value("returned_to_baseline", false) ||
                !check.value("created_destroyed_balanced", false)) {
                ++graphBalanceFailures;
            }
            graphIdleCheckpoints.push_back(std::move(check));
            return snapshot;
        };
        const std::function<void()> sampleGraphPeak = [&] {
            const auto snapshot = divisi::Engine::process_graph_lifecycle_snapshot();
            maximumLiveGraphs = std::max(maximumLiveGraphs, snapshot.liveGraphs);
        };
        (void)recordIdleGraph("provider-started-idle", 0);
        queueProbeResult = runQueueBackpressureProbe(provider, repository.root, client, graphBaseline);
        queueProbeAccepted = queueProbeResult.acceptedJobs;
        queueProbeCancelled = queueProbeResult.cancelledJobs;
        queueProbeCancelledWithoutArtifact = queueProbeResult.cancelledWithoutArtifact;
        queueProbeOverflowRejected = queueProbeResult.report.value("overflow_rejected_as_busy", false);
        queueProbeNoPartialArtifacts = queueProbeCancelled == queueProbeCancelledWithoutArtifact;
        (void)recordIdleGraph("queue-saturation-drained", 0);
        maximumLiveGraphs = std::max(maximumLiveGraphs,
                                     queueProbeResult.blockerRunningGraphs.liveGraphs);

        auto warmupProject = candidateProject(0);
        warmupProject.revisionId = "performance-resource-warmup";
        Json warmupAccepted = acceptedJob(provider, warmupProject, repository.root, client, 0.05);
        if (!warmupAccepted.value("accepted", false))
            throw std::runtime_error("resource warmup submission failed: " + warmupAccepted.dump());
        const std::string warmupId = warmupAccepted.at("observation_id").get<std::string>();
        const Json warmupStatus = waitTerminal(provider, warmupId, warmupProject,
                                               repository.root, client, 15s, sampleGraphPeak);
        if (warmupStatus.value("state", "") != "completed")
            throw std::runtime_error("resource warmup did not complete: " + warmupStatus.dump());
        const Json warmupResult = getResult(provider, warmupId, warmupProject,
                                            repository.root, client);
        totalRenderedFrames += parseFrames(warmupResult);
        if (!renderedArtifactExists(warmupResult))
            throw std::runtime_error("resource warmup did not publish a readable WAV artifact");
        ++verifiedArtifacts;
        const auto warmedProcess = processMetrics();
        if (warmedProcess.rssKb) {
            warmupRssKb = *warmedProcess.rssKb;
            warmupRssAvailable = true;
        }
        warmupAccepted = Json::object();
        (void)recordIdleGraph("warmup-render-complete", 0);

        for (std::uint32_t index = 1; index <= args.iterations; ++index) {
            auto project = candidateProject(index);
            const bool shouldCancel = index % 10U == 0 || index == args.iterations;
            Json accepted = acceptedJob(provider, project, repository.root, client,
                                        shouldCancel ? 30.0 : 0.1,
                                        shouldCancel ? std::optional<double>{600.0} : std::nullopt);
            if (!accepted.value("accepted", false)) {
                ++failed;
                throw std::runtime_error("candidate job submission failed: " + accepted.dump());
            }
            ++submitted;
            const std::string id = accepted.at("observation_id").get<std::string>();
            if (firstId.empty()) firstId = id;
            if (shouldCancel) {
                (void)provider.submit("observation.cancel", {{"observation_id", id}},
                                      project, repository.root, client);
            }
            const Json status = waitTerminal(provider, id, project, repository.root,
                                             client, shouldCancel ? 15s : 20s, sampleGraphPeak);
            if (status.value("state", "") == "completed") {
                const Json result = getResult(provider, id, project, repository.root, client);
                totalRenderedFrames += parseFrames(result);
                if (!renderedArtifactExists(result))
                    throw std::runtime_error("completed resource candidate has no WAV artifact");
                ++verifiedArtifacts;
                ++completed;
            } else if (status.value("state", "") == "cancelled") {
                ++cancelled;
                if (!std::filesystem::exists(repository.root / ".observation-cache" /
                                             (id + ".wav"))) {
                    ++cancelledWithoutArtifact;
                }
            } else {
                ++failed;
                throw std::runtime_error("candidate job failed: " + status.dump());
            }
            accepted = Json::object();
            (void)recordIdleGraph("candidate-terminal", index);

            if (index % 10U == 0U || index == args.iterations) {
                const auto proc = processMetrics();
                const auto cache = cacheMetrics(repository.root);
                if (proc.rssKb) rssSamples.emplace_back(index, *proc.rssKb);
                maxCacheFiles = std::max(maxCacheFiles, cache.files);
                maxCacheBytes = std::max(maxCacheBytes, cache.bytes);
                checkpoints.push_back(Json{{"candidate_index", index},
                                           {"process", processMetricsJson(proc)},
                                           {"cache", cacheMetricsJson(cache)}});
            }
        }

        const Json oldStatus = provider.submit("observation.status", {{"observation_id", firstId}},
                                               candidateProject(1), repository.root, client);
        firstHandleEvicted = oldStatus.contains("error") &&
                             oldStatus.at("error").value("code", "") == "NOT_FOUND";
        provider.shutdown();
        (void)recordIdleGraph("provider-shutdown", args.iterations);
        cacheBeforeRootCleanup = cacheMetrics(repository.root);
    }

    afterProviderShutdown = processMetrics();
    graphAfterProviderDrop = divisi::Engine::process_graph_lifecycle_snapshot();
    maximumLiveGraphs = std::max(maximumLiveGraphs, graphAfterProviderDrop.liveGraphs);
    Json finalGraphSnapshot = engineGraphLifecycleJson(graphAfterProviderDrop, graphBaseline);
    finalGraphSnapshot["stage"] = "after-provider-destruction";
    if (!finalGraphSnapshot.value("returned_to_baseline", false) ||
        !finalGraphSnapshot.value("created_destroyed_balanced", false)) {
        ++graphBalanceFailures;
    }
    graphIdleCheckpoints.push_back(std::move(finalGraphSnapshot));
    rootCleaned = repository.cleanup();
    const auto finalCache = cacheMetrics(repository.root);

    double rssSlope = 0.0;
    if (rssSamples.size() >= 2) {
        const std::size_t split = rssSamples.size() / 2U;
        const auto [firstIndex, firstRss] = rssSamples[split];
        const auto [lastIndex, lastRss] = rssSamples.back();
        if (lastIndex > firstIndex) {
            rssSlope = static_cast<double>(static_cast<std::int64_t>(lastRss) -
                                           static_cast<std::int64_t>(firstRss)) /
                       static_cast<double>(lastIndex - firstIndex);
        }
    }
    Json rssSamplesJson = Json::array();
    for (const auto& [index, rss] : rssSamples)
        rssSamplesJson.push_back({{"candidate_index", index}, {"rss_kb", rss}});

    return Json{
        {"mode", "resources"},
        {"candidate_renderer", "IndependentObservationProvider.listen -> Engine/Media offline render"},
        {"studio_wrapper_used", false},
        {"candidate_snapshots_created", submitted},
        {"backpressure_probe_snapshots_created", kObservationQueueCapacity + 2U},
        {"warmup_renders", 1},
        {"jobs_submitted", submitted + 1U + queueProbeAccepted},
        {"jobs_completed", completed + 1U},
        {"jobs_cancelled", cancelled + queueProbeCancelled},
        {"jobs_failed", failed},
        {"cancelled_jobs_without_partial_artifact",
         cancelledWithoutArtifact + queueProbeCancelledWithoutArtifact},
        {"rendered_frames_in_completed_jobs", totalRenderedFrames},
        {"render_artifacts_verified", verifiedArtifacts},
        {"provider_worker_count", 1},
        {"provider_queue_capacity", kObservationQueueCapacity},
        {"provider_retained_job_cap", retentionCap},
        {"queue_saturation_probe", queueProbeResult.report},
        {"backpressure_observable", queueProbeOverflowRejected},
        {"cancelled_probe_snapshots_released_without_artifact", queueProbeNoPartialArtifacts},
        {"retained_cache_peak", {{"artifact_count", maxCacheFiles}, {"artifact_bytes", maxCacheBytes}}},
        {"cache_at_end_before_provider_drop", cacheMetricsJson(cacheBeforeRootCleanup)},
        {"cache_after_root_cleanup", cacheMetricsJson(finalCache)},
        {"first_observation_handle_evicted_after_limit", firstHandleEvicted},
        {"rss_kb_after_cache_warmup", warmupRssAvailable ? Json(warmupRssKb) : Json(nullptr)},
        {"rss_slope_kb_per_candidate_last_half", rssSlope},
        {"rss_checkpoint_samples", rssSamplesJson},
        {"process_before_provider", processMetricsJson(initialProcess)},
        {"process_after_provider_shutdown", processMetricsJson(afterProviderShutdown)},
        {"engine_graph_lifecycle", {{"process_wide_scope", true},
                                    {"baseline_live_graphs", graphBaseline.liveGraphs},
                                    {"maximum_live_graphs_observed", maximumLiveGraphs},
                                    {"after_provider_destruction",
                                     engineGraphLifecycleJson(graphAfterProviderDrop, graphBaseline)},
                                    {"idle_cycle_balance_failures", graphBalanceFailures},
                                    {"returned_to_baseline_each_idle_cycle", graphBalanceFailures == 0},
                                    {"idle_cycle_snapshots", graphIdleCheckpoints}}},
        {"temporary_repository_removed", rootCleaned},
        {"resource_scope", "Candidate revisions are immutable project snapshots, not permanent branches. Engine graph counters are process-wide; no unrelated main/monitor Engine exists in resources mode."},
        {"resource_checkpoints", checkpoints}};
}

struct OfflineSlot {
    std::string id;
    divisi::Project project;
    bool active{};
    bool observedQueued{};
    bool observedRunning{};
    double lastProgress{};
};

Json concurrentRun(const Arguments& args) {
    TempRepository repository;
    LiveFixture fixture;
    fixture.start();
    auto& live = fixture.live();
    auto& output = fixture.output();
    const auto warmupEnd = Clock::now() + std::chrono::seconds(args.warmupSeconds);
    while (Clock::now() < warmupEnd) {
        if (output.state() != divisi::PipeWireState::streaming)
            throw std::runtime_error("private PipeWire left streaming state during concurrent warmup");
        std::this_thread::sleep_for(100ms);
    }

    const divisi::LiveParameterTarget target{std::string(kBranch),
        divisi::ParameterAddress{std::string(kGestureDevice), std::string(kGestureKey)}};
    const double initialValue = 0.55;
    const std::uint64_t generation = live.target_generation(target);
    if (!live.parameter_gesture_begin({target, generation, initialValue, divisi::liveFrameNow}))
        throw std::runtime_error("could not begin measured parameter gesture");
    if (!waitForAppliedValue(live, target, initialValue, 5s))
        throw std::runtime_error("initial gesture value was not observed in Live parameter snapshots");

    const auto liveGraphBaseline = divisi::Engine::process_graph_lifecycle_snapshot();
    divisi::ObservationProviderOptions observationOptions;
    observationOptions.workerCount = 2;
    observationOptions.maxQueuedJobs = 2;
    observationOptions.maxRetainedJobs = 8;
    observationOptions.artifactLifetime = 1h;
    Json xrunEvents = Json::array();
    Json processCheckpoints = Json::array();
    Json graphCheckpoints = Json::array();
    GestureMeasurements gestures;
    std::uint64_t candidateSequence = 1;
    std::uint64_t offlineJobsSubmitted = 0;
    std::uint64_t offlineJobsCompleted = 0;
    std::uint64_t offlineJobsCancelled = 0;
    std::uint64_t offlineJobsFailed = 0;
    std::uint64_t offlineBusy = 0;
    std::uint64_t offlineFrames = 0;
    std::uint64_t offlineArtifactsVerified = 0;
    std::uint64_t offlineMaxInflight = 0;
    std::uint64_t offlineJobsObservedQueued = 0;
    std::uint64_t offlineJobsObservedRunning = 0;
    std::uint64_t offlineProgressSamples = 0;
    std::uint64_t offlineProgressAdvances = 0;
    double offlineMaximumProgress = 0.0;
    std::uint64_t checkpointMaxCacheFiles = 0;
    std::uint64_t checkpointMaxCacheBytes = 0;
    ProcMetrics afterProviderShutdown;
    CacheMetrics cacheAtStop;
    CacheMetrics cacheAtMeasurementEnd;
    CacheMetrics cacheAfterCleanup;
    bool repositoryRemoved = false;
    divisi::LiveStats liveBefore;
    divisi::LiveStats liveAfter;
    divisi::LiveStats liveAfterGrace;
    divisi::PipeWireStats finalStats;
    divisi::EngineGraphLifecycleSnapshot graphAfterProviderDrop{};
    divisi::EngineGraphLifecycleSnapshot graphAfterWorkersIdle{};
    std::uint64_t graphBalanceFailures = 0;
    std::uint64_t maximumLiveGraphs = liveGraphBaseline.liveGraphs;
    std::string finalPipeWireError;
    std::int64_t minDelay = std::numeric_limits<std::int64_t>::max();
    std::int64_t maxDelay = std::numeric_limits<std::int64_t>::min();
    bool settingsMatch = false;
    double actualSeconds = 0.0;
    double postMeasurementGraceMs = 0.0;
    divisi::ObservationProviderStats providerStatsAtStart{};
    divisi::ObservationProviderStats providerStatsAtMeasurementEnd{};
    divisi::ObservationProviderStats providerStatsAfterGrace{};
    divisi::ObservationProviderStats providerStatsAfterShutdown{};
    RealtimePressureFeedback pressureFeedback;
    Json pressureTransitions = Json::array();
    std::size_t maximumEffectiveConcurrency = 0;
    std::size_t maximumQueuedJobs = 0;
    std::size_t maximumActiveJobs = 0;
    std::size_t maximumRunningJobs = 0;
    std::size_t maximumPressureWaiters = 0;
    std::uint64_t maximumPressureWaits = 0;
    std::uint64_t maximumPressureLimitedJobs = 0;
    {
        divisi::IndependentObservationProvider provider(observationOptions);
        const auto client = observerClient("performance-concurrent-owner");
        const auto updateProviderMaxima = [&](const divisi::ObservationProviderStats& stats) {
            maximumEffectiveConcurrency = std::max(maximumEffectiveConcurrency,
                                                   stats.effectiveConcurrency);
            maximumQueuedJobs = std::max(maximumQueuedJobs, stats.queuedJobs);
            maximumActiveJobs = std::max(maximumActiveJobs, stats.activeJobs);
            maximumRunningJobs = std::max(maximumRunningJobs, stats.runningJobs);
            maximumPressureWaiters = std::max(maximumPressureWaiters, stats.pressureWaiters);
            maximumPressureWaits = std::max(maximumPressureWaits, stats.pressureWaits);
            maximumPressureLimitedJobs = std::max(maximumPressureLimitedJobs,
                                                  stats.pressureLimitedJobs);
        };
        const auto observeGraphPeak = [&] {
            const auto snapshot = divisi::Engine::process_graph_lifecycle_snapshot();
            maximumLiveGraphs = std::max(maximumLiveGraphs, snapshot.liveGraphs);
            return snapshot;
        };
        const auto recordGraphCheckpoint = [&](std::string_view stage,
                                               std::uint64_t activeJobs) {
            const auto snapshot = observeGraphPeak();
            Json value = engineGraphLifecycleJson(snapshot, liveGraphBaseline);
            value["stage"] = stage;
            value["active_offline_jobs"] = activeJobs;
            graphCheckpoints.push_back(std::move(value));
        };
        provider.setRealtimePressure(false);
        providerStatsAtStart = provider.stats();
        updateProviderMaxima(providerStatsAtStart);
        std::array<OfflineSlot, 2> slots{};
        const auto submitSlot = [&](OfflineSlot& slot) {
            slot.project = candidateProject(candidateSequence++);
            Json accepted = acceptedJob(provider, slot.project, repository.root, client, 1.0);
            if (!accepted.value("accepted", false)) {
                if (accepted.contains("error") &&
                    accepted.at("error").value("code", "") == "BUSY") {
                    ++offlineBusy;
                    return false;
                }
                ++offlineJobsFailed;
                throw std::runtime_error("concurrent offline candidate submission failed: " + accepted.dump());
            }
            slot.id = accepted.at("observation_id").get<std::string>();
            slot.active = true;
            slot.observedQueued = accepted.value("state", "") == "queued";
            slot.observedRunning = false;
            slot.lastProgress = 0.0;
            if (slot.observedQueued) ++offlineJobsObservedQueued;
            ++offlineJobsSubmitted;
            accepted = Json::object();
            return true;
        };

        output.reset_stats();
        liveBefore = live.stats();
        const auto measurementStart = Clock::now();
        for (auto& slot : slots) (void)submitSlot(slot);
        providerStatsAtStart = provider.stats();
        updateProviderMaxima(providerStatsAtStart);
        recordGraphCheckpoint("measurement_start", 2);
        auto previousStats = output.stats();
        XrunRecorder recorder;
        recorder.observe(previousStats, previousStats, measurementStart, measurementStart);

        const double gesturePeriodMs = 1000.0 / 60.0;
        const auto gesturePeriod = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double, std::milli>(gesturePeriodMs));
        const auto samplePeriod = 1ms;
        const auto jobPollPeriod = 10ms;
        auto nextGesture = measurementStart;
        auto nextSample = measurementStart;
        auto nextJobPoll = measurementStart;
        auto lastObserver = measurementStart;
        auto nextCheckpoint = measurementStart + 10s;
        const auto measurementEnd = measurementStart + std::chrono::seconds(args.durationSeconds);
        auto nextPressureTick = measurementStart;
        auto previousPressureStats = previousStats;
        std::uint64_t maxInflight = 0;
        const double valueSpan = 19.5;
        const std::uint64_t uniqueValues = 200'000;

        while (Clock::now() < measurementEnd) {
            const auto now = Clock::now();
            if (now >= nextGesture) {
                if (now > nextGesture + gesturePeriod) {
                    const auto latePeriods = std::chrono::duration_cast<Clock::duration>(now - nextGesture).count() /
                                             std::max<std::int64_t>(1, gesturePeriod.count());
                    gestures.skippedScheduleSlots += static_cast<std::uint64_t>(std::max<std::int64_t>(0, latePeriods));
                    nextGesture = now + gesturePeriod;
                } else {
                    nextGesture += gesturePeriod;
                }
                const std::uint64_t sequence = gestures.submitted + gestures.enqueueRejected;
                const double value = 0.2 + valueSpan *
                    static_cast<double>(sequence % uniqueValues) / static_cast<double>(uniqueValues - 1U);
                const auto submittedAt = Clock::now();
                const auto submittedFrame = live.transport().monotonicFrame;
                if (live.parameter_gesture_change({target, generation, value, divisi::liveFrameNow})) {
                    ++gestures.submitted;
                    gestures.pending.push_back({sequence, value, submittedAt, submittedFrame});
                } else {
                    ++gestures.enqueueRejected;
                }

            }
            const auto pollStart = Clock::now();
            if (pollStart >= nextSample) {
                sampleAppliedGestures(live, target, gestures, lastObserver);
                nextSample = lastObserver + samplePeriod;
            }

            if (Clock::now() >= nextJobPoll) {
                for (auto& slot : slots) {
                    if (!slot.active) {
                        (void)submitSlot(slot);
                        continue;
                    }
                    const Json status = provider.submit("observation.status",
                        {{"observation_id", slot.id}}, slot.project, repository.root, client);
                    const std::string state = status.value("state", "failed");
                    if (status.contains("error") || state == "failed") {
                        ++offlineJobsFailed;
                        slot.active = false;
                        slot.id.clear();
                        continue;
                    }
                    const double progress = status.value("progress", 0.0);
                    ++offlineProgressSamples;
                    if (progress > slot.lastProgress + 1.0e-9)
                        ++offlineProgressAdvances;
                    slot.lastProgress = progress;
                    offlineMaximumProgress = std::max(offlineMaximumProgress, progress);
                    if (state == "queued" && !slot.observedQueued) {
                        slot.observedQueued = true;
                        ++offlineJobsObservedQueued;
                    }
                    if (state == "running" && !slot.observedRunning) {
                        slot.observedRunning = true;
                        ++offlineJobsObservedRunning;
                    }
                    if (state == "completed") {
                        const Json result = getResult(provider, slot.id, slot.project,
                                                      repository.root, client);
                        offlineFrames += parseFrames(result);
                        ++offlineJobsCompleted;
                        if (!renderedArtifactExists(result))
                            throw std::runtime_error("completed concurrent render has no WAV artifact");
                        ++offlineArtifactsVerified;
                        slot.active = false;
                        slot.id.clear();
                        slot.project = {};
                        (void)submitSlot(slot);
                    } else if (state == "cancelled") {
                        ++offlineJobsCancelled;
                        slot.active = false;
                        slot.id.clear();
                        slot.project = {};
                        (void)submitSlot(slot);
                    }
                }
                std::uint64_t currentInflight = 0;
                for (const auto& slot : slots) if (slot.active) ++currentInflight;
                maxInflight = std::max(maxInflight, currentInflight);
                const auto providerSnapshot = provider.stats();
                updateProviderMaxima(providerSnapshot);
                (void)observeGraphPeak();
                nextJobPoll = Clock::now() + jobPollPeriod;
            }
            if (Clock::now() >= nextPressureTick) {
                const auto pressureStats = output.stats();
                const auto pressureSampleTime = Clock::now();
                const auto transition = pressureFeedback.observe(pressureStats, previousPressureStats);
                const auto providerSnapshot = provider.stats();
                updateProviderMaxima(providerSnapshot);
                if (transition) {
                    provider.setRealtimePressure(pressureFeedback.pressured);
                    const auto applied = provider.stats();
                    updateProviderMaxima(applied);
                    const double blockBudget = pressureStats.sample_rate == 0 ||
                                               pressureStats.last_block_frames == 0
                        ? 0.0
                        : static_cast<double>(pressureStats.last_block_frames) *
                              1'000'000'000.0 / pressureStats.sample_rate;
                    pressureTransitions.push_back({
                        {"observed_at_monotonic_ns", sinceNs(measurementStart, pressureSampleTime)},
                        {"realtime_pressure", pressureFeedback.pressured},
                        {"reason", *transition},
                        {"p99_callback_ns", pressureStats.p99_callback_ns},
                        {"block_budget_ns", blockBudget},
                        {"local_xruns", pressureStats.xruns},
                        {"callback_overruns", pressureStats.callback_overruns},
                        {"pipewire_xruns", pressureStats.pipewire_xruns},
                        {"provider", observationProviderStatsJson(applied)}});
                }
                previousPressureStats = pressureStats;
                nextPressureTick = pressureSampleTime + 40ms;
            }

            const auto statsNow = Clock::now();
            const auto stats = output.stats();
            std::string callbackError;
            if (stats.xruns != previousStats.xruns || stats.state == divisi::PipeWireState::error)
                callbackError = output.last_error();
            recorder.observe(stats, previousStats, measurementStart, statsNow, callbackError);
            previousStats = stats;
            minDelay = std::min(minDelay, stats.device_delay_frames);
            maxDelay = std::max(maxDelay, stats.device_delay_frames);
            if (stats.state != divisi::PipeWireState::streaming) break;

            if (statsNow >= nextCheckpoint) {
                const auto proc = processMetrics();
                const auto cache = cacheMetrics(repository.root);
                const auto providerCheckpoint = provider.stats();
                updateProviderMaxima(providerCheckpoint);
                checkpointMaxCacheFiles = std::max(checkpointMaxCacheFiles, cache.files);
                checkpointMaxCacheBytes = std::max(checkpointMaxCacheBytes, cache.bytes);
                std::uint64_t activeJobs = 0;
                for (const auto& slot : slots) if (slot.active) ++activeJobs;
                recordGraphCheckpoint("measurement_periodic", activeJobs);
                processCheckpoints.push_back({
                    {"elapsed_seconds", std::chrono::duration<double>(statsNow - measurementStart).count()},
                    {"process", processMetricsJson(proc)},
                    {"cache", cacheMetricsJson(cache)},
                    {"observation_provider", observationProviderStatsJson(providerCheckpoint)},
                    {"engine_graph_lifecycle", graphCheckpoints.back()},
                    {"completed_offline_jobs", offlineJobsCompleted}});
                nextCheckpoint += 10s;
            }

            const auto wake = std::min({nextSample, nextGesture, nextJobPoll,
                                        measurementEnd, Clock::now() + 1ms});
            std::this_thread::sleep_until(wake);
        }
        const auto measurementFinish = Clock::now();
        actualSeconds = std::chrono::duration<double>(measurementFinish - measurementStart).count();
        providerStatsAtMeasurementEnd = provider.stats();
        updateProviderMaxima(providerStatsAtMeasurementEnd);
        std::uint64_t activeAtMeasurementEnd = 0;
        for (const auto& slot : slots) if (slot.active) ++activeAtMeasurementEnd;
        recordGraphCheckpoint("measurement_end", activeAtMeasurementEnd);
        cacheAtMeasurementEnd = cacheMetrics(repository.root);
        checkpointMaxCacheFiles = std::max(checkpointMaxCacheFiles, cacheAtMeasurementEnd.files);
        checkpointMaxCacheBytes = std::max(checkpointMaxCacheBytes, cacheAtMeasurementEnd.bytes);
        const auto processAtMeasurementEnd = processMetrics();
        processCheckpoints.push_back({
            {"stage", "measurement_end"},
            {"elapsed_seconds", actualSeconds},
            {"process", processMetricsJson(processAtMeasurementEnd)},
            {"cache", cacheMetricsJson(cacheAtMeasurementEnd)},
            {"observation_provider", observationProviderStatsJson(providerStatsAtMeasurementEnd)},
            {"engine_graph_lifecycle", graphCheckpoints.back()},
            {"active_offline_jobs", activeAtMeasurementEnd},
            {"completed_offline_jobs", offlineJobsCompleted}});
        finalStats = output.stats();
        const auto finalStatsTime = Clock::now();
        std::string finalCallbackError;
        if (finalStats.xruns != previousStats.xruns ||
            finalStats.state == divisi::PipeWireState::error) {
            finalCallbackError = output.last_error();
        }
        recorder.observe(finalStats, previousStats, measurementStart, finalStatsTime,
                         finalCallbackError);
        liveAfter = live.stats();
        settingsMatch = finalStats.sample_rate == kSampleRate &&
                        finalStats.quantum == kQuantum &&
                        finalStats.last_block_frames == kQuantum;
        finalPipeWireError = output.last_error();
        xrunEvents = recorder.events;
        minDelay = std::min(minDelay, finalStats.device_delay_frames);
        maxDelay = std::max(maxDelay, finalStats.device_delay_frames);
        offlineMaxInflight = maxInflight;

        for (auto& slot : slots) {
            if (slot.active) {
                (void)provider.submit("observation.cancel", {{"observation_id", slot.id}},
                                      slot.project, repository.root, client);
            }
        }
        const auto graceStart = Clock::now();
        const auto graceDeadline = graceStart + 500ms;
        auto nextGraceSample = graceStart;
        while (!gestures.pending.empty() && Clock::now() < graceDeadline) {
            const auto now = Clock::now();
            if (now >= nextGraceSample) {
                sampleAppliedGestures(live, target, gestures, lastObserver);
                nextGraceSample = lastObserver + samplePeriod;
            } else {
                std::this_thread::sleep_until(std::min(nextGraceSample, graceDeadline));
            }
        }
        postMeasurementGraceMs =
            std::chrono::duration<double, std::milli>(Clock::now() - graceStart).count();
        while (!gestures.pending.empty()) {
            ++gestures.missed;
            ++gestures.endOfWindowUnobserved;
            gestures.pending.pop_front();
        }
        liveAfterGrace = live.stats();
        providerStatsAfterGrace = provider.stats();
        updateProviderMaxima(providerStatsAfterGrace);
        output.stop();
        for (auto& slot : slots) {
            if (!slot.active) continue;
            try {
                const Json status = waitTerminal(provider, slot.id, slot.project,
                                                 repository.root, client, 5s,
                                                 [&] {
                                                     const auto snapshot =
                                                         divisi::Engine::process_graph_lifecycle_snapshot();
                                                     maximumLiveGraphs =
                                                         std::max(maximumLiveGraphs, snapshot.liveGraphs);
                                                 });
                if (status.value("state", "") == "cancelled") {
                    ++offlineJobsCancelled;
                } else if (status.value("state", "") == "completed") {
                    const Json result = getResult(provider, slot.id, slot.project,
                                                  repository.root, client);
                    offlineFrames += parseFrames(result);
                    ++offlineJobsCompleted;
                    if (renderedArtifactExists(result)) ++offlineArtifactsVerified;
                } else {
                    ++offlineJobsFailed;
                }
            } catch (...) {
                ++offlineJobsFailed;
            }
            slot.active = false;
            slot.id.clear();
            slot.project = {};
        }
        cacheAtStop = cacheMetrics(repository.root);
        provider.shutdown();
        providerStatsAfterShutdown = provider.stats();
        graphAfterWorkersIdle = divisi::Engine::process_graph_lifecycle_snapshot();
        maximumLiveGraphs = std::max(maximumLiveGraphs, graphAfterWorkersIdle.liveGraphs);
        if (graphAfterWorkersIdle.liveGraphs != liveGraphBaseline.liveGraphs ||
            graphAfterWorkersIdle.totalCreated - liveGraphBaseline.totalCreated !=
                graphAfterWorkersIdle.totalDestroyed - liveGraphBaseline.totalDestroyed)
            ++graphBalanceFailures;
        recordGraphCheckpoint("after_worker_shutdown", 0);
    }
    graphAfterProviderDrop = divisi::Engine::process_graph_lifecycle_snapshot();
    maximumLiveGraphs = std::max(maximumLiveGraphs, graphAfterProviderDrop.liveGraphs);
    if (graphAfterProviderDrop.liveGraphs != liveGraphBaseline.liveGraphs ||
        graphAfterProviderDrop.totalCreated - liveGraphBaseline.totalCreated !=
            graphAfterProviderDrop.totalDestroyed - liveGraphBaseline.totalDestroyed)
        ++graphBalanceFailures;
    Json graphAfterProviderDropJson =
        engineGraphLifecycleJson(graphAfterProviderDrop, liveGraphBaseline);
    graphAfterProviderDropJson["stage"] = "after_provider_destruction";
    graphCheckpoints.push_back(std::move(graphAfterProviderDropJson));
    afterProviderShutdown = processMetrics();
    repositoryRemoved = repository.cleanup();
    cacheAfterCleanup = cacheMetrics(repository.root);
    const std::uint32_t processingBlockFrames = finalStats.last_block_frames != 0
        ? finalStats.last_block_frames : finalStats.quantum;
    const double processingBlockBudgetNs = finalStats.sample_rate == 0 ? 0.0 :
        static_cast<double>(processingBlockFrames) * 1'000'000'000.0 / finalStats.sample_rate;
    const auto p99SeventyPercentCeilNs =
        divisi::pipewire_detail::block_budget_fraction_ceil_ns(
            processingBlockFrames, finalStats.sample_rate, 7U, 10U);
    const bool p99BelowSeventyPercent = p99SeventyPercentCeilNs != 0 &&
        finalStats.p99_callback_ns < p99SeventyPercentCeilNs;
    const auto p99PressureOnFloorNs =
        divisi::pipewire_detail::block_budget_fraction_floor_ns(
            processingBlockFrames, finalStats.sample_rate, 4U, 5U);
    const auto p99PressureOffCeilNs =
        divisi::pipewire_detail::block_budget_fraction_ceil_ns(
            processingBlockFrames, finalStats.sample_rate, 3U, 5U);
    const double blockBudgetMs = processingBlockBudgetNs / 1'000'000.0;
    const Json latencyMs = percentileSummary(gestures.latenciesNs, "ms", 1'000'000.0);
    const Json latencyFrames = percentileSummary(gestures.frameDeltas, "frames", 1.0);
    const std::size_t appliedSamples = latencyMs.value("sample_count", 0U);
    const std::size_t frameSamples = latencyFrames.value("sample_count", 0U);
    const bool appliedSampleCoverageComplete = gestures.submitted > 0 &&
        appliedSamples == gestures.submitted && frameSamples == appliedSamples &&
        gestures.missed == 0;
    const double p95ProcessingBlocks = processingBlockFrames == 0 ? 0.0 :
        latencyFrames.value("p95", 0.0) / processingBlockFrames;
    const bool p95UnderTwoBlocks = appliedSampleCoverageComplete &&
                                   p95ProcessingBlocks <= 2.0;
    const Json liveDelta = liveCounterDelta(liveBefore, liveAfter);
    const Json liveGraceDelta = liveCounterDelta(liveAfter, liveAfterGrace);
    Json graphAfterWorkersIdleJson = engineGraphLifecycleJson(graphAfterWorkersIdle, liveGraphBaseline);
    return Json{
        {"mode", "concurrent"},
        {"required_settings", {{"sample_rate", kSampleRate}, {"quantum", kQuantum}}},
        {"negotiated", {{"sample_rate", finalStats.sample_rate},
                         {"quantum", finalStats.quantum},
                         {"last_block_frames", finalStats.last_block_frames},
                         {"device", "divisi-test-sink"},
                         {"settings_match", settingsMatch}}},
        {"warmup_seconds", args.warmupSeconds},
        {"requested_measurement_seconds", args.durationSeconds},
        {"actual_measurement_seconds", actualSeconds},
        {"offline_pipeline", {{"provider", "IndependentObservationProvider"},
                              {"project_snapshots", true},
                              {"worker_count", 2}, {"max_queued_jobs", 2},
                              {"max_retained_jobs", 8},
                              {"active_job_slots", 2},
                              {"maximum_inflight_observed", offlineMaxInflight},
                              {"candidate_revision_snapshots_created", candidateSequence - 1U},
                              {"job_submissions", offlineJobsSubmitted},
                              {"jobs_observed_queued", offlineJobsObservedQueued},
                              {"jobs_observed_running", offlineJobsObservedRunning},
                              {"jobs_completed", offlineJobsCompleted},
                              {"jobs_cancelled_after_measurement", offlineJobsCancelled},
                              {"jobs_failed", offlineJobsFailed},
                              {"busy_rejections", offlineBusy},
                              {"progress_samples", offlineProgressSamples},
                              {"progress_advances", offlineProgressAdvances},
                              {"maximum_reported_progress", offlineMaximumProgress},
                              {"rendered_frames", offlineFrames},
                              {"render_artifacts_verified", offlineArtifactsVerified}}},
        {"gesture_measurement", {{"submission_api", "LiveRuntime::parameter_gesture_change"},
                                  {"observed_field", "LiveParameterSnapshot.effectiveValue"},
                                  {"measurement_semantics", "control-thread submission to matching applied value observed after parameter_snapshots() returned; conservative upper bound includes polling"},
                                  {"parameter", {{"device_id", target.address.deviceId},
                                                 {"key", target.address.key},
                                                 {"non_modulated", true}}},
                                  {"gesture_rate_target_hz", 60.0},
                                  {"observed_submission_rate_hz", actualSeconds > 0.0 ?
                                      gestures.submitted / actualSeconds : 0.0},
                                  {"observer_interval_target_ms", 1.0},
                                  {"post_measurement_observer_grace_ms", postMeasurementGraceMs},
                                  {"maximum_observer_interval_ms", gestures.maxObserverIntervalNs / 1'000'000.0},
                                  {"observer_samples", gestures.observerSamples},
                                  {"accepted_submissions", gestures.submitted},
                                  {"enqueue_rejected", gestures.enqueueRejected},
                                  {"applied_samples", appliedSamples},
                                  {"monotonic_frame_samples", frameSamples},
                                  {"missed_or_unobserved", gestures.missed},
                                  {"coalesced_unobserved", gestures.coalescedUnobserved},
                                  {"timed_out", gestures.timedOut},
                                  {"end_of_window_unobserved", gestures.endOfWindowUnobserved},
                                  {"skipped_schedule_slots", gestures.skippedScheduleSlots},
                                  {"applied_latency_ms", latencyMs},
                                  {"monotonic_frame_delta", latencyFrames},
                                  {"latency_is_conservative_observation_upper_bound", true},
                                  {"sampling_uncertainty_ms_max", gestures.maxObserverIntervalNs / 1'000'000.0},
                                  {"processing_block_frames", processingBlockFrames},
                                  {"processing_block_budget_ms", blockBudgetMs},
                                  {"p95_processing_blocks", p95ProcessingBlocks},
                                  {"applied_sample_coverage_complete", appliedSampleCoverageComplete},
                                  {"p95_under_two_blocks", p95UnderTwoBlocks}}},
        {"pipewire_stats", {{"sample_rate", finalStats.sample_rate},
                             {"quantum", finalStats.quantum},
                             {"last_block_frames", finalStats.last_block_frames},
                             {"block_budget_ns", processingBlockBudgetNs},
                             {"callbacks", finalStats.callbacks},
                             {"frames_processed", finalStats.frames_processed},
                             {"local_xruns", finalStats.xruns},
                             {"callback_overruns", finalStats.callback_overruns},
                             {"pipewire_xruns", finalStats.pipewire_xruns},
                             {"unavailable_buffers", finalStats.unavailable_buffers},
                             {"p99_callback_ns", finalStats.p99_callback_ns},
                             {"p99_callback_ms", finalStats.p99_callback_ns / 1'000'000.0},
                             {"p99_fraction_of_block_budget", processingBlockBudgetNs == 0.0 ? 0.0 :
                                 finalStats.p99_callback_ns / processingBlockBudgetNs},
                             {"p99_70_percent_threshold_ceil_ns", p99SeventyPercentCeilNs},
                             {"p99_below_70_percent_budget", p99BelowSeventyPercent},
                             {"p99_9_callback_ns", finalStats.p999_callback_ns},
                             {"p99_9_callback_ms", finalStats.p999_callback_ns / 1'000'000.0},
                             {"max_callback_ns", finalStats.max_callback_ns},
                             {"callback_duration_percentile_semantics", "p99/p99.9 use nearest-rank ceil(p*n), return zero with no callbacks, and return the exact max when their rank is the last sample; otherwise they are conservative histogram upper bounds with <=1/256 rank-value error. Both estimates are capped at max_callback_ns and maintain p99 <= p99.9 <= max."},
                             {"callback_duration_histogram", callbackDurationHistogramJson(finalStats)},
                             {"max_callback_ms", finalStats.max_callback_ns / 1'000'000.0}}},
        {"output_device_delay", {{"sample_rate", finalStats.sample_rate},
                                 {"final_frames", finalStats.device_delay_frames},
                                 {"final_ms", finalStats.sample_rate == 0 ? 0.0 :
                                     1000.0 * static_cast<double>(finalStats.device_delay_frames) /
                                         finalStats.sample_rate},
                                 {"observed_min_frames", minDelay == std::numeric_limits<std::int64_t>::max() ? 0 : minDelay},
                                 {"observed_max_frames", maxDelay == std::numeric_limits<std::int64_t>::min() ? 0 : maxDelay},
                                 {"pipewire_error", finalPipeWireError}}},
        {"xrun_timestamp_semantics", "counter changes are timestamped at first control-thread poll; each entry includes the poll observation window, not an RT callback event timestamp"},
        {"xrun_events", xrunEvents},
        {"realtime_pressure_feedback", {
            {"signal_source", "PipeWireOutput::stats() real local/PipeWire xrun counters and p99 callback duration"},
            {"p99_input_semantics", "nearest-rank ceil(p*n) conservative upper bound with <=1/256 rank-value error, capped at exact max_callback_ns; p99 <= p99.9 <= max"},
            {"poll_interval_ms", 40},
            {"block_budget", "last_block_frames / sample_rate"},
            {"pressure_on_p99_threshold_floor_ns", p99PressureOnFloorNs},
            {"pressure_off_p99_threshold_ceil_ns", p99PressureOffCeilNs},
            {"threshold_integer_semantics", "on iff p99 > floor(4*frames*1e9/(5*rate)); off iff p99 < ceil(3*frames*1e9/(5*rate))"},
            {"enter_policy", "any xrun/overrun counter delta immediately, or strict p99 > 80% block budget for 3 consecutive ticks"},
            {"recovery_policy", "no new xrun/overrun counter delta and strict p99 < 60% block budget for 10 consecutive ticks"},
            {"sampled_ticks", pressureFeedback.sampledTicks},
            {"transition_count", pressureFeedback.transitions},
            {"xrun_counter_triggered_transitions", pressureFeedback.xrunTriggeredTransitions},
            {"p99_triggered_transitions", pressureFeedback.p99TriggeredTransitions},
            {"recovery_transitions", pressureFeedback.recoveryTransitions},
            {"provider_stats_at_measurement_start", observationProviderStatsJson(providerStatsAtStart)},
            {"provider_stats_at_measurement_end", observationProviderStatsJson(providerStatsAtMeasurementEnd)},
            {"provider_stats_after_observer_grace", observationProviderStatsJson(providerStatsAfterGrace)},
            {"provider_stats_after_shutdown", observationProviderStatsJson(providerStatsAfterShutdown)},
            {"peak_provider_stats", {
                {"effective_concurrency", maximumEffectiveConcurrency},
                {"queued_jobs", maximumQueuedJobs},
                {"active_jobs", maximumActiveJobs},
                {"running_jobs", maximumRunningJobs},
                {"pressure_waiters", maximumPressureWaiters},
                {"pressure_waits", maximumPressureWaits},
                {"pressure_limited_jobs", maximumPressureLimitedJobs}}},
            {"transitions", pressureTransitions},
            {"synthetic_xrun_injection_used", false},
            {"gui_visual_refresh_metrics", "not exercised by this headless provider harness"}}},
        {"live_event_counter_semantics", {
            {"parameter_events_applied", "successful Live-to-Engine parameter events counted only after the selected Engine render segment succeeds; aggregate, not manual-only"},
            {"last_parameter_applied_monotonic_frame", "segment-start monotonic cursor, not event-offset frame"}}},
        {"live_counter_delta", liveDelta},
        {"late_live_counter_delta_during_observer_grace", liveGraceDelta},
        {"engine_graph_lifecycle", {
            {"process_wide_scope", true},
            {"baseline_includes_live_runtime_main_and_monitor_graphs", true},
            {"baseline_total_created", liveGraphBaseline.totalCreated},
            {"baseline_total_destroyed", liveGraphBaseline.totalDestroyed},
            {"maximum_live_graphs_observed", maximumLiveGraphs},
            {"after_worker_shutdown", graphAfterWorkersIdleJson},
            {"after_provider_destruction", graphAfterProviderDropJson},
            {"graph_balance_failures", graphBalanceFailures},
            {"checkpoints", graphCheckpoints}}},
        {"cache_at_stop", cacheMetricsJson(cacheAtStop)},
        {"cache_at_measurement_end", cacheMetricsJson(cacheAtMeasurementEnd)},
        {"cache_peak", {{"artifact_count", checkpointMaxCacheFiles}, {"artifact_bytes", checkpointMaxCacheBytes}}},
        {"cache_after_repository_cleanup", cacheMetricsJson(cacheAfterCleanup)},
        {"process_after_provider_shutdown", processMetricsJson(afterProviderShutdown)},
        {"temporary_repository_removed", repositoryRemoved},
        {"process_checkpoints", processCheckpoints}};
}

Json pressureProbeRun() {
    TempRepository repository;
    const ProcMetrics before = processMetrics();
    const auto graphBaseline = divisi::Engine::process_graph_lifecycle_snapshot();
    divisi::ObservationProviderOptions options;
    options.workerCount = 2;
    options.maxQueuedJobs = 2;
    options.maxRetainedJobs = 8;
    options.artifactLifetime = 1h;

    struct Job {
        std::string id;
        divisi::Project project;
    };
    std::array<Job, 2> jobs{};
    divisi::ObservationProviderStats statsAtStart{};
    divisi::ObservationProviderStats statsUnderPressure{};
    divisi::ObservationProviderStats statsAfterRecovery{};
    divisi::ObservationProviderStats statsAfterShutdown{};
    divisi::EngineGraphLifecycleSnapshot graphAfterWorkerShutdown{};
    divisi::EngineGraphLifecycleSnapshot graphAfterProviderDrop{};
    std::uint64_t maximumLiveGraphs = graphBaseline.liveGraphs;
    std::size_t maximumPressureWaiters = 0;
    std::size_t maximumRunningWhilePressured = 0;
    bool twoJobsRanConcurrently = false;
    bool pressureCapVerified = false;
    bool pressureYieldVerified = false;
    bool pressureRecoveryVerified = false;
    std::uint64_t cancelledJobs = 0;
    std::uint64_t completedJobs = 0;
    std::uint64_t verifiedArtifacts = 0;
    Json jobOutcomes = Json::array();
    ProcMetrics afterProviderShutdown;
    CacheMetrics cacheAtStop;
    CacheMetrics cacheAfterCleanup;
    bool repositoryRemoved = false;
    {
        divisi::IndependentObservationProvider provider(options);
        const auto client = observerClient("performance-explicit-pressure-check");
        provider.setRealtimePressure(false);
        for (std::size_t index = 0; index < jobs.size(); ++index) {
            jobs[index].project = candidateProject(800'000U + index);
            jobs[index].project.revisionId =
                "performance-explicit-pressure-" + std::to_string(index);
            const Json accepted = acceptedJob(provider, jobs[index].project,
                                              repository.root, client, 30.0);
            if (!accepted.value("accepted", false))
                throw std::runtime_error("pressure check job submission failed: " + accepted.dump());
            jobs[index].id = accepted.at("observation_id").get<std::string>();
        }

        const auto runningDeadline = Clock::now() + 10s;
        while (Clock::now() < runningDeadline) {
            const auto stats = provider.stats();
            maximumPressureWaiters = std::max(maximumPressureWaiters, stats.pressureWaiters);
            maximumLiveGraphs = std::max(
                maximumLiveGraphs, divisi::Engine::process_graph_lifecycle_snapshot().liveGraphs);
            bool bothRunning = stats.runningJobs >= jobs.size();
            for (const auto& job : jobs) {
                const Json status = provider.submit("observation.status",
                    {{"observation_id", job.id}}, job.project, repository.root, client);
                if (status.contains("error") || status.value("state", "") == "failed")
                    throw std::runtime_error("pressure check job failed before pressure toggle: " +
                                             status.dump());
                bothRunning = bothRunning && status.value("state", "") == "running";
            }
            if (bothRunning) {
                twoJobsRanConcurrently = true;
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
        statsAtStart = provider.stats();
        const std::uint64_t initialPressureWaits = statsAtStart.pressureWaits;
        const std::uint64_t initialPressureLimitedJobs = statsAtStart.pressureLimitedJobs;

        provider.setRealtimePressure(true);
        const auto pressureDeadline = Clock::now() + 3s;
        while (Clock::now() < pressureDeadline) {
            const auto stats = provider.stats();
            maximumPressureWaiters = std::max(maximumPressureWaiters, stats.pressureWaiters);
            maximumRunningWhilePressured =
                std::max(maximumRunningWhilePressured, stats.runningJobs);
            maximumLiveGraphs = std::max(
                maximumLiveGraphs, divisi::Engine::process_graph_lifecycle_snapshot().liveGraphs);
            pressureCapVerified = stats.realtimePressure && stats.configuredWorkers == 2 &&
                                  stats.effectiveConcurrency == 1;
            pressureYieldVerified = stats.pressureWaits > initialPressureWaits &&
                                    stats.pressureLimitedJobs > initialPressureLimitedJobs;
            if (pressureCapVerified && pressureYieldVerified) break;
            std::this_thread::sleep_for(1ms);
        }
        statsUnderPressure = provider.stats();
        provider.setRealtimePressure(false);
        const auto recoveryDeadline = Clock::now() + 3s;
        while (Clock::now() < recoveryDeadline) {
            const auto stats = provider.stats();
            maximumLiveGraphs = std::max(
                maximumLiveGraphs, divisi::Engine::process_graph_lifecycle_snapshot().liveGraphs);
            if (!stats.realtimePressure && stats.effectiveConcurrency == stats.configuredWorkers) {
                pressureRecoveryVerified = true;
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
        statsAfterRecovery = provider.stats();

        for (auto& job : jobs) {
            (void)provider.submit("observation.cancel", {{"observation_id", job.id}},
                                  job.project, repository.root, client);
        }
        for (auto& job : jobs) {
            const Json status = waitTerminal(provider, job.id, job.project,
                                             repository.root, client, 5s, [&] {
                maximumLiveGraphs = std::max(
                    maximumLiveGraphs,
                    divisi::Engine::process_graph_lifecycle_snapshot().liveGraphs);
            });
            const std::string state = status.value("state", "failed");
            if (state == "cancelled") {
                ++cancelledJobs;
            } else if (state == "completed") {
                ++completedJobs;
                const Json result = getResult(provider, job.id, job.project,
                                              repository.root, client);
                if (renderedArtifactExists(result)) ++verifiedArtifacts;
            } else {
                throw std::runtime_error("pressure check job did not complete/cancel: " +
                                         status.dump());
            }
            jobOutcomes.push_back({{"state", state}, {"progress", status.value("progress", 0.0)}});
            job.id.clear();
            job.project = {};
        }
        cacheAtStop = cacheMetrics(repository.root);
        provider.shutdown();
        statsAfterShutdown = provider.stats();
        graphAfterWorkerShutdown = divisi::Engine::process_graph_lifecycle_snapshot();
        maximumLiveGraphs = std::max(maximumLiveGraphs, graphAfterWorkerShutdown.liveGraphs);
    }
    graphAfterProviderDrop = divisi::Engine::process_graph_lifecycle_snapshot();
    maximumLiveGraphs = std::max(maximumLiveGraphs, graphAfterProviderDrop.liveGraphs);
    afterProviderShutdown = processMetrics();
    repositoryRemoved = repository.cleanup();
    cacheAfterCleanup = cacheMetrics(repository.root);
    const Json graphAfterWorkerShutdownJson =
        engineGraphLifecycleJson(graphAfterWorkerShutdown, graphBaseline);
    const Json graphAfterProviderDropJson =
        engineGraphLifecycleJson(graphAfterProviderDrop, graphBaseline);
    const bool graphBaselineRestored =
        graphAfterWorkerShutdownJson.value("returned_to_baseline", false) &&
        graphAfterWorkerShutdownJson.value("created_destroyed_balanced", false) &&
        graphAfterProviderDropJson.value("returned_to_baseline", false) &&
        graphAfterProviderDropJson.value("created_destroyed_balanced", false);
    const bool passed = twoJobsRanConcurrently && pressureCapVerified &&
                        pressureYieldVerified && pressureRecoveryVerified &&
                        graphBaselineRestored && repositoryRemoved;
    return Json{
        {"mode", "pressure"},
        {"passed", passed},
        {"scenario", "explicit provider pressure flag only; no PipeWire and no synthetic xrun"},
        {"provider", {{"configured_workers", 2}, {"max_queued_jobs", 2},
                      {"offline_job_duration_seconds", 30.0},
                      {"two_jobs_ran_concurrently", twoJobsRanConcurrently},
                      {"pressure_cap_verified", pressureCapVerified},
                      {"pressure_yield_counters_increased", pressureYieldVerified},
                      {"pressure_recovery_verified", pressureRecoveryVerified},
                      {"pressure_waiters_maximum", maximumPressureWaiters},
                      {"running_jobs_maximum_while_pressured", maximumRunningWhilePressured},
                      {"jobs_cancelled", cancelledJobs}, {"jobs_completed", completedJobs},
                      {"render_artifacts_verified", verifiedArtifacts},
                      {"job_outcomes", jobOutcomes},
                      {"stats_at_start", observationProviderStatsJson(statsAtStart)},
                      {"stats_under_pressure", observationProviderStatsJson(statsUnderPressure)},
                      {"stats_after_recovery", observationProviderStatsJson(statsAfterRecovery)},
                      {"stats_after_shutdown", observationProviderStatsJson(statsAfterShutdown)}}},
        {"engine_graph_lifecycle", {
            {"process_wide_scope", true},
            {"baseline_live_graphs", graphBaseline.liveGraphs},
            {"maximum_live_graphs_observed", maximumLiveGraphs},
            {"after_worker_shutdown", engineGraphLifecycleJson(graphAfterWorkerShutdown, graphBaseline)},
            {"after_provider_destruction", engineGraphLifecycleJson(graphAfterProviderDrop, graphBaseline)},
            {"baseline_restored", graphBaselineRestored}}},
        {"process_before", processMetricsJson(before)},
        {"process_after_provider_shutdown", processMetricsJson(afterProviderShutdown)},
        {"cache_at_stop", cacheMetricsJson(cacheAtStop)},
        {"cache_after_repository_cleanup", cacheMetricsJson(cacheAfterCleanup)},
        {"temporary_repository_removed", repositoryRemoved}};
}

} // namespace

int main(int argc, char** argv) {
    try {
        const Arguments args = parseArguments(argc, argv);
        validateRunPreset(args);
        Json result;
        if (args.mode == "describe") {
            result = projectDescription();
            result["compiler"] = __VERSION__;
            result["cplusplus"] = __cplusplus;
#ifdef __DATE__
            result["build_date"] = __DATE__;
#endif
#ifdef __TIME__
            result["build_time"] = __TIME__;
#endif
        } else if (args.mode == "realtime") {
            requirePrivatePipeWire();
            if (args.durationSeconds == 0) throw std::invalid_argument("realtime duration must be positive");
            result = realtimeRun(args);
        } else if (args.mode == "concurrent") {
            requirePrivatePipeWire();
            if (args.durationSeconds == 0) throw std::invalid_argument("concurrent duration must be positive");
            result = concurrentRun(args);
        } else if (args.mode == "pressure") {
            result = pressureProbeRun();
        } else {
            if (args.iterations == 0) throw std::invalid_argument("resource iterations must be positive");
            result = resourceRun(args);
        }
        const bool pressureFailed = args.mode == "pressure" && !result.value("passed", false);
        std::cout << result.dump() << '\n';
        return pressureFailed ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << "performance harness error: " << error.what() << '\n';
        return 2;
    } catch (...) {
        std::cerr << "performance harness error: unknown exception\n";
        return 2;
    }
}
