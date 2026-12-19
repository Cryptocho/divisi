#include <divisi/midi.hpp>

#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/control/ump-utils.h>
#include <spa/control/control.h>
#include <spa/node/io.h>
#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/vararg.h>
#include <spa/utils/dict.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <string_view>

namespace divisi {
namespace {

constexpr std::uint32_t kMaximumSampleRate = 384'000;
constexpr std::uint32_t kMaximumFrameOffset = 16'384;
constexpr std::uint32_t kMaximumEventsPerCycle = 256;
constexpr std::uint32_t kMaximumControlsPerCycle = 512;
constexpr std::uint32_t kMaximumMidiBytesPerCycle = 4096;
constexpr std::uint32_t kMidiControlMask = (1U << SPA_CONTROL_Midi) | (1U << SPA_CONTROL_UMP);

void ensure_pipewire_initialized() {
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
}

std::uint32_t sample_rate_from_fraction(spa_fraction rate) noexcept {
    if (rate.num == 0 || rate.denom == 0)
        return 0;
    const auto sample_rate = rate.denom / rate.num;
    return sample_rate > kMaximumSampleRate ? 0 : sample_rate;
}

bool add_frame_offset(std::uint64_t start, std::uint32_t offset, std::uint64_t& frame) noexcept {
    if (start > std::numeric_limits<std::uint64_t>::max() - offset)
        return false;
    frame = start + offset;
    return true;
}

} // namespace

struct MidiInput::Impl {
    struct LossSummary {
        bool present{};
        MidiCaptureLossReason reason{MidiCaptureLossReason::none};
        std::uint64_t start_frame{};
        std::uint64_t end_frame{};
        std::uint64_t first_sequence{};
        std::uint64_t last_sequence{};
        std::uint64_t dropped_count{};
        bool exact{true};
    };

    MidiInputConfig config;
    MidiInputCallback callback{};
    void* callback_context{};

    pw_thread_loop* loop{};
    pw_context* context{};
    pw_core* core{};
    pw_stream* stream{};
    spa_hook stream_listener{};
    bool loop_started{};

    std::atomic<MidiInputState> current_state{MidiInputState::stopped};
    std::atomic<const spa_io_position*> position_io{};
    std::atomic<std::uint64_t> source_sequence{};
    std::atomic<std::uint64_t> event_count{};
    std::atomic<std::uint64_t> rejected_events{};
    std::atomic<std::uint64_t> malformed_packets{};
    std::atomic<std::uint64_t> unsupported_packets{};
    std::atomic<std::uint64_t> input_overflows{};
    std::atomic<std::uint64_t> unavailable_buffers{};
    std::atomic<std::uint64_t> capture_loss_events{};
    std::atomic<std::uint64_t> source_terminated_events{};
    std::atomic<std::uint32_t> source_sample_rate{};
    std::atomic<std::uint64_t> last_cycle_start{};
    std::atomic<std::uint64_t> last_cycle_duration{};
    std::atomic<std::uint32_t> last_source_clock_id{};
    std::atomic<bool> stopping{};
    std::atomic<bool> terminal_sent{};
    std::atomic<bool> ever_streamed{};
    std::atomic<bool> processed_cycle{};
    std::atomic<std::uint32_t> process_active{};

    LossSummary cycle_loss{};
    std::uint64_t active_cycle_start{};
    std::uint64_t active_cycle_duration{};


    // MIDI 1 running-status state is private to the serialized PipeWire process path.
    std::uint8_t running_status{};
    std::uint8_t pending_status{};
    std::uint8_t pending_data_count{};
    std::uint8_t pending_data_needed{};
    std::array<std::uint8_t, 2> pending_data{};
    bool in_sysex{};

    mutable std::mutex error_mutex;
    std::string error_message;
    std::mutex lifecycle_mutex;

    MidiInputState state() const noexcept {
        return current_state.load(std::memory_order_acquire);
    }

    void set_error(std::string_view message) {
        std::lock_guard lock(error_mutex);
        error_message.assign(message);
    }

    void clear_error() {
        std::lock_guard lock(error_mutex);
        error_message.clear();
    }

