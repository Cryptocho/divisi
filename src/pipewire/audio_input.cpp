#include <divisi/audio_input.hpp>

#include <pipewire/keys.h>
#include <pipewire/pipewire.h>
#include <pipewire/port.h>

#include <pipewire/thread-loop.h>
#include <spa/node/io.h>
#include <spa/param/audio/raw-types.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/utils/dict.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <numeric>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace divisi {
namespace {

constexpr std::uint32_t kMaximumRate = 384'000;
constexpr std::uint32_t kMinimumRate = 8'000;
constexpr std::uint32_t kMaximumQuantum = 16'384;
constexpr std::uint32_t kMaximumChannels = 64;

void ensure_pipewire_initialized() {
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
}

bool parse_u32(const char* value, std::uint32_t& result) noexcept {
    if (value == nullptr || *value == '\0')
        return false;
    const auto end = value + std::strlen(value);
    const auto [ptr, error] = std::from_chars(value, end, result);
    return error == std::errc{} && ptr == end;
}

bool property_is_true(const char* value) noexcept {
    return value != nullptr && (std::strcmp(value, "true") == 0 ||
                                std::strcmp(value, "1") == 0 ||
                                std::strcmp(value, "yes") == 0);
}

struct SourceRecord {
    AudioInputSource source;
    std::uint32_t registry_id{};
    std::array<std::uint32_t, kMaximumChannels> positions{};
    bool positions_valid{};
};

struct PortRecord {
    std::uint32_t node_id{};
    std::uint32_t port_id{};
    std::uint32_t channel_position{SPA_AUDIO_CHANNEL_UNKNOWN};
    bool position_valid{};
};


bool parse_position_list(const char* text,
                         std::array<std::uint32_t, kMaximumChannels>& positions,
                         std::uint32_t expected_count) noexcept {
    if (text == nullptr || expected_count == 0 || expected_count > kMaximumChannels)
        return false;
    std::uint32_t count = 0;
    const char* cursor = text;
    while (*cursor != '\0') {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',' || *cursor == '[' ||
               *cursor == ']')
            ++cursor;
        if (*cursor == '\0')
            break;
        const char* begin = cursor;
        while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t' && *cursor != ',' &&
               *cursor != ']' && *cursor != '[')
            ++cursor;
        if (begin == cursor || count >= expected_count)
            return false;
        std::array<char, 24> name{};
        const auto length = static_cast<std::size_t>(cursor - begin);
        if (length == 0 || length >= name.size())
            return false;
        std::memcpy(name.data(), begin, length);
        const auto position = spa_type_audio_channel_from_short_name(name.data());
        if (position == SPA_AUDIO_CHANNEL_UNKNOWN)
            return false;
        if (std::find(positions.begin(), positions.begin() + count, position) !=
            positions.begin() + count)
            return false;
        positions[count++] = position;
    }
    return count == expected_count;
}

void default_positions(std::array<std::uint32_t, kMaximumChannels>& positions,
                       std::uint32_t count) noexcept {
    static constexpr std::array<std::uint32_t, 8> kDefaultSevenOne{
        SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
        SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR,
        SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR,
    };
    if (count == 1) {
        positions[0] = SPA_AUDIO_CHANNEL_MONO;
        return;
    }
    if (count == 2) {
        positions[0] = SPA_AUDIO_CHANNEL_FL;
        positions[1] = SPA_AUDIO_CHANNEL_FR;
        return;
    }
    const auto common_count = std::min<std::uint32_t>(count, kDefaultSevenOne.size());
    std::copy_n(kDefaultSevenOne.begin(), common_count, positions.begin());
    for (std::uint32_t index = common_count; index < count; ++index)
        positions[index] = SPA_AUDIO_CHANNEL_AUX0 + (index - common_count);
}

bool is_monitor_node(const spa_dict* props, const char* name) noexcept {
    const auto* category = spa_dict_lookup(props, PW_KEY_MEDIA_CATEGORY);
    if (category != nullptr && std::strcmp(category, "Monitor") == 0)
        return true;
    if (property_is_true(spa_dict_lookup(props, PW_KEY_STREAM_MONITOR)) ||
        property_is_true(spa_dict_lookup(props, "node.monitor")) ||
        property_is_true(spa_dict_lookup(props, "device.monitor")))
        return true;
    if (name == nullptr)
        return false;
    const std::string_view node_name{name};
    return node_name.ends_with(".monitor") || node_name.starts_with("monitor.");
}

