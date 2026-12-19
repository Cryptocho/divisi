#include <divisi/modular.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace divisi::modular {
namespace {

constexpr ParameterSpec kOscillatorSpecs[]{
    {"osc.waveform", "enum", 0.0, 2.0, 1.0},
    {"osc.level", "ratio", 0.0, 2.0, 0.55},
    {"osc.octave", "octave", -4.0, 4.0, 0.0},
    {"osc.detune_cents", "cent", -1200.0, 1200.0, 0.0},
    {"osc.fm_depth_hz", "Hz", 0.0, 20000.0, 0.0},
};
constexpr ParameterSpec kEnvelopeSpecs[]{
    {"env.attack_ms", "ms", 0.0, 10000.0, 5.0},
    {"env.decay_ms", "ms", 0.0, 10000.0, 80.0},
    {"env.sustain", "ratio", 0.0, 1.0, 0.72},
    {"env.release_ms", "ms", 0.0, 10000.0, 180.0},
};
constexpr ParameterSpec kFilterSpecs[]{
    {"filter.cutoff_hz", "Hz", 5.0, 20000.0, 8000.0},
    {"filter.q", "Q", 0.5, 12.0, 0.70710678},
    {"filter.envelope_octaves", "octave", -8.0, 8.0, 2.0},
};
constexpr ParameterSpec kMixerSpecs[]{
    {"mix.input_a", "ratio", 0.0, 2.0, 0.7},
    {"mix.input_b", "ratio", 0.0, 2.0, 0.7},
};
constexpr ParameterSpec kVcaSpecs[]{{"vca.amount", "ratio", 0.0, 1.0, 1.0}};
constexpr ParameterSpec kOutputSpecs[]{{"out.level", "ratio", 0.0, 2.0, 0.7}};

[[nodiscard]] bool valid_kind(NodeKind kind) noexcept {
    switch (kind) {
    case NodeKind::oscillator:
    case NodeKind::envelope:
    case NodeKind::filter:
    case NodeKind::mixer:
    case NodeKind::vca:
    case NodeKind::output:
        return true;
    }
    return false;
}

[[nodiscard]] std::uint8_t input_count(NodeKind kind) noexcept {
    switch (kind) {
    case NodeKind::oscillator: return 1;
    case NodeKind::envelope: return 0;
    case NodeKind::filter:
    case NodeKind::mixer:
    case NodeKind::vca: return 2;
    case NodeKind::output: return 1;
    }
    return 0;
}

[[nodiscard]] std::uint32_t frames_for_ms(float milliseconds, double sampleRate) noexcept {
    if (milliseconds <= 0.0F) return 0;
    const double frames = std::ceil(static_cast<double>(milliseconds) * sampleRate / 1000.0);
    return static_cast<std::uint32_t>(std::clamp(frames, 1.0, 4'000'000.0));
}

[[nodiscard]] std::uint64_t mix_seed(std::uint64_t seed, NoteId note, NodeId node,
                                     std::uint8_t channel) noexcept {
    std::uint64_t value = seed ^ (note + 0x9E3779B97F4A7C15ULL + (seed << 6U) + (seed >> 2U));
    value ^= static_cast<std::uint64_t>(node) * 0xD6E8FEB86659FD93ULL;
    value ^= static_cast<std::uint64_t>(channel) * 0xA0761D6478BD642FULL;
    value += 0x9E3779B97F4A7C15ULL;
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
}

[[nodiscard]] float poly_blep(float phase, float increment) noexcept {
    if (phase < increment) {
        const float t = phase / increment;
        return t + t - t * t - 1.0F;
    }
    if (phase > 1.0F - increment) {
        const float t = (phase - 1.0F) / increment;
        return t * t + t + t + 1.0F;
    }
    return 0.0F;
}

[[nodiscard]] float oscillator_sample(Waveform waveform, float phase, float increment) noexcept {
    constexpr float twoPi = 2.0F * std::numbers::pi_v<float>;
    switch (waveform) {
    case Waveform::sine:
        return std::sin(twoPi * phase);
    case Waveform::bandlimited_saw:
        return (2.0F * phase - 1.0F) - poly_blep(phase, increment);
    case Waveform::bandlimited_square: {
        float value = phase < 0.5F ? 1.0F : -1.0F;
        value += poly_blep(phase, increment);
        float shifted = phase + 0.5F;
        if (shifted >= 1.0F) shifted -= 1.0F;
        value -= poly_blep(shifted, increment);
        return value;
    }
    }
    return 0.0F;
}

template <typename State>
[[nodiscard]] float advance_envelope(State& state, const EnvelopeParameters& parameters,
                                     double sampleRate, bool& nonFiniteFault) noexcept {
    switch (state.envelopeStage) {
    case EnvelopeStage::idle:
        state.envelope = 0.0F;
        break;
    case EnvelopeStage::attack:
        if (state.segmentFrames == 0) {
            state.envelope = 1.0F;
            state.envelopeStage = EnvelopeStage::decay;
            state.segmentElapsed = 0;
            state.segmentFrames = frames_for_ms(parameters.decayMs, sampleRate);
            if (state.segmentFrames == 0) {
                state.envelope = parameters.sustain;
                state.envelopeStage = EnvelopeStage::sustain;
            }
        } else {
            ++state.segmentElapsed;
            state.envelope = std::min(1.0F, static_cast<float>(state.segmentElapsed) /
                                              static_cast<float>(state.segmentFrames));
            if (state.segmentElapsed >= state.segmentFrames) {
                state.envelope = 1.0F;
                state.envelopeStage = EnvelopeStage::decay;
                state.segmentElapsed = 0;
                state.segmentFrames = frames_for_ms(parameters.decayMs, sampleRate);
                if (state.segmentFrames == 0) {
                    state.envelope = parameters.sustain;
                    state.envelopeStage = EnvelopeStage::sustain;
                }
            }
        }
        break;
    case EnvelopeStage::decay:
        if (state.segmentFrames == 0) {
            state.envelope = parameters.sustain;
            state.envelopeStage = EnvelopeStage::sustain;
        } else {
            ++state.segmentElapsed;
            const float progress = std::min(1.0F, static_cast<float>(state.segmentElapsed) /
                                                   static_cast<float>(state.segmentFrames));
            state.envelope = 1.0F + (parameters.sustain - 1.0F) * progress;
            if (state.segmentElapsed >= state.segmentFrames) {
                state.envelope = parameters.sustain;
                state.envelopeStage = EnvelopeStage::sustain;
            }
        }
        break;
    case EnvelopeStage::sustain:
        state.envelope = parameters.sustain;
        break;
    case EnvelopeStage::release:
        if (state.segmentFrames == 0) {
            state.envelope = 0.0F;
            state.envelopeStage = EnvelopeStage::idle;
        } else {
            ++state.segmentElapsed;
            const float progress = std::min(1.0F, static_cast<float>(state.segmentElapsed) /
                                                   static_cast<float>(state.segmentFrames));
            state.envelope = state.releaseStart * (1.0F - progress);
            if (state.segmentElapsed >= state.segmentFrames) {
                state.envelope = 0.0F;
                state.envelopeStage = EnvelopeStage::idle;
            }
        }
        break;
    }
    if (!std::isfinite(state.envelope)) {
        nonFiniteFault = true;
        state.envelope = 0.0F;
        state.envelopeStage = EnvelopeStage::idle;
    }
    return state.envelope;
}

template <typename State>
[[nodiscard]] float safe_filter(float input, float cutoff, float q, double sampleRate,
                                State& state, bool& nonFiniteFault) noexcept {
    constexpr float pi = std::numbers::pi_v<float>;
    const float g = std::tan(pi * cutoff / static_cast<float>(sampleRate));
    const float k = 1.0F / q;
    const float a1 = 1.0F / (1.0F + g * (g + k));
    const float a2 = g * a1;
    const float a3 = g * a2;
    const float v3 = input - state.filterIc2;
    const float v1 = a1 * state.filterIc1 + a2 * v3;
    const float v2 = state.filterIc2 + a2 * state.filterIc1 + a3 * v3;
    state.filterIc1 = 2.0F * v1 - state.filterIc1;
    state.filterIc2 = 2.0F * v2 - state.filterIc2;
    if (!std::isfinite(state.filterIc1) || !std::isfinite(state.filterIc2) || !std::isfinite(v2)) {
        nonFiniteFault = true;
        state.filterIc1 = 0.0F;
        state.filterIc2 = 0.0F;
        return 0.0F;
    }
    constexpr float denormalFloor = 1.0e-20F;
    if (std::abs(state.filterIc1) < denormalFloor) state.filterIc1 = 0.0F;
    if (std::abs(state.filterIc2) < denormalFloor) state.filterIc2 = 0.0F;
    if (std::abs(v2) < denormalFloor) return 0.0F;
    return v2;
}

} // namespace

