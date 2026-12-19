#pragma once

#include <divisi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace divisi::modular {

using NodeId = std::uint32_t;
using NoteId = std::uint64_t;
inline constexpr std::size_t kMaxNodes = 16;
inline constexpr std::size_t kMaxConnections = 32;
inline constexpr std::size_t kMaxVoices = 32;
inline constexpr std::size_t kMaxChannels = 16;
inline constexpr std::size_t kMaxEventsPerBlock = 1152; // Live, arrangement, and transport events.
inline constexpr std::uint32_t kMaxBlockFrames = 8192;

enum class NodeKind : std::uint8_t { oscillator = 1, envelope = 2, filter = 3, mixer = 4, vca = 5, output = 6 };
enum class PortType : std::uint8_t { audio, control };
enum class PortDirection : std::uint8_t { input, output };
enum class Waveform : std::uint8_t { sine = 0, bandlimited_saw = 1, bandlimited_square = 2 };
enum class EnvelopeStage : std::uint8_t { idle, attack, decay, sustain, release };

struct PortDescriptor {
    std::string_view name;
    PortType type{PortType::audio};
    bool required{};
};

// Port numbers are stable within a NodeKind. Optional inputs may be left unconnected.
[[nodiscard]] bool port_descriptor(NodeKind kind, PortDirection direction, std::uint8_t port,
                                   PortDescriptor& result) noexcept;

struct OscillatorParameters {
    Waveform waveform{Waveform::bandlimited_saw};
    float level{0.55F};
    float octave{};
    float detuneCents{};
    float fmDepthHz{};
};
struct EnvelopeParameters {
    float attackMs{5.0F};
    float decayMs{80.0F};
    float sustain{0.72F};
    float releaseMs{180.0F};
};
struct FilterParameters {
    float cutoffHz{8000.0F};
    float q{0.70710678F};
    float envelopeOctaves{2.0F};
};
struct MixerParameters {
    float inputA{0.7F};
    float inputB{0.7F};
};
struct VcaParameters { float amount{1.0F}; };
struct OutputParameters { float level{0.7F}; };

struct PatchNode {
    NodeId id{};
    NodeKind kind{NodeKind::oscillator};
    OscillatorParameters oscillator{};
    EnvelopeParameters envelope{};
    FilterParameters filter{};
    MixerParameters mixer{};
    VcaParameters vca{};
    OutputParameters output{};
};

[[nodiscard]] PatchNode make_node(NodeId id, NodeKind kind) noexcept;

struct ParameterSpec {
    std::string_view key;
    std::string_view unit;
    double minimum{};
    double maximum{};
    double defaultValue{};
};
[[nodiscard]] std::span<const ParameterSpec> parameter_specs(NodeKind kind) noexcept;
// Keys and units are stable API identifiers; values are physical units, never normalized UI values.
[[nodiscard]] bool set_parameter(PatchNode& node, std::string_view key, double value) noexcept;
[[nodiscard]] bool get_parameter(const PatchNode& node, std::string_view key, double& value) noexcept;

struct Connection {
    NodeId source{};
    std::uint8_t sourcePort{};
    NodeId destination{};
    std::uint8_t destinationPort{};
};

// Fixed-capacity editable graph. add_node/connect fail without changing the graph when full.
struct PatchGraph {
    std::array<PatchNode, kMaxNodes> nodes{};
    std::array<Connection, kMaxConnections> connections{};
    std::uint8_t nodeCount{};
    std::uint8_t connectionCount{};

    [[nodiscard]] bool add_node(const PatchNode& node) noexcept;
    [[nodiscard]] bool connect(Connection connection) noexcept;
    [[nodiscard]] static PatchGraph default_patch() noexcept;
};

struct CompileOptions {
    double sampleRate{48000.0};
    std::uint32_t maxBlockFrames{2048};
    std::uint8_t maxVoices{16};
    std::uint64_t seed{0xD1A1515EEDULL};
};

enum class DiagnosticCode : std::uint8_t {
    none,
    invalid_options,
    empty_graph,
    unsafe_graph_size,
    invalid_node_id,
    duplicate_node_id,
    invalid_node_kind,
    invalid_parameter,
    missing_node,
    invalid_port,
    wrong_port_direction,
    port_type_mismatch,
    duplicate_input,
    missing_required_input,
    disconnected_node,
    multiple_outputs,
    missing_output,
    cycle
};

struct Diagnostic {
    DiagnosticCode code{DiagnosticCode::none};
    NodeId nodeId{};       // Node at which repair is needed, when applicable.
    NodeId relatedNodeId{};
    std::string_view message{};
};