std::vector<SourceRecord> collect_source_records() {
    ensure_pipewire_initialized();
    struct Collector {
        pw_thread_loop* loop{};
        pw_registry* registry{};
        spa_hook registry_listener{};
        spa_hook core_listener{};
        std::vector<SourceRecord> sources;
        std::vector<PortRecord> ports;
        int sync_sequence{};
        bool synced{};
        bool failed{};
    } collector;

    static const pw_registry_events registry_events = [] {
        pw_registry_events result{};
        result.version = PW_VERSION_REGISTRY_EVENTS;
        result.global = [](void* userdata, std::uint32_t global_id, std::uint32_t,
                           const char* type, std::uint32_t, const spa_dict* props) {
            if (type == nullptr || props == nullptr)
                return;
            auto& state = *static_cast<Collector*>(userdata);
            if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
                const char* direction = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
                if (direction == nullptr || std::strcmp(direction, "out") != 0 ||
                    property_is_true(spa_dict_lookup(props, PW_KEY_PORT_MONITOR)))
                    return;
                std::uint32_t node_id{};
                std::uint32_t port_id{};
                if (!parse_u32(spa_dict_lookup(props, PW_KEY_NODE_ID), node_id) ||
                    !parse_u32(spa_dict_lookup(props, PW_KEY_PORT_ID), port_id) ||
                    port_id >= kMaximumChannels)
                    return;
                try {
                    PortRecord record{};
                    record.node_id = node_id;
                    record.port_id = port_id;
                    const char* channel = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNEL);
                    if (channel != nullptr) {
                        record.channel_position =
                            spa_type_audio_channel_from_short_name(channel);
                        record.position_valid =
                            record.channel_position != SPA_AUDIO_CHANNEL_UNKNOWN;
                    }
                    state.ports.push_back(record);
                } catch (...) {
                    state.failed = true;
                }
                return;
            }
            if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
                return;

            const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
            if (media_class == nullptr || std::strcmp(media_class, "Audio/Source") != 0 ||
                name == nullptr || serial == nullptr || *serial == '\0' ||
                is_monitor_node(props, name))
                return;

            try {
                std::uint32_t channel_count{};
                (void)parse_u32(spa_dict_lookup(props, PW_KEY_AUDIO_CHANNELS), channel_count);
                const char* channel_positions = spa_dict_lookup(props, "audio.position");
                SourceRecord record{};
                record.registry_id = global_id;
                record.source.serial = serial;
                record.source.name = name;
                const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
                record.source.description = description == nullptr ? name : description;
                if (channel_count == 0 && channel_positions != nullptr) {
                    std::array<std::uint32_t, kMaximumChannels> parsed{};
                    for (std::uint32_t count = 1; count <= kMaximumChannels; ++count) {
                        if (parse_position_list(channel_positions, parsed, count)) {
                            channel_count = count;
                            record.positions = parsed;
                            record.positions_valid = true;
                            break;
                        }
                    }
                }
                if (channel_count > kMaximumChannels)
                    channel_count = 0;
                record.source.channel_count = channel_count;
                if (channel_count != 0 && !record.positions_valid) {
                    if (channel_positions != nullptr) {
                        record.positions_valid = parse_position_list(
                            channel_positions, record.positions, channel_count);
                    } else {
                        default_positions(record.positions, channel_count);
                        record.positions_valid = true;
                    }
                }
                state.sources.push_back(std::move(record));
            } catch (...) {
                state.failed = true;
            }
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

    collector.loop = pw_thread_loop_new("divisi-audio-input-enumeration", nullptr);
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
        for (unsigned int attempt = 0; attempt < 10 && !collector.synced; ++attempt)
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
    for (auto& source : collector.sources) {
        std::array<const PortRecord*, kMaximumChannels> ports_by_id{};
        bool has_ports = false;
        bool contiguous = true;
        std::uint32_t port_count = 0;
        for (const auto& port : collector.ports) {
            if (port.node_id != source.registry_id)
                continue;
            has_ports = true;
            if (port.port_id >= ports_by_id.size() || ports_by_id[port.port_id] != nullptr) {
                contiguous = false;
                continue;
            }
            ports_by_id[port.port_id] = &port;
            port_count = std::max(port_count, port.port_id + 1);
        }
        if (!has_ports)
            continue;
        if (!contiguous || port_count == 0) {
            source.source.channel_count = 0;
            source.positions_valid = false;
            continue;
        }
        for (std::uint32_t index = 0; index < port_count; ++index) {
            if (ports_by_id[index] == nullptr) {
                contiguous = false;
                break;
            }
        }
        if (!contiguous) {
            source.source.channel_count = 0;
            source.positions_valid = false;
            continue;
        }

        const auto declared_count = source.source.channel_count;
        if (declared_count != 0 && declared_count != port_count)
            source.positions_valid = false;
        source.source.channel_count = port_count;
        bool port_layout_valid = true;
        std::array<std::uint32_t, kMaximumChannels> port_positions{};
        for (std::uint32_t index = 0; index < port_count; ++index) {
            const auto* port = ports_by_id[index];
            if (!port->position_valid ||
                std::find(port_positions.begin(), port_positions.begin() + index,
                          port->channel_position) != port_positions.begin() + index) {
                port_layout_valid = false;
                break;
            }
            port_positions[index] = port->channel_position;
        }
        if (port_layout_valid) {
            source.positions = port_positions;
            source.positions_valid = true;
        } else if (declared_count == port_count && source.positions_valid) {
            // Keep a complete source-level map when port properties omit channel names.
        } else if (port_count <= 2) {
            default_positions(source.positions, port_count);
            source.positions_valid = true;
        } else {
            source.positions_valid = false;
        }
    }
    if (collector.failed || !collector.synced)
        return {};
    return collector.sources;
}