bool port_descriptor(NodeKind kind, PortDirection direction, std::uint8_t port,
                     PortDescriptor& result) noexcept {
    if (!valid_kind(kind)) return false;
    if (direction == PortDirection::input) {
        switch (kind) {
        case NodeKind::oscillator:
            if (port == 0) { result = {"fm", PortType::audio, false}; return true; }
            return false;
        case NodeKind::envelope:
            return false;
        case NodeKind::filter:
            if (port == 0) { result = {"signal", PortType::audio, true}; return true; }
            if (port == 1) { result = {"cutoff_mod", PortType::control, false}; return true; }
            return false;
        case NodeKind::mixer:
            if (port == 0) { result = {"input_a", PortType::audio, true}; return true; }
            if (port == 1) { result = {"input_b", PortType::audio, true}; return true; }
            return false;
        case NodeKind::vca:
            if (port == 0) { result = {"signal", PortType::audio, true}; return true; }
            if (port == 1) { result = {"gain", PortType::control, true}; return true; }
            return false;
        case NodeKind::output:
            if (port == 0) { result = {"signal", PortType::audio, true}; return true; }
            return false;
        }
    } else if (direction == PortDirection::output) {
        switch (kind) {
        case NodeKind::oscillator:
        case NodeKind::filter:
        case NodeKind::mixer:
        case NodeKind::vca:
            if (port == 0) { result = {"signal", PortType::audio, false}; return true; }
            return false;
        case NodeKind::envelope:
            if (port == 0) { result = {"envelope", PortType::control, false}; return true; }
            return false;
        case NodeKind::output:
            return false;
        }
    }
    return false;
}

PatchNode make_node(NodeId id, NodeKind kind) noexcept {
    PatchNode node{};
    node.id = id;
    node.kind = kind;
    return node;
}

