#include <divisi/audio_input.hpp>
#include <divisi/pipewire.hpp>
#include <pipewire/keys.h>
#include <pipewire/node.h>

#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/utils/dict.h>


#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cerrno>

#include <spawn.h>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::size_t kCapturedCapacity = 32'768;

static_assert(std::is_trivially_copyable_v<divisi::AudioCycle>);
static_assert(std::is_trivially_copyable_v<divisi::AudioInputBlock>);
static_assert(std::is_standard_layout_v<divisi::AudioCycle>);
static_assert(std::is_standard_layout_v<divisi::AudioInputBlock>);


struct ChildProcess {
    pid_t pid{-1};

    ~ChildProcess() { stop(); }

    void stop() noexcept {
        if (pid <= 0)
            return;
        (void)kill(pid, SIGTERM);
        int status{};
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        pid = -1;
    }
};

bool private_graph_enabled() noexcept {
    const char* private_graph = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    return private_graph != nullptr && std::strcmp(private_graph, "1") == 0;
}
bool property_is_true(const char* value) noexcept {
    return value != nullptr && (std::strcmp(value, "true") == 0 ||
                                std::strcmp(value, "1") == 0);
}


bool start_audio_sender(ChildProcess& child, const char* signal = "tones",
                        const char* node_name = "divisi-test-audio-source") {
    const char* sender_path = std::getenv("DIVISI_PRIVATE_AUDIO_SENDER");
    if (sender_path == nullptr || sender_path[0] == 0)
        return false;
    std::array<char*, 8> arguments{};
    arguments[0] = const_cast<char*>(sender_path);
    arguments[1] = const_cast<char*>("--node-name");
    arguments[2] = const_cast<char*>(node_name);
    arguments[3] = const_cast<char*>("--duration-ms");
    arguments[4] = const_cast<char*>("10000");
    arguments[5] = const_cast<char*>("--signal");
    arguments[6] = const_cast<char*>(signal);
    arguments[7] = nullptr;
    return posix_spawn(&child.pid, sender_path, nullptr, nullptr, arguments.data(), environ) == 0;
}

