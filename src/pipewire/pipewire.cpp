#include <divisi/pipewire.hpp>
#include "block_processor.hpp"
#include "timing_histogram.hpp"


#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/node/io.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/utils/dict.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>
#include <limits>
#include <numeric>


namespace divisi {
namespace {

constexpr std::uint32_t kMaximumRate = 384'000;
constexpr std::uint32_t kMaximumQuantum = 16'384;

void ensure_pipewire_initialized() {
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
}


} // namespace

struct PipeWireOutput::Impl {
    PipeWireConfig config;
    PipeWireProcessCallback callback{};
    PipeWireTimedProcessCallback timed_callback{};
    void* callback_context{};

    pw_thread_loop* loop{};
    pw_context* context{};
    pw_core* core{};
    pw_stream* stream{};
    spa_hook stream_listener{};
    bool loop_started{};

    std::atomic<PipeWireState> current_state{PipeWireState::stopped};
    std::atomic<std::uint32_t> sample_rate{};
    std::atomic<std::uint32_t> negotiated_sample_rate{};

    std::atomic<std::uint32_t> quantum{};
    std::atomic<std::uint32_t> last_block_frames{};
    std::atomic<std::uint64_t> callbacks{};
    std::atomic<std::uint64_t> frames_processed{};
    std::atomic<std::uint64_t> xruns{};
    std::atomic<std::uint64_t> callback_overruns{};
    std::atomic<std::uint64_t> pipewire_xruns{};
    std::atomic<std::uint64_t> unavailable_buffers{};
    std::atomic<std::uint64_t> last_callback_ns{};
    pipewire_detail::DurationHistogram duration_histogram;
    std::atomic<std::int64_t> device_delay_frames{};
    std::atomic<const spa_io_clock*> clock_io{};
    std::atomic<const spa_io_position*> position_io{};
    bool cycle_history_started{};
    bool previous_cycle_valid{};
    std::uint32_t previous_timed_sample_rate{};
    AudioCycle previous_cycle{};
    std::atomic<bool> callback_failed{};
    std::atomic<bool> stopping{};

    mutable std::mutex error_mutex;
    std::string error_message;
    std::mutex lifecycle_mutex;

    void reset_stats() noexcept {
        callbacks.store(0, std::memory_order_relaxed);
        frames_processed.store(0, std::memory_order_relaxed);
        xruns.store(0, std::memory_order_relaxed);
        callback_overruns.store(0, std::memory_order_relaxed);
        pipewire_xruns.store(0, std::memory_order_relaxed);
        unavailable_buffers.store(0, std::memory_order_relaxed);
        last_callback_ns.store(0, std::memory_order_relaxed);
        last_block_frames.store(0, std::memory_order_relaxed);
        device_delay_frames.store(0, std::memory_order_relaxed);
        duration_histogram.reset();
    }
    AudioCycle cycle_stamp(std::uint32_t frames, std::uint32_t stream_rate) noexcept {
        AudioCycle cycle{};
        const auto* position = position_io.load(std::memory_order_acquire);
        if (position != nullptr) {
            const auto rate = position->clock.rate;
            if (rate.num != 0 && rate.denom != 0) {
                const auto divisor = std::gcd(rate.num, rate.denom);
                cycle.clockId = position->clock.id;
                cycle.position = position->clock.position;
                cycle.duration = position->clock.duration;
                cycle.rateNum = rate.denom / divisor;
                cycle.rateDen = rate.num / divisor;
                cycle.delayFrames = position->clock.delay;
                const bool valid = cycle.rateDen != 0 &&
                    static_cast<std::uint64_t>(cycle.rateNum) >=
                        static_cast<std::uint64_t>(8'000) * cycle.rateDen &&
                    static_cast<std::uint64_t>(cycle.rateNum) <=
                        static_cast<std::uint64_t>(kMaximumRate) * cycle.rateDen &&
                    cycle.duration == frames && stream_rate != 0 &&
                    static_cast<std::uint64_t>(cycle.rateNum) ==
                        static_cast<std::uint64_t>(stream_rate) * cycle.rateDen &&
                    cycle.duration != 0 && cycle.duration <= kMaximumQuantum &&
                    cycle.position <= std::numeric_limits<std::uint64_t>::max() - cycle.duration;
                if (valid)
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::position_valid);
                if ((position->clock.flags & (SPA_IO_CLOCK_FLAG_DISCONT |
                                              SPA_IO_CLOCK_FLAG_XRUN_RECOVER)) != 0)
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
            }
        }
        if (stream_rate != 0 && previous_timed_sample_rate != 0 &&
            stream_rate != previous_timed_sample_rate) {
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::sample_rate_changed);
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
        }
        if (stream_rate != 0)
            previous_timed_sample_rate = stream_rate;