std::span<const ParameterSpec> parameter_specs(NodeKind kind) noexcept {
    switch (kind) {
    case NodeKind::oscillator: return kOscillatorSpecs;
    case NodeKind::envelope: return kEnvelopeSpecs;
    case NodeKind::filter: return kFilterSpecs;
    case NodeKind::mixer: return kMixerSpecs;
    case NodeKind::vca: return kVcaSpecs;
    case NodeKind::output: return kOutputSpecs;
    }
    return {};
}

bool set_parameter(PatchNode& node, std::string_view key, double value) noexcept {
    if (!std::isfinite(value)) return false;
    const auto specs = parameter_specs(node.kind);
    const auto found = std::find_if(specs.begin(), specs.end(), [key](const ParameterSpec& spec) {
        return spec.key == key;
    });
    if (found == specs.end() || value < found->minimum || value > found->maximum) return false;
    if (key == "osc.waveform") {
        if (std::trunc(value) != value) return false;
        node.oscillator.waveform = static_cast<Waveform>(static_cast<std::uint8_t>(value));
    } else if (key == "osc.level") node.oscillator.level = static_cast<float>(value);
    else if (key == "osc.octave") node.oscillator.octave = static_cast<float>(value);
    else if (key == "osc.detune_cents") node.oscillator.detuneCents = static_cast<float>(value);
    else if (key == "osc.fm_depth_hz") node.oscillator.fmDepthHz = static_cast<float>(value);
    else if (key == "env.attack_ms") node.envelope.attackMs = static_cast<float>(value);
    else if (key == "env.decay_ms") node.envelope.decayMs = static_cast<float>(value);
    else if (key == "env.sustain") node.envelope.sustain = static_cast<float>(value);
    else if (key == "env.release_ms") node.envelope.releaseMs = static_cast<float>(value);
    else if (key == "filter.cutoff_hz") node.filter.cutoffHz = static_cast<float>(value);
    else if (key == "filter.q") node.filter.q = static_cast<float>(value);
    else if (key == "filter.envelope_octaves") node.filter.envelopeOctaves = static_cast<float>(value);
    else if (key == "mix.input_a") node.mixer.inputA = static_cast<float>(value);
    else if (key == "mix.input_b") node.mixer.inputB = static_cast<float>(value);
    else if (key == "vca.amount") node.vca.amount = static_cast<float>(value);
    else if (key == "out.level") node.output.level = static_cast<float>(value);
    else return false;
    return true;
}

bool get_parameter(const PatchNode& node, std::string_view key, double& value) noexcept {
    if (key == "osc.waveform" && node.kind == NodeKind::oscillator) value = static_cast<double>(node.oscillator.waveform);
    else if (key == "osc.level" && node.kind == NodeKind::oscillator) value = node.oscillator.level;
    else if (key == "osc.octave" && node.kind == NodeKind::oscillator) value = node.oscillator.octave;
    else if (key == "osc.detune_cents" && node.kind == NodeKind::oscillator) value = node.oscillator.detuneCents;
    else if (key == "osc.fm_depth_hz" && node.kind == NodeKind::oscillator) value = node.oscillator.fmDepthHz;
    else if (key == "env.attack_ms" && node.kind == NodeKind::envelope) value = node.envelope.attackMs;
    else if (key == "env.decay_ms" && node.kind == NodeKind::envelope) value = node.envelope.decayMs;
    else if (key == "env.sustain" && node.kind == NodeKind::envelope) value = node.envelope.sustain;
    else if (key == "env.release_ms" && node.kind == NodeKind::envelope) value = node.envelope.releaseMs;
    else if (key == "filter.cutoff_hz" && node.kind == NodeKind::filter) value = node.filter.cutoffHz;
    else if (key == "filter.q" && node.kind == NodeKind::filter) value = node.filter.q;
    else if (key == "filter.envelope_octaves" && node.kind == NodeKind::filter) value = node.filter.envelopeOctaves;
    else if (key == "mix.input_a" && node.kind == NodeKind::mixer) value = node.mixer.inputA;
    else if (key == "mix.input_b" && node.kind == NodeKind::mixer) value = node.mixer.inputB;
    else if (key == "vca.amount" && node.kind == NodeKind::vca) value = node.vca.amount;
    else if (key == "out.level" && node.kind == NodeKind::output) value = node.output.level;
    else return false;
    return true;
}

bool PatchGraph::add_node(const PatchNode& node) noexcept {
    if (nodeCount >= nodes.size()) return false;
    nodes[nodeCount++] = node;
    return true;
}

bool PatchGraph::connect(Connection connection) noexcept {
    if (connectionCount >= connections.size()) return false;
    connections[connectionCount++] = connection;
    return true;
}

PatchGraph PatchGraph::default_patch() noexcept {
    PatchGraph graph{};
    (void)graph.add_node(make_node(1, NodeKind::oscillator));
    (void)graph.add_node(make_node(2, NodeKind::oscillator));
    (void)graph.add_node(make_node(3, NodeKind::envelope));
    (void)graph.add_node(make_node(4, NodeKind::filter));
    (void)graph.add_node(make_node(5, NodeKind::mixer));
    (void)graph.add_node(make_node(6, NodeKind::vca));
    (void)graph.add_node(make_node(7, NodeKind::output));
    (void)graph.connect({1, 0, 2, 0}); // Oscillator 1 frequency-modulates oscillator 2.
    (void)graph.connect({1, 0, 5, 0});
    (void)graph.connect({2, 0, 5, 1});
    (void)graph.connect({5, 0, 4, 0});
    (void)graph.connect({3, 0, 4, 1}); // Envelope opens the filter in octaves.
    (void)graph.connect({4, 0, 6, 0});
    (void)graph.connect({3, 0, 6, 1}); // The same envelope controls note amplitude.
    (void)graph.connect({6, 0, 7, 0});
    graph.nodes[1].oscillator.fmDepthHz = 120.0F;
    return graph;
}

