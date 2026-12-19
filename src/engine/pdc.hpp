// Private to the engine implementation. All storage is owned by the compiled graph. In
// particular, checkpoints and candidates do not share mutable history.
constexpr std::uint32_t kMaxGraphLatency = 8192;
constexpr std::size_t kMaxPerformanceHistoryBatches = 128;
constexpr std::size_t kGraphHistoryBytes = 64U << 20U;
constexpr std::size_t kProcessHistoryBytes = 512U << 20U;
inline std::atomic<std::size_t> reservedHistoryBytes{};

struct PdcBudget {
    std::size_t bytes{};
    PdcBudget() = default;
    PdcBudget(const PdcBudget&) = delete;
    ~PdcBudget() { reservedHistoryBytes.fetch_sub(bytes, std::memory_order_relaxed); }

    void charge(std::size_t count, std::size_t stride) {
        if (count > (kGraphHistoryBytes - bytes) / stride)
            throw std::length_error("PDC graph exceeds 64 MiB history budget");
        const auto amount = count * stride;
        bytes += amount;
        if (reservedHistoryBytes.fetch_add(amount, std::memory_order_relaxed) >
            kProcessHistoryBytes - amount)
            throw std::length_error("PDC concurrent graph history budget exhausted");
    }
};

// A source owns one circular buffer, regardless of fan-out. Relative reads
// use physical ticks, never a subtraction on a wrapping transport position.
template<class T>
struct PdcHistory {
    std::vector<T> data;
    void prepare(PdcBudget& budget, std::uint32_t maximumAge) {
        budget.charge(maximumAge + 1, sizeof(T));
        data.resize(maximumAge + 1);
    }
    void write(std::uint64_t tick, const T& value) noexcept {
        data[tick % data.size()] = value;
    }
    [[nodiscard]] const T& read(std::uint64_t tick, std::uint32_t age) const noexcept {
        return data[(tick - age) % data.size()];
    }
    [[nodiscard]] T align(std::uint64_t tick, const T& value) noexcept {
        write(tick, value);
        const auto age = static_cast<std::uint32_t>(data.size() - 1);
        return tick >= age ? read(tick, age) : T{};
    }
};

struct PdcTag {
    std::uint64_t frame{}, nextFrame{};
    long double quarter{};
    double bpm{};
    std::uint64_t performanceEnd{};
    std::uint32_t window{kMaxGraphLatency + 1};
    bool arrangement{}, wrap{}, restart{}, release{};
};

struct PdcInput {
    std::size_t port{}; // tap index, or independent sampler port after the taps
    double gain{};
};
struct PdcPort {
    std::uint32_t arrival{};
    bool active{};
    PdcHistory<Stereo> history;
};
struct PdcTrack {
    std::vector<PdcInput> inputs, detectors;
    std::vector<std::size_t> events; // stable subsequence of the global schedule
    std::uint64_t performanceTail{};
    std::uint32_t input{}, detectorInput{};
    bool active{};
    bool complete{};
    bool hasPerformanceConsumer{};
};
constexpr auto kNoPerformance = std::numeric_limits<std::uint64_t>::max();
struct PdcPerformance {
    PerformanceEvent event;
    std::uint64_t next{kNoPerformance};
};
struct PdcMidi {
    // Each instrument consumes the track's ordered events at its own phase.
    // Existing MIDI routines operate on this single-device target.
    RuntimeTrack target;
    std::vector<LivePerformanceVoice> voices;
    std::size_t cursor{};
    std::uint64_t head{kNoPerformance};
};
struct PdcStage {
    std::uint32_t input{}, output{};
    bool detector{};
    bool active{};
    bool observeInput{};
    PdcHistory<Stereo> feed;
    std::size_t firstLane{};
    std::unique_ptr<PdcMidi> midi;
};
struct PdcValues { float base{}, target{}; };
struct PdcParameter {
    PdcHistory<PdcValues> history;
    std::uint64_t first{}, last{};
    bool pending{};
};
struct PdcCheckpoint {
    PdcBudget budget;
    std::vector<FxState> saved;
    std::vector<double> savedParameters;
};
struct PdcPlan {
    PdcBudget budget;
    std::uint32_t latency{};
    std::vector<PdcTrack> tracks;
    std::vector<PdcStage> stages;
    std::vector<PdcPort> ports;
    std::vector<PdcHistory<float>> sources;
    std::vector<PdcParameter> values;
    std::vector<std::size_t> pendingValues;
    std::vector<PdcHistory<ProbeSample>> probes;
    PdcHistory<PdcTag> tags;
    std::vector<PdcPerformance> performance;
    std::uint64_t tick{}, inputFrame{}, performanceWrite{};
    bool wrap{}, tail{}, release{}, fresh{}, pureMonitor{};
    bool liveHistory{};
    // Input-side state and limiter output envelopes reach the checkpoint
    // separately. The worker transfers only this snapshot and its reservation.
    std::unique_ptr<PdcCheckpoint> checkpoint;

    [[nodiscard]] bool hasPerformanceSpace(
        std::span<const PerformanceEvent> events) const noexcept;
};
