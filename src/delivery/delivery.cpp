#include <divisi/delivery.hpp>
#include <divisi/external.hpp>
#include <divisi/freeze.hpp>
#include <divisi/timeline_clock.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>
#include <linux/fs.h>

namespace divisi {
namespace {

constexpr std::uint64_t kDefaultThresholdTailSeconds = 30;
constexpr std::uint64_t kMaxMidiEvents = 5'000'000;
std::atomic<std::uint64_t> exportSequence{0};

[[nodiscard]] DeliveryError failure(DeliveryError::Code code, std::string message) {
    return DeliveryError{code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80U) { ++i; continue; }
        std::size_t count = 0;
        unsigned char secondMin = 0x80U;
        unsigned char secondMax = 0xBFU;
        if (c >= 0xC2U && c <= 0xDFU) count = 2;
        else if (c >= 0xE0U && c <= 0xEFU) {
            count = 3;
            if (c == 0xE0U) secondMin = 0xA0U;
            if (c == 0xEDU) secondMax = 0x9FU;
        } else if (c >= 0xF0U && c <= 0xF4U) {
            count = 4;
            if (c == 0xF0U) secondMin = 0x90U;
            if (c == 0xF4U) secondMax = 0x8FU;
        } else return false;
        if (i + count > text.size()) return false;
        const auto second = static_cast<unsigned char>(text[i + 1]);
        if (second < secondMin || second > secondMax) return false;
        for (std::size_t j = 2; j < count; ++j) {
            const auto continuation = static_cast<unsigned char>(text[i + j]);
            if (continuation < 0x80U || continuation > 0xBFU) return false;
        }
        i += count;
    }
    return true;
}

[[nodiscard]] std::string safe_utf8(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80U) { result.push_back(static_cast<char>(c)); ++i; continue; }
        std::size_t count = 0;
        unsigned char secondMin = 0x80U;
        unsigned char secondMax = 0xBFU;
        if (c >= 0xC2U && c <= 0xDFU) count = 2;
        else if (c >= 0xE0U && c <= 0xEFU) {
            count = 3;
            if (c == 0xE0U) secondMin = 0xA0U;
            if (c == 0xEDU) secondMax = 0x9FU;
        } else if (c >= 0xF0U && c <= 0xF4U) {
            count = 4;
            if (c == 0xF0U) secondMin = 0x90U;
            if (c == 0xF4U) secondMax = 0x8FU;
        }
        bool valid = count != 0 && i + count <= text.size();
        if (valid) {
            const auto second = static_cast<unsigned char>(text[i + 1]);
            valid = second >= secondMin && second <= secondMax;
            for (std::size_t j = 2; valid && j < count; ++j) {
                const auto continuation = static_cast<unsigned char>(text[i + j]);
                valid = continuation >= 0x80U && continuation <= 0xBFU;
            }
        }
        if (!valid) {
            result.append("\xEF\xBF\xBD");
            ++i;
        } else {
            result.append(text.substr(i, count));
            i += count;
        }
    }
    return result;
}

[[nodiscard]] bool path_is_within(const std::filesystem::path& root,
                                  const std::filesystem::path& candidate) {
    auto rootPart = root.begin();
    auto pathPart = candidate.begin();
    for (; rootPart != root.end(); ++rootPart, ++pathPart) {
        if (pathPart == candidate.end() || *rootPart != *pathPart) return false;
    }
    return true;
}

[[nodiscard]] ExportResultValue error_result(DeliveryError::Code code, std::string message) {
    return std::unexpected(failure(code, std::move(message)));
}

[[nodiscard]] const char* kind_name(ExportArtifactKind kind) noexcept {
    switch (kind) {
    case ExportArtifactKind::stereoMix: return "stereo_mix";
    case ExportArtifactKind::dryStem: return "dry_stem";
    case ExportArtifactKind::wetStem: return "wet_stem";
    case ExportArtifactKind::bus: return "bus";
    case ExportArtifactKind::effectReturn: return "effect_return";
    case ExportArtifactKind::midi: return "midi";
    }
    return "unknown";
}

[[nodiscard]] const char* tail_mode_name(ExportTailMode mode) noexcept {
    switch (mode) {
    case ExportTailMode::none: return "none";
    case ExportTailMode::fixedFrames: return "fixed";
    case ExportTailMode::belowThreshold: return "threshold";
    }
    return "unknown";
}

[[nodiscard]] const char* encoding_name(WavEncoding encoding) noexcept {
    switch (encoding) {
    case WavEncoding::pcm16: return "pcm16";
    case WavEncoding::pcm24: return "pcm24";
    case WavEncoding::pcm32: return "pcm32";
    case WavEncoding::float32: return "float32";
    }
    return "unknown";
}

struct AudioSinkSpec {
    ExportArtifactKind kind{};
    const Track* track{};
    std::string tapId;
    std::string fileName;
};

struct AudioSink {
    WavWriter writer;
    AudioSinkSpec spec;
};