CompileResult compile(const PatchGraph& graph, const CompileOptions& options) noexcept {
    CompileResult result{};
    const auto fail = [&result](DiagnosticCode code, NodeId node, NodeId related,
                                std::string_view message) noexcept {
        result.diagnostic = {code, node, related, message};
    };
    if (!std::isfinite(options.sampleRate) || options.sampleRate < 8000.0 ||
        options.sampleRate > 384000.0 || options.maxBlockFrames == 0 ||
        options.maxBlockFrames > kMaxBlockFrames || options.maxVoices == 0 ||
        options.maxVoices > kMaxVoices) {
        fail(DiagnosticCode::invalid_options, 0, 0, "invalid sample rate, block bound, or polyphony");
        return result;
    }
    if (graph.nodeCount > kMaxNodes || graph.connectionCount > kMaxConnections) {
        fail(DiagnosticCode::unsafe_graph_size, 0, 0, "graph exceeds fixed compile capacity");
        return result;
    }
    if (graph.nodeCount == 0) {
        fail(DiagnosticCode::empty_graph, 0, 0, "graph has no nodes");
        return result;
    }

    auto& patch = result.patch;
    patch.nodeCount = graph.nodeCount;
    patch.sampleRate = options.sampleRate;
    patch.maxBlockFrames = options.maxBlockFrames;
    patch.maxVoices = options.maxVoices;
    patch.seed = options.seed;
    for (auto& sources : patch.inputSources) sources.fill(-1);

    std::uint8_t outputCount = 0;
    for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
        const PatchNode& node = graph.nodes[i];
        if (node.id == 0) {
            fail(DiagnosticCode::invalid_node_id, node.id, 0, "node ID zero is reserved");
            return result;
        }
        if (!valid_kind(node.kind)) {
            fail(DiagnosticCode::invalid_node_kind, node.id, 0, "unknown node kind");
            return result;
        }
        for (std::uint8_t j = 0; j < i; ++j) {
            if (graph.nodes[j].id == node.id) {
                fail(DiagnosticCode::duplicate_node_id, node.id, graph.nodes[j].id, "node IDs must be unique");
                return result;
            }
        }
        for (const ParameterSpec& spec : parameter_specs(node.kind)) {
            double value = 0.0;
            if (!get_parameter(node, spec.key, value) || !std::isfinite(value) ||
                value < spec.minimum || value > spec.maximum ||
                (spec.key == "osc.waveform" && std::trunc(value) != value)) {
                fail(DiagnosticCode::invalid_parameter, node.id, 0, "node parameter is non-finite or outside its declared range");
                return result;
            }
        }
        patch.nodes[i] = node;
        if (node.kind == NodeKind::output) {
            if (outputCount != 0) {
                fail(DiagnosticCode::multiple_outputs, node.id, patch.nodes[patch.outputIndex].id,
                     "graph must have exactly one output node");
                return result;
            }
            outputCount = 1;
            patch.outputIndex = i;
        }
    }
    if (outputCount == 0) {
        fail(DiagnosticCode::missing_output, 0, 0, "graph has no output node");
        return result;
    }

    std::array<std::array<bool, kMaxNodes>, kMaxNodes> adjacency{};
    std::array<std::uint8_t, kMaxNodes> indegree{};
    for (std::uint8_t e = 0; e < graph.connectionCount; ++e) {
        const Connection& connection = graph.connections[e];
        std::uint8_t sourceIndex = graph.nodeCount;
        std::uint8_t destinationIndex = graph.nodeCount;
        for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
            if (graph.nodes[i].id == connection.source) sourceIndex = i;
            if (graph.nodes[i].id == connection.destination) destinationIndex = i;
        }
        if (sourceIndex == graph.nodeCount) {
            fail(DiagnosticCode::missing_node, connection.source, connection.destination,
                 "connection source node does not exist");
            return result;
        }
        if (destinationIndex == graph.nodeCount) {
            fail(DiagnosticCode::missing_node, connection.destination, connection.source,
                 "connection destination node does not exist");
            return result;
        }
        PortDescriptor sourcePort{};
        if (!port_descriptor(graph.nodes[sourceIndex].kind, PortDirection::output,
                             connection.sourcePort, sourcePort)) {
            fail(DiagnosticCode::invalid_port, connection.source, connection.destination,
                 "source output port does not exist");
            return result;
        }
        PortDescriptor destinationPort{};
        if (!port_descriptor(graph.nodes[destinationIndex].kind, PortDirection::input,
                             connection.destinationPort, destinationPort)) {
            fail(DiagnosticCode::invalid_port, connection.destination, connection.source,
                 "destination input port does not exist");
            return result;
        }
        if (sourcePort.type != destinationPort.type) {
            fail(DiagnosticCode::port_type_mismatch, connection.destination, connection.source,
                 "connection port types do not match");
            return result;
        }
        if (patch.inputSources[destinationIndex][connection.destinationPort] >= 0) {
            fail(DiagnosticCode::duplicate_input, connection.destination, connection.source,
                 "input port has multiple sources");
            return result;
        }
        patch.inputSources[destinationIndex][connection.destinationPort] = static_cast<std::int8_t>(sourceIndex);
        if (!adjacency[sourceIndex][destinationIndex]) {
            adjacency[sourceIndex][destinationIndex] = true;
            ++indegree[destinationIndex];
        }
    }

    for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
        for (std::uint8_t port = 0; port < input_count(graph.nodes[i].kind); ++port) {
            PortDescriptor descriptor{};
            if (port_descriptor(graph.nodes[i].kind, PortDirection::input, port, descriptor) &&
                descriptor.required && patch.inputSources[i][port] < 0) {
                fail(DiagnosticCode::missing_required_input, graph.nodes[i].id, 0,
                     "required input port is not connected");
                return result;
            }
        }
    }

    std::array<bool, kMaxNodes> reachesOutput{};
    reachesOutput[patch.outputIndex] = true;
    for (std::uint8_t pass = 0; pass < graph.nodeCount; ++pass) {
        bool changed = false;
        for (std::uint8_t source = 0; source < graph.nodeCount; ++source) {
            for (std::uint8_t destination = 0; destination < graph.nodeCount; ++destination) {
                if (adjacency[source][destination] && reachesOutput[destination] && !reachesOutput[source]) {
                    reachesOutput[source] = true;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
        if (!reachesOutput[i]) {
            fail(DiagnosticCode::disconnected_node, graph.nodes[i].id, 0,
                 "node has no route to the graph output");
            return result;
        }
    }
    std::array<std::uint8_t, kMaxNodes> pendingDegree = indegree;
    std::array<std::uint8_t, kMaxNodes> queue{};
    std::uint8_t head = 0;
    std::uint8_t tail = 0;
    for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
        if (pendingDegree[i] == 0) queue[tail++] = i;
    }
    std::uint8_t orderCount = 0;
    while (head < tail) {
        const std::uint8_t source = queue[head++];
        patch.topologicalOrder[orderCount++] = source;
        for (std::uint8_t destination = 0; destination < graph.nodeCount; ++destination) {
            if (adjacency[source][destination] && --pendingDegree[destination] == 0) queue[tail++] = destination;
        }
    }
    if (orderCount != graph.nodeCount) {
        for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
            if (pendingDegree[i] != 0) {
                fail(DiagnosticCode::cycle, graph.nodes[i].id, 0, "feedback cycles are not supported");
                return result;
            }
        }
        fail(DiagnosticCode::cycle, graph.nodes[0].id, 0, "feedback cycles are not supported");
        return result;
    }
    patch.valid = true;
    return result;
}

