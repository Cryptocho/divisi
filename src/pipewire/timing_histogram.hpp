#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace divisi::pipewire_detail {

/// Lock-free, fixed-size callback duration distribution.
/// Values 0..255 ns have exact buckets. Larger values have 256 buckets per power
/// of two, so a percentile's conservative bucket upper bound is no more than 1/256
/// of its actual rank value (under 0.391%); this remains bounded across uint64_t.
class DurationHistogram final {
public:
    static constexpr std::size_t kExactValueBins = 256;
    static constexpr std::size_t kFractionBinsPerPowerOfTwo = 256;
    static constexpr std::size_t kBins =
        kExactValueBins + (64U - 8U) * kFractionBinsPerPowerOfTwo;

    // A compact, bounded report distribution: 256 x 32 us plus an overflow bucket.
    // Fine histogram buckets are assigned using their conservative upper bound.
    static constexpr std::uint64_t kReportBucketWidthNs = 32'000;
    static constexpr std::size_t kReportRangeBuckets = 256;
    static constexpr std::size_t kReportBuckets = kReportRangeBuckets + 1;
    static constexpr std::uint64_t kReportRangeNs =
        kReportBucketWidthNs * kReportRangeBuckets;

    struct Snapshot {
        std::uint64_t samples{};
        std::uint64_t max_ns{};
        std::uint64_t p99_ns{};
        std::uint64_t p999_ns{};
        std::array<std::uint64_t, kReportBuckets> report_buckets{};
    };

    /// The index and upper-bound functions are public to make boundary semantics
    /// directly testable without PipeWire or a running audio server.
    [[nodiscard]] static constexpr std::size_t bucket_index(std::uint64_t ns) noexcept {
        if (ns < kExactValueBins)
            return static_cast<std::size_t>(ns);
        const unsigned exponent = std::bit_width(ns) - 1U;
        const unsigned shift = exponent - 8U;
        const std::uint64_t base = std::uint64_t{1} << exponent;
        const auto fraction = static_cast<std::size_t>((ns - base) >> shift);
        return kExactValueBins + (exponent - 8U) * kFractionBinsPerPowerOfTwo + fraction;
    }

    [[nodiscard]] static constexpr std::uint64_t bucket_upper_bound(
        std::size_t index) noexcept {
        if (index < kExactValueBins)
            return static_cast<std::uint64_t>(index);
        const std::size_t offset = index - kExactValueBins;
        const unsigned exponent = 8U + static_cast<unsigned>(
            offset / kFractionBinsPerPowerOfTwo);
        const auto fraction = static_cast<std::uint64_t>(
            offset % kFractionBinsPerPowerOfTwo);
        const std::uint64_t base = std::uint64_t{1} << exponent;
        const std::uint64_t step = std::uint64_t{1} << (exponent - 8U);
        if (exponent == 63U && fraction == kFractionBinsPerPowerOfTwo - 1U)
            return std::numeric_limits<std::uint64_t>::max();
        return base + (fraction + 1U) * step - 1U;
    }

    void record(std::uint64_t ns) noexcept {
        const std::uint64_t epoch = epoch_.load(std::memory_order_acquire);
        update_max(epoch, ns);
        Bucket& bucket = bins_[bucket_index(ns)];
        if (bucket.epoch.load(std::memory_order_relaxed) != epoch) {
            bucket.count.store(0, std::memory_order_relaxed);
            bucket.epoch.store(epoch, std::memory_order_release);
        }
        bucket.count.fetch_add(1, std::memory_order_release);
        if (samples_epoch_.load(std::memory_order_relaxed) != epoch) {
            samples_.store(0, std::memory_order_relaxed);
            samples_epoch_.store(epoch, std::memory_order_release);
        }
        samples_.fetch_add(1, std::memory_order_release);
    }

    /// Reset by publishing a new generation rather than clearing thousands of
    /// atomics. The callback only lazily initializes the one bucket it next uses.
    void reset() noexcept {
        epoch_.fetch_add(1, std::memory_order_acq_rel);
    }

