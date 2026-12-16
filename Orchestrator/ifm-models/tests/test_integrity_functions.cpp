/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the corruption functions: the types of the core on a recorded sequence, through their classes and through
// the registry; the plausibility check.

#include "CorruptionFunctions.h"
#include "FunctionRegistry.h"
#include "Plausibility.h"
#include "Seeding.h"
#include "../utils/JsonExtension.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using ifm::CorruptionFunctionRegistry;
using ifm::FunctionContext;
using ifm::Observation;
using ifm::Plausibility;
using ifm::checkPlausibility;
using ifm::isPlausible;

namespace {

// Seed of the first corruption function of an element, as CommunicationElement::streamSeed(3) derives it
const uint64_t kLegacySeed = ifm::splitmix64(ifm::deriveSeed(20261216, "RTU_1->ARP_1") + 3);

MeasurementReceived measurement(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt,
                                const std::string& topic = "topic") {
    MeasurementSent sent(id, value, time, "SCADA", {}, topic, std::move(tase2));
    return MeasurementReceived(sent, time);
}

ControlReceived control(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt,
                        const std::string& topic = "topic") {
    ControlSent sent(id, value, time, "RTU_1", {}, topic, std::move(tase2));
    return ControlReceived(sent, time);
}

// The values of twelve measurements and twelve controls after 'function': doubles, with an integer measurement and
// a boolean control every fourth message
struct Sequence {
    std::vector<double> measurements;
    std::vector<double> controls;
};

Sequence run(CorruptionFunction& function) {
    Sequence s;
    for (int i = 0; i < 12; i++) {
        auto m = measurement("TM_1", (i % 4 == 3) ? Value(100 + i) : Value(100.0 + 0.25 * i), 1.0 * i);
        function.apply(m);
        s.measurements.push_back(m.value.to_double());
    }
    for (int i = 0; i < 12; i++) {
        auto c = control("TC_1", (i % 4 == 3) ? Value(i % 8 == 3) : Value(50.0 - 0.5 * i), 1.0 * i);
        function.apply(c);
        s.controls.push_back(c.value.to_double());
    }
    return s;
}

// The five types as the core has always built them from their description (parameters read the same way)
std::shared_ptr<CorruptionFunction> legacyFunction(const json& config, size_t seed) {
    const std::string type = config.at("type");
    double likelihood = get_or_default(config, {"likelihood"}, 1.0);
    if (type == "NoCorruption") return std::make_shared<NoCorruption>(seed, likelihood);
    if (type == "RandomNoiseMeasurementCorruption") {
        std::pair<double, double> range = {get_or_throw<double>(config, {"noise_min"}), get_or_throw<double>(config, {"noise_max"})};
        return std::make_shared<RandomNoiseMeasurementCorruption>(seed, likelihood, range);
    }
    if (type == "RandomNoiseControlCorruption") {
        std::pair<double, double> range = {get_or_throw<double>(config, {"noise_min"}), get_or_throw<double>(config, {"noise_max"})};
        return std::make_shared<RandomNoiseControlCorruption>(seed, likelihood, range);
    }
    if (type == "ZeroOutMeasurementCorruption") return std::make_shared<ZeroOutMeasurementCorruption>(seed, likelihood, get_or_default(config, {"zero_value"}, 0));
    if (type == "ShiftMeasurementCorruption") return std::make_shared<ShiftMeasurementCorruption>(seed, likelihood, get_or_default(config, {"shift_value"}, 0));
    if (type == "InvertControlCorruption") return std::make_shared<InvertControlCorruption>(seed, likelihood, get_or_default(config, {"invert_factor"}, -1));
    throw std::invalid_argument("not a type of the core: " + type);
}

struct Recorded {
    json config;
    Sequence expected;
};

// Recorded with the functions of the core as they were before the registry (seed kLegacySeed, libstdc++).
// The uncorrupted sequences, for reference:
const std::vector<double> kTrueMeasurements = {0x1.9p+6, 0x1.91p+6, 0x1.92p+6, 0x1.9cp+6, 0x1.94p+6, 0x1.95p+6, 0x1.96p+6, 0x1.acp+6, 0x1.98p+6, 0x1.99p+6, 0x1.9ap+6, 0x1.bcp+6};
const std::vector<double> kTrueControls = {0x1.9p+5, 0x1.8cp+5, 0x1.88p+5, 0x1p+0, 0x1.8p+5, 0x1.7cp+5, 0x1.78p+5, 0x0p+0, 0x1.7p+5, 0x1.6cp+5, 0x1.68p+5, 0x1p+0};

const std::vector<Recorded>& recorded() {
    static const std::vector<Recorded> cases = {
        {{{"type", "NoCorruption"}, {"likelihood", 0.5}}, {kTrueMeasurements, kTrueControls}},
        {{{"type", "RandomNoiseMeasurementCorruption"}, {"likelihood", 0.5}, {"noise_min", -0.3}, {"noise_max", 0.7}},
         {{0x1.8efd59e4b601p+6, 0x1.9009abb2675b2p+6, 0x1.92p+6, 0x1.9cp+6, 0x1.94p+6, 0x1.95p+6, 0x1.977321357eea7p+6, 0x1.acp+6, 0x1.9a4ad50b4c553p+6, 0x1.9a99061761c31p+6, 0x1.9ap+6, 0x1.bcp+6},
          kTrueControls}},
        {{{"type", "RandomNoiseControlCorruption"}, {"noise_min", -2}, {"noise_max", 2}},
         {kTrueMeasurements,
          {0x1.818468bf49a1dp+5, 0x1.7de6f72cd472dp+5, 0x1.951b103271bdbp+5, 0x1p+0, 0x1.8532a34590ed3p+5, 0x1.8512f0731b432p+5, 0x1.83f041f3fc432p+5, 0x1p+0, 0x1.63f09559d5186p+5, 0x1.7a7eab4de4cp+5, 0x1.65bba7c3cb868p+5, 0x1p+0}}},
        // "zero_value", "shift_value" and "invert_factor" are read as integers: 7.9 gives 7, 2.7 gives 2, -1.5 gives -1
        {{{"type", "ZeroOutMeasurementCorruption"}, {"likelihood", 0.4}, {"zero_value", 7.9}},
         {{0x1.cp+2, 0x1.cp+2, 0x1.cp+2, 0x1.cp+2, 0x1.94p+6, 0x1.95p+6, 0x1.96p+6, 0x1.acp+6, 0x1.98p+6, 0x1.99p+6, 0x1.cp+2, 0x1.bcp+6}, kTrueControls}},
        {{{"type", "ZeroOutMeasurementCorruption"}, {"likelihood", 0.4}},
         {{0x0p+0, 0x0p+0, 0x0p+0, 0x0p+0, 0x1.94p+6, 0x1.95p+6, 0x1.96p+6, 0x1.acp+6, 0x1.98p+6, 0x1.99p+6, 0x0p+0, 0x1.bcp+6}, kTrueControls}},
        {{{"type", "ShiftMeasurementCorruption"}, {"likelihood", 0.6}, {"shift_value", 2.7}},
         {{0x1.98p+6, 0x1.99p+6, 0x1.9ap+6, 0x1.a4p+6, 0x1.94p+6, 0x1.95p+6, 0x1.9ep+6, 0x1.acp+6, 0x1.ap+6, 0x1.99p+6, 0x1.a2p+6, 0x1.bcp+6}, kTrueControls}},
        {{{"type", "ShiftMeasurementCorruption"}, {"shift_value", -3}},
         {{0x1.84p+6, 0x1.85p+6, 0x1.86p+6, 0x1.9p+6, 0x1.88p+6, 0x1.89p+6, 0x1.8ap+6, 0x1.ap+6, 0x1.8cp+6, 0x1.8dp+6, 0x1.8ep+6, 0x1.bp+6}, kTrueControls}},
        {{{"type", "InvertControlCorruption"}, {"likelihood", 0.7}},
         {kTrueMeasurements, {-0x1.9p+5, -0x1.8cp+5, -0x1.88p+5, 0x0p+0, 0x1.8p+5, 0x1.7cp+5, -0x1.78p+5, 0x0p+0, -0x1.7p+5, -0x1.6cp+5, -0x1.68p+5, 0x1p+0}}},
        {{{"type", "InvertControlCorruption"}, {"likelihood", 0.7}, {"invert_factor", -1.5}},
         {kTrueMeasurements, {-0x1.9p+5, -0x1.8cp+5, -0x1.88p+5, 0x0p+0, 0x1.8p+5, 0x1.7cp+5, -0x1.78p+5, 0x0p+0, -0x1.7p+5, -0x1.6cp+5, -0x1.68p+5, 0x1p+0}}},
    };
    return cases;
}

template <class T>
std::string saveToString(const T& object) {
    std::ostringstream os(std::ios::binary);
    {
        ser20::BinaryOutputArchive ar(os);
        ar(object);
    }
    return os.str();
}

template <class T>
T loadFromString(const std::string& data) {
    std::istringstream is(data, std::ios::binary);
    ser20::BinaryInputArchive ar(is);
    T object;
    ar(object);
    return object;
}

void expectSequence(const Sequence& actual, const Sequence& expected, const std::string& what) {
    ASSERT_EQ(actual.measurements.size(), expected.measurements.size()) << what;
    ASSERT_EQ(actual.controls.size(), expected.controls.size()) << what;
    for (size_t i = 0; i < expected.measurements.size(); i++) EXPECT_EQ(actual.measurements[i], expected.measurements[i]) << what << ", measurement " << i;
    for (size_t i = 0; i < expected.controls.size(); i++) EXPECT_EQ(actual.controls[i], expected.controls[i]) << what << ", control " << i;
}

}  // namespace

