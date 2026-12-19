#pragma once

#include <divisi/engine.hpp>
#include <divisi/model.hpp>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

enum class MidiTakeEventKind : std::uint8_t {
    noteOn, noteOff, sustain, allNotesOff, controlChange, pitchBend
};

/// A control-side copy of Live's POD event. `monotonicFrame` is the absolute
/// output-frame clock (never the wrapping transport frame); timeline frame/pass
/// preserve the exact sample's transport position. `token` identifies a voice
/// when nonzero; `sequence` orders events, including ties.
struct MidiTakeEvent {
    MidiTakeEventKind kind{MidiTakeEventKind::noteOn};
    std::uint8_t channel{}; // MIDI channel [0, 15]
    std::uint8_t pitch{};   // MIDI key [0, 127]
    std::uint8_t velocity{}; // MIDI velocity [0, 127]; sustain uses value >= 64
    std::uint64_t token{};
    std::uint64_t sequence{};
    std::uint64_t monotonicFrame{};
    std::uint64_t timelineFrame{};
    std::uint64_t loopPass{};
    std::uint8_t controller{}; // MIDI CC number; pitch bend uses zero
    std::uint16_t value{};     // 7-bit CC value or unsigned 14-bit pitch bend
    std::uint8_t sourceSlot{kUnspecifiedMidiSourceSlot}; // Live input identity; not persisted
};

/// Typed channel control retained with its original source timing.
struct TakeMidiControl {
    std::string id;
    MusicalTime at{};
    MidiControlKind kind{MidiControlKind::controlChange};
    std::uint8_t channel{};
    std::uint8_t controller{};
    std::uint16_t value{};
    std::uint64_t sourceFrame{};
    std::uint64_t loopPass{};
};


/// Exact stop boundary produced by Live. Ordinary capture events are drained
/// with `monotonicFrame < boundary.monotonicFrame`; intervals end at the boundary.
struct MidiTakeBoundary {
    std::uint64_t monotonicFrame{};
    std::uint64_t timelineFrame{};
    std::uint64_t loopPass{};
};

/// Frozen recording origin. The Project is an owned snapshot; branch/head and
/// timing are never refreshed from a newer Session state during finalization.
struct MidiTakeStart {
    std::string takeId;
    std::string branch;
    std::string headRevision;
    std::string trackId;
    Project project;
    std::uint64_t monotonicStartFrame{};
    std::uint64_t timelineStartFrame{};
    std::uint64_t loopPassStart{};
    std::optional<LoopRegion> loop;
    double sampleRate{48000.0};
};


/// Typed note data retained with the operation batch, including MIDI channel and
/// original sample-frame boundaries for diagnostics and precise integrations.
struct TakeNote {
    std::string id;
    MusicalTime start{};
    MusicalTime length{1, 1};
    std::uint8_t pitch{};
    std::uint8_t channel{};
    std::uint8_t velocity{};
    std::uint64_t token{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t loopPass{};
};

enum class TakePlanState : std::uint8_t { ready, incomplete, empty, invalid };

/// Retained result for one take. Even an incomplete or stale take keeps its
/// typed events/notes and frozen expected head so the caller can report it or
/// explicitly accept a partial take; it is never silently rebased.
struct TakePlan {
    TakePlanState state{TakePlanState::invalid};
    std::string error;
    std::string takeId;
    std::string projectId;
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::string patternId;
    std::string clipId;
    bool looped{};
    bool overflowed{};
    std::uint64_t droppedEvents{};
    std::uint64_t rejectedEvents{};
    std::uint64_t unmatchedNoteOffs{};
    std::uint64_t closedAtStop{};
    std::vector<TakeNote> notes;
    std::vector<TakeMidiControl> midiControls;
    nlohmann::json operations;

    [[nodiscard]] bool commitEligible(bool acceptIncomplete = false) const noexcept;
    [[nodiscard]] bool matchesBase(std::string_view project,
                                   std::string_view branchName,
                                   std::string_view head) const noexcept;
};

/// Pairs MIDI input on the control side and builds one atomic
/// pattern.create + note.create[] + clip.create operation batch.
class MidiTakeRecorder final {
public:
    explicit MidiTakeRecorder(MidiTakeStart start);
    ~MidiTakeRecorder();
    MidiTakeRecorder(const MidiTakeRecorder&) = delete;
    MidiTakeRecorder& operator=(const MidiTakeRecorder&) = delete;
    MidiTakeRecorder(MidiTakeRecorder&&) noexcept;
    MidiTakeRecorder& operator=(MidiTakeRecorder&&) noexcept;

    /// Appends an event copied from the bounded Live capture queue. Returns
    /// false for malformed or pre-start input; it never mutates a Project.
    [[nodiscard]] bool record(const MidiTakeEvent& event);
    /// Preserve overflow diagnostics while keeping all delivered events intact.
    void markOverflow(std::uint64_t droppedEvents = 1) noexcept;

    /// Exclude ordinary events at/after the exact stop boundary, close any
    /// held notes at it, and freeze the plan. Repeated calls are idempotent.
    [[nodiscard]] TakePlan finish(MidiTakeBoundary stop);
    /// Convenience overload for isolated/control-side users with a fixed
    /// transport: advances the start timeline by the elapsed monotonic frames.
    [[nodiscard]] TakePlan finish(std::uint64_t stopMonotonicFrame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
