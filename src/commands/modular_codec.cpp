#include <divisi/modular_codec.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace divisi {
namespace {
using Json = nlohmann::json;

struct CodecFailure final : std::runtime_error {
    std::string path;
    std::string code;
    CodecFailure(std::string p, std::string c, const std::string& message)
        : std::runtime_error(message), path(std::move(p)), code(std::move(c)) {}
};

[[noreturn]] void fail(std::string path, std::string code, const std::string& message) {
    throw CodecFailure(std::move(path), std::move(code), message);
}

void requireObject(const Json& value, std::string_view path) {
    if (!value.is_object()) fail(std::string(path), "invalid_type", "expected object");
}

void requireArray(const Json& value, std::string_view path) {
    if (!value.is_array()) fail(std::string(path), "invalid_type", "expected array");
}

void rejectUnknown(const Json& value, std::initializer_list<std::string_view> allowed,
                   std::string_view path) {
    requireObject(value, path);
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end())
            fail(std::string(path) + "." + it.key(), "unexpected_field", "unexpected patch field");
    }
}

const Json& required(const Json& value, std::string_view key, std::string_view path) {
    requireObject(value, path);
    const auto found = value.find(std::string(key));
    if (found == value.end()) fail(std::string(path) + "." + std::string(key), "missing_field", "required patch field is missing");
    return *found;
}

std::uint64_t unsignedInteger(const Json& value, std::uint64_t maximum,
                              std::string_view path) {
    if (!value.is_number_integer() && !value.is_number_unsigned())
        fail(std::string(path), "invalid_type", "expected a non-negative integer");
    std::uint64_t result = 0;
    if (value.is_number_unsigned()) result = value.get<std::uint64_t>();
    else {
        const auto signedValue = value.get<std::int64_t>();
        if (signedValue < 0) fail(std::string(path), "out_of_range", "integer must be non-negative");
        result = static_cast<std::uint64_t>(signedValue);
    }
    if (result > maximum) fail(std::string(path), "out_of_range", "integer exceeds the supported bound");
    return result;
}

double finiteNumber(const Json& value, std::string_view path) {
    if (!value.is_number()) fail(std::string(path), "invalid_type", "expected a finite number");
    const double result = value.get<double>();
    if (!std::isfinite(result)) fail(std::string(path), "invalid_value", "number must be finite");
    return result;
}

modular::NodeKind nodeKind(const Json& value, std::string_view path) {
    if (!value.is_string()) fail(std::string(path), "invalid_type", "node kind must be a string");
    const auto name = value.get<std::string>();
    if (name == "oscillator") return modular::NodeKind::oscillator;
    if (name == "envelope") return modular::NodeKind::envelope;
    if (name == "filter") return modular::NodeKind::filter;
    if (name == "mixer") return modular::NodeKind::mixer;
    if (name == "vca") return modular::NodeKind::vca;
    if (name == "output") return modular::NodeKind::output;
    fail(std::string(path), "invalid_value", "unsupported modular node kind");
}

std::string_view kindName(modular::NodeKind kind) noexcept {
    switch (kind) {
    case modular::NodeKind::oscillator: return "oscillator";
    case modular::NodeKind::envelope: return "envelope";
    case modular::NodeKind::filter: return "filter";
    case modular::NodeKind::mixer: return "mixer";
    case modular::NodeKind::vca: return "vca";
    case modular::NodeKind::output: return "output";
    }
    return {};
}

void validateGraph(const modular::PatchGraph& graph) {
    const auto compiled = modular::compile(graph);
    if (!compiled) {
        std::string message = "invalid modular graph";
        if (!compiled.diagnostic.message.empty()) message += ": " + std::string(compiled.diagnostic.message);
        throw std::invalid_argument(message);
    }
}

} // namespace