bool wait_for_source(divisi::AudioInputSource& source,
                     const char* node_name = "divisi-test-audio-source") {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto sources = divisi::AudioInput::enumerate_sources();
        const auto found = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return item.name == node_name;
        });
        if (found != sources.end()) {
            source = *found;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

struct CaptureNodePolicy {
    bool found{};
    bool target_matches{};
    bool no_fallback{};
    bool no_move{};
    bool does_not_follow_default{};
    bool does_not_linger{};
    bool no_reconnect{};
    std::string target_value;
    std::string fallback_value;
    std::string move_value;
    std::string follow_default_value;
    std::string linger_value;
    std::string reconnect_value;
    std::string properties_dump;


};
bool property_is_false(const char* value) noexcept {
    return value != nullptr && (std::strcmp(value, "false") == 0 ||
                                std::strcmp(value, "0") == 0);
}

void record_capture_properties(CaptureNodePolicy& policy, const spa_dict* props,
                               const std::string& source_serial) {
    if (props == nullptr)
        return;
    const char* target = spa_dict_lookup(props, PW_KEY_TARGET_OBJECT);
    const char* fallback = spa_dict_lookup(props, "node.dont-fallback");
    const char* move = spa_dict_lookup(props, "node.dont-move");
    const char* follow_default =
        spa_dict_lookup(props, "node.follow-default-target");
    const char* linger = spa_dict_lookup(props, "node.linger");
    const char* reconnect = spa_dict_lookup(props, PW_KEY_NODE_DONT_RECONNECT);
    policy.found = true;
    policy.target_matches =
        target != nullptr && std::strcmp(target, source_serial.c_str()) == 0;
    policy.no_fallback = property_is_true(fallback);
    policy.no_move = property_is_true(move);
    policy.does_not_follow_default = property_is_false(follow_default);
    policy.does_not_linger = property_is_false(linger);
    policy.no_reconnect = property_is_true(reconnect);
    policy.target_value = target == nullptr ? "<missing>" : target;
    policy.fallback_value = fallback == nullptr ? "<missing>" : fallback;
    policy.move_value = move == nullptr ? "<missing>" : move;
    policy.follow_default_value =
        follow_default == nullptr ? "<missing>" : follow_default;
    policy.linger_value = linger == nullptr ? "<missing>" : linger;
    policy.reconnect_value = reconnect == nullptr ? "<missing>" : reconnect;
    policy.properties_dump.clear();
    try {
        for (std::uint32_t index = 0;
             index < props->n_items && policy.properties_dump.size() < 2'048; ++index) {
            const auto& item = props->items[index];
            if (item.key == nullptr)
                continue;
            policy.properties_dump.append(item.key);
            policy.properties_dump.push_back('=');
            if (item.value != nullptr)
                policy.properties_dump.append(item.value);
            policy.properties_dump.push_back(';');
        }
    } catch (...) {
    }
}

CaptureNodePolicy inspect_capture_node_policy(const std::string& source_serial) {
    struct RegistryState {
        pw_thread_loop* loop{};
        pw_registry* registry{};
        pw_node* node{};
        std::uint32_t node_id{PW_ID_ANY};
        spa_hook registry_listener{};
        spa_hook core_listener{};
        spa_hook node_listener{};
        CaptureNodePolicy policy;
        std::string source_serial;
        int sync_sequence{};
        bool synced{};
        bool node_info_received{};
    } state;
    state.source_serial = source_serial;

    static const pw_registry_events registry_events = [] {
        pw_registry_events result{};
        result.version = PW_VERSION_REGISTRY_EVENTS;
        result.global = [](void* userdata, std::uint32_t global_id, std::uint32_t,
                           const char* type, std::uint32_t, const spa_dict* props) {
            if (type == nullptr || props == nullptr ||
                std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
                return;
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            if (name == nullptr || std::strcmp(name, "divisi-audio-input") != 0)
                return;
            auto& current = *static_cast<RegistryState*>(userdata);
            current.node_id = global_id;
            try {
                record_capture_properties(current.policy, props, current.source_serial);
            } catch (...) {
            }
        };
        return result;
    }();
    static const pw_core_events core_events = [] {
        pw_core_events result{};
        result.version = PW_VERSION_CORE_EVENTS;
        result.done = [](void* userdata, std::uint32_t id, int sequence) {
            auto& current = *static_cast<RegistryState*>(userdata);
            if (id == PW_ID_CORE && sequence == current.sync_sequence) {
                current.synced = true;
                pw_thread_loop_signal(current.loop, false);
            }
        };
        return result;
    }();
    static const pw_node_events node_events = [] {
        pw_node_events result{};
        result.version = PW_VERSION_NODE_EVENTS;
        result.info = [](void* userdata, const pw_node_info* info) {
            auto& current = *static_cast<RegistryState*>(userdata);
            if (info != nullptr) {
                try {
                    record_capture_properties(current.policy, info->props,
                                              current.source_serial);
                } catch (...) {
                }
                current.node_info_received = true;
                pw_thread_loop_signal(current.loop, false);
            }
        };
        return result;
    }();

    state.loop = pw_thread_loop_new("divisi-audio-policy-test", nullptr);
    if (state.loop == nullptr)
        return state.policy;
    pw_context* context = pw_context_new(pw_thread_loop_get_loop(state.loop), nullptr, 0);
    if (context == nullptr) {
        pw_thread_loop_destroy(state.loop);
        return state.policy;
    }
    pw_core* core = pw_context_connect(context, nullptr, 0);
    if (core == nullptr) {
        pw_context_destroy(context);
        pw_thread_loop_destroy(state.loop);
        return state.policy;
    }
    pw_core_add_listener(core, &state.core_listener, &core_events, &state);
    state.registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (state.registry == nullptr) {
        pw_core_disconnect(core);
        pw_context_destroy(context);
        pw_thread_loop_destroy(state.loop);
        return state.policy;
    }
    pw_registry_add_listener(state.registry, &state.registry_listener,
                             &registry_events, &state);

    if (pw_thread_loop_start(state.loop) >= 0) {
        pw_thread_loop_lock(state.loop);
        state.sync_sequence = pw_core_sync(core, PW_ID_CORE, 0);
        for (unsigned int attempt = 0; attempt < 10 && !state.synced; ++attempt)
            (void)pw_thread_loop_timed_wait(state.loop, 1);
        if (state.node_id != PW_ID_ANY) {
            state.node = static_cast<pw_node*>(pw_registry_bind(
                state.registry, state.node_id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
            if (state.node != nullptr) {
                pw_node_add_listener(state.node, &state.node_listener, &node_events, &state);
                state.synced = false;
                state.node_info_received = false;
                state.sync_sequence = pw_core_sync(core, PW_ID_CORE, 0);
                for (unsigned int attempt = 0;
                     attempt < 10 && (!state.synced || !state.node_info_received); ++attempt)
                    (void)pw_thread_loop_timed_wait(state.loop, 1);
            }
        }
        pw_thread_loop_unlock(state.loop);
        pw_thread_loop_stop(state.loop);
    }
    spa_hook_remove(&state.node_listener);
    spa_hook_remove(&state.registry_listener);
    spa_hook_remove(&state.core_listener);
    if (state.node != nullptr)
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(state.node));
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(state.registry));
    pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_thread_loop_destroy(state.loop);
    return state.policy;
}


struct AudioCapture {
    std::array<std::array<float, kCapturedCapacity>, 2> samples{};
    std::atomic<std::size_t> frames{};
    std::atomic<std::uint64_t> callbacks{};
    std::atomic<std::uint64_t> timed_cycles{};
    std::atomic<std::uint32_t> sample_rate{};
    std::atomic<std::uint32_t> channel_count{};
    std::atomic<bool> bad_contract{};
    std::atomic<bool> invalid_time_observed{};
    std::atomic<std::uint32_t> last_cycle_flags{};
    std::atomic<std::uint32_t> last_clock_id{};
    std::atomic<std::uint32_t> last_graph_rate_num{};
    std::atomic<std::uint32_t> last_graph_rate_den{};
    std::atomic<std::uint64_t> last_cycle_position{};
    std::atomic<std::uint64_t> last_cycle_duration{};
    std::atomic<std::uint32_t> last_block_frames{};

    std::uint32_t expected_channels{2};
    bool graph_cycles_contiguous{true};
    bool have_graph_cycle{};
    std::uint32_t prior_clock_id{};
    std::uint64_t prior_position{};
    std::uint64_t prior_duration{};
};

bool capture_audio(void* userdata, const divisi::AudioInputBlock& block) noexcept {
    auto& capture = *static_cast<AudioCapture*>(userdata);
    capture.callbacks.fetch_add(1, std::memory_order_relaxed);
    capture.sample_rate.store(block.sampleRate, std::memory_order_relaxed);
    capture.channel_count.store(block.channels, std::memory_order_relaxed);
    capture.last_cycle_flags.store(block.cycle.flags, std::memory_order_relaxed);
    capture.last_clock_id.store(block.cycle.clockId, std::memory_order_relaxed);
    capture.last_graph_rate_num.store(block.cycle.rateNum, std::memory_order_relaxed);
    capture.last_graph_rate_den.store(block.cycle.rateDen, std::memory_order_relaxed);
    capture.last_cycle_position.store(block.cycle.position, std::memory_order_relaxed);
    capture.last_cycle_duration.store(block.cycle.duration, std::memory_order_relaxed);
    capture.last_block_frames.store(block.frames, std::memory_order_relaxed);

    const std::uint64_t expected_mask = (std::uint64_t{1} << capture.expected_channels) - 1;
    if (block.channels != capture.expected_channels || block.sampleRate != kSampleRate ||
        block.planes == nullptr || (block.validChannelMask & ~expected_mask) != 0) {
        capture.bad_contract.store(true, std::memory_order_relaxed);
    }
    if (block.planes == nullptr)
        return true;

    if (!divisi::has_audio_cycle_flag(block.cycle, divisi::AudioCycleFlag::position_valid)) {
        capture.invalid_time_observed.store(true, std::memory_order_relaxed);
    } else {
        capture.timed_cycles.fetch_add(1, std::memory_order_relaxed);

        if (block.cycle.duration != block.frames ||
            block.cycle.rateNum != kSampleRate || block.cycle.rateDen != 1) {
            capture.bad_contract.store(true, std::memory_order_relaxed);
        }

        if (capture.have_graph_cycle &&
            (block.cycle.clockId != capture.prior_clock_id ||
             block.cycle.position != capture.prior_position + capture.prior_duration))
            capture.graph_cycles_contiguous = false;
        capture.have_graph_cycle = true;
        capture.prior_clock_id = block.cycle.clockId;
        capture.prior_position = block.cycle.position;
        capture.prior_duration = block.cycle.duration;
    }

    if (block.frames == 0 || block.frames > kCapturedCapacity ||
        (block.validChannelMask & expected_mask) != expected_mask)
        return true;
    const auto written = capture.frames.load(std::memory_order_relaxed);
    const auto count = std::min<std::size_t>(block.frames, kCapturedCapacity - written);
    for (std::uint32_t channel = 0; channel < capture.expected_channels; ++channel) {
        if (block.planes[channel] == nullptr) {
            capture.bad_contract.store(true, std::memory_order_relaxed);
            return true;
        }
        std::copy_n(block.planes[channel], count, capture.samples[channel].begin() + written);
    }
    capture.frames.store(written + count, std::memory_order_release);
    return true;
}

bool wait_for_frames(const AudioCapture& capture, std::size_t minimum_frames) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < deadline) {
        if (capture.frames.load(std::memory_order_acquire) >= minimum_frames)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

std::size_t count_crossings(const float* samples, std::size_t count) {
    std::size_t crossings = 0;
    int prior_sign = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const float sample = samples[index];
        if (std::abs(sample) < 1.0e-5F)
            continue;
        const int sign = sample < 0.0F ? -1 : 1;
        if (prior_sign != 0 && sign != prior_sign)
            ++crossings;
        prior_sign = sign;
    }
    return crossings;
}

struct TimedOutputCapture {
    std::atomic<std::uint32_t> sample_rate{};
    std::atomic<std::uint64_t> callbacks{};
    std::atomic<std::uint64_t> valid_positions{};
    std::atomic<std::uint64_t> invalid_positions{};
    std::atomic<bool> invalid_timestamp{};
    bool graph_cycles_contiguous{true};
    bool have_graph_cycle{};
    std::uint32_t prior_clock_id{};
    std::uint64_t prior_position{};
    std::uint64_t prior_duration{};
};


bool capture_timed_output(void* userdata, float* left, float* right,
                          std::uint32_t frames, std::uint32_t sample_rate,
                          const divisi::AudioCycle& cycle) noexcept {
    auto& capture = *static_cast<TimedOutputCapture*>(userdata);
    capture.sample_rate.store(sample_rate, std::memory_order_relaxed);
    capture.callbacks.fetch_add(1, std::memory_order_relaxed);
    if (!divisi::has_audio_cycle_flag(cycle, divisi::AudioCycleFlag::position_valid)) {
        capture.invalid_positions.fetch_add(1, std::memory_order_relaxed);
    } else {
        capture.valid_positions.fetch_add(1, std::memory_order_relaxed);
        if (cycle.duration != frames || cycle.rateNum != sample_rate ||
            cycle.rateDen != 1)
            capture.invalid_timestamp.store(true, std::memory_order_relaxed);
        if (capture.have_graph_cycle &&
            (cycle.clockId != capture.prior_clock_id ||
             cycle.position != capture.prior_position + capture.prior_duration))
            capture.graph_cycles_contiguous = false;
        capture.have_graph_cycle = true;
        capture.prior_clock_id = cycle.clockId;
        capture.prior_position = cycle.position;
        capture.prior_duration = cycle.duration;
    }

    std::fill_n(left, frames, 0.0F);
    std::fill_n(right, frames, 0.0F);
    return true;
}

} // namespace

