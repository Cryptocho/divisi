#include <algorithm>
#include <utility>
#include <divisi/audition.hpp>

#include <doctest/doctest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

using namespace divisi;

namespace {

std::shared_ptr<const AuditionGroup> build_group(
    std::uint32_t rate, std::vector<AuditionMember> members) {
    auto result = make_audition_group(rate, std::move(members));
    CHECK(result.has_value());
    if (!result) {
        return {};
    }
    return std::move(*result);
}

std::vector<Stereo> make_tone(std::size_t frames, std::uint32_t rate,
                              double frequency, float amplitude, float rightScale = 1.0F) {
    std::vector<Stereo> samples(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        const float value = amplitude * static_cast<float>(std::sin(
            2.0 * std::numbers::pi * frequency * static_cast<double>(i) / rate));
        samples[i] = {value, value * rightScale};
    }
    return samples;
}

bool same_bits(float left, float right) {
    return std::bit_cast<std::uint32_t>(left) == std::bit_cast<std::uint32_t>(right);
}

} // namespace

TEST_CASE("audition group validation rejects invalid rates, PCM and plans") {
    CHECK_FALSE(make_audition_group(0, {{std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(7'999, {{std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(384'001, {{std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {}));
    CHECK_FALSE(make_audition_group(48'000, {{std::vector<Stereo>{}, 1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F},
        {std::vector<Stereo>{{0.1F, 0.2F}, {0.3F, 0.4F}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F},
        {std::vector<Stereo>{{0.1F, std::numeric_limits<float>::infinity()}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{std::numeric_limits<float>::quiet_NaN(), 0.2F}}, 1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{0.1F, 0.2F}}, -1.0F}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{0.1F, 0.2F}}, std::numeric_limits<float>::infinity()}}));
    CHECK_FALSE(make_audition_group(48'000, {
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F},
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F},
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F},
        {std::vector<Stereo>{{0.1F, 0.2F}}, 1.0F}}));

    AuditionMonitor invalidMonitor(0);
    CHECK_FALSE(invalidMonitor.valid());
    auto group = build_group(44'100, {{std::vector<Stereo>(4, Stereo{0.1F, 0.2F}), 1.0F}});
    CHECK_FALSE(invalidMonitor.start(group));
    AuditionMonitor monitor(48'000);
    CHECK_FALSE(monitor.start(group)); // different rate
    auto sameRate = build_group(48'000, {{std::vector<Stereo>(4, Stereo{0.1F, 0.2F}), 1.0F}});
    CHECK_FALSE(monitor.start(sameRate, 4));
    CHECK_FALSE(monitor.start(sameRate, 0, 1));
    CHECK_FALSE(monitor.start(sameRate, 0, 0, true, 26));
}

TEST_CASE("unselected audition is bit-transparent and group creation leaves PCM intact") {
    AuditionMonitor monitor(48'000);
    std::array<Stereo, 5> live{{{0.0F, -0.0F}, {0.13F, -0.27F}, {-0.8F, 0.4F},
                                {0.5F, 0.125F}, {-0.0F, 0.0F}}};
    const auto before = live;
    const auto report = monitor.process(live, AuditionTransport::playing);
    CHECK_FALSE(report.requested);
    for (std::size_t i = 0; i < live.size(); ++i) {
        CHECK(same_bits(live[i].l, before[i].l));
        CHECK(same_bits(live[i].r, before[i].r));
    }

    auto pcm = make_tone(128, 48'000, 997.0, 0.2F, -0.5F);
    const auto original = pcm;
    auto group = build_group(48'000, {{std::move(pcm), 1.0F}});
    AuditionMonitor monitor2(48'000);
    REQUIRE(monitor2.start(group, 0, 0, true, 0));
    std::array<Stereo, 32> output{};
    const auto active = monitor2.process(output, AuditionTransport::playing);
    CHECK(active.requested);
    CHECK(active.audible);
    CHECK(active.cursor == output.size());
    for (std::size_t i = 0; i < output.size(); ++i) {
        CHECK(same_bits(group->member(0).samples[i].l, original[i].l));
        CHECK(same_bits(group->member(0).samples[i].r, original[i].r));
        CHECK(same_bits(output[i].l, original[i].l));
        CHECK(same_bits(output[i].r, original[i].r));
    }
}

TEST_CASE("selection while paused arms a candidate without advancing, then plays at chosen frame") {
    constexpr std::uint32_t rate = 48'000;
    auto group = build_group(rate, {
        {std::vector<Stereo>(64, Stereo{0.1F, 0.11F}), 1.0F},
        {std::vector<Stereo>(64, Stereo{0.2F, 0.21F}), 1.0F},
        {std::vector<Stereo>(64, Stereo{0.3F, 0.31F}), 1.0F}});
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(group, 13, 1, true, 0));
    std::array<Stereo, 4> paused{{{0.4F, 0.5F}, {0.41F, 0.51F},
                                   {0.42F, 0.52F}, {0.43F, 0.53F}}};
    const auto pausedOriginal = paused;
    auto report = monitor.process(paused, AuditionTransport::paused);
    CHECK(report.requested);
    CHECK_FALSE(report.audible);
    CHECK_FALSE(report.transportPlaying);
    CHECK(report.selectedMember == 1);
    CHECK(report.cursor == 13);
    for (std::size_t i = 0; i < paused.size(); ++i) {
        CHECK(same_bits(paused[i].l, pausedOriginal[i].l));
        CHECK(same_bits(paused[i].r, pausedOriginal[i].r));
    }

    REQUIRE(monitor.select_member(2));
    std::array<Stereo, 2> stillPaused{{{0.6F, 0.7F}, {0.8F, 0.9F}}};
    report = monitor.process(stillPaused, AuditionTransport::paused);
    CHECK(report.selectedMember == 2);
    CHECK(report.cursor == 13);

    std::array<Stereo, 3> playing{};
    report = monitor.process(playing, AuditionTransport::playing);
    CHECK(report.audible);
    CHECK(report.selectedMember == 2);
    CHECK(report.cursor == 16);
    for (std::size_t i = 0; i < playing.size(); ++i) {
        CHECK(playing[i].l == doctest::Approx(0.3F));
        CHECK(playing[i].r == doctest::Approx(0.31F));
    }
    std::array<Stereo, 1> stopped{};
    report = monitor.process(stopped, AuditionTransport::stopped);
    CHECK_FALSE(report.transportPlaying);
    CHECK(report.cursor == 13);
    std::array<Stereo, 1> resumed{};
    report = monitor.process(resumed, AuditionTransport::playing);
    CHECK(resumed[0].l == doctest::Approx(0.3F));
    CHECK(report.cursor == 14);
}

TEST_CASE("6 dB matching restores PCM equality and matching toggles do not alter source buffers") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::size_t frames = 512;
    const float compensation = static_cast<float>(std::pow(10.0, 6.0 / 20.0));
    auto reference = make_tone(frames, rate, 731.0, 0.25F, -0.75F);
    auto quiet = reference;
    const float quietScale = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
    for (Stereo& sample : quiet) {
        sample.l *= quietScale;
        sample.r *= quietScale;
    }
    const auto quietUnmatched = quiet;
    auto group = build_group(rate, {{reference, 1.0F}, {std::move(quiet), compensation}});
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(group, 0, 0, true, 0));

    std::array<Stereo, 64> block{};
    auto report = monitor.process(block, AuditionTransport::playing);
    for (std::size_t i = 0; i < block.size(); ++i) {
        CHECK(same_bits(block[i].l, reference[i].l));
        CHECK(same_bits(block[i].r, reference[i].r));
    }

    REQUIRE(monitor.select_member(1));
    report = monitor.process(block, AuditionTransport::playing);
    CHECK(report.selectedMember == 1);
    CHECK(report.matchingEnabled);
    CHECK(report.appliedGain == doctest::Approx(compensation));
    CHECK(report.additionalHeadroomDb == doctest::Approx(-6.0).epsilon(0.02));
    for (std::size_t i = 0; i < block.size(); ++i) {
        CHECK(block[i].l == doctest::Approx(reference[64 + i].l).epsilon(1e-6));
        CHECK(block[i].r == doctest::Approx(reference[64 + i].r).epsilon(1e-6));
    }

    REQUIRE(monitor.toggle_matching());
    report = monitor.process(block, AuditionTransport::playing);
    CHECK_FALSE(report.matchingEnabled);
    CHECK(report.appliedGain == doctest::Approx(1.0));
    CHECK(report.peakAfterGain == doctest::Approx(group->member_peak(1)).epsilon(1e-6));
    for (std::size_t i = 0; i < block.size(); ++i) {
        CHECK(same_bits(block[i].l, quietUnmatched[128 + i].l));
        CHECK(same_bits(block[i].r, quietUnmatched[128 + i].r));
    }

    REQUIRE(monitor.toggle_matching());
    report = monitor.process(block, AuditionTransport::playing);
    CHECK(report.matchingEnabled);
    for (std::size_t i = 0; i < block.size(); ++i) {
        CHECK(block[i].l == doctest::Approx(reference[192 + i].l).epsilon(1e-6));
        CHECK(block[i].r == doctest::Approx(reference[192 + i].r).epsilon(1e-6));
    }
    CHECK(group->member(1).samples[17].l == quietUnmatched[17].l);
}

TEST_CASE("rapid A B Original selection preserves one cursor across non-integral loop wraps") {
    constexpr std::uint32_t rate = 8'000;
    std::vector<Stereo> a(7);
    std::vector<Stereo> b(7);
    for (std::size_t i = 0; i < 7; ++i) {
        a[i] = {static_cast<float>(i + 1), static_cast<float>(i + 11)};
        b[i] = {static_cast<float>(i + 101), static_cast<float>(i + 111)};
    }
    auto group = build_group(rate, {{a, 1.0F}, {b, 1.0F}});
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(group, 5, 0, true, 0));

    std::array<Stereo, 5> first{};
    auto report = monitor.process(first, AuditionTransport::playing);
    const std::array<std::size_t, 5> firstIndices{5, 6, 0, 1, 2};
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK(first[i].l == a[firstIndices[i]].l);
    }
    CHECK(report.cursor == 3);

    REQUIRE(monitor.select_member(1));
    std::array<Stereo, 2> second{};
    report = monitor.process(second, AuditionTransport::playing);
    CHECK(second[0].l == b[3].l);
    CHECK(second[1].l == b[4].l);
    CHECK(report.cursor == 5);

    REQUIRE(monitor.select_original());
    std::array<Stereo, 3> original{{{10.0F, 20.0F}, {11.0F, 21.0F}, {12.0F, 22.0F}}};
    report = monitor.process(original, AuditionTransport::playing);
    CHECK_FALSE(report.requested);
    CHECK(report.selectedMember == -1);
    CHECK(report.cursor == 1); // Original kept the audition cursor running across wrap.
    CHECK(original[0].l == 10.0F);
    CHECK(original[1].l == 11.0F);
    CHECK(original[2].l == 12.0F);

    REQUIRE(monitor.select_member(0));
    std::array<Stereo, 3> resumed{};
    report = monitor.process(resumed, AuditionTransport::playing);
    CHECK(resumed[0].l == a[1].l);
    CHECK(resumed[1].l == a[2].l);
    CHECK(resumed[2].l == a[3].l);
    CHECK(report.cursor == 4);

    REQUIRE(monitor.select_next());
    std::array<Stereo, 2> next{};
    report = monitor.process(next, AuditionTransport::playing);
    CHECK(next[0].l == b[4].l);
    CHECK(next[1].l == b[5].l);
    CHECK(report.cursor == 6);
}

TEST_CASE("entry, candidate switching and exit fade smoothly over real live audio") {
    constexpr std::uint32_t rate = 48'000;
    constexpr double frequency = 173.0;
    constexpr std::size_t frames = 2048;
    auto live = make_tone(frames, rate, frequency, 0.12F);
    auto candidateA = make_tone(frames, rate, frequency, 0.24F);
    auto candidateB = make_tone(frames, rate, frequency, 0.06F);
    auto group = build_group(rate, {{std::move(candidateA), 1.0F},
                                    {std::move(candidateB), 1.0F}});
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(group, 0, 0, true));

    std::array<Stereo, 300> entry{};
    for (std::size_t i = 0; i < entry.size(); ++i) {
        entry[i] = live[i];
    }
    auto report = monitor.process(entry, AuditionTransport::playing);
    CHECK(report.audible);
    CHECK(report.fadeProgress == doctest::Approx(1.0));
    CHECK(std::abs(entry[0].l - live[0].l) < 0.001F);
    CHECK(entry[239].l == doctest::Approx(group->member(0).samples[239].l).epsilon(1e-6));
    for (std::size_t i = 1; i < entry.size(); ++i) {
        CHECK(std::abs(entry[i].l - entry[i - 1].l) < 0.02F);
    }

    REQUIRE(monitor.select_member(1));
    std::array<Stereo, 300> switching{};
    for (std::size_t i = 0; i < switching.size(); ++i) {
        switching[i] = live[300 + i];
    }
    report = monitor.process(switching, AuditionTransport::playing);
    CHECK(report.selectedMember == 1);
    CHECK(report.cursor == 600);
    CHECK(std::abs(switching[0].l - group->member(0).samples[300].l) < 0.001F);
    CHECK(switching[239].l == doctest::Approx(group->member(1).samples[539].l).epsilon(1e-6));
    for (std::size_t i = 1; i < switching.size(); ++i) {
        CHECK(std::abs(switching[i].l - switching[i - 1].l) < 0.02F);
    }

    REQUIRE(monitor.select_original());
    std::array<Stereo, 300> exit{};
    for (std::size_t i = 0; i < exit.size(); ++i) {
        exit[i] = live[600 + i];
    }
    report = monitor.process(exit, AuditionTransport::playing);
    CHECK_FALSE(report.requested);
    CHECK(report.cursor == 900);
    CHECK(std::abs(exit[0].l - group->member(1).samples[600].l) < 0.001F);
    CHECK(exit[239].l == doctest::Approx(live[839].l).epsilon(1e-6));
    CHECK(std::abs(exit[1].l - exit[0].l) < 0.02F);
}