bool calculate_sample_rate(const spa_fraction& rate,
                           std::uint32_t& numerator,
                           std::uint32_t& denominator) noexcept {
    if (rate.num == 0 || rate.denom == 0)
        return false;
    const std::uint32_t divisor = std::gcd(rate.num, rate.denom);
    numerator = rate.denom / divisor;
    denominator = rate.num / divisor;
    if (denominator == 0 ||
        static_cast<std::uint64_t>(numerator) <
            static_cast<std::uint64_t>(kMinimumRate) * denominator ||
        static_cast<std::uint64_t>(numerator) >
            static_cast<std::uint64_t>(kMaximumRate) * denominator)
        return false;
    return true;
}

bool sample_rate_matches(std::uint32_t rate_num, std::uint32_t rate_den,
                         std::uint32_t expected) noexcept {
    return rate_den != 0 && static_cast<std::uint64_t>(rate_num) ==
                                static_cast<std::uint64_t>(expected) * rate_den;
}

} // namespace

struct AudioInput::Impl {
    AudioInputConfig config;
    AudioInputCallback callback{};
    void* callback_context{};
    std::array<std::uint32_t, kMaximumChannels> requested_positions{};
    std::uint32_t selected_channel_count{};

    pw_thread_loop* loop{};
    pw_context* context{};
    pw_core* core{};
    pw_stream* stream{};
    spa_hook stream_listener{};
    bool loop_started{};

    std::atomic<AudioInputState> current_state{AudioInputState::stopped};
    std::atomic<const spa_io_position*> position_io{};
    std::atomic<std::uint32_t> negotiated_rate{};
    std::atomic<std::uint32_t> last_block_frames{};
    std::atomic<bool> format_valid{};
    std::atomic<bool> stopping{};
    std::atomic<bool> ever_streamed{};
    std::atomic<bool> callback_failed{};
    std::atomic<std::uint32_t> process_active{};
    std::atomic<std::uint64_t> mapping_sequence{};
    std::array<std::atomic<std::uint32_t>, kMaximumChannels> plane_map{};
    bool have_previous_cycle{};
    AudioCycle previous_cycle{};

    std::atomic<std::uint64_t> callbacks{};
    std::atomic<std::uint64_t> frames_delivered{};
    std::atomic<std::uint64_t> missing_buffers{};
    std::atomic<std::uint64_t> invalid_chunks{};
    std::atomic<std::uint64_t> invalid_samples{};
    std::atomic<std::uint64_t> rejected_blocks{};