bool Renderer::prepare(const CompiledPatch& patch) noexcept {
    if (!patch.valid || patch.nodeCount == 0 || patch.nodeCount > kMaxNodes ||
        patch.maxVoices == 0 || patch.maxVoices > kMaxVoices ||
        patch.maxBlockFrames == 0 || patch.maxBlockFrames > kMaxBlockFrames ||
        !std::isfinite(patch.sampleRate) || patch.sampleRate < 8000.0 || patch.sampleRate > 384000.0) {
        prepared_ = false;
        return false;
    }
    PatchGraph graph{};
    for (std::uint8_t i = 0; i < patch.nodeCount; ++i) {
        if (!graph.add_node(patch.nodes[i])) {
            prepared_ = false;
            return false;
        }
    }
    for (std::uint8_t destination = 0; destination < patch.nodeCount; ++destination) {
        for (std::uint8_t port = 0; port < 2; ++port) {
            const std::int8_t source = patch.inputSources[destination][port];
            if (source == -1) continue;
            if (source < 0 || source >= patch.nodeCount ||
                !graph.connect({patch.nodes[static_cast<std::uint8_t>(source)].id, 0,
                                patch.nodes[destination].id, port})) {
                prepared_ = false;
                return false;
            }
        }
    }
    const CompileResult validated = compile(
        graph, {patch.sampleRate, patch.maxBlockFrames, patch.maxVoices, patch.seed});
    if (!validated) {
        prepared_ = false;
        return false;
    }
    patch_ = validated.patch;
    gainSmoothingCoefficient_ = static_cast<float>(
        std::exp(-1.0 / (0.01 * patch_.sampleRate)));
    prepared_ = true;
    reset();
    return true;
}

void Renderer::reset() noexcept {
    voices_ = {};
    sustainPedal_ = {};
    ageCounter_ = 0;
    gainNormalization_ = 1.0F;
    nonFiniteFault_ = false;
}
void Renderer::all_notes_off() noexcept {
    sustainPedal_ = {};
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        if (voices_[i].active) begin_release(voices_[i]);
    }
}
void Renderer::all_notes_off(std::uint8_t channel) noexcept {
    if (channel >= kMaxChannels) return;
    for (auto& source : sustainPedal_)
        for (auto& slot : source) slot[channel] = false;
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        if (voices_[i].active && voices_[i].channel == channel) begin_release(voices_[i]);
    }
}
void Renderer::all_notes_off(std::uint8_t channel, bool performanceSource,
                             std::uint8_t sourceSlot) noexcept {
    if (channel >= kMaxChannels ||
        (sourceSlot != kAllSourceSlots && sourceSlot >= kMidiSourceSlotCount)) return;
    const std::size_t source = performanceSource ? 1U : 0U;
    if (sourceSlot == kAllSourceSlots) {
        for (auto& slot : sustainPedal_[source]) slot[channel] = false;
    } else {
        sustainPedal_[source][sourceSlot][channel] = false;
    }
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        VoiceState& voice = voices_[i];
        if (voice.active && voice.channel == channel &&
            voice.performanceSource == performanceSource &&
            (sourceSlot == kAllSourceSlots || voice.sourceSlot == sourceSlot))
            begin_release(voice);
    }
}
void Renderer::all_sound_off(std::uint8_t channel, bool performanceSource,
                             std::uint8_t sourceSlot) noexcept {
    if (channel >= kMaxChannels ||
        (sourceSlot != kAllSourceSlots && sourceSlot >= kMidiSourceSlotCount)) return;
    auto& sourcePedals = sustainPedal_[performanceSource ? 1U : 0U];
    if (sourceSlot == kAllSourceSlots) {
        for (auto& slot : sourcePedals) slot[channel] = false;
    } else {
        sourcePedals[sourceSlot][channel] = false;
    }
    for (VoiceState& voice : voices_) {
        if (voice.active && voice.channel == channel &&
            voice.performanceSource == performanceSource &&
            (sourceSlot == kAllSourceSlots || voice.sourceSlot == sourceSlot))
            voice = {};
    }
}
bool Renderer::consume_non_finite_fault() noexcept {
    const bool fault = nonFiniteFault_;
    nonFiniteFault_ = false;
    return fault;
}

