#include <divisi/catalog.hpp>
#include <divisi/commands.hpp>
#include <divisi/effects.hpp>
#include <divisi/model.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string_view>

namespace {
using nlohmann::json;
using namespace divisi;

OperationResult makeLimiterProject() {
    Project project;
    project.id = "project.p3_latency_param";
    project.name = "P3 latency parameter";
    return applyOperations(project, json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.limit"}, {"name", "Limiter"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.limit"}, {"kind", "limiter"}, {"track_id", "track.limit"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.source"}, {"kind", "lfo"}}}},
    }));
}

const json* catalogParam(const json& catalog, std::string_view kind, std::string_view key) {
    for (const auto& device : catalog) {
        if (device.at("kind") != kind) continue;
        for (const auto& parameter : device.at("parameters"))
            if (parameter.at("key") == key) return &parameter;
    }
    return nullptr;
}

json setLookahead(double value) {
    return {{"op", "parameter.set"}, {"target", "device.limit/lookahead_frames"},
            {"value", value}, {"unit", "frames"}};
}
} // namespace

TEST_CASE("limiter lookahead is a stable structural catalog parameter") {
    using namespace divisi;
    const auto* spec = catalog_parameter("limiter", "lookahead_frames");
    REQUIRE(spec != nullptr);
    CHECK(spec->unit == "frames");
    CHECK(spec->min == 0.0);
    CHECK(spec->max == 2048.0);
    CHECK(spec->defaultValue == 0.0);
    CHECK(spec->valueType == ParamValueType::discrete);
    CHECK_FALSE(spec->automatable);
    CHECK(spec->requiresRebuild);
    CHECK_FALSE(spec->readOnly);

    std::uint32_t runtimeId = 0;
    REQUIRE(catalog_parameter_id("limiter", "lookahead_frames", runtimeId));
    CHECK(runtimeId == 0x0902U);
    CHECK(runtimeId == static_cast<std::uint32_t>(ParameterId::limiter_lookahead_frames));
    CHECK(catalog_parameter_key("limiter", runtimeId) == "lookahead_frames");
    ParameterId effectId{};
    REQUIRE(parameter_id(EffectKind::limiter, "lookahead_frames", effectId));
    CHECK(effectId == ParameterId::limiter_lookahead_frames);

    const auto catalog = deviceCatalog();
    const auto* visible = catalogParam(catalog, "limiter", "lookahead_frames");
    REQUIRE(visible != nullptr);
    CHECK(visible->at("unit") == "frames");
    CHECK(visible->at("min") == 0.0);
    CHECK(visible->at("max") == 2048.0);
    CHECK(visible->at("default") == 0.0);
    CHECK(visible->at("value_type") == "discrete");
    CHECK_FALSE(visible->at("automatable").get<bool>());
    CHECK(visible->at("requires_rebuild").get<bool>());
    CHECK_FALSE(visible->at("read_only").get<bool>());
    CHECK(visible->at("runtime_id") == 0x0902U);
}

TEST_CASE("limiter lookahead structural commands validate, persist, and omit the default") {
    const auto created = makeLimiterProject();
    REQUIRE(created.ok());
    const auto* initialDevice = divisi::findDevice(*created.candidate, "device.limit");
    REQUIRE(initialDevice != nullptr);
    CHECK_FALSE(initialDevice->parameters.contains("lookahead_frames"));

    const auto defaultJson = divisi::toJson(*created.candidate);
    bool defaultOmittedFromJson = false;
    for (const auto& serializedDevice : defaultJson.at("devices")) {
        if (serializedDevice.at("id") == "device.limit")
            defaultOmittedFromJson = !serializedDevice.at("parameters").contains("lookahead_frames");
    }
    CHECK(defaultOmittedFromJson);

    // A legacy/sparse default remains absent across the durable codec roundtrip.
    const auto defaultRoundtrip = divisi::fromJson(defaultJson);
    const auto* defaultDevice = divisi::findDevice(defaultRoundtrip, "device.limit");
    REQUIRE(defaultDevice != nullptr);
    CHECK_FALSE(defaultDevice->parameters.contains("lookahead_frames"));

    const auto structural = divisi::applyOperations(*created.candidate, json::array({setLookahead(37)}));
    REQUIRE(structural.ok());
    CHECK(divisi::findDevice(*structural.candidate, "device.limit")->parameters.at("lookahead_frames") == 37.0);
    const auto explicitRoundtrip = divisi::fromJson(divisi::toJson(*structural.candidate));
    CHECK(divisi::findDevice(explicitRoundtrip, "device.limit")->parameters.at("lookahead_frames") == 37.0);

    for (const double invalid : {-1.0, 2049.0, 3.5}) {
        const auto result = divisi::applyOperations(*created.candidate, json::array({setLookahead(invalid)}));
        CHECK_FALSE(result.ok());
        REQUIRE(result.issues.size() == 1);
        CHECK(result.issues.front().code == "out_of_range");
    }
    auto wrongUnit = setLookahead(2.0);
    wrongUnit["unit"] = "samples";
    const auto invalidUnit = divisi::applyOperations(*created.candidate, json::array({wrongUnit}));
    CHECK_FALSE(invalidUnit.ok());
    REQUIRE(invalidUnit.issues.size() == 1);
    CHECK(invalidUnit.issues.front().code == "invalid_unit");
}

TEST_CASE("limiter lookahead is not a live, automation, or modulation control") {
    using namespace divisi;
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, 4));
    CHECK_FALSE(limiter.set_parameter(ParameterId::limiter_lookahead_frames, 9.0F));
    CHECK(limiter.latency_frames() == 4);

    const auto created = makeLimiterProject();
    REQUIRE(created.ok());
    const auto automation = applyOperations(*created.candidate, json::array({
        {{"op", "automation.create"}, {"automation", {
            {"id", "automation.lookahead"}, {"target", "device.limit/lookahead_frames"},
            {"unit", "frames"}, {"points", json::array({{{"at", 0}, {"value", 37}}})}}}},
    }));
    CHECK_FALSE(automation.ok());
    REQUIRE(automation.issues.size() == 1);
    CHECK(automation.issues.front().code == "not_automatable");

    const auto modulation = applyOperations(*created.candidate, json::array({
        {{"op", "modulation.connect"}, {"source", "device.source/out"},
         {"target", "device.limit/lookahead_frames"}, {"depth", 4.0}, {"unit", "frames"}},
    }));
    CHECK_FALSE(modulation.ok());
    REQUIRE(modulation.issues.size() == 1);
    CHECK(modulation.issues.front().code == "invalid_target");
}

TEST_CASE("lookahead detector can be fenced without reallocating or discarding buffered frames") {
    using namespace divisi;
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, 2));
    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    const float ceiling = 0.5011872F;
    CHECK(limiter.process_window({0.2F, 0.2F}, 3).l == 0.0F);
    CHECK(limiter.process_window({1.5F, 1.5F}, 3).l == 0.0F);
    const Stereo endFrame = limiter.process_window({0.1F, 0.1F}, 1);
    CHECK(endFrame.l == doctest::Approx(0.2F).epsilon(1e-6));
    CHECK(endFrame.r == doctest::Approx(0.2F).epsilon(1e-6));
    const Stereo nextFrame = limiter.process_window({}, 1);
    CHECK(nextFrame.l <= ceiling);
    CHECK(nextFrame.r <= ceiling);

    limiter.restore_gain_envelope(0.75F);
    CHECK(limiter.gain_envelope() == doctest::Approx(0.75F));
}
