#include <divisi/audition.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace divisi {
namespace {

constexpr std::uint32_t kMinSampleRate = 8'000;
constexpr std::uint32_t kMaxSampleRate = 384'000;
constexpr std::uint32_t kMaxCrossfadeMs = 25;

[[nodiscard]] AuditionError error(AuditionError::Code code, const char* message) {
    return AuditionError{code, message};
}

[[nodiscard]] bool valid_rate(std::uint32_t rate) noexcept {
    return rate >= kMinSampleRate && rate <= kMaxSampleRate;
}

[[nodiscard]] bool finite_sample(const Stereo& sample) noexcept {
    return std::isfinite(sample.l) && std::isfinite(sample.r);
}

[[nodiscard]] float db_for_gain(float gain) noexcept {
    if (gain == 0.0F) {
        return std::numeric_limits<float>::infinity();
    }
    return -20.0F * std::log10(gain);
}

} // namespace

AuditionGroup::AuditionGroup(std::uint32_t sampleRate, std::vector<AuditionMember> members,
                             std::array<float, 3> peaks, std::uint64_t frames) noexcept
    : sampleRate_(sampleRate), members_(std::move(members)), peaks_(peaks), frames_(frames) {}

std::expected<std::shared_ptr<const AuditionGroup>, AuditionError>
make_audition_group(std::uint32_t sampleRate, std::vector<AuditionMember> members) {
    if (!valid_rate(sampleRate)) {
        return std::unexpected(error(AuditionError::Code::invalidSampleRate,
                                     "audition rate must be between 8 kHz and 384 kHz"));
    }
    if (members.empty()) {
        return std::unexpected(error(AuditionError::Code::emptyGroup,
                                     "an audition group needs at least one member"));
    }
    if (members.size() > 3) {
        return std::unexpected(error(AuditionError::Code::tooManyMembers,
                                     "an audition group supports at most three members"));
    }
    if (members.front().samples.empty()) {
        return std::unexpected(error(AuditionError::Code::emptyPcm,
                                     "audition PCM must contain at least one frame"));
    }

    const std::size_t expectedFrames = members.front().samples.size();
    std::array<float, 3> peaks{};
    for (std::size_t memberIndex = 0; memberIndex < members.size(); ++memberIndex) {
        const auto& member = members[memberIndex];
        if (member.samples.empty()) {
            return std::unexpected(error(AuditionError::Code::emptyPcm,
                                         "every audition member must contain PCM"));
        }
        if (member.samples.size() != expectedFrames) {
            return std::unexpected(error(AuditionError::Code::unequalLengths,
                                         "audition members must have equal frame counts"));
        }
        if (!std::isfinite(member.matchGain) || member.matchGain < 0.0F ||
            member.matchGain > 64.0F) {
            return std::unexpected(error(AuditionError::Code::invalidGain,
                                         "matching gain must be finite and in [0, 64]"));
        }
        float peak = 0.0F;
        for (const Stereo& sample : member.samples) {
            if (!finite_sample(sample)) {
                return std::unexpected(error(AuditionError::Code::nonFinitePcm,
                                             "audition PCM must contain only finite samples"));
            }
            peak = std::max(peak, std::max(std::abs(sample.l), std::abs(sample.r)));
        }
        peaks[memberIndex] = peak;
    }

    auto* group = new AuditionGroup(sampleRate, std::move(members), peaks,
                                    static_cast<std::uint64_t>(expectedFrames));
    return std::shared_ptr<const AuditionGroup>(group);
}

AuditionMonitor::AuditionMonitor(std::uint32_t sampleRate) noexcept
    : sampleRate_(valid_rate(sampleRate) ? sampleRate : 0) {
    modes_[0] = Mode{}; // live/original
    startWeights_[0] = 1.0F;
}

AuditionMonitor::~AuditionMonitor() = default;

