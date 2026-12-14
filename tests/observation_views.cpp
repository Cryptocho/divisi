#include <divisi/observation_views.hpp>
#include <divisi/catalog.hpp>

#include <cairo/cairo.h>
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

#include <utility>
namespace {
using namespace divisi;

Project score() {
    Project p;
    p.id = "view-test";
    p.name = "冬夜 · 岸边的回声";
    p.revisionId = "rev-25";
    p.tempoMap = {{{0}, 120, {}}, {{2}, 60, {}}};
    Track master;
    master.id = "out";
    master.name = "主混音";
    master.order = 3;
    master.kind = TrackKind::master;
    Track lead;
    lead.id = "lead";
    lead.name = "远处的弦乐与长笛";
    lead.outputId = master.id;
    lead.deviceIds = {"voice", "space"};
    lead.faderDb = -6;
    lead.pan = .4;
    Track aux;
    aux.id = "aux";
    aux.name = "环境声与空间反射";
    aux.kind = TrackKind::bus;
    aux.order = 2;
    aux.deviceIds = {"room"};
    aux.outputId = master.id;
    aux.faderDb = -12;
    aux.pan = -.3;
    lead.sends = {{"leadSend", aux.id, .3, false, {}}};
    p.tracks = {master, lead, aux};
    Device synth;
    synth.id = "voice";
    synth.kind = "synth";
    synth.parameters = {{"level", .5}, {"sustain", .8}};
    Device fx;
    fx.id = "space";
    fx.kind = "reverb";
    fx.parameters = {{"wet", .3}};
    p.devices = {synth, fx};
    fx.id = "room";
    p.devices.push_back(fx);
    Pattern pattern;
    pattern.id = "motif";
    pattern.name = "涟漪";
    pattern.loopDuration = {2};
    for (int i = 0; i < 8; ++i) {
        Note n;
        n.id = "n" + std::to_string(i);
        n.pitch = 60 + (i * 7) % 12;
        n.start = {i, 4};
        n.length = {1, 4};
        n.velocity = 1. - i * .06;
        pattern.notes.push_back(n);
    }
    p.patterns.push_back(pattern);
    Clip clip;
    clip.id = "clip";
    clip.trackId = lead.id;
    clip.patternId = pattern.id;
    clip.loop = true;
    clip.transpose = 2;
    clip.length = {4};
    p.clips.push_back(clip);
    p.automation = {
        {"gain", {"voice", "level"}, {{{0}, 0, {}}, {{2}, 2, {}}, {{3}, .4, {}}}, "cubic", {}},
        {"hold", {"voice", "sustain"}, {{{0}, .2, {}}, {{1}, .8, {}}, {{3}, .45, {}}}, "step", {}},
        {"linear", {"voice", "stereo_width"}, {{{0}, 1, {}}, {{2}, 0, {}}, {{4}, 1, {}}}, "linear", {}}};
    return p;
}

cairo_status_t readPng(void* context, unsigned char* output, unsigned size) {
    auto& span = *static_cast<std::span<const std::uint8_t>*>(context);
    if (size > span.size()) return CAIRO_STATUS_READ_ERROR;
    std::memcpy(output, span.data(), size);
    span = span.subspan(size);
    return CAIRO_STATUS_SUCCESS;
}

struct Pixels {
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface{nullptr, cairo_surface_destroy};
    explicit Pixels(const views::Image& image, const views::Request& request) {
        std::span<const std::uint8_t> bytes(image.png);
        surface.reset(cairo_image_surface_create_from_png_stream(readPng, &bytes));
        REQUIRE(cairo_surface_status(surface.get()) == CAIRO_STATUS_SUCCESS);
        CHECK(cairo_image_surface_get_width(surface.get()) == int(request.width));
        CHECK(cairo_image_surface_get_height(surface.get()) == int(request.height));
        cairo_surface_flush(surface.get());
    }
    std::uint32_t at(int x, int y) const {
        if (x < 0 || y < 0 || x >= cairo_image_surface_get_width(surface.get()) ||
            y >= cairo_image_surface_get_height(surface.get())) throw std::out_of_range("pixel");
        const auto* row = cairo_image_surface_get_data(surface.get()) + y * cairo_image_surface_get_stride(surface.get());
        return reinterpret_cast<const std::uint32_t*>(row)[x] & 0xffffffU;
    }
};

double xFor(const views::Image& im, std::uint64_t frame) {
    const auto& t = im.coordinateTransform;
    return t.at("x_origin").get<double>() + (frame - t.at("frame_start").get<std::uint64_t>()) *
        t.at("pixels_per_frame").get<double>();
}

TEST_CASE("Observation views use exact absolute impulse and stereo coordinates") {
    auto p = score();
    std::vector<Stereo> pcm(48000);
    constexpr std::size_t sample = 23147;
    pcm[sample] = {.75f, -.5f};
    auto a = analysis::analyze({pcm, 48000});
    REQUIRE(a);
    views::Request r{.view = "waveform", .startFrame = 24000, .endFrame = 72000,
                     .signal = "voice", .pcm = pcm, .analysis = &*a};
    for (const auto w : {1280U, 1920U, 320U}) {
        r.width = w;
        r.height = std::max(200U, w * 9 / 16);
        auto image = views::render(p, r);
        REQUIRE(image);
        const Pixels pixels(*image, r);
        const auto& t = image->coordinateTransform;
        CHECK(t.at("frame_end") == 72000);
        CHECK(t.at("signal") == "voice");
        const int x = int(xFor(*image, r.startFrame + sample));
        const auto& lane = t.at("lanes").at(0);
        CHECK(lane.at("peak_frame") == r.startFrame + sample);
        const int y = int(lane.at("y_origin").get<double>() + .4 * lane.at("pixels_per_fs").get<double>());
        CHECK(pixels.at(x, y) == 0x78d8c5);
        CHECK(pixels.at(x - 1, y) != 0x78d8c5);
        CHECK(pixels.at(x + 1, y) != 0x78d8c5);
    }
    r.view = "phase";
    auto plot = views::render(p, r);
    REQUIRE(plot);
    const Pixels pixels(*plot, r);
    const auto& phase = plot->coordinateTransform.at("phase");
    CHECK(phase.at("max_power_frame") == r.startFrame + sample);
    const auto& origin = phase.at("origin");
    const auto& scale = phase.at("pixels_per_fs");
    const int px = int(std::round(origin.at(0).get<double>() + .75 * scale.at(0).get<double>()));
    const int py = int(std::round(origin.at(1).get<double>() - .5 * scale.at(1).get<double>()));
    CHECK(pixels.at(px, py) == 0x78d8c5);
}

TEST_CASE("Observation views share calibrated STFT axes and distinguish retained windows from silence") {
    auto p = score();
    std::vector<Stereo> pcm(48000);
    for (int i = 12000; i < 24000; ++i) pcm[i].l = std::sin(i * 2 * std::numbers::pi * 1000 / 48000);
    auto a = analysis::analyze({pcm, 48000});
    REQUIRE(a);
    views::Request r{.view = "spectrum", .startFrame = 96000, .endFrame = 144000, .pcm = pcm, .analysis = &*a};
    auto spec = views::render(p, r);
    REQUIRE(spec);
    const Pixels pixels(*spec, r);
    const auto& t = spec->coordinateTransform;
    CHECK(t.at("stft").at("fft_size") == 2048);
    CHECK(t.at("stft").at("hop_size") == 512);
    CHECK(t.at("stft").at("color_dbfs").at(0) == -96);
    const auto& axis = t.at("frequency");
    const int y = int(axis.at("y_origin").get<double>() + std::log2(1000. / axis.at("min").get<double>()) *
                      axis.at("pixels_per_octave").get<double>());
    const auto tone = pixels.at(int(xFor(*spec, 114000)), y);
    const auto silence = pixels.at(int(xFor(*spec, 132000)), y);
    CHECK((tone >> 16) > (silence >> 16) + 80);
    r.view = "spectrogram";
    auto alias = views::render(p, r);
    REQUIRE(alias);
    CHECK(alias->png == spec->png);
    r.view = "waveform";
    auto wave = views::render(p, r);
    REQUIRE(wave);
    CHECK(xFor(*wave, 114000) == xFor(*spec, 114000));
    r.view = "spectrum";
    a->spectrum.frames.resize(1);
    const auto sparse = views::render(p, r);
    REQUIRE(sparse);
    CHECK(sparse->coordinateTransform.at("stft").at("unmeasured_columns") > 0);
    a->spectrum.frames.front().leftPower.clear();
    CHECK_FALSE(views::render(p, r));
}

TEST_CASE("Observation spectrum view accepts 8192 STFT frames and rejects the next frame explicitly") {
    const Project project = score();
    constexpr std::uint32_t fftSize = 16;
    constexpr std::uint32_t hopSize = 8;
    std::vector<Stereo> pcm(65'544);
    analysis::Analysis analysis;
    analysis.sampleRate = 48'000;
    analysis.frameCount = pcm.size();
    analysis.spectrum.fftSize = fftSize;
    analysis.spectrum.hopSize = hopSize;
    for (std::uint32_t bin = 0; bin <= fftSize / 2; ++bin) {
        analysis.spectrum.frequenciesHz.push_back(
            static_cast<double>(bin) * analysis.sampleRate / fftSize);
    }
    for (std::uint64_t index = 0; index < views::maximumSpectrumFrames; ++index) {
        analysis::SpectrumFrame frame;
        frame.centerFrame = index * hopSize;
        frame.leftPower.resize(fftSize / 2 + 1);
        frame.rightPower.resize(fftSize / 2 + 1);
        analysis.spectrum.frames.push_back(std::move(frame));
    }
    views::Request request{.view = "spectrum", .width = 320, .height = 200,
        .sampleRate = analysis.sampleRate, .endFrame = pcm.size(), .signal = "master",
        .channel = "stereo", .pcm = pcm, .analysis = &analysis};
    const auto atLimit = views::render(project, request);
    REQUIRE(atLimit);
    CHECK(atLimit->coordinateTransform.at("stft").at("retained") == views::maximumSpectrumFrames);

    analysis::SpectrumFrame overflow;
    overflow.centerFrame = views::maximumSpectrumFrames * hopSize;
    overflow.leftPower.resize(fftSize / 2 + 1);
    overflow.rightPower.resize(fftSize / 2 + 1);
    analysis.spectrum.frames.push_back(std::move(overflow));
    const auto overLimit = views::render(project, request);
    REQUIRE_FALSE(overLimit);
    CHECK(overLimit.error().code == analysis::Error::Code::resource_limit);
}

TEST_CASE("Observation score views use compiled loops tempo changes and clipped cubic interpolation") {
    const auto p = score();
    std::string error;
    const auto engine = Engine::compile(p, {}, {}, &error);
    INFO(error);
    REQUIRE(engine);
    views::Request r{.view = "piano_roll", .startFrame = 6000, .endFrame = 96000, .engine = engine.get()};
    const auto piano = views::render(p, r);
    REQUIRE(piano);
    REQUIRE(piano->hotspots.size() == 11);
    CHECK(piano->hotspots.at(0).at("note_id") == "n1");
    CHECK(piano->hotspots.at(7).at("note_id") == "n0");
    CHECK(piano->hotspots.at(7).at("pitch") == 62);
    CHECK(piano->hotspots.at(7).at("x").get<double>() == doctest::Approx(xFor(*piano, 48000)));
    CHECK(piano->hotspots.at(8).at("x").get<double>() == doctest::Approx(xFor(*piano, 60000)));
    r.view = "automation";
    const auto curves = views::render(p, r);
    REQUIRE(curves);
    const Pixels pixels(*curves, r);
    const auto& lanes = curves->coordinateTransform.at("lanes");
    REQUIRE(lanes.size() == 3);
    const int x = int(xFor(*curves, 12000));
    const std::array<double, 3> expected{2 * .15625, .2, .75};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& lane = lanes.at(i);
        const int y = int(lane.at("y_origin").get<double>() + expected[i] * lane.at("pixels_per_unit").get<double>());
        CHECK(((pixels.at(x, y) >> 8) & 255) > 140);
    }
    CHECK(engine->frame_position() == 0);
    r.startFrame = 96000;
    r.endFrame = 192000;
    r.view = "piano_roll";
    const auto tail = views::render(p, r);
    REQUIRE(tail);
    CHECK(tail->hotspots.size() == 4);
}

TEST_CASE("Observation automation returns to project or catalog base after the final frame") {
    const auto project = score();
    const auto engine = Engine::compile(project);
    REQUIRE(engine);
    // Leave the engine on the first automated value, different from both
    // the base and the last point. The image must not query that live value.
    float l{}, r{};
    REQUIRE(engine->render(&l, &r, 1));
    views::Request req{.view = "automation", .startFrame = 144001, .endFrame = 150000, .engine = engine.get()};
    const auto after = views::render(project, req);
    REQUIRE(after);
    const Pixels pixels(*after, req);
    const auto& lanes = after->coordinateTransform.at("lanes");
    const auto* width = catalog_parameter("synth", "stereo_width");
    REQUIRE(width);
    const std::array<double, 3> bases{.5, .8, width->defaultValue};
    for (std::size_t i = 0; i < bases.size(); ++i) {
        const auto& lane = lanes.at(i);
        CHECK(lane.at("base_value").get<double>() == bases[i]);
        CHECK(lane.at("coverage_frames").is_null());
        const auto y = lane.at("y_origin").get<double>() + bases[i] * lane.at("pixels_per_unit").get<double>();
        CHECK(pixels.at(int(xFor(*after, req.startFrame)) + 2, int(y)) == 0xc0afff);
    }
    req.startFrame = 95999;
    req.endFrame = 96002;
    const auto seam = views::render(project, req);
    REQUIRE(seam);
    const Pixels seamPixels(*seam, req);
    const auto& step = seam->coordinateTransform.at("lanes").at(1);
    CHECK(step.at("coverage_frames").at(0) == 95999);
    CHECK(step.at("coverage_frames").at(1) == 96001);
    const auto y = [&](double value) {
        return int(step.at("y_origin").get<double>() + value * step.at("pixels_per_unit").get<double>());
    };
    CHECK(seamPixels.at(int(xFor(*seam, 95999)) + 40, y(.8)) == 0x78d8c5);
    CHECK(seamPixels.at(int(xFor(*seam, 96000)) + 40, y(.45)) == 0x78d8c5);
    CHECK(seamPixels.at(int(xFor(*seam, 96001)) + 2, y(.8)) == 0xc0afff);
    CHECK(engine->frame_position() == 1);
}

TEST_CASE("Observation automation covers only one frame for a lone point and rejects unsorted times") {
    auto project = score();
    project.automation.resize(1);
    project.automation.front().points = {{{2}, 1.75, {}}};
    const auto engine = Engine::compile(project);
    REQUIRE(engine);
    views::Request req{.view = "automation", .startFrame = 47999, .endFrame = 48002, .engine = engine.get()};
    const auto image = views::render(project, req);
    REQUIRE(image);
    const auto& lane = image->coordinateTransform.at("lanes").at(0);
    CHECK(lane.at("coverage_frames").at(0) == 48000);
    CHECK(lane.at("coverage_frames").at(1) == 48001);
    const Pixels pixels(*image, req);
    const auto y = [&](double value) {
        return int(lane.at("y_origin").get<double>() + value * lane.at("pixels_per_unit").get<double>());
    };
    CHECK(pixels.at(int(xFor(*image, 47999)) + 2, y(.5)) == 0xc0afff);
    CHECK(pixels.at(int(xFor(*image, 48000)) + 40, y(1.75)) == 0x78d8c5);
    CHECK(pixels.at(int(xFor(*image, 48001)) + 2, y(.5)) == 0xc0afff);
    project.automation.front().points.push_back({{1}, 0, {}});
    CHECK_FALSE(validate(project).ok());
    auto invalid = views::render(project, req);
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error().code == analysis::Error::Code::invalid_argument);
}