TEST_CASE("replacement and stop reclaim immutable groups only on the control thread") {
    constexpr std::uint32_t rate = 48'000;
    auto oldGroup = build_group(rate, {{std::vector<Stereo>(1024, Stereo{0.2F, -0.2F}), 1.0F}});
    std::weak_ptr<const AuditionGroup> oldWeak = oldGroup;
    auto newGroup = build_group(rate, {{std::vector<Stereo>(1024, Stereo{-0.3F, 0.3F}), 1.0F}});
    std::weak_ptr<const AuditionGroup> newWeak = newGroup;
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(oldGroup, 0, 0, true, 0));
    oldGroup.reset();
    std::array<Stereo, 8> initial{};
    (void)monitor.process(initial, AuditionTransport::playing);
    CHECK_FALSE(oldWeak.expired());

    REQUIRE(monitor.start(newGroup, 0, 0, true, 5));
    newGroup.reset();
    std::array<Stereo, 240> replacement{};
    auto report = monitor.process(replacement, AuditionTransport::playing);
    CHECK(report.requested);
    CHECK(report.cursor == replacement.size());
    CHECK(replacement.back().l == doctest::Approx(-0.3F).epsilon(1e-6));
    CHECK_FALSE(oldWeak.expired()); // callback only queues retirement
    CHECK(monitor.reclaim_retired() >= 1);
    CHECK(oldWeak.expired());
    CHECK_FALSE(newWeak.expired());

    REQUIRE(monitor.stop());
    std::array<Stereo, 240> stopping{};
    report = monitor.process(stopping, AuditionTransport::playing);
    CHECK_FALSE(report.requested);
    CHECK(stopping.back().l == doctest::Approx(0.0F).epsilon(1e-6));
    CHECK(monitor.reclaim_retired() >= 1);
    CHECK(newWeak.expired());
}

