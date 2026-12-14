#include "project.hpp"

#include <divisi/delivery.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <thread>

namespace divisi::cli {
namespace {

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> interrupted{false};

void mark_interrupted(int) noexcept {
    interrupted.store(true, std::memory_order_relaxed);
}

class InterruptHandler {
public:
    InterruptHandler() {
        interrupted.store(false, std::memory_order_relaxed);
        previous_ = std::signal(SIGINT, mark_interrupted);
        if (previous_ == SIG_ERR) throw std::runtime_error("could not enable Ctrl+C cancellation");
    }
    ~InterruptHandler() { std::signal(SIGINT, previous_); }
    InterruptHandler(const InterruptHandler&) = delete;
    InterruptHandler& operator=(const InterruptHandler&) = delete;

private:
    using Handler = void (*)(int);
    Handler previous_{};
};

ExportPlan make_export_plan(const Options& options) {
    const auto range = select_frames(options);
    const auto& selection = options.delivery;
    ExportPlan plan;
    plan.startFrame = range.start;
    plan.endFrame = range.start + range.count;
    // The CLI interprets --out relative to the working directory, not the project.
    plan.destination = std::filesystem::absolute(std::filesystem::path(options.output.value()));
    plan.stereoMix = !selection.noMix;
    plan.dryStems = selection.stems == StemSelection::dry || selection.stems == StemSelection::both;
    plan.wetStems = selection.stems == StemSelection::wet || selection.stems == StemSelection::both;
    plan.buses = selection.buses;
    plan.effectReturns = selection.returns;
    plan.midi = selection.midi;
    plan.trackIds.reserve(selection.tracks.size());
    for (const auto track : selection.tracks) plan.trackIds.emplace_back(track);
    plan.tail.frames = selection.tailFrames.value_or(0);
    if (selection.tailThresholdDb) {
        plan.tail.mode = ExportTailMode::belowThreshold;
        plan.tail.thresholdDb = *selection.tailThresholdDb;
        plan.tail.maxFrames = selection.tailMaxFrames.value();
        plan.tail.quietFrames = selection.tailQuietFrames.value_or(std::min(plan.tail.quietFrames, plan.tail.maxFrames));
    } else if (plan.tail.frames != 0) {
        plan.tail.mode = ExportTailMode::fixedFrames;
        plan.tail.maxFrames = plan.tail.frames;
    }
    return plan;
}

} // namespace

int export_group(const Options& options) {
    const auto source = open_project_source(options);
    const auto plan = make_export_plan(options);
    const InterruptHandler handler;
    std::stop_source cancellation;
    const std::jthread watch([&cancellation](const std::stop_token& done) {
        using namespace std::chrono_literals;
        while (!done.stop_requested()) {
            if (interrupted.load(std::memory_order_relaxed)) {
                cancellation.request_stop();
                return;
            }
            std::this_thread::sleep_for(15ms);
        }
    });
    const auto exported = export_snapshot(source.project, source.root, plan, cancellation.get_token());
    if (!exported) {
        if (exported.error().code == DeliveryError::Code::cancelled) {
            std::cerr << "divisi-cli: export cancelled\n";
            return 130;
        }
        throw std::runtime_error("export: " + exported.error().message);
    }
    const auto& manifest = exported->manifest;
    std::cout << "Exported revision " << manifest.revisionId << " to " << exported->directory.string()
              << " (" << manifest.artifacts.size() << " artifacts, manifest v" << manifest.formatVersion << ")\n"
              << "Selection [" << manifest.startFrame << ',' << manifest.endFrame << "), tail "
              << manifest.tailFrames << " frames, " << manifest.sampleRate << " Hz\n";
    if (manifest.audioRenderedFromOriginalSources) {
        std::cout << "Audio rendered from original sources for frozen-track compatibility.\n";
    }
    return std::cout ? 0 : 1;
}

} // namespace divisi::cli
