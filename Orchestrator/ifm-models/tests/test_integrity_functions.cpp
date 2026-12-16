/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the corruption functions: the types of the core on a recorded sequence, through their classes and through
// the registry; the plausibility check; the integrity functions of the models (selection of the signals, time window,
// effects, credibility).

#include "CorruptionFunctions.h"
#include "FunctionRegistry.h"
#include "IntegrityFunctions.h"
#include "Plausibility.h"
#include "Seeding.h"
#include "../utils/JsonExtension.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using ifm::CorruptionFunctionRegistry;
using ifm::FunctionContext;
using ifm::IntegrityFunction;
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

// --- Helpers of the integrity function tests --------------------------------------------------------------------------

tase2::Tase2Extension tagged(tase2::SignalisationType type, int validity = tase2::QUALITY_VALIDITY_GOOD) {
    return tase2::Tase2Extension("tase2_id", type, tase2::getDefaultCause(type), validity, false);
}

const tase2::SignalisationType TM = tase2::SignalisationType::TM;
const tase2::SignalisationType TS = tase2::SignalisationType::TS;

std::shared_ptr<CorruptionFunction> make(const json& config, uint64_t seed = 42, double now = 0.0) {
    return CorruptionFunctionRegistry::get().create(config, FunctionContext{seed, now});
}

// The value delivered for a measurement of 'value' at 'time'
double through(CorruptionFunction& function, const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt,
               const std::string& topic = "topic") {
    auto m = measurement(id, value, time, std::move(tase2), topic);
    function.apply(m);
    return m.value.to_double();
}

double throughControl(CorruptionFunction& function, const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt) {
    auto c = control(id, value, time, std::move(tase2));
    function.apply(c);
    return c.value.to_double();
}