TEST(LegacyCorruption, TheClassesOfTheCoreGiveTheRecordedSequence) {
    for (const auto& c : recorded()) {
        auto function = legacyFunction(c.config, kLegacySeed);
        expectSequence(run(*function), c.expected, c.config.dump());
    }
}

TEST(LegacyCorruption, TheRegistryBuildsTheSameFunctions) {
    auto& registry = CorruptionFunctionRegistry::get();
    for (const char* type : {"NoCorruption", "RandomNoiseMeasurementCorruption", "RandomNoiseControlCorruption", "ZeroOutMeasurementCorruption",
                             "ShiftMeasurementCorruption", "InvertControlCorruption"}) {
        EXPECT_TRUE(registry.has(type)) << type;
        EXPECT_EQ(registry.provider(type), "core") << type;
    }
    for (const auto& c : recorded()) {
        auto function = registry.create(c.config, FunctionContext{kLegacySeed, 0.0});
        ASSERT_NE(function, nullptr);
        expectSequence(run(*function), c.expected, c.config.dump());
        EXPECT_TRUE(function->state(0.0).empty());
    }
}

TEST(LegacyCorruption, ADumpInTheMiddleKeepsTheSequence) {
    for (const auto& c : recorded()) {
        auto function = CorruptionFunctionRegistry::get().create(c.config, FunctionContext{kLegacySeed, 0.0});
        Sequence s;
        for (int i = 0; i < 12; i++) {
            if (i == 5) function = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(function));
            auto m = measurement("TM_1", (i % 4 == 3) ? Value(100 + i) : Value(100.0 + 0.25 * i), 1.0 * i);
            function->apply(m);
            s.measurements.push_back(m.value.to_double());
        }
        for (int i = 0; i < 12; i++) {
            if (i == 5) function = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(function));
            auto ctl = control("TC_1", (i % 4 == 3) ? Value(i % 8 == 3) : Value(50.0 - 0.5 * i), 1.0 * i);
            function->apply(ctl);
            s.controls.push_back(ctl.value.to_double());
        }
        expectSequence(s, c.expected, c.config.dump());
    }
}