ModularPatchDecodeResult parseModularPatch(const nlohmann::json& value) {
    ModularPatchDecodeResult result;
    try {
        rejectUnknown(value, {"version", "nodes", "connections"}, "patch");
        const auto version = unsignedInteger(required(value, "version", "patch"),
                                             std::numeric_limits<std::uint32_t>::max(), "patch.version");
        if (version != 1) fail("patch.version", "unsupported_version", "only modular patch version 1 is supported");

        const Json& nodes = required(value, "nodes", "patch");
        requireArray(nodes, "patch.nodes");
        if (nodes.size() > modular::kMaxNodes)
            fail("patch.nodes", "out_of_range", "node count exceeds the fixed patch capacity");
        const Json& connections = required(value, "connections", "patch");
        requireArray(connections, "patch.connections");
        if (connections.size() > modular::kMaxConnections)
            fail("patch.connections", "out_of_range", "connection count exceeds the fixed patch capacity");

        modular::PatchGraph graph{};
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const std::string path = "patch.nodes[" + std::to_string(i) + "]";
            const auto& nodeValue = nodes[i];
            rejectUnknown(nodeValue, {"id", "kind", "parameters"}, path);
            const auto rawId = unsignedInteger(required(nodeValue, "id", path),
                                               std::numeric_limits<modular::NodeId>::max(), path + ".id");
            if (rawId == 0) fail(path + ".id", "invalid_value", "node IDs must be positive integers");
            const auto kind = nodeKind(required(nodeValue, "kind", path), path + ".kind");
            auto node = modular::make_node(static_cast<modular::NodeId>(rawId), kind);
            const auto& parameters = required(nodeValue, "parameters", path);
            requireObject(parameters, path + ".parameters");
            const auto specs = modular::parameter_specs(kind);
            if (parameters.size() != specs.size())
                fail(path + ".parameters", "invalid_parameters", "all and only catalog parameters are required");
            for (const auto& spec : specs) {
                const std::string parameterPath = path + ".parameters." + std::string(spec.key);
                const auto found = parameters.find(std::string(spec.key));
                if (found == parameters.end())
                    fail(parameterPath, "missing_field", "required node parameter is missing");
                if (!modular::set_parameter(node, spec.key, finiteNumber(*found, parameterPath)))
                    fail(parameterPath, "out_of_range", "node parameter is outside its catalog domain");
            }
            if (!graph.add_node(node))
                fail(path, "out_of_range", "node count exceeds the fixed patch capacity");
        }

        for (std::size_t i = 0; i < connections.size(); ++i) {
            const std::string path = "patch.connections[" + std::to_string(i) + "]";
            const auto& connection = connections[i];
            rejectUnknown(connection, {"source", "source_port", "destination", "destination_port"}, path);
            const auto source = unsignedInteger(required(connection, "source", path),
                                                std::numeric_limits<modular::NodeId>::max(), path + ".source");
            const auto sourcePort = unsignedInteger(required(connection, "source_port", path),
                                                    std::numeric_limits<std::uint8_t>::max(), path + ".source_port");
            const auto destination = unsignedInteger(required(connection, "destination", path),
                                                     std::numeric_limits<modular::NodeId>::max(), path + ".destination");
            const auto destinationPort = unsignedInteger(required(connection, "destination_port", path),
                                                         std::numeric_limits<std::uint8_t>::max(), path + ".destination_port");
            if (source == 0 || destination == 0)
                fail(path, "invalid_value", "connection node IDs must be positive integers");
            if (!graph.connect({static_cast<modular::NodeId>(source), static_cast<std::uint8_t>(sourcePort),
                                static_cast<modular::NodeId>(destination), static_cast<std::uint8_t>(destinationPort)}))
                fail(path, "out_of_range", "connection count exceeds the fixed patch capacity");
        }
        const auto compiled = modular::compile(graph);
        if (!compiled) {
            std::string message = "modular graph failed structural validation";
            if (!compiled.diagnostic.message.empty()) message += ": " + std::string(compiled.diagnostic.message);
            fail("patch", "invalid_graph", message);
        }
        result.graph = std::move(graph);
    } catch (const CodecFailure& error) {
        result.issues.push_back({error.path, error.code, error.what()});
    } catch (const std::exception& error) {
        result.issues.push_back({"patch", "invalid_patch", error.what()});
    }
    return result;
}

nlohmann::json modularPatchToJson(const modular::PatchGraph& graph) {
    validateGraph(graph);
    std::vector<const modular::PatchNode*> orderedNodes;
    orderedNodes.reserve(graph.nodeCount);
    for (std::size_t i = 0; i < graph.nodeCount; ++i) orderedNodes.push_back(&graph.nodes[i]);
    std::sort(orderedNodes.begin(), orderedNodes.end(), [](const auto* left, const auto* right) {
        return left->id < right->id;
    });

    Json nodes = Json::array();
    for (const auto* node : orderedNodes) {
        Json parameters = Json::object();
        for (const auto& spec : modular::parameter_specs(node->kind)) {
            double value = 0.0;
            if (!modular::get_parameter(*node, spec.key, value) || !std::isfinite(value))
                throw std::invalid_argument("modular node parameter cannot be serialized");
            parameters[std::string(spec.key)] = value;
        }
        nodes.push_back({{"id", node->id}, {"kind", std::string(kindName(node->kind))},
                         {"parameters", std::move(parameters)}});
    }

    std::vector<modular::Connection> orderedConnections;
    orderedConnections.reserve(graph.connectionCount);
    for (std::size_t i = 0; i < graph.connectionCount; ++i)
        orderedConnections.push_back(graph.connections[i]);
    std::sort(orderedConnections.begin(), orderedConnections.end(), [](const auto& left, const auto& right) {
        return std::tie(left.source, left.sourcePort, left.destination, left.destinationPort) <
               std::tie(right.source, right.sourcePort, right.destination, right.destinationPort);
    });
    Json connections = Json::array();
    for (const auto& connection : orderedConnections) {
        connections.push_back({{"source", connection.source}, {"source_port", connection.sourcePort},
                               {"destination", connection.destination},
                               {"destination_port", connection.destinationPort}});
    }
    return {{"version", 1}, {"nodes", std::move(nodes)},
            {"connections", std::move(connections)}};
}

} // namespace divisi