std::uint32_t Renderer::active_voices() const noexcept {
    std::uint32_t count = 0;
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) count += voices_[i].active ? 1U : 0U;
    return count;
}

void Renderer::trigger_envelopes(VoiceState& voice) noexcept {
    for (std::uint8_t i = 0; i < patch_.nodeCount; ++i) {
        if (patch_.nodes[i].kind != NodeKind::envelope) continue;
        NodeState& state = voice.node[i];
        state = {};
        state.envelopeStage = EnvelopeStage::attack;
        state.segmentFrames = frames_for_ms(patch_.nodes[i].envelope.attackMs, patch_.sampleRate);
        if (state.segmentFrames == 0) {
            state.envelope = 1.0F;
            state.envelopeStage = EnvelopeStage::decay;
            state.segmentFrames = frames_for_ms(patch_.nodes[i].envelope.decayMs, patch_.sampleRate);
            if (state.segmentFrames == 0) {
                state.envelope = patch_.nodes[i].envelope.sustain;
                state.envelopeStage = EnvelopeStage::sustain;
            }
        }
    }
}

void Renderer::release_envelopes(VoiceState& voice) noexcept {
    bool hasEnvelope = false;
    for (std::uint8_t i = 0; i < patch_.nodeCount; ++i) {
        if (patch_.nodes[i].kind != NodeKind::envelope) continue;
        hasEnvelope = true;
        NodeState& state = voice.node[i];
        state.releaseStart = state.envelope;
        state.segmentElapsed = 0;
        state.segmentFrames = frames_for_ms(patch_.nodes[i].envelope.releaseMs, patch_.sampleRate);
        if (state.segmentFrames == 0 || state.envelope <= 0.0F) {
            state.envelope = 0.0F;
            state.envelopeStage = EnvelopeStage::idle;
        } else {
            state.envelopeStage = EnvelopeStage::release;
        }
    }
    if (!hasEnvelope) voice.active = false;
}

void Renderer::begin_release(VoiceState& voice) noexcept {
    const bool shouldRelease = voice.keyDown || voice.sustained;
    voice.keyDown = false;
    voice.sustained = false;
    if (shouldRelease) release_envelopes(voice);
}

void Renderer::note_on(const MidiEvent& event) noexcept {
    if (event.value == 0.0F) {
        note_off(event.noteId, event.channel, event.performanceSource, event.sourceSlot);
        return;
    }
    VoiceState* selected = nullptr;
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        if (voices_[i].active && voices_[i].noteId == event.noteId &&
            voices_[i].channel == event.channel &&
            voices_[i].performanceSource == event.performanceSource &&
            voices_[i].sourceSlot == event.sourceSlot) {
            selected = &voices_[i];
            break;
        }
        if (!voices_[i].active && selected == nullptr) selected = &voices_[i];
    }
    if (selected == nullptr) {
        selected = &voices_[0];
        for (std::uint8_t i = 1; i < patch_.maxVoices; ++i) {
            if (voices_[i].age < selected->age) selected = &voices_[i];
        }
    }
    *selected = {};
    selected->noteId = event.noteId;
    selected->channel = event.channel;
    selected->sourceSlot = event.sourceSlot;
    selected->midiNote = event.note;
    selected->velocity = event.value;
    selected->performanceSource = event.performanceSource;
    selected->active = true;
    selected->keyDown = true;
    if (ageCounter_ == std::numeric_limits<std::uint64_t>::max()) {
        ageCounter_ = 0;
        for (VoiceState& voice : voices_) voice.age = 0;
    }
    selected->age = ++ageCounter_;
    for (std::uint8_t i = 0; i < patch_.nodeCount; ++i) {
        if (patch_.nodes[i].kind == NodeKind::oscillator) {
            const std::uint64_t bits = mix_seed(patch_.seed, event.noteId, patch_.nodes[i].id, event.channel);
            selected->node[i].phase = static_cast<float>(bits & 0xFFFFFFU) / 16777216.0F;
        }
    }
    trigger_envelopes(*selected);
}

