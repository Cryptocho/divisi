#include <divisi/catalog.hpp>
#include <divisi/commands.hpp>
#include <divisi/demo.hpp>
#include <divisi/effects.hpp>

#include <divisi/history.hpp>
#include <divisi/modular_codec.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Json = nlohmann::json;

[[nodiscard]] Json patchWithParameter(std::string_view key, double value) {
    Json patch = divisi::modularPatchToJson(divisi::modular::PatchGraph::default_patch());
    for (auto& node : patch.at("nodes")) {
        const auto specs = divisi::modular::parameter_specs(
            divisi::modular::NodeKind::oscillator);
        if (node.at("kind") == "oscillator" &&
            std::any_of(specs.begin(), specs.end(), [key](const auto& spec) { return spec.key == key; })) {
            node["parameters"][std::string(key)] = value;
            return patch;
        }
    }
    throw std::logic_error("requested test parameter is not on a default oscillator");
}

[[nodiscard]] Json patchWithFilterCutoff(double value) {
    Json patch = divisi::modularPatchToJson(divisi::modular::PatchGraph::default_patch());
    for (auto& node : patch.at("nodes")) {
        if (node.at("kind") == "filter") {
            node["parameters"]["filter.cutoff_hz"] = value;
            return patch;
        }
    }
    throw std::logic_error("default modular patch has no filter");
}

