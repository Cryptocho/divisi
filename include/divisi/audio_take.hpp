#pragma once

#include <divisi/audio_input.hpp>
#include <divisi/model.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

enum class AudioTakeMode : std::uint8_t { record, punch };
enum class AudioTakeState : std::uint8_t { idle, recording, stopping, interrupted, finalized, failed };
enum class AudioTakeReason : std::uint8_t {
    none,
    userStop,
    rangeComplete,
    cancelled,
    sourceDisconnected,
    clockDiscontinuity,
    clockMismatch,
    sampleRateMismatch,
    outputUnavailable,
    writerFailure,
    inputOverflow,
    invalidInput
};
enum class AudioTakeGapReason : std::uint8_t {
    inputOverflow,
    missingInput,
    invalidChannel,
    clockUnavailable,
    interrupted
};

/// Absolute project-frame range. Every range is half-open [startFrame,endFrame).
struct AudioTakeRange {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    [[nodiscard]] constexpr bool empty() const noexcept { return startFrame >= endFrame; }
};

/// Maps one configured input plane to one audio-track channel. A missing right
/// channel means mono capture; channel indices refer to AudioInputBlock::planes.
struct AudioTakeRoute {
    std::string trackId;
    std::uint8_t inputLeftChannel{};
    std::optional<std::uint8_t> inputRightChannel;
};

/// The finite, explicitly armed recording request. Session/project identity and
/// expectedHead are frozen at begin; they are never refreshed during capture.
struct AudioTakeRequest {
    std::string takeId;
    std::string projectId;
    std::string sessionIdentity;
    std::string branch;
    std::string expectedHead;
    std::uint64_t sessionEpoch{};
    std::string sourceSerial;
    AudioTakeMode mode{AudioTakeMode::record};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::uint32_t sampleRate{};
    std::uint32_t sourceChannels{};
    std::optional<std::uint32_t> expectedClockId;
    /// Confirmed graph-to-timeline placement compensation. Mapping is
    /// timeline = outputTimeline + (inputGraph-outputGraph) - this value.
    std::uint64_t placementDelayFrames{};
    std::uint32_t maximumFramesPerBlock{4096};
    std::uint32_t ringSlots{64};
    std::uint32_t maximumGapRecords{4096};
    std::vector<AudioTakeRoute> routes;
};

/// A precise, known gap in project-frame time. routeMask bits follow the
/// request's route order; a clear bit means that track has valid PCM here.
struct AudioTakeGap {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::uint64_t routeMask{};
    AudioTakeGapReason reason{AudioTakeGapReason::missingInput};
    bool exact{true};
};

/// Private-store metadata is relative to the project's controlled recording
/// directory; clients must not treat it as an arbitrary path to open. `complete`
/// means this individual file was finalized/verified, not that the take is gap-free.
struct AudioTakeFileMetadata {
    std::string trackId;
    std::string relativePath;
    std::string sha256;
    std::uint32_t sampleRate{};
    std::uint8_t channels{};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::uint64_t frames{};
    bool complete{};
};

struct AudioTakeReport {
    std::string takeId;
    std::string projectId;
    std::string sessionIdentity;
    std::string branch;
    std::string expectedHead;
    std::uint64_t sessionEpoch{};
    AudioTakeMode mode{AudioTakeMode::record};
    std::vector<AudioTakeRoute> routes;
    AudioTakeRange requestedRange{};
    /// Known project-frame extent, including explicitly reported gaps.
    AudioTakeRange actualRange{};
    AudioTakeState state{AudioTakeState::idle};
    AudioTakeReason reason{AudioTakeReason::none};
    std::uint32_t sampleRate{};
    std::uint32_t clockId{};
    /// capturedFrames counts unique timeline frames with at least one routed
    /// PCM track. droppedFrames counts project frames lost to bounded input
    /// overflow once per interval, independent of route count/gap-mask width.
    std::uint64_t capturedFrames{};
    std::uint64_t droppedFrames{};
    std::vector<AudioTakeGap> gaps;
    std::vector<AudioTakeFileMetadata> files;
    /// True when interruption left a residual whose project-frame extent could
    /// not be established from a valid common graph clock/output anchor.
    bool unknownResidual{};
    std::optional<std::uint64_t> residualFromFrame;
    std::string message;
};

/// Ephemeral planar audio handed to the disk worker. Spans are valid only for
/// the synchronous writer call. Empty right means mono. This type is never
/// passed through an RPC or retained by the recorder.
struct AudioTakePcmTrack {
    std::string_view trackId;
    std::span<const float> left;
    std::span<const float> right;
};
struct AudioTakePcmBlock {
    std::uint64_t projectFrame{};
    std::uint64_t sourceFrame{};
    std::uint32_t sourceClockId{};
    std::uint32_t sampleRate{};
    std::uint32_t frames{};
    std::span<const AudioTakePcmTrack> tracks;
};

