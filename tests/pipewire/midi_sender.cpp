#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/node/io.h>
#include <spa/param/format.h>
#include <spa/control/control.h>
#include <spa/pod/builder.h>
#include <spa/pod/vararg.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace {

constexpr std::uint32_t kControlMask = (1U << SPA_CONTROL_Midi) | (1U << SPA_CONTROL_UMP);
constexpr std::uint32_t kDefaultRate = 48'000;
constexpr std::uint32_t kCycleFallback = 128;
volatile std::sig_atomic_t stop_requested = 0;

void on_signal(int) { stop_requested = 1; }

enum class Pattern : std::uint8_t {
    legacy, mixed, ump, malformed, truncatedUmp, controls, saturatedF4, saturatedF5
};

struct Sender {
    std::string node_name{"divisi-test-midi-source"};
    std::uint32_t interval_ms{500};
    std::uint32_t duration_ms{};
    std::uint32_t flood_count{};
    Pattern pattern{Pattern::legacy};
    std::array<std::uint8_t, 3 * 1024 + 2> flood_bytes{};
    std::uint64_t next_send_frame{};
    std::uint64_t fallback_frames{};
    std::uint64_t messages_sent{};

    pw_thread_loop* loop{};
    pw_context* context{};
    pw_core* core{};
    pw_stream* stream{};
    spa_hook listener{};
    bool loop_started{};
    std::atomic<bool> streaming{};
    std::atomic<bool> ready{};
    std::atomic<bool> failed{};
    std::atomic<const spa_io_position*> position{};

    const std::array<std::uint8_t, 3> note_on{0x99, 60, 100};
    const std::array<std::uint8_t, 3> sustain_on{0xb9, 64, 127};
    const std::array<std::uint8_t, 3> cc_one{0xb9, 1, 80};
    const std::array<std::uint8_t, 3> pitch{0xe9, 0x20, 0x50};
    const std::array<std::uint8_t, 3> note_off{0x89, 60, 45};
    const std::array<std::uint8_t, 3> zero_velocity_off{0x99, 61, 0};
    const std::array<std::uint8_t, 3> sustain_off{0xb9, 64, 0};
    const std::array<std::uint8_t, 3> all_notes_off{0xb9, 123, 0};
    const std::array<std::uint8_t, 3> all_sound_off{0xb9, 120, 0};
    const std::array<std::uint8_t, 2> partial_note{0x91, 60};
    const std::array<std::uint8_t, 4> finish_running{0xf8, 100, 61, 0};
    const std::array<std::uint8_t, 6> poly_pressure_then_off{
        0xa2, 64, 77, 0x81, 60, 45};
    const std::array<std::uint8_t, 12> other_midi{
        0xd3, 88, 0xc4, 12, 0xf1, 7, 0xf2, 2, 3, 0xf3, 4, 0xf6};
    const std::array<std::uint8_t, 4> sysex_start{0xf0, 0x7d, 1, 0xf8};
    const std::array<std::uint8_t, 9> sysex_end_and_notes{
        2, 3, 0xf7, 0x90, 62, 70, 0x80, 62, 0};
    const std::array<std::uint8_t, 5> truncated_message{0xa2, 64, 0x91, 60, 100};
    const std::array<std::uint32_t, 2> ump_sysex_start{0x31130001U, 0x02030000U};
    const std::array<std::uint32_t, 2> ump_sysex_end{0x33320000U, 0x04050000U};
    const std::array<std::uint32_t, 4> ump_sysex8{0x50110001U, 0x02030405U,
                                                  0x06000000U, 0x00000000U};
    const std::array<std::uint32_t, 2> ump_poly_pressure{0x40a03c00U, 0x12345678U};
    const std::array<std::uint32_t, 2> ump_program_change{0x41c30000U, 0x00000007U};
    const std::array<std::uint32_t, 2> ump_channel_pressure{0x42d40000U, 0x76543210U};
    const std::array<std::uint32_t, 2> ump_note_on{0x40903c00U, 0xffff0000U};
    const std::array<std::uint32_t, 2> ump_note_off{0x40803c00U, 0x40000000U};
    const std::array<std::uint32_t, 1> ump_system_realtime{0x10f80000U};
    const std::array<std::uint32_t, 1> truncated_ump{0x31130001U};