bool AuditionMonitor::enqueue(const Command& command) noexcept {
    const std::uint32_t write = commandWrite_.load(std::memory_order_relaxed);
    const std::uint32_t read = commandRead_.load(std::memory_order_acquire);
    if (write - read >= kQueueCapacity) {
        return false;
    }
    commands_[write % kQueueCapacity] = command;
    commandWrite_.store(write + 1, std::memory_order_release);
    return true;
}

bool AuditionMonitor::enqueue_retirement(Lease* lease) noexcept {
    if (lease == nullptr) {
        return true;
    }
    const std::uint32_t write = retiredWrite_.load(std::memory_order_relaxed);
    const std::uint32_t read = retiredRead_.load(std::memory_order_acquire);
    if (write - read >= kQueueCapacity) {
        return false;
    }
    retired_[write % kQueueCapacity] = lease;
    retiredWrite_.store(write + 1, std::memory_order_release);
    return true;
}

bool AuditionMonitor::command_available() const noexcept {
    return commandRead_.load(std::memory_order_relaxed) !=
           commandWrite_.load(std::memory_order_acquire);
}

const AuditionMonitor::Command& AuditionMonitor::peek_command() const noexcept {
    return commands_[commandRead_.load(std::memory_order_relaxed) % kQueueCapacity];
}

void AuditionMonitor::pop_command() noexcept {
    const std::uint32_t read = commandRead_.load(std::memory_order_relaxed);
    commandRead_.store(read + 1, std::memory_order_release);
}

std::uint32_t AuditionMonitor::fade_frames(std::uint32_t milliseconds) const noexcept {
    if (sampleRate_ == 0 || milliseconds == 0) {
        return 0;
    }
    const std::uint64_t count =
        (static_cast<std::uint64_t>(sampleRate_) * milliseconds + 999U) / 1000U;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(count, UINT32_MAX));
}

bool AuditionMonitor::start(std::shared_ptr<const AuditionGroup> group,
                            std::uint64_t startFrame, std::size_t member, bool repeat,
                            std::uint32_t crossfadeMs) {
    if (sampleRate_ == 0 || !group || group->sample_rate() != sampleRate_ ||
        member >= group->member_count() || startFrame >= group->frame_count() ||
        crossfadeMs > kMaxCrossfadeMs || owners_.size() >= kOwnerCapacity) {
        return false;
    }
    auto lease = std::make_unique<Lease>();
    lease->owner = std::move(group);
    lease->group = lease->owner.get();
    Lease* const raw = lease.get();
    owners_.push_back(std::move(lease));

    Command command;
    command.kind = CommandKind::start;
    command.lease = raw;
    command.startFrame = startFrame;
    command.member = static_cast<std::uint8_t>(member);
    command.repeat = repeat;
    command.crossfadeMs = static_cast<std::uint8_t>(crossfadeMs);
    if (!enqueue(command)) {
        owners_.pop_back();
        return false;
    }
    return true;
}

bool AuditionMonitor::select_member(std::size_t member) noexcept {
    if (member >= 3) {
        return false;
    }
    Command command;
    command.kind = CommandKind::selectMember;
    command.member = static_cast<std::uint8_t>(member);
    return enqueue(command);
}

bool AuditionMonitor::select_next() noexcept {
    Command command;
    command.kind = CommandKind::selectNext;
    return enqueue(command);
}
bool AuditionMonitor::select_original() noexcept {
    Command command;
    command.kind = CommandKind::selectOriginal;
    return enqueue(command);
}

bool AuditionMonitor::toggle_matching() noexcept {
    Command command;
    command.kind = CommandKind::toggleMatching;
    return enqueue(command);
}

bool AuditionMonitor::set_matching(bool enabled) noexcept {
    Command command;
    command.kind = CommandKind::setMatching;
    command.flag = enabled;
    return enqueue(command);
}

bool AuditionMonitor::set_repeat(bool enabled) noexcept {
    Command command;
    command.kind = CommandKind::setRepeat;
    command.flag = enabled;
    return enqueue(command);
}

bool AuditionMonitor::stop() noexcept {
    Command command;
    command.kind = CommandKind::stop;
    return enqueue(command);
}