        if (cycle.flags & static_cast<std::uint32_t>(AudioCycleFlag::position_valid)) {
            if (cycle_history_started && !previous_cycle_valid)
                cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
            if (previous_cycle_valid) {
                if (cycle.clockId != previous_cycle.clockId)
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
                if (cycle.rateNum != previous_cycle.rateNum ||
                    cycle.rateDen != previous_cycle.rateDen) {
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::sample_rate_changed);
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
                }
                if (cycle.duration != previous_cycle.duration)
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::quantum_changed);
                if (cycle.clockId == previous_cycle.clockId &&
                    previous_cycle.position <= std::numeric_limits<std::uint64_t>::max() -
                                                   previous_cycle.duration &&
                    cycle.position != previous_cycle.position + previous_cycle.duration)
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
            }
            previous_cycle = cycle;
            previous_cycle_valid = true;
        } else {
            if (position != nullptr && position->clock.rate.num != 0 &&
                position->clock.rate.denom != 0) {
                const auto divisor = std::gcd(position->clock.rate.num,
                                               position->clock.rate.denom);
                cycle.rateNum = position->clock.rate.denom / divisor;
                cycle.rateDen = position->clock.rate.num / divisor;
                if (stream_rate != 0 &&
                    static_cast<std::uint64_t>(cycle.rateNum) !=
                        static_cast<std::uint64_t>(stream_rate) * cycle.rateDen) {
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::sample_rate_changed);
                    cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
                }
            }
            previous_cycle_valid = false;
        }
        cycle_history_started = true;
        return cycle;
    }




    static void on_state_changed(void* userdata, pw_stream_state, pw_stream_state state,
                                 const char* error) {
        auto& self = *static_cast<Impl*>(userdata);
        switch (state) {
        case PW_STREAM_STATE_ERROR:
            self.current_state.store(PipeWireState::error, std::memory_order_release);
            if (error != nullptr) {
                std::lock_guard lock(self.error_mutex);
                self.error_message.assign(error);
            }
            break;
        case PW_STREAM_STATE_STREAMING:
            self.current_state.store(PipeWireState::streaming, std::memory_order_release);
            break;
        case PW_STREAM_STATE_CONNECTING:
            self.current_state.store(PipeWireState::connecting, std::memory_order_release);
            break;
        case PW_STREAM_STATE_UNCONNECTED:
        case PW_STREAM_STATE_PAUSED:
            if (!self.stopping.load(std::memory_order_relaxed))
                self.current_state.store(PipeWireState::connecting, std::memory_order_release);
            break;
        }
        if (self.loop != nullptr)
            pw_thread_loop_signal(self.loop, false);
    }

    static void on_io_changed(void* userdata, std::uint32_t id, void* area, std::uint32_t size) {
        auto& self = *static_cast<Impl*>(userdata);
        if (id == SPA_IO_Clock) {
            const auto* clock = area != nullptr && size >= sizeof(spa_io_clock)
                ? static_cast<const spa_io_clock*>(area) : nullptr;
            self.clock_io.store(clock, std::memory_order_release);
        } else if (id == SPA_IO_Position) {
            const auto* position = area != nullptr && size >= sizeof(spa_io_position)
                ? static_cast<const spa_io_position*>(area) : nullptr;
            self.position_io.store(position, std::memory_order_release);
        }
    }

    static void on_param_changed(void* userdata, std::uint32_t id, const spa_pod* param) {
        auto& self = *static_cast<Impl*>(userdata);
        if (id != SPA_PARAM_Format || param == nullptr)
            return;
        spa_audio_info_raw info{};
        if (spa_format_audio_raw_parse(param, &info) >= 0 && info.rate > 0 &&
            info.channels == 2 && info.format == SPA_AUDIO_FORMAT_F32P) {
            self.sample_rate.store(info.rate, std::memory_order_release);
            self.negotiated_sample_rate.store(info.rate, std::memory_order_release);
        } else {
            self.negotiated_sample_rate.store(0, std::memory_order_release);
            self.current_state.store(PipeWireState::error, std::memory_order_release);
            std::lock_guard lock(self.error_mutex);
            self.error_message = "PipeWire negotiated an unsupported audio format";
        }
    }

    static void on_process(void* userdata) {
        auto& self = *static_cast<Impl*>(userdata);
        const auto* clock = self.clock_io.load(std::memory_order_acquire);
        if (clock != nullptr && (clock->flags & SPA_IO_CLOCK_FLAG_XRUN_RECOVER) != 0)
            self.pipewire_xruns.fetch_add(1, std::memory_order_relaxed);

        pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream);
        if (pw_buffer == nullptr) {
            self.unavailable_buffers.fetch_add(1, std::memory_order_relaxed);
            self.xruns.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        spa_buffer* buffer = pw_buffer->buffer;
        if (buffer == nullptr || buffer->n_datas < 2 || buffer->datas == nullptr ||
            buffer->datas[0].data == nullptr || buffer->datas[1].data == nullptr ||
            buffer->datas[0].chunk == nullptr || buffer->datas[1].chunk == nullptr) {
            self.current_state.store(PipeWireState::error, std::memory_order_release);
            self.xruns.fetch_add(1, std::memory_order_relaxed);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        auto* left_data = static_cast<float*>(buffer->datas[0].data);
        auto* right_data = static_cast<float*>(buffer->datas[1].data);
        const auto left_capacity = buffer->datas[0].maxsize / sizeof(float);
        const auto right_capacity = buffer->datas[1].maxsize / sizeof(float);
        const auto capacity = std::min(left_capacity, right_capacity);
        const auto requested = pw_buffer->requested == 0 ? capacity : pw_buffer->requested;
        const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(capacity, requested));
        if (frames == 0 || frames > kMaximumQuantum) {
            self.current_state.store(PipeWireState::error, std::memory_order_release);
            self.xruns.fetch_add(1, std::memory_order_relaxed);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        const auto rate = self.sample_rate.load(std::memory_order_acquire);
        const auto negotiated_rate =
            self.negotiated_sample_rate.load(std::memory_order_acquire);

        const bool callback_active = rate != 0 &&
            (self.callback != nullptr || self.timed_callback != nullptr) &&
            !self.callback_failed.load(std::memory_order_acquire);
        const auto begin = callback_active ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
        pipewire_detail::ClientBlockResult result{};
        if (self.callback_failed.load(std::memory_order_acquire)) {
            std::fill_n(left_data, frames, 0.0F);
            std::fill_n(right_data, frames, 0.0F);
            result = pipewire_detail::ClientBlockResult::already_failed;
        } else if (rate == 0 ||
                   (self.callback == nullptr && self.timed_callback == nullptr)) {
            std::fill_n(left_data, frames, 0.0F);
            std::fill_n(right_data, frames, 0.0F);
            result = pipewire_detail::ClientBlockResult::missing_callback;
        } else if (self.timed_callback != nullptr) {
            const AudioCycle cycle = self.cycle_stamp(frames, negotiated_rate);
            if (self.timed_callback(self.callback_context, left_data, right_data,
                                    frames, negotiated_rate, cycle)) {

                result = pipewire_detail::ClientBlockResult::rendered;
            } else {
                std::fill_n(left_data, frames, 0.0F);
                std::fill_n(right_data, frames, 0.0F);
                self.callback_failed.store(true, std::memory_order_release);
                result = pipewire_detail::ClientBlockResult::callback_failed;
            }
        } else {
            result = pipewire_detail::render_client_block(
                self.callback, self.callback_context, left_data, right_data,
                frames, rate, self.callback_failed);
        }

        if (result == pipewire_detail::ClientBlockResult::rendered ||
            result == pipewire_detail::ClientBlockResult::callback_failed) {
            const auto finish = std::chrono::steady_clock::now();
            const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(finish - begin).count();
            const auto elapsed = duration > 0 ? static_cast<std::uint64_t>(duration) : 0;

            self.callbacks.fetch_add(1, std::memory_order_relaxed);
            self.frames_processed.fetch_add(frames, std::memory_order_relaxed);
            self.last_callback_ns.store(elapsed, std::memory_order_relaxed);
            self.duration_histogram.record(elapsed);
            self.last_block_frames.store(frames, std::memory_order_relaxed);
            self.quantum.store(frames, std::memory_order_relaxed);

            if (result == pipewire_detail::ClientBlockResult::callback_failed) {
                self.current_state.store(PipeWireState::error, std::memory_order_release);
                self.xruns.fetch_add(1, std::memory_order_relaxed);
            } else {
                const auto budget = (static_cast<std::uint64_t>(frames) * 1'000'000'000ULL) / rate;
                if (elapsed > budget) {
                    self.callback_overruns.fetch_add(1, std::memory_order_relaxed);
                    self.xruns.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else {
            self.current_state.store(PipeWireState::error, std::memory_order_release);
        }

        buffer->datas[0].chunk->offset = 0;
        buffer->datas[0].chunk->size = frames * sizeof(float);
        buffer->datas[0].chunk->stride = sizeof(float);
        buffer->datas[1].chunk->offset = 0;
        buffer->datas[1].chunk->size = frames * sizeof(float);
        buffer->datas[1].chunk->stride = sizeof(float);
        pw_buffer->size = frames;

        pw_time time{};
        if (pw_stream_get_time_n(self.stream, &time, sizeof(time)) == 0)
            self.device_delay_frames.store(time.delay, std::memory_order_relaxed);
        (void)pw_stream_queue_buffer(self.stream, pw_buffer);
    }

    std::string latency_request() const {
        return std::to_string(config.quantum) + "/" + std::to_string(config.sample_rate);
    }

    void set_error(std::string_view message) {
        std::lock_guard lock(error_mutex);
        error_message.assign(message);
    }

    void stop_locked() noexcept {
        stopping.store(true, std::memory_order_relaxed);
        if (loop != nullptr && loop_started) {
            pw_thread_loop_lock(loop);
            if (stream != nullptr) {
                (void)pw_stream_disconnect(stream);
                pw_stream_destroy(stream);
                stream = nullptr;
            }
            if (core != nullptr) {
                pw_core_disconnect(core);
                core = nullptr;
            }
            if (context != nullptr) {
                pw_context_destroy(context);
                context = nullptr;
            }
            pw_thread_loop_unlock(loop);
            pw_thread_loop_stop(loop);
            loop_started = false;
        } else {
            if (stream != nullptr) {
                pw_stream_destroy(stream);
                stream = nullptr;
            }
            if (core != nullptr) {
                pw_core_disconnect(core);
                core = nullptr;
            }
            if (context != nullptr) {
                pw_context_destroy(context);
                context = nullptr;
            }
        }
        if (loop != nullptr) {
            pw_thread_loop_destroy(loop);
            loop = nullptr;
        }
        callback = nullptr;
        timed_callback = nullptr;
        callback_context = nullptr;
        clock_io.store(nullptr, std::memory_order_release);
        position_io.store(nullptr, std::memory_order_release);
        negotiated_sample_rate.store(0, std::memory_order_release);
        cycle_history_started = false;
        previous_cycle_valid = false;
        previous_timed_sample_rate = 0;

        if (current_state.load(std::memory_order_relaxed) != PipeWireState::error)
            current_state.store(PipeWireState::stopped, std::memory_order_release);
    }

    bool fail_start(const char* message) {
        {
            std::lock_guard lock(error_mutex);
            if (error_message.empty())
                error_message.assign(message);
        }
        current_state.store(PipeWireState::error, std::memory_order_release);
        stop_locked();
        current_state.store(PipeWireState::error, std::memory_order_release);
        return false;
    }

    bool start_locked(const PipeWireConfig& requested,
                      PipeWireProcessCallback process,
                      PipeWireTimedProcessCallback timed_process,
                      void* user) {
        stop_locked();
        if ((process == nullptr) == (timed_process == nullptr) ||
            requested.sample_rate < 8'000 || requested.sample_rate > kMaximumRate ||
            requested.quantum > kMaximumQuantum) {
            set_error("invalid PipeWire callback, sample rate, or quantum");
            current_state.store(PipeWireState::error, std::memory_order_release);
            return false;
        }

        config = requested;
        callback = process;
        timed_callback = timed_process;
        callback_context = user;
        callback_failed.store(false, std::memory_order_relaxed);
        stopping.store(false, std::memory_order_relaxed);
        cycle_history_started = false;
        previous_cycle_valid = false;
        previous_timed_sample_rate = 0;
        previous_cycle = {};
        position_io.store(nullptr, std::memory_order_release);
        negotiated_sample_rate.store(0, std::memory_order_release);
        reset_stats();
        sample_rate.store(requested.sample_rate, std::memory_order_relaxed);
        quantum.store(requested.quantum, std::memory_order_relaxed);
        current_state.store(PipeWireState::connecting, std::memory_order_release);
        {
            std::lock_guard lock(error_mutex);
            error_message.clear();
        }
        ensure_pipewire_initialized();

        loop = pw_thread_loop_new("divisi-pipewire", nullptr);
        if (loop == nullptr)
            return fail_start("could not create PipeWire thread loop");
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context == nullptr)
            return fail_start("could not create PipeWire context");
        core = pw_context_connect(context, nullptr, 0);
        if (core == nullptr)
            return fail_start("could not connect to PipeWire remote");

        pw_properties* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Playback",
            PW_KEY_MEDIA_ROLE, "Music",
            PW_KEY_NODE_NAME, "divisi-playback",
            PW_KEY_NODE_DESCRIPTION, "Divisi stereo output",
            nullptr);
        if (requested.quantum != 0) {
            const auto latency = latency_request();
            pw_properties_set(properties, PW_KEY_NODE_LATENCY, latency.c_str());
        }
        if (!requested.device_id.empty())
            pw_properties_set(properties, PW_KEY_TARGET_OBJECT, requested.device_id.c_str());
        stream = pw_stream_new(core, "Divisi Playback", properties);
        if (stream == nullptr)
            return fail_start("could not create PipeWire stream");

        static const pw_stream_events events = [] {
            pw_stream_events result{};
            result.version = PW_VERSION_STREAM_EVENTS;
            result.state_changed = &Impl::on_state_changed;
            result.io_changed = &Impl::on_io_changed;
            result.param_changed = &Impl::on_param_changed;
            result.process = &Impl::on_process;
            return result;
        }();
        pw_stream_add_listener(stream, &stream_listener, &events, this);

        std::array<std::byte, 1024> pod_storage{};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
        spa_audio_info_raw raw{};
        raw.format = SPA_AUDIO_FORMAT_F32P;
        raw.rate = requested.sample_rate;
        raw.channels = 2;
        raw.position[0] = SPA_AUDIO_CHANNEL_FL;
        raw.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &raw)};
        if (params[0] == nullptr)
            return fail_start("could not build PipeWire audio format");

        const int result = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                        PW_STREAM_FLAG_MAP_BUFFERS |
                                        PW_STREAM_FLAG_RT_PROCESS |
                                        PW_STREAM_FLAG_DONT_RECONNECT),
            params, 1);
        if (result < 0)
            return fail_start("could not connect PipeWire playback stream");
        if (pw_thread_loop_start(loop) < 0)
            return fail_start("could not start PipeWire thread loop");
        loop_started = true;

        pw_thread_loop_lock(loop);
        for (unsigned int attempt = 0; attempt < 10; ++attempt) {
            const auto state = current_state.load(std::memory_order_acquire);
            if (state == PipeWireState::streaming) {
                pw_thread_loop_unlock(loop);
                return true;
            }
            if (state == PipeWireState::error)
                break;
            (void)pw_thread_loop_timed_wait(loop, 1);
        }
        pw_thread_loop_unlock(loop);
        return fail_start("timed out waiting for PipeWire playback stream");
    }
};