[[nodiscard]] bool has_non_sidechain_input(const Project& project, std::string_view trackId) {
    for (const Track& track : project.tracks) {
        if (track.kind == TrackKind::reference) continue;
        for (const Send& send : track.sends) {
            if (!send.sidechain && send.targetTrackId == trackId) return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_effect_return(const Project& project, const Track& track) {
    if (track.kind != TrackKind::bus || !has_non_sidechain_input(project, track.id)) return false;
    for (const std::string& deviceId : track.deviceIds) {
        const Device* device = findDevice(project, deviceId);
        if (device == nullptr) continue;
        if (device->kind != "synth" && device->kind != "sampler" && device->kind != "drums") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::vector<const Track*> sorted_tracks(const Project& project) {
    std::vector<const Track*> tracks;
    tracks.reserve(project.tracks.size());
    for (const Track& track : project.tracks) tracks.push_back(&track);
    std::sort(tracks.begin(), tracks.end(), [](const Track* a, const Track* b) {
        return std::tie(a->order, a->id) < std::tie(b->order, b->id);
    });
    return tracks;
}

[[nodiscard]] std::string numbered_file(std::size_t index, std::string_view suffix) {
    std::ostringstream out;
    out << "stem-";
    if (index < 10'000U) out.width(4);
    out.fill('0');
    out << index << '-' << suffix << ".wav";
    return out.str();
}

[[nodiscard]] std::vector<AudioSinkSpec> make_sink_specs(
    const Project& project, const ExportPlan& plan,
    const std::set<std::string, std::less<>>& selectedIds) {
    std::vector<AudioSinkSpec> specs;
    if (plan.stereoMix) {
        specs.push_back({ExportArtifactKind::stereoMix, nullptr, {}, "mix.wav"});
    }
    std::size_t index = 0;
    for (const Track* track : sorted_tracks(project)) {
        if (track->kind == TrackKind::reference || track->kind == TrackKind::master) continue;
        if (!selectedIds.empty() && !selectedIds.contains(track->id)) continue;
        const std::string safeId = track->id;
        const bool sourceTrack = track->kind == TrackKind::instrument || track->kind == TrackKind::audio;
        if (plan.dryStems) {
            specs.push_back({ExportArtifactKind::dryStem, track, safeId + "/dry",
                             numbered_file(index++, "dry")});
        }
        if (sourceTrack && plan.wetStems) {
            specs.push_back({ExportArtifactKind::wetStem, track, safeId,
                             numbered_file(index++, "wet")});
        }
        if (track->kind == TrackKind::bus) {
            if (is_effect_return(project, *track)) {
                if (plan.effectReturns) {
                    specs.push_back({ExportArtifactKind::effectReturn, track, safeId,
                                     numbered_file(index++, "return")});
                }
            } else if (plan.buses) {
                specs.push_back({ExportArtifactKind::bus, track, safeId,
                                 numbered_file(index++, "bus")});
            }
        }
    }
    return specs;
}




struct StagingDirectory {
    std::filesystem::path path;
    bool published{false};

    StagingDirectory(std::filesystem::path p, bool isPublished)
        : path(std::move(p)), published(isPublished) {}
    StagingDirectory(const StagingDirectory&) = delete;
    StagingDirectory& operator=(const StagingDirectory&) = delete;
    StagingDirectory(StagingDirectory&& other) noexcept
        : path(std::move(other.path)), published(other.published) {
        other.published = true;
    }
    StagingDirectory& operator=(StagingDirectory&& other) noexcept {
        if (this == &other) return *this;
        if (!published && !path.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
        path = std::move(other.path);
        published = other.published;
        other.published = true;
        return *this;
    }
    ~StagingDirectory() {
        if (!published && !path.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    }
};

[[nodiscard]] std::expected<std::filesystem::path, DeliveryError> resolve_output_parent(
    const std::filesystem::path& root, const ExportPlan& plan,
    std::filesystem::path& target) {
    std::error_code ec;
    std::filesystem::path rawTarget;
    if (plan.destination.empty()) {
        if (plan.groupName.empty() || plan.groupName == "." || plan.groupName == ".." ||
            plan.groupName.find('/') != std::string::npos ||
            plan.groupName.find('\\') != std::string::npos ||
            plan.groupName.find('\0') != std::string::npos || !valid_utf8(plan.groupName)) {
            return std::unexpected(failure(DeliveryError::Code::invalidArgument,
                                           "groupName must be one valid UTF-8 directory component"));
        }
        const auto exports = root / "exports";
        const auto status = std::filesystem::symlink_status(exports, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            return std::unexpected(failure(DeliveryError::Code::ioError,
                                           "could not inspect the exports directory: " + ec.message()));
        }
        ec.clear();
        if (!std::filesystem::exists(status)) {
            if (!std::filesystem::create_directory(exports, ec) && ec) {
                return std::unexpected(failure(DeliveryError::Code::ioError,
                                               "could not create exports directory: " + ec.message()));
            }
        }
        const auto canonicalExports = std::filesystem::canonical(exports, ec);
        if (ec || !std::filesystem::is_directory(canonicalExports, ec) || ec ||
            !path_is_within(root, canonicalExports)) {
            return std::unexpected(failure(DeliveryError::Code::invalidProjectRoot,
                                           "project exports directory must remain inside the canonical root"));
        }
        target = canonicalExports / std::filesystem::path(plan.groupName);
        return canonicalExports;
    }

    rawTarget = plan.destination.is_absolute() ? plan.destination : root / plan.destination;
    const auto filename = rawTarget.filename();
    if (filename.empty() || filename == "." || filename == ".." ||
        filename.string().find('\0') != std::string::npos) {
        return std::unexpected(failure(DeliveryError::Code::invalidArgument,
                                       "destination must name a new output directory"));
    }
    const auto parent = rawTarget.parent_path().empty()
        ? std::filesystem::path(".") : rawTarget.parent_path();
    const auto canonicalParent = std::filesystem::canonical(parent, ec);
    if (ec || !std::filesystem::is_directory(canonicalParent, ec) || ec) {
        return std::unexpected(failure(DeliveryError::Code::invalidArgument,
                                       "destination parent must be an existing directory"));
    }
    target = canonicalParent / filename;
    return canonicalParent;
}

[[nodiscard]] std::expected<StagingDirectory, DeliveryError> create_staging_directory(
    const std::filesystem::path& parent) {
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        const auto sequence = exportSequence.fetch_add(1, std::memory_order_relaxed);
        const auto staging = parent / (".divisi-export-tmp-" +
            std::to_string(static_cast<long long>(::getpid())) + "-" + std::to_string(sequence));
        std::error_code ec;
        if (std::filesystem::create_directory(staging, ec)) {
            std::filesystem::permissions(staging, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, ec);
            if (ec) {
                std::filesystem::remove_all(staging, ec);
                return std::unexpected(failure(DeliveryError::Code::ioError,
                                               "could not protect staging directory"));
            }
            return StagingDirectory{staging, false};
        }
        if (ec && ec != std::errc::file_exists) {
            return std::unexpected(failure(DeliveryError::Code::ioError,
                                           "could not create export staging directory: " + ec.message()));
        }
    }
    return std::unexpected(failure(DeliveryError::Code::ioError,
                                   "could not allocate a unique export staging directory"));
}

[[nodiscard]] bool atomic_publish_noreplace(const std::filesystem::path& from,
                                            const std::filesystem::path& to) noexcept {
#ifdef SYS_renameat2
    return ::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(),
                     RENAME_NOREPLACE) == 0;
#else
    (void)from;
    (void)to;
    errno = ENOSYS;
    return false;
#endif
}

[[nodiscard]] std::expected<void, DeliveryError> write_exclusive(
    const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return std::unexpected(failure(DeliveryError::Code::ioError,
                                       "could not create export file: " + std::string(std::strerror(errno))));
    }
    std::size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t amount = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) {
            const int savedError = errno;
            ::close(fd);
            return std::unexpected(failure(DeliveryError::Code::ioError,
                                           "could not write export file: " + std::string(std::strerror(savedError))));
        }
        written += static_cast<std::size_t>(amount);
    }
    if (::fsync(fd) != 0) {
        const int savedError = errno;
        ::close(fd);
        return std::unexpected(failure(DeliveryError::Code::ioError,
                                       "could not sync export file: " + std::string(std::strerror(savedError))));
    }
    if (::close(fd) != 0) {
        return std::unexpected(failure(DeliveryError::Code::ioError,
                                       "could not close export file: " + std::string(std::strerror(errno))));
    }
    return {};
}

[[nodiscard]] std::uint64_t midi_tick(long double beat, long double originBeat,
                                     std::uint16_t ppqn) {
    long double raw = (beat - originBeat) * ppqn;
    if (raw < 0.0L && raw > -0.000001L) raw = 0.0L;
    if (!std::isfinite(raw) || raw < 0.0L ||
        raw > static_cast<long double>(std::numeric_limits<std::uint64_t>::max() - 1)) {
        throw std::overflow_error("MIDI tick position is outside the supported range");
    }
    return static_cast<std::uint64_t>(std::floor(raw + 0.5L));
}

void append_be16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8U));
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}
void append_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24U));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}
void append_varlen(std::vector<std::uint8_t>& out, std::uint64_t value) {
    std::array<std::uint8_t, 5> bytes{};
    std::size_t used = 1;
    bytes[0] = static_cast<std::uint8_t>(value & 0x7fU);
    while ((value >>= 7U) != 0) {
        bytes[used++] = static_cast<std::uint8_t>((value & 0x7fU) | 0x80U);
    }
    while (used != 0) out.push_back(bytes[--used]);
}

struct SmfEvent {
    std::uint64_t tick{};
    std::uint8_t priority{};
    std::string clipId;
    std::string noteId;
    std::uint64_t repetition{};
    std::vector<std::uint8_t> bytes;
};

void append_meta(SmfEvent& event, std::uint8_t type, std::span<const std::uint8_t> data) {
    event.bytes.push_back(0xffU);
    event.bytes.push_back(type);
    append_varlen(event.bytes, data.size());
    event.bytes.insert(event.bytes.end(), data.begin(), data.end());
}

[[nodiscard]] std::vector<std::uint8_t> encode_track(std::vector<SmfEvent> events,
                                                      std::uint64_t endTick) {
    std::stable_sort(events.begin(), events.end(), [](const SmfEvent& a, const SmfEvent& b) {
        return std::tie(a.tick, a.priority, a.clipId, a.noteId, a.repetition) <
               std::tie(b.tick, b.priority, b.clipId, b.noteId, b.repetition);
    });
    std::vector<std::uint8_t> data;
    std::uint64_t previousTick = 0;
    for (const SmfEvent& event : events) {
        if (event.tick > endTick) throw std::overflow_error("MIDI event exceeds selected end tick");
        const std::uint64_t delta = event.tick - previousTick;
        if (delta > 0x0fffffffU) throw std::overflow_error("MIDI delta time exceeds SMF variable-length limit");
        append_varlen(data, delta);
        data.insert(data.end(), event.bytes.begin(), event.bytes.end());
        previousTick = event.tick;
    }
    const std::uint64_t finalDelta = endTick - previousTick;
    if (finalDelta > 0x0fffffffU) throw std::overflow_error("MIDI end-of-track delta exceeds SMF variable-length limit");
    append_varlen(data, finalDelta);
    data.insert(data.end(), {0xffU, 0x2fU, 0x00U});
    return data;
}