TEST_CASE("PipeWire audio input rejects timestamped cycles with mismatched SPA frame spans") {
    const auto flags = static_cast<std::uint32_t>(divisi::AudioCycleFlag::position_valid);
    const divisi::AudioCycle cycle{9, 1'024, 64, kSampleRate, 1, 0, flags};
    const std::array<std::uint32_t, 2> matching{64, 64};
    const std::array<std::uint32_t, 2> mismatching{64, 32};
    CHECK(divisi::detail::audio_input_frame_spans_match_cycle(
        cycle, std::span<const std::uint32_t>(matching)));
    CHECK_FALSE(divisi::detail::audio_input_frame_spans_match_cycle(
        cycle, std::span<const std::uint32_t>(mismatching)));
    CHECK(divisi::detail::audio_input_frame_spans_match_cycle(
        cycle, std::span<const std::uint32_t>{}));

    auto untimed = cycle;
    untimed.flags = 0;
    CHECK(divisi::detail::audio_input_frame_spans_match_cycle(
        untimed, std::span<const std::uint32_t>(mismatching)));
}

TEST_CASE("PipeWireAudioCapture: enumerates actual source serials and never falls back") {
    REQUIRE(private_graph_enabled());
    ChildProcess sender;
    REQUIRE(start_audio_sender(sender));

    divisi::AudioInputSource source;
    REQUIRE(wait_for_source(source));
    CHECK_FALSE(source.serial.empty());
    CHECK(source.channel_count == 2);

    const auto sources = divisi::AudioInput::enumerate_sources();
    CHECK(std::any_of(sources.begin(), sources.end(), [&](const auto& item) {
        return item.serial == source.serial && item.name == "divisi-test-audio-source";
    }));
    CHECK(std::none_of(sources.begin(), sources.end(), [](const auto& item) {
        return item.name.ends_with(".monitor") || item.name.starts_with("monitor.");
    }));

    AudioCapture capture;
    divisi::AudioInput input;
    const divisi::AudioInputConfig unavailable{
        .source_serial = source.serial + "-unavailable",
        .channels = {0},
        .sample_rate = kSampleRate,
    };
    CHECK_FALSE(input.start(unavailable, capture_audio, &capture));
    CHECK(input.state() == divisi::AudioInputState::error);
    CHECK(input.last_error().find("no fallback") != std::string::npos);
    CHECK(capture.callbacks.load(std::memory_order_relaxed) == 0);
    CHECK(input.stats().callbacks == 0);
    const divisi::AudioInputConfig unavailable_channel{
        .source_serial = source.serial,
        .channels = {2},
        .sample_rate = kSampleRate,
    };
    CHECK_FALSE(input.start(unavailable_channel, capture_audio, &capture));
    CHECK(input.state() == divisi::AudioInputState::error);
    CHECK(input.last_error().find("channel is not present") != std::string::npos);
    CHECK(capture.callbacks.load(std::memory_order_relaxed) == 0);

}

TEST_CASE("PipeWireAudioCapture: unplugged source cannot retarget a different serial") {
    REQUIRE(private_graph_enabled());
    ChildProcess selected_sender;
    REQUIRE(start_audio_sender(selected_sender, "tones"));
    divisi::AudioInputSource selected_source;
    REQUIRE(wait_for_source(selected_source));

    AudioCapture capture;
    capture.expected_channels = 1;
    divisi::AudioInput input;
    const divisi::AudioInputConfig config{
        .source_serial = selected_source.serial,
        .channels = {0},
        .sample_rate = kSampleRate,
    };
    REQUIRE_MESSAGE(input.start(config, capture_audio, &capture), input.last_error());
    REQUIRE(wait_for_frames(capture, 1024));
    const auto policy = inspect_capture_node_policy(selected_source.serial);
    REQUIRE(policy.found);
    INFO("target=" << policy.target_value
         << " fallback=" << policy.fallback_value
         << " move=" << policy.move_value
         << " follow-default=" << policy.follow_default_value
         << " linger=" << policy.linger_value
         << " reconnect=" << policy.reconnect_value);
    INFO("registry props=" << policy.properties_dump);
    CHECK(policy.target_matches);
    CHECK(policy.no_fallback);
    CHECK(policy.no_move);
    CHECK(policy.does_not_follow_default);
    CHECK(policy.does_not_linger);
    CHECK(policy.no_reconnect);


    ChildProcess other_sender;
    constexpr const char* other_name = "divisi-test-audio-source-other";
    REQUIRE(start_audio_sender(other_sender, "silence", other_name));
    divisi::AudioInputSource other_source;
    REQUIRE(wait_for_source(other_source, other_name));
    REQUIRE(other_source.serial != selected_source.serial);
    const auto callbacks_before_unplug = capture.callbacks.load(std::memory_order_acquire);

    selected_sender.stop();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (input.state() != divisi::AudioInputState::error &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(input.state() == divisi::AudioInputState::error);
    CHECK_FALSE(input.last_error().empty());
    const auto visible_sources = divisi::AudioInput::enumerate_sources();
    CHECK(std::any_of(visible_sources.begin(), visible_sources.end(), [&](const auto& item) {
        return item.serial == other_source.serial;
    }));

    input.stop();
    const auto callbacks_after_stop = capture.callbacks.load(std::memory_order_acquire);
    CHECK(callbacks_after_stop <= callbacks_before_unplug + 4);
}

TEST_CASE("PipeWireAudioCapture: preserves selected channel order, planar audio and graph time") {
    REQUIRE(private_graph_enabled());
    ChildProcess sender;
    REQUIRE(start_audio_sender(sender, "tones"));
    divisi::AudioInputSource source;
    REQUIRE(wait_for_source(source));

    AudioCapture stereo;
    stereo.expected_channels = 2;
    divisi::AudioInput input;
    const divisi::AudioInputConfig reverse_order{
        .source_serial = source.serial,
        .channels = {1, 0},
        .sample_rate = kSampleRate,
    };
    REQUIRE_MESSAGE(input.start(reverse_order, capture_audio, &stereo), input.last_error());
    REQUIRE(wait_for_frames(stereo, 8192));
    input.stop();
    CHECK(input.state() == divisi::AudioInputState::stopped);
    CHECK(stereo.sample_rate.load(std::memory_order_relaxed) == kSampleRate);
    CHECK(stereo.channel_count.load(std::memory_order_relaxed) == 2);
    INFO("input cycle flags=" << stereo.last_cycle_flags.load()
         << " clock=" << stereo.last_clock_id.load()
         << " pos=" << stereo.last_cycle_position.load()
         << " duration=" << stereo.last_cycle_duration.load()
         << " frames=" << stereo.last_block_frames.load()
         << " rate=" << stereo.last_graph_rate_num.load() << "/"
         << stereo.last_graph_rate_den.load());
    CHECK_FALSE(stereo.bad_contract.load(std::memory_order_relaxed));
    CHECK(stereo.timed_cycles.load(std::memory_order_relaxed) > 0);
    CHECK(stereo.last_cycle_position.load(std::memory_order_relaxed) > 0);
    CHECK(stereo.graph_cycles_contiguous);
    const auto stereo_frames = stereo.frames.load(std::memory_order_acquire);
    REQUIRE(stereo_frames >= 8192);
    const auto used_frames = std::min<std::size_t>(stereo_frames, 8192);
    const auto first_plane_crossings = count_crossings(stereo.samples[0].data(), used_frames);
    const auto second_plane_crossings = count_crossings(stereo.samples[1].data(), used_frames);
    CHECK(first_plane_crossings > second_plane_crossings);
    CHECK(first_plane_crossings >= second_plane_crossings * 3 / 2);

    AudioCapture mono;
    mono.expected_channels = 1;
    const divisi::AudioInputConfig mono_channel{
        .source_serial = source.serial,
        .channels = {0},
        .sample_rate = kSampleRate,
    };
    REQUIRE_MESSAGE(input.start(mono_channel, capture_audio, &mono), input.last_error());
    REQUIRE(wait_for_frames(mono, 2048));
    input.stop();
    CHECK(mono.channel_count.load(std::memory_order_relaxed) == 1);
    CHECK(mono.sample_rate.load(std::memory_order_relaxed) == kSampleRate);
    const auto mono_frames = mono.frames.load(std::memory_order_acquire);
    REQUIRE(mono_frames >= 2048);
    const auto mono_crossings = count_crossings(mono.samples[0].data(), 2048);
    CHECK(mono_crossings >= 10);
    CHECK(mono_crossings <= 30);
    CHECK_FALSE(mono.bad_contract.load(std::memory_order_relaxed));
}

TEST_CASE("PipeWireAudioCapture: timed output exposes negotiated rate and SPA graph time") {

    REQUIRE(private_graph_enabled());
    TimedOutputCapture capture;
    divisi::PipeWireOutput output;
    const divisi::PipeWireConfig config{
        .device_id = {},
        .sample_rate = kSampleRate,
        .quantum = 128,
    };
    REQUIRE_MESSAGE(output.start_timed(config, capture_timed_output, &capture), output.last_error());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           capture.callbacks.load(std::memory_order_acquire) == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    output.stop();
    CHECK(capture.callbacks.load(std::memory_order_acquire) > 0);
    CHECK(capture.valid_positions.load(std::memory_order_relaxed) > 0);
    CHECK_FALSE(capture.invalid_timestamp.load(std::memory_order_relaxed));
    CHECK(capture.graph_cycles_contiguous);
    CHECK(capture.sample_rate.load(std::memory_order_relaxed) == kSampleRate);
}
