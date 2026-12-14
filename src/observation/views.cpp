#include <divisi/observation_views.hpp>

#include <divisi/catalog.hpp>
#include <divisi/timeline_clock.hpp>

#include <cairo/cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>

namespace divisi::views {
namespace {
using Json = nlohmann::json;
using Color = std::uint32_t;
using Error = analysis::Error;
constexpr Color paper = 0x191c21, panel = 0x20252b, grid = 0x343c44, rule = 0x55616b;
constexpr Color ink = 0xf4f0e6, secondary = 0xb3bec6, amber = 0xffbe62;
constexpr Color mint = 0x78d8c5, lilac = 0xc0afff, overload = 0xff8377;
constexpr std::size_t maxPng = 32 * 1024 * 1024;
constexpr std::size_t maxHotspots = 96;

void require(bool ok, const char* message) {
    if (!ok) throw Error{Error::Code::invalid_argument, message};
}

void limit(bool ok) {
    if (!ok) throw Error{Error::Code::resource_limit, "observation view exceeds resource limits"};
}

void checkStop(const Request& r) {
    if (r.stopToken.stop_requested()) throw Error{Error::Code::cancelled, "view cancelled"};
}

// Never split or shorten identities returned to clients. Display names, by
// contrast, may be long, and need not be handed to the shaper in their entirety.
std::string id(std::string_view value) {
    limit(value.size() <= 192);
    require(value.empty() || g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr),
            "invalid UTF-8 identifier");
    return std::string(value);
}

std::string label(std::string_view value) {
    if (value.empty()) return {};
    const char* end{};
    const auto prefix = value.substr(0, 384);
    g_utf8_validate(prefix.data(), static_cast<gssize>(prefix.size()), &end);
    std::string result(prefix.substr(0, static_cast<std::size_t>(end - &prefix.front())));
    if (result.size() < value.size()) result += "…";
    return result;
}

struct Box {
    double x, y, w, h;
};

struct Stream {
    const Request& request;
    std::vector<std::uint8_t>& bytes;
};

cairo_status_t appendPng(void* context, const unsigned char* data, unsigned int size) noexcept {
    auto& stream = *static_cast<Stream*>(context);
    if (stream.request.stopToken.stop_requested() || size > maxPng - stream.bytes.size())
        return CAIRO_STATUS_WRITE_ERROR;
    try {
        stream.bytes.insert(stream.bytes.end(), data, data + size);
    } catch (...) {
        return CAIRO_STATUS_NO_MEMORY;
    }
    return CAIRO_STATUS_SUCCESS;
}

// Coordinates are physical pixels throughout. The inner x range and ruler are
// independent of the view, labels, extrema, revision, and amount of visible data.
class Page {
public:
    const Request& r;
    const TimelineClock& clock;
    const double s, margin, left, right, top, bottom, width, height, pixelsPerFrame;
    Image image;
    Json& axes = image.coordinateTransform;
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface;
    std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr;
    std::unique_ptr<PangoLayout, decltype(&g_object_unref)> layout;
    std::unique_ptr<PangoFontDescription, decltype(&pango_font_description_free)> font;

    Page(const Request& request, const TimelineClock& timeline)
        : r(request), clock(timeline), s(std::clamp(std::min(r.width / 1280.0, r.height / 720.0), .75, 2.25)),
          margin(std::round(28 * s)), left(std::round(94 * s)), right(r.width - margin),
          top(std::round((r.height < 320 ? 95 : 114) * s)), bottom(r.height - std::round(56 * s)),
          width(right - left), height(bottom - top), pixelsPerFrame(width / (r.endFrame - r.startFrame)),
          surface(cairo_image_surface_create(CAIRO_FORMAT_RGB24, static_cast<int>(r.width),
                                            static_cast<int>(r.height)), cairo_surface_destroy),
          cr(cairo_create(surface.get()), cairo_destroy), layout(pango_cairo_create_layout(cr.get()), g_object_unref),
          font(pango_font_description_new(), pango_font_description_free) {
        if (cairo_status(cr.get()) != CAIRO_STATUS_SUCCESS || !layout || !font)
            throw std::runtime_error("offscreen surface unavailable");
        pango_font_description_set_family(font.get(), "Noto Sans, Noto Sans CJK SC, Sans");
        pango_layout_set_single_paragraph_mode(layout.get(), true);
        pango_layout_set_ellipsize(layout.get(), PANGO_ELLIPSIZE_END);
        pango_layout_set_auto_dir(layout.get(), false);
        axes = {{"view", r.view}, {"space", "frames"}, {"unit", "px"}, {"origin", "top_left"},
                {"frame_start", r.startFrame}, {"frame_end", r.endFrame}, {"sample_rate", r.sampleRate},
                {"x_origin", left}, {"pixels_per_frame", pixelsPerFrame},
                {"plot", {left, top, width, height}}, {"hotspots_truncated", false}};
        fill({0, 0, double(r.width), double(r.height)}, paper);
    }

    double x(std::uint64_t frame) const { return left + (frame - r.startFrame) * pixelsPerFrame; }

    void color(Color rgb, double alpha = 1) {
        cairo_set_source_rgba(cr.get(), ((rgb >> 16) & 255) / 255., ((rgb >> 8) & 255) / 255.,
                              (rgb & 255) / 255., alpha);
    }

    void fill(Box b, Color rgb, double alpha = 1) {
        if (b.w <= 0 || b.h <= 0) return;
        color(rgb, alpha);
        cairo_rectangle(cr.get(), b.x, b.y, b.w, b.h);
        cairo_fill(cr.get());
    }

    void line(double x0, double y0, double x1, double y1, Color rgb, double weight = 1) {
        color(rgb);
        cairo_set_line_width(cr.get(), weight * s);
        cairo_move_to(cr.get(), x0, y0);
        cairo_line_to(cr.get(), x1, y1);
        cairo_stroke(cr.get());
    }

