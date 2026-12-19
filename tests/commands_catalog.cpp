#include <divisi/catalog.hpp>
#include <divisi/commands.hpp>
#include <divisi/engine.hpp>
#include <divisi/effects.hpp>
#include <divisi/model.hpp>
#include <divisi/sampler.hpp>
#include <divisi/synth.hpp>

#include "project.hpp"

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace {
using nlohmann::json;
using namespace divisi;
}

TEST_CASE("standalone catalog delegates device and stable parameter metadata") {
    using namespace divisi;
    const auto devices = catalog_devices();
    CHECK(std::is_sorted(devices.begin(), devices.end(), [](const DeviceSpec& a, const DeviceSpec& b) { return a.kind < b.kind; }));
    CHECK(catalog_device("synth") != nullptr);
    CHECK(catalog_device("sampler") != nullptr);
    CHECK(catalog_device("drums") != nullptr);
    CHECK(catalog_device("filter") != nullptr);
    CHECK(catalog_device("lfo") != nullptr);
    CHECK(catalog_device("macro") != nullptr);
    CHECK(catalog_device("missing-device") == nullptr);

    const auto* cutoff = catalog_parameter("filter", "cutoff");
    REQUIRE(cutoff != nullptr);
    CHECK(cutoff->unit == "Hz");
    CHECK(cutoff->min == doctest::Approx(10.0));
    CHECK(cutoff->max == doctest::Approx(20000.0));
    CHECK(catalog_parameter("filter", "not-a-real-key") == nullptr);
    CHECK(catalog_parameter("unknown", "cutoff") == nullptr);
    CHECK(catalog_parameter("sampler", "level") == catalog_parameter("drums", "level"));

    const auto* depth = catalog_parameter("synth", "mod_env1_filter_cutoff_octaves");
    REQUIRE(depth != nullptr);
    CHECK(depth->unit == "octaves");
    const auto* curve = catalog_parameter("lfo", "curve_00");
    REQUIRE(curve != nullptr);
    CHECK(curve->requiresRebuild);
    CHECK(curve->unit == "normalized");
    CHECK(legacy_synth_parent_key("osc2_unison") == "unison");
    CHECK(legacy_synth_parent_key("osc2_detune_cents") == "detune_cents");
    CHECK(legacy_synth_parent_key("osc2_stereo_width") == "stereo_width");
    CHECK(legacy_synth_parent_key("unison").empty());

    std::uint32_t handle = 0;
    REQUIRE(catalog_parameter_id("filter", "cutoff", handle));
    CHECK(handle == static_cast<std::uint32_t>(ParameterId::filter_cutoff));
    CHECK(catalog_parameter_key("filter", handle) == "cutoff");
    REQUIRE(catalog_parameter_id("synth", "detune_cents", handle));
    SynthParameter synthParameter{};
    REQUIRE(synth_parameter_id("detune_cents", synthParameter));
    CHECK(handle == static_cast<std::uint32_t>(synthParameter));
    CHECK(catalog_parameter_key("synth", handle) == "detune_cents");
    REQUIRE(catalog_parameter_id("sampler", "velocity_sensitivity", handle));
    CHECK(catalog_parameter_key("drums", handle) == "velocity_sensitivity");
    CHECK_FALSE(catalog_parameter_id("filter", "missing", handle));
}

TEST_CASE("global modulation source catalog excludes per-note synthesis state") {
    using namespace divisi;
    const auto* envelope = catalog_modulation_source("envelope", "out");
    REQUIRE(envelope != nullptr);
    CHECK(envelope->unit == "normalized");
    CHECK(envelope->min == doctest::Approx(0.0));
    CHECK(envelope->max == doctest::Approx(1.0));
    const auto* synthLfo = catalog_modulation_source("synth", "lfo1");
    REQUIRE(synthLfo != nullptr);
    CHECK(synthLfo->runtimeId == static_cast<std::uint32_t>(SynthModSource::lfo1));
    CHECK(catalog_modulation_source("synth", "env1") == nullptr);
    CHECK(catalog_modulation_source("synth", "velocity") == nullptr);
    CHECK(catalog_modulation_sources("sampler").empty());

    std::uint32_t sourceId = 0;
    REQUIRE(catalog_modulation_source_id("synth", "macro4", sourceId));
    CHECK(catalog_modulation_source_key("synth", sourceId) == "macro4");
    CHECK_FALSE(catalog_modulation_source_id("sampler", "out", sourceId));

    const auto sourceList = catalog_modulation_sources("synth");
    CHECK(std::any_of(sourceList.begin(), sourceList.end(), [](const CatalogModulationSource& source) { return source.key == "lfo2"; }));
    CHECK(std::none_of(sourceList.begin(), sourceList.end(), [](const CatalogModulationSource& source) { return source.key == "env2"; }));
}