[[nodiscard]] std::vector<std::uint8_t> make_midi_file(
    const Project& project, const EngineScheduleView& schedule,
    const ExportPlan& plan, std::uint32_t sampleRate,
    const std::set<std::string, std::less<>>& selectedIds,
    const std::stop_token& stopToken) {
    if (plan.midiPpqn == 0 || plan.midiPpqn > 32767U) {
        throw std::invalid_argument("midiPpqn must be in [1,32767]");
    }
    TimelineClock clock(project, sampleRate);
    if (!clock.time_at_frame(plan.startFrame) || !clock.time_at_frame(plan.endFrame)) {
        throw std::overflow_error("MIDI selection cannot be represented on the project timeline");
    }
    const long double originBeat = clock.at_frame(plan.startFrame).qn;
    const long double endBeat = clock.at_frame(plan.endFrame).qn;
    if (!(endBeat > originBeat)) throw std::invalid_argument("MIDI selection must have positive musical duration");
    const std::uint64_t endTick = midi_tick(endBeat, originBeat, plan.midiPpqn);

    std::vector<const Track*> tracks;
    for (const Track* track : sorted_tracks(project)) {
        if (track->kind == TrackKind::reference || track->kind == TrackKind::master) continue;
        if (selectedIds.empty() || selectedIds.contains(track->id)) tracks.push_back(track);
    }
    std::map<std::string, std::size_t, std::less<>> trackIndex;
    for (std::size_t i = 0; i < tracks.size(); ++i) trackIndex.emplace(tracks[i]->id, i);
    std::vector<std::vector<SmfEvent>> noteEvents(tracks.size());
    std::uint64_t eventCount = 0;
    for (const ScheduledNote& note : schedule.notes) {
        if (stopToken.stop_requested()) throw std::runtime_error("MIDI export cancelled");
        const auto track = trackIndex.find(note.trackId);
        if (track == trackIndex.end() || note.endFrame <= plan.startFrame ||
            note.startFrame >= plan.endFrame || note.endFrame <= note.startFrame ||
            note.velocity <= 0.0) continue;
        if (note.channel > 15U || note.pitch > 127U || !std::isfinite(note.velocity)) {
            throw std::invalid_argument("compiled MIDI note contains an invalid channel, pitch, or velocity");
        }
        const std::uint64_t clippedStartFrame = std::max(note.startFrame, plan.startFrame);
        const std::uint64_t clippedEndFrame = std::min(note.endFrame, plan.endFrame);
        if (clippedEndFrame <= clippedStartFrame) continue;
        const long double startBeat = note.startFrame <= plan.startFrame
            ? originBeat : note.startQuarter;
        const long double stopBeat = note.endFrame >= plan.endFrame
            ? endBeat : note.endQuarter;
        const std::uint64_t onTick = midi_tick(startBeat, originBeat, plan.midiPpqn);
        const std::uint64_t offTick = midi_tick(stopBeat, originBeat, plan.midiPpqn);
        if (offTick <= onTick) continue;
        const auto velocity = static_cast<std::uint8_t>(std::clamp<long>(
            std::lround(note.velocity * 127.0), 1L, 127L));
        auto& events = noteEvents[track->second];
        SmfEvent on{onTick, 2U, note.clipId, note.noteId, note.repetition,
                    {static_cast<std::uint8_t>(0x90U | note.channel), note.pitch, velocity}};
        SmfEvent off{offTick, 0U, note.clipId, note.noteId, note.repetition,
                     {static_cast<std::uint8_t>(0x80U | note.channel), note.pitch, 0U}};
        events.push_back(std::move(on));
        events.push_back(std::move(off));
        eventCount += 2;
        if (eventCount > kMaxMidiEvents) throw std::length_error("arranged MIDI export exceeds the event limit");
    }
    using ControlKey = std::tuple<std::size_t, std::uint8_t, std::uint8_t, std::uint8_t>;
    struct ControlValue {
        std::uint16_t value{};
        std::uint64_t frame{};
        std::size_t sourceOrder{};
    };
    struct ChasedOperation {
        std::size_t trackIndex{};
        std::uint64_t frame{};
        std::size_t sourceOrder{};
        std::uint8_t channel{};
        std::uint8_t controller{};
        std::uint16_t value{};
    };

    std::map<ControlKey, ControlValue> chasedControls;
    std::vector<std::vector<SmfEvent>> controlEvents(tracks.size());
    std::vector<ChasedOperation> chasedParameterStream;
    const auto pendingChaseEventCount = [&] {
        return static_cast<std::uint64_t>(chasedControls.size()) +
               static_cast<std::uint64_t>(chasedParameterStream.size());
    };
    const auto ensureChaseCapacity = [&] {
        if (eventCount >= kMaxMidiEvents ||
            pendingChaseEventCount() >= kMaxMidiEvents - eventCount) {
            throw std::length_error("arranged MIDI export exceeded the event limit");
        }
    };
    const auto isParameterStreamController = [](std::uint8_t controller) {
        switch (controller) {
        case 6U: case 38U: case 96U: case 97U:
        case 98U: case 99U: case 100U: case 101U:
            return true;
        default:
            return false;
        }
    };

    for (std::size_t controlOrder = 0; controlOrder < schedule.midiControls.size(); ++controlOrder) {
        const ScheduledMidiControl& control = schedule.midiControls[controlOrder];
        if (stopToken.stop_requested()) throw std::runtime_error("MIDI export cancelled");
        const auto track = trackIndex.find(control.trackId);
        if (track == trackIndex.end() || control.frame >= plan.endFrame) continue;

        const bool isControlChange = control.kind == MidiControlKind::controlChange;
        const bool isPitchBend = control.kind == MidiControlKind::pitchBend;
        if (control.channel > 15U ||
            (!isControlChange && !isPitchBend) ||
            (isControlChange && (control.controller > 127U || control.value > 127U)) ||
            (isPitchBend && (control.controller != 0U || control.value > 16'383U))) {
            throw std::invalid_argument("compiled MIDI control contains an invalid channel, kind, controller, or value");
        }
        const auto kind = static_cast<std::uint8_t>(control.kind);
        const ControlKey key{track->second, kind, control.channel, control.controller};
        if (control.frame < plan.startFrame) {
            const bool isChasedOperation = isControlChange &&
                (control.controller == 121U || isParameterStreamController(control.controller));
            if (isControlChange && control.controller == 121U) {
                for (auto state = chasedControls.begin(); state != chasedControls.end();) {
                    if (std::get<0>(state->first) == track->second &&
                        std::get<2>(state->first) == control.channel) {
                        state = chasedControls.erase(state);
                    } else {
                        ++state;
                    }
                }
            }
            if (isChasedOperation) {
                ensureChaseCapacity();
                chasedParameterStream.push_back({track->second, control.frame, controlOrder,
                    control.channel, control.controller, control.value});
            } else {
                auto state = chasedControls.find(key);
                if (state == chasedControls.end()) {
                    ensureChaseCapacity();
                    state = chasedControls.emplace(
                        key, ControlValue{control.value, control.frame, controlOrder}).first;
                } else {
                    state->second = {control.value, control.frame, controlOrder};
                }
            }
            continue;
        }

        const long double eventBeat = std::clamp(control.quarter, originBeat, endBeat);
        SmfEvent event;
        event.tick = midi_tick(eventBeat, originBeat, plan.midiPpqn);
        // Match engine ordering at a shared tick: note-off, controls, then note-on.
        event.priority = 1U;
        if (isControlChange) {
            event.bytes = {
                static_cast<std::uint8_t>(0xb0U | control.channel),
                control.controller,
                static_cast<std::uint8_t>(control.value)};
        } else {
            event.bytes = {
                static_cast<std::uint8_t>(0xe0U | control.channel),
                static_cast<std::uint8_t>(control.value & 0x7fU),
                static_cast<std::uint8_t>((control.value >> 7U) & 0x7fU)};
        }
        controlEvents[track->second].push_back(std::move(event));
        ++eventCount;
        if (eventCount > kMaxMidiEvents ||
            pendingChaseEventCount() > kMaxMidiEvents - eventCount) {
            throw std::length_error("arranged MIDI export exceeded the event limit");
        }
    }
    struct ChasedSmfEvent {
        std::uint64_t frame{};
        std::size_t sourceOrder{};
        std::size_t trackIndex{};
        SmfEvent event;
    };
    std::vector<ChasedSmfEvent> chaseEvents;
    chaseEvents.reserve(static_cast<std::size_t>(pendingChaseEventCount()));
    for (const ChasedOperation& operation : chasedParameterStream) {
        SmfEvent event;
        event.tick = 0;
        event.priority = 1U;
        event.bytes = {static_cast<std::uint8_t>(0xb0U | operation.channel),
                       operation.controller, static_cast<std::uint8_t>(operation.value)};
        chaseEvents.push_back({operation.frame, operation.sourceOrder, operation.trackIndex,
                               std::move(event)});
    }
    for (const auto& [key, control] : chasedControls) {
        SmfEvent event;
        event.tick = 0;
        event.priority = 1U;
        const auto channel = std::get<2>(key);
        const auto controller = std::get<3>(key);
        const auto kind = std::get<1>(key);
        if (kind == static_cast<std::uint8_t>(MidiControlKind::controlChange)) {
            event.bytes = {static_cast<std::uint8_t>(0xb0U | channel), controller,
                           static_cast<std::uint8_t>(control.value)};
        } else {
            event.bytes = {static_cast<std::uint8_t>(0xe0U | channel),
                           static_cast<std::uint8_t>(control.value & 0x7fU),
                           static_cast<std::uint8_t>((control.value >> 7U) & 0x7fU)};
        }
        chaseEvents.push_back({control.frame, control.sourceOrder, std::get<0>(key),
                               std::move(event)});
    }
    std::stable_sort(chaseEvents.begin(), chaseEvents.end(),
        [](const ChasedSmfEvent& a, const ChasedSmfEvent& b) {
            return std::tie(a.frame, a.sourceOrder, a.trackIndex) <
                   std::tie(b.frame, b.sourceOrder, b.trackIndex);
        });
    for (ChasedSmfEvent& chased : chaseEvents) {
        noteEvents[chased.trackIndex].push_back(std::move(chased.event));
    }
    for (std::size_t i = 0; i < controlEvents.size(); ++i) {
        auto& events = controlEvents[i];
        auto& notes = noteEvents[i];
        notes.insert(notes.end(), std::make_move_iterator(events.begin()),
                     std::make_move_iterator(events.end()));
    }


    std::vector<SmfEvent> conductorEvents;
    const auto addTempo = [&](long double beat, double bpm) {
        if (!std::isfinite(bpm) || bpm <= 0.0) throw std::invalid_argument("MIDI tempo must be positive and finite");
        const long double microsExact = 60'000'000.0L / static_cast<long double>(bpm);
        if (microsExact < 1.0L || microsExact > 16'777'215.0L) {
            throw std::invalid_argument("tempo cannot be represented in SMF microseconds per quarter");
        }
        const auto micros = static_cast<std::uint32_t>(std::floor(microsExact + 0.5L));
        const std::array<std::uint8_t, 3> payload{
            static_cast<std::uint8_t>(micros >> 16U),
            static_cast<std::uint8_t>((micros >> 8U) & 0xffU),
            static_cast<std::uint8_t>(micros & 0xffU)};
        SmfEvent event;
        event.tick = midi_tick(beat, originBeat, plan.midiPpqn);
        event.priority = 0;
        append_meta(event, 0x51U, payload);
        conductorEvents.push_back(std::move(event));
    };
    const auto addSignature = [&](long double beat, std::uint16_t numerator, std::uint16_t denominator) {
        if (numerator == 0 || numerator > 255 || denominator == 0 ||
            (denominator & (denominator - 1U)) != 0) {
            throw std::invalid_argument("time signature cannot be represented in SMF");
        }
        std::uint8_t exponent = 0;
        for (std::uint16_t value = denominator; value > 1; value >>= 1U) ++exponent;
        const std::array<std::uint8_t, 4> payload{
            static_cast<std::uint8_t>(numerator), exponent, 24U, 8U};
        SmfEvent event;
        event.tick = midi_tick(beat, originBeat, plan.midiPpqn);
        event.priority = 1;
        append_meta(event, 0x58U, payload);
        conductorEvents.push_back(std::move(event));
    };

    const auto tempoPoints = schedule.tempoMap;
    addTempo(originBeat, clock.at_frame(plan.startFrame).bpm);
    for (const TempoPoint& point : tempoPoints) {
        const long double beat = static_cast<long double>(point.at.numerator) / point.at.denominator;
        const std::uint64_t frame = clock.frame_at(point.at);
        if (frame > plan.startFrame && frame < plan.endFrame) addTempo(beat, point.bpm);
    }
    const auto signaturePoints = schedule.timeSignatures;
    if (signaturePoints.empty()) throw std::invalid_argument("schedule has no time-signature map");
    const auto initialMeter = clock.bar_at_qn(originBeat);
    addSignature(originBeat, initialMeter.numerator, initialMeter.denominator);
    for (const TimeSignaturePoint& point : signaturePoints) {
        const long double beat = static_cast<long double>(point.at.numerator) / point.at.denominator;
        const std::uint64_t frame = clock.frame_at(point.at);
        if (frame > plan.startFrame && frame < plan.endFrame) {
            addSignature(beat, point.numerator, point.denominator);
        }
    }

    std::vector<std::vector<std::uint8_t>> chunks;
    chunks.reserve(tracks.size() + 1);
    chunks.push_back(encode_track(std::move(conductorEvents), endTick));
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        std::vector<SmfEvent> events;
        const std::string trackName = safe_utf8(tracks[i]->name.empty() ? tracks[i]->id : tracks[i]->name);
        SmfEvent name;
        name.tick = 0;
        name.priority = 0;
        append_meta(name, 0x03U, std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(trackName.data()), trackName.size()));
        events.push_back(std::move(name));
        auto& notes = noteEvents[i];
        events.insert(events.end(), std::make_move_iterator(notes.begin()),
                      std::make_move_iterator(notes.end()));
        chunks.push_back(encode_track(std::move(events), endTick));
    }
    if (chunks.size() > std::numeric_limits<std::uint16_t>::max()) {
        throw std::length_error("MIDI file has too many tracks");
    }
    std::vector<std::uint8_t> file;
    file.reserve(14);
    file.insert(file.end(), {'M', 'T', 'h', 'd'});
    append_be32(file, 6U);
    append_be16(file, 1U);
    append_be16(file, static_cast<std::uint16_t>(chunks.size()));
    append_be16(file, plan.midiPpqn);
    for (const auto& chunk : chunks) {
        if (chunk.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw std::length_error("MIDI track exceeds SMF track-size limit");
        }
        file.insert(file.end(), {'M', 'T', 'r', 'k'});
        append_be32(file, static_cast<std::uint32_t>(chunk.size()));
        file.insert(file.end(), chunk.begin(), chunk.end());
    }
    return file;
}