    void dot(double x0, double y0, Color rgb, double radius) {
        color(rgb);
        cairo_arc(cr.get(), x0, y0, radius * s, 0, 2 * std::numbers::pi);
        cairo_fill(cr.get());
    }

    void text(std::string_view value, double x0, double middle, double w, double size = 15,
              Color rgb = secondary, PangoAlignment align = PANGO_ALIGN_LEFT, bool bold = false) {
        if (w < 1 || value.empty()) return;
        const auto str = label(value);
        pango_font_description_set_absolute_size(font.get(), size * s * PANGO_SCALE);
        pango_font_description_set_weight(font.get(), bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
        pango_layout_set_font_description(layout.get(), font.get());
        pango_layout_set_width(layout.get(), static_cast<int>(w * PANGO_SCALE));
        pango_layout_set_alignment(layout.get(), align);
        pango_layout_set_text(layout.get(), str.c_str(), static_cast<int>(str.size()));
        int h{};
        pango_layout_get_pixel_size(layout.get(), nullptr, &h);
        color(rgb);
        cairo_move_to(cr.get(), x0, std::round(middle - h / 2.));
        pango_cairo_show_layout(cr.get(), layout.get());
        cairo_new_path(cr.get()); // A following arc must not connect to this label.
    }

    void hotspot(Box b, Json details) {
        if (image.hotspots.size() >= maxHotspots) {
            axes["hotspots_truncated"] = true;
            return;
        }
        details["x"] = b.x;
        details["y"] = b.y;
        details["width"] = b.w;
        details["height"] = b.h;
        image.hotspots.push_back(std::move(details));
    }

    void header(const Project& project, std::string_view title, std::string_view subtitle,
                bool timePlot = true) {
        const bool small = r.height < 320;
        const auto center = (small ? 24 : 34) * s;
        const auto wide = r.width / s > 720;
        fill({margin, center - 12 * s, 4 * s, 24 * s}, amber);
        text(title, margin + 15 * s, center, (wide ? 245 : 132) * s, wide ? 25 : 19,
             ink, PANGO_ALIGN_LEFT, true);
        const double meta = wide ? std::min(360 * s, r.width * .42) : right - margin - 150 * s;
        if (wide) {
            const auto revision = project.revisionId.empty() ? "" : "   /   " + label(project.revisionId);
            text(label(project.name) + revision, margin + 220 * s, center, right - margin - 240 * s - meta);
        }
        text(std::format("{} Hz   ·   [{}, {})", r.sampleRate, r.startFrame, r.endFrame),
             right - meta, center, meta, 14, secondary, PANGO_ALIGN_RIGHT);
        text(subtitle, margin, (small ? 50 : 66) * s, right - margin, small ? 13 : 16, secondary);
        axes["x_role"] = timePlot ? "time" : "window_ruler_only";
        fill({left, top, width, height}, panel);
        ruler(timePlot);
    }

    void ruler(bool extend) {
        const auto count = r.endFrame - r.startFrame;
        const bool frames = count < r.sampleRate / 100;
        const int ticks = static_cast<int>(std::min<std::uint64_t>(count,
            std::clamp(static_cast<int>(width / (132 * s)), 2, 16)));
        text(frames ? "帧 · 小节:拍" : "秒 · 小节:拍", 0, top - 17 * s,
             left - 17 * s, 14, amber, PANGO_ALIGN_RIGHT);
        axes["time_labels"] = Json::array();
        for (int i = 0; i <= ticks; ++i) {
            const auto frame = r.startFrame + count * i / ticks;
            const auto px = x(frame);
            const auto w = width / ticks * (i == 0 || i == ticks ? .55 : .86);
            const auto time = clock.at_frame(frame);
            const auto position = clock.bar_at_qn(time.qn);
            const auto musical = position.fraction > 0.0005L
                ? std::format("{}:{}+{:.2}", position.bar, position.beat,
                              static_cast<double>(position.fraction))
                : std::format("{}:{}", position.bar, position.beat);
            const auto timeText = frames ? std::to_string(frame - r.startFrame)
                                         : std::format("{:.4f}", double(frame) / r.sampleRate);
            const auto str = std::format("{} · {}", timeText, musical);
            axes["time_labels"].push_back({
                {"frame", frame}, {"seconds", static_cast<double>(frame) / r.sampleRate},
                {"qn", static_cast<double>(time.qn)}, {"bar", position.bar},
                {"beat", position.beat}, {"fraction", static_cast<double>(position.fraction)},
                {"numerator", position.numerator}, {"denominator", position.denominator},
                {"bpm", time.bpm}});
            const auto pos = i == 0 ? px : i == ticks ? px - w : px - w / 2;
            text(str, pos, top - 17 * s, w, 14, secondary,
                 i == 0 ? PANGO_ALIGN_LEFT : i == ticks ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_CENTER);
            if (extend && i < ticks) fill({std::floor(px), top, 1, height}, grid);
            fill({std::min(std::floor(px), right - 1), top - 5 * s, 1, 5 * s}, rule);
        }
    }

    void footer(std::string_view summary) {
        fill({margin, bottom + 11 * s, right - margin, 1}, grid);
        text(summary, margin, bottom + 32 * s, right - margin, 15, ink);
    }

    Image finish() {
        checkStop(r);
        if (cairo_status(cr.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error("drawing failed");
        Stream stream{r, image.png};
        const auto status = cairo_surface_write_to_png_stream(surface.get(), appendPng, &stream);
        checkStop(r);
        limit(status != CAIRO_STATUS_WRITE_ERROR && status != CAIRO_STATUS_NO_MEMORY);
        if (status != CAIRO_STATUS_SUCCESS) throw std::runtime_error("PNG encoding failed");
        return std::move(image);
    }
};

std::string source(const Request& r) {
    return std::format("实测    {}   /   {}", id(r.signal), id(r.channel));
}

void waveform(Page& p, const Project& project) {
    const auto& r = p.r;
    p.header(project, "波形", source(r) + "     ·     样本幅度  ±1 FS");
    const auto& a = *r.analysis;
    const int columns = static_cast<int>(p.width);
    const auto scale = p.height * .205;
    p.axes["aggregation"] = "min_max_per_pixel";
    p.axes["lanes"] = Json::array();
    for (int side = 0; side < 2; ++side) {
        const double mid = p.top + p.height * (side ? .75 : .25);
        const Color color = side ? lilac : mint;
        const auto* name = side ? "R" : "L";
        p.axes["lanes"].push_back({{"channel", name}, {"y_origin", mid},
                                    {"pixels_per_fs", -scale}, {"range", {-1, 1}}});
        p.text(name, 0, mid, p.left - 16 * p.s, 20, color, PANGO_ALIGN_RIGHT, true);
        for (int k : {-1, 0, 1}) {
            const auto y = mid - k * scale;
            p.fill({p.left, std::floor(y), p.width, 1}, k == 0 ? rule : grid);
            if (k && p.height > 154 * p.s)
                p.text(k > 0 ? "+1" : "−1", 0, y, p.left - 16 * p.s, 13, secondary, PANGO_ALIGN_RIGHT);
        }
        // A sample belongs to floor(offset * columns / count). Ceil the
        // inverse edges, so a one-frame transient is never lost or shifted.
        const auto edge = [&](int col) { return (col * r.pcm.size() + columns - 1) / columns; };
        float peak{};
        std::uint64_t peakFrame{};
        for (int col = 0; col < columns; ++col) {
            checkStop(r);
            const bool zoomed = r.pcm.size() < static_cast<std::size_t>(columns);
            const auto begin = zoomed ? ((col + 1) * r.pcm.size() - 1) / columns : edge(col);
            const auto end = zoomed ? begin + 1 : edge(col + 1);
            float lo = 1, hi = -1;
            for (auto index = begin; index < end; ++index) {
                const float v = side ? r.pcm[index].r : r.pcm[index].l;
                require(std::isfinite(v), "non-finite PCM");
                if (std::abs(v) > peak) {
                    peak = std::abs(v);
                    peakFrame = r.startFrame + index;
                }
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            const auto y = mid - scale * std::clamp(hi, -1.f, 1.f);
            const auto base = mid - scale * std::clamp(lo, -1.f, 1.f);
            p.fill({p.left + col, y - .5, 1, std::max(1., base - y + 1.)},
                   lo < -1 || hi > 1 ? overload : color);
        }
        if (peak > 0) p.axes["lanes"].back()["peak_frame"] = peakFrame;
    }
    p.fill({p.left, std::floor(p.top + p.height / 2), p.width, 1}, rule);
    p.footer(std::format("样本峰值  {:.2f} dBFS      RMS  {:.2f} dBFS      True Peak  {:.2f} dBTP{}",
                         a.peakDbfs, a.rmsDbfs, a.truePeakDbtp, a.peak > 1 ? "     ·     超出 ±1 FS 已标红" : ""));
}

// Dense plots address the Cairo image directly. No intermediate array is
// proportional to the PCM duration or to the product of time and frequency.
struct Pixels {
    explicit Pixels(Page& p) : surface(p.surface.get()) {
        cairo_surface_flush(surface);
        data = cairo_image_surface_get_data(surface);
        stride = cairo_image_surface_get_stride(surface);
    }
    ~Pixels() { cairo_surface_mark_dirty(surface); }
    Color* row(int y) const { return reinterpret_cast<Color*>(data + y * stride); }
    cairo_surface_t* surface;
    unsigned char* data{};
    int stride{};
};

Color heat(double db) {
    constexpr std::array<Color, 5> stops{0x12161d, 0x2b385e, 0x347f91, 0xffad58, 0xfff1ce};
    const double step = std::clamp((db + 96) / 24, 0., 4.);
    const int i = std::min(static_cast<int>(step), 3);
    Color rgb{};
    for (int shift : {0, 8, 16}) {
        const auto a = (stops[i] >> shift) & 255;
        const auto b = (stops[i + 1] >> shift) & 255;
        rgb |= static_cast<Color>(std::lerp(double(a), double(b), step - i)) << shift;
    }
    return rgb;
}

void spectrum(Page& p, const Project& project) {
    const auto& r = p.r;
    const auto& stft = r.analysis->spectrum;
    const auto& frames = stft.frames;
    const auto bins = stft.frequenciesHz.size();
    require(stft.fftSize >= 16 && stft.fftSize <= 32768 && stft.hopSize > 0 &&
            stft.hopSize <= stft.fftSize && bins == stft.fftSize / 2 + 1 && !frames.empty(),
            "spectrum requires retained Hann STFT frames");
    limit(frames.size() <= maximumSpectrumFrames &&
          bins * frames.size() <= maximumSpectrumValues);
    for (std::size_t k = 0; k < bins; ++k)
        require(stft.frequenciesHz[k] == double(k) * r.sampleRate / stft.fftSize, "inconsistent frequency axis");
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& f = frames[i];
        require(f.centerFrame <= r.pcm.size() && (!i || frames[i - 1].centerFrame <= f.centerFrame) &&
                f.leftPower.size() == bins && f.rightPower.size() == bins, "inconsistent spectrum frames");
    }
    p.header(project, "时频谱", std::format("{}     ·     Hann  {}     步长  {} 帧     保留  {} 窗",
             source(r), stft.fftSize, stft.hopSize, frames.size()));
    const double low = 20, high = .5 * r.sampleRate;
    const double oct = p.height / std::log2(high / low);
    p.axes["frequency"] = {{"unit", "Hz"}, {"scale", "log2"}, {"min", low}, {"max", high},
                           {"y_origin", p.bottom}, {"pixels_per_octave", -oct}};
    p.axes["stft"] = {{"fft_size", stft.fftSize}, {"hop_size", stft.hopSize}, {"window", "Hann"},
                      {"retained", frames.size()}, {"color_dbfs", {-96, 0}},
                      {"power", "max_bin_channel_mean"}, {"time", "nearest_retained_center_within_half_fft"}};
    const double binsPerHz = double(stft.fftSize) / r.sampleRate;
    std::vector<std::size_t> boundary;
    for (int row = 0; row <= int(p.height); ++row) {
        const auto hz = high * std::exp2(-row / oct);
        boundary.push_back(std::min(bins - 1, std::size_t(std::round(hz * binsPerHz))));
    }
    int gaps{};
    {
        Pixels pixels(p);
        std::size_t i = 0;
        std::vector<Color> column(static_cast<std::size_t>(p.height));
        std::size_t previous = frames.size();
        for (int x = 0; x < int(p.width); ++x) {
            checkStop(r);
            const double at = (x + .5) / p.pixelsPerFrame;
            while (i + 1 < frames.size() && 2 * at > frames[i].centerFrame + frames[i + 1].centerFrame) ++i;
            const auto& f = frames[i];
            // A decimated STFT may leave unmeasured intervals. Never extend a
            // retained window across those holes or silently stretch the time axis.
            if (std::abs(at - f.centerFrame) > .5 * stft.fftSize) {
                ++gaps;
                continue;
            }
            if (previous != i) {
                for (std::size_t row = 0; row < column.size(); ++row) {
                    double power = 0;
                    for (auto k = boundary[row + 1]; k <= boundary[row]; ++k) {
                        const double value = .5 * (double(f.leftPower[k]) + f.rightPower[k]);
                        require(std::isfinite(value) && value >= 0, "invalid STFT power");
                        power = std::max(power, value);
                    }
                    column[row] = heat(10 * std::log10(std::max(1e-16, power)));
                }
                previous = i;
            }
            for (int row = 0; row < int(p.height); ++row)
                pixels.row(int(p.top) + row)[int(p.left) + x] = column[row];
        }
    }
    p.axes["stft"]["unmeasured_columns"] = gaps;
    double last = p.bottom + 40 * p.s;
    for (int hz : {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000, 100000}) {
        const auto y = p.bottom - std::log2(hz / low) * oct;
        if (y < p.top + 7 * p.s || last - y < 23 * p.s) continue;
        last = y;
        p.text(hz < 1000 ? std::to_string(hz) : std::format("{}k", hz / 1000),
               0, y, p.left - 14 * p.s, 14, secondary, PANGO_ALIGN_RIGHT);
        p.fill({p.left - 7 * p.s, std::round(y), p.width + 7 * p.s, 1}, secondary, .15);
    }
    const double rampWidth = std::min(225 * p.s, p.width * .38);
    const double y = p.bottom + 32 * p.s;
    p.text("Hz", p.margin, y, p.left - p.margin, 14, amber);
    p.text("−96", p.left, y, 36 * p.s);
    for (int x = 0; x < rampWidth; ++x)
        p.fill({p.left + 38 * p.s + x, y - 6 * p.s, 1, 12 * p.s}, heat(-96 + 96 * x / rampWidth));
    p.text("0 dBFS    ·    L/R 平均功率    ·    灰色间隙表示未保留的采样窗",
           p.left + 52 * p.s + rampWidth, y, p.width - 52 * p.s - rampWidth, 15, ink);
}

void phase(Page& p, const Project& project) {
    const auto& r = p.r;
    const auto& a = *r.analysis;
    p.header(project, "立体声相位", source(r) + "     ·     全窗叠加    L × R    ±1 FS", false);
    const bool wide = p.width > p.height + 280 * p.s;
    const double scale = std::floor(std::min(p.width - 108 * p.s, p.height - 36 * p.s) / 2);
    const double x = std::floor(p.left + (wide ? std::max(scale + 54 * p.s, p.width * .32) : p.width * .5));
    const double y = std::floor(p.top + p.height * .5);
    p.axes["phase"] = {{"x", "L"}, {"y", "R"}, {"unit", "FS"}, {"origin", {x, y}},
                       {"pixels_per_fs", {scale, -scale}}, {"range", {-1, 1}}};
    p.fill({x - scale, y - scale, 2 * scale, 2 * scale}, paper);
    for (int i = -2; i <= 2; ++i) {
        const auto d = i * .5 * scale;
        p.line(x - scale, y + d, x + scale, y + d, i ? grid : rule);
        p.line(x + d, y - scale, x + d, y + scale, i ? grid : rule);
    }
    p.line(x - scale, y + scale, x + scale, y - scale, rule);
    p.line(x - scale, y - scale, x + scale, y + scale, grid);
    p.text("R  +1", x - 34 * p.s, y - scale - 9 * p.s, 68 * p.s, 13, ink, PANGO_ALIGN_CENTER);
    p.text("R  −1", x - 34 * p.s, y + scale + 9 * p.s, 68 * p.s, 13, ink, PANGO_ALIGN_CENTER);
    p.text("L  −1", x - scale - 52 * p.s, y, 46 * p.s, 13, ink, PANGO_ALIGN_RIGHT);
    p.text("L  +1", x + scale + 6 * p.s, y, 46 * p.s, 13, ink);
    std::size_t clipped{};
    double maxPower{};
    int peakX{}, peakY{};
    std::uint64_t peakFrame{};
    {
        Pixels pixels(p);
        std::size_t n{};
        for (const auto v : r.pcm) {
            if ((n++ & 4095) == 0) checkStop(r);
            require(std::isfinite(v.l) && std::isfinite(v.r), "non-finite PCM");
            const bool off = std::abs(v.l) > 1 || std::abs(v.r) > 1;
            clipped += off;
            const auto px = int(std::round(x + scale * std::clamp(v.l, -1.f, 1.f)));
            const auto py = int(std::round(y - scale * std::clamp(v.r, -1.f, 1.f)));
            pixels.row(py)[px] = off ? overload : mint;
            const double power = double(v.l) * v.l + double(v.r) * v.r;
            if (power > maxPower) {
                maxPower = power;
                peakX = px;
                peakY = py;
                peakFrame = r.startFrame + n - 1;
            }
        }
    }
    p.axes["clipped_frames"] = clipped;
    if (maxPower > 0) {
        // Even a single nonzero sample (otherwise one pixel) stays legible.
        p.axes["phase"]["max_power_frame"] = peakFrame;
        p.color(amber);
        cairo_set_line_width(p.cr.get(), 1.5 * p.s);
        cairo_arc(p.cr.get(), peakX + .5, peakY + .5, 6 * p.s, 0, 2 * std::numbers::pi);
        cairo_stroke(p.cr.get());
    }
    const auto corr = a.leftRightCorrelation ? std::format("{:+.4f}", *a.leftRightCorrelation) : "未定义";
    if (wide && p.height > 190 * p.s) {
        const auto dx = x + scale + 68 * p.s;
        p.text("L / R  相关系数", dx, y - 69 * p.s, p.right - dx, 16);
        p.text(corr, dx, y - 27 * p.s, p.right - dx, 36, mint, PANGO_ALIGN_LEFT, true);
        p.text("同相   L = R", dx, y + 40 * p.s, p.right - dx, 16);
        p.text("反相   L = −R", dx, y + 70 * p.s, p.right - dx, 16);
    }
    p.footer(std::format("相关系数  {}     ·     M / S  RMS（FS）  {:.4f}   /   {:.4f}     ·     超出坐标  {} 帧{}",
                         corr, a.midRms, a.sideRms, clipped,
                         maxPower > 0 ? std::format("     ·     圆环  L² + R² 最大值，帧 {}", peakFrame) : ""));
}

void emptyPlot(Page& p, std::string_view message) {
    p.text(message, p.left, p.top + p.height / 2, p.width, 17, secondary, PANGO_ALIGN_CENTER);
}

std::string pitchName(int pitch) {
    constexpr std::array names{"C", "C♯", "D", "D♯", "E", "F", "F♯", "G", "G♯", "A", "A♯", "B"};
    return std::format("{}{}", names[pitch % 12], pitch / 12 - 1);
}

void pianoRoll(Page& p, const Project& project) {
    const auto& r = p.r;
    const auto notes = r.engine->schedule().notes;
    const auto visible = [&](const ScheduledNote& n) {
        return n.startFrame < r.endFrame && n.endFrame > r.startFrame && n.endFrame > n.startFrame;
    };
    limit(notes.size() <= 2'000'000);
    int low = 127, high = 0;
    std::size_t count{};
    for (const auto& n : notes) {
        checkStop(r);
        if (!visible(n)) continue;
        limit(++count <= 100'000);
        low = std::min(low, int(n.pitch));
        high = std::max(high, int(n.pitch));
    }
    p.header(project, "钢琴卷帘", "编曲事件    ·    已展开循环与移调    ·    亮度表示力度");
    p.axes["note_count"] = count;
    if (!count) {
        emptyPlot(p, "当前区间无音符");
        return;
    }
    const int span = std::min(128, std::max(16, high - low + 5));
    low = std::clamp((high + low + 1 - span) / 2, 0, 128 - span);
    high = low + span - 1;
    const auto step = p.height / span;
    p.axes["pitch"] = {{"unit", "MIDI"}, {"min", low}, {"max", high},
                       {"y_origin", p.bottom - .5 * step}, {"pixels_per_semitone", -step}};
    double last = p.bottom + 40 * p.s;
    for (int pitch = low; pitch <= high; ++pitch) {
        const auto y = p.bottom - (pitch - low + 1) * step;
        const auto key = pitch % 12;
        if (key == 1 || key == 3 || key == 6 || key == 8 || key == 10)
            p.fill({p.margin, y, p.right - p.margin, step}, 0x111419, .47);
        if (!key || step > 10 * p.s) p.fill({p.left, std::floor(y + step), p.width, 1}, key ? grid : rule);
        if ((key == 0 || step >= 19 * p.s) && last - y - .5 * step > 16 * p.s) {
            last = y + .5 * step;
            p.text(pitchName(pitch), 0, last, p.left - 13 * p.s, 14, key ? secondary : ink, PANGO_ALIGN_RIGHT);
        }
    }
    for (const auto& n : notes) {
        checkStop(r);
        if (!visible(n)) continue;
        const auto x = std::min(p.right - 1, p.x(std::max(r.startFrame, n.startFrame)));
        const auto end = p.x(std::min(r.endFrame, n.endFrame));
        const auto h = std::max(1., step * .8);
        const auto y = p.bottom - (n.pitch - low + .5) * step;
        const Box box{x, y - h / 2, std::max(1., end - x), h};
        p.fill(box, mint, .33 + .67 * n.velocity);
        if (h > 20 * p.s && box.w > 48 * p.s && count < 1000)
            p.text(pitchName(n.pitch), x + 6 * p.s, y, box.w - 8 * p.s, 13, paper, PANGO_ALIGN_LEFT, true);
        if (p.image.hotspots.size() < maxHotspots)
            p.hotspot(box, {{"note_id", id(n.noteId)}, {"clip_id", id(n.clipId)}, {"track_id", id(n.trackId)},
                            {"pattern_id", id(n.patternId)}, {"repetition", n.repetition}, {"pitch", n.pitch},
                            {"frame_start", n.startFrame}, {"frame_end", n.endFrame}});
    }
    p.axes["hotspots_truncated"] = count > maxHotspots;
    p.footer(std::format("{} 个音符     ·     MIDI  {}–{}     ·     C4 = 60{}", count, low, high,
                         count > maxHotspots ? "     ·     仅返回前 96 个热点" : ""));
}

// Intersect each source segment with the visible window *before* mapping to
// pixels. The clipped cubic is exact: use the Hermite slope at its new ends.
Json curve(Page& p, const Automation& lane, double base, double min, double max, const Box& box) {
    const auto& r = p.r;
    const auto y = [&](double value) { return box.y + box.h * (max - value) / (max - min); };
    const auto baseLine = [&](std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) return;
        const double dash[]{8 * p.s, 5 * p.s};
        cairo_set_dash(p.cr.get(), dash, 2, 0);
        p.line(p.x(begin), y(base), p.x(end), y(base), lilac, 2);
        cairo_set_dash(p.cr.get(), nullptr, 0, 0);
    };
    // Engine::compile validates strictly ordered musical times before a
    // stable sort in frame space. Preserve ties from sample rounding.
    struct Knot { std::uint64_t frame; double value; };
    limit(lane.points.size() <= 65536);
    std::vector<Knot> knots;
    knots.reserve(lane.points.size());
    for (std::size_t i = 0; i < lane.points.size(); ++i) {
        const auto& pt = lane.points[i];
        require(i == 0 || lane.points[i - 1].at < pt.at, "automation points must be strictly ordered");
        checkStop(r);
        require(pt.value >= min && pt.value <= max, "invalid automation point");
        knots.push_back({r.engine->frame_at(pt.at), pt.value});
    }
    require(std::is_sorted(knots.begin(), knots.end(), [](Knot a, Knot b) { return a.frame < b.frame; }),
            "invalid automation schedule");
    if (knots.empty() || knots.back().frame < r.startFrame || knots.front().frame >= r.endFrame) {
        baseLine(r.startFrame, r.endFrame);
        return nullptr;
    }
    const auto start = std::max(knots.front().frame, r.startFrame);
    const auto end = std::min(knots.back().frame, r.endFrame - 1) + 1;
    baseLine(r.startFrame, start);
    baseLine(end, r.endFrame);
    for (std::size_t i = 0; i + 1 < knots.size(); ++i) {
        checkStop(r);
        const auto [from, value] = knots[i];
        const auto [to, next] = knots[i + 1];
        if (to < r.startFrame || from >= r.endFrame) continue;
        const double left = p.x(std::max(from, r.startFrame)), right = p.x(std::min(to, r.endFrame));
        const auto startY = y(value);
        const auto endY = y(next);
        if (to == from || lane.interpolation == "step" || lane.interpolation == "hold") {
            p.line(left, startY, right, startY, mint, 2);
            if (to > r.startFrame && to < r.endFrame) p.line(right, startY, right, endY, mint, 2);
        } else {
            const auto a = double(std::max(from, r.startFrame) - from) / (to - from);
            const auto b = double(std::min(to, r.endFrame) - from) / (to - from);
            if (lane.interpolation == "cubic") {
                const auto f = [&](double t) { return std::lerp(startY, endY, t * t * (3 - 2 * t)); };
                const auto tangent = [&](double t) { return (endY - startY) * 2 * t * (1 - t) * (b - a); };
                auto* cr = p.cr.get();
                p.color(mint);
                cairo_set_line_width(cr, 2 * p.s);
                cairo_move_to(cr, left, f(a));
                cairo_curve_to(cr, std::lerp(left, right, 1. / 3), f(a) + tangent(a),
                               std::lerp(left, right, 2. / 3), f(b) - tangent(b), right, f(b));
                cairo_stroke(cr);
            } else {
                p.line(left, std::lerp(startY, endY, a), right, std::lerp(startY, endY, b), mint, 2);
            }
        }
        if (from >= r.startFrame && from != to) p.dot(left, startY, mint, 4);
    }
    // The last point (including a lone point) covers exactly one sample.
    // The base resumes on the following frame, not on the point itself.
    const auto last = knots.back();
    if (last.frame < r.endFrame) {
        p.line(p.x(last.frame), y(last.value), p.x(end), y(last.value), mint, 2);
        p.dot(p.x(last.frame), y(last.value), mint, 4);
    }
    return Json::array({start, end});
}

void automation(Page& p, const Project& project) {
    p.header(project, "自动化", "工程设定    ·    参数原始单位    ·    不含实时覆盖、调制与平滑");
    const auto count = std::min(project.automation.size(), std::size_t(std::max(1., p.height / (108 * p.s))));
    p.axes["lanes"] = Json::array();
    p.axes["total_lanes"] = project.automation.size();
    if (count == 0) {
        emptyPlot(p, "工程无自动化轨道");
        return;
    }
    const auto h = p.height / count;
    for (std::size_t i = 0; i < count; ++i) {
        checkStop(p.r);
        const auto& lane = project.automation[i];
        const auto deviceId = id(lane.target.deviceId), key = id(lane.target.key);
        const auto* device = findDevice(project, deviceId);
        const auto* spec = device ? catalog_parameter(device->kind, key) : nullptr;
        const auto handle = p.r.engine->find_parameter(deviceId, key);
        require(device && spec && !spec->readOnly && spec->max > spec->min && handle, "invalid automation target");
        const auto setting = device->parameters.find(key);
        const auto base = setting == device->parameters.end() ? spec->defaultValue : setting->second;
        require(base >= spec->min && base <= spec->max, "invalid automation base");
        require(lane.interpolation == "cubic" || lane.interpolation == "linear" ||
                lane.interpolation == "step" || lane.interpolation == "hold", "unknown automation curve");
        const auto y = p.top + h * i;
        const Box box{p.left, y + 37 * p.s, p.width, h - 54 * p.s};
        p.fill({p.left, y, p.width, 1}, rule);
        const auto unit = spec->unit == "%" && spec->max == 1 ? "ratio" : spec->unit;
        p.text(std::format("{}/{}   ·   {} 插值   ·   {}   ·   基准值 {:.4g}", deviceId, key, lane.interpolation, unit, base),
               p.left + 10 * p.s, y + 15 * p.s, p.width - 20 * p.s, 15, ink);
        p.text(std::format("{:.4g}", spec->max), 0, box.y, p.left - 10 * p.s, 13, secondary, PANGO_ALIGN_RIGHT);
        p.text(std::format("{:.4g}", spec->min), 0, box.y + box.h, p.left - 10 * p.s, 13, secondary, PANGO_ALIGN_RIGHT);
        for (int k = 0; k <= 4; ++k)
            p.fill({p.left, std::floor(box.y + box.h * k / 4), p.width, 1}, grid);
        const auto coverage = curve(p, lane, base, spec->min, spec->max, box);
        p.axes["lanes"].push_back({{"automation_id", id(lane.id)}, {"target", deviceId + "/" + key},
                                   {"interpolation", lane.interpolation}, {"unit", unit},
                                   {"base_value", base}, {"coverage_frames", coverage},
                                   {"min", spec->min}, {"max", spec->max}, {"y_origin", box.y + box.h},
                                   {"pixels_per_unit", -box.h / (spec->max - spec->min)}});
        p.hotspot({p.left, y, p.width, h}, {{"automation_id", id(lane.id)}, {"device_id", deviceId}});
    }
    p.footer(std::format("实线  自动化    ·    虚线  基准值    ·    轨道  {} / {}", count, project.automation.size()));
}

std::string_view kindName(TrackKind kind) {
    switch (kind) {
    case TrackKind::master: return "主控";
    case TrackKind::audio: return "音频";
    case TrackKind::bus: return "总线";
    case TrackKind::instrument: return "乐器";
    case TrackKind::reference: return "参考";
    }
    return {};
}

void deviceRow(Page& p, const Project& project, const Track& track, Box row) {
    const auto s = p.s;
    if (track.deviceIds.empty()) {
        p.text("直通", row.x, row.y + row.h / 2, row.w, 15);
        return;
    }
    const auto columns = std::max<std::size_t>(1, static_cast<std::size_t>(row.w / (182 * s)));
    const auto shown = std::min(columns, track.deviceIds.size());
    const auto step = std::min(290 * s, row.w / shown);
    const auto h = std::min(110 * s, row.h - 14 * s);
    const auto mid = row.y + row.h / 2;
    for (std::size_t j = 0; j < shown; ++j) {
        const auto deviceId = id(track.deviceIds[j]);
        const auto* device = findDevice(project, deviceId);
        require(device, "unknown device in chain");
        const auto x = row.x + j * step;
        const auto w = step - 24 * s;
        const Box card{x, mid - h / 2, w, h};
        p.fill(card, grid);
        p.fill({x, card.y, 3 * s, h}, mint);
        const auto* spec = catalog_device(device->kind);
        const auto name = spec ? std::string(spec->name) : label(device->kind);
        const auto detail = h > 75 * s;
        p.text(std::format("{:02}   {}", j + 1, name), x + 13 * s, mid - (detail ? 23 : 11) * s,
               w - 19 * s, 16, ink, PANGO_ALIGN_LEFT, true);
        p.text(deviceId, x + 13 * s, mid + (detail ? 0 : 11) * s, w - 19 * s, 14);
        if (detail) {
            std::string info;
            if (!device->sidechainTrackId.empty()) info = "侧链   " + id(device->sidechainTrackId);
            else if (!device->pads.empty()) info = std::format("鼓垫   {}", device->pads.size());
            else if (!device->parameters.empty()) {
                const auto& [key, value] = *device->parameters.begin();
                const auto* param = catalog_parameter(device->kind, key);
                const auto display = param && param->unit == "%" && param->max == 1 ? value * 100 : value;
                info = std::format("{}    {:.4g} {}", label(key), display, param ? param->unit : "");
            } else info = std::format("算法   v{}", device->algorithmVersion);
            p.text(info, x + 13 * s, mid + 23 * s, w - 19 * s, 14, mint);
        }
        p.hotspot(card, {{"track_id", id(track.id)}, {"device_id", deviceId}, {"index", j}});
        if (j + 1 < shown) p.text("→", x + w, mid, 24 * s, 16, secondary, PANGO_ALIGN_CENTER);
    }
    if (shown < track.deviceIds.size()) {
        p.axes["devices_truncated"] = true;
        p.text("…", row.x + row.w - 24 * s, mid, 24 * s, 18, amber);
    }
}

void mixerRow(Page& p, const Track& track, Box row) {
    const auto s = p.s;
    const auto x = row.x;
    const auto mid = row.y + row.h / 2;
    const bool compact = row.w < 410 * s;
    const double width = row.w * (compact ? .85 : .55);
    const auto value = std::format("{:+.1f} dB", track.faderDb);
    const auto pan = std::format("PAN  {:+.2f}", track.pan);
    if (compact) {
        p.text(value, x, mid - 12 * s, width, 16, ink);
        p.text(pan, x, mid + 12 * s, width, 14, secondary);
        return;
    }
    const auto gx = [&](double db) { return x + width * (db + 60) / 72; };
    const auto rail = mid - 5 * s;
    p.line(x, rail, x + width, rail, rule, 2);
    for (int db : {-60, -36, -24, -12, 0, 12}) {
        const auto color = db ? secondary : amber;
        p.fill({gx(db), rail - 6 * s, 1, 12 * s}, color);
        p.text(std::to_string(db), gx(db) - 16 * s, rail + 19 * s, 32 * s, 12, color, PANGO_ALIGN_CENTER);
    }
    const auto gain = std::clamp(track.faderDb, -60., 12.);
    p.fill({gx(gain) - 5 * s, rail - 11 * s, 10 * s, 22 * s}, gain == track.faderDb ? ink : overload);
    p.text(value, x + width + 22 * s, mid, row.w * .22, 15, ink, PANGO_ALIGN_LEFT, true);
    const auto px = x + row.w * .82;
    p.line(px, rail, px + row.w * .15, rail, rule, 2);
    p.dot(px + (std::clamp(track.pan, -1., 1.) + 1) * row.w * .075, rail, lilac, 5);
    p.text(pan, px - 12 * s, rail + 19 * s, row.w * .15 + 24 * s, 13, secondary, PANGO_ALIGN_CENTER);
    p.axes["fader"] = {{"unit", "dB"}, {"min", -60}, {"max", 12},
                       {"x_origin", x}, {"pixels_per_db", width / 72}};
    p.axes["pan"] = {{"min", -1}, {"max", 1}, {"x_origin", px}, {"pixels_per_unit", row.w * .075}};
}

void tracks(Page& p, const Project& project, bool mixer) {
    p.header(project, mixer ? "混音台" : "设备链",
             mixer ? "工程设定    ·    推子与声像    ·    非实测电平" : "工程设定    ·    按信号流向排列    ·    非实时状态", false);
    limit(project.tracks.size() <= 8192 && project.devices.size() <= 32768);
    std::vector<const Track*> rows;
    for (const auto& t : project.tracks) rows.push_back(&t);
    std::stable_sort(rows.begin(), rows.end(), [](const auto* a, const auto* b) { return a->order < b->order; });
    const auto s = p.s;
    const auto count = std::min(rows.size(), static_cast<std::size_t>(std::max(1., p.height / ((mixer ? 69 : 92) * s))));
    p.axes["total_tracks"] = rows.size();
    p.axes["tracks_shown"] = count;
    if (!count) {
        emptyPlot(p, "工程无轨道");
        return;
    }
    const auto h = std::min(p.height / count, (mixer ? 116 : 163) * s);
    const bool route = p.width > 690 * s;
    const auto rack = p.left + std::min(p.width * .35, 216 * s);
    const auto end = p.right - (route ? std::min(p.width * .21, 206 * s) : 8 * s);
    for (std::size_t i = 0; i < count; ++i) {
        checkStop(p.r);
        const auto& t = *rows[i];
        const double y = p.top + i * h;
        const auto mid = y + h / 2;
        const auto color = !t.enabled || t.muted ? secondary : t.solo ? amber : ink;
        const auto trackName = t.name.empty() ? id(t.id) : label(t.name);
        p.fill({p.left, y, p.width, 1}, rule);
        p.text(std::format("{:02}", i + 1), 0, mid - 11 * s, p.left - 16 * s, 15, secondary, PANGO_ALIGN_RIGHT);
        p.text(kindName(t.kind), 0, mid + 11 * s, p.left - 16 * s, 13, secondary, PANGO_ALIGN_RIGHT);
        p.text(trackName, p.left + 10 * s, mid - 12 * s, rack - p.left - 25 * s, 17, color, PANGO_ALIGN_LEFT, true);
        const auto status = std::format("{}{}{}{}", t.enabled ? "" : "停用  ", t.muted ? "静音  " : "",
                                       t.solo ? "独奏  " : "", id(t.id));
        p.text(status, p.left + 10 * s, mid + 13 * s, rack - p.left - 25 * s, 14, secondary);
        p.hotspot({p.left, y, mixer ? p.width : rack - p.left, h},
                  {{"track_id", id(t.id)}, {"output_id", id(t.outputId)}, {"device_count", t.deviceIds.size()}});
        if (mixer) mixerRow(p, t, {rack, y, end - rack, h});
        else deviceRow(p, project, t, {rack, y, end - rack, h});
        if (!route) continue;
        const auto destination = !t.outputId.empty() ? id(t.outputId) :
            t.kind == TrackKind::master ? "默认立体声" : "主控";
        p.fill({end, y + 14 * s, 1, h - 28 * s}, grid);
        p.text("→   " + destination, end + 15 * s, mid - 11 * s, p.right - end - 25 * s, 15, ink);
        p.text(std::format("发送  {}    ·    设备  {}", t.sends.size(), t.deviceIds.size()),
               end + 15 * s, mid + 12 * s, p.right - end - 25 * s, 14);
    }
    p.footer(std::format("轨道   {} / {}     ·     {}", count, rows.size(),
             mixer ? "推子显示范围 −60 至 +12 dB，超限标红" : "设备编号为链内顺序，省略号表示更多设备"));
}

} // namespace

analysis::Result<Image> render(const Project& project, const Request& r) {
    try {
        checkStop(r);
        require(r.width >= 320 && r.height >= 200, "view must be at least 320 x 200");
        limit(r.width <= 4096 && r.height <= 4096 && r.width * r.height <= 16'000'000);
        require(r.sampleRate >= 8000 && r.sampleRate <= 384000 && r.endFrame > r.startFrame,
                "invalid sample rate or frame interval");
        limit(r.endFrame - r.startFrame <= 30ULL * r.sampleRate && r.endFrame <= (1ULL << 53));
        const bool spectral = r.view == "spectrum" || r.view == "spectrogram";
        const bool measured = spectral || r.view == "waveform" || r.view == "phase";
        if (measured) {
            require(!r.signal.empty() && !r.channel.empty() && r.pcm.size() == r.endFrame - r.startFrame &&
                    r.analysis && r.analysis->sampleRate == r.sampleRate && r.analysis->frameCount == r.pcm.size(),
                    "view requires matching PCM, analysis, signal and frame window");
        } else if (r.view == "automation" || r.view == "piano_roll") {
            require(r.engine && r.engine->sample_rate() == r.sampleRate, "view requires matching engine schedule");
        } else {
            require(r.view == "mixer" || r.view == "device_chain", "unknown observation view");
        }
        TimelineClock clock(project, r.sampleRate);
        Page page(r, clock);
        page.axes["source"] = measured ? "measured" : "project";
        if (measured) {
            page.axes["signal"] = id(r.signal);
            page.axes["channel"] = id(r.channel);
        }
        if (r.view == "waveform") waveform(page, project);
        else if (spectral) spectrum(page, project);
        else if (r.view == "phase") phase(page, project);
        else if (r.view == "piano_roll") pianoRoll(page, project);
        else if (r.view == "automation") automation(page, project);
        else tracks(page, project, r.view == "mixer");
        return page.finish();
    } catch (const Error& error) {
        return std::unexpected(error);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{Error::Code::resource_limit, "insufficient view memory"});
    } catch (const std::exception&) {
        return std::unexpected(Error{Error::Code::internal_error, "observation view rendering failed"});
    }
}

} // namespace divisi::views