PipeWireOutput::PipeWireOutput() : impl_(std::make_unique<Impl>()) {}
PipeWireOutput::~PipeWireOutput() { stop(); }

bool PipeWireOutput::start(const PipeWireConfig& config,
                           PipeWireProcessCallback callback,
                           void* context) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->start_locked(config, callback, nullptr, context);
}

bool PipeWireOutput::start_timed(const PipeWireConfig& config,
                                 PipeWireTimedProcessCallback callback,
                                 void* context) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->start_locked(config, nullptr, callback, context);
}

void PipeWireOutput::stop() noexcept {
    if (impl_ == nullptr)
        return;
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->stop_locked();
}

void PipeWireOutput::reset_stats() noexcept {
    impl_->reset_stats();
}

PipeWireState PipeWireOutput::state() const noexcept {
    if (impl_->callback_failed.load(std::memory_order_acquire))
        return PipeWireState::error;
    return impl_->current_state.load(std::memory_order_acquire);
}

PipeWireStats PipeWireOutput::stats() const noexcept {
    const auto timing = impl_->duration_histogram.snapshot();
    return PipeWireStats{
        .state = state(),
        .sample_rate = impl_->sample_rate.load(std::memory_order_relaxed),
        .quantum = impl_->quantum.load(std::memory_order_relaxed),
        .last_block_frames = impl_->last_block_frames.load(std::memory_order_relaxed),
        .callbacks = impl_->callbacks.load(std::memory_order_relaxed),
        .frames_processed = impl_->frames_processed.load(std::memory_order_relaxed),
        .xruns = impl_->xruns.load(std::memory_order_relaxed),
        .callback_overruns = impl_->callback_overruns.load(std::memory_order_relaxed),
        .pipewire_xruns = impl_->pipewire_xruns.load(std::memory_order_relaxed),
        .unavailable_buffers = impl_->unavailable_buffers.load(std::memory_order_relaxed),
        .last_callback_ns = impl_->last_callback_ns.load(std::memory_order_relaxed),
        .max_callback_ns = timing.max_ns,
        .p99_callback_ns = timing.p99_ns,
        .p999_callback_ns = timing.p999_ns,
        .device_delay_frames = impl_->device_delay_frames.load(std::memory_order_relaxed),
        .callback_duration_buckets = timing.report_buckets,
    };
}

