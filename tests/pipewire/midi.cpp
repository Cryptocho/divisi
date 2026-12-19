#include <divisi/midi.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <spawn.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

constexpr std::size_t kCapturedCapacity = 512;

struct EventSlot {
    divisi::MidiInputEvent event{};
    std::atomic<bool> ready{};
};

struct EventCapture {
    std::array<EventSlot, kCapturedCapacity> slots{};
    std::atomic<std::size_t> reserved{};
};

bool capture_event(void* userdata, const divisi::MidiInputEvent& event) noexcept {
    auto& capture = *static_cast<EventCapture*>(userdata);
    const auto index = capture.reserved.fetch_add(1, std::memory_order_relaxed);
    if (index >= capture.slots.size())
        return false;
    capture.slots[index].event = event;
    capture.slots[index].ready.store(true, std::memory_order_release);
    return true;
}

struct RejectOnceCapture {
    EventCapture capture;
    std::atomic<bool> rejected_note{};
};

bool reject_first_note(void* userdata, const divisi::MidiInputEvent& event) noexcept {
    auto& target = *static_cast<RejectOnceCapture*>(userdata);
    if (event.kind == divisi::MidiInputKind::noteOn && event.channel == 9 &&
        !target.rejected_note.exchange(true, std::memory_order_relaxed))
        return false;
    return capture_event(&target.capture, event);
}

struct RejectWatermarkCapture {
    EventCapture capture;
    std::atomic<std::uint64_t> watermark_rejections{};
};

bool reject_watermark(void* userdata, const divisi::MidiInputEvent& event) noexcept {
    auto& target = *static_cast<RejectWatermarkCapture*>(userdata);
    if (event.kind == divisi::MidiInputKind::watermark) {
        target.watermark_rejections.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return capture_event(&target.capture, event);
}

bool ignore_event(void*, const divisi::MidiInputEvent&) noexcept {
    return true;
}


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

bool start_midi_sender(ChildProcess& child, const char* path,
                       const char* node_name = "divisi-test-midi-source",
                       std::uint32_t flood_count = 0,
                       std::uint32_t interval_ms = 100,
                       const char* pattern = nullptr) {
    std::array<char*, 12> arguments{};
    std::string flood_argument;
    const std::string interval_argument = std::to_string(interval_ms);
    std::size_t count = 0;
    arguments[count++] = const_cast<char*>(path);
    arguments[count++] = const_cast<char*>("--node-name");
    arguments[count++] = const_cast<char*>(node_name);
    arguments[count++] = const_cast<char*>("--interval-ms");
    arguments[count++] = const_cast<char*>(interval_argument.c_str());
    arguments[count++] = const_cast<char*>("--duration-ms");
    arguments[count++] = const_cast<char*>("10000");
    if (flood_count != 0) {
        flood_argument = std::to_string(flood_count);
        arguments[count++] = const_cast<char*>("--flood-count");
        arguments[count++] = const_cast<char*>(flood_argument.c_str());
    }
    if (pattern != nullptr) {
        arguments[count++] = const_cast<char*>("--pattern");
        arguments[count++] = const_cast<char*>(pattern);
    }
    arguments[count] = nullptr;
    return posix_spawn(&child.pid, path, nullptr, nullptr, arguments.data(), environ) == 0;
}

bool wait_for_midi_source(std::vector<divisi::MidiInputSource>& sources,
                          const char* node_name = "divisi-test-midi-source") {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        sources = divisi::MidiInput::enumerate_sources();
        if (std::any_of(sources.begin(), sources.end(), [&](const auto& source) {
                return source.name == node_name;
            }))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

std::vector<divisi::MidiInputEvent> captured_events(const EventCapture& capture) {
    std::vector<divisi::MidiInputEvent> result;
    const auto count = std::min(capture.reserved.load(std::memory_order_acquire),
                                capture.slots.size());
    result.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        if (capture.slots[index].ready.load(std::memory_order_acquire))
            result.push_back(capture.slots[index].event);
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.sourceSequence < b.sourceSequence;
    });
    return result;
}

