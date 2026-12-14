#include <pipewire/keys.h>
#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/node/io.h>
#include <spa/param/audio/raw.h>
#include <spa/param/format.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/vararg.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint32_t kDefaultImpulseIntervalMs = 250;
constexpr double kPi = 3.141592653589793238462643383279502884;
volatile std::sig_atomic_t stop_requested = 0;

enum class Signal : std::uint8_t { composite, tones, impulses, silence };

void on_signal(int) { stop_requested = 1; }

bool env_is(const char* name, std::string_view expected) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && std::string_view(value) == expected;
}

bool private_fixture_is_valid() {
    if (!env_is("DIVISI_PRIVATE_PIPEWIRE", "1") ||
        !env_is("DIVISI_PRIVATE_BUS", "1") ||
        !env_is("PIPEWIRE_REMOTE", "pipewire-0"))
        return false;
    if (std::getenv("PIPEWIRE_CORE") != nullptr ||
        std::getenv("PIPEWIRE_CONFIG_DIR") != nullptr ||
        std::getenv("PIPEWIRE_CONFIG_PREFIX") != nullptr ||
        std::getenv("PIPEWIRE_CONFIG_NAME") != nullptr)
        return false;

    const char* root_value = std::getenv("DIVISI_PRIVATE_ROOT");
    const char* runtime_value = std::getenv("PIPEWIRE_RUNTIME_DIR");
    const char* xdg_runtime_value = std::getenv("XDG_RUNTIME_DIR");
    if (root_value == nullptr || runtime_value == nullptr || xdg_runtime_value == nullptr)
        return false;

    std::error_code error;
    const auto root = std::filesystem::canonical(root_value, error);
    if (error)
        return false;
    const auto expected_runtime = std::filesystem::canonical(root / "runtime", error);
    if (error)
        return false;
    const auto pipewire_runtime = std::filesystem::canonical(runtime_value, error);
    if (error || pipewire_runtime != expected_runtime)
        return false;
    const auto xdg_runtime = std::filesystem::canonical(xdg_runtime_value, error);
    if (error || xdg_runtime != expected_runtime)
        return false;

    const auto config = root / "pipewire.conf";
    const auto wireplumber_config = root / "wireplumber.conf";
    const auto socket = expected_runtime / "pipewire-0";
    if (!std::filesystem::is_regular_file(config, error) || error)
        return false;
    error.clear();
    if (!std::filesystem::is_regular_file(wireplumber_config, error) || error)
        return false;
    error.clear();
    if (!std::filesystem::is_socket(socket, error) || error)
        return false;

    // run-private.sh generates a no-device graph with only the software null sink.
    std::ifstream config_file(config);
    std::ifstream wireplumber_config_file(wireplumber_config);
    if (!config_file || !wireplumber_config_file)
        return false;
    const std::string contents((std::istreambuf_iterator<char>(config_file)),
                               std::istreambuf_iterator<char>());
    const std::string wireplumber_contents(
        (std::istreambuf_iterator<char>(wireplumber_config_file)),
        std::istreambuf_iterator<char>());
    return contents.find("minimal.use-udev = false") != std::string::npos &&
           contents.find("minimal.use-pulse = false") != std::string::npos &&
           contents.find("factory.name = support.null-audio-sink") != std::string::npos &&
           contents.find("node.name = divisi-test-sink") != std::string::npos &&
           wireplumber_contents.find("wants = []") != std::string::npos;
}