    mutable std::mutex error_mutex;
    std::string error_message;
    std::mutex lifecycle_mutex;

    void set_error(std::string_view message) {
        std::lock_guard lock(error_mutex);
        error_message.assign(message);
    }

    void reset_stats() noexcept {
        callbacks.store(0, std::memory_order_relaxed);
        last_block_frames.store(0, std::memory_order_relaxed);

        missing_buffers.store(0, std::memory_order_relaxed);
        invalid_chunks.store(0, std::memory_order_relaxed);
        invalid_samples.store(0, std::memory_order_relaxed);
        rejected_blocks.store(0, std::memory_order_relaxed);
    }

    void update_mapping(const spa_audio_info_raw& info) noexcept {
        mapping_sequence.fetch_add(1, std::memory_order_acq_rel); // odd: being replaced
        bool valid = info.format == SPA_AUDIO_FORMAT_F32P &&
                     info.rate == config.sample_rate &&
                     info.channels == selected_channel_count && info.channels <= kMaximumChannels;
        std::array<bool, kMaximumChannels> matched{};
        for (std::uint32_t requested = 0; valid && requested < selected_channel_count; ++requested) {
            std::uint32_t found = kMaximumChannels;
            for (std::uint32_t negotiated = 0; negotiated < info.channels; ++negotiated) {
                if (info.position[negotiated] == requested_positions[requested]) {
                    if (found != kMaximumChannels) {
                        valid = false;
                        break;
                    }
                    found = negotiated;
                }
            }
            if (found == kMaximumChannels || matched[found]) {
                // Unknown channel layouts cannot safely identify a reordered channel.
                valid = false;
                break;
            }
            matched[found] = true;
            plane_map[requested].store(found, std::memory_order_relaxed);
        }
        negotiated_rate.store(valid ? info.rate : 0, std::memory_order_relaxed);
        format_valid.store(valid, std::memory_order_relaxed);
        mapping_sequence.fetch_add(1, std::memory_order_release); // even: published
        if (!valid) {
            current_state.store(AudioInputState::error, std::memory_order_release);
            stopping.store(true, std::memory_order_release);
            set_error("PipeWire negotiated an unsupported input format or channel map");
        }
    }