TEST_CASE("short one-shot groups retain audible attack with bounded enter and exit fades") {
    constexpr std::uint32_t rate = 48'000;
    for (const std::size_t frames : {std::size_t{1}, std::size_t{4}, std::size_t{128}}) {
        auto group = build_group(rate, {
            {std::vector<Stereo>(frames, Stereo{0.3F, -0.3F}), 1.0F}});
        AuditionMonitor monitor(rate);
        REQUIRE(monitor.start(group, 0, 0, false)); // default 5 ms crossfade
        std::vector<Stereo> output(frames);
        const auto report = monitor.process(output, AuditionTransport::playing);
        const auto audibleFrames = std::count_if(output.begin(), output.end(), [](Stereo sample) {
            return sample.l != 0.0F || sample.r != 0.0F;
        });
        CHECK(audibleFrames > 0);
        CHECK(report.sampleRate == rate);
    }
}

TEST_CASE("rapid stopped transport resets armed cursor and resumes at the chosen frame") {
    constexpr std::uint32_t rate = 48'000;
    auto group = build_group(rate, {{make_tone(1024, rate, 177.0, 0.4F), 1.0F}});
    AuditionMonitor monitor(rate);
    REQUIRE(monitor.start(group, 13)); // repeating group, default fade

    std::array<Stereo, 300> playing{};
    auto report = monitor.process(playing, AuditionTransport::playing);
    REQUIRE(report.cursor == 313);

    std::array<Stereo, 32> stopped{};
    report = monitor.process(stopped, AuditionTransport::stopped);
    CHECK(report.cursor == 13);
    CHECK(report.fadeProgress == doctest::Approx(32.0 / 240.0).epsilon(1e-5));
    CHECK(std::abs(stopped.front().l - playing.back().l) < 0.03F);

    std::array<Stereo, 1> resumed{};
    report = monitor.process(resumed, AuditionTransport::playing);
    CHECK(report.cursor == 14);
    CHECK(std::abs(resumed.front().l - stopped.back().l) < 0.03F);
}