TEST(LegacyCorruption, AWrongDescriptionIsRefused) {
    auto& registry = CorruptionFunctionRegistry::get();
    const FunctionContext context{kLegacySeed, 0.0};
    try {
        registry.create(json{{"type", "ShiftMeasurmentCorruption"}}, context);
        FAIL() << "expected invalid_argument";
    } catch (const std::invalid_argument& e) {
        const std::string what = e.what();
        EXPECT_NE(what.find("ShiftMeasurmentCorruption"), std::string::npos) << what;
        EXPECT_NE(what.find("ShiftMeasurementCorruption (core)"), std::string::npos) << what;  // what to write instead
    }
    EXPECT_THROW(registry.create(json{{"likelihood", 0.5}}, context), std::invalid_argument);  // no type
    EXPECT_THROW(registry.create(json{{"type", "RandomNoiseMeasurementCorruption"}, {"noise_min", 0.0}}, context), std::invalid_argument);  // no noise_max
    // The registries are separate: a delay or drop type is not a corruption type
    EXPECT_FALSE(registry.has("fixed"));
    EXPECT_FALSE(ifm::DelayFunctionRegistry::get().has("ShiftMeasurementCorruption"));
}

// ---------------------------------------------------------------------------------------------------------------------
// Plausibility check
// ---------------------------------------------------------------------------------------------------------------------

