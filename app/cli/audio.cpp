#include "options.hpp"
#include "playback.hpp"
#include "project.hpp"

#include <divisi/engine.hpp>
#include <divisi/media.hpp>

#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace divisi::cli {
namespace {

bool render_block(void* opaque, float* left, float* right, std::uint32_t frames) noexcept {
    return static_cast<Engine*>(opaque)->render(left, right, frames);
}

void print_level(std::string_view label, double amplitude) {
    std::cout << ' ' << label << '=' << std::setprecision(9) << amplitude << " (";
    if (amplitude > 0.0) std::cout << std::fixed << std::setprecision(2) << 20.0 * std::log10(amplitude);
    else std::cout << "-inf";
    std::cout << " dBFS)" << std::defaultfloat;
}

} // namespace

int audio_command(const Options& options) {
    const auto range = select_frames(options);
    const auto source = open_project_source(options);
    const auto projection = make_non_reference_audio_projection(source.project);
    const Project& renderProject = projection.project ? *projection.project : source.project;
    const auto assets = load_project_assets(std::span<const Asset>(projection.assets),
                                            std::filesystem::absolute(source.root));
    if (!assets) throw std::runtime_error(assets.error().message);
    const auto assetViews = make_audio_asset_views(*assets);
    std::string graphError;
    auto engine = Engine::compile(renderProject,
        EngineConfig{.sampleRate = double(source.project.sampleRate)},
        EngineCompileOptions{.assets = assetViews}, &graphError);
    if (!engine) {
        throw std::runtime_error(graphError.empty() ? "could not compile project graph" : "graph: " + graphError);
    }
    if (options.command == Command::play) {
        if (!engine->seek(range.start)) throw std::runtime_error("could not pre-roll the playback selection");
        if (options.loop && !engine->set_loop({range.start, range.start + range.count,
                                              LoopMode::restartFromPreRoll})) {
            throw std::runtime_error("could not prepare the playback loop");
        }
        return play_on_pipewire(options, {engine.get(), render_block, engine->sample_rate(),
                                          engine->max_frames(), range.count});
    }

    const auto path = std::filesystem::path(options.output.value());
    OfflineRenderOptions renderOptions;
    renderOptions.startFrame = range.start;
    renderOptions.endFrame = range.start + range.count;
    const auto result = render_to_wav(*engine, renderOptions, path);
    if (!result) throw std::runtime_error(path.string() + ": " + result.error().message);
    if (result->cancelled) throw std::runtime_error("render cancelled");
    if (result->stats.frames != range.count) throw std::runtime_error("renderer returned an incomplete frame count");
    std::cout << "Rendered " << result->stats.frames << " frames at " << engine->sample_rate()
              << " Hz to " << path.string() << " (start frame " << range.start << ")";
    print_level("rms", result->stats.rms);
    print_level("peak", result->stats.peak);
    std::cout << '\n';
    return 0;
}

} // namespace divisi::cli