// What the error message of a refused description says
std::string refusal(const json& config) {
    try {
        make(config);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

void expectRefused(const json& config, const std::string& must_say) {
    const std::string what = refusal(config);
    EXPECT_FALSE(what.empty()) << "accepted: " << config.dump();
    EXPECT_NE(what.find(must_say), std::string::npos) << config.dump() << " refused with: " << what;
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

// ---------------------------------------------------------------------------------------------------------------------
// Integrity functions: registration, simple effects, time window, selection of the signals
// ---------------------------------------------------------------------------------------------------------------------

TEST(IntegrityFunction, TheModelsRegisterTheirTypesNextToThoseOfTheCore) {
    auto& registry = CorruptionFunctionRegistry::get();
    for (const char* type : {"bias", "gain", "constant"}) {
        EXPECT_TRUE(registry.has(type)) << type;
        EXPECT_EQ(registry.provider(type), "ifm-models") << type;
    }
    EXPECT_EQ(registry.provider("ShiftMeasurementCorruption"), "core");
    EXPECT_NE(std::dynamic_pointer_cast<IntegrityFunction>(make({{"type", "bias"}, {"value", 1.0}})), nullptr);
}

TEST(IntegrityFunction, ABiasIsThereOnEveryMessageNotNowAndThen) {
    auto bias = make({{"type", "bias"}, {"value", 0.5}});
    for (int i = 0; i < 200; i++) EXPECT_DOUBLE_EQ(through(*bias, "TM_1", 100.0 + i, 0.1 * i), 100.5 + i) << i;
    // Relative to the magnitude of the value: a positive bias raises the reading whatever its sign
    auto relative = make({{"type", "bias"}, {"value", 0.1}, {"relative", true}});
    EXPECT_DOUBLE_EQ(through(*relative, "TM_1", 200.0, 0.0), 220.0);
    EXPECT_DOUBLE_EQ(through(*relative, "TM_1", -200.0, 1.0), -180.0);
    EXPECT_DOUBLE_EQ(through(*relative, "TM_1", 0.0, 2.0), 0.0);
    // An analogue value sent as an integer stays an integer: the result is rounded
    auto m = measurement("TM_1", Value(225), 3.0, tagged(TM));
    bias->apply(m);
    EXPECT_TRUE(std::holds_alternative<int>(m.value.value));
    EXPECT_EQ(m.value.to_double(), 226.0);
}

TEST(IntegrityFunction, GainAndConstant) {
    auto gain = make({{"type", "gain"}, {"factor", 1.05}});
    EXPECT_DOUBLE_EQ(through(*gain, "TM_1", 200.0, 0.0), 210.0);
    EXPECT_DOUBLE_EQ(through(*gain, "TM_1", -40.0, 1.0), -42.0);
    auto constant = make({{"type", "constant"}, {"value", 0.0}});
    EXPECT_DOUBLE_EQ(through(*constant, "TM_1", 200.0, 0.0), 0.0);
    EXPECT_DOUBLE_EQ(through(*constant, "TM_1", 201.0, 1.0), 0.0);
}

TEST(IntegrityFunction, ActsOnTheKindsOfSignalItIsToldTo) {
    // By default a bias acts on analogue measurements only
    auto bias = make({{"type", "bias"}, {"value", 1.0}});
    EXPECT_EQ(through(*bias, "A", 10.0, 0.0), 11.0);                      // a number without a tag: analogue
    EXPECT_EQ(through(*bias, "A", 10.0, 0.0, tagged(TM)), 11.0);          // a measurement (TM)
    EXPECT_EQ(through(*bias, "S", Value(true), 0.0), 1.0);                // a boolean without a tag: a status
    EXPECT_EQ(through(*bias, "S", Value(2), 0.0), 2.0);                   // an integer without a tag: a status
    EXPECT_EQ(through(*bias, "S", 10.0, 0.0, tagged(TS)), 10.0);          // a signalisation (TS), whatever its type
    EXPECT_EQ(throughControl(*bias, "C", 10.0, 0.0), 10.0);               // a control

    // The inversion of the controls, as a gain
    auto invert = make({{"type", "gain"}, {"factor", -1.0}, {"kinds", {"control"}}});
    EXPECT_EQ(throughControl(*invert, "C", 50.0, 0.0), -50.0);
    EXPECT_EQ(throughControl(*invert, "C", 50.0, 0.0, tagged(tase2::SignalisationType::TVC)), -50.0);
    EXPECT_EQ(through(*invert, "A", 50.0, 0.0), 50.0);
    // The general interrogation is not a signal: never touched
    auto cg = control("CG", Value(7), 0.0, tagged(tase2::SignalisationType::CG));
    invert->apply(cg);
    EXPECT_EQ(cg.value.to_double(), 7.0);
    // A boolean has no arithmetic: left as it is, and counted
    EXPECT_EQ(throughControl(*invert, "C", Value(true), 0.0), 1.0);
    EXPECT_EQ(invert->state(0.0)["left_unchanged"]["not_applicable"], 1);

    // Several kinds
    auto both = make({{"type", "constant"}, {"value", 1.0}, {"kinds", {"analogue", "status", "control"}}});
    EXPECT_EQ(through(*both, "A", 10.0, 0.0), 1.0);
    EXPECT_EQ(through(*both, "S", Value(false), 0.0), 1.0);
    EXPECT_EQ(throughControl(*both, "C", 10.0, 0.0), 1.0);
}

TEST(IntegrityFunction, TimeWindow) {
    // Simulation times by default; the start belongs to the window, the end does not. The time of a message is the
    // time at which it leaves the element.
    auto absolute = make({{"type", "bias"}, {"value", 1.0}, {"start", 10.0}, {"duration", 5.0}}, 42, 3.0);
    EXPECT_EQ(through(*absolute, "A", 0.0, 9.999), 0.0);
    EXPECT_EQ(through(*absolute, "A", 0.0, 10.0), 1.0);
    EXPECT_EQ(through(*absolute, "A", 0.0, 14.999), 1.0);
    EXPECT_EQ(through(*absolute, "A", 0.0, 15.0), 0.0);
    EXPECT_EQ(through(*absolute, "A", 0.0, 12.0), 1.0);  // a late message of the window, after one that followed it

    // "in 5 s, for 10 s" from the moment the function takes effect (here t = 300)
    auto relative = make({{"type", "bias"}, {"value", 1.0}, {"relative_times", true}, {"start", 5.0}, {"duration", 10.0}}, 42, 300.0);
    EXPECT_EQ(through(*relative, "A", 0.0, 304.9), 0.0);
    EXPECT_EQ(through(*relative, "A", 0.0, 305.0), 1.0);
    EXPECT_EQ(through(*relative, "A", 0.0, 314.9), 1.0);
    EXPECT_EQ(through(*relative, "A", 0.0, 315.0), 0.0);

    // No start: from the moment the function takes effect; no duration: until it is replaced or ended
    auto open = make({{"type", "bias"}, {"value", 1.0}}, 42, 50.0);
    EXPECT_EQ(through(*open, "A", 0.0, 49.0), 0.0);
    EXPECT_EQ(through(*open, "A", 0.0, 50.0), 1.0);
    EXPECT_EQ(through(*open, "A", 0.0, 1e9), 1.0);
    auto integrity = std::dynamic_pointer_cast<IntegrityFunction>(open);
    ASSERT_NE(integrity, nullptr);
    EXPECT_EQ(integrity->from(), 50.0);
    EXPECT_FALSE(std::isfinite(integrity->to()));
    integrity->endAt(80.0);  // what a live "clear" does
    EXPECT_EQ(through(*open, "A", 0.0, 79.0), 1.0);
    EXPECT_EQ(through(*open, "A", 0.0, 80.0), 0.0);
    integrity->endAt(90.0);  // never extends
    EXPECT_EQ(integrity->to(), 80.0);

    const json state = absolute->state(12.0);
    EXPECT_EQ(state["effect"], "bias");
    EXPECT_EQ(state["from"], 10.0);
    EXPECT_EQ(state["to"], 15.0);
    EXPECT_EQ(state["active"], true);
    EXPECT_EQ(state["corrupted"], 3);
    EXPECT_EQ(absolute->state(20.0)["active"], false);
    EXPECT_FALSE(open->state(60.0).contains("to") && !open->state(60.0)["to"].is_null() && open->state(60.0)["to"] != 80.0);
}

TEST(IntegrityFunction, SelectionByIdentifierAndTopic) {
    auto listed = make({{"type", "bias"}, {"value", 1.0}, {"signals", {"SUB1_LINE_A_P", "SUB1_LINE_B_P"}}});
    EXPECT_EQ(through(*listed, "SUB1_LINE_A_P", 0.0, 0.0), 1.0);
    EXPECT_EQ(through(*listed, "SUB1_LINE_B_P", 0.0, 0.0), 1.0);
    EXPECT_EQ(through(*listed, "SUB1_LINE_C_P", 0.0, 0.0), 0.0);
    EXPECT_EQ(through(*listed, "SUB1_LINE_A_", 0.0, 0.0), 0.0);
    EXPECT_EQ(through(*listed, "", 0.0, 0.0), 0.0);

    // '*' stands for any text, anywhere and several times
    struct Case { const char* pattern; std::vector<const char*> in; std::vector<const char*> out; };
    const std::vector<Case> cases = {
        {"SUB1_*", {"SUB1_", "SUB1_LINE_A_P"}, {"SUB2_LINE_A_P", "SUB1", "XSUB1_A"}},
        {"*_P", {"_P", "SUB1_LINE_A_P"}, {"SUB1_LINE_A_Q", "SUB1_LINE_A_P_"}},
        {"SUB1_*_P", {"SUB1__P", "SUB1_LINE_A_P"}, {"SUB1_P", "SUB1_LINE_A_Q", "SUB2_LINE_A_P"}},
        {"*LINE*", {"LINE", "SUB1_LINE_A_P"}, {"SUB1_LIN_E", ""}},
        {"SUB*_LINE_*_P*", {"SUB1_LINE_A_P", "SUB_LINE__P1"}, {"SUB1_LINE_P", "SUB1_BUS_A_P"}},
        {"*A*A*", {"AA", "xAyAz"}, {"A", "xAy"}},
        {"*", {"", "anything"}, {}},
    };
    for (const auto& c : cases) {
        auto f = make({{"type", "bias"}, {"value", 1.0}, {"signals", {c.pattern}}});
        for (const char* id : c.in) EXPECT_EQ(through(*f, id, 0.0, 0.0), 1.0) << c.pattern << " should select " << id;
        for (const char* id : c.out) EXPECT_EQ(through(*f, id, 0.0, 0.0), 0.0) << c.pattern << " should not select " << id;
    }

    // By topic, and by both: a signal must then match one entry of each list
    auto by_topic = make({{"type", "bias"}, {"value", 1.0}, {"topics", {"substation_1", "area_north_*"}}});
    EXPECT_EQ(through(*by_topic, "X", 0.0, 0.0, std::nullopt, "substation_1"), 1.0);
    EXPECT_EQ(through(*by_topic, "X", 0.0, 0.0, std::nullopt, "area_north_7"), 1.0);
    EXPECT_EQ(through(*by_topic, "X", 0.0, 0.0, std::nullopt, "substation_10"), 0.0);
    auto by_both = make({{"type", "bias"}, {"value", 1.0}, {"topics", {"substation_1"}}, {"signals", {"*_P"}}});
    EXPECT_EQ(through(*by_both, "LINE_A_P", 0.0, 0.0, std::nullopt, "substation_1"), 1.0);
    EXPECT_EQ(through(*by_both, "LINE_A_Q", 0.0, 0.0, std::nullopt, "substation_1"), 0.0);
    EXPECT_EQ(through(*by_both, "LINE_A_P", 0.0, 0.0, std::nullopt, "substation_2"), 0.0);

    // A long list of identifiers (looked up by hash) selects the same signals as a short one (compared one by one)
    json many = json::array();
    for (int i = 0; i < 100; i++) many.push_back("SUB" + std::to_string(i) + "_LINE_P");
    auto long_list = make({{"type", "bias"}, {"value", 1.0}, {"signals", many}});
    for (int i = 0; i < 200; i++) {
        const std::string id = "SUB" + std::to_string(i) + "_LINE_P";
        EXPECT_EQ(through(*long_list, id, 0.0, 0.0), i < 100 ? 1.0 : 0.0) << id;
    }
    EXPECT_EQ(through(*long_list, "SUB5_LINE_Q", 0.0, 0.0), 0.0);  // same length as a listed one
    EXPECT_EQ(through(*long_list, "a much longer identifier than any of the listed ones, beyond the sixty-three characters", 0.0, 0.0), 0.0);
}

TEST(IntegrityFunction, AShareOfTheSignalsIsAStableChoicePerSignal) {
    const int signals = 20000;
    auto name = [](int i) { return "SUB" + std::to_string(i / 40) + "_BAY" + std::to_string(i % 40) + "_P_value"; };
    auto chosen = [&](CorruptionFunction& f) {
        std::set<int> set;
        for (int i = 0; i < signals; i++)
            if (through(f, name(i), 0.0, 1.0) != 0.0) set.insert(i);
        return set;
    };

    auto fifth = make({{"type", "bias"}, {"value", 1.0}, {"share", 0.2}}, 1001);
    const auto first = chosen(*fifth);
    // The share is that of the signals: 20 % within three standard deviations of a binomial draw
    const double sigma = std::sqrt(signals * 0.2 * 0.8);
    EXPECT_NEAR(static_cast<double>(first.size()), signals * 0.2, 3 * sigma);
    // The same signals at every message, whatever the order and the time
    for (int round = 0; round < 3; round++) {
        for (int i = signals - 1; i >= 0; i -= 7) {
            const bool hit = through(*fifth, name(i), 5.0, 10.0 * round + i * 1e-3) != 5.0;
            ASSERT_EQ(hit, first.count(i) == 1) << name(i);
        }
    }
    // The same function on the same element in another run: the same signals
    EXPECT_EQ(chosen(*make({{"type", "bias"}, {"value", 1.0}, {"share", 0.2}}, 1001)), first);
    // Another element (another seed): other signals, overlapping as two independent choices do (4 %)
    const auto other = chosen(*make({{"type", "bias"}, {"value", 1.0}, {"share", 0.2}}, 1002));
    std::vector<int> common;
    std::set_intersection(first.begin(), first.end(), other.begin(), other.end(), std::back_inserter(common));
    EXPECT_NEAR(static_cast<double>(common.size()), signals * 0.04, 3 * std::sqrt(signals * 0.04 * 0.96));
    // "selection_seed" names the choice: two functions that give the same one act on the same signals wherever they are
    const auto pinned_a = chosen(*make({{"type", "bias"}, {"value", 1.0}, {"share", 0.2}, {"selection_seed", 7}}, 1));
    const auto pinned_b = chosen(*make({{"type", "constant"}, {"value", 9.0}, {"share", 0.2}, {"selection_seed", 7}}, 2));
    EXPECT_EQ(pinned_a, pinned_b);
    EXPECT_NE(pinned_a, first);
    EXPECT_NEAR(static_cast<double>(pinned_a.size()), signals * 0.2, 3 * sigma);
    // The share applies to what the rest of the selection keeps; a larger share keeps the signals of a smaller one
    auto half_of_sub1 = make({{"type", "bias"}, {"value", 1.0}, {"share", 0.5}, {"signals", {"SUB1_*"}}}, 1001);
    int hits = 0;
    for (int i = 0; i < signals; i++) {
        const bool hit = through(*half_of_sub1, name(i), 0.0, 1.0) != 0.0;
        if (hit) { hits++; EXPECT_EQ(i / 40, 1) << name(i); }
    }
    EXPECT_GT(hits, 8);
    EXPECT_LT(hits, 32);
    const auto half = chosen(*make({{"type", "bias"}, {"value", 1.0}, {"share", 0.5}}, 1001));
    EXPECT_TRUE(std::includes(half.begin(), half.end(), first.begin(), first.end()));
    // All of them
    EXPECT_EQ(chosen(*make({{"type", "bias"}, {"value", 1.0}, {"share", 1.0}}, 1001)).size(), static_cast<size_t>(signals));
}

TEST(IntegrityFunction, TheHashOfAnIdentifierIsTheSameEverywhere) {
    // Recorded values: the choice of a share of the signals must not depend on the platform or the library
    EXPECT_EQ(ifm::integrity::hashIdentifier(""), 4654505885621677629ULL);
    EXPECT_EQ(ifm::integrity::hashIdentifier("TM_1"), 809644578487941170ULL);
    EXPECT_EQ(ifm::integrity::hashIdentifier("NETWORK_LINE_P1_value"), 6362209489422064644ULL);
    EXPECT_NE(ifm::integrity::hashIdentifier("NETWORK_LINE_P1_value"), ifm::integrity::hashIdentifier("NETWORK_LINE_P2_value"));
    EXPECT_NE(ifm::integrity::hashIdentifier("ab"), ifm::integrity::hashIdentifier("ba"));
    EXPECT_NE(ifm::integrity::hashIdentifier(std::string("a\0", 2)), ifm::integrity::hashIdentifier("a"));
}

TEST(IntegrityFunction, AWrongDescriptionIsRefusedWithWhatToWrite) {
    expectRefused({{"type", "bias"}}, "'value'");
    expectRefused({{"type", "bias"}, {"value", "big"}}, "'value' must be a number");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"likelihood", 0.5}}, "unknown parameter 'likelihood'");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"likelihood", 0.5}}, "share");  // the list of what can be written
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"factor", 2.0}}, "unknown parameter 'factor'");
    expectRefused({{"type", "gain"}}, "'factor'");
    expectRefused({{"type", "constant"}}, "'value'");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"relative", 1}}, "'relative' must be true or false");
    // Window
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"duration", 0.0}}, "'duration' must be positive");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"duration", -3.0}}, "'duration' must be positive");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"start", "now"}}, "'start' must be a number");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"relative_times", true}, {"start", -1.0}}, "'start' must be non-negative");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"relative_times", "yes"}}, "'relative_times' must be true or false");
    // Selection
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"kinds", {"analog"}}}, "unknown kind 'analog' (analogue, status, control)");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"kinds", "analogue"}}, "'kinds' must be a list");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"kinds", json::array()}}, "'kinds' must not be empty");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"kinds", {"status"}}}, "does not act on kind 'status' (analogue, control)");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"share", 0.0}}, "'share' must be in ]0, 1]");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"share", 1.5}}, "'share' must be in ]0, 1]");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"signals", "SUB1_*"}}, "'signals' must be a list");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"signals", json::array()}}, "'signals' must not be empty");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"signals", {""}}}, "empty");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"signals", {3}}}, "'signals' must be a list of identifiers");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"topics", json::array()}}, "'topics' must not be empty");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"selection_seed", -1}}, "'selection_seed' must be a non-negative integer");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"max_signals", 0}}, "'max_signals'");
    // A valid description, for contrast
    EXPECT_EQ(refusal({{"type", "bias"}, {"value", 1.0}, {"relative", false}, {"signals", {"A*"}}, {"topics", {"t"}}, {"kinds", {"analogue", "control"}},
                       {"share", 0.5}, {"selection_seed", 3}, {"start", 1.0}, {"duration", 2.0}, {"relative_times", true}, {"max_signals", 10}}), "");
}

TEST(IntegrityFunction, ADumpInTheMiddleChangesNothing) {
    const json config = {{"type", "bias"}, {"value", 0.5}, {"share", 0.5}, {"signals", {"SUB*", "OTHER"}}, {"topics", {"topic"}}, {"start", 2.0}, {"duration", 10.0}};
    auto original = make(config, 77);
    for (int i = 0; i < 50; i++) through(*original, "SUB" + std::to_string(i % 10), 1.0, 0.1 * i);
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(original));
    ASSERT_NE(std::dynamic_pointer_cast<IntegrityFunction>(restored), nullptr);
    EXPECT_EQ(restored->state(5.0), original->state(5.0));
    for (int i = 50; i < 200; i++) {
        const std::string id = i % 11 == 0 ? "OTHER" : "SUB" + std::to_string(i % 10);
        ASSERT_EQ(through(*restored, id, 1.0, 0.1 * i), through(*original, id, 1.0, 0.1 * i)) << i;
    }
    EXPECT_EQ(restored->state(30.0), original->state(30.0));
}