    std::uint64_t next_sequence() noexcept {
        return source_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    struct ProcessScope {
        Impl& owner;
        ~ProcessScope() {
            owner.process_active.fetch_sub(1, std::memory_order_release);
        }
    };

    void wait_for_process_idle() noexcept {
        while (process_active.load(std::memory_order_acquire) != 0)
            std::this_thread::yield();
    }

    void record_loss(LossSummary& loss, MidiCaptureLossReason reason,
                     std::uint64_t start_frame, std::uint64_t end_frame,
                     std::uint64_t dropped, bool exact,
                     std::uint64_t first_sequence = 0,
                     std::uint64_t last_sequence = 0) noexcept {
        if (!loss.present) {
            loss.present = true;
            loss.reason = reason;
            loss.start_frame = start_frame;
            loss.end_frame = end_frame;
            loss.dropped_count = dropped;
            loss.exact = exact && dropped != midiInputDroppedEventCountUnknown;
            input_overflows.fetch_add(1, std::memory_order_relaxed);
        } else {
            loss.start_frame = std::min(loss.start_frame, start_frame);
            loss.end_frame = std::max(loss.end_frame, end_frame);
            if (loss.reason != reason)
                loss.exact = false;
            if (loss.dropped_count == midiInputDroppedEventCountUnknown ||
                dropped == midiInputDroppedEventCountUnknown) {
                loss.dropped_count = midiInputDroppedEventCountUnknown;
                loss.exact = false;
            } else if (dropped > std::numeric_limits<std::uint64_t>::max() - loss.dropped_count) {
                loss.dropped_count = midiInputDroppedEventCountUnknown;
                loss.exact = false;
            } else {
                loss.dropped_count += dropped;
                loss.exact = loss.exact && exact;
            }
        }
        if (first_sequence != 0) {
            if (loss.first_sequence == 0 || first_sequence < loss.first_sequence)
                loss.first_sequence = first_sequence;
            if (last_sequence > loss.last_sequence)
                loss.last_sequence = last_sequence;
        }
    }

    void record_cycle_loss(MidiCaptureLossReason reason, std::uint64_t start_frame,
                           std::uint64_t dropped, bool exact,
                           std::uint64_t first_sequence = 0,
                           std::uint64_t last_sequence = 0) noexcept {
        std::uint64_t end_frame = active_cycle_start;
        if (active_cycle_duration <= std::numeric_limits<std::uint64_t>::max() - end_frame)
            end_frame += active_cycle_duration;
        else
            end_frame = std::numeric_limits<std::uint64_t>::max();
        record_loss(cycle_loss, reason, start_frame, end_frame, dropped, exact,
                    first_sequence, last_sequence);
    }

    bool deliver(const MidiInputEvent& event) noexcept {
        if (callback == nullptr)
            return false;
        const bool accepted = callback(callback_context, event);
        if (accepted) {
            event_count.fetch_add(1, std::memory_order_relaxed);
        } else {
            rejected_events.fetch_add(1, std::memory_order_relaxed);
        }
        return accepted;
    }

    MidiInputEvent make_event(MidiInputKind kind, std::uint8_t channel,
                              std::uint8_t data1, std::uint8_t data2,
                              std::uint64_t cycle_start, std::uint32_t offset,
                              std::uint32_t rate, std::uint32_t clock_id) noexcept {
        std::uint64_t absolute_frame = cycle_start;
        if (!add_frame_offset(cycle_start, offset, absolute_frame))
            absolute_frame = std::numeric_limits<std::uint64_t>::max();
        return MidiInputEvent{
            .cycleStartFrame = cycle_start,
            .sourceFrame = absolute_frame,
            .sourceSequence = next_sequence(),
            .frameOffset = offset,
            .sourceSampleRate = rate,
            .sourceClockId = clock_id,
            .sourceSlot = config.source_slot,
            .kind = kind,
            .channel = channel,
            .data1 = data1,
            .data2 = data2,
        };
    }

    void emit_capture_loss(const LossSummary& loss, std::uint64_t cycle_start,
                           std::uint64_t cycle_duration, std::uint32_t rate,
                           std::uint32_t clock_id) noexcept {
        if (!loss.present)
            return;
        const std::uint64_t relative_end =
            loss.end_frame >= cycle_start ? loss.end_frame - cycle_start : 0;
        const auto offset = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(relative_end, std::numeric_limits<std::uint32_t>::max()));
        auto event = make_event(MidiInputKind::captureLoss, 0, 0, 0,
                                cycle_start, offset, rate, clock_id);
        event.sourceFrame = loss.end_frame;
        event.frameOffset = offset;
        event.lossStartFrame = loss.start_frame;
        event.lossEndFrame = loss.end_frame;
        event.lossFirstSequence = loss.first_sequence;
        event.lossLastSequence = loss.last_sequence;
        event.droppedEventCount = loss.dropped_count;
        event.droppedEventCountExact = loss.exact;
        event.lossReason = loss.reason;
        capture_loss_events.fetch_add(1, std::memory_order_relaxed);
        (void)cycle_duration;
        (void)deliver(event);
    }

    void emit_source_terminated(MidiSourceTerminationReason reason,
                                std::uint64_t cycle_start,
                                std::uint64_t cycle_duration, std::uint32_t rate,
                                std::uint32_t clock_id) noexcept {
        const auto offset = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(cycle_duration, std::numeric_limits<std::uint32_t>::max()));
        auto event = make_event(MidiInputKind::sourceTerminated, 0, 0, 0,
                                cycle_start, offset, rate, clock_id);
        event.terminationReason = reason;
        source_terminated_events.fetch_add(1, std::memory_order_relaxed);
        (void)deliver(event);
    }


    void panic_channel(std::uint8_t channel, std::uint64_t cycle_start,
                       std::uint32_t offset, std::uint32_t rate,
                       std::uint32_t clock_id) noexcept {
        const auto event = make_event(MidiInputKind::allNotesOff, channel, 123, 0,
                                      cycle_start, offset, rate, clock_id);
        (void)deliver(event);
    }

