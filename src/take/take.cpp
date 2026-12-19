#include <divisi/take.hpp>

#include <divisi/timeline_clock.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace divisi {
namespace {

using Json = nlohmann::json;
constexpr std::int64_t kBeatTicks = 1'000'000'000;

[[nodiscard]] std::uint32_t takeSampleRate(double sampleRate) {
    if (!std::isfinite(sampleRate) || sampleRate <= 0.0 ||
        std::floor(sampleRate) != sampleRate ||
        sampleRate > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        throw std::invalid_argument("take sample rate must be a finite positive integer");
    }
    return static_cast<std::uint32_t>(sampleRate);
}

[[nodiscard]] TimelineClock takeClock(const Project& project, double sampleRate) {
    Project clockProject = project;
    if (clockProject.tempoMap.empty())
        clockProject.tempoMap.push_back({MusicalTime{0, 1}, 120.0, {}});
    if (clockProject.timeSignatureMap.empty())
        clockProject.timeSignatureMap.push_back({MusicalTime{0, 1}, 4, 4, {}});
    return TimelineClock(clockProject, takeSampleRate(sampleRate));
}

[[nodiscard]] long double qnAtFrame(const TimelineClock& clock, std::uint64_t frame) noexcept {
    return clock.at_frame(frame).qn;
}

[[nodiscard]] MusicalTime rationalBeat(long double beat) {
    if (!std::isfinite(beat) || beat < -1.0e-12L ||
        beat > static_cast<long double>(std::numeric_limits<std::int64_t>::max()) /
                   static_cast<long double>(kBeatTicks))
        throw std::overflow_error("take time is outside the representable musical range");
    if (beat < 0.0L) beat = 0.0L;
    const long double ticks = std::floor(beat * static_cast<long double>(kBeatTicks) + 0.5L);
    return MusicalTime{static_cast<std::int64_t>(ticks), kBeatTicks};
}

[[nodiscard]] Json timeJson(const MusicalTime& time) {
    return Json{{"numerator", time.numerator}, {"denominator", time.denominator}};
}

[[nodiscard]] bool idExists(const Project& project, std::string_view id) {
    if (project.id == id) return true;
    for (const auto& item : project.outputs) if (item.id == id) return true;
    for (const auto& track : project.tracks) {
        if (track.id == id) return true;
        for (const auto& send : track.sends) if (send.id == id) return true;
    }
    for (const auto& item : project.devices) if (item.id == id) return true;
    for (const auto& pattern : project.patterns) {
        if (pattern.id == id) return true;
        for (const auto& note : pattern.notes) if (note.id == id) return true;
        for (const auto& control : pattern.midiControls) if (control.id == id) return true;
    }
    for (const auto& item : project.clips) if (item.id == id) return true;
    for (const auto& item : project.automation) if (item.id == id) return true;
    for (const auto& item : project.modulations) if (item.id == id) return true;
    for (const auto& item : project.assets) if (item.id == id) return true;
    return false;
}

[[nodiscard]] std::uint64_t saturatingAdd(std::uint64_t left, std::uint64_t right) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left)
        return std::numeric_limits<std::uint64_t>::max();
    return left + right;
}

struct Position {
    std::uint64_t timelineFrame{};
    std::uint64_t loopPass{};
};

struct CapturedEvent {
    MidiTakeEvent event;
    std::uint64_t arrival{};
};

struct OpenNote {
    MidiTakeEvent onset;
    bool active{true};
    bool keyHeld{true};
    bool sustained{};
};

struct ClosedNote {
    MidiTakeEvent onset;
    Position release;
    std::uint64_t releaseMonotonic{};
};

[[nodiscard]] bool eventKindValid(MidiTakeEventKind kind) noexcept {
    switch (kind) {
    case MidiTakeEventKind::noteOn:
    case MidiTakeEventKind::noteOff:
    case MidiTakeEventKind::sustain:
    case MidiTakeEventKind::allNotesOff:
    case MidiTakeEventKind::controlChange:
    case MidiTakeEventKind::pitchBend:
        return true;
    }
    return false;
}

} // namespace