    AudioCycle cycle_stamp() noexcept {
        AudioCycle cycle{};
        const auto* position = position_io.load(std::memory_order_acquire);
        if (position == nullptr)
            return cycle;
        std::uint32_t rate_num{};
        std::uint32_t rate_den{};
        if (!calculate_sample_rate(position->clock.rate, rate_num, rate_den) ||
            position->clock.duration == 0 ||
            position->clock.position > std::numeric_limits<std::uint64_t>::max() -
                                           position->clock.duration)
            return cycle;

        cycle.clockId = position->clock.id;
        cycle.position = position->clock.position;
        cycle.duration = position->clock.duration;
        cycle.rateNum = rate_num;
        cycle.rateDen = rate_den;
        cycle.delayFrames = position->clock.delay;
        cycle.flags = static_cast<std::uint32_t>(AudioCycleFlag::position_valid);
        if ((position->clock.flags & (SPA_IO_CLOCK_FLAG_DISCONT |
                                      SPA_IO_CLOCK_FLAG_XRUN_RECOVER)) != 0)
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
        if (!sample_rate_matches(rate_num, rate_den, config.sample_rate)) {
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::sample_rate_changed);
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
        }
        if (have_previous_cycle) {
            if (cycle.clockId != previous_cycle.clockId) {
                cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
            }
            if (cycle.rateNum != previous_cycle.rateNum || cycle.rateDen != previous_cycle.rateDen) {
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
        have_previous_cycle = true;
        return cycle;
    }

    static void on_state_changed(void* userdata, pw_stream_state, pw_stream_state state,
                                 const char* error) {
        auto& self = *static_cast<Impl*>(userdata);
        switch (state) {
        case PW_STREAM_STATE_ERROR:
            self.stopping.store(true, std::memory_order_release);
            self.current_state.store(AudioInputState::error, std::memory_order_release);
            if (error != nullptr && *error != 0)
                self.set_error(error);
            else
                self.set_error("PipeWire audio source disconnected; explicit reselection required");
            break;
        case PW_STREAM_STATE_STREAMING:
            self.ever_streamed.store(true, std::memory_order_release);
            self.current_state.store(AudioInputState::streaming, std::memory_order_release);
            break;
        case PW_STREAM_STATE_CONNECTING:
            self.current_state.store(AudioInputState::connecting, std::memory_order_release);
            break;
        case PW_STREAM_STATE_UNCONNECTED:
        case PW_STREAM_STATE_PAUSED:
            if (!self.stopping.load(std::memory_order_acquire)) {
                if (self.ever_streamed.load(std::memory_order_acquire)) {
                    self.stopping.store(true, std::memory_order_release);
                    self.current_state.store(AudioInputState::error, std::memory_order_release);
                    self.set_error("PipeWire audio source disconnected; explicit reselection required");
                } else {
                    self.current_state.store(AudioInputState::connecting, std::memory_order_release);
                }
            }
            break;
        }
        if (self.loop != nullptr)
            pw_thread_loop_signal(self.loop, false);
    }

    static void on_io_changed(void* userdata, std::uint32_t id, void* area, std::uint32_t size) {
        auto& self = *static_cast<Impl*>(userdata);
        if (id == SPA_IO_Position) {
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
        if (spa_format_audio_raw_parse(param, &info) < 0) {
            self.format_valid.store(false, std::memory_order_release);
            self.stopping.store(true, std::memory_order_release);
            self.current_state.store(AudioInputState::error, std::memory_order_release);
            self.set_error("PipeWire returned an invalid audio format");
            return;
        }
        self.update_mapping(info);
    }

    void queue_if_available(pw_buffer* buffer) noexcept {
        if (buffer != nullptr)
            (void)pw_stream_queue_buffer(stream, buffer);
    }

    static void on_process(void* userdata) {
        auto& self = *static_cast<Impl*>(userdata);
        if (self.stopping.load(std::memory_order_acquire))
            return;

        self.process_active.fetch_add(1, std::memory_order_acq_rel);
        struct ProcessScope {
            Impl& self;
            ~ProcessScope() { self.process_active.fetch_sub(1, std::memory_order_release); }
        } process_scope{self};
        if (self.stopping.load(std::memory_order_acquire))
            return;

        AudioCycle cycle = self.cycle_stamp();

        pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream);
        if (pw_buffer == nullptr)
            self.missing_buffers.fetch_add(1, std::memory_order_relaxed);

        const auto available_frames_from_cycle =
            has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid) &&
                    cycle.duration <= kMaximumQuantum
                ? static_cast<std::uint32_t>(cycle.duration)
                : 0U;
        spa_buffer* buffer = pw_buffer == nullptr ? nullptr : pw_buffer->buffer;
        std::array<const float*, kMaximumChannels> planes{};
        std::uint64_t valid_mask = 0;
        std::uint32_t frames = available_frames_from_cycle;
        std::array<std::uint32_t, kMaximumChannels> mapped_planes{};
        std::array<std::uint32_t, kMaximumChannels> frame_spans{};
        std::size_t frame_span_count = 0;
        const bool cycle_frame_count_usable =
            !has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid) ||
            (cycle.duration != 0 && cycle.duration <= kMaximumQuantum);
        bool frame_span_matches_cycle = cycle_frame_count_usable &&
            detail::audio_input_frame_spans_match_cycle(cycle, {});
        std::uint64_t mapping_version = self.mapping_sequence.load(std::memory_order_acquire);
        bool mapping_valid = mapping_version % 2 == 0 &&
                             self.format_valid.load(std::memory_order_acquire);
        if (mapping_valid) {
            for (std::uint32_t index = 0; index < self.selected_channel_count; ++index)
                mapped_planes[index] = self.plane_map[index].load(std::memory_order_relaxed);
            mapping_valid = self.mapping_sequence.load(std::memory_order_acquire) ==
                                mapping_version && mapping_version % 2 == 0;
        }

