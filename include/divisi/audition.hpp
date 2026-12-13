#pragma once

#include <divisi/types.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace divisi {

struct AuditionMember {
    /// Immutable after the containing AuditionGroup is published.
    std::vector<Stereo> samples;
    /// Precomputed linear monitor-only loudness compensation; never baked into PCM.
    float matchGain{1.0F};
};

struct AuditionError {
    enum class Code : std::uint8_t {
        invalidSampleRate,
        emptyGroup,
        tooManyMembers,
        emptyPcm,
        unequalLengths,
        nonFinitePcm,
        invalidGain,
    } code{Code::emptyGroup};
    std::string message;
};

/// Immutable, validated 1–3 member PCM group. Candidate order is stable and
/// defines member indexes for select_member()/select_next().
class AuditionGroup final {
public:
    [[nodiscard]] std::uint32_t sample_rate() const noexcept { return sampleRate_; }
    [[nodiscard]] std::uint64_t frame_count() const noexcept { return frames_; }
    [[nodiscard]] std::size_t member_count() const noexcept { return members_.size(); }
    [[nodiscard]] const AuditionMember& member(std::size_t index) const noexcept {
        return members_[index];
    }
    [[nodiscard]] float member_peak(std::size_t index) const noexcept { return peaks_[index]; }

private:
    friend std::expected<std::shared_ptr<const AuditionGroup>, AuditionError>
    make_audition_group(std::uint32_t, std::vector<AuditionMember>);

    AuditionGroup(std::uint32_t sampleRate, std::vector<AuditionMember> members,
                  std::array<float, 3> peaks, std::uint64_t frames) noexcept;

    std::uint32_t sampleRate_{};
    std::vector<AuditionMember> members_;
    std::array<float, 3> peaks_{};
    std::uint64_t frames_{};
};

/// Validate all PCM and matching metadata before publishing a group. Accepted
/// rates are 8–384 kHz; PCM is never changed by this operation.
[[nodiscard]] std::expected<std::shared_ptr<const AuditionGroup>, AuditionError>
make_audition_group(std::uint32_t sampleRate, std::vector<AuditionMember> members);

enum class AuditionTransport : std::uint8_t { playing, paused, stopped };

struct AuditionReport {
    bool requested{};
    bool transportPlaying{};
    bool audible{};
    bool matchingEnabled{};
    bool repeating{};
    std::int32_t selectedMember{-1}; // -1 means live/original
    std::uint32_t sampleRate{};
    std::uint64_t cursor{};
    float appliedGain{1.0F};
    float matchGain{1.0F};
    float candidatePeak{};
    float peakAfterGain{};
    /// Gain headroom supplied/consumed by compensation (positive = attenuation).
    float additionalHeadroomDb{};
    /// Remaining peak headroom relative to full scale after compensation.
    float remainingHeadroomDb{};
    float fadeProgress{1.0F};
};

/// Sample-aligned monitor-only selector. The control side is a single producer
/// (including reclaim_retired); process() has exactly one audio-thread consumer.
/// Group data stays owned on the control side: the callback only follows raw
/// immutable pointers and returns retired leases through a bounded SPSC queue.
/// Destroy this object only after process() is quiescent.
class AuditionMonitor final {
public:
    explicit AuditionMonitor(std::uint32_t sampleRate) noexcept;
    ~AuditionMonitor();
    AuditionMonitor(const AuditionMonitor&) = delete;
    AuditionMonitor& operator=(const AuditionMonitor&) = delete;
    AuditionMonitor(AuditionMonitor&&) = delete;
    AuditionMonitor& operator=(AuditionMonitor&&) = delete;

    [[nodiscard]] bool valid() const noexcept { return sampleRate_ != 0; }
    [[nodiscard]] std::uint32_t sample_rate() const noexcept { return sampleRate_; }

    /// Queue a prevalidated group at an exact source frame. A start succeeds
    /// only if rate/member/frame/fade parameters match and bounded queues have room.
    /// crossfadeMs is 0 (hard cut) or 1–25 ms; default is a 5 ms linear fade.
    /// One-shot fades are capped to half the remaining samples per side.
    [[nodiscard]] bool start(std::shared_ptr<const AuditionGroup> group,
                             std::uint64_t startFrame = 0,
                             std::size_t member = 0,
                             bool repeat = true,
                             std::uint32_t crossfadeMs = 5);
    [[nodiscard]] bool select_member(std::size_t member) noexcept;
    /// Advance in candidate order, wrapping to member 0.
    [[nodiscard]] bool select_next() noexcept;
    /// Fade to live/original without unloading the group or resetting its cursor.
    [[nodiscard]] bool select_original() noexcept;
    [[nodiscard]] bool toggle_matching() noexcept;
    [[nodiscard]] bool set_matching(bool enabled) noexcept;
    [[nodiscard]] bool set_repeat(bool enabled) noexcept;
    /// Fade back to the live/original signal, then retire the current group.
    [[nodiscard]] bool stop() noexcept;