TEST(PlausibilityCheck, DeviationFromTheTrueValue) {
    const auto check = Plausibility::fromJson({{"abs_tolerance", 0.5}, {"rel_tolerance", 0.01}}, "test");
    // True value 100: tolerance 0.5 + 1 = 1.5
    EXPECT_TRUE(isPlausible(check, {.value = 100.0, .true_value = 100.0}));
    EXPECT_TRUE(isPlausible(check, {.value = 101.5, .true_value = 100.0}));  // on the bound
    EXPECT_TRUE(isPlausible(check, {.value = 98.5, .true_value = 100.0}));
    EXPECT_FALSE(isPlausible(check, {.value = 101.6, .true_value = 100.0}));
    EXPECT_FALSE(isPlausible(check, {.value = 98.4, .true_value = 100.0}));
    // The relative part follows the magnitude of the true value, whatever its sign
    EXPECT_TRUE(isPlausible(check, {.value = -101.5, .true_value = -100.0}));
    EXPECT_FALSE(isPlausible(check, {.value = -101.6, .true_value = -100.0}));
    EXPECT_FALSE(checkPlausibility(check, {.value = 101.6, .true_value = 100.0}).deviation);
    EXPECT_TRUE(checkPlausibility(check, {.value = 101.6, .true_value = 100.0}).range);

    // One tolerance alone: the other counts as zero
    const auto relative = Plausibility::fromJson({{"rel_tolerance", 0.1}}, "test");
    EXPECT_TRUE(isPlausible(relative, {.value = 0.0, .true_value = 0.0}));
    EXPECT_FALSE(isPlausible(relative, {.value = 1e-9, .true_value = 0.0}));
    EXPECT_TRUE(isPlausible(relative, {.value = 11.0, .true_value = 10.0}));

    // No tolerance: the deviation is not tested; an unknown true value: neither
    EXPECT_TRUE(isPlausible(Plausibility::fromJson(json::object(), "test"), {.value = 1e9, .true_value = 0.0}));
    EXPECT_TRUE(isPlausible(check, {.value = 1e9}));
}

TEST(PlausibilityCheck, RateOfChangeAgainstTheLastValueDelivered) {
    const auto check = Plausibility::fromJson({{"max_rate", 2.0}}, "test");
    // 2 per second: after 0.5 s the value may have moved by 1
    EXPECT_TRUE(isPlausible(check, {.value = 11.0, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = 0.5}));
    EXPECT_FALSE(isPlausible(check, {.value = 11.1, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = 0.5}));
    EXPECT_FALSE(checkPlausibility(check, {.value = 8.8, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = 0.5}).rate);
    // Without a last value there is nothing to compare with
    EXPECT_TRUE(isPlausible(check, {.value = 1e6, .true_value = 10.0}));
    // The true value jumped (a line tripped): a value between the last one and the true one is not held against
    EXPECT_TRUE(isPlausible(check, {.value = 0.0, .true_value = 0.0, .has_last = true, .last_value = 300.0, .elapsed = 1.0}));
    EXPECT_TRUE(isPlausible(check, {.value = 150.0, .true_value = 0.0, .has_last = true, .last_value = 300.0, .elapsed = 1.0}));
    EXPECT_FALSE(isPlausible(check, {.value = -5.0, .true_value = 0.0, .has_last = true, .last_value = 300.0, .elapsed = 1.0}));
    EXPECT_FALSE(isPlausible(check, {.value = 303.0, .true_value = 0.0, .has_last = true, .last_value = 300.0, .elapsed = 1.0}));
    // A receiver does not know the true value: no exception
    EXPECT_FALSE(isPlausible(check, {.value = 0.0, .has_last = true, .last_value = 300.0, .elapsed = 1.0}));
    // Same instant: only a step the true value made passes; a message out of order: the time between the two counts
    EXPECT_TRUE(isPlausible(check, {.value = 10.0, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = 0.0}));
    EXPECT_FALSE(isPlausible(check, {.value = 10.5, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = 0.0}));
    EXPECT_TRUE(isPlausible(check, {.value = 11.0, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = -0.5}));
    EXPECT_FALSE(isPlausible(check, {.value = 11.1, .true_value = 10.0, .has_last = true, .last_value = 10.0, .elapsed = -0.5}));
}

