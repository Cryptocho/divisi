#include <divisi/kit.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <iomanip>
#include <string>

namespace {
using namespace divisi;

void writeU16(std::ofstream& output, std::uint16_t value) {
    output.put(static_cast<char>(value & 0xffU));
    output.put(static_cast<char>((value >> 8U) & 0xffU));
}

void writeU32(std::ofstream& output, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        output.put(static_cast<char>((value >> shift) & 0xffU));
}

struct AudioStats {
    double rms{};
    float peak{};
};

bool writeAuditionWav(const BuiltInDrumKit& kit, const std::filesystem::path& wavPath,
                     const std::filesystem::path& statsPath) {
    constexpr std::uint64_t gapFrames = 6'000;
    std::uint64_t totalFrames = gapFrames * kit.sounds.size();
    for (const BuiltInDrumSound& sound : kit.sounds) totalFrames += sound.pcm.size();
    const std::uint64_t dataBytes64 = totalFrames * 4U;
    if (dataBytes64 > std::numeric_limits<std::uint32_t>::max() - 36U) return false;
    std::filesystem::create_directories(wavPath.parent_path());
    std::ofstream output(wavPath, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write("RIFF", 4);
    writeU32(output, static_cast<std::uint32_t>(36U + dataBytes64));
    output.write("WAVEfmt ", 8);
    writeU32(output, 16);
    writeU16(output, 1);
    writeU16(output, 2);
    writeU32(output, kit.sampleRate);
    writeU32(output, kit.sampleRate * 4U);
    writeU16(output, 4);
    writeU16(output, 16);
    output.write("data", 4);
    writeU32(output, static_cast<std::uint32_t>(dataBytes64));
    const auto writeSample = [&output](float value) {
        const float bounded = std::clamp(value, -1.0F, 0.999969F);
        const auto quantized = static_cast<std::int16_t>(std::lrint(bounded * 32'768.0F));
        writeU16(output, static_cast<std::uint16_t>(quantized));
    };
    std::array<AudioStats, kBuiltInDrumSoundCount> hitStats{};
    double mixSquares = 0.0;
    float mixPeak = 0.0F;
    for (std::size_t soundIndex = 0; soundIndex < kit.sounds.size(); ++soundIndex) {
        const BuiltInDrumSound& sound = kit.sounds[soundIndex];
        const float gain = sound.suggestedSlice().gain;
        double hitSquares = 0.0;
        float hitPeak = 0.0F;
        for (const Stereo sample : sound.pcm) {
            const float left = sample.l * gain;
            const float right = sample.r * gain;
            writeSample(left);
            writeSample(right);
            hitSquares += static_cast<double>(left) * left + static_cast<double>(right) * right;
            hitPeak = std::max(hitPeak, std::max(std::abs(left), std::abs(right)));
            mixSquares += static_cast<double>(left) * left + static_cast<double>(right) * right;
            mixPeak = std::max(mixPeak, std::max(std::abs(left), std::abs(right)));
        }
        for (std::uint64_t i = 0; i < gapFrames; ++i) {
            writeU16(output, 0);
            writeU16(output, 0);
        }
        const double channelsAndFrames = static_cast<double>(sound.pcm.size()) * 2.0;
        hitStats[soundIndex] = {channelsAndFrames > 0.0 ? std::sqrt(hitSquares / channelsAndFrames) : 0.0,
                                hitPeak};
    }
    output.close();
    if (!output) return false;

    std::ofstream stats(statsPath, std::ios::trunc);
    if (!stats) return false;
    stats << std::setprecision(10) << "hit,frames,trim_db,rms_linear,peak_linear,rms_dbfs,peak_dbfs\n";
    for (std::size_t i = 0; i < kit.sounds.size(); ++i) {
        const BuiltInDrumSound& sound = kit.sounds[i];
        const AudioStats metric = hitStats[i];
        const double rmsDb = metric.rms > 0.0 ? 20.0 * std::log10(metric.rms) : -120.0;
        const double peakDb = metric.peak > 0.0F ? 20.0 * std::log10(metric.peak) : -120.0;
        stats << sound.name << ',' << sound.pcm.size() << ',' << sound.suggestedTrimDb << ','
              << metric.rms << ',' << metric.peak << ',' << rmsDb << ',' << peakDb << '\n';
    }
    const double totalSamples = static_cast<double>(totalFrames) * 2.0;
    const double mixRms = totalSamples > 0.0 ? std::sqrt(mixSquares / totalSamples) : 0.0;
    const double mixRmsDb = mixRms > 0.0 ? 20.0 * std::log10(mixRms) : -120.0;
    const double mixPeakDb = mixPeak > 0.0F ? 20.0 * std::log10(mixPeak) : -120.0;
    stats << "8-hit-mix-including-gaps," << totalFrames << ",0," << mixRms << ','
          << mixPeak << ',' << mixRmsDb << ',' << mixPeakDb << '\n';
    return static_cast<bool>(stats);
}
[[nodiscard]] double rmsRange(const BuiltInDrumSound& sound, std::size_t first,
                              std::size_t last) {
    const std::size_t start = std::min(first, sound.pcm.size());
    const std::size_t end = std::clamp(last, start, sound.pcm.size());
    double squares = 0.0;
    for (std::size_t i = start; i < end; ++i)
        squares += static_cast<double>(sound.pcm[i].l) * sound.pcm[i].l +
                   static_cast<double>(sound.pcm[i].r) * sound.pcm[i].r;
    const double count = static_cast<double>(end - start) * 2.0;
    return count > 0.0 ? std::sqrt(squares / count) : 0.0;
}

[[nodiscard]] double crashHighToLowRatio(const BuiltInDrumSound& sound) {
    double lowLeft = 0.0;
    double lowRight = 0.0;
    double lowSquares = 0.0;
    double highSquares = 0.0;
    for (const Stereo sample : sound.pcm) {
        lowLeft += 0.035 * (sample.l - lowLeft);
        lowRight += 0.035 * (sample.r - lowRight);
        lowSquares += lowLeft * lowLeft + lowRight * lowRight;
        const double highLeft = sample.l - lowLeft;
        const double highRight = sample.r - lowRight;
        highSquares += highLeft * highLeft + highRight * highRight;
    }
    return std::sqrt(highSquares / std::max(lowSquares, 1.0e-20));
}

[[nodiscard]] double stereoDiffToMidRatio(const BuiltInDrumSound& sound,
                                           std::size_t first, std::size_t last) {
    const std::size_t start = std::min(first, sound.pcm.size());
    const std::size_t end = std::clamp(last, start, sound.pcm.size());
    double differenceSquares = 0.0;
    double midSquares = 0.0;
    for (std::size_t i = start; i < end; ++i) {
        const double mid = (static_cast<double>(sound.pcm[i].l) + sound.pcm[i].r) * 0.5;
        const double difference = (static_cast<double>(sound.pcm[i].l) - sound.pcm[i].r) * 0.5;
        midSquares += mid * mid;
        differenceSquares += difference * difference;
    }
    return std::sqrt(differenceSquares / std::max(midSquares, 1.0e-20));
}
} // namespace

TEST_CASE("built-in Drop kit generates repeatable editable stereo assets with trim and root hints") {
    const BuiltInDrumKit first = makeBuiltInDropKit(kBuiltInKitDefaultSeed, 48'000);
    const BuiltInDrumKit same = makeBuiltInDropKit(kBuiltInKitDefaultSeed, 48'000);
    const BuiltInDrumKit otherSeed = makeBuiltInDropKit(kBuiltInKitDefaultSeed + 1, 48'000);
    REQUIRE(first.sounds.size() == kBuiltInDrumSoundCount);
    CHECK(first.sampleRate == 48'000);
    CHECK(first.seed == kBuiltInKitDefaultSeed);
    bool otherSeedDiffers = false;
    for (std::size_t soundIndex = 0; soundIndex < first.sounds.size(); ++soundIndex) {
        const BuiltInDrumSound& sound = first.sounds[soundIndex];
        const BuiltInDrumSound& duplicate = same.sounds[soundIndex];
        const BuiltInDrumSound& different = otherSeed.sounds[soundIndex];
        REQUIRE(sound.pcm.size() == duplicate.pcm.size());
        CHECK(sound.name == duplicate.name);
        CHECK(sound.suggestedEndFrame == sound.pcm.size());
        CHECK(sound.sampleData().frames == sound.pcm.size());
        CHECK(sound.sampleData().sampleRate == 48'000);
        CHECK(sound.suggestedSlice().startFrame == 0);
        CHECK(sound.suggestedSlice().endFrame == sound.pcm.size());
        CHECK(sound.suggestedSlice().rootKey == sound.rootKey);
        CHECK(sound.suggestedSlice().gain > 0.0F);
        const DrumPad pad = sound.suggestedPad(static_cast<std::uint16_t>(soundIndex), 2);
        CHECK(pad.midiKey == sound.midiKey);
        CHECK(pad.sliceIndex == soundIndex);
        CHECK(pad.outputIndex == 2);
        CHECK(pad.oneShot);
        float peak = 0.0F;
        float stereoDifference = 0.0F;
        for (std::size_t frame = 0; frame < sound.pcm.size(); ++frame) {
            const Stereo sample = sound.pcm[frame];
            CHECK(std::isfinite(sample.l));
            CHECK(std::isfinite(sample.r));
            peak = std::max(peak, std::max(std::abs(sample.l), std::abs(sample.r)));
            stereoDifference = std::max(stereoDifference, std::abs(sample.l - sample.r));
            CHECK(sample.l == duplicate.pcm[frame].l);
            CHECK(sample.r == duplicate.pcm[frame].r);
            if (sample.l != different.pcm[frame].l || sample.r != different.pcm[frame].r)
                otherSeedDiffers = true;
        }
        CHECK(std::abs(sound.pcm.back().l) < 1.0e-7F);
        CHECK(std::abs(sound.pcm.back().r) < 1.0e-7F);
        CHECK(std::abs(sound.pcm[sound.pcm.size() - 2].l) < 0.002F);
        CHECK(std::abs(sound.pcm[sound.pcm.size() - 2].r) < 0.002F);
        CHECK(peak > 0.80F);
        CHECK(peak <= 0.82001F);
        CHECK(stereoDifference > 1.0e-5F);
        CHECK(sound.suggestedTrimDb < 0.0);
    }
    CHECK(otherSeedDiffers);

    const BuiltInDrumSound& closed = first.sound(BuiltInDrumSoundId::closedHat);
    const BuiltInDrumSound& open = first.sound(BuiltInDrumSoundId::openHat);
    CHECK(closed.chokeGroup != 0);
    CHECK(closed.chokeGroup == open.chokeGroup);
    CHECK(open.suggestedEndFrame > closed.suggestedEndFrame);
    const double closedLate = rmsRange(closed, 4'800, 6'240);
    const double openLate = rmsRange(open, 4'800, 6'240);
    CHECK(openLate > closedLate * 8.0);
    const BuiltInDrumSound& crash = first.sound(BuiltInDrumSoundId::crash);
    CHECK(crashHighToLowRatio(crash) > 2.5);
    CHECK(stereoDiffToMidRatio(crash, 31'200, 55'200) > 0.10);
    CHECK(rmsRange(crash, 0, 2'400) > rmsRange(crash, 38'400, 57'600));
    CHECK(first.sound(BuiltInDrumSoundId::kick).rootKey == 36);
    CHECK(first.sound(BuiltInDrumSoundId::crash).pcm.size() > 48'000);

    const BuiltInDrumKit resampledAssets = makeBuiltInDropKit(123, 44'100);
    CHECK(resampledAssets.sampleRate == 44'100);
    CHECK(resampledAssets.sound(BuiltInDrumSoundId::kick).sampleData().sampleRate == 44'100);
    CHECK(resampledAssets.sound(BuiltInDrumSoundId::kick).suggestedEndFrame ==
          resampledAssets.sound(BuiltInDrumSoundId::kick).pcm.size());
    CHECK(makeBuiltInDropKit(1, 0).sound(BuiltInDrumSoundId::kick).pcm.empty());
}

TEST_CASE("built-in kit writes an eight-hit PCM audition with auditable RMS and peak stats") {
    const BuiltInDrumKit kit = makeBuiltInDropKit();
    const std::filesystem::path auditionPath{"build/Sampler/drop-kit-audition.wav"};
    const std::filesystem::path statsPath{"build/Sampler/drop-kit-audition-stats.csv"};
    REQUIRE(writeAuditionWav(kit, auditionPath, statsPath));
    CHECK(std::filesystem::exists(auditionPath));
    CHECK(std::filesystem::file_size(auditionPath) > 44U);
    std::uint64_t expectedFrames = 6'000U * kBuiltInDrumSoundCount;
    for (const BuiltInDrumSound& sound : kit.sounds) expectedFrames += sound.pcm.size();
    CHECK(std::filesystem::file_size(auditionPath) == 44U + expectedFrames * 4U);
    std::ifstream input(auditionPath, std::ios::binary);
    std::array<char, 12> header{};
    input.read(header.data(), static_cast<std::streamsize>(header.size()));
    CHECK(std::string(header.data(), 4) == "RIFF");
    CHECK(std::string(header.data() + 8, 4) == "WAVE");
    std::ifstream stats(statsPath);
    REQUIRE(stats.good());
    std::string metrics;
    std::string row;
    while (std::getline(stats, row)) metrics += row + '\n';
    CHECK(metrics.find("rms_linear,peak_linear") != std::string::npos);
    CHECK(metrics.find("wide-metal-crash") != std::string::npos);
    CHECK(metrics.find("8-hit-mix-including-gaps") != std::string::npos);
}