std::size_t AuditionMonitor::reclaim_retired() noexcept {
    std::size_t reclaimed = 0;
    for (;;) {
        const std::uint32_t read = retiredRead_.load(std::memory_order_relaxed);
        const std::uint32_t write = retiredWrite_.load(std::memory_order_acquire);
        if (read == write) {
            break;
        }
        Lease* const retired = retired_[read % kQueueCapacity];
        retired_[read % kQueueCapacity] = nullptr;
        retiredRead_.store(read + 1, std::memory_order_release);
        const auto found = std::find_if(owners_.begin(), owners_.end(),
            [retired](const std::unique_ptr<Lease>& owner) { return owner.get() == retired; });
        if (found != owners_.end()) {
            owners_.erase(found); // Last shared owner release is control-thread-only.
            ++reclaimed;
        }
    }
    return reclaimed;
}

std::size_t AuditionMonitor::find_mode(Lease* lease, std::size_t member,
                                      bool matching, bool heldCursor) noexcept {
    for (std::size_t i = 0; i < modeCount_; ++i) {
        if (modes_[i].lease == lease && modes_[i].member == member &&
            modes_[i].matching == matching && modes_[i].heldCursor == heldCursor) {
            return i;
        }
    }
    if (modeCount_ >= kModeCapacity) {
        return 0;
    }
    const std::size_t index = modeCount_++;
    modes_[index] = Mode{lease, static_cast<std::uint8_t>(member), matching, heldCursor};
    startWeights_[index] = 0.0F;
    return index;
}

std::array<float, AuditionMonitor::kModeCapacity> AuditionMonitor::capture_mix() const noexcept {
    std::array<float, kModeCapacity> weights{};
    for (std::size_t i = 0; i < modeCount_; ++i) {
        weights[i] = startWeights_[i];
    }
    if (transitionActive_ && transitionFrames_ != 0) {
        const float alpha = std::min(1.0F,
            static_cast<float>(transitionElapsed_) / static_cast<float>(transitionFrames_));
        for (std::size_t i = 0; i < modeCount_; ++i) {
            weights[i] *= 1.0F - alpha;
        }
        weights[targetMode_] += alpha;
    }
    return weights;
}

void AuditionMonitor::request_mode(std::size_t target, std::uint32_t frames) noexcept {
    if (target >= modeCount_) {
        target = 0;
    }
    if (transitionActive_ && target == targetMode_) {
        return;
    }
    if (!transitionActive_ && target == targetMode_) {
        return;
    }

    const auto current = capture_mix();
    for (std::size_t i = 0; i < kModeCapacity; ++i) {
        startWeights_[i] = current[i];
    }
    targetMode_ = target;
    if (frames == 0) {
        transitionActive_ = false;
        transitionFrames_ = 0;
        transitionElapsed_ = 0;
        startWeights_.fill(0.0F);
        startWeights_[targetMode_] = 1.0F;
        complete_transition();
        return;
    }

    const bool alreadyThere = current[target] >= 1.0F - 1.0e-6F;
    if (alreadyThere) {
        transitionActive_ = false;
        transitionFrames_ = 0;
        transitionElapsed_ = 0;
        startWeights_.fill(0.0F);
        startWeights_[targetMode_] = 1.0F;
        complete_transition();
        return;
    }
    transitionFrames_ = frames;
    transitionElapsed_ = 0;
    transitionActive_ = true;
}

void AuditionMonitor::reset_modes_to_original() noexcept {
    modeCount_ = 1;
    modes_.fill(Mode{});
    startWeights_.fill(0.0F);
    startWeights_[0] = 1.0F;
    targetMode_ = 0;
    transitionFrames_ = 0;
    transitionElapsed_ = 0;
    transitionActive_ = false;
}