bool parse_unsigned(std::string_view text, std::uint32_t& value) noexcept {
    if (text.empty())
        return false;
    std::uint32_t parsed{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        return false;
    value = parsed;
    return true;
}

bool parse_float(std::string_view text, float& value) {
    if (text.empty())
        return false;
    const std::string owned(text);
    char* end = nullptr;
    errno = 0;
    const float parsed = std::strtof(owned.c_str(), &end);
    if (errno != 0 || end != owned.c_str() + owned.size() || !std::isfinite(parsed))
        return false;
    value = parsed;
    return true;
}

struct AudioSender {
    std::string node_name{"divisi-test-audio-source"};
    Signal signal{Signal::composite};
    std::uint32_t duration_ms{};
    std::uint32_t interval_ms{kDefaultImpulseIntervalMs};
    std::uint32_t left_hz{220};
    std::uint32_t right_hz{440};
    float amplitude{0.2F};

    pw_thread_loop* loop{};
    pw_context* context{};
    pw_core* core{};
    pw_stream* stream{};
    spa_hook listener{};
    bool loop_started{};
    std::atomic<bool> ready{};
    std::atomic<int> failure_code{};
    std::atomic<bool> failed{};
    std::atomic<const spa_io_position*> position{};
    std::uint64_t frames_written{};
    std::uint64_t stream_origin_frame{};
    bool origin_set{};

    static void state_changed(void* userdata, pw_stream_state, pw_stream_state state,
                              const char* error_text) {
        auto& self = *static_cast<AudioSender*>(userdata);
        if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING)
            self.ready.store(true, std::memory_order_release);
        if (state == PW_STREAM_STATE_ERROR) {
            self.failure_code.store(5, std::memory_order_release);
            self.failed.store(true, std::memory_order_release);
            if (error_text != nullptr)
                std::fprintf(stderr, "audio source stream error: %s\n", error_text);
        }
        if (self.loop != nullptr)
            pw_thread_loop_signal(self.loop, false);
    }

    static void io_changed(void* userdata, std::uint32_t id, void* area, std::uint32_t size) {
        auto& self = *static_cast<AudioSender*>(userdata);
        if (id != SPA_IO_Position)
            return;
        const auto* position = area != nullptr && size >= sizeof(spa_io_position)
            ? static_cast<const spa_io_position*>(area) : nullptr;
        self.position.store(position, std::memory_order_release);
    }


    [[nodiscard]] float tone_sample(std::uint64_t frame, std::uint32_t frequency) const noexcept {
        const auto cycles = ((frame % kSampleRate) * frequency) % kSampleRate;
        const double phase = (2.0 * kPi * static_cast<double>(cycles)) / kSampleRate;
        return amplitude * static_cast<float>(std::sin(phase));
    }

    static void process(void* userdata) {
        auto& self = *static_cast<AudioSender*>(userdata);
        pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream);
        if (pw_buffer == nullptr)
            return;
        spa_buffer* buffer = pw_buffer->buffer;
        if (buffer == nullptr || buffer->n_datas != 2 || buffer->datas == nullptr) {
            self.failure_code.store(1, std::memory_order_release);
            self.failed.store(true, std::memory_order_release);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        auto& left = buffer->datas[0];
        auto& right = buffer->datas[1];
        if (left.data == nullptr || right.data == nullptr || left.chunk == nullptr ||
            right.chunk == nullptr || left.maxsize < sizeof(float) ||
            right.maxsize < sizeof(float)) {
            self.failure_code.store(2, std::memory_order_release);
            self.failed.store(true, std::memory_order_release);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        const std::uint64_t capacity = std::min(left.maxsize, right.maxsize) / sizeof(float);
        const std::uint64_t frames = pw_buffer->requested == 0
            ? capacity : std::min(pw_buffer->requested, capacity);
        if (frames == 0) {
            self.failure_code.store(3, std::memory_order_release);
            self.failed.store(true, std::memory_order_release);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        auto* left_samples = static_cast<float*>(left.data);
        auto* right_samples = static_cast<float*>(right.data);
        const auto* position = self.position.load(std::memory_order_acquire);
        const std::uint64_t graph_frame = position == nullptr
            ? self.frames_written : position->clock.position;
        if (!self.origin_set) {
            self.stream_origin_frame = graph_frame;
            self.origin_set = true;
        }
        const std::uint64_t interval_frames =
            (static_cast<std::uint64_t>(kSampleRate) * self.interval_ms) / 1000U;
        const bool use_tones = self.signal == Signal::composite || self.signal == Signal::tones;
        const bool use_impulses = self.signal == Signal::composite || self.signal == Signal::impulses;

        for (std::uint64_t frame = 0; frame < frames; ++frame) {
            const std::uint64_t absolute_frame = graph_frame + frame;
            float left_value = use_tones ? self.tone_sample(absolute_frame, self.left_hz) : 0.0F;
            float right_value = use_tones ? self.tone_sample(absolute_frame, self.right_hz) : 0.0F;
            if (use_impulses && absolute_frame >= self.stream_origin_frame &&
                interval_frames != 0 &&
                (absolute_frame - self.stream_origin_frame) % interval_frames == 0) {
                left_value += 0.75F;
                right_value -= 0.65F;
            }
            left_samples[frame] = left_value;
            right_samples[frame] = right_value;
        }

        const auto byte_count = static_cast<std::uint32_t>(frames * sizeof(float));
        left.chunk->offset = 0;
        left.chunk->size = byte_count;
        left.chunk->stride = sizeof(float);
        right.chunk->offset = 0;
        right.chunk->size = byte_count;
        right.chunk->stride = sizeof(float);
        pw_buffer->size = frames;
        self.frames_written += frames;
        (void)pw_stream_queue_buffer(self.stream, pw_buffer);
    }

    bool start() {
        loop = pw_thread_loop_new("divisi-audio-test-source", nullptr);
        if (loop == nullptr)
            return false;
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context == nullptr)
            return false;
        core = pw_context_connect(context, nullptr, 0);
        if (core == nullptr)
            return false;

        auto* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Test",
            PW_KEY_MEDIA_CLASS, "Audio/Source",
            PW_KEY_NODE_NAME, node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, "Divisi private deterministic stereo test source",
            PW_KEY_NODE_ALWAYS_PROCESS, "true",
            PW_KEY_NODE_VIRTUAL, "true",
            PW_KEY_TARGET_OBJECT, "divisi-test-sink",
            PW_KEY_NODE_GROUP, "divisi-test-clock",
            "audio.channels", "2",
            "audio.position", "FL,FR",
            nullptr);
        if (properties == nullptr)
            return false;
        stream = pw_stream_new(core, node_name.c_str(), properties);
        if (stream == nullptr)
            return false;

        static const pw_stream_events events = [] {
            pw_stream_events result{};
            result.version = PW_VERSION_STREAM_EVENTS;
            result.state_changed = &AudioSender::state_changed;
            result.io_changed = &AudioSender::io_changed;
            result.process = &AudioSender::process;
            return result;
        }();
        pw_stream_add_listener(stream, &listener, &events, this);

        std::array<std::byte, 1024> pod_storage{};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
        spa_pod_frame format_frame{};
        if (spa_pod_builder_push_object(&builder, &format_frame,
                                        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat) < 0)
            return false;
        const std::array<std::uint32_t, 2> channel_positions{
            SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR};
        const int add_result = spa_pod_builder_add(&builder,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_AUDIO_format, SPA_POD_Id(SPA_AUDIO_FORMAT_F32P),
            SPA_FORMAT_AUDIO_rate, SPA_POD_Int(kSampleRate),
            SPA_FORMAT_AUDIO_channels, SPA_POD_Int(2),
            SPA_FORMAT_AUDIO_position,
                SPA_POD_Array(sizeof(std::uint32_t), SPA_TYPE_Id,
                              channel_positions.size(), channel_positions.data()));
        const auto* format = static_cast<const spa_pod*>(
            spa_pod_builder_pop(&builder, &format_frame));
        if (add_result < 0 || format == nullptr)
            return false;
        const spa_pod* params[] = {format};
        const int connect_result = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                        PW_STREAM_FLAG_MAP_BUFFERS |
                                        PW_STREAM_FLAG_RT_PROCESS |
                                        PW_STREAM_FLAG_DONT_RECONNECT |
                                        PW_STREAM_FLAG_NO_CONVERT),
            params, 1);
        if (connect_result < 0 || pw_thread_loop_start(loop) < 0)
            return false;
        loop_started = true;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        pw_thread_loop_lock(loop);
        while (std::chrono::steady_clock::now() < deadline &&
               !failed.load(std::memory_order_acquire) &&
               !ready.load(std::memory_order_acquire)) {
            (void)pw_thread_loop_timed_wait(loop, 1);
        }
        const bool started = ready.load(std::memory_order_acquire) &&
                             !failed.load(std::memory_order_acquire);
        pw_thread_loop_unlock(loop);
        return started;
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