void Renderer::note_off(NoteId noteId, std::uint8_t channel, bool performanceSource,
                         std::uint8_t sourceSlot) noexcept {
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        VoiceState& voice = voices_[i];
        if (!voice.active || !voice.keyDown || voice.noteId != noteId ||
            voice.channel != channel || voice.performanceSource != performanceSource ||
            (sourceSlot != kAllSourceSlots && voice.sourceSlot != sourceSlot)) continue;
        if (sustainPedal_[performanceSource ? 1U : 0U]
                         [midiSourceIndex(voice.sourceSlot)][channel]) {
            voice.keyDown = false;
            voice.sustained = true;
        } else {
            begin_release(voice);
        }
        return;
    }
}

void Renderer::pedal(std::uint8_t channel, bool down, bool performanceSource,
                     std::uint8_t sourceSlot) noexcept {
    const std::size_t source = performanceSource ? 1U : 0U;
    bool changed = false;
    if (sourceSlot == kAllSourceSlots) {
        for (auto& slot : sustainPedal_[source]) {
            changed = changed || slot[channel] != down;
            slot[channel] = down;
        }
    } else {
        bool& pedalDown = sustainPedal_[source][sourceSlot][channel];
        changed = pedalDown != down;
        pedalDown = down;
    }
    if (!changed) return;
    if (down) return;
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        VoiceState& voice = voices_[i];
        if (voice.active && voice.channel == channel &&
            voice.performanceSource == performanceSource &&
            (sourceSlot == kAllSourceSlots || voice.sourceSlot == sourceSlot) &&
            voice.sustained && !voice.keyDown) begin_release(voice);
    }
}

void Renderer::restore_pedal_state(std::uint8_t channel, bool performanceSource,
                                   bool unspecifiedDown, std::uint64_t sourceMask) noexcept {
    if (channel >= kMaxChannels) return;
    const std::size_t source = performanceSource ? 1U : 0U;
    bool changed = false;
    for (std::uint8_t slot = 0; slot < kMidiSourceSlotCount; ++slot) {
        const bool down = (sourceMask & (std::uint64_t{1} << slot)) != 0;
        bool& pedalDown = sustainPedal_[source][slot][channel];
        changed = changed || pedalDown != down;
        pedalDown = down;
    }
    bool& unspecifiedPedalDown = sustainPedal_[source][kMidiSourceSlotCount][channel];
    changed = changed || unspecifiedPedalDown != unspecifiedDown;
    unspecifiedPedalDown = unspecifiedDown;
    if (!changed) return;
    for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
        VoiceState& voice = voices_[i];
        if (voice.active && voice.channel == channel &&
            voice.performanceSource == performanceSource &&
            !sustainPedal_[source][midiSourceIndex(voice.sourceSlot)][channel] &&
            voice.sustained && !voice.keyDown) begin_release(voice);
    }
}

float Renderer::render_voice(VoiceState& voice) noexcept {
    std::array<float, kMaxNodes> audio{};
    std::array<float, kMaxNodes> control{};
    for (std::uint8_t position = 0; position < patch_.nodeCount; ++position) {
        const std::uint8_t i = patch_.topologicalOrder[position];
        const PatchNode& node = patch_.nodes[i];
        NodeState& state = voice.node[i];
        const auto source_audio = [&audio, this, i](std::uint8_t port) noexcept {
            const std::int8_t source = patch_.inputSources[i][port];
            return source < 0 ? 0.0F : audio[static_cast<std::uint8_t>(source)];
        };
        const auto source_control = [&control, this, i](std::uint8_t port) noexcept {
            const std::int8_t source = patch_.inputSources[i][port];
            return source < 0 ? 0.0F : control[static_cast<std::uint8_t>(source)];
        };
        switch (node.kind) {
        case NodeKind::oscillator: {
            const double semitones = static_cast<double>(static_cast<int>(voice.midiNote) - 69) +
                static_cast<double>(node.oscillator.octave) * 12.0 +
                static_cast<double>(node.oscillator.detuneCents) / 100.0;
            const double base = 440.0 * std::exp2(semitones / 12.0);
            const float modulation = source_audio(0);
            const float maximum = static_cast<float>(patch_.sampleRate * 0.45);
            const float frequency = std::clamp(static_cast<float>(base) + modulation * node.oscillator.fmDepthHz,
                                               0.1F, maximum);
            const float increment = frequency / static_cast<float>(patch_.sampleRate);
            const float sample = oscillator_sample(node.oscillator.waveform, state.phase, increment);
            state.phase += increment;
            if (state.phase >= 1.0F) state.phase -= 1.0F;
            audio[i] = sample * node.oscillator.level * voice.velocity;
            break;
        }
        case NodeKind::envelope:
            control[i] = voice.keyDown || voice.sustained ||
                         state.envelopeStage == EnvelopeStage::release ||
                         state.envelopeStage == EnvelopeStage::attack ||
                         state.envelopeStage == EnvelopeStage::decay
                ? advance_envelope(state, node.envelope, patch_.sampleRate, nonFiniteFault_)
                : state.envelope;
            break;
        case NodeKind::filter: {
            const float envelope = source_control(1);
            const float modulated = node.filter.cutoffHz * std::exp2(envelope * node.filter.envelopeOctaves);
            const float maximum = static_cast<float>(patch_.sampleRate * 0.45);
            const bool finiteCutoff = std::isfinite(modulated);
            if (!finiteCutoff) nonFiniteFault_ = true;
            const float cutoff = std::clamp(finiteCutoff ? modulated : node.filter.cutoffHz,
                                            5.0F, maximum);
            audio[i] = safe_filter(source_audio(0), cutoff, node.filter.q, patch_.sampleRate,
                                   state, nonFiniteFault_);
            break;
        }
        case NodeKind::mixer:
            audio[i] = source_audio(0) * node.mixer.inputA + source_audio(1) * node.mixer.inputB;
            break;
        case NodeKind::vca: {
            const float gain = std::clamp(1.0F - node.vca.amount + node.vca.amount * source_control(1), 0.0F, 1.0F);
            audio[i] = source_audio(0) * gain;
            break;
        }
        case NodeKind::output:
            audio[i] = source_audio(0) * node.output.level;
            break;
        }
        if (!std::isfinite(audio[i])) {
            nonFiniteFault_ = true;
            audio[i] = 0.0F;
        }
        if (!std::isfinite(control[i])) {
            nonFiniteFault_ = true;
            control[i] = 0.0F;
        }
    }
    bool envelopeActive = false;
    bool hasEnvelope = false;
    for (std::uint8_t i = 0; i < patch_.nodeCount; ++i) {
        if (patch_.nodes[i].kind != NodeKind::envelope) continue;
        hasEnvelope = true;
        const EnvelopeStage stage = voice.node[i].envelopeStage;
        envelopeActive |= stage != EnvelopeStage::idle;
    }
    if (!voice.keyDown && !voice.sustained && hasEnvelope && !envelopeActive) voice.active = false;
    return audio[patch_.outputIndex];
}