struct MidiTakeRecorder::Impl {
    explicit Impl(MidiTakeStart value)
        : start(std::move(value)), clock(takeClock(start.project, start.sampleRate)) {
        if (start.takeId.empty() || start.branch.empty() || start.headRevision.empty() || start.trackId.empty())
            throw std::invalid_argument("take id, branch, head revision, and track id are required");
        const Track* targetTrack = findTrack(start.project, start.trackId);
        if (!targetTrack)
            throw std::invalid_argument("take target track does not exist in the frozen project");
        if (targetTrack->kind != TrackKind::instrument)
            throw std::invalid_argument("MIDI take target must be an instrument track");
        if (start.loop) {
            if (start.loop->endFrame <= start.loop->startFrame)
                throw std::invalid_argument("take loop must have positive frame length");
            if (start.timelineStartFrame < start.loop->startFrame ||
                start.timelineStartFrame >= start.loop->endFrame)
                throw std::invalid_argument("loop take must start inside its frozen loop region");
        }
    }

    [[nodiscard]] Position normalize(Position position) const {
        if (!start.loop) return position;
        if (position.timelineFrame == start.loop->endFrame) {
            if (position.loopPass == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("loop pass counter overflow");
            position.timelineFrame = start.loop->startFrame;
            ++position.loopPass;
        }
        if (position.timelineFrame < start.loop->startFrame ||
            position.timelineFrame >= start.loop->endFrame)
            throw std::invalid_argument("loop capture position is outside the frozen loop region");
        return position;
    }

    [[nodiscard]] std::uint64_t loopCoordinate(Position position) const {
        if (!start.loop) throw std::logic_error("loop coordinate requested for a regular take");
        position = normalize(position);
        if (position.loopPass < start.loopPassStart)
            throw std::invalid_argument("loop pass moved behind the frozen take start");
        const std::uint64_t loopLength = start.loop->endFrame - start.loop->startFrame;
        const std::uint64_t passDelta = position.loopPass - start.loopPassStart;
        const std::uint64_t offset = position.timelineFrame - start.loop->startFrame;
        if (passDelta > (std::numeric_limits<std::uint64_t>::max() - offset) / loopLength)
            throw std::overflow_error("looped take exceeds the supported frame range");
        return passDelta * loopLength + offset;
    }

    [[nodiscard]] Position positionAtCoordinate(std::uint64_t coordinate) const {
        const std::uint64_t loopLength = start.loop->endFrame - start.loop->startFrame;
        const std::uint64_t passDelta = coordinate / loopLength;
        if (passDelta > std::numeric_limits<std::uint64_t>::max() - start.loopPassStart)
            throw std::overflow_error("loop pass counter overflow");
        return {start.loop->startFrame + coordinate % loopLength,
                start.loopPassStart + passDelta};
    }

    [[nodiscard]] Position boundaryPosition(const MidiTakeBoundary& boundary) const {
        return normalize({boundary.timelineFrame, boundary.loopPass});
    }

    [[nodiscard]] TakePlan invalidPlan(std::string message) const {
        TakePlan result;
        result.state = TakePlanState::invalid;
        result.error = std::move(message);
        result.takeId = start.takeId;
        result.projectId = start.project.id;
        result.branch = start.branch;
        result.expectedHead = start.headRevision;
        result.trackId = start.trackId;
        result.looped = start.loop.has_value();
        result.overflowed = overflowed;
        result.droppedEvents = droppedEvents;
        result.rejectedEvents = rejectedEvents;
        result.operations = Json::array();
        return result;
    }

    MidiTakeStart start;
    TimelineClock clock;
    std::vector<CapturedEvent> events;
    std::uint64_t nextArrival{};
    std::uint64_t droppedEvents{};
    std::uint64_t rejectedEvents{};
    bool overflowed{};
    std::optional<TakePlan> finalPlan;
};

bool TakePlan::commitEligible(bool acceptIncomplete) const noexcept {
    if (state == TakePlanState::ready) return operations.is_array() && !operations.empty();
    if (state == TakePlanState::incomplete && acceptIncomplete)
        return operations.is_array() && !operations.empty();
    return false;
}

bool TakePlan::matchesBase(std::string_view project, std::string_view branchName,
                           std::string_view head) const noexcept {
    return project == projectId && branchName == branch && head == expectedHead;
}

MidiTakeRecorder::MidiTakeRecorder(MidiTakeStart start)
    : impl_(std::make_unique<Impl>(std::move(start))) {}
MidiTakeRecorder::~MidiTakeRecorder() = default;
MidiTakeRecorder::MidiTakeRecorder(MidiTakeRecorder&&) noexcept = default;
MidiTakeRecorder& MidiTakeRecorder::operator=(MidiTakeRecorder&&) noexcept = default;

bool MidiTakeRecorder::record(const MidiTakeEvent& event) {
    if (!impl_ || impl_->finalPlan) return false;
    const bool basicValid = eventKindValid(event.kind) && event.channel <= 15 &&
                            event.monotonicFrame >= impl_->start.monotonicStartFrame;
    const bool payloadValid = [&] {
        switch (event.kind) {
        case MidiTakeEventKind::controlChange:
            return event.controller <= 127 && event.value <= 127;
        case MidiTakeEventKind::pitchBend:
            return event.controller == 0 && event.value <= 16383;
        case MidiTakeEventKind::noteOn:
        case MidiTakeEventKind::noteOff:
        case MidiTakeEventKind::sustain:
        case MidiTakeEventKind::allNotesOff:
            return event.pitch <= 127 && event.velocity <= 127;
        }
        return false;
    }();
    const bool valid = basicValid && payloadValid;
    if (!valid) {
        impl_->rejectedEvents = saturatingAdd(impl_->rejectedEvents, 1);
        return false;
    }
    impl_->events.push_back({event, impl_->nextArrival++});
    return true;
}

void MidiTakeRecorder::markOverflow(std::uint64_t droppedEvents) noexcept {
    if (!impl_ || impl_->finalPlan) return;
    impl_->overflowed = impl_->overflowed || droppedEvents != 0;
    impl_->droppedEvents = saturatingAdd(impl_->droppedEvents, droppedEvents);
}

TakePlan MidiTakeRecorder::finish(std::uint64_t stopMonotonicFrame) {
    if (!impl_) return {};
    if (impl_->finalPlan) return *impl_->finalPlan;
    MidiTakeBoundary stop;
    stop.monotonicFrame = stopMonotonicFrame;
    if (stopMonotonicFrame >= impl_->start.monotonicStartFrame) {
        const std::uint64_t elapsed = stopMonotonicFrame - impl_->start.monotonicStartFrame;
        if (impl_->start.loop) {
            const std::uint64_t loopLength = impl_->start.loop->endFrame - impl_->start.loop->startFrame;
            const std::uint64_t initialOffset = impl_->start.timelineStartFrame - impl_->start.loop->startFrame;
            if (elapsed <= std::numeric_limits<std::uint64_t>::max() - initialOffset) {
                const std::uint64_t coordinate = initialOffset + elapsed;
                const std::uint64_t passDelta = coordinate / loopLength;
                if (passDelta <= std::numeric_limits<std::uint64_t>::max() - impl_->start.loopPassStart) {
                    stop.timelineFrame = impl_->start.loop->startFrame + coordinate % loopLength;
                    stop.loopPass = impl_->start.loopPassStart + passDelta;
                }
            }
        } else if (elapsed <= std::numeric_limits<std::uint64_t>::max() - impl_->start.timelineStartFrame) {
            stop.timelineFrame = impl_->start.timelineStartFrame + elapsed;
        }
    }
    return finish(stop);
}

TakePlan MidiTakeRecorder::finish(MidiTakeBoundary stop) {
    if (!impl_) return {};
    if (impl_->finalPlan) return *impl_->finalPlan;
    auto& state = *impl_;
    auto fail = [&](std::string message) {
        state.finalPlan = state.invalidPlan(std::move(message));
        return *state.finalPlan;
    };
    if (stop.monotonicFrame < state.start.monotonicStartFrame)
        return fail("take stop boundary precedes its start boundary");
    if (stop.loopPass < state.start.loopPassStart)
        return fail("take stop loop pass precedes its frozen start");

    try {
        const Position normalizedStop = state.boundaryPosition(stop);
        const Position normalizedStart{state.start.timelineStartFrame, state.start.loopPassStart};
        std::uint64_t stopCoordinate{};
        std::uint64_t startCoordinate{};
        if (state.start.loop) {
            stopCoordinate = state.loopCoordinate(normalizedStop);
            startCoordinate = state.loopCoordinate(normalizedStart);
            if (stopCoordinate < startCoordinate)
                return fail("loop stop boundary precedes the frozen take start");
        } else if (normalizedStop.timelineFrame < normalizedStart.timelineFrame) {
            return fail("transport moved backwards during a regular take; recording retained without rebasing");
        }

        auto events = state.events;
        events.erase(std::remove_if(events.begin(), events.end(), [&](const CapturedEvent& item) {
            return item.event.monotonicFrame >= stop.monotonicFrame;
        }), events.end());
        std::stable_sort(events.begin(), events.end(), [](const CapturedEvent& left, const CapturedEvent& right) {
            if (left.event.monotonicFrame != right.event.monotonicFrame)
                return left.event.monotonicFrame < right.event.monotonicFrame;
            if (left.event.sequence != right.event.sequence)
                return left.event.sequence < right.event.sequence;
            return left.arrival < right.arrival;
        });
        std::vector<MidiTakeEvent> controlEvents;
        controlEvents.reserve(events.size());

        std::vector<OpenNote> open;
        std::vector<ClosedNote> closed;
        std::array<std::array<bool, 16>, kMidiSourceSlotCount + 1U> sustainBySource{};
        std::array<std::array<bool, kMidiSourceSlotCount + 1U>, 16> sourceSawNote{};
        std::array<std::array<bool, kMidiSourceSlotCount + 1U>, 16> sourceSawNoteAnywhere{};
        // Note-off cannot prove a one-shot has stopped; a folded CC120 repeats
        // at the same loop position, so later-pass notes can also be affected.
        if (state.start.loop) {
            for (const CapturedEvent& captured : events) {
                const MidiTakeEvent& event = captured.event;
                if (event.kind == MidiTakeEventKind::noteOn && event.velocity != 0)
                    sourceSawNoteAnywhere[event.channel][midiSourceIndex(event.sourceSlot)] = true;
            }
        }
        std::uint64_t unmatchedOffs{};
        std::uint64_t closedAtStop{};
        std::optional<std::uint64_t> previousCoordinate;
        std::uint64_t previousTimelineFrame = normalizedStart.timelineFrame;

        const auto validatePosition = [&](const MidiTakeEvent& event) {
            const Position position = state.normalize({event.timelineFrame, event.loopPass});
            if (state.start.loop) {
                const std::uint64_t coordinate = state.loopCoordinate(position);
                if (coordinate < startCoordinate || (previousCoordinate && coordinate < *previousCoordinate))
                    throw std::invalid_argument("loop position moved backwards during the take");
                previousCoordinate = coordinate;
            } else {
                if (position.timelineFrame < previousTimelineFrame)
                    throw std::invalid_argument("transport moved backwards during a regular take; recording retained without rebasing");
                previousTimelineFrame = position.timelineFrame;
            }
        };
        const auto closeOne = [&](OpenNote& note, Position position, std::uint64_t monotonicFrame) {
            if (!note.active) return;
            note.active = false;
            note.keyHeld = false;
            note.sustained = false;
            closed.push_back({note.onset, position, monotonicFrame});
        };
        const auto releasePedalHeld = [&](std::uint8_t sourceSlot, std::uint8_t channel,
                                          Position position, std::uint64_t monotonicFrame) {
            const std::size_t source = midiSourceIndex(sourceSlot);
            for (auto& note : open) {
                if (note.active && midiSourceIndex(note.onset.sourceSlot) == source &&
                    note.onset.channel == channel && note.sustained)
                    closeOne(note, position, monotonicFrame);
            }
        };
        const auto releaseAllPedalHeld = [&](std::uint8_t channel, Position position,
                                             std::uint64_t monotonicFrame) {
            for (auto& note : open) {
                if (note.active && note.onset.channel == channel && note.sustained)
                    closeOne(note, position, monotonicFrame);
            }
        };
        const auto noteOff = [&](std::uint8_t channel, std::uint8_t pitch,
                                 std::uint64_t token, std::uint8_t sourceSlot,
                                 Position position,
                                 std::uint64_t monotonicFrame) {
            const std::size_t source = midiSourceIndex(sourceSlot);
            const auto found = std::find_if(open.begin(), open.end(), [&](const OpenNote& note) {
                return note.active && note.keyHeld && note.onset.channel == channel &&
                       note.onset.pitch == pitch &&
                       midiSourceIndex(note.onset.sourceSlot) == source &&
                       (token == 0 || note.onset.token == token);
            });
            if (found == open.end()) {
                unmatchedOffs = saturatingAdd(unmatchedOffs, 1);
                return;
            }
            found->keyHeld = false;
            if (sustainBySource[source][channel]) found->sustained = true;
            else closeOne(*found, position, monotonicFrame);
        };

        for (const auto& captured : events) {
            const MidiTakeEvent& event = captured.event;
            validatePosition(event);
            const Position position = state.normalize({event.timelineFrame, event.loopPass});
            switch (event.kind) {
            case MidiTakeEventKind::noteOn:
                if (event.velocity == 0) {
                    noteOff(event.channel, event.pitch, event.token, event.sourceSlot,
                            position, event.monotonicFrame);
                } else {
                    sourceSawNote[event.channel][midiSourceIndex(event.sourceSlot)] = true;
                    open.push_back({event, true, true, false});
                }
                break;
            case MidiTakeEventKind::noteOff:
                noteOff(event.channel, event.pitch, event.token, event.sourceSlot,
                        position, event.monotonicFrame);
                break;
            case MidiTakeEventKind::sustain: {
                const bool down = event.velocity >= 64;
                const std::size_t source = midiSourceIndex(event.sourceSlot);
                if (sustainBySource[source][event.channel] && !down)
                    releasePedalHeld(event.sourceSlot, event.channel, position,
                                     event.monotonicFrame);
                sustainBySource[source][event.channel] = down;
                break;
            }
            case MidiTakeEventKind::allNotesOff:
                for (auto& note : open) {
                    if (note.active && note.onset.channel == event.channel &&
                        (event.sourceSlot == kUnspecifiedMidiSourceSlot ||
                         midiSourceIndex(note.onset.sourceSlot) ==
                             midiSourceIndex(event.sourceSlot)))
                        closeOne(note, position, event.monotonicFrame);
                }
                if (event.sourceSlot == kUnspecifiedMidiSourceSlot) {
                    for (auto& sourceSustain : sustainBySource)
                        sourceSustain[event.channel] = false;
                } else {
                    sustainBySource[midiSourceIndex(event.sourceSlot)][event.channel] = false;
                }
                break;
            case MidiTakeEventKind::controlChange:
                if (event.controller == 120) {
                    const std::size_t eventSource = midiSourceIndex(event.sourceSlot);
                    for (std::size_t source = 0; source < sustainBySource.size(); ++source) {
                        const bool otherSource = source != eventSource;
                        if (otherSource &&
                            (sustainBySource[source][event.channel] ||
                             (state.start.loop
                                 ? sourceSawNoteAnywhere[event.channel][source]
                                 : sourceSawNote[event.channel][source])))
                            return fail("CC120 on channel " +
                                        std::to_string(static_cast<unsigned>(event.channel) + 1U) +
                                        " may stop another input's sounding note or reset its sustain; the take format cannot preserve source scope");
                    }
                    for (auto& note : open) {
                        if (note.active && note.onset.channel == event.channel &&
                            midiSourceIndex(note.onset.sourceSlot) == eventSource)
                            closeOne(note, position, event.monotonicFrame);
                    }
                    sustainBySource[eventSource][event.channel] = false;
                } else if (event.controller == 121) {
                    releaseAllPedalHeld(event.channel, position, event.monotonicFrame);
                    for (auto& sourceSustain : sustainBySource)
                        sourceSustain[event.channel] = false;
                }
                controlEvents.push_back(event);
                break;
            case MidiTakeEventKind::pitchBend:
                controlEvents.push_back(event);
                break;
            }
        }

        const Position stopPosition = normalizedStop;
        for (auto& note : open) {
            if (note.active) {
                ++closedAtStop;
                closeOne(note, stopPosition, stop.monotonicFrame);
            }
        }

        TakePlan plan;
        plan.takeId = state.start.takeId;
        plan.projectId = state.start.project.id;
        plan.branch = state.start.branch;
        plan.expectedHead = state.start.headRevision;
        plan.trackId = state.start.trackId;
        plan.looped = state.start.loop.has_value();
        plan.overflowed = state.overflowed;
        plan.droppedEvents = state.droppedEvents;
        plan.rejectedEvents = state.rejectedEvents;
        plan.unmatchedNoteOffs = unmatchedOffs;
        plan.closedAtStop = closedAtStop;
        plan.operations = Json::array();

        const long double clipStartBeat = qnAtFrame(
            state.clock, state.start.loop ? state.start.loop->startFrame : normalizedStart.timelineFrame);
        const long double clipEndBeat = qnAtFrame(
            state.clock, state.start.loop ? state.start.loop->endFrame : normalizedStop.timelineFrame);
        const long double clipLengthBeat = clipEndBeat - clipStartBeat;
        if (!std::isfinite(clipLengthBeat) || clipLengthBeat <= 0.0L)
            return fail("take duration is zero or invalid in musical time");
        const MusicalTime clipStart = rationalBeat(clipStartBeat);
        const MusicalTime clipLength = rationalBeat(clipLengthBeat);

        auto appendNote = [&](const ClosedNote& source, long double startBeat,
                              long double lengthBeat, std::uint64_t pass) {
            if (lengthBeat <= 0.0L) return;
            TakeNote note;
            note.id.clear(); // IDs are assigned after all loop fragments are known.
            note.start = rationalBeat(startBeat);
            note.length = rationalBeat(lengthBeat);
            note.pitch = source.onset.pitch;
            note.channel = source.onset.channel;
            note.velocity = source.onset.velocity;
            note.token = source.onset.token;
            note.sourceStartFrame = source.onset.monotonicFrame;
            note.sourceEndFrame = source.releaseMonotonic;
            note.loopPass = pass;
            plan.notes.push_back(std::move(note));
        };

        if (state.start.loop) {
            const long double loopStartBeat = qnAtFrame(state.clock, state.start.loop->startFrame);
            const std::uint64_t loopLength = state.start.loop->endFrame - state.start.loop->startFrame;
            for (const auto& note : closed) {
                const std::uint64_t onCoordinate = state.loopCoordinate(
                    {note.onset.timelineFrame, note.onset.loopPass});
                const std::uint64_t offCoordinate = state.loopCoordinate(note.release);
                if (offCoordinate < onCoordinate)
                    return fail("paired MIDI note ends before it starts in the loop");
                std::uint64_t cursor = onCoordinate;
                while (cursor < offCoordinate) {
                    const std::uint64_t passDelta = cursor / loopLength;
                    const std::uint64_t offset = cursor % loopLength;
                    if (passDelta > std::numeric_limits<std::uint64_t>::max() - state.start.loopPassStart)
                        return fail("loop pass counter overflow while folding a held note");
                    const std::uint64_t frameStart = state.start.loop->startFrame + offset;
                    const std::uint64_t available = loopLength - offset;
                    const std::uint64_t frames = std::min(available, offCoordinate - cursor);
                    const std::uint64_t frameEnd = frameStart + frames;
                    const long double noteStartBeat = qnAtFrame(state.clock, frameStart) - loopStartBeat;
                    const long double noteEndBeat = qnAtFrame(state.clock, frameEnd) - loopStartBeat;
                    appendNote(note, noteStartBeat, noteEndBeat - noteStartBeat,
                               state.start.loopPassStart + passDelta);
                    cursor += frames;
                }
            }
        } else {
            for (const auto& note : closed) {
                const long double onsetBeat = qnAtFrame(state.clock, note.onset.timelineFrame);
                const long double releaseBeat = qnAtFrame(state.clock, note.release.timelineFrame);
                if (releaseBeat < onsetBeat)
                    return fail("paired MIDI note ends before it starts in the take");
                appendNote(note, onsetBeat - clipStartBeat, releaseBeat - onsetBeat, 0);
            }
        }

        const long double loopStartBeat = state.start.loop
            ? qnAtFrame(state.clock, state.start.loop->startFrame) : 0.0L;
        const std::uint64_t loopLength = state.start.loop
            ? state.start.loop->endFrame - state.start.loop->startFrame : 0;
        for (const MidiTakeEvent& event : controlEvents) {
            const Position position = state.normalize({event.timelineFrame, event.loopPass});
            long double beat{};
            std::uint64_t pass = 0;
            if (state.start.loop) {
                const std::uint64_t coordinate = state.loopCoordinate(position);
                if (coordinate < startCoordinate)
                    return fail("loop control position precedes the frozen take start");
                const std::uint64_t passDelta = coordinate / loopLength;
                if (passDelta > std::numeric_limits<std::uint64_t>::max() -
                                    state.start.loopPassStart)
                    return fail("loop pass counter overflow while folding MIDI controls");
                pass = state.start.loopPassStart + passDelta;
                beat = qnAtFrame(state.clock, position.timelineFrame) - loopStartBeat;
            } else {
                beat = qnAtFrame(state.clock, position.timelineFrame) - clipStartBeat;
            }
            TakeMidiControl control;
            control.at = rationalBeat(beat);
            control.kind = event.kind == MidiTakeEventKind::controlChange
                ? MidiControlKind::controlChange : MidiControlKind::pitchBend;
            control.channel = event.channel;
            control.controller = event.controller;
            control.value = event.value;
            control.sourceFrame = event.monotonicFrame;
            control.loopPass = pass;
            plan.midiControls.push_back(std::move(control));
        }
        std::stable_sort(plan.midiControls.begin(), plan.midiControls.end(),
            [](const TakeMidiControl& left, const TakeMidiControl& right) {
                return left.at < right.at;
            });
        if (plan.notes.empty() && plan.midiControls.empty()) {
            plan.state = plan.overflowed || plan.rejectedEvents != 0
                ? TakePlanState::incomplete : TakePlanState::empty;
            plan.error = plan.state == TakePlanState::empty
                ? "take contains no completed musical notes"
                : "take is incomplete and contains no completed musical notes";
            state.finalPlan = std::move(plan);
            return *state.finalPlan;
        }

        bool needSuffix = false;
        const std::string basePattern = state.start.takeId + ".pattern";
        const std::string baseClip = state.start.takeId + ".clip";
        for (std::uint64_t suffix = 1; ; ++suffix) {
            const std::string tail = suffix == 1 ? std::string{} : "." + std::to_string(suffix);
            const std::string patternId = basePattern + tail;
            const std::string clipId = baseClip + tail;
            needSuffix = idExists(state.start.project, patternId) || idExists(state.start.project, clipId);
            if (!needSuffix) {
                for (std::size_t i = 0; i < plan.notes.size(); ++i) {
                    const std::string noteId = patternId + ".note." + std::to_string(i + 1);
                    if (idExists(state.start.project, noteId)) { needSuffix = true; break; }
                }
            }
            if (!needSuffix) {
                for (std::size_t i = 0; i < plan.midiControls.size(); ++i) {
                    const std::string controlId = patternId + ".control." + std::to_string(i + 1);
                    if (idExists(state.start.project, controlId)) { needSuffix = true; break; }
                }
            }
            if (!needSuffix) {
                plan.patternId = patternId;
                plan.clipId = clipId;
                for (std::size_t i = 0; i < plan.notes.size(); ++i)
                    plan.notes[i].id = patternId + ".note." + std::to_string(i + 1);
                for (std::size_t i = 0; i < plan.midiControls.size(); ++i)
                    plan.midiControls[i].id =
                        patternId + ".control." + std::to_string(i + 1);
                break;
            }
            if (suffix == std::numeric_limits<std::uint64_t>::max())
                return fail("unable to allocate stable IDs for take operations");
        }

        const MusicalTime patternDuration = state.start.loop
            ? rationalBeat(clipLengthBeat) : clipLength;
        Json pattern{{"id", plan.patternId},
                     {"name", "MIDI Take " + state.start.takeId},
                     {"loop_duration", timeJson(patternDuration)}};
        if (!plan.midiControls.empty()) {
            Json controls = Json::array();
            for (const auto& control : plan.midiControls) {
                controls.push_back({{"id", control.id}, {"at", timeJson(control.at)},
                    {"kind", control.kind == MidiControlKind::controlChange ? "cc" : "pitch_bend"},
                    {"channel", control.channel}, {"controller", control.controller},
                    {"value", control.value}});
            }
            pattern["midi_controls"] = std::move(controls);
        }
        plan.operations.push_back({{"op", "pattern.create"}, {"pattern", std::move(pattern)}});
        for (const auto& note : plan.notes) {
            plan.operations.push_back({{"op", "note.create"},
                {"pattern_id", plan.patternId}, {"scope", "shared"},
                {"note", {{"id", note.id}, {"start", timeJson(note.start)},
                           {"length", timeJson(note.length)}, {"pitch", note.pitch},
                           {"velocity_midi", note.velocity}, {"channel", note.channel}}}});
        }
        plan.operations.push_back({{"op", "clip.create"},
            {"clip", {{"id", plan.clipId}, {"track_id", state.start.trackId},
                       {"start", timeJson(clipStart)}, {"length", timeJson(clipLength)},
                       {"pattern_id", plan.patternId}, {"loop", state.start.loop.has_value()}}}});

        plan.state = (plan.overflowed || plan.rejectedEvents != 0)
            ? TakePlanState::incomplete : TakePlanState::ready;
        if (plan.state == TakePlanState::incomplete)
            plan.error = "capture has dropped or rejected events; retained as a partial take";
        state.finalPlan = std::move(plan);
        return *state.finalPlan;
    } catch (const std::exception& error) {
        return fail(error.what());
    } catch (...) {
        return fail("take finalization failed with an unknown error");
    }
}

} // namespace divisi