void AuditionMonitor::complete_transition() noexcept {
    const std::size_t completedTarget = targetMode_;
    const bool targetIsOriginal = completedTarget >= modeCount_ ||
                                 modes_[completedTarget].lease == nullptr;
    if (transitionOldLease_ != nullptr) {
        (void)enqueue_retirement(transitionOldLease_);
        transitionOldLease_ = nullptr;
    }

    if (explicitStop_) {
        if (activeLease_ != nullptr) {
            (void)enqueue_retirement(activeLease_);
            activeLease_ = nullptr;
        }
        explicitStop_ = true;
    }

    if (targetIsOriginal || explicitStop_) {
        reset_modes_to_original();
        return;
    }

    const Mode stable = modes_[completedTarget];
    reset_modes_to_original();
    const std::size_t stableIndex = find_mode(
        stable.lease, stable.member, stable.matching, stable.heldCursor);
    targetMode_ = stableIndex;
    startWeights_.fill(0.0F);
    startWeights_[stableIndex] = 1.0F;
}

void AuditionMonitor::finish_explicit_stop() noexcept {
    if (!explicitStop_) {
        return;
    }
    const auto current = capture_mix();
    bool onlyOriginal = true;
    for (std::size_t i = 0; i < modeCount_; ++i) {
        if (i != 0 && current[i] > 0.0F) {
            onlyOriginal = false;
            break;
        }
    }
    if (onlyOriginal && !transitionActive_) {
        if (transitionOldLease_ != nullptr) {
            (void)enqueue_retirement(transitionOldLease_);
            transitionOldLease_ = nullptr;
        }
        if (activeLease_ != nullptr) {
            (void)enqueue_retirement(activeLease_);
            activeLease_ = nullptr;
        }
        reset_modes_to_original();
    }
}

bool AuditionMonitor::mix_references(Lease* lease) const noexcept {
    if (lease == nullptr) {
        return false;
    }
    const auto weights = capture_mix();
    for (std::size_t i = 0; i < modeCount_; ++i) {
        if (modes_[i].lease == lease && weights[i] > 0.0F) {
            return true;
        }
    }
    return false;
}

void AuditionMonitor::apply_command(const Command& command) noexcept {
    switch (command.kind) {
    case CommandKind::start: {
        Lease* const previous = activeLease_;
        const bool needsPrevious = mix_references(previous);
        if (needsPrevious && previous != nullptr) {
            transitionOldLease_ = previous;
            oldCursor_ = cursor_;
            oldRepeat_ = repeat_;
            oldStopFadeCursor_ = stopFadeCursor_;
        } else if (previous != nullptr) {
            (void)enqueue_retirement(previous);
            reset_modes_to_original();
        }
        activeLease_ = command.lease;
        cursor_ = command.startFrame;
        startFrame_ = command.startFrame;
        repeat_ = command.repeat;
        selectedMember_ = command.member;
        matching_ = true;
        originalSelected_ = false;
        explicitStop_ = false;
        requestedFadeFrames_ = fade_frames(command.crossfadeMs);
        fadeFrames_ = requestedFadeFrames_;
        if (!repeat_) {
            const std::uint64_t remaining = activeLease_->group->frame_count() - startFrame_;
            fadeFrames_ = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(fadeFrames_, remaining / 2));
        }
        break;
    }
    case CommandKind::selectMember:
        if (activeLease_ != nullptr && !explicitStop_ &&
            command.member < activeLease_->group->member_count()) {
            selectedMember_ = command.member;
            originalSelected_ = false;
        }
        break;
    case CommandKind::selectNext:
        if (activeLease_ != nullptr && !explicitStop_) {
            selectedMember_ = (selectedMember_ + 1) % activeLease_->group->member_count();
            originalSelected_ = false;
        }
        break;
    case CommandKind::selectOriginal:
        if (activeLease_ != nullptr && !explicitStop_) {
            originalSelected_ = true;
        }
        break;
    case CommandKind::toggleMatching:
        if (activeLease_ != nullptr && !explicitStop_) {
            matching_ = !matching_;
        }
        break;
    case CommandKind::setMatching:
        if (activeLease_ != nullptr && !explicitStop_) {
            matching_ = command.flag;
        }
        break;
    case CommandKind::setRepeat:
        if (activeLease_ != nullptr && !explicitStop_) {
            repeat_ = command.flag;
            fadeFrames_ = requestedFadeFrames_;
            if (!repeat_) {
                const std::uint64_t length = activeLease_->group->frame_count();
                const std::uint64_t remaining = cursor_ < length ? length - cursor_ : 0;
                fadeFrames_ = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(fadeFrames_, remaining / 2));
            }
        }
        break;
    case CommandKind::stop:
        if (activeLease_ != nullptr || transitionOldLease_ != nullptr) {
            explicitStop_ = true;
        }
        break;
    }
}

