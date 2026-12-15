#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

divisi::Project goldenProject() {
    using namespace divisi;
    Project project;
    project.sampleRate = 48'000;
    project.tempoMap = {
        {MusicalTime{0}, 120.0, {}},
        {MusicalTime{4}, 90.0, {}},
        {MusicalTime{7}, 150.0, {}},
    };
    project.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{4}, 3, 4, {}},
        {MusicalTime{7}, 7, 8, {}},
    };
    return project;
}

} // namespace

TEST_CASE("TimelineClock - independent golden frame map and exact knots") {
    using namespace divisi;
    auto project = goldenProject();
    const TimelineClock clock(project);
    CHECK(clock.sample_rate() == 48'000);
    CHECK(clock.tempo_map().size() == 3);
    CHECK(clock.meter_map().size() == 3);

    const std::array<MusicalTime, 11> positions = {
        MusicalTime{0}, MusicalTime{3}, MusicalTime{7, 2}, MusicalTime{4}, MusicalTime{5},
        MusicalTime{6}, MusicalTime{7}, MusicalTime{15, 2}, MusicalTime{8},
        MusicalTime{21, 2}, MusicalTime{14},
    };
    const std::array<std::uint64_t, 11> expectedFrames = {
        0, 72'000, 84'000, 96'000, 128'000, 160'000, 192'000,
        201'600, 211'200, 259'200, 326'400,
    };
    for (std::size_t i = 0; i < positions.size(); ++i) {
        CHECK(clock.frame_at(positions[i]) == expectedFrames[i]);
        CHECK(clock.frame_at_qn_rt(static_cast<long double>(positions[i].numerator) /
                                   static_cast<long double>(positions[i].denominator)) == expectedFrames[i]);
    }
    CHECK(clock.frame_at(MusicalTime{3}) == 72'000);
    CHECK(clock.frame_at(MusicalTime{8}) - clock.frame_at(MusicalTime{3}) == 139'200);

    CHECK(clock.frame_at_qn(1.0L) == 24'000);
    CHECK(clock.at_frame(96'000).qn == 4.0L);
    CHECK(clock.at_frame(96'000).bpm == doctest::Approx(90.0));
    CHECK(clock.bpm_at_qn(4.0L) == doctest::Approx(90.0));
    CHECK(clock.at_frame(192'000).qn == 7.0L);
    CHECK(clock.at_frame(192'000).bpm == doctest::Approx(150.0));

    const auto qnFour = clock.time_at_frame(96'000);
    REQUIRE(qnFour.has_value());
    CHECK(*qnFour == MusicalTime{4});
    for (const std::uint64_t knot : {96'000ULL, 192'000ULL, 201'600ULL}) {
        for (const std::uint64_t frame : {knot - 1, knot, knot + 1}) {
            const auto time = clock.time_at_frame(frame);
            REQUIRE(time.has_value());
            CHECK(clock.frame_at(*time) == frame);
        }
    }
    for (std::uint64_t frame = 0; frame <= 326'400; frame += 4'093) {
        const auto time = clock.time_at_frame(frame);
        REQUIRE(time.has_value());
        CHECK(clock.frame_at(*time) == frame);
    }

    const std::array<long double, 5> expectedBarStarts = {0.0L, 4.0L, 7.0L, 10.5L, 14.0L};
    for (std::uint64_t bar = 1; bar <= expectedBarStarts.size(); ++bar) {
        CHECK(clock.qn_at_bar(static_cast<long double>(bar)) == expectedBarStarts[bar - 1]);
    }
    const auto bar = clock.bar_at_qn(10.75L);
    CHECK(bar.bar == 4);
    CHECK(bar.beat == 1);
    CHECK(bar.fraction == doctest::Approx(0.5L));
    CHECK(bar.barStart == 10.5L);
    CHECK(bar.barEnd == 14.0L);
    CHECK(bar.numerator == 7);
    CHECK(bar.denominator == 8);
}

TEST_CASE("TimelineClock - stepwise rounding selects tempo at the rounded knot frame") {
    using namespace divisi;
    Project project;
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0}, 127.0, {}}, {MusicalTime{1}, 137.0, {}}};
    TimelineClock clock(project);

    // Independent rounded absolute-endpoint values for 127 -> 137 BPM.
    constexpr std::uint64_t knot = 22'677;
    CHECK(clock.frame_at_qn(1.0L) == knot);
    CHECK(clock.frame_at_qn(6.0L) == 127'787);
    CHECK(clock.frame_at_qn(10'001.0L) == 210'241'655);
    CHECK(clock.at_frame(knot - 1).bpm == doctest::Approx(127.0));
    CHECK(clock.at_frame(knot).qn == 1.0L);
    CHECK(clock.at_frame(knot).bpm == doctest::Approx(137.0));
    CHECK(clock.at_frame(knot + 1).bpm == doctest::Approx(137.0));
    CHECK(clock.bpm_at_qn(1.0L) == doctest::Approx(137.0));

    for (const std::uint64_t frame : {knot - 1, knot, knot + 1}) {
        const auto position = clock.time_at_frame(frame);
        REQUIRE(position.has_value());
        CHECK(clock.frame_at(*position) == frame);
    }
}

TEST_CASE("TimelineClock - beat grid, short loop edges, and shortened meter bars") {
    using namespace divisi;
    TimelineClock clock(goldenProject());
    const std::array<std::uint64_t, 6> expectedBeatFrames = {
        72'000, 96'000, 128'000, 160'000, 192'000, 201'600,
    };
    const std::array<bool, 6> expectedAccents = {false, true, false, false, true, false};
    for (std::size_t i = 0; i < expectedBeatFrames.size(); ++i) {
        const auto beat = clock.next_beat(expectedBeatFrames[i]);
        REQUIRE(beat.has_value());
        CHECK(beat->frame == expectedBeatFrames[i]);
        CHECK(beat->accent == expectedAccents[i]);
        const auto after = clock.next_beat(expectedBeatFrames[i] + 1);
        REQUIRE(after.has_value());
        if (i + 1 < expectedBeatFrames.size()) CHECK(after->frame == expectedBeatFrames[i + 1]);
    }

    // A short [3.999, 4.001) loop has a fixed, absolute-frame width of 56.
    const auto loopStart = clock.frame_at_qn(3.999L);
    const auto loopEnd = clock.frame_at_qn(4.001L);
    CHECK(loopStart == 95'976);
    CHECK(loopEnd == 96'032);
    CHECK(loopEnd - loopStart == 56);
    const auto downbeat = clock.next_beat(loopStart);
    REQUIRE(downbeat.has_value());
    CHECK(downbeat->frame == 96'000);
    CHECK(downbeat->accent);

    Project shortened;
    shortened.sampleRate = 48'000;
    shortened.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{3, 2}, 3, 8, {}},
    };
    TimelineClock shortMeter(shortened);
    CHECK(shortMeter.qn_at_bar(1.0L) == 0.0L);
    CHECK(shortMeter.qn_at_bar(1.5L) == 0.75L); // bar 1 is truncated at QN 1.5
    CHECK(shortMeter.qn_at_bar(2.0L) == 1.5L);
    CHECK(shortMeter.qn_at_bar(3.0L) == 3.0L);
    const auto beforeChange = shortMeter.bar_at_qn(1.499L);
    CHECK(beforeChange.bar == 1);
    CHECK(beforeChange.barEnd == 1.5L);
    const auto newBar = shortMeter.bar_at_qn(1.5L);
    CHECK(newBar.bar == 2);
    CHECK(newBar.beat == 1);
    const auto firstNewAccent = shortMeter.next_beat(36'000);
    REQUIRE(firstNewAccent.has_value());
    CHECK(firstNewAccent->frame == 36'000);
    CHECK(firstNewAccent->accent);
    const auto followingBarAccent = shortMeter.next_beat(72'000);
    REQUIRE(followingBarAccent.has_value());
    CHECK(followingBarAccent->frame == 72'000);
    CHECK(followingBarAccent->accent);
}

TEST_CASE("TimelineClock - bounded beat lookup handles same-frame meter changes and dense maps") {
    using namespace divisi;

    Project collision;
    collision.sampleRate = 48'000;
    collision.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{1'000'001, 1'000'000}, 3, 4, {}},
    };
    TimelineClock collisionClock(collision);
    const auto before = collisionClock.next_beat(23'999);
    REQUIRE(before.has_value());
    CHECK(before->frame == 24'000);
    CHECK(before->accent); // New bar wins when old beat and meter downbeat round together.
    const auto onFrame = collisionClock.next_beat(24'000);
    REQUIRE(onFrame.has_value());
    CHECK(onFrame->frame == 24'000);
    CHECK(onFrame->accent);

    Project dense;
    dense.sampleRate = 48'000;
    dense.timeSignatureMap.clear();
    dense.timeSignatureMap.reserve(10'001);
    for (std::int64_t bar = 0; bar <= 10'000; ++bar) {
        dense.timeSignatureMap.push_back({MusicalTime{bar * 4}, 4, 4, {}});
    }
    TimelineClock denseClock(dense);
    const std::uint64_t lastMeterStart = 10'000ULL * 4ULL * 24'000ULL;
    const auto next = denseClock.next_beat(lastMeterStart + 1);
    REQUIRE(next.has_value());
    CHECK(next->frame == lastMeterStart + 24'000);
    CHECK_FALSE(next->accent);
}

TEST_CASE("TimelineClock - preserves readable v1 tempo and meter maps") {
    using namespace divisi;
    Project legacy;
    legacy.sampleRate = 48'000;
    legacy.tempoMap = {{MusicalTime{0}, 9.0, {}}};
    legacy.timeSignatureMap = {{MusicalTime{0}, 300, 3, {}}};
    TimelineClock clock(legacy);

    CHECK(clock.frame_at_qn(1.0L) == 320'000);
    const auto position = clock.bar_at_qn(1.5L);
    CHECK(position.bar == 1);
    CHECK(position.beat == 2);
    CHECK(position.numerator == 300);
    CHECK(position.denominator == 3);

    const auto first = clock.next_beat(1);
    REQUIRE(first.has_value());
    CHECK(first->frame == 426'667);
    CHECK_FALSE(first->accent);
    const auto same = clock.next_beat(426'667);
    REQUIRE(same.has_value());
    CHECK(same->frame == 426'667);
    CHECK_FALSE(same->accent);
    const auto after = clock.next_beat(426'668);
    REQUIRE(after.has_value());
    CHECK(after->frame == 853'333);
    CHECK_FALSE(after->accent);
}

TEST_CASE("TimelineClock - rate scaling and project-rate snapshots") {
    using namespace divisi;
    TimelineClock at48k(goldenProject());
    TimelineClock at44k(goldenProject(), 44'100);
    CHECK(at48k.sample_rate() == 48'000);
    CHECK(at44k.sample_rate() == 44'100);
    CHECK(at44k.frame_at_qn(3.0L) == 66'150);
    CHECK(at44k.frame_at_qn(8.0L) == 194'040);
    CHECK(TimelineClock::scale_frame(96'006, 48'000, 44'100) == 88'206);
    CHECK(TimelineClock::scale_frame(96'012, 48'000, 44'100) == 88'211);
    CHECK(TimelineClock::scale_frame(9, 44'100, 48'000) == 10);
    CHECK(TimelineClock::scale_frame(9, 0, 48'000) == std::nullopt);
    CHECK(TimelineClock::scale_frame(9, 48'000, 0) == std::nullopt);
    CHECK(TimelineClock::scale_frame(std::numeric_limits<std::uint64_t>::max(), 1,
                                     std::numeric_limits<std::uint32_t>::max()) == std::nullopt);

    auto mutableProject = goldenProject();
    TimelineClock snapshot(mutableProject);
    mutableProject.tempoMap[0].bpm = 60.0;
    mutableProject.timeSignatureMap[0].numerator = 7;
    CHECK(snapshot.frame_at_qn(1.0L) == 24'000);
    CHECK(snapshot.tempo_map()[0].bpm == doctest::Approx(120.0));
    CHECK(snapshot.meter_map()[0].numerator == 4);
}

TEST_CASE("TimelineClock - rejects invalid input and reports bounded overflow") {
    using namespace divisi;
    TimelineClock clock(goldenProject());
    CHECK(clock.frame_at_qn_rt(-1.0L) == std::nullopt);
    CHECK(clock.frame_at_qn_rt(std::numeric_limits<long double>::infinity()) == std::nullopt);
    CHECK(clock.frame_at_qn_rt(std::numeric_limits<long double>::quiet_NaN()) == std::nullopt);
    CHECK(clock.frame_at_qn_rt(std::numeric_limits<long double>::max()) == std::nullopt);
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at_qn(-1.0L))), std::invalid_argument);
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at_qn(std::numeric_limits<long double>::quiet_NaN()))), std::invalid_argument);
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at_qn(std::numeric_limits<long double>::max()))), std::overflow_error);
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at(MusicalTime{-1, 1}))), std::invalid_argument);
    CHECK_THROWS_AS((static_cast<void>(clock.bar_at_qn(std::numeric_limits<long double>::infinity()))), std::invalid_argument);
    CHECK_THROWS_AS((static_cast<void>(clock.qn_at_bar(0.0L))), std::invalid_argument);
    MusicalTime malformed;
    malformed.denominator = 0;
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at(malformed))), std::invalid_argument);

    auto expectInvalid = [](Project project) {
        CHECK_THROWS_AS((TimelineClock{project}), std::invalid_argument);
    };
    auto invalid = goldenProject();
    invalid.tempoMap[0].bpm = std::numeric_limits<double>::quiet_NaN();
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.tempoMap[0].bpm = 0.0;
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.tempoMap[0].bpm = -9.0;
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.tempoMap[1].at = MusicalTime{0};
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.tempoMap[0].at = MusicalTime{1};
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.timeSignatureMap[1].denominator = 0;
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.timeSignatureMap[1].numerator = 0;
    expectInvalid(invalid);
    invalid = goldenProject();
    invalid.sampleRate = 0;
    expectInvalid(invalid);
    const long double finiteHugeQn = 1.0e100L;
    CHECK(std::isfinite(finiteHugeQn));
    CHECK(clock.frame_at_qn_rt(finiteHugeQn) == std::nullopt);
    CHECK_THROWS_AS((static_cast<void>(clock.frame_at_qn(finiteHugeQn))), std::overflow_error);
    const auto lastFramePosition = clock.at_frame(std::numeric_limits<std::uint64_t>::max());
    CHECK(std::isfinite(lastFramePosition.qn));
    CHECK_FALSE(clock.next_beat(std::numeric_limits<std::uint64_t>::max()).has_value());
    CHECK_FALSE(clock.next_beat(std::numeric_limits<std::uint64_t>::max() - 1).has_value());

    Project dense;
    dense.sampleRate = 1;
    dense.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{1, 1'000'000}, 120.0, {}}};
    CHECK_THROWS_AS((TimelineClock{dense}), std::invalid_argument);
    CHECK_FALSE(validate(dense).ok());
}
