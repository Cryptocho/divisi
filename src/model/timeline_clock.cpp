#include <divisi/timeline_clock.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace divisi {
namespace {

using Wide = __int128_t;
using UWide = __uint128_t;

constexpr long double uint64Limit = 18446744073709551616.0L; // 2^64

UWide magnitude(std::int64_t value) noexcept {
    if (value >= 0) return static_cast<UWide>(value);
    return static_cast<UWide>(-(static_cast<Wide>(value)));
}

UWide gcdWide(UWide lhs, UWide rhs) noexcept {
    while (rhs != 0) {
        const UWide remainder = lhs % rhs;
        lhs = rhs;
        rhs = remainder;
    }
    return lhs;
}

bool validTime(const MusicalTime& time) noexcept {
    if (time.denominator <= 0 || time.numerator < 0) return false;
    return gcdWide(magnitude(time.numerator), static_cast<UWide>(time.denominator)) == 1;
}

long double qnValue(const MusicalTime& time) noexcept {
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

long double qnDistance(const MusicalTime& later, const MusicalTime& earlier) noexcept {
    const Wide numerator = static_cast<Wide>(later.numerator) * earlier.denominator -
                           static_cast<Wide>(earlier.numerator) * later.denominator;
    const UWide denominator = static_cast<UWide>(later.denominator) *
                              static_cast<UWide>(earlier.denominator);
    return static_cast<long double>(numerator) / static_cast<long double>(denominator);
}

bool sameTime(const MusicalTime& lhs, const MusicalTime& rhs) noexcept {
    return lhs.numerator == rhs.numerator && lhs.denominator == rhs.denominator;
}

bool timeLess(const MusicalTime& lhs, const MusicalTime& rhs) noexcept {
    return static_cast<Wide>(lhs.numerator) * rhs.denominator <
           static_cast<Wide>(rhs.numerator) * lhs.denominator;
}

std::optional<std::uint64_t> roundedFrame(long double seconds, std::uint32_t sampleRate) noexcept {
    if (!std::isfinite(seconds) || seconds < 0.0L) return std::nullopt;
    const long double exactFrame = seconds * static_cast<long double>(sampleRate);
    if (!std::isfinite(exactFrame) || exactFrame < 0.0L) return std::nullopt;
    const long double rounded = std::floor(exactFrame + 0.5L);
    if (!std::isfinite(rounded) || rounded < 0.0L || rounded >= uint64Limit) return std::nullopt;
    return static_cast<std::uint64_t>(rounded);
}


std::optional<std::uint64_t> integerIndex(long double value) noexcept {
    if (!std::isfinite(value) || value < 0.0L || value >= uint64Limit) return std::nullopt;
    return static_cast<std::uint64_t>(value);
}

} // namespace

TimelineClock::TimelineClock(const Project& project, std::uint32_t sampleRate)
    : sampleRate_(sampleRate == 0 ? project.sampleRate : sampleRate),
      tempoPoints_(project.tempoMap),
      meterPoints_(project.timeSignatureMap) {
    if (sampleRate_ == 0) throw std::invalid_argument("TimelineClock sample rate must be positive");
    if (tempoPoints_.empty()) throw std::invalid_argument("TimelineClock needs an initial tempo point");
    if (meterPoints_.empty()) throw std::invalid_argument("TimelineClock needs an initial meter point");

    for (std::size_t i = 0; i < tempoPoints_.size(); ++i) {
        const auto& point = tempoPoints_[i];
        if (!validTime(point.at)) throw std::invalid_argument("TimelineClock tempo position must be a normalized nonnegative rational");
        if (!std::isfinite(point.bpm) || point.bpm <= 0.0) {
            throw std::invalid_argument("TimelineClock tempo must be finite and positive");
        }
        if (i == 0) {
            if (!sameTime(point.at, MusicalTime{0, 1})) {
                throw std::invalid_argument("TimelineClock tempo map must start at QN zero");
            }
        } else if (!timeLess(tempoPoints_[i - 1].at, point.at)) {
            throw std::invalid_argument("TimelineClock tempo positions must be strictly increasing");
        }
    }

    tempoSegments_.reserve(tempoPoints_.size());
    long double seconds = 0.0L;
    for (std::size_t i = 0; i < tempoPoints_.size(); ++i) {
        const auto& point = tempoPoints_[i];
        const long double qn = qnValue(point.at);
        if (!std::isfinite(qn) || (i != 0 && !(qn > tempoSegments_.back().qn))) {
            throw std::invalid_argument("TimelineClock tempo positions are not representable");
        }
        if (i != 0) {
            const long double deltaQn = qnDistance(point.at, tempoPoints_[i - 1].at);
            const long double duration = deltaQn * 60.0L /
                                         static_cast<long double>(tempoPoints_[i - 1].bpm);
            const long double nextSeconds = seconds + duration;
            if (!std::isfinite(deltaQn) || !(deltaQn > 0.0L) ||
                !std::isfinite(duration) || !(duration > 0.0L) ||
                !std::isfinite(nextSeconds) || !(nextSeconds > seconds)) {
                throw std::invalid_argument("TimelineClock tempo interval is not representable");
            }
            seconds = nextSeconds;
        }
        const auto frame = roundedFrame(seconds, sampleRate_);
        if (!frame || (i != 0 && *frame <= tempoSegments_.back().frame)) {
            throw std::invalid_argument("TimelineClock tempo boundary is not representable at this sample rate");
        }
        tempoSegments_.push_back({point.at, qn, seconds, point.bpm, *frame});
    }

    for (std::size_t i = 0; i < meterPoints_.size(); ++i) {
        const auto& point = meterPoints_[i];
        if (!validTime(point.at)) throw std::invalid_argument("TimelineClock meter position must be a normalized nonnegative rational");
        if (point.numerator == 0 || point.denominator == 0) {
            throw std::invalid_argument("TimelineClock meter numerator and denominator must be positive");
        }
        if (i == 0) {
            if (!sameTime(point.at, MusicalTime{0, 1})) {
                throw std::invalid_argument("TimelineClock meter map must start at QN zero");
            }
        } else if (!timeLess(meterPoints_[i - 1].at, point.at)) {
            throw std::invalid_argument("TimelineClock meter positions must be strictly increasing");
        }
    }

    meterSegments_.reserve(meterPoints_.size());
    for (std::size_t i = 0; i < meterPoints_.size(); ++i) {
        const auto& point = meterPoints_[i];
        const long double qn = qnValue(point.at);
        if (!std::isfinite(qn) || (i != 0 && !(qn > meterSegments_.back().qn))) {
            throw std::invalid_argument("TimelineClock meter positions are not representable");
        }
        long double barNumber = 1.0L;
        if (i != 0) {
            const auto& previous = meterSegments_.back();
            const long double deltaQn = qnDistance(point.at, meterPoints_[i - 1].at);
            const long double bars = std::ceil(deltaQn / previous.barLength);
            barNumber = previous.barNumber + bars;
            if (!std::isfinite(bars) || !(bars >= 1.0L) || !std::isfinite(barNumber) ||
                barNumber >= uint64Limit || !(barNumber > previous.barNumber)) {
                throw std::invalid_argument("TimelineClock meter bar numbering is not representable");
            }
        }
        const auto frame = frame_for_qn(qn);
        if (!frame) throw std::invalid_argument("TimelineClock meter boundary is not representable at this sample rate");
        const long double beatLength = 4.0L / static_cast<long double>(point.denominator);
        const long double barLength = beatLength * static_cast<long double>(point.numerator);
        meterSegments_.push_back({point.at, qn, barNumber, beatLength, barLength,
                                  point.numerator, point.denominator, *frame});
    }

    boundaries_.reserve(tempoPoints_.size() + meterPoints_.size());
    for (const auto& point : tempoPoints_) boundaries_.push_back({point.at, qnValue(point.at), 0});
    for (const auto& point : meterPoints_) boundaries_.push_back({point.at, qnValue(point.at), 0});
    std::sort(boundaries_.begin(), boundaries_.end(), [](const Boundary& lhs, const Boundary& rhs) {
        return timeLess(lhs.at, rhs.at);
    });
    std::vector<Boundary> uniqueBoundaries;
    uniqueBoundaries.reserve(boundaries_.size());
    for (const auto& boundary : boundaries_) {
        if (!uniqueBoundaries.empty() && sameTime(uniqueBoundaries.back().at, boundary.at)) continue;
        auto mapped = frame_for_qn(boundary.qn);
        if (!mapped) throw std::invalid_argument("TimelineClock map boundary is not representable at this sample rate");
        if (!uniqueBoundaries.empty() && *mapped <= uniqueBoundaries.back().frame) {
            throw std::invalid_argument("TimelineClock distinct map boundaries collapse to the same frame");
        }
        uniqueBoundaries.push_back({boundary.at, boundary.qn, *mapped});
    }
    boundaries_ = std::move(uniqueBoundaries);
}

const TimelineClock::TempoSegment& TimelineClock::tempo_segment_at_qn(long double qn) const noexcept {
    const auto found = std::upper_bound(tempoSegments_.begin(), tempoSegments_.end(), qn,
        [](long double value, const TempoSegment& segment) { return value < segment.qn; });
    return found == tempoSegments_.begin() ? tempoSegments_.front() : *std::prev(found);
}

const TimelineClock::TempoSegment& TimelineClock::tempo_segment_at_frame(std::uint64_t frame) const noexcept {
    const auto found = std::upper_bound(tempoSegments_.begin(), tempoSegments_.end(), frame,
        [](std::uint64_t value, const TempoSegment& segment) { return value < segment.frame; });
    return found == tempoSegments_.begin() ? tempoSegments_.front() : *std::prev(found);
}

const TimelineClock::MeterSegment& TimelineClock::meter_segment_at_qn(long double qn) const noexcept {
    const auto found = std::upper_bound(meterSegments_.begin(), meterSegments_.end(), qn,
        [](long double value, const MeterSegment& segment) { return value < segment.qn; });
    return found == meterSegments_.begin() ? meterSegments_.front() : *std::prev(found);
}

std::optional<std::uint64_t> TimelineClock::frame_for_qn(long double qn) const noexcept {
    if (tempoSegments_.empty() || !std::isfinite(qn) || qn < 0.0L) return std::nullopt;
    const auto found = std::lower_bound(tempoSegments_.begin(), tempoSegments_.end(), qn,
        [](const TempoSegment& segment, long double value) { return segment.qn < value; });
    if (found != tempoSegments_.end() && found->qn == qn) return found->frame;
    const auto& segment = tempo_segment_at_qn(qn);
    const long double seconds = segment.seconds +
        (qn - segment.qn) * 60.0L / static_cast<long double>(segment.bpm);
    return roundedFrame(seconds, sampleRate_);
}

std::uint64_t TimelineClock::frame_at(const MusicalTime& time) const {
    if (!validTime(time)) throw std::invalid_argument("TimelineClock time must be a normalized nonnegative rational");
    const auto found = std::lower_bound(boundaries_.begin(), boundaries_.end(), time,
        [](const Boundary& boundary, const MusicalTime& value) { return timeLess(boundary.at, value); });
    if (found != boundaries_.end() && sameTime(found->at, time)) return found->frame;
    return frame_at_qn(qnValue(time));
}

std::uint64_t TimelineClock::frame_at_qn(long double qn) const {
    if (!std::isfinite(qn) || qn < 0.0L) throw std::invalid_argument("TimelineClock QN must be finite and nonnegative");
    const auto frame = frame_for_qn(qn);
    if (!frame) throw std::overflow_error("TimelineClock QN is outside the representable frame range");
    return *frame;
}
long double TimelineClock::seconds_at(const MusicalTime& time) const {
    if (!validTime(time)) {
        throw std::invalid_argument("TimelineClock time must be a normalized nonnegative rational");
    }
    const long double qn = qnValue(time);
    const auto found = std::lower_bound(tempoSegments_.begin(), tempoSegments_.end(), qn,
        [](const TempoSegment& segment, long double value) { return segment.qn < value; });
    if (found != tempoSegments_.end() && found->qn == qn) return found->seconds;
    const auto& segment = tempo_segment_at_qn(qn);
    const long double seconds = segment.seconds +
        (qn - segment.qn) * 60.0L / static_cast<long double>(segment.bpm);
    if (!std::isfinite(seconds) || seconds < 0.0L) {
        throw std::overflow_error("TimelineClock time is outside the representable seconds range");
    }
    return seconds;
}

std::optional<std::uint64_t> TimelineClock::frame_at_seconds(
    long double seconds, std::uint32_t sampleRate) noexcept {
    if (sampleRate == 0) return std::nullopt;
    return roundedFrame(seconds, sampleRate);
}

std::optional<std::uint64_t> TimelineClock::frame_at_qn_rt(long double qn) const noexcept {
    return frame_for_qn(qn);
}

TimelineClock::Position TimelineClock::at_frame(std::uint64_t frame) const noexcept {
    const auto boundary = std::lower_bound(boundaries_.begin(), boundaries_.end(), frame,
        [](const Boundary& value, std::uint64_t mappedFrame) { return value.frame < mappedFrame; });
    if (boundary != boundaries_.end() && boundary->frame == frame) {
        return {boundary->qn, bpm_at_qn(boundary->qn)};
    }
    const auto& segment = tempo_segment_at_frame(frame);
    const long double seconds = static_cast<long double>(frame) / static_cast<long double>(sampleRate_);
    const long double qn = segment.qn +
        (seconds - segment.seconds) * static_cast<long double>(segment.bpm) / 60.0L;
    return {qn, segment.bpm};
}

double TimelineClock::bpm_at_qn(long double qn) const noexcept {
    if (tempoSegments_.empty()) return 0.0;
    if (std::isnan(qn)) return 0.0;
    return tempo_segment_at_qn(qn).bpm;
}

std::optional<MusicalTime> TimelineClock::time_at_frame(std::uint64_t frame) const {
    const auto boundary = std::lower_bound(boundaries_.begin(), boundaries_.end(), frame,
        [](const Boundary& value, std::uint64_t mappedFrame) { return value.frame < mappedFrame; });
    if (boundary != boundaries_.end() && boundary->frame == frame) return boundary->at;

    const long double qn = at_frame(frame).qn;
    constexpr std::int64_t denominators[] = {1'000'000'000'000LL, 1'000'000'000LL,
                                              1'000'000LL, 1'000LL, 1LL};
    for (const std::int64_t denominator : denominators) {
        const long double numeratorValue = std::floor(qn * static_cast<long double>(denominator) + 0.5L);
        if (!std::isfinite(numeratorValue) || numeratorValue < 0.0L || numeratorValue >= uint64Limit / 2.0L) continue;
        try {
            const MusicalTime candidate{static_cast<std::int64_t>(numeratorValue), denominator};
            if (frame_at(candidate) == frame) return candidate;
        } catch (const std::exception&) {
            // Try a coarser rational if this representation cannot roundtrip.
        }
    }
    return std::nullopt;
}

TimelineClock::BarPosition TimelineClock::bar_at_qn(long double qn) const {
    if (!std::isfinite(qn) || qn < 0.0L) throw std::invalid_argument("TimelineClock bar position must be finite and nonnegative");
    const auto segmentIt = std::upper_bound(meterSegments_.begin(), meterSegments_.end(), qn,
        [](long double value, const MeterSegment& segment) { return value < segment.qn; });
    const std::size_t index = segmentIt == meterSegments_.begin()
        ? 0 : static_cast<std::size_t>(std::distance(meterSegments_.begin(), std::prev(segmentIt)));
    const auto& segment = meterSegments_[index];
    const long double elapsedBars = std::floor((qn - segment.qn) / segment.barLength);
    const auto barOffset = integerIndex(elapsedBars);
    if (!barOffset || segment.barNumber + static_cast<long double>(*barOffset) >= uint64Limit) {
        throw std::overflow_error("TimelineClock bar number exceeds uint64 range");
    }
    const auto bar = static_cast<std::uint64_t>(segment.barNumber + static_cast<long double>(*barOffset));
    const long double barStart = segment.qn + static_cast<long double>(*barOffset) * segment.barLength;
    long double barEnd = barStart + segment.barLength;
    if (index + 1 < meterSegments_.size()) barEnd = std::min(barEnd, meterSegments_[index + 1].qn);

    long double beatOffset = (qn - barStart) / segment.beatLength;
    auto beatIndex = integerIndex(std::floor(beatOffset));
    if (!beatIndex) throw std::overflow_error("TimelineClock beat number exceeds range");
    std::uint64_t normalizedBeat = std::min<std::uint64_t>(*beatIndex, segment.numerator - 1U);
    long double fraction = beatOffset - static_cast<long double>(normalizedBeat);
    if (fraction < 0.0L) fraction = 0.0L;
    if (fraction >= 1.0L) fraction = std::nextafter(1.0L, 0.0L);
    return {bar, static_cast<std::uint16_t>(normalizedBeat + 1U), fraction, barStart, barEnd,
            segment.numerator, segment.denominator};
}

long double TimelineClock::qn_at_bar(long double oneBasedBar) const {
    if (!std::isfinite(oneBasedBar) || oneBasedBar < 1.0L) {
        throw std::invalid_argument("TimelineClock bar number must be finite and at least one");
    }
    const long double wholeBar = std::floor(oneBasedBar);
    const long double fraction = oneBasedBar - wholeBar;
    const auto segmentIt = std::upper_bound(meterSegments_.begin(), meterSegments_.end(), wholeBar,
        [](long double value, const MeterSegment& segment) { return value < segment.barNumber; });
    const std::size_t index = segmentIt == meterSegments_.begin()
        ? 0 : static_cast<std::size_t>(std::distance(meterSegments_.begin(), std::prev(segmentIt)));
    const auto& segment = meterSegments_[index];
    const long double barOffset = wholeBar - segment.barNumber;
    long double start = segment.qn + barOffset * segment.barLength;
    long double end = start + segment.barLength;
    if (index + 1 < meterSegments_.size()) end = std::min(end, meterSegments_[index + 1].qn);
    if (!(end >= start) || !std::isfinite(start) || !std::isfinite(end)) {
        throw std::overflow_error("TimelineClock bar position is not representable");
    }
    const long double result = start + fraction * (end - start);
    if (!std::isfinite(result)) throw std::overflow_error("TimelineClock QN exceeds representable range");
    return result;
}

std::optional<TimelineClock::BeatFrame> TimelineClock::first_beat_in_segment(
    std::size_t segmentIndex, std::uint64_t atOrAfter) const noexcept {
    if (segmentIndex >= meterSegments_.size() || sampleRate_ == 0) return std::nullopt;
    const auto& meter = meterSegments_[segmentIndex];
    const Position atFrame = at_frame(atOrAfter);
    if (!std::isfinite(atFrame.qn)) return std::nullopt;
    const long double frameBeatEstimate =
        std::ceil((atFrame.qn - meter.qn) / meter.beatLength);
    if (!std::isfinite(frameBeatEstimate) || frameBeatEstimate >= uint64Limit) return std::nullopt;

    // F(q) >= f exactly when q's unrounded frame coordinate is at least
    // f - 1/2. Invert that threshold on the continuous tempo map, then correct
    // the rounded beat index a fixed number of times.
    const long double thresholdSeconds =
        (static_cast<long double>(atOrAfter) - 0.5L) / static_cast<long double>(sampleRate_);
    const auto tempoIt = std::upper_bound(tempoSegments_.begin(), tempoSegments_.end(), thresholdSeconds,
        [](long double value, const TempoSegment& segment) { return value < segment.seconds; });
    const auto& tempo = tempoIt == tempoSegments_.begin() ? tempoSegments_.front() : *std::prev(tempoIt);
    const long double thresholdQn = tempo.qn +
        (thresholdSeconds - tempo.seconds) * static_cast<long double>(tempo.bpm) / 60.0L;
    if (!std::isfinite(thresholdQn)) return std::nullopt;

    long double beatIndex = std::ceil((thresholdQn - meter.qn) / meter.beatLength);
    if (!std::isfinite(beatIndex)) return std::nullopt;
    if (beatIndex >= uint64Limit) return std::nullopt;
    if (beatIndex < 0.0L) beatIndex = 0.0L;
    const long double segmentEnd = segmentIndex + 1 < meterSegments_.size()
        ? meterSegments_[segmentIndex + 1].qn : std::numeric_limits<long double>::infinity();

    auto qnAt = [&](long double index) noexcept {
        return meter.qn + index * meter.beatLength;
    };
    auto frameAtIndex = [&](long double index) noexcept -> std::optional<std::uint64_t> {
        const long double qn = qnAt(index);
        if (!std::isfinite(qn) || !(qn < segmentEnd)) return std::nullopt;
        return frame_for_qn(qn);
    };

    // At most two corrections cover endpoint rounding and floating-point
    // inversion error. If the beat grid itself is below QN representation
    // precision, fail closed rather than spin in an audio callback.
    for (unsigned correction = 0; correction < 3; ++correction) {
        const long double qn = qnAt(beatIndex);
        if (!std::isfinite(qn)) return std::nullopt;
        const auto frame = frameAtIndex(beatIndex);
        if (!frame) {
            if (beatIndex >= 1.0L) {
                const long double previousIndex = beatIndex - 1.0L;
                if (qnAt(previousIndex) < segmentEnd) {
                    const auto previousFrame = frameAtIndex(previousIndex);
                    if (previousFrame && *previousFrame >= atOrAfter) {
                        beatIndex = previousIndex;
                        continue;
                    }
                }
            }
            return std::nullopt;
        }
        if (*frame < atOrAfter) {
            const long double nextIndex = beatIndex + 1.0L;
            if (!(nextIndex > beatIndex) || !(qnAt(nextIndex) > qn)) return std::nullopt;
            beatIndex = nextIndex;
            continue;
        }
        if (beatIndex >= 1.0L) {
            const long double previousIndex = beatIndex - 1.0L;
            if (qnAt(previousIndex) < qn) {
                const auto previousFrame = frameAtIndex(previousIndex);
                if (previousFrame && *previousFrame >= atOrAfter) {
                    beatIndex = previousIndex;
                    continue;
                }
            }
        }
        const bool accent = std::fmod(beatIndex, static_cast<long double>(meter.numerator)) == 0.0L;
        return BeatFrame{*frame, accent};
    }
    return std::nullopt;
}

std::optional<TimelineClock::BeatFrame> TimelineClock::next_beat(std::uint64_t atOrAfter) const noexcept {
    if (meterSegments_.empty()) return std::nullopt;
    const auto segmentIt = std::upper_bound(meterSegments_.begin(), meterSegments_.end(), atOrAfter,
        [](std::uint64_t frame, const MeterSegment& segment) { return frame < segment.frame; });
    const std::size_t segmentIndex = segmentIt == meterSegments_.begin()
        ? 0 : static_cast<std::size_t>(std::distance(meterSegments_.begin(), std::prev(segmentIt)));
    const auto candidate = first_beat_in_segment(segmentIndex, atOrAfter);

    auto segmentAtFrame = [&](std::uint64_t frame) noexcept {
        const auto found = std::upper_bound(meterSegments_.begin(), meterSegments_.end(), frame,
            [](std::uint64_t value, const MeterSegment& segment) { return value < segment.frame; });
        return found == meterSegments_.begin()
            ? std::size_t{0}
            : static_cast<std::size_t>(std::distance(meterSegments_.begin(), std::prev(found)));
    };

    if (candidate) {
        const std::size_t mappedSegment = segmentAtFrame(candidate->frame);
        if (mappedSegment > segmentIndex && meterSegments_[mappedSegment].frame == candidate->frame) {
            // A previous regular beat can round onto the new meter's downbeat.
            // The new bar owns that frame and its downbeat is the grid event.
            return BeatFrame{candidate->frame, true};
        }
        return candidate;
    }

    // No regular beat remains in this meter segment. The next segment start is
    // the only possible next grid event; lookup is logarithmic even for dense maps.
    const std::size_t nextIndex = segmentIndex + 1;
    if (nextIndex < meterSegments_.size() && meterSegments_[nextIndex].frame >= atOrAfter) {
        const std::size_t mappedSegment = segmentAtFrame(meterSegments_[nextIndex].frame);
        return BeatFrame{meterSegments_[mappedSegment].frame, true};
    }
    return std::nullopt;
}

std::optional<std::uint64_t> TimelineClock::scale_frame(
    std::uint64_t frame, std::uint32_t fromRate, std::uint32_t toRate) noexcept {
    if (fromRate == 0 || toRate == 0) return std::nullopt;
    const UWide numerator = static_cast<UWide>(frame) * static_cast<UWide>(toRate);
    const UWide denominator = static_cast<UWide>(fromRate);
    const UWide rounded = (numerator + denominator / 2U) / denominator;
    if (rounded > static_cast<UWide>(std::numeric_limits<std::uint64_t>::max())) return std::nullopt;
    return static_cast<std::uint64_t>(rounded);
}

} // namespace divisi