/// Implemented by the private recording store. All methods are invoked only by
/// the recorder's worker thread; append spans are borrowed for that call only.
class AudioTakeWriter {
public:
    virtual ~AudioTakeWriter() = default;
    [[nodiscard]] virtual bool append(const AudioTakePcmBlock& block,
                                      std::string& error) = 0;
    [[nodiscard]] virtual bool mark_gap(const AudioTakeGap& gap,
                                        std::string& error) = 0;
    [[nodiscard]] virtual bool checkpoint(const AudioTakeReport& report,
                                          std::string& error) = 0;
    [[nodiscard]] virtual bool finish(AudioTakeReport& report,
                                      std::string& error) = 0;
};

/// Trusted storage adapter used for explicit recovery. Implementations must
/// constrain all file access to the selected project's private take directory.
class AudioTakeStorage {
public:
    virtual ~AudioTakeStorage() = default;
    [[nodiscard]] virtual std::unique_ptr<AudioTakeWriter> create(
        const AudioTakeRequest& request, std::string& error) = 0;
    [[nodiscard]] virtual std::vector<AudioTakeReport> recover(
        std::string_view projectId, std::string& error) = 0;
    [[nodiscard]] virtual bool discard(std::string_view projectId,
                                       std::string_view takeId,
                                       std::string& error) = 0;
};

/// Creates a trusted adapter rooted at the project's private take store.
/// No client-controlled take path is accepted by this factory.
[[nodiscard]] std::unique_ptr<AudioTakeStorage> make_audio_take_storage(
    const std::filesystem::path& projectRoot);

struct AudioTakeOutputCycle {
    AudioCycle cycle{};
    /// Project frame rendered at cycle.position, from the live timeline clock.
    std::uint64_t timelineFrame{};
    bool timelineValid{};
};

/// Single-input-producer / worker-consumer recorder. begin/end/status/drain are
/// control-side operations; output-anchor publication is output-side. push_input
/// is noexcept and bounded: it copies into preallocated ring slots only and
/// performs no allocation, lock, I/O, logging, or exception propagation.
class AudioTakeRecorder final {
public:
    AudioTakeRecorder();
    ~AudioTakeRecorder();
    AudioTakeRecorder(const AudioTakeRecorder&) = delete;
    AudioTakeRecorder& operator=(const AudioTakeRecorder&) = delete;
    AudioTakeRecorder(AudioTakeRecorder&&) = delete;
    AudioTakeRecorder& operator=(AudioTakeRecorder&&) = delete;

    /// Validates routes against the frozen project and creates private storage
    /// before callbacks are accepted. `storage` is used only to create the owned
    /// writer; keep this recorder stable until callbacks stop and drain completes.
    [[nodiscard]] bool begin(const AudioTakeRequest& request,
                             const Project& project,
                             AudioTakeStorage& storage,
                             std::string& error);

    /// Called from the output cycle path. A valid timeline cycle establishes the
    /// independent graph-to-project anchor and advances the output watermark.
    /// Later cycles must preserve the same non-looping affine mapping.
    void publish_output(const AudioTakeOutputCycle& output) noexcept;

    /// Called synchronously from the input callback; planes are borrowed only
    /// for this call. False means stopped/rejected; overflow blocks are retained
    /// as loss metadata and return true so the source stream remains active.
    [[nodiscard]] bool push_input(const AudioInputBlock& block) noexcept;

    /// Requests a finite exclusive boundary and permits input to continue only
    /// until the output watermark and compensated input clock both confirm it.
    /// For disconnect/cancel/clock failure use interrupt(); see drain() below.
    void end(AudioTakeReason reason = AudioTakeReason::userStop,
             std::optional<std::uint64_t> stopFrame = std::nullopt) noexcept;

    /// Call only after input and output callback sources are stopped/quiesced.
    /// Joins the worker, drains the checkpoint, and releases the writer lock so
    /// an immediate recover() can see the finalized take.
    [[nodiscard]] AudioTakeReport drain();
    /// During stopping, includes the pending normal/terminal reason immediately
    /// (e.g. rangeComplete versus invalidInput), before worker finalization.
    [[nodiscard]] AudioTakeReport status() const;

    /// Runs on the control thread and returns only private-store recovery records
    /// for the specified project; no source is opened and nothing is auto-armed.
    [[nodiscard]] static std::vector<AudioTakeReport> recover(
        AudioTakeStorage& storage, std::string_view projectId,
        std::string& error);

    /// Requests a bounded stop at a confirmed graph-clock failure/disconnect.
    void interrupt(AudioTakeReason reason) noexcept;

    [[nodiscard]] static bool validate_request(const AudioTakeRequest& request,
                                               const Project& project,
                                               std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