std::string PipeWireOutput::last_error() const {
    if (impl_->callback_failed.load(std::memory_order_acquire))
        return "PipeWire process callback reported failure";
    std::lock_guard lock(impl_->error_mutex);
    return impl_->error_message;
}

std::vector<PipeWireDevice> PipeWireOutput::enumerate_devices() {
    ensure_pipewire_initialized();
    struct Collector {
        pw_thread_loop* loop{};
        pw_registry* registry{};
        spa_hook registry_listener{};
        spa_hook core_listener{};
        std::vector<PipeWireDevice> devices;
        int sync_sequence{};
        bool synced{};
    } collector;

    static const pw_registry_events registry_events = [] {
        pw_registry_events result{};
        result.version = PW_VERSION_REGISTRY_EVENTS;
        result.global = [](void* userdata, std::uint32_t id, std::uint32_t,
                           const char* type, std::uint32_t, const spa_dict* props) {
            if (type == nullptr || props == nullptr || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
                return;
            const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            if (media_class == nullptr || std::strcmp(media_class, "Audio/Sink") != 0 || name == nullptr)
                return;
            const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
            const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
            auto& devices = static_cast<Collector*>(userdata)->devices;
            devices.push_back(PipeWireDevice{
                serial == nullptr ? std::to_string(id) : serial,
                name,
                description == nullptr ? name : description,
            });
        };
        return result;
    }();
    static const pw_core_events core_events = [] {
        pw_core_events result{};
        result.version = PW_VERSION_CORE_EVENTS;
        result.done = [](void* userdata, std::uint32_t id, int sequence) {
            auto& state = *static_cast<Collector*>(userdata);
            if (id == PW_ID_CORE && sequence == state.sync_sequence) {
                state.synced = true;
                pw_thread_loop_signal(state.loop, false);
            }
        };
        return result;
    }();

    collector.loop = pw_thread_loop_new("divisi-device-enumeration", nullptr);
    if (collector.loop == nullptr)
        return {};
    pw_context* context = pw_context_new(pw_thread_loop_get_loop(collector.loop), nullptr, 0);
    if (context == nullptr) {
        pw_thread_loop_destroy(collector.loop);
        return {};
    }
    pw_core* core = pw_context_connect(context, nullptr, 0);
    if (core == nullptr) {
        pw_context_destroy(context);
        pw_thread_loop_destroy(collector.loop);
        return {};
    }
    pw_core_add_listener(core, &collector.core_listener, &core_events, &collector);
    collector.registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (collector.registry == nullptr) {
        pw_core_disconnect(core);
        pw_context_destroy(context);
        pw_thread_loop_destroy(collector.loop);
        return {};
    }
    pw_registry_add_listener(collector.registry, &collector.registry_listener,
                             &registry_events, &collector);

    if (pw_thread_loop_start(collector.loop) >= 0) {
        pw_thread_loop_lock(collector.loop);
        collector.sync_sequence = pw_core_sync(core, PW_ID_CORE, 0);
        for (unsigned int attempt = 0; attempt < 5 && !collector.synced; ++attempt)
            (void)pw_thread_loop_timed_wait(collector.loop, 1);
        pw_thread_loop_unlock(collector.loop);
        pw_thread_loop_stop(collector.loop);
    }
    spa_hook_remove(&collector.registry_listener);
    spa_hook_remove(&collector.core_listener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(collector.registry));
    pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_thread_loop_destroy(collector.loop);
    return collector.devices;
}

} // namespace divisi