    static void state_changed(void* userdata, pw_stream_state, pw_stream_state state,
                              const char* error) {
        auto& self = *static_cast<Sender*>(userdata);
        if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING)
            self.ready.store(true, std::memory_order_release);
        if (state == PW_STREAM_STATE_STREAMING)
            self.streaming.store(true, std::memory_order_release);
        else if (state == PW_STREAM_STATE_ERROR) {
            self.failed.store(true, std::memory_order_release);
            if (error != nullptr)
                std::fprintf(stderr, "MIDI source stream error: %s\n", error);
        }
        if (self.loop != nullptr)
            pw_thread_loop_signal(self.loop, false);
    }

    static void io_changed(void* userdata, std::uint32_t id, void* area, std::uint32_t size) {
        auto& self = *static_cast<Sender*>(userdata);
        if (id == SPA_IO_Position) {
            const auto* position = area != nullptr && size >= sizeof(spa_io_position)
                ? static_cast<const spa_io_position*>(area) : nullptr;
            self.position.store(position, std::memory_order_release);
        }
    }

    static void process(void* userdata) {
        auto& self = *static_cast<Sender*>(userdata);
        pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream);
        if (pw_buffer == nullptr)
            return;
        spa_buffer* buffer = pw_buffer->buffer;
        if (buffer == nullptr || buffer->n_datas == 0 || buffer->datas == nullptr ||
            buffer->datas[0].data == nullptr || buffer->datas[0].chunk == nullptr) {
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        auto& data = buffer->datas[0];
        auto& chunk = *data.chunk;
        chunk.offset = 0;
        chunk.size = 0;
        chunk.stride = 1;
        pw_buffer->size = 0;
        bool send_pattern = false;
        if (const auto* position = self.position.load(std::memory_order_acquire)) {
            std::uint32_t rate = kDefaultRate;
            if (position->clock.rate.num != 0 && position->clock.rate.denom != 0)
                rate = position->clock.rate.denom / position->clock.rate.num;
            const std::uint64_t interval_frames =
                (static_cast<std::uint64_t>(rate) * self.interval_ms) / 1000U;
            if (self.messages_sent == 0 || position->clock.position >= self.next_send_frame) {
                send_pattern = true;
                self.next_send_frame = position->clock.position + interval_frames;
            }
        } else {
            const std::uint64_t interval_frames =
                (static_cast<std::uint64_t>(kDefaultRate) * self.interval_ms) / 1000U;
            if (self.messages_sent == 0 || self.fallback_frames >= interval_frames) {
                send_pattern = true;
                self.fallback_frames = 0;
            }
            self.fallback_frames += kCycleFallback;
        }
        if (send_pattern) {
            spa_pod_builder builder = SPA_POD_BUILDER_INIT(data.data, data.maxsize);
            spa_pod_frame sequence_frame{};
            if (spa_pod_builder_push_sequence(&builder, &sequence_frame, 0) >= 0) {
                const auto append = [&builder](std::uint32_t offset, std::uint32_t type,
                                               const auto& bytes) {
                    if (spa_pod_builder_control(&builder, offset, type) < 0)
                        return false;
                    return spa_pod_builder_bytes(
                        &builder, bytes.data(), bytes.size() * sizeof(bytes[0])) >= 0;
                };
                bool success = false;
                if (self.flood_count != 0) {
                    const std::size_t suffix = self.pattern == Pattern::saturatedF4 ||
                                               self.pattern == Pattern::saturatedF5 ? 2U : 0U;
                    if (self.pattern == Pattern::saturatedF4)
                        self.flood_bytes[static_cast<std::size_t>(self.flood_count) * 3U] = 0xf4U;
                    if (self.pattern == Pattern::saturatedF5)
                        self.flood_bytes[static_cast<std::size_t>(self.flood_count) * 3U] = 0xf5U;
                    if (suffix != 0)
                        self.flood_bytes[static_cast<std::size_t>(self.flood_count) * 3U + 1U] = 0xf6U;
                    success = spa_pod_builder_control(&builder, 4, SPA_CONTROL_Midi) >= 0 &&
                        spa_pod_builder_bytes(&builder, self.flood_bytes.data(),
                                              static_cast<std::size_t>(self.flood_count) * 3U + suffix) >= 0;
                } else if (self.pattern == Pattern::mixed) {
                    success = append(4, SPA_CONTROL_Midi, self.partial_note) &&
                        append(8, SPA_CONTROL_Midi, self.finish_running) &&
                        append(12, SPA_CONTROL_Midi, self.poly_pressure_then_off) &&
                        append(16, SPA_CONTROL_Midi, self.other_midi) &&
                        append(20, SPA_CONTROL_Midi, self.sysex_start) &&
                        append(24, SPA_CONTROL_Midi, self.sysex_end_and_notes);
                } else if (self.pattern == Pattern::ump) {
                    success = append(4, SPA_CONTROL_UMP, self.ump_sysex_start) &&
                        append(8, SPA_CONTROL_UMP, self.ump_sysex_end) &&
                        append(12, SPA_CONTROL_UMP, self.ump_sysex8) &&
                        append(16, SPA_CONTROL_UMP, self.ump_system_realtime) &&
                        append(20, SPA_CONTROL_UMP, self.ump_poly_pressure) &&
                        append(24, SPA_CONTROL_UMP, self.ump_program_change) &&
                        append(28, SPA_CONTROL_UMP, self.ump_channel_pressure) &&
                        append(32, SPA_CONTROL_UMP, self.ump_note_on) &&
                        append(36, SPA_CONTROL_UMP, self.ump_note_off);
                } else if (self.pattern == Pattern::malformed) {
                    success = append(4, SPA_CONTROL_Midi, self.truncated_message);
                } else if (self.pattern == Pattern::truncatedUmp) {
                    success = append(4, SPA_CONTROL_UMP, self.truncated_ump);
                } else if (self.pattern == Pattern::controls) {
                    success = append(4, SPA_CONTROL_Midi, self.cc_one) &&
                        append(8, SPA_CONTROL_Midi, self.pitch);
                } else {
                    success = append(4, SPA_CONTROL_Midi, self.note_on) &&
                        append(8, SPA_CONTROL_Midi, self.sustain_on) &&
                        append(16, SPA_CONTROL_Midi, self.cc_one) &&
                        append(24, SPA_CONTROL_Midi, self.pitch) &&
                        append(48, SPA_CONTROL_Midi, self.note_off) &&
                        append(56, SPA_CONTROL_Midi, self.zero_velocity_off) &&
                        append(64, SPA_CONTROL_Midi, self.sustain_off) &&
                        append(80, SPA_CONTROL_Midi, self.all_notes_off) &&
                        append(88, SPA_CONTROL_Midi, self.all_sound_off);
                }
                spa_pod_builder_pop(&builder, &sequence_frame);
                if (success && builder.state.offset <= data.maxsize) {
                    chunk.size = static_cast<std::uint32_t>(builder.state.offset);
                    pw_buffer->size = chunk.size;
                    ++self.messages_sent;
                } else {
                    self.failed.store(true, std::memory_order_release);
                }
            } else {
                self.failed.store(true, std::memory_order_release);
            }
        }
        (void)pw_stream_queue_buffer(self.stream, pw_buffer);
    }

    bool start() {
        loop = pw_thread_loop_new("divisi-midi-test-source", nullptr);
        if (loop == nullptr)
            return false;
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context == nullptr)
            return false;
        core = pw_context_connect(context, nullptr, 0);
        if (core == nullptr)
            return false;
        auto* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Midi",
            PW_KEY_MEDIA_CATEGORY, "Playback",
            PW_KEY_MEDIA_ROLE, "Music",
            PW_KEY_NODE_NAME, node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, "Divisi private software MIDI source",
            nullptr);
        if (properties == nullptr)
            return false;
        stream = pw_stream_new(core, node_name.c_str(), properties);
        if (stream == nullptr)
            return false;
        static const pw_stream_events events = [] {
            pw_stream_events result{};
            result.version = PW_VERSION_STREAM_EVENTS;
            result.state_changed = &Sender::state_changed;
            result.io_changed = &Sender::io_changed;
            result.process = &Sender::process;
            return result;
        }();
        pw_stream_add_listener(stream, &listener, &events, this);

        std::array<std::byte, 512> pod_storage{};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
        spa_pod_frame format_frame{};
        if (spa_pod_builder_push_object(&builder, &format_frame,
                                        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat) < 0)
            return false;
        const int add_result = spa_pod_builder_add(&builder,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_application),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_control),
            SPA_FORMAT_CONTROL_types, SPA_POD_CHOICE_FLAGS_Int(kControlMask), 0);
        const auto* format = static_cast<const spa_pod*>(
            spa_pod_builder_pop(&builder, &format_frame));
        if (add_result < 0 || format == nullptr)
            return false;
        const spa_pod* params[] = {format};
        if (params[0] == nullptr)
            return false;
        const int result = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_MAP_BUFFERS |
                                        PW_STREAM_FLAG_RT_PROCESS |
                                        PW_STREAM_FLAG_DONT_RECONNECT),
            params, 1);
        if (result < 0 || pw_thread_loop_start(loop) < 0)
            return false;
        loop_started = true;

        pw_thread_loop_lock(loop);
        for (unsigned int attempt = 0; attempt < 10; ++attempt) {
            if (ready.load(std::memory_order_acquire)) {
                pw_thread_loop_unlock(loop);
                return true;
            }
            if (failed.load(std::memory_order_acquire))
                break;
            (void)pw_thread_loop_timed_wait(loop, 1);
        }
        pw_thread_loop_unlock(loop);
        return false;
    }

    void stop() noexcept {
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
    }
};

} // namespace