bool has_event(const std::vector<divisi::MidiInputEvent>& events,
               divisi::MidiInputKind kind, std::uint8_t data1, std::uint8_t data2) {
    return std::any_of(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == kind && event.channel == 9 &&
               event.data1 == data1 && event.data2 == data2;
    });
}

} // namespace

TEST_CASE("PipeWireMidi: rejects the reserved Live keyboard source slot") {
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = {},
        .source_slot = 63,
    };
    CHECK_FALSE(input.start(config, ignore_event, nullptr));
    CHECK(input.state() == divisi::MidiInputState::error);
    CHECK(input.last_error() == "invalid MIDI input callback or reserved source slot");
}

TEST_CASE("PipeWireMidi: missing source startup does not fabricate capture boundaries") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = "divisi-test-missing-midi-source",
        .source_slot = 0,
    };
    (void)input.start(config, capture_event, &capture);
    const auto stats = input.stats();
    CHECK(stats.rejected_events == 0);
    CHECK(stats.input_overflows == 0);
    CHECK(stats.capture_loss_events == 0);
    CHECK(stats.source_terminated_events == 0);
    const auto events = captured_events(capture);
    CHECK(std::none_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss ||
               event.kind == divisi::MidiInputKind::sourceTerminated;
    }));
    input.stop();
}

TEST_CASE("PipeWireMidi: private software source preserves channel, packet offsets and safety") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path));

    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources));
    const auto source = std::find_if(sources.begin(), sources.end(), [](const auto& item) {
        return item.name == "divisi-test-midi-source";
    });
    REQUIRE(source != sources.end());

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 7,
    };
    REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());
    CHECK(input.state() == divisi::MidiInputState::streaming);

    const auto event_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::vector<divisi::MidiInputEvent> events;
    while (std::chrono::steady_clock::now() < event_deadline) {
        events = captured_events(capture);
        const bool saw_note = has_event(events, divisi::MidiInputKind::noteOn, 60, 100);
        const bool saw_cc = has_event(events, divisi::MidiInputKind::controlChange, 1, 80);
        const bool saw_bend = has_event(events, divisi::MidiInputKind::pitchBend, 0x20, 0x50);
        if (saw_note && saw_cc && saw_bend && events.size() >= 8)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    CHECK(events.size() >= 8);
    CHECK(has_event(events, divisi::MidiInputKind::noteOn, 60, 100));
    CHECK(has_event(events, divisi::MidiInputKind::sustain, 64, 127));
    CHECK(has_event(events, divisi::MidiInputKind::controlChange, 1, 80));
    CHECK(has_event(events, divisi::MidiInputKind::pitchBend, 0x20, 0x50));
    CHECK(has_event(events, divisi::MidiInputKind::noteOff, 60, 45));
    CHECK(has_event(events, divisi::MidiInputKind::noteOff, 61, 0));
    CHECK(has_event(events, divisi::MidiInputKind::sustain, 64, 0));
    CHECK(has_event(events, divisi::MidiInputKind::allNotesOff, 123, 0));
    CHECK(has_event(events, divisi::MidiInputKind::allNotesOff, 120, 0));
    CHECK(events.front().sourceSequence > 0);
    CHECK(std::any_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::watermark;
    }));
    CHECK(std::all_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::watermark ||
               event.kind == divisi::MidiInputKind::captureLoss ||
               event.kind == divisi::MidiInputKind::sourceTerminated ||
               (event.channel == 9 && event.sourceSlot == 7 && event.sourceSampleRate > 0 &&
                event.sourceFrame == event.cycleStartFrame + event.frameOffset);
    }));
    CHECK(std::adjacent_find(events.begin(), events.end(), [](const auto& a, const auto& b) {
        return b.sourceSequence <= a.sourceSequence;
    }) == events.end());

    std::array<bool, 128> offsets{};
    for (const auto& event : events) {
        if (event.frameOffset < offsets.size())
            offsets[event.frameOffset] = true;
    }
    CHECK(std::count(offsets.begin(), offsets.end(), true) >= 8);
    const auto live_stats = input.stats();
    CHECK(live_stats.events >= 8);
    CHECK(live_stats.input_overflows == 0);
    CHECK(live_stats.unavailable_buffers == 0);
    CHECK(live_stats.capture_loss_events == 0);

    input.stop();
    events = captured_events(capture);
    std::array<bool, 16> panic_channels{};
    for (const auto& event : events) {
        if (event.kind == divisi::MidiInputKind::allNotesOff && event.data1 == 123 &&
            event.channel < panic_channels.size())
            panic_channels[event.channel] = true;
    }
    std::uint64_t latest_all_off_sequence = 0;
    std::uint64_t final_watermark_sequence = 0;
    const divisi::MidiInputEvent* terminal = nullptr;
    for (const auto& event : events) {
        if (event.kind == divisi::MidiInputKind::allNotesOff)
            latest_all_off_sequence = std::max(latest_all_off_sequence, event.sourceSequence);
        if (event.kind == divisi::MidiInputKind::watermark)
            final_watermark_sequence = std::max(final_watermark_sequence, event.sourceSequence);
        if (event.kind == divisi::MidiInputKind::sourceTerminated)
            terminal = &event;
    }
    REQUIRE(terminal != nullptr);
    CHECK(terminal->terminationReason == divisi::MidiSourceTerminationReason::explicitStop);
    CHECK(terminal->sourceSequence > latest_all_off_sequence);
    CHECK(final_watermark_sequence > terminal->sourceSequence);
    CHECK(std::none_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss;
    }));
    CHECK(std::all_of(panic_channels.begin(), panic_channels.end(), [](bool value) { return value; }));
    CHECK(input.stats().source_terminated_events == 1);
    CHECK(input.state() == divisi::MidiInputState::stopped);
    sender.stop();

}