[[nodiscard]] divisi::Project projectWithModularDevices(std::size_t count = 1) {
    auto project = divisi::make_demo_project();
    std::vector<std::string> tracks;
    for (const auto& track : project.tracks) {
        if (track.kind == divisi::TrackKind::instrument) tracks.push_back(track.id);
    }
    if (tracks.empty()) throw std::logic_error("demo project has no instrument track");

    Json operations = Json::array();
    for (std::size_t i = 0; i < count; ++i) {
        operations.push_back({{"op", "device.create"},
                              {"device", {{"id", "p4.modular." + std::to_string(i + 1)},
                                          {"kind", "modular"},
                                          {"track_id", tracks[i % tracks.size()]}}}});
    }
    const auto applied = divisi::applyOperations(project, operations);
    if (!applied) throw std::logic_error("could not create test modular device");
    return *applied.candidate;
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] Json rpc(divisi::Session& session, std::string_view method, Json params,
                       const divisi::ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = std::filesystem::current_path() / "build" / "p4_catalog" /
               (std::string(name) + "-" + std::to_string(stamp) + "-" +
                std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

[[nodiscard]] divisi::ClientContext mainWriter(std::string id) {
    divisi::ClientContext client;
    client.clientId = std::move(id);
    client.permissions = {divisi::Permission::readProject, divisi::Permission::writeMain};
    client.readableBranches = {"main"};
    client.writableBranches = {"main"};
    return client;
}

[[nodiscard]] divisi::SessionOptions noCompileOptions() {
    divisi::SessionOptions options;
    options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return options;
}
} // namespace

TEST_CASE("P4 catalog: stable modular and mastering parameters share runtime mappings") {
    const auto* modular = divisi::catalog_device("modular");
    REQUIRE(modular != nullptr);
    CHECK(modular->role == divisi::DeviceRole::instrument);
    const auto* level = divisi::catalog_parameter("modular", "level");
    REQUIRE(level != nullptr);
    CHECK(level->unit == "ratio");
    CHECK(level->min == doctest::Approx(0.0));
    CHECK(level->max == doctest::Approx(2.0));
    CHECK(level->defaultValue == doctest::Approx(1.0));
    std::uint32_t levelId = 0;
    REQUIRE(divisi::catalog_parameter_id("modular", "level", levelId));
    CHECK(levelId == static_cast<std::uint32_t>(divisi::ModularParameterId::level));
    CHECK(divisi::catalog_parameter_key("modular", levelId) == "level");
    CHECK_FALSE(divisi::catalog_parameter_id("modular", "osc.level", levelId));

    struct Expected {
        std::string_view key;
        divisi::MasteringParameterField field;
        std::uint8_t band;
        std::string_view unit;
        double minimum;
        double maximum;
        double defaultValue;
    };
    const std::array expected{
        Expected{"threshold_dbfs", divisi::MasteringParameterField::thresholdDbfs, 0, "dBFS", -24, 0, -6},
        Expected{"ratio", divisi::MasteringParameterField::ratio, 0, "ratio", 1, 4, 1},
        Expected{"attack_ms", divisi::MasteringParameterField::attackMs, 0, "ms", 0.1, 100, 5},
        Expected{"release_ms", divisi::MasteringParameterField::releaseMs, 0, "ms", 5, 1000, 100},
        Expected{"maximum_reduction_db", divisi::MasteringParameterField::maximumReductionDb, 0, "dB", 0, 12, 0},
        Expected{"width", divisi::MasteringParameterField::width, 0, "ratio", 0, 2, 1},
        Expected{"low_mono_hz", divisi::MasteringParameterField::lowMonoHz, 0, "Hz", 20, 500, 120},
        Expected{"low_mono_amount", divisi::MasteringParameterField::lowMonoAmount, 0, "ratio", 0, 1, 0},
        Expected{"band1_enabled", divisi::MasteringParameterField::bandEnabled, 0, "bool", 0, 1, 0},
        Expected{"band1_center_hz", divisi::MasteringParameterField::bandCenterHz, 0, "Hz", 20, 20000, 100},
        Expected{"band1_gain_db", divisi::MasteringParameterField::bandGainDb, 0, "dB", -6, 6, 0},
        Expected{"band1_q", divisi::MasteringParameterField::bandQ, 0, "ratio", 0.25, 4, 0.70710678},
        Expected{"band1_threshold_dbfs", divisi::MasteringParameterField::bandThresholdDbfs, 0, "dBFS", -60, 0, -18},
        Expected{"band1_dynamic_range_db", divisi::MasteringParameterField::bandDynamicRangeDb, 0, "dB", -6, 6, 0},
        Expected{"band2_enabled", divisi::MasteringParameterField::bandEnabled, 1, "bool", 0, 1, 0},
        Expected{"band2_center_hz", divisi::MasteringParameterField::bandCenterHz, 1, "Hz", 20, 20000, 1000},
        Expected{"band2_gain_db", divisi::MasteringParameterField::bandGainDb, 1, "dB", -6, 6, 0},
        Expected{"band2_q", divisi::MasteringParameterField::bandQ, 1, "ratio", 0.25, 4, 0.70710678},
        Expected{"band2_threshold_dbfs", divisi::MasteringParameterField::bandThresholdDbfs, 1, "dBFS", -60, 0, -18},
        Expected{"band2_dynamic_range_db", divisi::MasteringParameterField::bandDynamicRangeDb, 1, "dB", -6, 6, 0},
        Expected{"band3_enabled", divisi::MasteringParameterField::bandEnabled, 2, "bool", 0, 1, 0},
        Expected{"band3_center_hz", divisi::MasteringParameterField::bandCenterHz, 2, "Hz", 20, 20000, 8000},
        Expected{"band3_gain_db", divisi::MasteringParameterField::bandGainDb, 2, "dB", -6, 6, 0},
        Expected{"band3_q", divisi::MasteringParameterField::bandQ, 2, "ratio", 0.25, 4, 0.70710678},
        Expected{"band3_threshold_dbfs", divisi::MasteringParameterField::bandThresholdDbfs, 2, "dBFS", -60, 0, -18},
        Expected{"band3_dynamic_range_db", divisi::MasteringParameterField::bandDynamicRangeDb, 2, "dB", -6, 6, 0},
        Expected{"bypass", divisi::MasteringParameterField::bypass, 0, "bool", 0, 1, 0},
    };
    CHECK(static_cast<std::uint8_t>(divisi::EffectKind::mastering) == 12);
    REQUIRE(divisi::catalog_device("mastering") != nullptr);
    std::uint32_t expectedRuntimeId = 0x0D01;
    for (const auto& item : expected) {
        CAPTURE(item.key);
        const auto* spec = divisi::catalog_parameter("mastering", item.key);
        REQUIRE(spec != nullptr);
        CHECK(spec->unit == item.unit);
        CHECK(spec->min == doctest::Approx(item.minimum));
        CHECK(spec->max == doctest::Approx(item.maximum));
        CHECK(spec->defaultValue == doctest::Approx(item.defaultValue));
        std::uint32_t runtimeId = 0;
        REQUIRE(divisi::catalog_parameter_id("mastering", item.key, runtimeId));
        CHECK(runtimeId == expectedRuntimeId++);
        CHECK(divisi::catalog_parameter_key("mastering", runtimeId) == item.key);
        divisi::MasteringParameterBinding binding;
        REQUIRE(divisi::mastering_parameter_binding(runtimeId, binding));
        CHECK(binding.field == item.field);
        CHECK(binding.band == item.band);
    }
    divisi::MasteringParameterBinding unknown;
    CHECK_FALSE(divisi::mastering_parameter_binding(0xFFFF, unknown));
}

TEST_CASE("P4 catalog: modular node catalog mirrors real descriptors and parameter specs") {
    const Json catalog = divisi::modularNodeCatalog();
    REQUIRE(catalog.is_object());
    CHECK(catalog.size() == 6);
    const std::array kinds{
        std::pair{divisi::modular::NodeKind::oscillator, "oscillator"},
        std::pair{divisi::modular::NodeKind::envelope, "envelope"},
        std::pair{divisi::modular::NodeKind::filter, "filter"},
        std::pair{divisi::modular::NodeKind::mixer, "mixer"},
        std::pair{divisi::modular::NodeKind::vca, "vca"},
        std::pair{divisi::modular::NodeKind::output, "output"},
    };
    for (const auto& [kind, key] : kinds) {
        CAPTURE(key);
        REQUIRE(catalog.contains(key));
        const auto& node = catalog.at(key);
        CHECK(node.at("name").is_string());
        CHECK(node.at("inputs").is_array());
        CHECK(node.at("outputs").is_array());
        CHECK(node.at("parameters").is_array());
        for (std::uint16_t index = 0; index <= std::numeric_limits<std::uint8_t>::max(); ++index) {
            divisi::modular::PortDescriptor descriptor{};
            const bool hasInput = divisi::modular::port_descriptor(
                kind, divisi::modular::PortDirection::input, static_cast<std::uint8_t>(index), descriptor);
            if (hasInput) {
                const auto found = std::find_if(node.at("inputs").begin(), node.at("inputs").end(),
                    [index](const Json& port) { return port.at("index").get<std::uint16_t>() == index; });
                REQUIRE(found != node.at("inputs").end());
                CHECK(found->at("name").get<std::string>() == std::string(descriptor.name));
                CHECK(found->at("type") == (descriptor.type == divisi::modular::PortType::audio ? "audio" : "control"));
                CHECK(found->at("required") == descriptor.required);
            }
            const bool hasOutput = divisi::modular::port_descriptor(
                kind, divisi::modular::PortDirection::output, static_cast<std::uint8_t>(index), descriptor);
            if (hasOutput) {
                const auto found = std::find_if(node.at("outputs").begin(), node.at("outputs").end(),
                    [index](const Json& port) { return port.at("index").get<std::uint16_t>() == index; });
                REQUIRE(found != node.at("outputs").end());
                CHECK(found->at("name").get<std::string>() == std::string(descriptor.name));
                CHECK(found->at("type") == (descriptor.type == divisi::modular::PortType::audio ? "audio" : "control"));
            }
        }
        const auto specs = divisi::modular::parameter_specs(kind);
        REQUIRE(node.at("parameters").size() == specs.size());
        for (const auto& spec : specs) {
            const auto found = std::find_if(node.at("parameters").begin(), node.at("parameters").end(),
                [&](const Json& parameter) { return parameter.at("key").get<std::string>() == std::string(spec.key); });
            REQUIRE(found != node.at("parameters").end());
            CHECK(found->at("unit").get<std::string>() == std::string(spec.unit));
            CHECK(found->at("min").get<double>() == doctest::Approx(spec.minimum));
            CHECK(found->at("max").get<double>() == doctest::Approx(spec.maximum));
            CHECK(found->at("defaultValue").get<double>() == doctest::Approx(spec.defaultValue));
        }
    }
}

TEST_CASE("P4 catalog: codec is canonical, strict, bounded and compiler-valid") {
    const Json encoded = divisi::modularPatchToJson(divisi::modular::PatchGraph::default_patch());
    CHECK(encoded.at("version") == 1);
    const auto decoded = divisi::parseModularPatch(encoded);
    REQUIRE(decoded);
    CHECK(divisi::modularPatchToJson(*decoded.graph) == encoded);

    Json unknownRoot = encoded;
    unknownRoot["future"] = true;
    CHECK_FALSE(divisi::parseModularPatch(unknownRoot));
    Json unknownNode = encoded;
    unknownNode["nodes"][0]["future"] = 3;
    CHECK_FALSE(divisi::parseModularPatch(unknownNode));
    Json missingParameter = encoded;
    missingParameter["nodes"][0]["parameters"].erase("osc.level");
    CHECK_FALSE(divisi::parseModularPatch(missingParameter));
    Json invalidParameter = encoded;
    invalidParameter["nodes"][0]["parameters"]["osc.level"] = 3.0;
    CHECK_FALSE(divisi::parseModularPatch(invalidParameter));
    Json invalidPort = encoded;
    invalidPort["connections"].push_back({{"source", 1}, {"source_port", 255},
                                          {"destination", 7}, {"destination_port", 0}});
    CHECK_FALSE(divisi::parseModularPatch(invalidPort));
    Json oversized = encoded;
    oversized["nodes"] = Json::array();
    for (std::size_t i = 0; i <= divisi::modular::kMaxNodes; ++i)
        oversized["nodes"].push_back(encoded.at("nodes")[0]);
    CHECK_FALSE(divisi::parseModularPatch(oversized));
    CHECK_THROWS_AS((void)divisi::modularPatchToJson(divisi::modular::PatchGraph{}), std::invalid_argument);
}

TEST_CASE("P4 catalog: modular device create/set is atomic, typed and guards stale kind transfer") {
    auto original = divisi::make_demo_project();
    auto create = divisi::applyOperations(original, Json::array({
        {{"op", "device.create"}, {"device", {{"id", "p4.modular.one"},
            {"kind", "modular"}, {"track_id", original.tracks.front().id}}}},
    }));
    REQUIRE(create);
    const auto* created = divisi::findDevice(*create.candidate, "p4.modular.one");
    REQUIRE(created != nullptr);
    REQUIRE(created->extensions.rawValues.contains("modular_patch"));
    const Json stored = Json::parse(created->extensions.rawValues.at("modular_patch"));
    CHECK(stored.is_object());
    CHECK(stored == divisi::modularPatchToJson(divisi::modular::PatchGraph::default_patch()));
    const Json projectJson = divisi::toJson(*create.candidate);
    const auto serialized = std::find_if(projectJson.at("devices").begin(), projectJson.at("devices").end(),
        [](const Json& item) { return item.at("id") == "p4.modular.one"; });
    REQUIRE(serialized != projectJson.at("devices").end());
    CHECK(serialized->at("modular_patch").is_object());
    CHECK(serialized->at("parameters").at("level").get<double>() == doctest::Approx(1.0));

    const Json editedPatch = patchWithParameter("osc.level", 0.25);
    auto patchSet = divisi::applyOperations(*create.candidate, Json::array({
        {{"op", "modular.patch.set"}, {"device_id", "p4.modular.one"}, {"patch", editedPatch}},
    }));
    REQUIRE(patchSet);
    const auto* changed = divisi::findDevice(*patchSet.candidate, "p4.modular.one");
    REQUIRE(changed != nullptr);
    CHECK(Json::parse(changed->extensions.rawValues.at("modular_patch")) == editedPatch);

    const auto historyChanges = divisi::history::diff(*create.candidate, *patchSet.candidate);
    REQUIRE(historyChanges.size() == 1);
    CHECK(historyChanges.front().selector.entity == divisi::history::ChangeEntity::device);
    CHECK(historyChanges.front().selector.id == "p4.modular.one");
    CHECK(historyChanges.front().selector.field == "$extensions");
    CHECK(historyChanges.front().selector.key == "modular_patch");

    auto invalidBatch = divisi::applyOperations(*create.candidate, Json::array({
        {{"op", "parameter.set"}, {"target", "p4.modular.one/level"}, {"value", 1.5}, {"unit", "ratio"}},
        {{"op", "modular.patch.set"}, {"device_id", "p4.modular.one"}, {"patch", {{"version", 1}}}},
    }));
    CHECK_FALSE(invalidBatch);
    CHECK_FALSE(invalidBatch.candidate.has_value());
    CHECK(divisi::findDevice(*create.candidate, "p4.modular.one")->parameters.at("level") == doctest::Approx(1.0));

    auto nonModularPatch = divisi::applyOperations(original, Json::array({
        {{"op", "device.create"}, {"device", {{"id", "p4.wrong.kind"}, {"kind", "gain"},
            {"track_id", original.tracks.front().id}, {"modular_patch", editedPatch}}}},
    }));
    CHECK_FALSE(nonModularPatch);
    auto wrongTarget = divisi::applyOperations(original, Json::array({
        {{"op", "device.create"}, {"device", {{"id", "p4.gain"}, {"kind", "gain"},
            {"track_id", original.tracks.front().id}}}},
        {{"op", "modular.patch.set"}, {"device_id", "p4.gain"}, {"patch", editedPatch}},
    }));
    CHECK_FALSE(wrongTarget);
    CHECK(wrongTarget.issues.front().code == "invalid_device_kind");

    auto noResetTransfer = divisi::applyOperations(*create.candidate, Json::array({
        {{"op", "device.kind.set"}, {"device_id", "p4.modular.one"},
         {"fields", {{"kind", "gain"}}}},
    }));
    CHECK_FALSE(noResetTransfer);
    auto resetTransfer = divisi::applyOperations(*create.candidate, Json::array({
        {{"op", "device.kind.set"}, {"device_id", "p4.modular.one"},
         {"fields", {{"kind", "gain"}, {"reset_parameters", true}}}},
    }));
    REQUIRE(resetTransfer);
    const auto* transferred = divisi::findDevice(*resetTransfer.candidate, "p4.modular.one");
    REQUIRE(transferred != nullptr);
    CHECK(transferred->kind == "gain");
    CHECK_FALSE(transferred->extensions.rawValues.contains("modular_patch"));
    auto backToModular = divisi::applyOperations(*resetTransfer.candidate, Json::array({
        {{"op", "device.kind.set"}, {"device_id", "p4.modular.one"},
         {"fields", {{"kind", "modular"}, {"reset_parameters", true}}}},
    }));
    REQUIRE(backToModular);
    const auto* restored = divisi::findDevice(*backToModular.candidate, "p4.modular.one");
    REQUIRE(restored != nullptr);
    CHECK(restored->kind == "modular");
    CHECK(restored->algorithmVersion == 1);
    CHECK(restored->extensions.rawValues.contains("modular_patch"));
    CHECK(Json::parse(restored->extensions.rawValues.at("modular_patch")) ==
          divisi::modularPatchToJson(divisi::modular::PatchGraph::default_patch()));
    auto badMasteringVersion = divisi::applyOperations(original, Json::array({
        {{"op", "device.create"}, {"device", {{"id", "p4.mastering.bad"},
            {"kind", "mastering"}, {"algorithm_version", 2},
            {"track_id", original.tracks.front().id}}}},
    }));
    CHECK_FALSE(badMasteringVersion);
    REQUIRE(badMasteringVersion.issues.front().code == "unsupported_version");

    auto synthV2 = divisi::applyOperations(original, Json::array({
        {{"op", "device.create"}, {"device", {{"id", "p4.synth.v2"}, {"kind", "synth"},
            {"algorithm_version", 2}, {"track_id", original.tracks.front().id}}}},
    }));
    REQUIRE(synthV2);
    const auto* sourceSynth = divisi::findDevice(*synthV2.candidate, "p4.synth.v2");
    REQUIRE(sourceSynth != nullptr);
    CHECK(sourceSynth->algorithmVersion == 2);
    auto synthToMastering = divisi::applyOperations(*synthV2.candidate, Json::array({
        {{"op", "device.kind.set"}, {"device_id", "p4.synth.v2"},
         {"fields", {{"kind", "mastering"}, {"reset_parameters", true}}}},
    }));
    REQUIRE(synthToMastering);
    const auto* mastering = divisi::findDevice(*synthToMastering.candidate, "p4.synth.v2");
    REQUIRE(mastering != nullptr);
    CHECK(mastering->kind == "mastering");
    CHECK(mastering->algorithmVersion == 1);
}

TEST_CASE("P4 catalog: concurrent structural patch changes conflict and resolve as whole graphs") {
    const auto base = projectWithModularDevices();
    auto left = divisi::applyOperations(base, Json::array({
        {{"op", "modular.patch.set"}, {"device_id", "p4.modular.1"},
         {"patch", patchWithParameter("osc.level", 0.1)}},
    }));
    auto right = divisi::applyOperations(base, Json::array({
        {{"op", "modular.patch.set"}, {"device_id", "p4.modular.1"},
         {"patch", patchWithFilterCutoff(12000.0)}},
    }));
    REQUIRE(left);
    REQUIRE(right);
    const auto leftDiff = divisi::history::diff(base, *left.candidate);
    const auto rightDiff = divisi::history::diff(base, *right.candidate);
    REQUIRE(leftDiff.size() == 1);
    REQUIRE(rightDiff.size() == 1);
    CHECK(leftDiff.front().selector == rightDiff.front().selector);
    CHECK(leftDiff.front().selector.key == "modular_patch");

    const auto conflict = divisi::history::merge(base, *left.candidate, *right.candidate);
    CHECK_FALSE(conflict.ok());
    REQUIRE(conflict.conflicts.size() == 1);
    CHECK(conflict.conflicts.front().selector == leftDiff.front().selector);
    divisi::history::MergeOptions selectWholePatch;
    selectWholePatch.selectAll = false;
    selectWholePatch.selections.push_back({leftDiff.front().selector,
        divisi::history::SelectionDecision::takeCandidate});
    const auto chosen = divisi::history::merge(base, *left.candidate, *right.candidate, selectWholePatch);
    REQUIRE(chosen.ok());
    const auto* mergedDevice = divisi::findDevice(chosen.project, "p4.modular.1");
    REQUIRE(mergedDevice != nullptr);
    const auto mergedPatch = Json::parse(mergedDevice->extensions.rawValues.at("modular_patch"));
    CHECK(mergedPatch == patchWithFilterCutoff(12000.0));
    CHECK(mergedPatch.at("nodes")[0].at("parameters").at("osc.level").get<double>() == doctest::Approx(0.55));
}

TEST_CASE("P4 catalog: scoped permissions reject structural patch edits and device gesture leases are local") {
    const auto project = projectWithModularDevices(2);
    ScratchRepository scratch("structural-lease");
    auto options = noCompileOptions();
    auto session = divisi::Session::createNew(scratch.root, project, std::move(options));
    const auto user = divisi::ClientContext::trustedStudio();
    const auto baseRevision = session->state(user).headRevision;
    auto [gesture, began] = session->beginGesture(user, "main", {"p4.modular.1", "level"}, 1.0);
    REQUIRE(began.ok);

    auto agent = mainWriter("p4-lease-agent");
    const auto sameDevice = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", baseRevision}, {"idempotency_key", "p4-same-device"},
        {"ops", Json::array({{{"op", "modular.patch.set"}, {"device_id", "p4.modular.1"},
                              {"patch", patchWithParameter("osc.level", 0.9)}}})},
    }, agent, "p4-same-device-request");
    CHECK(errorCode(sameDevice) == "HUMAN_OVERRIDE");

    const auto otherDevice = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", baseRevision}, {"idempotency_key", "p4-other-device"},
        {"ops", Json::array({{{"op", "modular.patch.set"}, {"device_id", "p4.modular.2"},
                              {"patch", patchWithParameter("osc.level", 0.8)}}})},
    }, agent, "p4-other-device-request");
    REQUIRE(otherDevice.contains("result"));

    REQUIRE(session->cancelGesture(user, gesture.value).ok);
    auto scoped = mainWriter("p4-scoped-agent");

    auto scope = std::make_shared<divisi::LiveEditScope>();
    scope->branch = "main";
    scope->trackId = project.tracks.front().id;
    scope->deviceId = "p4.modular.1";
    scope->parameterId = "level";
    scope->operations = {divisi::LiveEditOperation::parameterSet};
    scope->mainWriteOptIn = true;
    scope->confirmedMainWrite = true;
    scoped.liveEditScope = scope;
    const auto scopedEdit = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", baseRevision}, {"idempotency_key", "p4-scoped-structural"},
        {"ops", Json::array({{{"op", "modular.patch.set"}, {"device_id", "p4.modular.1"},
                              {"patch", patchWithFilterCutoff(9000.0)}}})},
    }, scoped, "p4-scoped-structural-request");
    CHECK(errorCode(scopedEdit) == "PERMISSION_DENIED");
    CHECK(session->state(user).headRevision == baseRevision);
}