TEST_CASE("Observation views cap hotspot metadata without discarding dense visible notes") {
    auto project = score();
    project.clips.front().length = {30};
    auto engine = Engine::compile(project);
    REQUIRE(engine);
    auto result = views::render(project, {.view = "piano_roll", .endFrame = 30 * 48000, .engine = engine.get()});
    REQUIRE(result);
    CHECK(result->coordinateTransform.at("note_count") == 120);
    CHECK(result->coordinateTransform.at("hotspots_truncated") == true);
    CHECK(result->hotspots.size() == 96);
    CHECK(result->hotspots.dump().size() < 32 * 1024);
}

TEST_CASE("Observation settings views report nominal IDs and cap dense tracks") {
    auto p = score();
    views::Request r{.view = "device_chain", .endFrame = 48000};
    const auto chain = views::render(p, r);
    REQUIRE(chain);
    CHECK(chain->hotspots.at(0).at("track_id") == "lead");
    CHECK(chain->hotspots.at(1).at("device_id") == "voice");
    CHECK(chain->hotspots.at(2).at("device_id") == "space");
    r.view = "mixer";
    const auto mix = views::render(p, r);
    REQUIRE(mix);
    CHECK(mix->coordinateTransform.at("x_role") == "window_ruler_only");
    CHECK(mix->coordinateTransform.at("fader").at("unit") == "dB");
    CHECK(mix->hotspots.size() == 3);
    p.tracks.resize(120);
    p.tracks.at(1).name.assign(10000, 'A');
    r.width = 320;
    r.height = 200;
    const auto small = views::render(p, r);
    REQUIRE(small);
    CHECK(small->hotspots.size() < p.tracks.size());
    CHECK(small->coordinateTransform.at("total_tracks") == 120);
}