TEST_CASE("PipeWireMidi: skips well-formed MIDI messages without losing later channel events") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    constexpr char node_name[] = "divisi-test-midi-mixed-source";
    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path, node_name, 0, 1'000, "mixed"));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources, node_name));
    const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
        return item.name == node_name;
    });
    REQUIRE(source != sources.end());

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 13,
    };
    REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());

    std::vector<divisi::MidiInputEvent> events;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        events = captured_events(capture);
        if (std::count_if(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::noteOn ||
                       event.kind == divisi::MidiInputKind::noteOff;
            }) == 5)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOn &&
               event.channel == 1 && event.data1 == 60 && event.data2 == 100;
    }) == 1);
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOff &&
               event.channel == 1 && event.data1 == 61 && event.data2 == 0;
    }) == 1);
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOff &&
               event.channel == 1 && event.data1 == 60 && event.data2 == 45;
    }) == 1);
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return (event.kind == divisi::MidiInputKind::noteOn ||
                event.kind == divisi::MidiInputKind::noteOff) &&
               event.channel == 0 && event.data1 == 62;
    }) == 2);
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOn ||
               event.kind == divisi::MidiInputKind::noteOff;
    }) == 5);
    CHECK(std::none_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss ||
               (event.kind == divisi::MidiInputKind::noteOn && event.data1 == 64);
    }));
    const auto stats = input.stats();
    CHECK(stats.unsupported_packets >= 10);
    CHECK(stats.malformed_packets == 0);
    CHECK(stats.input_overflows == 0);
    CHECK(stats.capture_loss_events == 0);

    input.stop();
    sender.stop();
}

TEST_CASE("PipeWireMidi: skips MIDI 2 and SysEx UMP by complete message length") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    constexpr char node_name[] = "divisi-test-midi-ump-source";
    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path, node_name, 0, 1'000, "ump"));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources, node_name));
    const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
        return item.name == node_name;
    });
    REQUIRE(source != sources.end());

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 14,
    };
    REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());

    std::vector<divisi::MidiInputEvent> events;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        events = captured_events(capture);
        if (std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::noteOff &&
                       event.channel == 0 && event.data1 == 60;
            }))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOn &&
               event.channel == 0 && event.data1 == 60 && event.data2 == 127;
    }) == 1);
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOff &&
               event.channel == 0 && event.data1 == 60;
    }) == 1);
    CHECK(std::none_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss;
    }));
    const auto stats = input.stats();
    CHECK(stats.unsupported_packets >= 7);
    CHECK(stats.malformed_packets == 0);
    CHECK(stats.input_overflows == 0);
    CHECK(stats.capture_loss_events == 0);

    input.stop();
    sender.stop();
}