    void panic_all_channels(std::uint64_t cycle_start, std::uint32_t offset,
                            std::uint32_t rate, std::uint32_t clock_id) noexcept {
        for (std::uint8_t channel = 0; channel < 16; ++channel)
            panic_channel(channel, cycle_start, offset, rate, clock_id);
    }
    void emit_watermark(std::uint64_t cycle_start, std::uint64_t cycle_duration,
                        std::uint32_t rate, std::uint32_t clock_id) noexcept {
        const auto offset = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(cycle_duration, std::numeric_limits<std::uint32_t>::max()));
        const auto event = make_event(MidiInputKind::watermark, 0, 0, 0,
                                      cycle_start, offset, rate, clock_id);
        (void)deliver(event);
    }

    void emit_terminal(MidiSourceTerminationReason reason) noexcept {
        if (reason == MidiSourceTerminationReason::startFailure || callback == nullptr ||
            !processed_cycle.load(std::memory_order_acquire) ||
            terminal_sent.exchange(true, std::memory_order_acq_rel))
            return;
        wait_for_process_idle();
        const auto cycle_start = last_cycle_start.load(std::memory_order_relaxed);
        const auto duration = last_cycle_duration.load(std::memory_order_relaxed);
        const auto rate = source_sample_rate.load(std::memory_order_relaxed);
        const auto clock_id = last_source_clock_id.load(std::memory_order_relaxed);
        std::uint64_t end_frame = cycle_start;
        if (duration <= std::numeric_limits<std::uint64_t>::max() - end_frame)
            end_frame += duration;
        else
            end_frame = std::numeric_limits<std::uint64_t>::max();

        if (reason == MidiSourceTerminationReason::disconnected ||
            reason == MidiSourceTerminationReason::streamError) {
            LossSummary loss;
            record_loss(loss, MidiCaptureLossReason::sourceDisconnected,
                        end_frame, end_frame, midiInputDroppedEventCountUnknown, false);
            emit_capture_loss(loss, cycle_start, duration, rate, clock_id);
        }

        // Termination is a control-thread boundary after all in-flight process events.
        for (std::uint8_t channel = 0; channel < 16; ++channel) {
            const auto event = make_event(MidiInputKind::allNotesOff, channel, 123, 0,
                                          end_frame, 0, rate, clock_id);
            (void)deliver(event);
        }
        emit_source_terminated(reason, cycle_start, duration, rate, clock_id);
        emit_watermark(cycle_start, duration, rate, clock_id);
    }

    enum class EmitResult : std::uint8_t { accepted, rejected, overflow };

    EmitResult emit(MidiInputKind kind, std::uint8_t channel, std::uint8_t data1,
                    std::uint8_t data2, std::uint32_t offset,
                    std::uint64_t cycle_start, std::uint32_t rate,
                    std::uint32_t clock_id, std::uint32_t& events_this_cycle,
                    std::uint16_t& panic_channels) noexcept {
        if (events_this_cycle >= kMaximumEventsPerCycle) {
            std::uint64_t source_frame = cycle_start;
            if (!add_frame_offset(cycle_start, offset, source_frame))
                source_frame = std::numeric_limits<std::uint64_t>::max();
            const auto sequence = next_sequence();
            record_cycle_loss(MidiCaptureLossReason::eventLimit, source_frame, 1,
                              true, sequence, sequence);
            panic_channels |= static_cast<std::uint16_t>(1U << channel);
            return EmitResult::overflow;
        }
        ++events_this_cycle;
        const auto event = make_event(kind, channel, data1, data2,
                                      cycle_start, offset, rate, clock_id);
        if (!deliver(event)) {
            record_cycle_loss(MidiCaptureLossReason::downstreamRejected,
                              event.sourceFrame, 1, false,
                              event.sourceSequence, event.sourceSequence);
            panic_channels |= static_cast<std::uint16_t>(1U << channel);
            return EmitResult::rejected;
        }
        return EmitResult::accepted;
    }

    void emit_short_message(std::uint8_t status, std::uint8_t data1,
                            std::uint8_t data2, std::uint32_t offset,
                            std::uint64_t cycle_start, std::uint32_t rate,
                            std::uint32_t clock_id, std::uint32_t& events_this_cycle,
                            std::uint16_t& panic_channels) noexcept {
        const std::uint8_t channel = status & 0x0fU;
        switch (status & 0xf0U) {
        case 0x80U:
            (void)emit(MidiInputKind::noteOff, channel, data1 & 0x7fU,
                       data2 & 0x7fU, offset, cycle_start, rate, clock_id,
                       events_this_cycle, panic_channels);
            break;
        case 0x90U:
            if ((data2 & 0x7fU) == 0) {
                (void)emit(MidiInputKind::noteOff, channel, data1 & 0x7fU, 0,
                           offset, cycle_start, rate, clock_id,
                           events_this_cycle, panic_channels);
            } else {
                (void)emit(MidiInputKind::noteOn, channel, data1 & 0x7fU,
                           data2 & 0x7fU, offset, cycle_start, rate, clock_id,
                           events_this_cycle, panic_channels);
            }
            break;
        case 0xb0U:
            if ((data1 & 0x7fU) == 64) {
                (void)emit(MidiInputKind::sustain, channel, 64, data2 & 0x7fU,
                           offset, cycle_start, rate, clock_id,
                           events_this_cycle, panic_channels);
            } else if ((data1 & 0x7fU) == 120 || (data1 & 0x7fU) == 123) {
                // Share the command kind; data1 distinguishes hard sound-off (120)
                // from musical note-off (123) at the live dispatcher.
                (void)emit(MidiInputKind::allNotesOff, channel, data1 & 0x7fU,
                           data2 & 0x7fU, offset, cycle_start, rate, clock_id,
                           events_this_cycle, panic_channels);
            } else {
                (void)emit(MidiInputKind::controlChange, channel, data1 & 0x7fU,
                           data2 & 0x7fU, offset, cycle_start, rate, clock_id,
                           events_this_cycle, panic_channels);
            }
            break;
        case 0xe0U:
            (void)emit(MidiInputKind::pitchBend, channel, data1 & 0x7fU,
                       data2 & 0x7fU, offset, cycle_start, rate, clock_id,
                       events_this_cycle, panic_channels);
            break;
        default:
            // Poly pressure, program change, and channel pressure are valid but
            // have no MidiInputEvent representation. Skip them without declaring
            // capture loss so later channel events in this stream remain usable.
            unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }

    void parse_midi_bytes(const std::uint8_t* bytes, std::uint32_t size,
                          std::uint32_t offset, std::uint64_t cycle_start,
                          std::uint32_t rate, std::uint32_t clock_id,
                          std::uint32_t& events_this_cycle,
                          std::uint16_t& panic_channels) noexcept {
        const auto reset_parser = [&]() noexcept {
            running_status = 0;
            pending_status = 0;
            pending_data_count = 0;
            pending_data_needed = 0;
            in_sysex = false;
        };
        const auto mark_malformed = [&]() noexcept {
            malformed_packets.fetch_add(1, std::memory_order_relaxed);
            record_cycle_loss(MidiCaptureLossReason::malformedPacket, cycle_start,
                              midiInputDroppedEventCountUnknown, false);
            panic_channels = 0xffffU;
            reset_parser();
        };
        bool malformed = false;
        const auto report_malformed = [&]() noexcept {
            malformed = true;
            mark_malformed();
        };
        for (std::uint32_t index = 0; index < size; ++index) {
            const std::uint8_t byte = bytes[index];
            if (byte >= 0xf8U) {
                // Valid real-time bytes may occur between any data bytes and
                // leave parser state intact; malformed reserved bytes reset it
                // while reporting capture loss.
                if (byte == 0xf9U || byte == 0xfdU) {
                    report_malformed();
                    break;
                }
                unsupported_packets.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if ((byte & 0x80U) != 0) {
                if (byte == 0xf7U) {
                    if (pending_status != 0 || !in_sysex) {
                        report_malformed();
                        break;
                    }
                    unsupported_packets.fetch_add(1, std::memory_order_relaxed);
                    in_sysex = false;
                    running_status = 0;
                    pending_status = 0;
                    pending_data_count = 0;
                    pending_data_needed = 0;
                    continue;
                }
                if (in_sysex) {
                    report_malformed();
                    break;
                }
                if (pending_status != 0) {
                    report_malformed();
                    break;
                }
                if (byte == 0xf0U) {
                    in_sysex = true;
                    running_status = 0;
                    pending_data_count = 0;
                    pending_data_needed = 0;
                    continue;
                }
                if (byte >= 0xf0U) {
                    running_status = 0;
                    pending_status = byte;
                    pending_data_count = 0;
                    switch (byte) {
                    case 0xf1U:
                    case 0xf3U:
                        pending_data_needed = 1;
                        break;
                    case 0xf2U:
                        pending_data_needed = 2;
                        break;
                    case 0xf6U:
                        pending_status = 0;
                        pending_data_needed = 0;
                        unsupported_packets.fetch_add(1, std::memory_order_relaxed);
                        break;
                    default:
                        report_malformed();
                        break;
                    }
                    if (malformed || (cycle_loss.present &&
                                      cycle_loss.reason != MidiCaptureLossReason::eventLimit))
                        break;
                    continue;
                }
                running_status = byte;
                pending_status = byte;
                pending_data_count = 0;
                pending_data_needed = ((byte & 0xf0U) == 0xc0U ||
                                       (byte & 0xf0U) == 0xd0U) ? 1 : 2;
                continue;
            }
            if (in_sysex)
                continue;
            if (pending_status == 0) {
                if (running_status == 0) {
                    report_malformed();
                    break;
                }
                pending_status = running_status;
                pending_data_count = 0;
                pending_data_needed = ((running_status & 0xf0U) == 0xc0U ||
                                       (running_status & 0xf0U) == 0xd0U) ? 1 : 2;
            }
            if (pending_data_count < pending_data.size())
                pending_data[pending_data_count++] = byte;
            if (pending_data_count < pending_data_needed)
                continue;

            const std::uint8_t status = pending_status;
            if (status < 0xf0U) {
                const std::uint8_t data1 = pending_data[0];
                const std::uint8_t data2 = pending_data_needed == 2 ? pending_data[1] : 0;
                emit_short_message(status, data1, data2, offset, cycle_start, rate,
                                   clock_id, events_this_cycle, panic_channels);
            } else {
                unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            }
            pending_status = 0;
            pending_data_count = 0;
            pending_data_needed = 0;
            if (cycle_loss.present && cycle_loss.reason != MidiCaptureLossReason::eventLimit)
                break;
        }
    }

    static std::uint8_t scale_u16_to_u7(std::uint16_t value) noexcept {
        return static_cast<std::uint8_t>((static_cast<std::uint32_t>(value) * 127U + 32767U) / 65535U);
    }

    static std::uint8_t scale_u32_to_u7(std::uint32_t value) noexcept {
        const std::uint64_t scaled = static_cast<std::uint64_t>(value) * 127U + 0x7fffffffULL;
        return static_cast<std::uint8_t>(scaled / 0xffffffffULL);
    }

    static std::uint16_t scale_u32_to_u14(std::uint32_t value) noexcept {
        const std::uint64_t scaled = static_cast<std::uint64_t>(value) * 16383U + 0x7fffffffULL;
        return static_cast<std::uint16_t>(scaled / 0xffffffffULL);
    }

    void parse_ump(const std::uint8_t* bytes, std::uint32_t size,
                   std::uint32_t offset, std::uint64_t cycle_start,
                   std::uint32_t rate, std::uint32_t clock_id,
                   std::uint32_t& events_this_cycle,
                   std::uint16_t& panic_channels) noexcept {
        const auto mark_malformed = [&]() noexcept {
            malformed_packets.fetch_add(1, std::memory_order_relaxed);
            record_cycle_loss(MidiCaptureLossReason::malformedPacket,
                              cycle_start, midiInputDroppedEventCountUnknown, false);
            panic_channels = 0xffffU;
        };
        const auto valid_system_message = [](std::uint32_t word) noexcept {
            const auto status = static_cast<std::uint8_t>((word >> 16) & 0xffU);
            const auto data1 = static_cast<std::uint8_t>((word >> 8) & 0xffU);
            const auto data2 = static_cast<std::uint8_t>(word & 0xffU);
            if ((word & 0x00008080U) != 0)
                return false;
            switch (status) {
            case 0xf1U:
            case 0xf3U:
                return data2 == 0;
            case 0xf2U:
                return true;
            case 0xf6U:
            case 0xf7U:
            case 0xf8U:
            case 0xfaU:
            case 0xfbU:
            case 0xfcU:
            case 0xfeU:
            case 0xffU:
                return data1 == 0 && data2 == 0;
            default:
                return false;
            }
        };
        const bool malformed_tail = (size & 3U) != 0;
        if (malformed_tail)
            size -= size & 3U;
        std::uint32_t consumed = 0;
        while (consumed < size) {
            std::uint32_t first{};
            std::memcpy(&first, bytes + consumed, sizeof(first));
            const auto message_type = static_cast<std::uint8_t>(first >> 28);
            const std::uint32_t word_count = static_cast<std::uint32_t>(
                spa_ump_message_size(message_type));
            if (word_count == 0 || word_count * sizeof(std::uint32_t) > size - consumed) {
                mark_malformed();
                break;
            }
            std::uint32_t second{};
            if (word_count > 1)
                std::memcpy(&second, bytes + consumed + sizeof(first), sizeof(second));
            const std::uint8_t channel = static_cast<std::uint8_t>((first >> 16) & 0x0fU);
            if (message_type == 0x1U) {
                if (!valid_system_message(first)) {
                    mark_malformed();
                    break;
                }
                unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            } else if (message_type == 0x2U) {
                const auto status = static_cast<std::uint8_t>((first >> 16) & 0xffU);
                if (status < 0x80U || status >= 0xf0U || (first & 0x00008080U) != 0) {
                    mark_malformed();
                    break;
                }
                const auto data1 = static_cast<std::uint8_t>((first >> 8) & 0x7fU);
                const auto data2 = static_cast<std::uint8_t>(first & 0x7fU);
                emit_short_message(status, data1, data2, offset, cycle_start, rate,
                                   clock_id, events_this_cycle, panic_channels);
            } else if (message_type == 0x4U) {
                const auto status = static_cast<std::uint8_t>((first >> 20) & 0x0fU);
                const auto data1 = static_cast<std::uint8_t>((first >> 8) & 0x7fU);
                switch (status) {
                case 0x8U:
                case 0x9U: {
                    const auto velocity = scale_u16_to_u7(static_cast<std::uint16_t>(second >> 16));
                    emit_short_message(static_cast<std::uint8_t>((status << 4) | channel),
                                       data1, velocity, offset, cycle_start, rate,
                                       clock_id, events_this_cycle, panic_channels);
                    break;
                }
                case 0xbU: {
                    const auto value = scale_u32_to_u7(second);
                    emit_short_message(static_cast<std::uint8_t>(0xb0U | channel),
                                       data1, value, offset, cycle_start, rate,
                                       clock_id, events_this_cycle, panic_channels);
                    break;
                }
                case 0xeU: {
                    const auto value = scale_u32_to_u14(second);
                    (void)emit(MidiInputKind::pitchBend, channel,
                               static_cast<std::uint8_t>(value & 0x7fU),
                               static_cast<std::uint8_t>((value >> 7) & 0x7fU),
                               offset, cycle_start, rate, clock_id,
                               events_this_cycle, panic_channels);
                    break;
                }
                default:
                    // Other MIDI 2.0 channel voice statuses are valid messages,
                    // but are intentionally not represented by MidiInputEvent.
                    unsupported_packets.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            } else {
                // Utility, system, SysEx/data and newer UMP message types are
                // length-checked above, counted, and skipped without affecting
                // channel state or terminating later messages in this payload.
                unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            }
            consumed += word_count * sizeof(std::uint32_t);
            if (cycle_loss.present && cycle_loss.reason != MidiCaptureLossReason::eventLimit)
                break;
        }
        if (malformed_tail) {
            mark_malformed();
        }
    }

    void process_control(const spa_pod_control* control,
                         std::uint64_t cycle_start, std::uint64_t cycle_duration,
                         std::uint32_t rate, std::uint32_t clock_id,
                         std::uint32_t& events_this_cycle,
                         std::uint32_t& controls_this_cycle,
                         std::uint32_t& midi_bytes_this_cycle,
                         std::uint16_t& panic_channels) noexcept {
        if (++controls_this_cycle > kMaximumControlsPerCycle) {
            record_cycle_loss(MidiCaptureLossReason::bufferLimit, cycle_start,
                              midiInputDroppedEventCountUnknown, false);
            panic_channels = 0xffffU;
            return;
        }
        if (control->offset > kMaximumFrameOffset ||
            (cycle_duration != 0 && control->offset >= cycle_duration)) {
            malformed_packets.fetch_add(1, std::memory_order_relaxed);
            record_cycle_loss(MidiCaptureLossReason::malformedPacket, cycle_start,
                              midiInputDroppedEventCountUnknown, false);
            panic_channels = 0xffffU;
            return;
        }
        if (control->value.type != SPA_TYPE_Bytes) {
            unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            const auto sequence = next_sequence();
            std::uint64_t source_frame = cycle_start;
            if (!add_frame_offset(cycle_start, control->offset, source_frame))
                source_frame = std::numeric_limits<std::uint64_t>::max();
            record_cycle_loss(MidiCaptureLossReason::unsupportedMessage, source_frame,
                              1, false, sequence, sequence);
            panic_channels = 0xffffU;
            return;
        }
        const auto payload_size = SPA_POD_BODY_SIZE(&control->value);
        if (payload_size == 0)
            return;
        if (payload_size > kMaximumMidiBytesPerCycle - midi_bytes_this_cycle) {
            record_cycle_loss(MidiCaptureLossReason::bufferLimit, cycle_start,
                              midiInputDroppedEventCountUnknown, false);
            panic_channels = 0xffffU;
            return;
        }
        midi_bytes_this_cycle += payload_size;
        const auto* bytes = static_cast<const std::uint8_t*>(SPA_POD_BODY(&control->value));
        if (control->type == SPA_CONTROL_Midi) {
            parse_midi_bytes(bytes, payload_size, control->offset, cycle_start, rate,
                             clock_id, events_this_cycle, panic_channels);
        } else if (control->type == SPA_CONTROL_UMP) {
            parse_ump(bytes, payload_size, control->offset, cycle_start, rate,
                      clock_id, events_this_cycle, panic_channels);
        } else {
            unsupported_packets.fetch_add(1, std::memory_order_relaxed);
            const auto sequence = next_sequence();
            std::uint64_t source_frame = cycle_start;
            if (!add_frame_offset(cycle_start, control->offset, source_frame))
                source_frame = std::numeric_limits<std::uint64_t>::max();
            record_cycle_loss(MidiCaptureLossReason::unsupportedMessage, source_frame,
                              1, false, sequence, sequence);
            panic_channels = 0xffffU;
        }
    }

    static void on_state_changed(void* userdata, pw_stream_state, pw_stream_state state,
                                 const char* error) {
        auto& self = *static_cast<Impl*>(userdata);
        switch (state) {
        case PW_STREAM_STATE_ERROR: {
            self.current_state.store(MidiInputState::error, std::memory_order_release);
            const bool was_stopping = self.stopping.exchange(true, std::memory_order_acq_rel);
            if (error != nullptr && !was_stopping)
                self.set_error(error);
            if (!was_stopping && self.ever_streamed.load(std::memory_order_acquire)) {
                const std::string_view message = error == nullptr ? std::string_view{} : error;
                const bool disconnected = error == nullptr ||
                    message.find("not found") != std::string_view::npos ||
                    message.find("removed") != std::string_view::npos ||
                    message.find("disconnected") != std::string_view::npos ||
                    message.find("gone") != std::string_view::npos;
                self.emit_terminal(disconnected ? MidiSourceTerminationReason::disconnected
                                                : MidiSourceTerminationReason::streamError);
            }
            break;
        }
        case PW_STREAM_STATE_STREAMING:
            self.ever_streamed.store(true, std::memory_order_release);
            self.current_state.store(MidiInputState::streaming, std::memory_order_release);
            break;
        case PW_STREAM_STATE_CONNECTING:
            self.current_state.store(MidiInputState::connecting, std::memory_order_release);
            break;
        case PW_STREAM_STATE_UNCONNECTED:
        case PW_STREAM_STATE_PAUSED:
            if (!self.stopping.load(std::memory_order_relaxed))
                self.current_state.store(MidiInputState::connecting, std::memory_order_release);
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
        if (id != SPA_PARAM_Format || param == nullptr)
            return;
        std::uint32_t media_type{};
        std::uint32_t media_subtype{};
        if (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
            media_type != SPA_MEDIA_TYPE_application || media_subtype != SPA_MEDIA_SUBTYPE_control) {
            auto& self = *static_cast<Impl*>(userdata);
            self.current_state.store(MidiInputState::error, std::memory_order_release);
            const bool was_stopping = self.stopping.exchange(true, std::memory_order_acq_rel);
            self.set_error("PipeWire negotiated a non-control MIDI format");
            if (!was_stopping && self.ever_streamed.load(std::memory_order_acquire))
                self.emit_terminal(MidiSourceTerminationReason::streamError);
        }
    }

    static void finish_cycle(Impl& self, std::uint64_t cycle_start,
                             std::uint64_t cycle_duration,
                             std::uint32_t rate, std::uint32_t clock_id,
                             std::uint16_t panic_channels) noexcept {
        if (self.cycle_loss.present) {
            self.running_status = 0;
            self.pending_status = 0;
            self.pending_data_count = 0;
            self.pending_data_needed = 0;
            self.in_sysex = false;
        }
        self.emit_capture_loss(self.cycle_loss, cycle_start, cycle_duration, rate, clock_id);
        const auto offset = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(cycle_duration, kMaximumFrameOffset));
        if (panic_channels == 0xffffU) {
            self.panic_all_channels(cycle_start, offset, rate, clock_id);
        } else {
            for (std::uint8_t channel = 0; channel < 16; ++channel) {
                if ((panic_channels & (1U << channel)) != 0)
                    self.panic_channel(channel, cycle_start, offset, rate, clock_id);
            }
        }
        self.emit_watermark(cycle_start, cycle_duration, rate, clock_id);
    }

    static void on_process(void* userdata) {
        auto& self = *static_cast<Impl*>(userdata);
        pw_buffer* pw_buffer = nullptr;
        if (self.stopping.load(std::memory_order_acquire)) {
            pw_buffer = pw_stream_dequeue_buffer(self.stream);
            if (pw_buffer != nullptr)
                (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }
        self.process_active.fetch_add(1, std::memory_order_acq_rel);
        ProcessScope process_scope{self};
        if (self.stopping.load(std::memory_order_acquire)) {
            pw_buffer = pw_stream_dequeue_buffer(self.stream);
            if (pw_buffer != nullptr)
                (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        self.cycle_loss = {};
        const spa_io_position* position = self.position_io.load(std::memory_order_acquire);
        std::uint64_t cycle_start{};
        std::uint64_t cycle_duration{};
        std::uint32_t rate{};
        std::uint32_t clock_id{};
        if (position != nullptr) {
            cycle_start = position->clock.position;
            cycle_duration = position->clock.duration;
            rate = sample_rate_from_fraction(position->clock.rate);
            clock_id = position->clock.id;
        } else {
            pw_time time{};
            if (pw_stream_get_time_n(self.stream, &time, sizeof(time)) == 0) {
                cycle_start = time.ticks;
                rate = sample_rate_from_fraction(time.rate);
            }
        }
        if (rate == 0) {
            rate = self.source_sample_rate.load(std::memory_order_relaxed);
            if (rate == 0)
                rate = 48'000;
            cycle_start = self.last_cycle_start.load(std::memory_order_relaxed) +
                          self.last_cycle_duration.load(std::memory_order_relaxed);
            cycle_duration = 0;
            clock_id = self.last_source_clock_id.load(std::memory_order_relaxed);
            self.unavailable_buffers.fetch_add(1, std::memory_order_relaxed);
        }

        self.active_cycle_start = cycle_start;
        self.active_cycle_duration = cycle_duration;
        self.source_sample_rate.store(rate, std::memory_order_relaxed);
        self.last_cycle_start.store(cycle_start, std::memory_order_relaxed);
        self.last_cycle_duration.store(cycle_duration, std::memory_order_relaxed);
        self.last_source_clock_id.store(clock_id, std::memory_order_relaxed);
        self.processed_cycle.store(true, std::memory_order_release);
        pw_buffer = pw_stream_dequeue_buffer(self.stream);
        if (pw_buffer == nullptr) {
            self.unavailable_buffers.fetch_add(1, std::memory_order_relaxed);
            self.record_cycle_loss(MidiCaptureLossReason::bufferLimit, cycle_start,
                                   midiInputDroppedEventCountUnknown, false);
            self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, 0xffffU);
            return;
        }

        auto* buffer = pw_buffer->buffer;
        if (buffer == nullptr || buffer->n_datas == 0 || buffer->datas == nullptr ||
            buffer->datas[0].data == nullptr || buffer->datas[0].chunk == nullptr) {
            self.malformed_packets.fetch_add(1, std::memory_order_relaxed);
            self.record_cycle_loss(MidiCaptureLossReason::malformedPacket, cycle_start,
                                   midiInputDroppedEventCountUnknown, false);
            self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, 0xffffU);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        auto& data = buffer->datas[0];
        auto& chunk = *data.chunk;
        const std::uint32_t chunk_size = std::min(chunk.size, data.maxsize);
        if (chunk_size == 0) {
            self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, 0);
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }
        const std::uint32_t chunk_offset = data.maxsize == 0 ? 0 : chunk.offset % data.maxsize;
        if (chunk_offset > data.maxsize || chunk_size > data.maxsize - chunk_offset ||
            chunk_size < sizeof(spa_pod)) {
            self.malformed_packets.fetch_add(1, std::memory_order_relaxed);
            self.record_cycle_loss(MidiCaptureLossReason::malformedPacket, cycle_start,
                                   midiInputDroppedEventCountUnknown, false);
            self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, 0xffffU);
            chunk.size = 0;
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }
        const auto* pod = static_cast<const spa_pod*>(
            static_cast<const void*>(static_cast<const std::uint8_t*>(data.data) + chunk_offset));
        if (!spa_pod_is_sequence(pod) || SPA_POD_SIZE(pod) > chunk_size ||
            pod->size < sizeof(spa_pod_sequence_body)) {
            self.malformed_packets.fetch_add(1, std::memory_order_relaxed);
            self.record_cycle_loss(MidiCaptureLossReason::malformedPacket, cycle_start,
                                   midiInputDroppedEventCountUnknown, false);
            self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, 0xffffU);
            chunk.size = 0;
            (void)pw_stream_queue_buffer(self.stream, pw_buffer);
            return;
        }

        const auto* sequence = reinterpret_cast<const spa_pod_sequence*>(pod);
        std::uint32_t events_this_cycle = 0;
        std::uint32_t controls_this_cycle = 0;
        std::uint32_t midi_bytes_this_cycle = 0;
        std::uint16_t panic_channels = 0;
        const std::uint32_t sequence_size = SPA_POD_BODY_SIZE(sequence);
        const auto* control = spa_pod_control_first(&sequence->body);
        while (spa_pod_control_is_inside(&sequence->body, sequence_size, control)) {
            self.process_control(control, cycle_start, cycle_duration, rate, clock_id,
                                 events_this_cycle, controls_this_cycle,
                                 midi_bytes_this_cycle, panic_channels);
            if (controls_this_cycle > kMaximumControlsPerCycle ||
                (self.cycle_loss.present &&
                 self.cycle_loss.reason != MidiCaptureLossReason::eventLimit))
                break;
            control = spa_pod_control_next(control);
        }

        self.finish_cycle(self, cycle_start, cycle_duration, rate, clock_id, panic_channels);
        chunk.offset = 0;
        chunk.size = 0;
        chunk.stride = 1;
        pw_buffer->size = 0;
        (void)pw_stream_queue_buffer(self.stream, pw_buffer);
    }

    bool start_locked(const MidiInputConfig& requested, MidiInputCallback process, void* user) {
        stop_locked(MidiSourceTerminationReason::explicitStop);
        if (process == nullptr || requested.source_slot > midiInputMaxSourceSlot) {
            set_error("invalid MIDI input callback or reserved source slot");
            current_state.store(MidiInputState::error, std::memory_order_release);
            return false;
        }

        config = requested;
        callback = process;
        callback_context = user;
        event_count.store(0, std::memory_order_relaxed);
        rejected_events.store(0, std::memory_order_relaxed);
        malformed_packets.store(0, std::memory_order_relaxed);
        unsupported_packets.store(0, std::memory_order_relaxed);
        input_overflows.store(0, std::memory_order_relaxed);
        unavailable_buffers.store(0, std::memory_order_relaxed);
        capture_loss_events.store(0, std::memory_order_relaxed);
        source_terminated_events.store(0, std::memory_order_relaxed);
        source_sample_rate.store(0, std::memory_order_relaxed);
        last_cycle_start.store(0, std::memory_order_relaxed);
        last_cycle_duration.store(0, std::memory_order_relaxed);
        last_source_clock_id.store(0, std::memory_order_relaxed);
        position_io.store(nullptr, std::memory_order_relaxed);
        stopping.store(false, std::memory_order_relaxed);
        terminal_sent.store(false, std::memory_order_relaxed);
        ever_streamed.store(false, std::memory_order_relaxed);
        processed_cycle.store(false, std::memory_order_relaxed);
        cycle_loss = {};
        active_cycle_start = 0;
        active_cycle_duration = 0;
        running_status = pending_status = pending_data_count = pending_data_needed = 0;
        in_sysex = false;
        current_state.store(MidiInputState::connecting, std::memory_order_release);
        clear_error();
        ensure_pipewire_initialized();

        loop = pw_thread_loop_new("divisi-midi-input", nullptr);
        if (loop == nullptr)
            return fail_start("could not create PipeWire MIDI thread loop");
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context == nullptr)
            return fail_start("could not create PipeWire MIDI context");
        core = pw_context_connect(context, nullptr, 0);
        if (core == nullptr)
            return fail_start("could not connect MIDI input to PipeWire");

        const std::string node_name = "divisi-midi-input-" + std::to_string(requested.source_slot);
        auto* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Midi",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Music",
            PW_KEY_NODE_NAME, node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, "Divisi MIDI input",
            nullptr);
        if (properties == nullptr)
            return fail_start("could not allocate MIDI stream properties");
        if (!requested.source_id.empty())
            pw_properties_set(properties, PW_KEY_TARGET_OBJECT, requested.source_id.c_str());
        stream = pw_stream_new(core, node_name.c_str(), properties);
        if (stream == nullptr)
            return fail_start("could not create PipeWire MIDI capture stream");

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

        std::array<std::byte, 512> pod_storage{};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
        spa_pod_frame format_frame{};
        if (spa_pod_builder_push_object(&builder, &format_frame,
                                        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat) < 0)
            return fail_start("could not create MIDI control format");
        const int add_result = spa_pod_builder_add(&builder,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_application),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_control),
            SPA_FORMAT_CONTROL_types, SPA_POD_CHOICE_FLAGS_Int(kMidiControlMask), 0);
        const auto* format = static_cast<const spa_pod*>(
            spa_pod_builder_pop(&builder, &format_frame));
        if (add_result < 0 || format == nullptr)
            return fail_start("could not build MIDI control format");
        const spa_pod* params[] = {format};
        if (params[0] == nullptr)
            return fail_start("could not build MIDI control format");

        const int result = pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                        PW_STREAM_FLAG_MAP_BUFFERS |
                                        PW_STREAM_FLAG_RT_PROCESS |
                                        PW_STREAM_FLAG_DONT_RECONNECT),
            params, 1);
        if (result < 0)
            return fail_start("could not connect PipeWire MIDI capture stream");
        if (pw_thread_loop_start(loop) < 0)
            return fail_start("could not start PipeWire MIDI thread loop");
        loop_started = true;

        pw_thread_loop_lock(loop);
        for (unsigned int attempt = 0; attempt < 10; ++attempt) {
            const auto current = current_state.load(std::memory_order_acquire);
            if (current == MidiInputState::streaming) {
                pw_thread_loop_unlock(loop);
                return true;
            }
            if (current == MidiInputState::error)
                break;
            (void)pw_thread_loop_timed_wait(loop, 1);
        }
        pw_thread_loop_unlock(loop);
        return fail_start("timed out waiting for PipeWire MIDI source");
    }

    void stop_locked(
        MidiSourceTerminationReason reason = MidiSourceTerminationReason::explicitStop) noexcept {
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
        emit_terminal(reason);
        callback = nullptr;
        callback_context = nullptr;
        position_io.store(nullptr, std::memory_order_release);
        if (current_state.load(std::memory_order_relaxed) != MidiInputState::error)
            current_state.store(MidiInputState::stopped, std::memory_order_release);
    }

    bool fail_start(const char* message) {
        set_error(message);
        current_state.store(MidiInputState::error, std::memory_order_release);
        stop_locked(MidiSourceTerminationReason::startFailure);
        current_state.store(MidiInputState::error, std::memory_order_release);
        return false;
    }
};