[[nodiscard]] nlohmann::json manifest_json(const ExportManifest& manifest) {
    nlohmann::json result;
    result["format_version"] = manifest.formatVersion;
    result["delivery_algorithm_version"] = manifest.deliveryAlgorithmVersion;
    result["project_id"] = manifest.projectId;
    result["project_schema_version"] = manifest.projectSchemaVersion;
    result["snapshot_schema_version"] = manifest.projectSchemaVersion;
    result["revision_id"] = manifest.revisionId;
    result["render_seed"] = manifest.renderSeed;
    result["start_frame"] = manifest.startFrame;
    result["end_frame"] = manifest.endFrame;
    result["tail_frames"] = manifest.tailFrames;
    result["tail_mode"] = tail_mode_name(manifest.tail.mode);
    result["tail_requested_frames"] = manifest.tail.frames;
    result["tail_threshold_dbfs"] = manifest.tail.thresholdDb;
    result["tail_quiet_frames"] = manifest.tail.quietFrames;
    result["tail_max_frames"] = manifest.tail.maxFrames;
    result["tail_limit_reached"] = manifest.tailLimitReached;
    result["tail_rms"] = manifest.tailStats.rms;
    result["tail_peak"] = manifest.tailStats.peak;
    result["sample_rate"] = manifest.sampleRate;
    result["delay_compensation_frames"] = manifest.delayCompensationFrames;
    result["midi_ppqn"] = manifest.midiPpqn;
    result["wav_encoding"] = manifest.wavEncoding;
    result["reference_tracks_included"] = manifest.referenceTracksIncluded;
    result["audio_rendered_from_original_sources"] = manifest.audioRenderedFromOriginalSources;
    result["stems_reconstruct_mix"] = manifest.stemsReconstructMix;
    result["reconstruction_note"] = manifest.reconstructionNote;
    result["non_additive_reasons"] = manifest.nonAdditiveReasons;
    result["devices"] = nlohmann::json::array();
    for (const auto& device : manifest.devices) {
        result["devices"].push_back({
            {"id", safe_utf8(device.id)}, {"kind", safe_utf8(device.kind)},
            {"algorithm_version", device.algorithmVersion}, {"seed", device.seed}});
    }
    result["assets"] = nlohmann::json::array();
    for (const auto& asset : manifest.assets) {
        result["assets"].push_back({
            {"id", safe_utf8(asset.id)}, {"content_hash", safe_utf8(asset.contentHash)},
            {"media_type", safe_utf8(asset.mediaType)}, {"sample_rate", asset.sampleRate},
            {"channels", asset.channels}, {"frames", asset.frames}});
    }
    result["artifacts"] = nlohmann::json::array();
    for (const auto& artifact : manifest.artifacts) {
        result["artifacts"].push_back({
            {"kind", kind_name(artifact.kind)}, {"file_name", artifact.fileName},
            {"track_id", safe_utf8(artifact.trackId)}, {"track_name", safe_utf8(artifact.trackName)},
            {"start_frame", artifact.startFrame}, {"frames", artifact.frames},
            {"sample_rate", artifact.sampleRate}, {"rms", artifact.rms}, {"peak", artifact.peak},
            {"additive_to_mix", artifact.additiveToMix}, {"additive_note", artifact.additiveNote}});
    }
    return result;
}