TEST_CASE("PipeWireMidi: truncated MIDI and UMP messages still produce safety loss") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    for (const auto& fixture : std::array{
             std::pair{"divisi-test-midi-truncated-source", "malformed"},
             std::pair{"divisi-test-ump-truncated-source", "truncated-ump"}}) {
        ChildProcess sender;
        REQUIRE(start_midi_sender(sender, sender_path, fixture.first, 0, 1'000, fixture.second));
        std::vector<divisi::MidiInputSource> sources;
        REQUIRE(wait_for_midi_source(sources, fixture.first));
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return item.name == fixture.first;
        });
        REQUIRE(source != sources.end());

        EventCapture capture;
        divisi::MidiInput input;
        const divisi::MidiInputConfig config{
            .source_id = source->name,
            .source_slot = fixture.second[0] == 'm' ? 15U : 16U,
        };
        REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());

        std::vector<divisi::MidiInputEvent> events;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            events = captured_events(capture);
            const bool saw_loss = std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::captureLoss;
            });
            const bool saw_watermark = std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::watermark;
            });
            if (saw_loss && saw_watermark)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const auto loss = std::find_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind == divisi::MidiInputKind::captureLoss;
        });
        REQUIRE(loss != events.end());
        CHECK(loss->lossReason == divisi::MidiCaptureLossReason::malformedPacket);
        CHECK_FALSE(loss->droppedEventCountExact);
        CHECK(input.stats().malformed_packets >= 1);
        CHECK(input.stats().capture_loss_events >= 1);
        CHECK(std::none_of(events.begin(), events.end(), [](const auto& event) {
            return event.kind == divisi::MidiInputKind::noteOn;
        }));
        std::array<bool, 16> panic_channels{};
        for (const auto& event : events) {
            if (event.kind == divisi::MidiInputKind::allNotesOff &&
                event.channel < panic_channels.size())
                panic_channels[event.channel] = true;
        }
        CHECK(std::all_of(panic_channels.begin(), panic_channels.end(),
                          [](bool value) { return value; }));
        input.stop();
        sender.stop();
    }
}

TEST_CASE("PipeWireMidi: rejected event causes a channel-specific safety panic") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources));
    const auto source = std::find_if(sources.begin(), sources.end(), [](const auto& item) {
        return item.name == "divisi-test-midi-source";
    });
    REQUIRE(source != sources.end());

    RejectOnceCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 9,
    };
    REQUIRE_MESSAGE(input.start(config, reject_first_note, &capture), input.last_error());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           !capture.rejected_note.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(capture.rejected_note.load(std::memory_order_acquire));
    std::vector<divisi::MidiInputEvent> events;
    const auto loss_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < loss_deadline) {
        events = captured_events(capture.capture);
        if (std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::captureLoss;
            }))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto stats = input.stats();
    CHECK(stats.rejected_events >= 1);
    CHECK(stats.input_overflows >= 1);
    CHECK(stats.capture_loss_events == 1);
    const auto loss = std::find_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss;
    });
    REQUIRE(loss != events.end());
    CHECK(loss->lossReason == divisi::MidiCaptureLossReason::downstreamRejected);
    CHECK(loss->droppedEventCount == 1);
    CHECK_FALSE(loss->droppedEventCountExact);
    CHECK(loss->lossFirstSequence != 0);
    CHECK(loss->lossFirstSequence == loss->lossLastSequence);
    CHECK(loss->sourceFrame == loss->lossEndFrame);
    const auto panic = std::find_if(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == divisi::MidiInputKind::allNotesOff && event.channel == 9 &&
               event.sourceSequence > loss->sourceSequence;
    });
    REQUIRE(panic != events.end());
    const auto watermark = std::find_if(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == divisi::MidiInputKind::watermark &&
               event.sourceSequence > panic->sourceSequence;
    });
    CHECK(watermark != events.end());
    input.stop();
    events = captured_events(capture.capture);
    CHECK(std::any_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::sourceTerminated &&
               event.terminationReason == divisi::MidiSourceTerminationReason::explicitStop;
    }));
    sender.stop();
}

