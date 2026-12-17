#include <divisi/catalog.hpp>
#include <divisi/commands.hpp>
#include <divisi/engine.hpp>
#include <divisi/effects.hpp>
#include <divisi/model.hpp>
#include <divisi/sampler.hpp>
#include <divisi/synth.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <string>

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

TEST_CASE("engine validates imported automation against catalog automatable metadata") {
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
    CHECK(validate(project).ok());

    std::string error;
    CHECK_FALSE(Engine::compile(project, {}, {}, &error));
    CHECK(error.find("non-automatable parameter device.lfo/curve_00") != std::string::npos);

    Project unknownTarget = project;
    unknownTarget.automation.front().target.key = "invented_parameter";
    CHECK(validate(unknownTarget).ok());
    error.clear();
    CHECK_FALSE(Engine::compile(unknownTarget, {}, {}, &error));
    CHECK(error.find("automation targets unknown parameter device.lfo/invented_parameter") != std::string::npos);

    Project fractionalDiscrete = project;
    fractionalDiscrete.automation.front().target = {"device.synth", "unison"};
    fractionalDiscrete.automation.front().points.front().value = 3.5;
    CHECK(validate(fractionalDiscrete).ok());
    const auto discreteIssues = validate_catalog_automation(fractionalDiscrete);
    REQUIRE(discreteIssues.size() == 1);
    CHECK(discreteIssues.front().code == "out_of_range");
    CHECK(discreteIssues.front().message.find("integer") != std::string::npos);
    const auto unchangedEdit = applyOperations(fractionalDiscrete, json::array());
    CHECK_FALSE(unchangedEdit.ok());
    REQUIRE(unchangedEdit.issues.size() == 1);
    CHECK(unchangedEdit.issues.front().code == "out_of_range");

    Project outOfRange = fractionalDiscrete;
    outOfRange.automation.front().target = {"device.synth", "unison"};
    outOfRange.automation.front().points.front().value = 17.0;
    CHECK_FALSE(validate_catalog_automation(outOfRange).empty());
    CHECK_FALSE(applyOperations(outOfRange, json::array()).ok());

    Project externalPlaceholder = fractionalDiscrete;
    externalPlaceholder.devices.front().kind = "external";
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