    /// Mixes in place. No allocation, locks, shared_ptr operations, or destruction
    /// occur here. Paused/stopped transports hold the cursor and fade to original;
    /// stopped additionally resets the armed cursor to its chosen start frame.
    [[nodiscard]] AuditionReport process(std::span<Stereo> liveOutput,
                                         AuditionTransport transport) noexcept;

    /// Drop control-side owners acknowledged as unused by process(). Must be called
    /// periodically on the control thread; this is the only runtime reclamation path.
    [[nodiscard]] std::size_t reclaim_retired() noexcept;

private:
    static constexpr std::size_t kQueueCapacity = 128;
    static constexpr std::size_t kOwnerCapacity = 128;
    static constexpr std::size_t kModeCapacity = 25;

    struct Lease {
        std::shared_ptr<const AuditionGroup> owner; // accessed only off the audio thread
        const AuditionGroup* group{};
    };
    enum class CommandKind : std::uint8_t {
        start, selectMember, selectNext, selectOriginal, toggleMatching, setMatching, setRepeat, stop
    };
    struct Command {
        CommandKind kind{CommandKind::stop};
        Lease* lease{};
        std::uint64_t startFrame{};
        std::uint8_t member{};
        std::uint8_t crossfadeMs{5};
        bool flag{};
        bool repeat{true};
    };
    struct Mode {
        Lease* lease{}; // null denotes the live/original signal
        std::uint8_t member{};
        bool matching{};
        bool heldCursor{};
    };
    [[nodiscard]] bool enqueue(const Command& command) noexcept;
    [[nodiscard]] bool enqueue_retirement(Lease* lease) noexcept;
    [[nodiscard]] bool command_available() const noexcept;
    [[nodiscard]] const Command& peek_command() const noexcept;
    void pop_command() noexcept;
    [[nodiscard]] std::uint32_t fade_frames(std::uint32_t milliseconds) const noexcept;
    [[nodiscard]] std::size_t find_mode(Lease* lease, std::size_t member,
                                        bool matching, bool heldCursor = false) noexcept;
    [[nodiscard]] std::array<float, kModeCapacity> capture_mix() const noexcept;
    void request_mode(std::size_t target, std::uint32_t frames) noexcept;
    void complete_transition() noexcept;
    void apply_command(const Command& command) noexcept;
    void update_transport_target() noexcept;
    [[nodiscard]] Stereo mode_sample(std::size_t mode, Stereo live) const noexcept;
    void hold_stopped_cursor() noexcept;
    [[nodiscard]] bool repeat_for(Lease* lease) const noexcept;
    void advance_cursors() noexcept;
    void reset_modes_to_original() noexcept;
    void finish_explicit_stop() noexcept;
    [[nodiscard]] bool mix_references(Lease* lease) const noexcept;
    [[nodiscard]] AuditionReport make_report() const noexcept;

    std::uint32_t sampleRate_{};
    std::uint32_t fadeFrames_{240};
    std::uint32_t requestedFadeFrames_{240};
    std::vector<std::unique_ptr<Lease>> owners_; // control-thread-only lifetime registry

    std::array<Command, kQueueCapacity> commands_{};
    std::atomic<std::uint32_t> commandWrite_{0};
    std::atomic<std::uint32_t> commandRead_{0};
    std::array<Lease*, kQueueCapacity> retired_{};
    std::atomic<std::uint32_t> retiredWrite_{0};
    std::atomic<std::uint32_t> retiredRead_{0};

    Lease* activeLease_{};
    Lease* transitionOldLease_{};
    std::uint64_t cursor_{};
    std::uint64_t oldCursor_{};
    std::uint64_t startFrame_{};
    std::uint64_t stopFadeCursor_{};
    std::uint64_t oldStopFadeCursor_{};
    bool repeat_{true};
    bool oldRepeat_{true};
    bool matching_{true};
    bool originalSelected_{};
    bool explicitStop_{};
    std::size_t selectedMember_{};
    AuditionTransport transport_{AuditionTransport::stopped};

    std::array<Mode, kModeCapacity> modes_{};
    std::array<float, kModeCapacity> startWeights_{};
    std::size_t modeCount_{1};
    std::size_t targetMode_{};
    std::uint32_t transitionFrames_{};
    std::uint32_t transitionElapsed_{};
    bool transitionActive_{};
};

} // namespace divisi