TEST(PlausibilityCheck, RangeQualityAndNumbersThatAreNot) {
    const auto check = Plausibility::fromJson({{"min", 0.0}, {"max", 420.0}}, "test");
    EXPECT_TRUE(isPlausible(check, {.value = 0.0, .true_value = 225.0}));
    EXPECT_TRUE(isPlausible(check, {.value = 420.0, .true_value = 225.0}));
    EXPECT_FALSE(isPlausible(check, {.value = 420.5, .true_value = 225.0}));
    EXPECT_FALSE(checkPlausibility(check, {.value = -0.1, .true_value = 225.0}).range);
    // One bound only
    const auto floor_only = Plausibility::fromJson({{"min", 0.0}}, "test");
    EXPECT_TRUE(isPlausible(floor_only, {.value = 1e12}));
    EXPECT_FALSE(isPlausible(floor_only, {.value = -1.0}));
    // A value flagged invalid is never plausible, whatever it is
    EXPECT_FALSE(isPlausible(check, {.value = 225.0, .true_value = 225.0, .invalid_quality = true}));
    EXPECT_FALSE(checkPlausibility(check, {.value = 225.0, .true_value = 225.0, .invalid_quality = true}).quality);
    // Nor is a value that is not a finite number, even when nothing is tested
    const auto nothing = Plausibility::fromJson(json::object(), "test");
    EXPECT_FALSE(nothing.testsAnything());
    EXPECT_TRUE(isPlausible(nothing, {.value = 1e300}));
    EXPECT_FALSE(isPlausible(nothing, {.value = std::numeric_limits<double>::quiet_NaN()}));
    EXPECT_FALSE(isPlausible(nothing, {.value = std::numeric_limits<double>::infinity()}));
    EXPECT_FALSE(checkPlausibility(nothing, {.value = std::numeric_limits<double>::infinity()}).finite);
}

TEST(PlausibilityCheck, AStateIsJudgedOnItsRangeAndQualityOnly) {
    const auto check = Plausibility::fromJson({{"abs_tolerance", 0.1}, {"max_rate", 0.01}, {"min", 0}, {"max", 1}}, "test");
    // A wrong but valid position: plausible, although it is far from the true one and changed at once
    EXPECT_TRUE(isPlausible(check, {.value = 1.0, .true_value = 0.0, .is_state = true, .has_last = true, .last_value = 0.0, .elapsed = 0.001}));
    // The same as an analogue value is not
    EXPECT_FALSE(isPlausible(check, {.value = 1.0, .true_value = 0.0, .has_last = true, .last_value = 0.0, .elapsed = 0.001}));
    // A state out of the valid ones, or flagged invalid, is not
    EXPECT_FALSE(isPlausible(check, {.value = 2.0, .true_value = 0.0, .is_state = true}));
    EXPECT_FALSE(isPlausible(check, {.value = 1.0, .true_value = 1.0, .is_state = true, .invalid_quality = true}));
}

TEST(PlausibilityCheck, DescriptionIsValidatedAndGivenBack) {
    EXPECT_THROW(Plausibility::fromJson({{"tolerance", 0.1}}, "test"), std::invalid_argument);
    EXPECT_THROW(Plausibility::fromJson({{"abs_tolerance", -0.1}}, "test"), std::invalid_argument);
    EXPECT_THROW(Plausibility::fromJson({{"rel_tolerance", "5 %"}}, "test"), std::invalid_argument);
    EXPECT_THROW(Plausibility::fromJson({{"max_rate", -1.0}}, "test"), std::invalid_argument);
    EXPECT_THROW(Plausibility::fromJson({{"min", 2.0}, {"max", 1.0}}, "test"), std::invalid_argument);
    EXPECT_THROW(Plausibility::fromJson(json::array({0.1}), "test"), std::invalid_argument);
    try {
        Plausibility::fromJson({{"tolerance", 0.1}}, "Corruption function 'bias'");
        FAIL() << "expected invalid_argument";
    } catch (const std::invalid_argument& e) {
        const std::string what = e.what();
        EXPECT_NE(what.find("Corruption function 'bias'"), std::string::npos) << what;
        EXPECT_NE(what.find("abs_tolerance, rel_tolerance, max_rate, min, max"), std::string::npos) << what;
    }

    const json description = {{"abs_tolerance", 0.5}, {"rel_tolerance", 0.0}, {"max_rate", 2.0}, {"min", -10.0}, {"max", 10.0}};
    const auto check = Plausibility::fromJson(description, "test");
    EXPECT_TRUE(check.tests_deviation);
    EXPECT_TRUE(check.testsRate());
    EXPECT_TRUE(check.testsRange());
    EXPECT_EQ(check.toJson(), description);
    EXPECT_EQ(Plausibility::fromJson(json::object(), "test").toJson(), json::object());

    const auto copy = loadFromString<Plausibility>(saveToString(check));
    EXPECT_EQ(copy.toJson(), description);
}