TEST_CASE("PipeWireMidi: event cap publishes exact loss before panic and watermark") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    constexpr char node_name[] = "divisi-test-midi-flood-source";
    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path, node_name, 300, 1'000));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources, node_name));
    const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
        return item.name == node_name;
    });
    REQUIRE(source != sources.end());

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 10,
    };
    REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());

    std::vector<divisi::MidiInputEvent> events;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < deadline) {
        events = captured_events(capture);
        if (std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::captureLoss;
            }))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto loss = std::find_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss;
    });
    REQUIRE(loss != events.end());
    CHECK(loss->lossReason == divisi::MidiCaptureLossReason::eventLimit);
    CHECK(loss->droppedEventCount == 44);
    CHECK(loss->droppedEventCountExact);
    CHECK(loss->lossFirstSequence != 0);
    CHECK(loss->lossLastSequence - loss->lossFirstSequence + 1 == loss->droppedEventCount);
    CHECK(loss->sourceSequence > loss->lossLastSequence);
    CHECK(std::count_if(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == divisi::MidiInputKind::noteOn &&
               event.sourceSequence < loss->sourceSequence;
    }) == 256);
    const auto panic = std::find_if(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == divisi::MidiInputKind::allNotesOff && event.channel == 9 &&
               event.sourceSequence > loss->sourceSequence;
    });
    REQUIRE(panic != events.end());
    const auto watermark = std::find_if(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == divisi::MidiInputKind::watermark &&
               event.sourceSequence > panic->sourceSequence;
    });
    REQUIRE(watermark != events.end());
    CHECK(input.stats().capture_loss_events == 1);
    CHECK(input.stats().input_overflows == 1);
    input.stop();
    sender.stop();
    events = captured_events(capture);
    CHECK(std::any_of(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::sourceTerminated &&
               event.terminationReason == divisi::MidiSourceTerminationReason::explicitStop;
    }));
}

TEST_CASE("PipeWireMidi: reserved MIDI bytes terminate parsing after event saturation") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    struct Fixture {
        const char* nodeName;
        const char* pattern;
        std::uint32_t sourceSlot;
    };
    for (const auto& fixture : std::array{
             Fixture{"divisi-test-midi-saturated-f4-source", "saturated-f4", 17},
             Fixture{"divisi-test-midi-saturated-f5-source", "saturated-f5", 18}}) {
        ChildProcess sender;
        REQUIRE(start_midi_sender(sender, sender_path, fixture.nodeName, 257, 1'000, fixture.pattern));
        std::vector<divisi::MidiInputSource> sources;
        REQUIRE(wait_for_midi_source(sources, fixture.nodeName));
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return item.name == fixture.nodeName;
        });
        REQUIRE(source != sources.end());

        EventCapture capture;
        divisi::MidiInput input;
        const divisi::MidiInputConfig config{
            .source_id = source->name,
            .source_slot = fixture.sourceSlot,
        };
        REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());

        std::vector<divisi::MidiInputEvent> events;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < deadline) {
            events = captured_events(capture);
            if (std::any_of(events.begin(), events.end(), [](const auto& event) {
                    return event.kind == divisi::MidiInputKind::captureLoss;
                }))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const auto loss = std::find_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind == divisi::MidiInputKind::captureLoss;
        });
        REQUIRE(loss != events.end());
        CHECK(loss->lossReason == divisi::MidiCaptureLossReason::eventLimit);
        CHECK(input.stats().malformed_packets == 1);
        // Tune Request (0xf6) follows the reserved byte in the fixture. It must
        // remain unparsed; otherwise the parser continued after the malformed status.
        CHECK(input.stats().unsupported_packets == 0);
        CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind == divisi::MidiInputKind::noteOn;
        }) == 256);
        input.stop();
        sender.stop();
    }
}