MidiInput::MidiInput() : impl_(std::make_unique<Impl>()) {}
MidiInput::~MidiInput() { stop(); }

bool MidiInput::start(const MidiInputConfig& config, MidiInputCallback callback, void* context) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->start_locked(config, callback, context);
}

void MidiInput::stop() noexcept {
    if (impl_ == nullptr)
        return;
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->stop_locked();
}

MidiInputState MidiInput::state() const noexcept {
    return impl_->current_state.load(std::memory_order_acquire);
}

MidiInputStats MidiInput::stats() const noexcept {
    return MidiInputStats{
        .state = state(),
        .events = impl_->event_count.load(std::memory_order_relaxed),
        .rejected_events = impl_->rejected_events.load(std::memory_order_relaxed),
        .malformed_packets = impl_->malformed_packets.load(std::memory_order_relaxed),
        .unsupported_packets = impl_->unsupported_packets.load(std::memory_order_relaxed),
        .input_overflows = impl_->input_overflows.load(std::memory_order_relaxed),
        .unavailable_buffers = impl_->unavailable_buffers.load(std::memory_order_relaxed),
        .capture_loss_events = impl_->capture_loss_events.load(std::memory_order_relaxed),
        .source_terminated_events =
            impl_->source_terminated_events.load(std::memory_order_relaxed),
        .source_sample_rate = impl_->source_sample_rate.load(std::memory_order_relaxed),
    };
}