void AuditionMonitor::update_transport_target() noexcept {
    if (activeLease_ == nullptr || explicitStop_ || originalSelected_ ||
        transport_ != AuditionTransport::playing) {
        request_mode(0, fadeFrames_);
    } else {
        const std::size_t target = find_mode(activeLease_, selectedMember_, matching_);
        request_mode(target, fadeFrames_);
    }
    finish_explicit_stop();
}

void AuditionMonitor::hold_stopped_cursor() noexcept {
    if (activeLease_ == nullptr) {
        return;
    }
    stopFadeCursor_ = cursor_;
    cursor_ = startFrame_;

    const auto current = capture_mix();
    std::array<Mode, kModeCapacity> remappedModes{};
    std::array<float, kModeCapacity> remappedWeights{};
    std::size_t remappedCount = 1; // original/live mode
    for (std::size_t i = 0; i < modeCount_; ++i) {
        if (current[i] <= 0.0F) {
            continue;
        }
        Mode mode = modes_[i];
        if (mode.lease == activeLease_) {
            mode.heldCursor = true;
        }
        std::size_t destination = 0;
        for (; destination < remappedCount; ++destination) {
            if (remappedModes[destination].lease == mode.lease &&
                remappedModes[destination].member == mode.member &&
                remappedModes[destination].matching == mode.matching &&
                remappedModes[destination].heldCursor == mode.heldCursor) {
                break;
            }
        }
        if (destination == remappedCount) {
            remappedModes[remappedCount] = mode;
            ++remappedCount;
        }
        remappedWeights[destination] += current[i];
    }

    modes_ = remappedModes;
    startWeights_ = remappedWeights;
    modeCount_ = remappedCount;
    transitionActive_ = false;
    transitionFrames_ = 0;
    transitionElapsed_ = 0;
    targetMode_ = 0;
    for (std::size_t i = 1; i < modeCount_; ++i) {
        if (startWeights_[i] > 0.0F) {
            targetMode_ = i;
            break;
        }
    }
}


bool AuditionMonitor::repeat_for(Lease* lease) const noexcept {
    return lease == transitionOldLease_ ? oldRepeat_ : repeat_;
}

Stereo AuditionMonitor::mode_sample(std::size_t mode, Stereo live) const noexcept {
    if (mode >= modeCount_ || modes_[mode].lease == nullptr) {
        return live;
    }
    const Mode& source = modes_[mode];
    const AuditionGroup& group = *source.lease->group;
    std::uint64_t frame{};
    if (source.heldCursor) {
        frame = source.lease == transitionOldLease_ ? oldStopFadeCursor_ : stopFadeCursor_;
    } else {
        frame = source.lease == transitionOldLease_ ? oldCursor_ : cursor_;
    }
    if (frame >= group.frame_count()) {
        if (!repeat_for(source.lease)) {
            return Stereo{};
        }
        frame %= group.frame_count();
    }
    const AuditionMember& member = group.member(source.member);
    const float gain = source.matching ? member.matchGain : 1.0F;
    return Stereo{member.samples[static_cast<std::size_t>(frame)].l * gain,
                  member.samples[static_cast<std::size_t>(frame)].r * gain};
}

void AuditionMonitor::advance_cursors() noexcept {
    const auto advance = [](Lease* lease, std::uint64_t& cursor, bool repeat) noexcept {
        if (lease == nullptr) {
            return;
        }
        const std::uint64_t frames = lease->group->frame_count();
        if (repeat && cursor + 1 >= frames) {
            cursor = 0;
        } else if (cursor < frames) {
            ++cursor;
        }
    };
    if (transport_ == AuditionTransport::playing) {
        advance(activeLease_, cursor_, repeat_);
        if (transitionOldLease_ != activeLease_) {
            advance(transitionOldLease_, oldCursor_, oldRepeat_);
        }
    }
}