TEST_CASE("PipeWireMidi: source removal emits loss, panic, terminal boundary and final watermark") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    constexpr char node_name[] = "divisi-test-midi-disconnect-source";
    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path, node_name));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources, node_name));
    const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
        return item.name == node_name;
    });
    REQUIRE(source != sources.end());

    EventCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 11,
    };
    REQUIRE_MESSAGE(input.start(config, capture_event, &capture), input.last_error());
    const auto note_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool saw_note = false;
    while (std::chrono::steady_clock::now() < note_deadline) {
        const auto events = captured_events(capture);
        saw_note = has_event(events, divisi::MidiInputKind::noteOn, 60, 100);
        if (saw_note)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(saw_note);

    sender.stop();
    std::vector<divisi::MidiInputEvent> events;
    const auto terminal_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < terminal_deadline) {
        events = captured_events(capture);
        if (std::any_of(events.begin(), events.end(), [](const auto& event) {
                return event.kind == divisi::MidiInputKind::sourceTerminated;
            }))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(input.state() == divisi::MidiInputState::error);
    const auto loss = std::find_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::captureLoss;
    });
    const auto terminal = std::find_if(events.begin(), events.end(), [](const auto& event) {
        return event.kind == divisi::MidiInputKind::sourceTerminated;
    });
    REQUIRE(loss != events.end());
    REQUIRE(terminal != events.end());
    CHECK(loss->lossReason == divisi::MidiCaptureLossReason::sourceDisconnected);
    CHECK(loss->droppedEventCount == divisi::midiInputDroppedEventCountUnknown);
    CHECK_FALSE(loss->droppedEventCountExact);
    CHECK(terminal->terminationReason != divisi::MidiSourceTerminationReason::explicitStop);
    CHECK(terminal->terminationReason != divisi::MidiSourceTerminationReason::startFailure);
    const auto latest_all_off = std::max_element(events.begin(), events.end(),
        [](const auto& left, const auto& right) {
            const bool left_panic = left.kind == divisi::MidiInputKind::allNotesOff;
            const bool right_panic = right.kind == divisi::MidiInputKind::allNotesOff;
            if (left_panic != right_panic)
                return !left_panic;
            return left.sourceSequence < right.sourceSequence;
        });
    REQUIRE(latest_all_off != events.end());
    CHECK(latest_all_off->kind == divisi::MidiInputKind::allNotesOff);
    CHECK(loss->sourceSequence < latest_all_off->sourceSequence);
    CHECK(latest_all_off->sourceSequence < terminal->sourceSequence);
    const auto final_watermark = std::max_element(events.begin(), events.end(),
        [](const auto& left, const auto& right) {
            const bool left_watermark = left.kind == divisi::MidiInputKind::watermark;
            const bool right_watermark = right.kind == divisi::MidiInputKind::watermark;
            if (left_watermark != right_watermark)
                return !left_watermark;
            return left.sourceSequence < right.sourceSequence;
        });
    REQUIRE(final_watermark != events.end());
    CHECK(final_watermark->sourceSequence > terminal->sourceSequence);
    CHECK(input.stats().capture_loss_events == 1);
    CHECK(input.stats().source_terminated_events == 1);
    input.stop();
    CHECK(input.stats().source_terminated_events == 1);
}

TEST_CASE("PipeWireMidi: rejected watermarks do not count as input data overflows") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const char* sender_path = std::getenv("DIVISI_PRIVATE_MIDI_SENDER");
    REQUIRE(sender_path != nullptr);
    REQUIRE(sender_path[0] != '\0');

    ChildProcess sender;
    REQUIRE(start_midi_sender(sender, sender_path));
    std::vector<divisi::MidiInputSource> sources;
    REQUIRE(wait_for_midi_source(sources));
    const auto source = std::find_if(sources.begin(), sources.end(), [](const auto& item) {
        return item.name == "divisi-test-midi-source";
    });
    REQUIRE(source != sources.end());

    RejectWatermarkCapture capture;
    divisi::MidiInput input;
    const divisi::MidiInputConfig config{
        .source_id = source->name,
        .source_slot = 12,
    };
    REQUIRE_MESSAGE(input.start(config, reject_watermark, &capture), input.last_error());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           capture.watermark_rejections.load(std::memory_order_acquire) == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(capture.watermark_rejections.load(std::memory_order_acquire) > 0);
    CHECK(input.stats().rejected_events > 0);
    CHECK(input.stats().input_overflows == 0);
    CHECK(input.stats().capture_loss_events == 0);
    input.stop();
    CHECK(input.stats().input_overflows == 0);
    sender.stop();
}