std::string MidiInput::last_error() const {
    std::lock_guard lock(impl_->error_mutex);
    return impl_->error_message;
}

std::vector<MidiInputSource> MidiInput::enumerate_sources() {
    ensure_pipewire_initialized();
    struct Collector {
        pw_thread_loop* loop{};
        pw_registry* registry{};
        spa_hook registry_listener{};
        spa_hook core_listener{};
        std::vector<MidiInputSource> sources;
        int sync_sequence{};
        bool synced{};
    } collector;

    static const pw_registry_events registry_events = [] {
        pw_registry_events result{};
        result.version = PW_VERSION_REGISTRY_EVENTS;
        result.global = [](void* userdata, std::uint32_t id, std::uint32_t,
                           const char* type, std::uint32_t, const spa_dict* props) {
            if (type == nullptr || props == nullptr ||
                std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
                return;
            const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            const char* media_type = spa_dict_lookup(props, PW_KEY_MEDIA_TYPE);
            const char* media_category = spa_dict_lookup(props, PW_KEY_MEDIA_CATEGORY);
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            if (name == nullptr)
                return;
            const bool midi_class = media_class != nullptr &&
                (std::strcmp(media_class, "Midi/Source") == 0 ||
                 std::strcmp(media_class, "Stream/Output/Control") == 0);
            const bool midi_playback = media_type != nullptr &&
                std::strcmp(media_type, "Midi") == 0 && media_category != nullptr &&
                std::strcmp(media_category, "Playback") == 0;
            if (!midi_class && !midi_playback)
                return;
            const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
            const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
            auto& sources = static_cast<Collector*>(userdata)->sources;
            sources.push_back(MidiInputSource{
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

    collector.loop = pw_thread_loop_new("divisi-midi-enumeration", nullptr);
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
    return collector.sources;
}

} // namespace divisi