AuditionReport AuditionMonitor::make_report() const noexcept {
    AuditionReport report;
    report.requested = activeLease_ != nullptr && !explicitStop_ && !originalSelected_;
    report.transportPlaying = transport_ == AuditionTransport::playing;
    report.audible = report.requested && report.transportPlaying;
    report.matchingEnabled = matching_;
    report.repeating = repeat_;
    report.selectedMember = report.requested ? static_cast<std::int32_t>(selectedMember_) : -1;
    report.sampleRate = sampleRate_;
    report.cursor = activeLease_ != nullptr ? cursor_ : oldCursor_;
    report.fadeProgress = transitionActive_ && transitionFrames_ != 0
        ? std::min(1.0F, static_cast<float>(transitionElapsed_) /
                            static_cast<float>(transitionFrames_))
        : 1.0F;
    if (activeLease_ != nullptr && !explicitStop_ &&
        selectedMember_ < activeLease_->group->member_count()) {
        const AuditionGroup& group = *activeLease_->group;
        const AuditionMember& member = group.member(selectedMember_);
        report.matchGain = member.matchGain;
        report.appliedGain = matching_ ? member.matchGain : 1.0F;
        report.candidatePeak = group.member_peak(selectedMember_);
        report.peakAfterGain = report.candidatePeak * report.appliedGain;
        report.additionalHeadroomDb = db_for_gain(report.appliedGain);
        report.remainingHeadroomDb = report.peakAfterGain > 0.0F
            ? -20.0F * std::log10(report.peakAfterGain)
            : std::numeric_limits<float>::infinity();
    }
    return report;
}

AuditionReport AuditionMonitor::process(std::span<Stereo> liveOutput,
                                       AuditionTransport transport) noexcept {
    const bool enteringStopped = transport == AuditionTransport::stopped &&
                                 transport_ != AuditionTransport::stopped;
    transport_ = transport;

    while (command_available()) {
        const Command& command = peek_command();
        if (command.kind == CommandKind::start && transitionOldLease_ != nullptr) {
            break;
        }
        const Command copied = command;
        apply_command(copied);
        pop_command();
    }
    if (enteringStopped) {
        hold_stopped_cursor();
    }
    update_transport_target();

    for (Stereo& output : liveOutput) {
        if (transport_ == AuditionTransport::playing && activeLease_ != nullptr &&
            !repeat_ && !explicitStop_) {
            const std::uint64_t length = activeLease_->group->frame_count();
            const std::uint64_t remaining = cursor_ < length ? length - cursor_ : 0;
            const bool fadeAtEnd = fadeFrames_ != 0 && remaining <= fadeFrames_;
            const bool ended = fadeFrames_ == 0 && remaining == 0;
            if (fadeAtEnd || ended) {
                explicitStop_ = true;
                const std::uint32_t endFade = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(fadeFrames_, remaining));
                request_mode(0, endFade);
            }
        }

        if (transitionActive_) {
            const float alpha = std::min(1.0F,
                static_cast<float>(transitionElapsed_ + 1U) /
                    static_cast<float>(transitionFrames_));
            Stereo mixed{};
            for (std::size_t i = 0; i < modeCount_; ++i) {
                const float weight = startWeights_[i] * (1.0F - alpha) +
                                     (i == targetMode_ ? alpha : 0.0F);
                if (weight == 0.0F) {
                    continue;
                }
                const Stereo source = mode_sample(i, output);
                mixed.l += source.l * weight;
                mixed.r += source.r * weight;
            }
            output = mixed;
        } else if (targetMode_ != 0) {
            output = mode_sample(targetMode_, output);
        }

        advance_cursors();
        if (transitionActive_ && ++transitionElapsed_ >= transitionFrames_) {
            complete_transition();
        }
    }
    return make_report();
}

} // namespace divisi