        if (buffer != nullptr && buffer->datas != nullptr && buffer->n_datas != 0) {
            std::uint32_t inferred_frames = 0;
            for (std::uint32_t channel = 0; channel < self.selected_channel_count; ++channel) {
                const std::uint32_t data_index = mapping_valid ? mapped_planes[channel] : channel;
                if (data_index >= buffer->n_datas)
                    continue;
                auto& data = buffer->datas[data_index];
                if (data.data == nullptr || data.chunk == nullptr || data.maxsize == 0)
                    continue;
                const spa_chunk& chunk = *data.chunk;
                if (chunk.stride != static_cast<std::int32_t>(sizeof(float)) ||
                    chunk.offset % alignof(float) != 0 || chunk.size % sizeof(float) != 0 ||
                    chunk.offset > data.maxsize || chunk.size > data.maxsize - chunk.offset) {
                    self.invalid_chunks.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const auto channel_frames = chunk.size / sizeof(float);
                if (channel_frames == 0)
                    continue;
                frame_spans[frame_span_count++] = channel_frames;
                if (channel_frames > kMaximumQuantum)
                    continue;
                if (inferred_frames == 0)
                    inferred_frames = channel_frames;
            }
            if (frames == 0)
                frames = inferred_frames;
            frame_span_matches_cycle = cycle_frame_count_usable &&
                detail::audio_input_frame_spans_match_cycle(
                    cycle, std::span<const std::uint32_t>(frame_spans.data(), frame_span_count));
            if (frames > 0 && frames <= kMaximumQuantum && mapping_valid &&
                frame_span_matches_cycle) {
                for (std::uint32_t channel = 0; channel < self.selected_channel_count; ++channel) {
                    const std::uint32_t data_index = mapped_planes[channel];
                    if (data_index >= buffer->n_datas)
                        continue;
                    auto& data = buffer->datas[data_index];
                    if (data.data == nullptr || data.chunk == nullptr || data.maxsize == 0)
                        continue;
                    const spa_chunk& chunk = *data.chunk;
                    if (chunk.stride != static_cast<std::int32_t>(sizeof(float)) ||
                        chunk.offset % alignof(float) != 0 || chunk.size % sizeof(float) != 0 ||
                        chunk.offset > data.maxsize || chunk.size > data.maxsize - chunk.offset ||
                        chunk.size / sizeof(float) != frames) {
                        self.invalid_chunks.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    const auto* samples = reinterpret_cast<const float*>(
                        static_cast<const std::byte*>(data.data) + chunk.offset);
                    bool finite = true;
                    for (std::uint32_t frame = 0; frame < frames; ++frame) {
                        if (!std::isfinite(samples[frame])) {
                            finite = false;
                            self.invalid_samples.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                    if (!finite)
                        continue;
                    planes[channel] = samples;
                    valid_mask |= std::uint64_t{1} << channel;
                }
            }
        }

        if (!frame_span_matches_cycle) {
            // Retain the actual SPA position for diagnostics, but mark its PCM/frame
            // mapping invalid when the chunk span does not match the stamped cycle.
            cycle.flags &= ~static_cast<std::uint32_t>(AudioCycleFlag::position_valid);
            cycle.flags |= static_cast<std::uint32_t>(AudioCycleFlag::discontinuity);
            valid_mask = 0;
            planes.fill(nullptr);
        }
        if (has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid) &&
            !sample_rate_matches(cycle.rateNum, cycle.rateDen, self.config.sample_rate)) {
            valid_mask = 0;
            planes.fill(nullptr);
        }

        if (frames == 0 || frames > kMaximumQuantum) {
            valid_mask = 0;
            planes.fill(nullptr);
            frames = 0;
        }

        AudioInputBlock block{
            .cycle = cycle,
            .planes = planes.data(),
            .frames = frames,
            .sampleRate = self.negotiated_rate.load(std::memory_order_relaxed),

            .channels = self.selected_channel_count,
            .validChannelMask = valid_mask,
        };

        const bool accepted = self.callback != nullptr &&
                              self.callback(self.callback_context, block);
        self.callbacks.fetch_add(1, std::memory_order_relaxed);
        self.last_block_frames.store(frames, std::memory_order_relaxed);
        if (valid_mask != 0)
            self.frames_delivered.fetch_add(frames, std::memory_order_relaxed);

        if (!accepted) {
            self.rejected_blocks.fetch_add(1, std::memory_order_relaxed);
            self.callback_failed.store(true, std::memory_order_release);
            self.stopping.store(true, std::memory_order_release);
            self.current_state.store(AudioInputState::error, std::memory_order_release);
        }
        self.queue_if_available(pw_buffer);
    }

    bool validate_config(const AudioInputConfig& requested, AudioInputCallback process) {
        if (process == nullptr || requested.source_serial.empty() ||
            requested.sample_rate < kMinimumRate || requested.sample_rate > kMaximumRate ||
            requested.channels.empty() || requested.channels.size() > kMaximumChannels) {
            set_error("invalid PipeWire source serial, channel selection, rate, or callback");
            return false;
        }
        std::array<bool, kMaximumChannels> selected{};
        for (const auto channel : requested.channels) {
            if (channel >= kMaximumChannels || selected[channel]) {
                set_error("invalid or repeated PipeWire source channel selection");
                return false;
            }
            selected[channel] = true;
        }
        return true;
    }

    bool start_locked(const AudioInputConfig& requested, AudioInputCallback process, void* user) {
        stop_locked();
        {
            std::lock_guard lock(error_mutex);
            error_message.clear();
        }
        if (!validate_config(requested, process)) {
            current_state.store(AudioInputState::error, std::memory_order_release);
            return false;
        }

        auto sources = collect_source_records();
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return item.source.serial == requested.source_serial;
        });
        if (source == sources.end()) {
            set_error("selected PipeWire Audio/Source serial is unavailable; no fallback was attempted");
            current_state.store(AudioInputState::error, std::memory_order_release);
            return false;
        }
        for (std::size_t index = 0; index < requested.channels.size(); ++index) {
            const auto channel = requested.channels[index];
            if (source->source.channel_count != 0 && channel >= source->source.channel_count) {
                set_error("selected channel is not present on the requested PipeWire source");
                current_state.store(AudioInputState::error, std::memory_order_release);
                return false;
            }
            if (!source->positions_valid || channel >= source->positions.size()) {
                set_error("selected PipeWire source has no unambiguous channel layout");
                current_state.store(AudioInputState::error, std::memory_order_release);
                return false;
            }
            requested_positions[index] = source->positions[channel];
        }

        for (std::uint32_t left = 0; left < requested.channels.size(); ++left) {
            for (std::uint32_t right = left + 1; right < requested.channels.size(); ++right) {
                if (requested_positions[left] == requested_positions[right]) {
                    set_error("selected PipeWire channels do not have distinct channel positions");
                    current_state.store(AudioInputState::error, std::memory_order_release);
                    return false;
                }
            }
        }

        config = requested;
        callback = process;
        callback_context = user;
        selected_channel_count = static_cast<std::uint32_t>(requested.channels.size());
        stopping.store(false, std::memory_order_release);
        ever_streamed.store(false, std::memory_order_release);
        callback_failed.store(false, std::memory_order_release);
        format_valid.store(false, std::memory_order_release);
        negotiated_rate.store(0, std::memory_order_release);
        position_io.store(nullptr, std::memory_order_release);
        have_previous_cycle = false;
        mapping_sequence.store(0, std::memory_order_release);
        reset_stats();
        current_state.store(AudioInputState::connecting, std::memory_order_release);
        ensure_pipewire_initialized();

        loop = pw_thread_loop_new("divisi-audio-input", nullptr);
        if (loop == nullptr)
            return fail_start("could not create PipeWire input thread loop");
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context == nullptr)
            return fail_start("could not create PipeWire input context");
        core = pw_context_connect(context, nullptr, 0);
        if (core == nullptr)
            return fail_start("could not connect to PipeWire remote for audio input");