struct RenderCallbackContext {
    std::map<std::string, WavWriter*, std::less<>> writers;
    ExportProgressCallback* progress{};
    std::uint64_t actualTailFrames{};
};

[[nodiscard]] MediaResult<void> write_streamed_block(void* opaque, const OfflineBlockView& block) {
    auto& context = *static_cast<RenderCallbackContext*>(opaque);
    if (block.tail) context.actualTailFrames += block.master.size();
    for (const OfflineTapBlock& tap : block.taps) {
        const auto writer = context.writers.find(tap.id);
        if (tap.samples.size() != block.master.size()) {
            return std::unexpected(MediaError{MediaError::Code::graph_error,
                "offline source tap is not frame-aligned with the master block"});
        }
        if (writer == context.writers.end() || writer->second == nullptr) {
            return std::unexpected(MediaError{MediaError::Code::unknown_tap,
                "offline renderer delivered an unrequested tap"});
        }
        const auto written = writer->second->write(tap.samples);
        if (!written) return std::unexpected(written.error());
    }
    return {};
}

void report_render_progress(void* opaque, const OfflineProgress& progress) {
    auto& context = *static_cast<RenderCallbackContext*>(opaque);
    if (context.progress != nullptr && *context.progress) {
        (*context.progress)(ExportProgress{ExportProgress::Phase::rendering,
                                            progress.renderedFrames,
                                            progress.totalFrames});
    }
}

[[nodiscard]] std::vector<std::string> non_additive_reasons(
    const Project& project, const std::vector<AudioSinkSpec>& specs,
    const std::set<std::string, std::less<>>& selectedIds, bool anySelection) {
    std::vector<std::string> reasons;
    const auto add = [&](std::string reason) {
        if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end()) {
            reasons.push_back(std::move(reason));
        }
    };
    bool hasWet = false;
    bool hasBusArtifact = false;
    bool hasReturnArtifact = false;
    for (const auto& spec : specs) {
        hasWet = hasWet || spec.kind == ExportArtifactKind::wetStem;
        hasBusArtifact = hasBusArtifact || spec.kind == ExportArtifactKind::bus;
        hasReturnArtifact = hasReturnArtifact || spec.kind == ExportArtifactKind::effectReturn;
    }
    if (!hasWet) add("incomplete_wet_source_stems");
    if (hasBusArtifact) add("submix_bus_outputs_are_shared_paths");
    if (hasReturnArtifact) add("shared_fx_return_output");

    const Track* master = nullptr;
    for (const Track& track : project.tracks) {
        if (track.kind == TrackKind::master) master = &track;
    }
    if (master == nullptr) {
        add("master_output_missing");
    } else {
        if (!master->enabled || master->muted) add("master_output_disabled_or_muted");
        if (!master->deviceIds.empty()) {
            bool nonlinear = false;
            for (const std::string& deviceId : master->deviceIds) {
                const Device* device = findDevice(project, deviceId);
                if (device != nullptr && (device->kind == "saturation" ||
                    device->kind == "compressor" || device->kind == "limiter")) {
                    nonlinear = true;
                }
            }
            add(nonlinear ? "nonlinear_master_processing" : "master_insert_processing");
        }
        if (master->faderDb != 0.0 || master->pan != 0.0) add("master_gain_or_pan");
        for (const Send& send : master->sends) {
            if (!send.sidechain) add("master_send_route");
        }
    }
    if (std::any_of(project.tracks.begin(), project.tracks.end(),
                    [](const Track& track) {
                        return track.kind != TrackKind::reference && track.solo;
                    })) add("solo_isolation");

    std::size_t audibleSources = 0;
    std::size_t selectedSources = 0;
    for (const Track& track : project.tracks) {
        if (track.kind == TrackKind::reference || track.kind == TrackKind::master) continue;
        if (track.kind == TrackKind::bus) {
            if (track.enabled && !track.muted) add("submix_bus_outputs_are_shared_paths");
            if (track.enabled && !track.muted && is_effect_return(project, track)) {
                add("shared_fx_return_output");
            }
            continue;
        }
        if (track.kind != TrackKind::instrument && track.kind != TrackKind::audio) continue;
        if (!track.enabled || track.muted) continue;
        ++audibleSources;
        if (!anySelection || selectedIds.contains(track.id)) ++selectedSources;
        if (master != nullptr && !track.outputId.empty() && track.outputId != master->id) {
            add("source_track_routes_through_bus");
        }
        for (const Send& send : track.sends) {
            if (!send.sidechain) add("parallel_send_route");
        }
    }
    if (audibleSources == 0) add("no_audible_source_tracks");
    if (selectedSources != audibleSources) add("selected_track_subset");
    return reasons;
}