void print_usage(const char* executable) {
    std::printf("usage: %s [--node-name NAME] [--duration-ms N] [--interval-ms N] "
                "[--signal composite|tones|impulses|silence] [--left-hz N] "
                "[--right-hz N] [--amplitude FLOAT]\n", executable);
    std::printf("Run only through tests/pipewire/run-private.sh; emits a private "
                "48 kHz F32P FL/FR Audio/Source.\n");
}

bool parse_arguments(int argc, char** argv, AudioSender& sender) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        const bool takes_value = argument == "--node-name" || argument == "--duration-ms" ||
            argument == "--interval-ms" || argument == "--signal" ||
            argument == "--left-hz" || argument == "--right-hz" ||
            argument == "--amplitude";
        if (!takes_value || index + 1 >= argc) {
            std::fprintf(stderr, "unknown or incomplete argument: %.*s\n",
                         static_cast<int>(argument.size()), argument.data());
            return false;
        }
        const std::string_view value(argv[++index]);
        std::uint32_t integer{};
        if (argument == "--node-name") {
            if (value.empty() || value.size() > 128)
                return false;
            sender.node_name.assign(value);
        } else if (argument == "--duration-ms") {
            if (!parse_unsigned(value, integer) || integer > 3'600'000)
                return false;
            sender.duration_ms = integer;
        } else if (argument == "--interval-ms") {
            if (!parse_unsigned(value, integer) || integer == 0 || integer > 60'000)
                return false;
            sender.interval_ms = integer;
        } else if (argument == "--left-hz" || argument == "--right-hz") {
            if (!parse_unsigned(value, integer) || integer == 0 || integer > 20'000)
                return false;
            (argument == "--left-hz" ? sender.left_hz : sender.right_hz) = integer;
        } else if (argument == "--amplitude") {
            if (!parse_float(value, sender.amplitude) || sender.amplitude <= 0.0F ||
                sender.amplitude > 0.5F)
                return false;
        } else if (argument == "--signal") {
            if (value == "composite")
                sender.signal = Signal::composite;
            else if (value == "tones")
                sender.signal = Signal::tones;
            else if (value == "impulses")
                sender.signal = Signal::impulses;
            else if (value == "silence")
                sender.signal = Signal::silence;
            else
                return false;
        }
    }
    return sender.left_hz != sender.right_hz;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        print_usage(argv[0]);
        return 0;
    }
    if (!private_fixture_is_valid()) {
        std::fprintf(stderr,
            "refusing audio source outside tests/pipewire/run-private.sh private graph/runtime\n");
        return 2;
    }

    AudioSender sender;
    if (!parse_arguments(argc, argv, sender)) {
        print_usage(argv[0]);
        return 2;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    // This executable refuses non-private graphs above; route its output only to
    // the private silent sink so the synthetic source shares the playback clock.
    if (::setenv("PIPEWIRE_AUTOCONNECT", "1", 1) != 0) {
        std::perror("could not enable autoconnect to the private PipeWire sink");
        return 1;
    }
    pw_init(nullptr, nullptr);
    if (!sender.start()) {
        std::fprintf(stderr, "could not start private PipeWire stereo audio source\n");
        sender.stop();
        pw_deinit();
        return 1;
    }

    std::printf("private audio source '%s' ready: Audio/Source F32P FL/FR, %u Hz\n",
                sender.node_name.c_str(), kSampleRate);
    std::fflush(stdout);
    const auto start_time = std::chrono::steady_clock::now();
    while (stop_requested == 0 && !sender.failed.load(std::memory_order_acquire)) {
        if (sender.duration_ms != 0 &&
            std::chrono::steady_clock::now() - start_time >=
                std::chrono::milliseconds(sender.duration_ms))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    sender.stop();
    pw_deinit();
    if (sender.failed.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "audio source callback failed (reason %d; frames=%llu)\n",
                     sender.failure_code.load(std::memory_order_acquire),
                     static_cast<unsigned long long>(sender.frames_written));
        return 1;
    }
    std::printf("private audio source '%s' stopped after %llu frames\n", sender.node_name.c_str(),
                static_cast<unsigned long long>(sender.frames_written));
    return 0;
}