        pw_properties* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Production",
            PW_KEY_NODE_NAME, "divisi-audio-input",
            PW_KEY_NODE_DESCRIPTION, "Divisi explicitly selected audio input",
            PW_KEY_STREAM_DONT_REMIX, "true",
            PW_KEY_NODE_DONT_RECONNECT, "true",
            "node.dont-fallback", "true",
            "node.dont-move", "true",
            "node.follow-default-target", "false",
            "node.linger", "false",
            PW_KEY_TARGET_OBJECT, requested.source_serial.c_str(),
            nullptr);
        if (properties == nullptr)
            return fail_start("could not allocate PipeWire input stream properties");
        stream = pw_stream_new(core, "Divisi Audio Capture", properties);
        if (stream == nullptr)
            return fail_start("could not create PipeWire input stream");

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

        std::array<std::byte, 2048> pod_storage{};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
        spa_audio_info_raw raw{};
        raw.format = SPA_AUDIO_FORMAT_F32P;
        raw.rate = requested.sample_rate;
        raw.channels = selected_channel_count;
        for (std::uint32_t channel = 0; channel < selected_channel_count; ++channel)
            raw.position[channel] = requested_positions[channel];
        const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &raw)};
        if (params[0] == nullptr)
            return fail_start("could not build PipeWire planar-float input format");

        const int result = pw_stream_connect(
            stream, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                        PW_STREAM_FLAG_MAP_BUFFERS |
                                        PW_STREAM_FLAG_RT_PROCESS |
                                        PW_STREAM_FLAG_DONT_RECONNECT),
            params, 1);
        if (result < 0)
            return fail_start("could not connect to explicitly selected PipeWire source");
        if (pw_thread_loop_start(loop) < 0)
            return fail_start("could not start PipeWire input thread loop");
        loop_started = true;

        pw_thread_loop_lock(loop);
        for (unsigned int attempt = 0; attempt < 10; ++attempt) {
            const auto current = current_state.load(std::memory_order_acquire);
            if (current == AudioInputState::streaming) {
                pw_thread_loop_unlock(loop);
                return true;
            }
            if (current == AudioInputState::error)
                break;
            (void)pw_thread_loop_timed_wait(loop, 1);
        }
        pw_thread_loop_unlock(loop);
        return fail_start("timed out waiting for explicitly selected PipeWire source");
    }

    void wait_for_process_idle() noexcept {
        while (process_active.load(std::memory_order_acquire) != 0)
            std::this_thread::yield();
    }

    void stop_locked() noexcept {
        stopping.store(true, std::memory_order_release);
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
        wait_for_process_idle();
        callback = nullptr;
        callback_context = nullptr;
        position_io.store(nullptr, std::memory_order_release);
        format_valid.store(false, std::memory_order_release);
        if (current_state.load(std::memory_order_relaxed) != AudioInputState::error)
            current_state.store(AudioInputState::stopped, std::memory_order_release);
    }

    bool fail_start(const char* message) {
        set_error(message);
        current_state.store(AudioInputState::error, std::memory_order_release);
        stop_locked();
        current_state.store(AudioInputState::error, std::memory_order_release);
        return false;
    }
};