[[nodiscard]] std::string join_reasons(const std::vector<std::string>& reasons) {
    std::string result;
    for (const std::string& reason : reasons) {
        if (!result.empty()) result += ", ";
        result += reason;
    }
    return result;
}
[[nodiscard]] std::string unresolved_external_summary(const Project& project) {
    const ExternalDependencyInspection inspection = inspectExternalDependencies(project);
    std::string summary;
    for (const ExternalDeviceImpact& device : inspection.devices) {
        for (const std::string& trackId : device.trackIds) {
            if (!summary.empty()) summary += ", ";
            summary += "device '" + device.deviceId + "' on track '" + trackId + "'";
        }
        if (device.trackIds.empty()) {
            if (!summary.empty()) summary += ", ";
            summary += "device '" + device.deviceId + "' (unattached)";
        }
    }
    return summary;
}

} // namespace
ExportExternalSourceReadiness inspect_external_frozen_source_readiness(
    const Project& project, const std::filesystem::path& projectRoot,
    std::uint32_t sampleRate, std::uint64_t seed,
    std::optional<std::uint64_t> exclusiveEnd, bool forceOriginalSources) {
    ExportExternalSourceReadiness readiness;
    try {
        NonReferenceAudioProjection projection = make_non_reference_audio_projection(project);
        const Project& renderProject = projection.project ? *projection.project : project;
        const ExternalDependencyInspection inspection = inspectExternalDependencies(renderProject);
        std::set<std::string, std::less<>> deviceIds;
        std::set<std::string, std::less<>> trackIds;
        for (const ExternalDeviceImpact& device : inspection.devices) {
            deviceIds.insert(device.deviceId);
            trackIds.insert(device.trackIds.begin(), device.trackIds.end());
        }
        readiness.hasUnresolvedExternalDevices = !inspection.devices.empty();
        readiness.affectedDeviceIds.assign(deviceIds.begin(), deviceIds.end());
        readiness.affectedTrackIds.assign(trackIds.begin(), trackIds.end());
        if (inspection.devices.empty()) {
            readiness.ready = true;
            return readiness;
        }
        const std::string affected = unresolved_external_summary(renderProject);
        if (sampleRate == 0) sampleRate = renderProject.sampleRate;
        if (sampleRate < 8'000U || sampleRate > 384'000U) {
            readiness.reason = "sampleRate must be in [8000,384000]";
            return readiness;
        }
        if (forceOriginalSources || requiresOriginalFreezeSources(
                renderProject, sampleRate, seed, exclusiveEnd, forceOriginalSources)) {
            readiness.reason = "original-source rendering is required for " + affected +
                "; external source execution is unavailable";
            return readiness;
        }
        for (const ExternalDeviceImpact& device : inspection.devices) {
            const Device* model = findDevice(renderProject, device.deviceId);
            if (model == nullptr || !model->external ||
                model->external->fallbackPolicy != ExternalFallbackPolicy::frozenOnly) {
                readiness.reason = "external device '" + device.deviceId + "' on " + affected +
                    " refuses frozen-only fallback";
                return readiness;
            }
            for (const std::string& trackId : device.trackIds) {
                if (std::find(device.currentFrozenTrackIds.begin(),
                              device.currentFrozenTrackIds.end(), trackId) ==
                    device.currentFrozenTrackIds.end()) {
                    readiness.reason = "no current validated freeze is attached to track '" +
                        trackId + "' for " + affected;
                    return readiness;
                }
            }
        }
        if (!projectRoot.is_absolute()) {
            readiness.reason = "project root must be an absolute directory";
            return readiness;
        }
        std::error_code filesystemError;
        const std::filesystem::path canonicalRoot =
            std::filesystem::canonical(projectRoot, filesystemError);
        if (filesystemError || !std::filesystem::is_directory(canonicalRoot, filesystemError) ||
            filesystemError) {
            readiness.reason = "project root must be an accessible directory";
            return readiness;
        }
        AssetLoadOptions assetOptions;
        assetOptions.targetSampleRate = 0;
        auto loadedAssets = load_project_assets(
            std::span<const Asset>(projection.assets), canonicalRoot, assetOptions);
        if (!loadedAssets) {
            readiness.reason = "could not verify frozen PCM for " + affected + ": " +
                loadedAssets.error().message;
            return readiness;
        }
        const std::vector<AudioAssetView> assetViews = make_audio_asset_views(*loadedAssets);
        EngineCompileOptions compileOptions;
        compileOptions.assets = assetViews;
        compileOptions.externalDevicePolicy = ExternalDevicePolicy::validatedFrozenSources;
        EngineConfig engineConfig{static_cast<double>(sampleRate), 512, seed};
        std::string graphError;
        if (!Engine::compile(renderProject, engineConfig, compileOptions, &graphError)) {
            const std::string cause = graphError.empty()
                ? "validated frozen external source graph did not compile" : std::move(graphError);
            readiness.reason = "could not compile validated frozen graph for " +
                affected + ": " + cause;
            return readiness;
        }
        readiness.ready = true;
    } catch (const std::exception& exception) {
        readiness.reason = exception.what();
    } catch (...) {
        readiness.reason = "unknown frozen-source readiness failure";
    }
    return readiness;
}