int main(int argc, char** argv) {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    if (private_server == nullptr || std::strcmp(private_server, "1") != 0) {
        std::fprintf(stderr, "refusing MIDI source outside tests/pipewire/run-private.sh\n");
        return 2;
    }

    Sender sender;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if ((argument == "--node-name" || argument == "--duration-ms" ||
             argument == "--interval-ms" || argument == "--flood-count" ||
             argument == "--pattern") && index + 1 >= argc) {
            std::fprintf(stderr, "missing value for %s\n", argument.c_str());
            return 2;
        }
        if (argument == "--node-name") {
            sender.node_name = argv[++index];
        } else if (argument == "--duration-ms") {
            sender.duration_ms = static_cast<std::uint32_t>(std::strtoul(argv[++index], nullptr, 10));
        } else if (argument == "--interval-ms") {
            sender.interval_ms = static_cast<std::uint32_t>(std::strtoul(argv[++index], nullptr, 10));
        } else if (argument == "--flood-count") {
            const auto count = std::strtoul(argv[++index], nullptr, 10);
            if (count == 0 || count > 1024) {
                std::fprintf(stderr, "flood count must be in 1..1024\n");
                return 2;
            }
            sender.flood_count = static_cast<std::uint32_t>(count);
        } else if (argument == "--pattern") {
            const std::string name = argv[++index];
            if (name == "mixed")
                sender.pattern = Pattern::mixed;
            else if (name == "ump")
                sender.pattern = Pattern::ump;
            else if (name == "malformed")
                sender.pattern = Pattern::malformed;
            else if (name == "truncated-ump")
                sender.pattern = Pattern::truncatedUmp;
            else if (name == "controls")
                sender.pattern = Pattern::controls;
            else if (name == "saturated-f4")
                sender.pattern = Pattern::saturatedF4;
            else if (name == "saturated-f5")
                sender.pattern = Pattern::saturatedF5;
            else {
                std::fprintf(stderr, "unknown MIDI pattern: %s\n", name.c_str());
                return 2;
            }
        } else if (argument == "--help") {
            std::printf("usage: %s [--node-name NAME] [--duration-ms N] [--interval-ms N] "
                        "[--flood-count N] [--pattern mixed|ump|malformed|truncated-ump|controls|"
                        "saturated-f4|saturated-f5]\n", argv[0]);
            std::printf("run under tests/pipewire/run-private.sh; emits MIDI on a silent source node\n");
            return 0;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argument.c_str());
            return 2;
        }
    }
    if (sender.interval_ms == 0 || sender.interval_ms > 60'000) {
        std::fprintf(stderr, "interval must be in 1..60000 ms\n");
        return 2;
    }
    for (std::uint32_t index = 0; index < sender.flood_count; ++index) {
        sender.flood_bytes[index * 3] = 0x99;
        sender.flood_bytes[index * 3 + 1] = static_cast<std::uint8_t>(index % 128U);
        sender.flood_bytes[index * 3 + 2] = 100;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    pw_init(nullptr, nullptr);
    if (!sender.start()) {
        std::fprintf(stderr, "could not start private PipeWire MIDI source\n");
        sender.stop();
        pw_deinit();
        return 1;
    }

    const auto start = std::chrono::steady_clock::now();
    while (stop_requested == 0 && !sender.failed.load(std::memory_order_acquire)) {
        if (sender.duration_ms != 0 &&
            std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(sender.duration_ms))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    sender.stop();
    pw_deinit();
    if (sender.failed.load(std::memory_order_acquire))
        return 1;
    std::printf("private MIDI source '%s' sent %llu patterns\n", sender.node_name.c_str(),
                static_cast<unsigned long long>(sender.messages_sent));
    return 0;
}