// A compiled plan contains only bounded arrays and can be copied to an audio thread.
struct CompiledPatch {
    std::array<PatchNode, kMaxNodes> nodes{};
    std::array<std::array<std::int8_t, 2>, kMaxNodes> inputSources{};
    std::array<std::uint8_t, kMaxNodes> topologicalOrder{};
    std::uint8_t nodeCount{};
    std::uint8_t outputIndex{};
    std::uint8_t maxVoices{};
    std::uint32_t maxBlockFrames{};
    double sampleRate{};
    std::uint64_t seed{};
    bool valid{};
};
struct CompileResult {
    CompiledPatch patch{};
    Diagnostic diagnostic{};
    [[nodiscard]] explicit operator bool() const noexcept { return diagnostic.code == DiagnosticCode::none && patch.valid; }
};
// Compile/validate off the realtime thread; every failure identifies the offending graph node.
[[nodiscard]] CompileResult compile(const PatchGraph& graph, const CompileOptions& options = {}) noexcept;

inline constexpr std::uint8_t kAllSourceSlots = kUnspecifiedMidiSourceSlot;
static_assert(kMidiSourceSlotCount <= 64U, "sustain snapshot mask covers at most 64 MIDI sources");
enum class EventType : std::uint8_t {
    note_on, note_off, sustain_pedal, all_notes_off, all_sound_off, sustain_pedal_state
};
struct MidiEvent {
    EventType type{EventType::note_on};
    std::uint32_t sampleOffset{}; // offset within this render call, in [0, frameCount)
    NoteId noteId{};              // exact note lifetime token for note_on/note_off
    std::uint8_t channel{};
    std::uint8_t note{};
    float value{};                // note-on velocity [0,1]; pedal states are 0 or 1
    bool performanceSource{};     // keep live performance controls separate from arrangement
    std::uint8_t sourceSlot{kAllSourceSlots}; // note/pedal source; sentinel matches every source
    std::uint64_t sourceMask{};   // pedal snapshot bits 0..63 for sustain_pedal_state
};

// Stateful fixed-polyphony renderer. prepare() is a non-realtime operation; render() does not
// allocate, lock, wait, or call external services. Output is mono float audio.
class Renderer final {
public:
    [[nodiscard]] bool prepare(const CompiledPatch& patch) noexcept;
    // Release held/sustained notes without cutting their envelope tails; reset() is an immediate clear.
    void all_notes_off() noexcept;
    // Channel-scoped MIDI all-notes-off; channels outside [0, 15] are ignored.
    void all_notes_off(std::uint8_t channel) noexcept;
    // Source-scoped channel all-notes-off; kAllSourceSlots matches every MIDI source.
    void all_notes_off(std::uint8_t channel, bool performanceSource,
                       std::uint8_t sourceSlot = kAllSourceSlots) noexcept;
    // Immediately stop matching channel/source voices; kAllSourceSlots matches all slots.
    void all_sound_off(std::uint8_t channel, bool performanceSource,
                       std::uint8_t sourceSlot = kAllSourceSlots) noexcept;
    void reset() noexcept;
    // Events must be sorted by sampleOffset. An invalid event list within the compiled block bound
    // zeroes output and returns false; callers must discard any output when render() fails.
    // frames must not exceed the compile-time block bound. Output is overwritten on success.
    [[nodiscard]] bool render(float* output, std::uint32_t frames,
                              std::span<const MidiEvent> events = {}) noexcept;
    [[nodiscard]] std::uint32_t active_voices() const noexcept;
    [[nodiscard]] bool consume_non_finite_fault() noexcept;
    [[nodiscard]] bool prepared() const noexcept { return prepared_; }

private:
    struct NodeState {
        float phase{};
        float envelope{};
        float releaseStart{};
        float filterIc1{};
        float filterIc2{};
        std::uint32_t segmentElapsed{};
        std::uint32_t segmentFrames{};
        EnvelopeStage envelopeStage{EnvelopeStage::idle};
    };
    struct VoiceState {
        std::array<NodeState, kMaxNodes> node{};
        NoteId noteId{};
        std::uint64_t age{};
        std::uint8_t channel{};
        std::uint8_t sourceSlot{kAllSourceSlots};
        std::uint8_t midiNote{};
        float velocity{};
        bool performanceSource{};
        bool active{};
        bool keyDown{};
        bool sustained{};
    };

    void note_on(const MidiEvent& event) noexcept;
    void note_off(NoteId noteId, std::uint8_t channel, bool performanceSource,
                  std::uint8_t sourceSlot = kAllSourceSlots) noexcept;
    void pedal(std::uint8_t channel, bool down, bool performanceSource,
               std::uint8_t sourceSlot) noexcept;
    void restore_pedal_state(std::uint8_t channel, bool performanceSource,
                             bool unspecifiedDown, std::uint64_t sourceMask) noexcept;
    void begin_release(VoiceState& voice) noexcept;
    void trigger_envelopes(VoiceState& voice) noexcept;
    void release_envelopes(VoiceState& voice) noexcept;
    [[nodiscard]] float render_voice(VoiceState& voice) noexcept;

    CompiledPatch patch_{};
    std::array<VoiceState, kMaxVoices> voices_{};
    std::array<std::array<std::array<bool, kMaxChannels>, kMidiSourceSlotCount + 1U>, 2>
        sustainPedal_{};
    std::uint64_t ageCounter_{};
    float gainNormalization_{1.0F};
    float gainSmoothingCoefficient_{};
    bool nonFiniteFault_{};
    bool prepared_{};
};

} // namespace divisi::modular