TEST_CASE("Observation views reject mismatched requests and cancellation without a fallback") {
    const Project p;
    views::Request r{.view = "unknown", .endFrame = 48000};
    CHECK_FALSE(views::render(p, r));
    for (const auto* view : {"piano_roll", "automation", "phase", "spectrum", "waveform"}) {
        r.view = view;
        CHECK_FALSE(views::render(p, r));
    }
    std::array<Stereo, 1> pcm{};
    auto a = analysis::analyze({pcm, 48000});
    REQUIRE(a);
    r.pcm = pcm;
    r.analysis = &*a;
    CHECK_FALSE(views::render(p, r));
    r.endFrame = 1;
    CHECK(views::render(p, r));
    r.sampleRate = 44100;
    CHECK_FALSE(views::render(p, r));
    r.sampleRate = 48000;
    pcm[0].l = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(views::render(p, r));
    r.view = "mixer";
    r.width = r.height = 4096;
    CHECK_FALSE(views::render(p, r));
    r.width = 1280;
    r.height = 720;
    r.startFrame = r.endFrame;
    CHECK_FALSE(views::render(p, r));
    r.startFrame = 0;
    std::stop_source stop;
    stop.request_stop();
    r.stopToken = stop.get_token();
    auto result = views::render(p, r);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == analysis::Error::Code::cancelled);
}
} // namespace