AudioInput::AudioInput() : impl_(std::make_unique<Impl>()) {}
AudioInput::~AudioInput() { stop(); }

std::vector<AudioInputSource> AudioInput::enumerate_sources() {
    auto records = collect_source_records();
    std::vector<AudioInputSource> result;
    result.reserve(records.size());
    for (auto& record : records)
        result.push_back(std::move(record.source));
    return result;
}

bool AudioInput::start(const AudioInputConfig& config,
                       AudioInputCallback callback,
                       void* context) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->start_locked(config, callback, context);
}

void AudioInput::stop() noexcept {
    if (impl_ == nullptr)
        return;
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->stop_locked();
}

AudioInputState AudioInput::state() const noexcept {
    return impl_->current_state.load(std::memory_order_acquire);
}

AudioInputStats AudioInput::stats() const noexcept {
    return AudioInputStats{
        .state = state(),
        .sample_rate = impl_->negotiated_rate.load(std::memory_order_acquire),
        .last_block_frames = impl_->last_block_frames.load(std::memory_order_relaxed),
        .callbacks = impl_->callbacks.load(std::memory_order_relaxed),
        .frames_delivered = impl_->frames_delivered.load(std::memory_order_relaxed),
        .missing_buffers = impl_->missing_buffers.load(std::memory_order_relaxed),
        .invalid_chunks = impl_->invalid_chunks.load(std::memory_order_relaxed),
        .invalid_samples = impl_->invalid_samples.load(std::memory_order_relaxed),
        .rejected_blocks = impl_->rejected_blocks.load(std::memory_order_relaxed),
    };
}

std::string AudioInput::last_error() const {
    std::lock_guard lock(impl_->error_mutex);
    if (!impl_->error_message.empty())
        return impl_->error_message;
    if (impl_->callback_failed.load(std::memory_order_acquire))
        return "PipeWire audio input callback rejected a block";
    if (state() == AudioInputState::error)
        return "PipeWire audio input failed";
    return {};
}

} // namespace divisi
