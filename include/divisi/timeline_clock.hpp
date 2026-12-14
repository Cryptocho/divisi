#pragma once

#include <divisi/model.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace divisi {

/// Immutable, project-rate snapshot of musical time. Tempo and meter inputs are
/// copied at construction; no reference to a mutable Project is retained.
class TimelineClock final {
public:
    struct Position {
        long double qn{0.0L};
        double bpm{0.0};
    };

    struct BarPosition {
        std::uint64_t bar{1};       // one based
        std::uint16_t beat{1};      // one based
        long double fraction{0.0L}; // fraction of this beat
        long double barStart{0.0L};
        long double barEnd{0.0L};
        std::uint16_t numerator{4};
        std::uint16_t denominator{4};
    };

    struct BeatFrame {
        std::uint64_t frame{0};
        bool accent{false};
    };

    /// sampleRate == 0 selects project.sampleRate.
    explicit TimelineClock(const Project& project, std::uint32_t sampleRate = 0);

    [[nodiscard]] std::uint32_t sample_rate() const noexcept { return sampleRate_; }

    /// Checked control-thread conversions; invalid or unrepresentable values
    /// throw std::invalid_argument or std::overflow_error.
    [[nodiscard]] std::uint64_t frame_at(const MusicalTime& time) const;
    [[nodiscard]] std::uint64_t frame_at_qn(long double qn) const;
    /// Exact pre-rounding musical position on this clock's tempo map.
    [[nodiscard]] long double seconds_at(const MusicalTime& time) const;
    /// Nearest-frame conversion matching frame_at/frame_at_qn rounding.
    [[nodiscard]] static std::optional<std::uint64_t> frame_at_seconds(
        long double seconds, std::uint32_t sampleRate) noexcept;
    [[nodiscard]] std::optional<MusicalTime> time_at_frame(std::uint64_t frame) const;
    [[nodiscard]] BarPosition bar_at_qn(long double qn) const;
    [[nodiscard]] long double qn_at_bar(long double oneBasedBar) const;

    /// Allocation-free checked mapping for real-time callers.
    [[nodiscard]] std::optional<std::uint64_t> frame_at_qn_rt(long double qn) const noexcept;
    [[nodiscard]] Position at_frame(std::uint64_t frame) const noexcept;
    [[nodiscard]] double bpm_at_qn(long double qn) const noexcept;
    [[nodiscard]] std::optional<BeatFrame> next_beat(std::uint64_t atOrAfter) const noexcept;

    /// Rescale an absolute frame position with nearest-frame rounding.
    [[nodiscard]] static std::optional<std::uint64_t> scale_frame(
        std::uint64_t frame, std::uint32_t fromRate, std::uint32_t toRate) noexcept;

    [[nodiscard]] const std::vector<TempoPoint>& tempo_map() const noexcept { return tempoPoints_; }
    [[nodiscard]] const std::vector<TimeSignaturePoint>& meter_map() const noexcept { return meterPoints_; }

private:
    struct TempoSegment {
        MusicalTime at;
        long double qn{0.0L};
        long double seconds{0.0L};
        double bpm{120.0};
        std::uint64_t frame{0};
    };

    struct MeterSegment {
        MusicalTime at;
        long double qn{0.0L};
        long double barNumber{1.0L};
        long double beatLength{1.0L};
        long double barLength{4.0L};
        std::uint16_t numerator{4};
        std::uint16_t denominator{4};
        std::uint64_t frame{0};
    };

    struct Boundary {
        MusicalTime at;
        long double qn{0.0L};
        std::uint64_t frame{0};
    };

    [[nodiscard]] const TempoSegment& tempo_segment_at_qn(long double qn) const noexcept;
    [[nodiscard]] const TempoSegment& tempo_segment_at_frame(std::uint64_t frame) const noexcept;
    [[nodiscard]] const MeterSegment& meter_segment_at_qn(long double qn) const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> frame_for_qn(long double qn) const noexcept;
    [[nodiscard]] std::optional<BeatFrame> first_beat_in_segment(
        std::size_t segmentIndex, std::uint64_t atOrAfter) const noexcept;

    std::uint32_t sampleRate_{0};
    std::vector<TempoPoint> tempoPoints_;
    std::vector<TimeSignaturePoint> meterPoints_;
    std::vector<TempoSegment> tempoSegments_;
    std::vector<MeterSegment> meterSegments_;
    std::vector<Boundary> boundaries_;
};

} // namespace divisi
