#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace divisi {

enum class MidiInputKind : std::uint8_t {
    noteOn,
    noteOff,
    sustain,
    allNotesOff, // Also carries CC120; data1 distinguishes hard sound-off from CC123.
    controlChange,
    pitchBend,
    watermark,
    captureLoss,
    sourceTerminated,
};

enum class MidiCaptureLossReason : std::uint8_t {
    none,
    eventLimit,
    bufferLimit,
    malformedPacket,
    unsupportedMessage,
    downstreamRejected,
    sourceDisconnected,
};

enum class MidiSourceTerminationReason : std::uint8_t {
    none,
    explicitStop,
    disconnected,
    streamError,
    startFailure,
};

inline constexpr std::uint64_t midiInputDroppedEventCountUnknown = ~std::uint64_t{0};
inline constexpr std::uint32_t midiInputMaxSourceSlot = 62;

/// Fixed-size source event. sourceFrame is absolute sample time in the PipeWire
/// graph clock domain; cycleStartFrame + frameOffset preserves its origin. A
/// watermark's frameOffset is the end boundary and may equal the cycle length.
/// The Live layer maps this source clock to its monotonic output-frame timeline.
/// For captureLoss, sourceFrame is lossEndFrame; loss ranges are half-open. A
/// non-exact droppedEventCount is a lower bound, or the named unknown sentinel.
struct MidiInputEvent {
    std::uint64_t cycleStartFrame{};
    std::uint64_t sourceFrame{};
    std::uint64_t sourceSequence{}; ///< Strictly increasing within one MidiInput instance.
    std::uint32_t frameOffset{};    ///< Offset within source cycle; watermark may equal cycle length.
    std::uint32_t sourceSampleRate{};
    std::uint32_t sourceClockId{};
    std::uint32_t sourceSlot{};     ///< Caller-assigned numeric port/route slot, 0..62.
    MidiInputKind kind{MidiInputKind::noteOn}; ///< Velocity-zero note-on is normalized to noteOff.
    std::uint8_t channel{};         ///< MIDI channel 0..15, never display-numbered.
    std::uint8_t data1{};           ///< Note/key or CC number; pitch-bend LSB.
    std::uint8_t data2{};           ///< Velocity/CC value; pitch-bend MSB.
    std::uint64_t lossStartFrame{};
    std::uint64_t lossEndFrame{};
    std::uint64_t lossFirstSequence{}; ///< Zero if the lost source sequence is unknown.
    std::uint64_t lossLastSequence{};  ///< Zero if the lost source sequence is unknown.
    std::uint64_t droppedEventCount{};
    bool droppedEventCountExact{};
    MidiCaptureLossReason lossReason{MidiCaptureLossReason::none};
    MidiSourceTerminationReason terminationReason{MidiSourceTerminationReason::none};
};

/// Events are delivered on the PipeWire data thread. Stop/disconnect may also
/// deliver allNotesOff, sourceTerminated and final watermark events from a control
/// thread. Implementations must be bounded and thread-safe with no allocation,
/// blocking, I/O or exceptions. Per-cycle order is retained events, captureLoss
/// (if any), panic, watermark. End order is loss (if abnormal), panic,
/// sourceTerminated, final watermark.
using MidiInputCallback = bool (*)(void* context, const MidiInputEvent& event) noexcept;

struct MidiInputSource {
    std::string id;          ///< PipeWire object.serial selector when available.
    std::string name;        ///< Stable node.name, also accepted as a target selector.
    std::string description;
};

enum class MidiInputState : std::uint8_t {
    stopped,
    connecting,
    streaming,
    error,
};

struct MidiInputConfig {
    std::string source_id;   ///< MidiInputSource.id or .name; empty selects the default MIDI source.
    std::uint32_t source_slot{}; ///< Caller slots 0..62; 63 is reserved for Live keyboard input.
};

struct MidiInputStats {
    MidiInputState state{MidiInputState::stopped};
    std::uint64_t events{};
    std::uint64_t rejected_events{};
    std::uint64_t malformed_packets{};
    std::uint64_t unsupported_packets{}; ///< Input packets/messages skipped without sound events.
    std::uint64_t input_overflows{};
    std::uint64_t unavailable_buffers{};
    std::uint64_t capture_loss_events{};
    std::uint64_t source_terminated_events{};
    std::uint32_t source_sample_rate{};
};

/// PipeWire control/MIDI capture, intentionally independent from the audio output API.
/// UMP and legacy MIDI packets are normalized into channel-preserving events above.
class MidiInput final {
public:
    MidiInput();
    ~MidiInput();

    MidiInput(const MidiInput&) = delete;
    MidiInput& operator=(const MidiInput&) = delete;
    MidiInput(MidiInput&&) = delete;
    MidiInput& operator=(MidiInput&&) = delete;

    bool start(const MidiInputConfig& config, MidiInputCallback callback, void* context);
    void stop() noexcept;

    [[nodiscard]] MidiInputState state() const noexcept;
    [[nodiscard]] MidiInputStats stats() const noexcept;
    [[nodiscard]] std::string last_error() const;

    /// Enumerate PipeWire MIDI/control source nodes on the current remote.
    /// Control-thread operation; requires a running PipeWire server.
    [[nodiscard]] static std::vector<MidiInputSource> enumerate_sources();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