ExportResultValue export_snapshot(const Project& project,
                                  const std::filesystem::path& projectRoot,
                                  const ExportPlan& plan,
                                  const std::stop_token& stopToken,
                                  ExportProgressCallback progress) {
    try {
        if (!projectRoot.is_absolute()) {
            return error_result(DeliveryError::Code::invalidProjectRoot,
                                "project root must be an absolute directory");
        }
        std::error_code ec;
        const auto canonicalRoot = std::filesystem::canonical(projectRoot, ec);
        if (ec || !std::filesystem::is_directory(canonicalRoot, ec) || ec) {
            return error_result(DeliveryError::Code::invalidProjectRoot,
                                "project root must be an accessible directory");
        }
        if (plan.startFrame >= plan.endFrame || plan.blockFrames == 0 || plan.blockFrames > 65'536U) {
            return error_result(DeliveryError::Code::invalidArgument,
                                "render window must be non-empty and blockFrames must be in [1,65536]");
        }
        const std::uint32_t sampleRate = plan.sampleRate == 0 ? project.sampleRate : plan.sampleRate;
        if (sampleRate < 8'000U || sampleRate > 384'000U) {
            return error_result(DeliveryError::Code::invalidArgument,
                                "sampleRate must be in [8000,384000]");
        }
        if (plan.midi && (plan.midiPpqn == 0 || plan.midiPpqn > 32767U)) {
            return error_result(DeliveryError::Code::invalidArgument,
                                "midiPpqn must be in [1,32767]");
        }
        const auto projectValidation = validate(project);
        if (!projectValidation.ok()) {
            const auto& issue = projectValidation.issues.front();
            return error_result(DeliveryError::Code::graphError,
                                issue.path + ": " + issue.message);
        }
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled before staging");
        }

        std::set<std::string, std::less<>> selectedIds;
        for (const std::string& id : plan.trackIds) {
            if (id.empty() || !selectedIds.insert(id).second) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "trackIds must contain unique non-empty IDs");
            }
            const Track* track = findTrack(project, id);
            if (track == nullptr) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "unknown export track ID: " + id);
            }
            if (track->kind == TrackKind::reference) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "reference tracks are never exportable");
            }
        }
        if (!plan.stereoMix && !plan.dryStems && !plan.wetStems && !plan.buses &&
            !plan.effectReturns && !plan.midi) {
            return error_result(DeliveryError::Code::invalidArgument,
                                "export plan does not select any artifacts");
        }
        if (plan.trackIds.size() && plan.midi && selectedIds.empty()) {
            return error_result(DeliveryError::Code::invalidArgument, "MIDI export selection is empty");
        }
        const std::uint64_t selectedFrames = plan.endFrame - plan.startFrame;
        std::uint64_t maximumTailFrames = 0;
        TailOptions mediaTail;
        switch (plan.tail.mode) {
        case ExportTailMode::none:
            mediaTail.mode = TailMode::none;
            break;
        case ExportTailMode::fixedFrames:
            if (plan.tail.maxFrames != 0 && plan.tail.maxFrames < plan.tail.frames) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "fixed tail maxFrames cannot be less than requested frames");
            }
            maximumTailFrames = plan.tail.frames;
            mediaTail.mode = TailMode::fixed;
            mediaTail.fixedFrames = plan.tail.frames;
            mediaTail.maxFrames = maximumTailFrames;
            break;
        case ExportTailMode::belowThreshold: {
            if (!std::isfinite(plan.tail.thresholdDb) || plan.tail.thresholdDb > 0.0 ||
                plan.tail.thresholdDb < -160.0 || plan.tail.quietFrames == 0) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "threshold tail needs a finite dBFS threshold in [-160,0] and quietFrames > 0");
            }
            const std::uint64_t defaultCap = static_cast<std::uint64_t>(sampleRate) * kDefaultThresholdTailSeconds;
            maximumTailFrames = plan.tail.maxFrames == 0 ? defaultCap : plan.tail.maxFrames;
            if (plan.tail.frames > maximumTailFrames) {
                return error_result(DeliveryError::Code::invalidArgument,
                                    "threshold tail minimum frames cannot exceed maxFrames");
            }
            mediaTail.mode = TailMode::threshold;
            mediaTail.fixedFrames = plan.tail.frames;
            mediaTail.thresholdDbfs = plan.tail.thresholdDb;
            mediaTail.maxFrames = maximumTailFrames;
            mediaTail.quietFrames = plan.tail.quietFrames;
            break;
        }
        default:
            return error_result(DeliveryError::Code::invalidArgument, "unknown tail mode");
        }
        if (selectedFrames > std::numeric_limits<std::uint64_t>::max() - maximumTailFrames) {
            return error_result(DeliveryError::Code::invalidArgument, "render frame count overflows");
        }
        const std::uint64_t writerLimit = selectedFrames + maximumTailFrames;

        std::vector<AudioSinkSpec> specs = make_sink_specs(project, plan, selectedIds);
        const bool hasAudio = !specs.empty();
        if (!hasAudio && !plan.midi) {
            return error_result(DeliveryError::Code::invalidArgument,
                                "no eligible tracks were selected for audio export");
        }
        if (plan.midi && plan.destination.empty() && plan.groupName.empty()) {
            return error_result(DeliveryError::Code::invalidArgument, "groupName cannot be empty");
        }
        NonReferenceAudioProjection exportProjection =
            make_non_reference_audio_projection(project);
        const Project& renderProject = exportProjection.project
            ? *exportProjection.project : project;
        const ExternalDependencyInspection externalInspection =
            inspectExternalDependencies(renderProject);
        const std::string affectedExternal = unresolved_external_summary(renderProject);
        if (!externalInspection.devices.empty() && !plan.useFrozenExternalSources) {
            return error_result(DeliveryError::Code::graphError,
                "unresolved external device(s): " + affectedExternal +
                "; export is cancelled by default; explicitly choose validated frozen sources or cancel");
        }
        if (plan.useFrozenExternalSources) {
            std::string refusedExternal;
            for (const ExternalDeviceImpact& device : externalInspection.devices) {
                const Device* model = findDevice(renderProject, device.deviceId);
                if (model != nullptr && model->external &&
                    model->external->fallbackPolicy == ExternalFallbackPolicy::frozenOnly) continue;
                for (const std::string& trackId : device.trackIds) {
                    if (!refusedExternal.empty()) refusedExternal += ", ";
                    refusedExternal += "device '" + device.deviceId + "' on track '" + trackId + "'";
                }
                if (device.trackIds.empty()) {
                    if (!refusedExternal.empty()) refusedExternal += ", ";
                    refusedExternal += "device '" + device.deviceId + "'";
                }
            }
            if (!refusedExternal.empty()) {
                return error_result(DeliveryError::Code::graphError,
                    "external device(s) refuse frozen-only fallback: " + refusedExternal);
            }
        }
        const std::optional<std::uint64_t> exclusiveEnd = hasAudio
            ? std::optional<std::uint64_t>{plan.endFrame} : std::nullopt;
        const bool useOriginalSources = requiresOriginalFreezeSources(
            renderProject, sampleRate, plan.seed, exclusiveEnd, hasAudio && plan.dryStems);
        if (!externalInspection.devices.empty() && useOriginalSources) {
            return error_result(DeliveryError::Code::graphError,
                "original-source rendering is unavailable for unresolved external device(s): " +
                    affectedExternal +
                "; dry stems, this range/rate/seed, or the selected policy requires original sources");
        }
        std::filesystem::path target;
        auto parentResult = resolve_output_parent(canonicalRoot, plan, target);
        if (!parentResult) return std::unexpected(parentResult.error());
        const auto parent = *parentResult;
        const auto targetStatus = std::filesystem::symlink_status(target, ec);
        if (!ec && targetStatus.type() != std::filesystem::file_type::not_found) {
            return error_result(DeliveryError::Code::alreadyExists,
                                "export destination already exists: " + target.string());
        }
        if (ec && ec != std::errc::no_such_file_or_directory) {
            return error_result(DeliveryError::Code::ioError,
                                "could not inspect export destination: " + ec.message());
        }
        ec.clear();
        auto stagingResult = create_staging_directory(parent);
        if (!stagingResult) return std::unexpected(stagingResult.error());
        StagingDirectory staging = std::move(*stagingResult);
        if (progress) progress(ExportProgress{ExportProgress::Phase::loadingAssets, 0, writerLimit});
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled before asset loading");
        }

        AssetLoadOptions assetOptions;
        assetOptions.targetSampleRate = 0; // Keep clip source-frame indices in original asset coordinates.
        auto loadedAssets = load_project_assets(std::span<const Asset>(exportProjection.assets),
                                               canonicalRoot, assetOptions);
        if (!loadedAssets) {
            const std::string message = externalInspection.devices.empty()
                ? loadedAssets.error().message
                : "could not verify frozen PCM for unresolved external device(s): " +
                    affectedExternal + "; " + loadedAssets.error().message;
            return error_result(DeliveryError::Code::mediaError, message);
        }
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled during asset loading");
        }
        const auto assetViews = make_audio_asset_views(*loadedAssets);
        std::vector<std::string_view> requestedTapIds;
        requestedTapIds.reserve(specs.size());
        for (const AudioSinkSpec& spec : specs) {
            if (!spec.tapId.empty()) requestedTapIds.emplace_back(spec.tapId);
        }
        EngineCompileOptions compileOptions;
        compileOptions.includeReferenceTracks = false;
        compileOptions.assets = assetViews;
        compileOptions.requestedTapIds = requestedTapIds;
        compileOptions.externalDevicePolicy = plan.useFrozenExternalSources
            ? ExternalDevicePolicy::validatedFrozenSources
            : ExternalDevicePolicy::rejectUnresolved;
        const std::uint64_t seed = plan.seed;
        EngineConfig engineConfig{static_cast<double>(sampleRate), plan.blockFrames, seed};
        compileOptions.renderOriginalSources = useOriginalSources;
        std::string graphError;
        auto engine = Engine::compile(renderProject, engineConfig, compileOptions, &graphError);
        if (!engine) {
            const std::string cause = graphError.empty() ? "could not compile export graph" : graphError;
            const std::string message = externalInspection.devices.empty()
                ? cause : "could not compile validated frozen graph for " +
                    affectedExternal + ": " + cause;
            return error_result(DeliveryError::Code::graphError, message);
        }
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled during graph preparation");
        }
        const EngineScheduleView schedule = engine->schedule();

        std::vector<AudioSink> sinks;
        sinks.reserve(specs.size());
        for (const AudioSinkSpec& spec : specs) {
            WavOptions wavOptions;
            wavOptions.sampleRate = sampleRate;
            wavOptions.encoding = plan.wavEncoding;
            wavOptions.maxFrames = writerLimit;
            wavOptions.overwrite = false;
            auto opened = WavWriter::open(staging.path / spec.fileName, wavOptions);
            if (!opened) {
                const auto code = opened.error().code == MediaError::Code::already_exists
                    ? DeliveryError::Code::alreadyExists : DeliveryError::Code::mediaError;
                return error_result(code, opened.error().message);
            }
            sinks.push_back({std::move(*opened), spec});
        }

        RenderCallbackContext callbackContext;
        callbackContext.progress = &progress;
        OfflineRenderCallbacks callbacks{&callbackContext, write_streamed_block, report_render_progress};
        OfflineRenderOptions renderOptions;
        renderOptions.startFrame = plan.startFrame;
        renderOptions.endFrame = plan.endFrame;
        renderOptions.blockFrames = plan.blockFrames;
        renderOptions.stopToken = stopToken;
        renderOptions.tail = mediaTail;
        WavWriter* masterWriter = nullptr;
        for (AudioSink& sink : sinks) {
            if (sink.spec.kind == ExportArtifactKind::stereoMix) {
                masterWriter = &sink.writer;
            } else {
                renderOptions.streamTaps.push_back(sink.spec.tapId);
                callbackContext.writers.emplace(sink.spec.tapId, &sink.writer);
            }
        }
        OfflineRenderResult rendered;
        if (hasAudio) {
            auto renderResult = render_offline(*engine, renderOptions, masterWriter, callbacks);
            if (!renderResult) {
                if (renderResult.error().code == MediaError::Code::cancelled) {
                    return error_result(DeliveryError::Code::cancelled, renderResult.error().message);
                }
                return error_result(DeliveryError::Code::mediaError, renderResult.error().message);
            }
            rendered = std::move(*renderResult);
            if (rendered.cancelled || stopToken.stop_requested()) {
                return error_result(DeliveryError::Code::cancelled, "export cancelled during rendering");
            }
            if (rendered.selectedFrames != selectedFrames || rendered.tailFrames != callbackContext.actualTailFrames) {
                return error_result(DeliveryError::Code::mediaError,
                                    "offline renderer returned inconsistent selected/tail frame counts");
            }
            if (progress) progress(ExportProgress{ExportProgress::Phase::finalizing,
                                                   rendered.stats.frames, rendered.stats.frames});
        }
        else if (progress) {
            progress(ExportProgress{ExportProgress::Phase::finalizing, 0, 0});
        }

        ExportManifest manifest;
        manifest.projectId = safe_utf8(project.id);
        manifest.revisionId = safe_utf8(project.revisionId);
        manifest.projectSchemaVersion = snapshotSchemaVersion(project);
        manifest.renderSeed = seed;
        manifest.startFrame = plan.startFrame;
        manifest.endFrame = plan.endFrame;
        manifest.tailFrames = rendered.tailFrames;
        manifest.tailLimitReached = rendered.tailLimitReached;
        manifest.tailStats = rendered.tailStats;
        manifest.tail = plan.tail;
        manifest.tail.maxFrames = maximumTailFrames;
        manifest.sampleRate = sampleRate;
        manifest.delayCompensationFrames = rendered.delayCompensationFrames;
        manifest.audioRenderedFromOriginalSources = hasAudio && useOriginalSources;
        manifest.midiPpqn = plan.midiPpqn;
        manifest.wavEncoding = encoding_name(plan.wavEncoding);
        manifest.referenceTracksIncluded = false;
        manifest.nonAdditiveReasons = non_additive_reasons(
            project, specs, selectedIds, !plan.trackIds.empty());
        manifest.stemsReconstructMix = manifest.nonAdditiveReasons.empty();
        manifest.reconstructionNote = manifest.stemsReconstructMix
            ? "Complete wet source stems are direct-to-master and sum to the master before quantization."
            : "Cannot reconstruct the master by summing selected stems: " +
                  join_reasons(manifest.nonAdditiveReasons) + ".";
        for (const Device& device : project.devices) {
            if (std::find(exportProjection.deviceIds.begin(), exportProjection.deviceIds.end(),
                          device.id) == exportProjection.deviceIds.end()) continue;
            manifest.devices.push_back({safe_utf8(device.id), safe_utf8(device.kind),
                                        device.algorithmVersion, device.seed});
        }
        for (const Asset& asset : exportProjection.assets) {
            manifest.assets.push_back({safe_utf8(asset.id), safe_utf8(asset.contentHash),
                                       safe_utf8(asset.mediaType), asset.sampleRate,
                                       asset.channels, asset.frames});
        }
        for (AudioSink& sink : sinks) {
            auto closed = sink.writer.close();
            if (!closed) return error_result(DeliveryError::Code::mediaError, closed.error().message);
            const AudioStats& stats = sink.writer.stats();
            const std::string trackId = sink.spec.track == nullptr
                ? std::string{} : safe_utf8(sink.spec.track->id);
            ExportArtifact artifact;
            artifact.kind = sink.spec.kind;
            artifact.fileName = sink.spec.fileName;
            artifact.trackId = trackId;
            artifact.trackName = sink.spec.track == nullptr ? std::string{} : safe_utf8(sink.spec.track->name);
            artifact.startFrame = plan.startFrame;
            artifact.frames = stats.frames;
            artifact.sampleRate = sampleRate;
            artifact.rms = stats.rms;
            artifact.peak = stats.peak;
            artifact.additiveToMix = manifest.stemsReconstructMix &&
                sink.spec.kind == ExportArtifactKind::wetStem;
            if (sink.spec.kind == ExportArtifactKind::stereoMix) {
                artifact.additiveNote = "Complete stereo master output.";
            } else if (sink.spec.kind == ExportArtifactKind::dryStem) {
                artifact.additiveNote = "Pre-insert dry tap; not a wet-master reconstruction stem.";
            } else if (sink.spec.kind == ExportArtifactKind::wetStem && artifact.additiveToMix) {
                artifact.additiveNote = "Member of the complete direct-to-master additive wet-stem set.";
            } else if (sink.spec.kind == ExportArtifactKind::wetStem) {
                artifact.additiveNote = "Wet stem is non-additive in this routing/processing topology: " +
                    manifest.reconstructionNote;
            } else if (sink.spec.kind == ExportArtifactKind::effectReturn) {
                artifact.additiveNote = "Shared FX return; may overlap source stems and is not a separate additive source.";
            } else {
                artifact.additiveNote = "Routed bus output; may overlap source stems and is not a separate additive source.";
            }
            manifest.artifacts.push_back(std::move(artifact));
        }
        if (plan.midi) {
            std::vector<std::uint8_t> midiBytes;
            try {
                midiBytes = make_midi_file(project, schedule, plan, sampleRate, selectedIds, stopToken);
            } catch (const std::exception& exception) {
                if (stopToken.stop_requested()) {
                    return error_result(DeliveryError::Code::cancelled, exception.what());
                }
                return error_result(DeliveryError::Code::midiError, exception.what());
            }
            const auto midiWrite = write_exclusive(staging.path / "arrangement.mid", midiBytes);
            if (!midiWrite) return std::unexpected(midiWrite.error());
            ExportArtifact midiArtifact;
            midiArtifact.kind = ExportArtifactKind::midi;
            midiArtifact.fileName = "arrangement.mid";
            midiArtifact.startFrame = plan.startFrame;
            midiArtifact.frames = selectedFrames;
            midiArtifact.sampleRate = sampleRate;
            midiArtifact.additiveToMix = false;
            midiArtifact.additiveNote = "SMF MIDI arrangement; start/end clipped to the selected frame window.";
            manifest.artifacts.push_back(std::move(midiArtifact));
        }
        manifest.tailFrames = rendered.tailFrames;
        const nlohmann::json json = manifest_json(manifest);
        const std::string manifestText = json.dump(2) + "\n";
        const auto manifestWrite = write_exclusive(staging.path / "manifest.json",
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(manifestText.data()),
                                          manifestText.size()));
        if (!manifestWrite) return std::unexpected(manifestWrite.error());
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled before publication");
        }
        if (progress) progress(ExportProgress{ExportProgress::Phase::publishing,
                                               writerLimit, writerLimit});
        if (stopToken.stop_requested()) {
            return error_result(DeliveryError::Code::cancelled, "export cancelled at publication boundary");
        }
        if (!atomic_publish_noreplace(staging.path, target)) {
            if (errno == EEXIST) {
                return error_result(DeliveryError::Code::alreadyExists,
                                    "export destination already exists: " + target.string());
            }
            return error_result(DeliveryError::Code::ioError,
                                "could not atomically publish export group: " + std::string(std::strerror(errno)));
        }
        staging.published = true;
        return ExportResult{target, std::move(manifest)};
    } catch (const std::exception& exception) {
        return error_result(DeliveryError::Code::invalidArgument, exception.what());
    } catch (...) {
        return error_result(DeliveryError::Code::ioError, "unknown export failure");
    }
}

} // namespace divisi