    [[nodiscard]] Snapshot snapshot() const noexcept {
        Snapshot result;
        const std::uint64_t epoch = epoch_.load(std::memory_order_acquire);
        if (samples_epoch_.load(std::memory_order_acquire) != epoch)
            return result;
        result.samples = samples_.load(std::memory_order_acquire);
        // PipeWire has one callback writer. A live stats read can still observe a
        // callback racing this scan; if reset changes the epoch, discard the scan.
        if (result.samples == 0)
            return result;

        const std::uint64_t p99Rank = nearest_rank(result.samples, 99, 100);
        const std::uint64_t p999Rank = nearest_rank(result.samples, 999, 1000);
        std::uint64_t accumulated = 0;
        bool haveP99 = false;
        bool haveP999 = false;
        for (std::size_t index = 0; index < bins_.size(); ++index) {
            const Bucket& bucket = bins_[index];
            if (bucket.epoch.load(std::memory_order_acquire) != epoch)
                continue;
            const std::uint64_t count = bucket.count.load(std::memory_order_acquire);
            if (count == 0)
                continue;
            accumulated += count;
            const std::uint64_t upper = bucket_upper_bound(index);
            const auto reportIndex = static_cast<std::size_t>(
                upper >= kReportRangeNs ? kReportRangeBuckets : upper / kReportBucketWidthNs);
            result.report_buckets[reportIndex] += count;
            if (!haveP99 && accumulated >= p99Rank) {
                result.p99_ns = upper;
                haveP99 = true;
            }
            if (!haveP999 && accumulated >= p999Rank) {
                result.p999_ns = upper;
                haveP999 = true;
            }
        }
        if (epoch_.load(std::memory_order_acquire) != epoch)
            return Snapshot{};
        if (max_epoch_.load(std::memory_order_acquire) != epoch)
            return Snapshot{};
        result.max_ns = max_ns_.load(std::memory_order_acquire);
        if (epoch_.load(std::memory_order_acquire) != epoch)
            return Snapshot{};

        // Clamp both quantiles to the same exact maximum; this also makes a
        // rank selecting the final sample exact and guarantees p99 <= p99.9 <= max.
        if (!haveP99 || result.p99_ns > result.max_ns)
            result.p99_ns = result.max_ns;
        if (!haveP999 || result.p999_ns > result.max_ns)
            result.p999_ns = result.max_ns;
        return result;
    }

private:
    struct Bucket {
        std::atomic<std::uint64_t> epoch{};
        std::atomic<std::uint64_t> count{};
    };

    void update_max(std::uint64_t epoch, std::uint64_t ns) noexcept {
        if (max_epoch_.load(std::memory_order_relaxed) != epoch) {
            max_ns_.store(ns, std::memory_order_release);
            max_epoch_.store(epoch, std::memory_order_release);
            return;
        }
        const std::uint64_t previous = max_ns_.load(std::memory_order_relaxed);
        if (ns > previous)
            max_ns_.store(ns, std::memory_order_release);
    }

    [[nodiscard]] static constexpr std::uint64_t nearest_rank(
        std::uint64_t count, std::uint64_t numerator, std::uint64_t denominator) noexcept {
        const std::uint64_t quotient = count / denominator;
        const std::uint64_t remainder = count % denominator;
        return quotient * numerator +
            (remainder * numerator + denominator - 1U) / denominator;
    }

    std::array<Bucket, kBins> bins_{};
    std::atomic<std::uint64_t> samples_epoch_{};
    std::atomic<std::uint64_t> samples_{};
    std::atomic<std::uint64_t> max_epoch_{};
    std::atomic<std::uint64_t> max_ns_{};
    std::atomic<std::uint64_t> epoch_{};
};

/// Exact integer boundary for a fraction of the block-time budget. The supported
/// callback frame limit (16,384), sample rates, and ratios with denominator <=10
/// keep products in uint64_t. Floor/ceil preserve strict `>` / `<` policy semantics.
[[nodiscard]] constexpr std::uint64_t block_budget_fraction_floor_ns(
    std::uint32_t frames, std::uint32_t sampleRate,
    std::uint32_t numerator, std::uint32_t denominator) noexcept {
    if (frames == 0 || frames > 16'384 || sampleRate == 0 || denominator == 0 ||
        denominator > 10 || numerator > denominator)
        return 0;
    const std::uint64_t scaledFrames = static_cast<std::uint64_t>(frames) * 1'000'000'000ULL;
    const std::uint64_t scaledNumerator = scaledFrames * numerator;
    const std::uint64_t scaledDenominator = static_cast<std::uint64_t>(sampleRate) * denominator;
    return scaledNumerator / scaledDenominator;
}

[[nodiscard]] constexpr std::uint64_t block_budget_fraction_ceil_ns(
    std::uint32_t frames, std::uint32_t sampleRate,
    std::uint32_t numerator, std::uint32_t denominator) noexcept {
    if (frames == 0 || frames > 16'384 || sampleRate == 0 || denominator == 0 ||
        denominator > 10 || numerator > denominator)
        return 0;
    const std::uint64_t scaledFrames = static_cast<std::uint64_t>(frames) * 1'000'000'000ULL;
    const std::uint64_t scaledNumerator = scaledFrames * numerator;
    const std::uint64_t scaledDenominator = static_cast<std::uint64_t>(sampleRate) * denominator;
    return scaledNumerator / scaledDenominator +
        (scaledNumerator % scaledDenominator == 0 ? 0U : 1U);
}

} // namespace divisi::pipewire_detail