TEST_CASE("model and engine validate automation against catalog metadata") {
    Project project;
    project.id = "project.non_automatable_catalog_parameter";

    Track instrument;
    instrument.id = "track.instrument";
    instrument.kind = TrackKind::instrument;
    instrument.deviceIds = {"device.synth", "device.lfo"};
    Track master;
    master.id = "track.master";
    master.kind = TrackKind::master;
    project.tracks = {instrument, master};

    Device synth;
    synth.id = "device.synth";
    synth.kind = "synth";
    synth.algorithmVersion = 2;
    Device lfo;
    lfo.id = "device.lfo";
    lfo.kind = "lfo";
    project.devices = {synth, lfo};

    Automation lane;
    lane.id = "automation.lfo_curve";
    lane.target = {"device.lfo", "curve_00"};
    lane.points = {{MusicalTime{0, 1}, 0.5, {}}};
    project.automation.push_back(lane);
    CHECK_FALSE(validate(project).ok());

    std::string error;
    CHECK_FALSE(Engine::compile(project, {}, {}, &error));
    CHECK(error.find("non-automatable parameter device.lfo/curve_00") != std::string::npos);

    Project unknownTarget = project;
    unknownTarget.automation.front().target.key = "invented_parameter";
    CHECK_FALSE(validate(unknownTarget).ok());
    error.clear();
    CHECK_FALSE(Engine::compile(unknownTarget, {}, {}, &error));
    CHECK(error.find("automation targets unknown parameter device.lfo/invented_parameter") != std::string::npos);

    Project fractionalDiscrete = project;
    fractionalDiscrete.automation.front().target = {"device.synth", "unison"};
    fractionalDiscrete.automation.front().points.front().value = 3.5;
    CHECK_FALSE(validate(fractionalDiscrete).ok());
    const auto discreteIssues = validate_catalog_automation(fractionalDiscrete);
    REQUIRE(discreteIssues.size() == 1);
    CHECK(discreteIssues.front().code == "out_of_range");
    CHECK(discreteIssues.front().message.find("integer") != std::string::npos);
    Project validImport = project;
    validImport.automation.front().target = {"device.synth", "level"};
    validImport.automation.front().points.front().value = 0.5;
    json invalidAutomationJson = toJson(validImport);
    invalidAutomationJson["automation"][0]["target"]["key"] = "unison";
    invalidAutomationJson["automation"][0]["points"][0]["value"] = 3.5;
    CHECK_THROWS_AS((static_cast<void>(fromJson(invalidAutomationJson))), ModelError);
    CHECK_THROWS_AS((static_cast<void>(decodeProject(invalidAutomationJson.dump()))), ModelError);

    const auto projectPath = std::filesystem::temp_directory_path() /
        ("divisi-cli-invalid-automation-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
    struct RemoveProjectFile {
        std::filesystem::path path;
        ~RemoveProjectFile() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } removeProjectFile{projectPath};
    {
        std::ofstream output(projectPath, std::ios::binary);
        REQUIRE(output.good());
        output << invalidAutomationJson.dump();
        output.close();
        REQUIRE(output.good());
    }
    const std::string projectPathText = projectPath.string();
    divisi::cli::Options cliOptions;
    cliOptions.project = projectPathText;
    bool cliRejected = false;
    try {
        (void)divisi::cli::open_project_source(cliOptions);
    } catch (const std::runtime_error& error) {
        cliRejected = true;
        CHECK(std::string(error.what()).find("out_of_range") != std::string::npos);
    }
    CHECK(cliRejected);

    Automation emptyDuplicate = validImport.automation.front();
    emptyDuplicate.id = "automation.empty_duplicate";
    emptyDuplicate.points.clear();
    Project duplicateTargets = validImport;
    Automation populatedDuplicate = validImport.automation.front();
    populatedDuplicate.id = "automation.populated_duplicate";
    duplicateTargets.automation.push_back(populatedDuplicate);
    const auto duplicateIssues = validate(duplicateTargets);
    REQUIRE_FALSE(duplicateIssues.ok());
    CHECK(duplicateIssues.issues.back().path == "automation[1].target");
    CHECK(duplicateIssues.issues.back().code == "duplicate_automation_target");

    Project emptyThenPopulated = duplicateTargets;
    emptyThenPopulated.automation.insert(emptyThenPopulated.automation.begin(),
                                         emptyDuplicate);
    const auto reversedDuplicateIssues = validate(emptyThenPopulated);
    REQUIRE_FALSE(reversedDuplicateIssues.ok());
    CHECK(reversedDuplicateIssues.issues.back().path == "automation[2].target");
    std::string duplicateError;
    CHECK_FALSE(Engine::compile(emptyThenPopulated, {}, {}, &duplicateError));
    CHECK(duplicateError.find("automation[2].target") != std::string::npos);

    json emptyLaneJson = toJson(validImport);
    json emptyLane = emptyLaneJson["automation"][0];
    emptyLane["id"] = "automation.empty_duplicate";
    emptyLane["points"] = json::array();
    emptyLaneJson["automation"].insert(emptyLaneJson["automation"].begin(),
                                       std::move(emptyLane));
    const Project decodedEmptyLane = fromJson(emptyLaneJson);
    CHECK(decodedEmptyLane.automation.size() == 2);
    CHECK(decodeProject(emptyLaneJson.dump()).automation.size() == 2);

    Project emptyUnknownTarget = validImport;
    emptyUnknownTarget.automation.front().target.key = "invented_parameter";
    emptyUnknownTarget.automation.front().points.clear();
    const auto emptyUnknownIssues = validate(emptyUnknownTarget);
    REQUIRE_FALSE(emptyUnknownIssues.ok());
    CHECK(emptyUnknownIssues.issues.back().code == "capability_missing");
    json invalidEmptyLaneJson = toJson(validImport);
    invalidEmptyLaneJson["automation"][0]["target"]["key"] = "invented_parameter";
    invalidEmptyLaneJson["automation"][0]["points"] = json::array();
    CHECK_THROWS_AS((static_cast<void>(fromJson(invalidEmptyLaneJson))), ModelError);

    json duplicateAutomationJson = emptyLaneJson;
    json duplicateLane = duplicateAutomationJson["automation"][1];
    duplicateLane["id"] = "automation.populated_duplicate";
    duplicateAutomationJson["automation"].push_back(std::move(duplicateLane));
    CHECK_THROWS_AS((static_cast<void>(fromJson(duplicateAutomationJson))), ModelError);
    CHECK_THROWS_AS((static_cast<void>(decodeProject(duplicateAutomationJson.dump()))), ModelError);

    const auto unchangedEdit = applyOperations(fractionalDiscrete, json::array());
    CHECK_FALSE(unchangedEdit.ok());
    REQUIRE(unchangedEdit.issues.size() == 1);
    CHECK(unchangedEdit.issues.front().code == "out_of_range");

    Project outOfRange = fractionalDiscrete;
    outOfRange.automation.front().target = {"device.synth", "unison"};
    outOfRange.automation.front().points.front().value = 17.0;
    CHECK_FALSE(validate_catalog_automation(outOfRange).empty());
    CHECK_FALSE(applyOperations(outOfRange, json::array()).ok());

    Project readOnly = project;
    readOnly.devices.back().kind = "envelope";
    readOnly.automation.front().target = {"device.lfo", "out"};
    const auto readOnlyIssues = validate(readOnly);
    REQUIRE_FALSE(readOnlyIssues.ok());
    CHECK(readOnlyIssues.issues.front().code == "not_automatable");
    CHECK(readOnlyIssues.issues.front().message.find("read-only parameter") != std::string::npos);

    Project externalPlaceholder = fractionalDiscrete;
    externalPlaceholder.devices.front().kind = "external";
    externalPlaceholder.devices.front().algorithmVersion = 1;
    ExternalBinding binding;
    binding.format = "fixture";
    binding.classId = "test.external";
    binding.version = "1";
    binding.moduleFingerprint = std::string(64, 'a');
    externalPlaceholder.devices.front().external = std::move(binding);
    CHECK(validate(externalPlaceholder).ok());
    CHECK(validate_catalog_automation(externalPlaceholder).empty());
}

TEST_CASE("JSON deviceCatalog is generated from typed catalog metadata") {
    const auto list = divisi::deviceCatalog();
    REQUIRE(list.is_array());
    const auto drums = std::find_if(list.begin(), list.end(), [](const json& item) { return item.at("kind") == "drums"; });
    REQUIRE(drums != list.end());
    CHECK(drums->at("role") == "instrument");
    const auto lfo = std::find_if(list.begin(), list.end(), [](const json& item) { return item.at("kind") == "lfo"; });
    REQUIRE(lfo != list.end());
    CHECK(lfo->at("role") == "modulator");
    CHECK(lfo->at("modulation_sources").size() == 1);
}