bool Renderer::render(float* output, std::uint32_t frames, std::span<const MidiEvent> events) noexcept {
    if (output == nullptr && frames != 0) return false;
    if (frames > kMaxBlockFrames) return false;
    if (!prepared_) {
        if (output != nullptr) std::fill_n(output, frames, 0.0F);
        return false;
    }
    if (frames > patch_.maxBlockFrames || events.size() > kMaxEventsPerBlock ||
        (frames == 0 && !events.empty())) {
        if (output != nullptr) std::fill_n(output, frames, 0.0F);
        return false;
    }
    bool eventsValid = true;
    std::uint32_t previousOffset = 0;
    bool first = true;
    for (const MidiEvent& event : events) {
        if (event.sampleOffset >= frames || (!first && event.sampleOffset < previousOffset) ||
            event.channel >= kMaxChannels ||
            (event.sourceSlot != kAllSourceSlots &&
             event.sourceSlot >= kMidiSourceSlotCount)) {
            eventsValid = false;
            break;
        }
        if ((event.type == EventType::note_on || event.type == EventType::note_off) &&
            (event.noteId == 0 || event.note > 127)) eventsValid = false;
        if (event.type == EventType::note_on &&
            (!std::isfinite(event.value) || event.value < 0.0F || event.value > 1.0F))
            eventsValid = false;
        if (event.type == EventType::sustain_pedal && event.value != 0.0F && event.value != 1.0F)
            eventsValid = false;
        if (event.type == EventType::sustain_pedal_state &&
            (event.value != 0.0F && event.value != 1.0F))
            eventsValid = false;
        if (event.type == EventType::all_notes_off && event.value != 0.0F)
            eventsValid = false;
        if (event.type == EventType::all_sound_off && event.value != 0.0F)
            eventsValid = false;
        if (event.type != EventType::note_on && event.type != EventType::note_off &&
            event.type != EventType::sustain_pedal && event.type != EventType::all_notes_off &&
            event.type != EventType::all_sound_off &&
            event.type != EventType::sustain_pedal_state)
            eventsValid = false;
        if (event.type == EventType::sustain_pedal_state &&
            event.sourceSlot != kAllSourceSlots) eventsValid = false;
        if (!eventsValid) break;
        first = false;
        previousOffset = event.sampleOffset;
    }
    if (!eventsValid) {
        if (output != nullptr) std::fill_n(output, frames, 0.0F);
        return false;
    }
    std::size_t eventIndex = 0;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        while (eventIndex < events.size() && events[eventIndex].sampleOffset == frame) {
            const MidiEvent& event = events[eventIndex++];
            switch (event.type) {
            case EventType::note_on: note_on(event); break;
            case EventType::note_off:
                note_off(event.noteId, event.channel, event.performanceSource, event.sourceSlot);
                break;
            case EventType::sustain_pedal:
                pedal(event.channel, event.value != 0.0F, event.performanceSource,
                      event.sourceSlot);
                break;
            case EventType::sustain_pedal_state:
                restore_pedal_state(event.channel, event.performanceSource,
                                    event.value != 0.0F, event.sourceMask);
                break;
            case EventType::all_notes_off:
                all_notes_off(event.channel, event.performanceSource, event.sourceSlot);
                break;
            case EventType::all_sound_off:
                all_sound_off(event.channel, event.performanceSource, event.sourceSlot);
                break;
            }
        }
        float sum = 0.0F;
        std::uint32_t activeCount = 0;
        for (std::uint8_t i = 0; i < patch_.maxVoices; ++i) {
            if (!voices_[i].active) continue;
            sum += render_voice(voices_[i]);
            if (voices_[i].active) ++activeCount;
        }
        const float targetNormalization =
            activeCount > 1 ? 1.0F / std::sqrt(static_cast<float>(activeCount)) : 1.0F;
        gainNormalization_ +=
            (targetNormalization - gainNormalization_) * (1.0F - gainSmoothingCoefficient_);
        const float sample = sum * gainNormalization_;
        if (!std::isfinite(sample)) {
            nonFiniteFault_ = true;
            output[frame] = 0.0F;
        } else {
            output[frame] = sample;
        }
    }
    return true;
}

} // namespace divisi::modular
