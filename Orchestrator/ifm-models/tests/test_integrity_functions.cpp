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
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <random>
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

// What the registry answers when a description is only checked (a command that is received), at simulation time 'now'
std::string refusalWhenChecked(const json& config, double now) {
    try {
        FunctionContext context{42, now};
        context.validate_only = true;
        CorruptionFunctionRegistry::get().create(config, context);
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
    for (const char* type : {"bias", "gain", "constant", "drift", "noise", "spikes", "frozen", "replay"}) {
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

// ---------------------------------------------------------------------------------------------------------------------
// Integrity functions: effects that depend on time, on chance or on what the signal did before
// ---------------------------------------------------------------------------------------------------------------------

TEST(IntegrityEffect, DriftGrowsFromTheStartOfTheWindowUpToItsCap) {
    auto drift = make({{"type", "drift"}, {"rate", 0.1}, {"cap", 1.0}, {"start", 10.0}});
    EXPECT_DOUBLE_EQ(through(*drift, "A", 50.0, 10.0), 50.0);
    EXPECT_DOUBLE_EQ(through(*drift, "A", 50.0, 15.0), 50.5);
    EXPECT_DOUBLE_EQ(through(*drift, "A", 50.0, 20.0), 51.0);
    EXPECT_DOUBLE_EQ(through(*drift, "A", 50.0, 300.0), 51.0);  // capped
    EXPECT_DOUBLE_EQ(through(*drift, "A", 50.0, 12.0), 50.2);   // a late message: the drift of its own time
    EXPECT_DOUBLE_EQ(through(*drift, "B", -7.0, 15.0), -6.5);   // every selected signal drifts alike

    // Against the closed form, downwards and without a cap, at random times
    auto down = make({{"type", "drift"}, {"rate", -0.02}}, 42, 100.0);
    std::mt19937_64 rng(5);
    for (int i = 0; i < 1000; i++) {
        const double t = 100.0 + std::uniform_real_distribution<double>(0.0, 5000.0)(rng);
        const double x = std::uniform_real_distribution<double>(-400.0, 400.0)(rng);
        // The value and the drift may cancel: the tolerance follows the terms, not the result
        const double drifted = 0.02 * (t - 100.0);
        ASSERT_NEAR(through(*down, "A", x, t), x - drifted, 1e-12 * (std::abs(x) + drifted + 1.0));
    }
    // Relative: the rate and the cap are fractions of the magnitude of the value
    auto relative = make({{"type", "drift"}, {"rate", 0.01}, {"cap", 0.05}, {"relative", true}}, 42, 0.0);
    EXPECT_DOUBLE_EQ(through(*relative, "A", 200.0, 2.0), 204.0);
    EXPECT_DOUBLE_EQ(through(*relative, "A", -200.0, 2.0), -196.0);
    EXPECT_DOUBLE_EQ(through(*relative, "A", 200.0, 60.0), 210.0);

    expectRefused({{"type", "drift"}}, "'rate'");
    expectRefused({{"type", "drift"}, {"rate", 0.1}, {"cap", 0.0}}, "'cap' must be positive");
}

TEST(IntegrityEffect, NoiseIsGaussianAndDrawnFromTheStreamOfTheFunction) {
    const uint64_t seed = 987654321987ULL;
    auto noise = make({{"type", "noise"}, {"stddev", 0.5}}, seed);
    // A plain reference: the same engine and a normal draw per message
    std::mt19937 reference(seed);
    double sum = 0, sum_squares = 0;
    const int n = 200000;
    for (int i = 0; i < n; i++) {
        const double x = 100.0 + (i % 50);
        const double expected = x + std::normal_distribution<double>(0.0, 1.0)(reference) * 0.5;
        const double delivered = through(*noise, "A", x, 0.01 * i);
        ASSERT_EQ(delivered, expected) << i;
        sum += delivered - x;
        sum_squares += (delivered - x) * (delivered - x);
    }
    // And the closed form: mean 0 and deviation 0.5 (within four standard errors)
    EXPECT_NEAR(sum / n, 0.0, 4 * 0.5 / std::sqrt(n));
    EXPECT_NEAR(std::sqrt(sum_squares / n), 0.5, 4 * 0.5 / std::sqrt(2.0 * n));

    // Messages the function does not act on take nothing from the stream
    auto selective = make({{"type", "noise"}, {"stddev", 0.5}, {"signals", {"A"}}, {"start", 5.0}}, seed);
    std::mt19937 again(seed);
    for (int i = 0; i < 1000; i++) {
        through(*selective, "B", 1.0, 5.0 + i);              // not selected
        through(*selective, "A", Value(true), 5.0 + i);      // not an analogue value
        through(*selective, "A", 1.0, 4.0);                  // before the window
        const double expected = 10.0 + std::normal_distribution<double>(0.0, 1.0)(again) * 0.5;
        ASSERT_EQ(through(*selective, "A", 10.0, 5.0 + i), expected) << i;
    }

    // Relative: the deviation follows the magnitude of the value
    auto relative = make({{"type", "noise"}, {"stddev", 0.01}, {"relative", true}}, seed);
    double squares_small = 0, squares_large = 0;
    for (int i = 0; i < 20000; i++) {
        const double small = through(*relative, "A", 10.0, i) - 10.0;
        const double large = through(*relative, "A", -1000.0, i) + 1000.0;
        squares_small += small * small;
        squares_large += large * large;
    }
    EXPECT_NEAR(std::sqrt(squares_small / 20000), 0.1, 0.004);
    EXPECT_NEAR(std::sqrt(squares_large / 20000), 10.0, 0.4);
    EXPECT_EQ(through(*relative, "A", 0.0, 0.0), 0.0);

    // No deviation: nothing changes
    auto none = make({{"type", "noise"}, {"stddev", 0.0}}, seed);
    EXPECT_EQ(through(*none, "A", 3.25, 0.0), 3.25);
    EXPECT_EQ(none->state(0.0)["corrupted"], 0);
    expectRefused({{"type", "noise"}, {"stddev", -0.1}}, "'stddev' must be non-negative");
    expectRefused({{"type", "noise"}}, "'stddev'");
}

TEST(IntegrityEffect, SpikesComeNowAndThenOnTheSelectedSignals) {
    const uint64_t seed = 31337;
    auto spikes = make({{"type", "spikes"}, {"probability", 0.02}, {"magnitude", 40.0}}, seed);
    const int n = 200000;
    int up = 0, down = 0;
    for (int i = 0; i < n; i++) {
        const double delivered = through(*spikes, "A", 100.0, 0.01 * i);
        if (delivered == 140.0) up++;
        else if (delivered == 60.0) down++;
        else ASSERT_EQ(delivered, 100.0) << i;
    }
    // 2 % of the messages, half up and half down (binomial, four standard deviations)
    EXPECT_NEAR(up + down, n * 0.02, 4 * std::sqrt(n * 0.02 * 0.98));
    EXPECT_NEAR(up, n * 0.01, 4 * std::sqrt(n * 0.01 * 0.99));
    EXPECT_EQ(spikes->state(0.0)["corrupted"], up + down);

    // Every message with probability 1; relative to the value
    auto always = make({{"type", "spikes"}, {"probability", 1.0}, {"magnitude", 0.5}, {"relative", true}}, seed);
    for (int i = 0; i < 100; i++) {
        const double delivered = through(*always, "A", -200.0, i);
        EXPECT_TRUE(delivered == -100.0 || delivered == -300.0) << delivered;
    }
    expectRefused({{"type", "spikes"}, {"magnitude", 1.0}}, "'probability'");
    expectRefused({{"type", "spikes"}, {"probability", 0.0}, {"magnitude", 1.0}}, "'probability' must be in ]0, 1]");
    expectRefused({{"type", "spikes"}, {"probability", 1.5}, {"magnitude", 1.0}}, "'probability' must be in ]0, 1]");
    expectRefused({{"type", "spikes"}, {"probability", 0.5}, {"magnitude", 0.0}}, "'magnitude' must be positive");
}

TEST(IntegrityEffect, AFrozenSignalKeepsTheFirstValueOfTheWindow) {
    auto frozen = make({{"type", "frozen"}, {"start", 10.0}, {"duration", 20.0}});
    // Before the window: the true values
    EXPECT_EQ(through(*frozen, "A", 1.0, 5.0), 1.0);
    // In the window: each signal keeps the first value it shows, whatever comes after
    EXPECT_EQ(through(*frozen, "A", 2.0, 10.0), 2.0);
    EXPECT_EQ(through(*frozen, "B", 7.0, 11.0), 7.0);
    EXPECT_EQ(through(*frozen, "A", 3.0, 12.0), 2.0);
    EXPECT_EQ(through(*frozen, "B", 8.0, 13.0), 7.0);
    EXPECT_EQ(through(*frozen, "A", -50.0, 29.9), 2.0);
    // A status: a stuck state
    EXPECT_EQ(through(*frozen, "S", Value(true), 14.0), 1.0);
    EXPECT_EQ(through(*frozen, "S", Value(false), 15.0), 1.0);
    EXPECT_EQ(through(*frozen, "P", Value(2), 14.0, tagged(TS)), 2.0);
    EXPECT_EQ(through(*frozen, "P", Value(1), 15.0, tagged(TS)), 2.0);
    // A control is not touched unless asked
    EXPECT_EQ(throughControl(*frozen, "C", 5.0, 14.0), 5.0);
    EXPECT_EQ(throughControl(*frozen, "C", 6.0, 15.0), 6.0);
    const json state = frozen->state(20.0);
    EXPECT_EQ(state["signals"], 4);
    EXPECT_EQ(state["corrupted"], 5);
    // After the window: the true values again
    EXPECT_EQ(through(*frozen, "A", 4.0, 30.0), 4.0);
    // A message of the window that arrives late still gets the frozen value
    EXPECT_EQ(through(*frozen, "A", 5.0, 25.0), 2.0);

    // A set-point that no longer follows: the same effect on controls
    auto blocked = make({{"type", "frozen"}, {"kinds", {"control"}}});
    EXPECT_EQ(throughControl(*blocked, "SETPOINT", 100.0, 1.0), 100.0);
    EXPECT_EQ(throughControl(*blocked, "SETPOINT", 120.0, 2.0), 100.0);
    EXPECT_EQ(through(*blocked, "SETPOINT", 120.0, 2.0), 120.0);
}

TEST(IntegrityEffect, TheStateKeptPerSignalIsBounded) {
    auto frozen = make({{"type", "frozen"}, {"max_signals", 3}});
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 10; i++) {
            const double delivered = through(*frozen, "SIGNAL_" + std::to_string(i), 10.0 * round + i, round);
            // The first three signals are frozen; the others pass as they are
            EXPECT_EQ(delivered, i < 3 ? i : 10.0 * round + i) << round << " " << i;
        }
    }
    const json state = frozen->state(0.0);
    EXPECT_EQ(state["signals"], 3);
    EXPECT_EQ(state["left_unchanged"]["over_max_signals"], 21);
    // Many signals: the table grows with them and finds each one again
    auto many = make({{"type", "frozen"}});
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < 5000; i++) ASSERT_EQ(through(*many, "S" + std::to_string(i), round * 1000.0 + i, round), i);
    EXPECT_EQ(many->state(0.0)["signals"], 5000);
}

TEST(IntegrityEffect, ReplayPlaysTheRecordedWindowAgain) {
    // 10 s recorded from t = 100, then played in a loop until t = 135
    auto replay = make({{"type", "replay"}, {"record", 10.0}, {"start", 100.0}, {"duration", 35.0}});
    EXPECT_EQ(through(*replay, "A", 99.0, 99.0), 99.0);
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 100.0 + i, 100.0 + i), 100.0 + i);  // recording: untouched
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 110.0 + i, 110.0 + i), 100.0 + i);  // first pass
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 120.0 + i, 120.0 + i), 100.0 + i);  // second pass
    // Between two recorded values: the one in force at that point of the recording
    EXPECT_EQ(through(*replay, "A", 0.0, 133.5), 103.0);
    EXPECT_EQ(through(*replay, "A", 0.0, 134.999), 104.0);
    // After the window
    EXPECT_EQ(through(*replay, "A", 135.0, 135.0), 135.0);
    EXPECT_EQ(replay->state(140.0)["corrupted"], 22);

    // A signal that showed nothing during the recording has nothing to replay: left as it is, and counted
    EXPECT_EQ(through(*replay, "LATE", 5.0, 112.0), 5.0);
    EXPECT_EQ(replay->state(140.0)["left_unchanged"]["nothing_recorded"], 1);

    // A recording that starts late in the window: before its first value, the loop gives the last one
    auto sparse = make({{"type", "replay"}, {"record", 10.0}}, 42, 0.0);
    through(*sparse, "A", 1.0, 4.0);
    through(*sparse, "A", 2.0, 8.0);
    EXPECT_EQ(through(*sparse, "A", 0.0, 10.0), 2.0);  // position 0: before the value recorded at 4
    EXPECT_EQ(through(*sparse, "A", 0.0, 14.0), 1.0);
    EXPECT_EQ(through(*sparse, "A", 0.0, 18.5), 2.0);
    EXPECT_EQ(through(*sparse, "A", 0.0, 23.9), 2.0);
    EXPECT_EQ(through(*sparse, "A", 0.0, 24.0), 1.0);

    // Values recorded out of order are replayed in time order
    auto unordered = make({{"type", "replay"}, {"record", 10.0}}, 42, 0.0);
    through(*unordered, "A", 3.0, 3.0);
    through(*unordered, "A", 1.0, 1.0);
    through(*unordered, "A", 2.0, 2.0);
    through(*unordered, "A", 0.5, 0.5);
    EXPECT_EQ(through(*unordered, "A", 0.0, 10.7), 0.5);
    EXPECT_EQ(through(*unordered, "A", 0.0, 11.5), 1.0);
    EXPECT_EQ(through(*unordered, "A", 0.0, 12.5), 2.0);
    EXPECT_EQ(through(*unordered, "A", 0.0, 19.0), 3.0);

    // At most "max_samples" values per signal: the rest of the recording is not kept
    auto small = make({{"type", "replay"}, {"record", 10.0}, {"max_samples", 4}}, 42, 0.0);
    for (int i = 0; i < 10; i++) through(*small, "A", i, i);
    EXPECT_EQ(through(*small, "A", 0.0, 12.0), 2.0);
    EXPECT_EQ(through(*small, "A", 0.0, 13.0), 3.0);
    EXPECT_EQ(through(*small, "A", 0.0, 17.0), 3.0);  // the fourth value is the last one kept

    // Each signal has its own recording; a status is replayed like a value
    auto two = make({{"type", "replay"}, {"record", 2.0}}, 42, 0.0);
    through(*two, "A", 1.0, 0.0);
    through(*two, "S", Value(true), 0.0);
    through(*two, "A", 2.0, 1.0);
    through(*two, "S", Value(false), 1.0);
    EXPECT_EQ(through(*two, "A", 9.0, 2.0), 1.0);
    EXPECT_EQ(through(*two, "S", Value(false), 2.0), 1.0);
    EXPECT_EQ(through(*two, "A", 9.0, 3.0), 2.0);
    EXPECT_EQ(through(*two, "S", Value(true), 3.0), 0.0);

    expectRefused({{"type", "replay"}}, "'record'");
    expectRefused({{"type", "replay"}, {"record", 0.0}}, "'record' must be positive");
    expectRefused({{"type", "replay"}, {"record", 1.0}, {"max_samples", 0}}, "'max_samples' must be an integer from 1 to 4096");
}

TEST(IntegrityEffect, ADumpInTheMiddleKeepsStreamsFrozenValuesAndRecordings) {
    const std::vector<json> configs = {
        {{"type", "drift"}, {"rate", 0.3}, {"cap", 5.0}, {"start", 1.0}},
        {{"type", "noise"}, {"stddev", 0.2}, {"share", 0.5}},
        {{"type", "spikes"}, {"probability", 0.3}, {"magnitude", 9.0}},
        {{"type", "frozen"}, {"start", 2.0}, {"max_signals", 5}},
        {{"type", "replay"}, {"record", 4.0}, {"max_samples", 6}},  // dumped during the recording
        {{"type", "replay"}, {"record", 1.5}},                       // dumped during the replay
    };
    for (const auto& config : configs) {
        auto original = make(config, 2024);
        auto feed = [](CorruptionFunction& f, int i) {
            const std::string id = "SIGNAL_" + std::to_string(i % 7);
            return through(f, id, 10.0 * (i % 7) + 0.1 * i, 0.07 * i);
        };
        for (int i = 0; i < 40; i++) feed(*original, i);
        auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(original));
        EXPECT_EQ(restored->state(3.0), original->state(3.0)) << config.dump();
        for (int i = 40; i < 400; i++) ASSERT_EQ(feed(*restored, i), feed(*original, i)) << config.dump() << " message " << i;
        EXPECT_EQ(restored->state(30.0), original->state(30.0)) << config.dump();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Integrity functions: states, declared range, quality information
// ---------------------------------------------------------------------------------------------------------------------

TEST(IntegrityEffect, AWrongStateIsAnotherValidState) {
    auto wrong = make({{"type", "wrong_state"}});
    // A boolean: the opposite, at every message
    for (int i = 0; i < 20; i++) {
        EXPECT_EQ(through(*wrong, "BREAKER", Value(true), i), 0.0);
        EXPECT_EQ(through(*wrong, "BREAKER", Value(false), i), 1.0);
    }
    // A position without a declared range: 0 and 1
    EXPECT_EQ(through(*wrong, "POSITION", Value(0), 0.0), 1.0);
    EXPECT_EQ(through(*wrong, "POSITION", Value(1), 0.0), 0.0);
    EXPECT_EQ(through(*wrong, "POSITION", Value(5), 0.0), 0.0);  // not a valid one: the first valid one
    // A signalisation that carries a real number is a state too
    auto m = measurement("TS_REAL", Value(1.0), 0.0, tagged(TS));
    wrong->apply(m);
    EXPECT_TRUE(std::holds_alternative<double>(m.value.value));
    EXPECT_EQ(m.value.to_double(), 0.0);
    // Not a status: untouched
    EXPECT_EQ(through(*wrong, "A", 1.0, 0.0), 1.0);
    EXPECT_EQ(throughControl(*wrong, "C", Value(true), 0.0), 1.0);

    // A declared range of positions: the next one, and the first after the last
    auto tap = make({{"type", "wrong_state"}, {"plausibility", {{"min", 1}, {"max", 4}}}});
    EXPECT_EQ(through(*tap, "TAP", Value(1), 0.0), 2.0);
    EXPECT_EQ(through(*tap, "TAP", Value(3), 0.0), 4.0);
    EXPECT_EQ(through(*tap, "TAP", Value(4), 0.0), 1.0);
    EXPECT_EQ(through(*tap, "TAP", Value(0), 0.0), 1.0);
    EXPECT_EQ(through(*tap, "BREAKER", Value(true), 0.0), 0.0);  // a boolean has its own two states
    // A single valid position has no other one
    auto single = make({{"type", "wrong_state"}, {"plausibility", {{"min", 2}, {"max", 2}}}});
    EXPECT_EQ(through(*single, "TAP", Value(2), 0.0), 2.0);
    EXPECT_EQ(single->state(0.0)["left_unchanged"]["not_applicable"], 1);

    // Controls when asked: an order to open instead of an order to close; a set-point is not a state
    auto order = make({{"type", "wrong_state"}, {"kinds", {"control"}}});
    EXPECT_EQ(throughControl(*order, "C", Value(true), 0.0), 0.0);
    EXPECT_EQ(throughControl(*order, "C", Value(1), 0.0), 0.0);
    EXPECT_EQ(throughControl(*order, "C", 0.75, 0.0), 0.75);
    EXPECT_EQ(order->state(0.0)["left_unchanged"]["not_applicable"], 1);
    EXPECT_EQ(through(*order, "BREAKER", Value(true), 0.0), 1.0);

    expectRefused({{"type", "wrong_state"}, {"kinds", {"analogue"}}}, "with kind 'analogue' give 'signals'");
    expectRefused({{"type", "wrong_state"}, {"kinds", {"measurement"}}}, "unknown kind 'measurement' (analogue, status, control)");
    expectRefused({{"type", "wrong_state"}, {"value", 1}}, "unknown parameter 'value'");
}

TEST(IntegrityEffect, AnInvalidStateIsOutOfTheValidPositions) {
    auto invalid = make({{"type", "invalid_state"}, {"plausibility", {{"min", 0}, {"max", 2}}}});
    EXPECT_EQ(through(*invalid, "POSITION", Value(0), 0.0), 3.0);
    EXPECT_EQ(through(*invalid, "POSITION", Value(2), 1.0), 3.0);
    // A boolean has no invalid state: left as it is, and counted
    EXPECT_EQ(through(*invalid, "BREAKER", Value(true), 0.0), 1.0);
    EXPECT_EQ(invalid->state(0.0)["left_unchanged"]["not_applicable"], 1);
    EXPECT_EQ(through(*invalid, "A", 1.0, 0.0), 1.0);  // not a status

    auto chosen = make({{"type", "invalid_state"}, {"value", -1}, {"plausibility", {{"min", 0}, {"max", 2}}}});
    EXPECT_EQ(through(*chosen, "POSITION", Value(1), 0.0), -1.0);

    expectRefused({{"type", "invalid_state"}}, "give the valid positions as \"positions\": {\"min\": ..., \"max\": ...} (or as the range of \"plausibility\" when the values are also checked)");
    expectRefused({{"type", "invalid_state"}, {"plausibility", {{"min", 0}}}}, "give the valid positions");
    expectRefused({{"type", "invalid_state"}, {"value", 1}, {"plausibility", {{"min", 0}, {"max", 2}}}}, "'value' must be out of the valid positions");
    expectRefused({{"type", "invalid_state"}, {"kinds", {"analogue"}}, {"plausibility", {{"min", 0}, {"max", 2}}}}, "with kind 'analogue' give 'signals'");
}

// On a platform whose measurements carry no TASE.2 data, the state of a breaker travels as a real number (1.0 open,
// 2.0 closed): by its type it is an analogue signal.
TEST(IntegrityEffect, AStateThatTravelsAsARealNumberIsFalsifiedWhenAskedFor) {
    const json positions = {{"min", 1}, {"max", 2}};
    const std::string breaker = "NETWORK_G1_breaker_state_value";

    // By default the state effects act on status signals: nothing happens here, and the state of the function says why
    auto by_default = make({{"type", "wrong_state"}, {"signals", {breaker}}, {"plausibility", positions}});
    EXPECT_EQ(through(*by_default, breaker, 2.0, 0.0), 2.0);
    EXPECT_EQ(through(*by_default, breaker, 2.0, 1.0), 2.0);
    EXPECT_EQ(through(*by_default, "NETWORK_B1_U_value", 225.0, 1.0), 225.0);  // not selected: not counted
    json state = by_default->state(1.0);
    EXPECT_EQ(state["corrupted"], 0);
    EXPECT_EQ(state["kinds"], json({"status"}));
    EXPECT_EQ(state["left_unchanged"]["other_kind"], 2);

    // Asked for: the real number is a position of the declared range, and stays a real number
    auto wrong = make({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {"NETWORK_*_breaker_state_value"}}, {"plausibility", positions}});
    auto m = measurement(breaker, Value(2.0), 0.0);
    wrong->apply(m);
    EXPECT_TRUE(std::holds_alternative<double>(m.value.value));
    EXPECT_EQ(m.value.to_double(), 1.0);
    EXPECT_EQ(through(*wrong, breaker, 1.0, 1.0), 2.0);
    EXPECT_EQ(through(*wrong, breaker, 0.0, 2.0), 1.0);                        // not a valid position: the first valid one
    EXPECT_EQ(through(*wrong, breaker, 2.0, 3.0, tagged(TM)), 1.0);            // tagged as a measurement: the same
    EXPECT_EQ(through(*wrong, "NETWORK_B1_U_value", 225.0, 3.0), 225.0);       // another signal
    state = wrong->state(3.0);
    EXPECT_EQ(state["corrupted"], 4);
    EXPECT_EQ(state["kinds"], json({"analogue"}));
    EXPECT_FALSE(state.contains("left_unchanged"));
    // A real number that is not a whole number is not a position: left as it is, and counted
    EXPECT_EQ(through(*wrong, breaker, 1.5, 4.0), 1.5);
    EXPECT_EQ(wrong->state(4.0)["left_unchanged"]["not_applicable"], 1);
    // The status signals are no longer acted on unless they are asked for too
    EXPECT_EQ(through(*wrong, breaker, Value(true), 5.0), 1.0);
    EXPECT_EQ(wrong->state(5.0)["left_unchanged"]["other_kind"], 1);
    auto both = make({{"type", "wrong_state"}, {"kinds", {"analogue", "status"}}, {"signals", {breaker}}, {"plausibility", positions}});
    EXPECT_EQ(through(*both, breaker, 2.0, 0.0), 1.0);
    EXPECT_EQ(through(*both, breaker, Value(true), 0.0), 0.0);
    EXPECT_EQ(through(*both, breaker, Value(1), 0.0), 2.0);

    // A position out of the valid ones
    auto invalid = make({{"type", "invalid_state"}, {"kinds", {"analogue"}}, {"signals", {breaker}}, {"plausibility", positions}});
    auto i = measurement(breaker, Value(2.0), 0.0);
    invalid->apply(i);
    EXPECT_TRUE(std::holds_alternative<double>(i.value.value));
    EXPECT_EQ(i.value.to_double(), 3.0);
    EXPECT_EQ(through(*invalid, breaker, 2.25, 0.0), 2.25);
    EXPECT_EQ(invalid->state(0.0)["left_unchanged"]["not_applicable"], 1);
    auto chosen = make({{"type", "invalid_state"}, {"value", 0}, {"kinds", {"analogue"}}, {"signals", {breaker}}, {"plausibility", positions}, {"credibility", "non_credible"}});
    EXPECT_EQ(through(*chosen, breaker, 1.0, 0.0), 0.0);

    // Such a position is judged as a state: on its range only, whatever the tolerance and the rate
    auto credible = make({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {breaker}}, {"credibility", "credible"},
                          {"plausibility", {{"min", 1}, {"max", 2}, {"abs_tolerance", 0.1}, {"max_rate", 0.001}}}});
    EXPECT_EQ(through(*credible, breaker, 2.0, 0.0), 1.0);
    EXPECT_EQ(through(*credible, breaker, 2.0, 0.001), 1.0);

    // A stuck state needs nothing special: frozen acts on analogue signals by default
    auto stuck = make({{"type", "frozen"}, {"signals", {breaker}}});
    EXPECT_EQ(through(*stuck, breaker, 2.0, 0.0), 2.0);
    EXPECT_EQ(through(*stuck, breaker, 1.0, 1.0), 2.0);
    // Restricted to status signals, it does nothing here, and says so
    auto status_only = make({{"type", "frozen"}, {"kinds", {"status"}}});
    EXPECT_EQ(through(*status_only, breaker, 2.0, 0.0), 2.0);
    EXPECT_EQ(through(*status_only, breaker, 1.0, 1.0), 1.0);
    EXPECT_EQ(status_only->state(1.0)["left_unchanged"]["other_kind"], 2);
    EXPECT_EQ(status_only->state(1.0)["signals"], 0);

    // The general interrogation is not counted; a message outside the window neither
    auto windowed = make({{"type", "wrong_state"}, {"start", 10.0}});
    through(*windowed, breaker, 2.0, 5.0);
    auto cg = measurement("CG", Value(1.0), 12.0, tagged(tase2::SignalisationType::CG));
    windowed->apply(cg);
    EXPECT_FALSE(windowed->state(12.0).contains("left_unchanged"));

    // What to write
    expectRefused({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"plausibility", positions}},
                  "with kind 'analogue' give 'signals': the identifiers of the states that travel as real numbers");
    expectRefused({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"topics", {"substation_1"}}, {"plausibility", positions}}, "with kind 'analogue' give 'signals'");
    expectRefused({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {breaker}}}, "give the valid positions as \"positions\": {\"min\": ..., \"max\": ...} (or as the range of \"plausibility\" when the values are also checked)");
    expectRefused({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {breaker}}, {"plausibility", {{"max", 2}}}}, "give the valid positions");
    expectRefused({{"type", "invalid_state"}, {"kinds", {"status", "analogue"}}, {"plausibility", positions}}, "with kind 'analogue' give 'signals'");
    // Unchanged: without "analogue" a wrong state needs neither identifiers nor a range
    EXPECT_EQ(refusal({{"type", "wrong_state"}}), "");
    EXPECT_EQ(refusal({{"type", "wrong_state"}, {"kinds", {"status", "control"}}}), "");

    // The count of the messages of another kind is part of the dump
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(by_default));
    EXPECT_EQ(restored->state(1.0), by_default->state(1.0));
}

TEST(IntegrityEffect, OutOfRangeLeavesTheDeclaredRange) {
    auto high = make({{"type", "out_of_range"}, {"plausibility", {{"min", 0.0}, {"max", 400.0}}}});
    EXPECT_DOUBLE_EQ(through(*high, "A", 225.0, 0.0), 440.0);  // above the maximum by 10 % of the width
    EXPECT_DOUBLE_EQ(through(*high, "A", 12.0, 1.0), 440.0);
    auto low = make({{"type", "out_of_range"}, {"side", "low"}, {"margin", 0.5}, {"plausibility", {{"min", 0.0}, {"max", 400.0}}}});
    EXPECT_DOUBLE_EQ(through(*low, "A", 225.0, 0.0), -200.0);
    // One bound only: the margin is a fraction of the bound itself, of 1 for a bound at zero
    auto one_bound = make({{"type", "out_of_range"}, {"plausibility", {{"max", 400.0}}}});
    EXPECT_DOUBLE_EQ(through(*one_bound, "A", 225.0, 0.0), 440.0);
    auto zero_bound = make({{"type", "out_of_range"}, {"side", "low"}, {"plausibility", {{"min", 0.0}}}});
    EXPECT_DOUBLE_EQ(through(*zero_bound, "A", 225.0, 0.0), -0.1);
    // An analogue value sent as an integer leaves the range by at least one
    auto narrow = make({{"type", "out_of_range"}, {"plausibility", {{"min", 0.0}, {"max", 3.0}}}});
    EXPECT_EQ(through(*narrow, "A", Value(2), 0.0, tagged(TM)), 4.0);
    EXPECT_DOUBLE_EQ(through(*narrow, "A", 2.0, 0.0), 3.3);
    // Every delivered value fails the check the function declares
    const auto check = Plausibility::fromJson({{"min", 0.0}, {"max", 400.0}}, "test");
    EXPECT_FALSE(isPlausible(check, {.value = through(*high, "A", 399.0, 2.0), .true_value = 399.0}));
    EXPECT_FALSE(isPlausible(check, {.value = through(*low, "A", 1.0, 2.0), .true_value = 1.0}));

    expectRefused({{"type", "out_of_range"}}, "give the range to leave as \"plausibility\": {\"max\": ...}");
    expectRefused({{"type", "out_of_range"}, {"side", "low"}, {"plausibility", {{"max", 1.0}}}}, "{\"min\": ...}");
    expectRefused({{"type", "out_of_range"}, {"side", "up"}, {"plausibility", {{"max", 1.0}}}}, "'side' must be \"high\" or \"low\"");
    expectRefused({{"type", "out_of_range"}, {"margin", 0.0}, {"plausibility", {{"max", 1.0}}}}, "'margin' must be positive");
    expectRefused({{"type", "out_of_range"}, {"kinds", {"status"}}, {"plausibility", {{"max", 1.0}}}}, "does not act on kind 'status'");
}

TEST(IntegrityEffect, QualityMarksTheMessageAndNothingElse) {
    auto suspect = make({{"type", "quality"}, {"validity", "questionable"}});
    auto m = measurement("A", Value(225.5), 1.0, tagged(TM));
    suspect->apply(m);
    EXPECT_EQ(m.tase2_data->validity, tase2::QUALITY_VALIDITY_QUESTIONABLE);
    EXPECT_EQ(m.value.to_double(), 225.5);
    EXPECT_EQ(m.tase2_data->tase2_id, "tase2_id");
    EXPECT_EQ(m.tase2_data->cause, tase2::CAUSE_PERIODIC);
    EXPECT_FALSE(m.tase2_data->operator_blocked);
    EXPECT_EQ(m.time_received, 1.0);

    auto invalid = make({{"type", "quality"}, {"validity", "invalid"}});
    auto s = measurement("S", Value(true), 1.0, tagged(TS));
    invalid->apply(s);
    EXPECT_EQ(s.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
    EXPECT_EQ(s.value.to_double(), 1.0);
    invalid->apply(s);  // already marked: nothing more to do
    EXPECT_EQ(invalid->state(0.0)["corrupted"], 1);

    // A message without quality information cannot be marked: left as it is, and counted
    auto bare = measurement("A", Value(1.0), 1.0);
    invalid->apply(bare);
    EXPECT_FALSE(bare.tase2_data.has_value());
    EXPECT_EQ(invalid->state(0.0)["left_unchanged"]["not_applicable"], 1);

    // Controls only when asked
    auto c = control("C", Value(1.0), 1.0, tagged(tase2::SignalisationType::TC));
    invalid->apply(c);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    auto on_controls = make({{"type", "quality"}, {"validity", "invalid"}, {"kinds", {"control"}}});
    on_controls->apply(c);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);

    // Selection and window apply as for the other effects
    auto windowed = make({{"type", "quality"}, {"validity", "invalid"}, {"signals", {"A"}}, {"start", 10.0}});
    auto before = measurement("A", Value(1.0), 9.0, tagged(TM));
    auto other = measurement("B", Value(1.0), 11.0, tagged(TM));
    auto hit = measurement("A", Value(1.0), 11.0, tagged(TM));
    windowed->apply(before);
    windowed->apply(other);
    windowed->apply(hit);
    EXPECT_EQ(before.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(other.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(hit.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);

    expectRefused({{"type", "quality"}}, "give 'validity': \"questionable\" or \"invalid\"");
    expectRefused({{"type", "quality"}, {"validity", "bad"}}, "give 'validity': \"questionable\" or \"invalid\"");
    expectRefused({{"type", "quality"}, {"validity", 2}}, "give 'validity'");
}

TEST(IntegrityEffect, EveryTypeIsRegistered) {
    for (const auto& type : IntegrityFunction::types()) {
        EXPECT_TRUE(CorruptionFunctionRegistry::get().has(type)) << type;
        EXPECT_EQ(CorruptionFunctionRegistry::get().provider(type), "ifm-models") << type;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Credibility: a credible value passes the plausibility check, a non-credible one fails it
// ---------------------------------------------------------------------------------------------------------------------

TEST(Credibility, ACredibleBiasStaysWithinTheTolerance) {
    const json check = {{"abs_tolerance", 1.0}};
    auto large = make({{"type", "bias"}, {"value", 5.0}, {"credibility", "credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*large, "A", 100.0, 0.0), 101.0);   // brought back to the edge of the tolerance
    auto small = make({{"type", "bias"}, {"value", 0.5}, {"credibility", "credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*small, "A", 100.0, 0.0), 100.5);   // already plausible: as configured
    auto negative = make({{"type", "bias"}, {"value", -5.0}, {"credibility", "credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*negative, "A", 100.0, 0.0), 99.0);
    // Relative tolerance: 2 % of the true value
    auto relative = make({{"type", "gain"}, {"factor", 1.5}, {"credibility", "credible"}, {"plausibility", {{"rel_tolerance", 0.02}}}});
    EXPECT_DOUBLE_EQ(through(*relative, "A", 200.0, 0.0), 204.0);
    EXPECT_DOUBLE_EQ(through(*relative, "A", -200.0, 0.0), -204.0);
    // The declared range holds too
    auto ranged = make({{"type", "bias"}, {"value", 5.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 10.0}, {"max", 102.0}}}});
    EXPECT_DOUBLE_EQ(through(*ranged, "A", 100.0, 0.0), 102.0);
    // An integer value is rounded towards the true value when the edge is not an integer
    auto integer = make({{"type", "bias"}, {"value", 5.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 1.5}}}});
    EXPECT_EQ(through(*integer, "A", Value(100), 0.0, tagged(TM)), 101.0);
}

TEST(Credibility, ANonCredibleBiasLeavesTheTolerance) {
    const json check = {{"abs_tolerance", 1.0}};
    auto small = make({{"type", "bias"}, {"value", 0.5}, {"credibility", "non_credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*small, "A", 100.0, 0.0), 102.0);   // pushed to twice the tolerance, on the side of the bias
    auto negative = make({{"type", "bias"}, {"value", -0.5}, {"credibility", "non_credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*negative, "A", 100.0, 0.0), 98.0);
    auto large = make({{"type", "bias"}, {"value", 5.0}, {"credibility", "non_credible"}, {"plausibility", check}});
    EXPECT_DOUBLE_EQ(through(*large, "A", 100.0, 0.0), 105.0);   // already implausible: as configured
    // With a range and no tolerance: out of the range, on the side of the effect
    const json range = {{"min", 0.0}, {"max", 400.0}};
    auto up = make({{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}, {"plausibility", range}});
    EXPECT_DOUBLE_EQ(through(*up, "A", 225.0, 0.0), 440.0);
    auto down = make({{"type", "bias"}, {"value", -1.0}, {"credibility", "non_credible"}, {"plausibility", range}});
    EXPECT_DOUBLE_EQ(through(*down, "A", 225.0, 0.0), -40.0);
    // A single bound: that side, whatever the side of the effect
    auto floor_only = make({{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}, {"plausibility", {{"min", 0.0}}}});
    EXPECT_DOUBLE_EQ(through(*floor_only, "A", 225.0, 0.0), -0.1);  // the distance out_of_range takes by default
    // An integer value
    auto integer = make({{"type", "bias"}, {"value", 0.2}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1.5}}}});
    EXPECT_EQ(through(*integer, "A", Value(100), 0.0, tagged(TM)), 103.0);
    // A relative tolerance at a true value of zero accepts only zero: no scale to push with, the range is used if there is one
    auto at_zero = make({{"type", "gain"}, {"factor", 3.0}, {"credibility", "non_credible"}, {"plausibility", {{"rel_tolerance", 0.1}, {"max", 10.0}}}});
    EXPECT_DOUBLE_EQ(through(*at_zero, "A", 0.0, 0.0), 11.0);
    auto at_zero_no_range = make({{"type", "gain"}, {"factor", 3.0}, {"credibility", "non_credible"}, {"plausibility", {{"rel_tolerance", 0.1}}}});
    EXPECT_EQ(through(*at_zero_no_range, "A", 0.0, 0.0), 0.0);
    EXPECT_EQ(at_zero_no_range->state(0.0)["left_unchanged"]["no_non_credible_value"], 1);
    EXPECT_DOUBLE_EQ(through(*at_zero_no_range, "A", 10.0, 0.0), 30.0);
}

TEST(Credibility, ACredibleValueMovesNoFasterThanTheRate) {
    // The true value is 100 and steady; the function wants 0; one unit per second is plausible
    auto constant = make({{"type", "constant"}, {"value", 0.0}, {"credibility", "credible"}, {"plausibility", {{"max_rate", 1.0}}}});
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 10.0), 100.0);  // the first message of the signal: it starts from the true value
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 12.0), 98.0);
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 12.5), 97.5);
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 100.0), 10.0);
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 200.0), 0.0);   // reached
    EXPECT_DOUBLE_EQ(through(*constant, "A", 100.0, 201.0), 0.0);
    // Each signal has its own last value
    EXPECT_DOUBLE_EQ(through(*constant, "B", 50.0, 201.0), 50.0);
    EXPECT_DOUBLE_EQ(through(*constant, "B", 50.0, 202.0), 49.0);
    EXPECT_EQ(constant->state(0.0)["signals"], 2);

    // With a tolerance as well: the nearest value that passes both
    auto both = make({{"type", "bias"}, {"value", 10.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 3.0}, {"max_rate", 1.0}}}});
    EXPECT_DOUBLE_EQ(through(*both, "A", 100.0, 0.0), 100.0);
    EXPECT_DOUBLE_EQ(through(*both, "A", 100.0, 1.0), 101.0);
    EXPECT_DOUBLE_EQ(through(*both, "A", 100.0, 2.0), 102.0);
    EXPECT_DOUBLE_EQ(through(*both, "A", 100.0, 5.0), 103.0);   // the tolerance holds it
    // The true value steps (a line trips): the delivered value may follow it at once, and must, to stay within the tolerance
    EXPECT_DOUBLE_EQ(through(*both, "A", 0.0, 5.5), 3.0);
    // A late message is judged with the time between the two, whatever its sign
    EXPECT_DOUBLE_EQ(through(*both, "A", 0.0, 5.25), 3.0);
    EXPECT_DOUBLE_EQ(through(*both, "A", 0.0, 6.5), 3.0);
}

// The rate is guaranteed in the order in which the messages leave the function, which is the order a receiver gets
// them from this element: the value delivered for a late message is the last value delivered for the next one.
TEST(Credibility, TheRateHoldsInTheOrderOfDeliveryWithLateMessages) {
    const json check = {{"max_rate", 0.1}};
    const Plausibility judge = Plausibility::fromJson(check, "test");
    auto bias = make({{"type", "bias"}, {"value", 50.0}, {"credibility", "credible"}, {"plausibility", check}});
    struct Step { double time, truth, expected; };
    const std::vector<Step> steps = {
        {10.0, 100.0, 100.0},   // the first message: from the true value
        {9.5, 0.0, 50.0},       // late, and the true value was 0 then: 50 lies between the last value and the true one
        {11.0, 100.0, 100.0},   // judged against 50 delivered just before: up to the true value, not beyond
        {12.0, 100.0, 100.1},
        {11.5, 100.0, 100.15},  // late again: half a second from the last one
        {13.0, 100.0, 100.3},
    };
    double last_value = 0.0, last_time = 0.0;
    for (size_t i = 0; i < steps.size(); i++) {
        const double delivered = through(*bias, "A", steps[i].truth, steps[i].time);
        EXPECT_DOUBLE_EQ(delivered, steps[i].expected) << i;
        if (i > 0) {
            // What a receiver that takes the messages as they come sees
            Observation o;
            o.value = delivered;
            o.true_value = steps[i].truth;
            o.has_last = true;
            o.last_value = last_value;
            o.elapsed = steps[i].time - last_time;
            EXPECT_TRUE(isPlausible(judge, o)) << i;
        }
        last_value = delivered;
        last_time = steps[i].time;
    }
}

TEST(Credibility, AFrozenValueIsCredibleWhileTheTrueValueStaysClose) {
    const json check = {{"abs_tolerance", 2.0}};
    // As configured: frozen whatever happens. It passes the check until the true value has moved by more than the tolerance.
    auto plain = make({{"type", "frozen"}, {"plausibility", check}});
    const auto judge = Plausibility::fromJson(check, "test");
    const std::vector<double> truth = {100.0, 101.0, 102.0, 103.0, 104.0, 101.5, 97.0};
    const std::vector<bool> passes = {true, true, true, false, false, true, false};
    for (size_t i = 0; i < truth.size(); i++) {
        const double delivered = through(*plain, "A", truth[i], i);
        EXPECT_EQ(delivered, 100.0) << i;
        EXPECT_EQ(isPlausible(judge, {.value = delivered, .true_value = truth[i]}), passes[i]) << i;
    }
    // Credible: frozen while that is plausible, then at the edge of the tolerance
    auto credible = make({{"type", "frozen"}, {"credibility", "credible"}, {"plausibility", check}});
    const std::vector<double> expected = {100.0, 100.0, 100.0, 101.0, 102.0, 100.0, 99.0};
    for (size_t i = 0; i < truth.size(); i++) EXPECT_DOUBLE_EQ(through(*credible, "A", truth[i], i), expected[i]) << i;
}

TEST(Credibility, StatesAndQuality) {
    // A position: credible is a valid position, non-credible one that is not
    const json positions = {{"min", 0}, {"max", 2}};
    auto credible = make({{"type", "constant"}, {"value", 5.0}, {"kinds", {"status"}}, {"credibility", "credible"}, {"plausibility", positions}});
    EXPECT_EQ(through(*credible, "P", Value(0), 0.0), 2.0);
    auto non_credible = make({{"type", "constant"}, {"value", 1.0}, {"kinds", {"status"}}, {"credibility", "non_credible"}, {"plausibility", positions}});
    EXPECT_EQ(through(*non_credible, "P", Value(0), 0.0), 3.0);
    // Both booleans are valid: nothing non-credible to deliver, the message is left as it is and counted
    EXPECT_EQ(through(*non_credible, "B", Value(false), 0.0), 0.0);
    EXPECT_EQ(non_credible->state(0.0)["left_unchanged"]["no_non_credible_value"], 1);
    // A wrong state is credible by nature: the tolerance and the rate do not apply to a state
    auto wrong = make({{"type", "wrong_state"}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 0.1}, {"max_rate", 0.001}}}});
    EXPECT_EQ(through(*wrong, "B", Value(false), 0.0), 1.0);
    EXPECT_EQ(through(*wrong, "B", Value(false), 0.001), 1.0);

    // A true value that is itself not plausible cannot be made credible: left as it is
    auto bias = make({{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 5.0}, {"max", 400.0}}}});
    EXPECT_EQ(through(*bias, "A", 450.0, 0.0), 450.0);  // out of the range
    auto flagged = measurement("A", Value(100.0), 0.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID));
    bias->apply(flagged);
    EXPECT_EQ(flagged.value.to_double(), 100.0);
    EXPECT_EQ(bias->state(0.0)["left_unchanged"]["true_value_not_plausible"], 2);
    EXPECT_EQ(through(*bias, "A", 100.0, 0.0), 101.0);
    // A message already flagged invalid fails the check whatever its value: a non-credible effect applies as configured
    auto push = make({{"type", "bias"}, {"value", 0.5}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 5.0}}}});
    auto flagged_again = measurement("A", Value(100.0), 0.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID));
    push->apply(flagged_again);
    EXPECT_EQ(flagged_again.value.to_double(), 100.5);
    EXPECT_EQ(through(*push, "A", 100.0, 0.0), 110.0);
}

TEST(Credibility, OnlyTheSpikesThatComeAreMadeNonCredible) {
    auto spikes = make({{"type", "spikes"}, {"probability", 0.1}, {"magnitude", 0.5}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}}, 9);
    int spiked = 0;
    for (int i = 0; i < 5000; i++) {
        const double delivered = through(*spikes, "A", 100.0, i);
        if (delivered != 100.0) {
            spiked++;
            ASSERT_TRUE(delivered == 102.0 || delivered == 98.0) << delivered;
        }
    }
    EXPECT_NEAR(spiked, 500, 4 * std::sqrt(5000 * 0.1 * 0.9));
    EXPECT_FALSE(spikes->state(0.0).contains("left_unchanged"));
}

TEST(Credibility, DescriptionsThatContradictThemselvesAreRefused) {
    const json check = {{"abs_tolerance", 1.0}};
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}}, "'credibility' needs a 'plausibility' check (abs_tolerance, rel_tolerance, max_rate, min, max)");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}, {"plausibility", json::object()}}, "'credibility' needs a 'plausibility' check");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"credibility", "plausible"}, {"plausibility", check}}, "'credibility' must be \"credible\" or \"non_credible\"");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"credibility", true}, {"plausibility", check}}, "'credibility' must be \"credible\" or \"non_credible\"");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}, {"plausibility", {{"max_rate", 1.0}}}}, "needs a tolerance (abs_tolerance, rel_tolerance) or a range (min, max)");
    expectRefused({{"type", "bias"}, {"value", 1.0}, {"plausibility", {{"tolerance", 1.0}}}}, "unknown parameter 'tolerance' in 'plausibility'");
    // Effects that are one or the other by nature
    expectRefused({{"type", "out_of_range"}, {"credibility", "credible"}, {"plausibility", {{"max", 1.0}}}}, "is non-credible by nature");
    expectRefused({{"type", "invalid_state"}, {"credibility", "credible"}, {"plausibility", {{"min", 0}, {"max", 1}}}}, "is non-credible by nature");
    expectRefused({{"type", "quality"}, {"validity", "invalid"}, {"credibility", "credible"}}, "is non-credible by nature");
    expectRefused({{"type", "frozen"}, {"credibility", "non_credible"}, {"plausibility", check}}, "cannot be \"non_credible\"");
    expectRefused({{"type", "replay"}, {"record", 1.0}, {"credibility", "non_credible"}, {"plausibility", check}}, "cannot be \"non_credible\"");
    expectRefused({{"type", "wrong_state"}, {"credibility", "non_credible"}, {"plausibility", {{"min", 0}, {"max", 1}}}}, "cannot be \"non_credible\"");
    expectRefused({{"type", "quality"}, {"validity", "questionable"}, {"credibility", "non_credible"}, {"plausibility", check}}, "cannot be \"non_credible\"");
    // Saying what an effect is by nature is accepted
    EXPECT_EQ(refusal({{"type", "out_of_range"}, {"credibility", "non_credible"}, {"plausibility", {{"max", 1.0}}}}), "");
    EXPECT_EQ(refusal({{"type", "quality"}, {"validity", "invalid"}, {"credibility", "non_credible"}}), "");
    EXPECT_EQ(refusal({{"type", "quality"}, {"validity", "questionable"}, {"credibility", "credible"}}), "");
    EXPECT_EQ(refusal({{"type", "replay"}, {"record", 1.0}, {"credibility", "credible"}, {"plausibility", check}}), "");
}

// Property: over random checks, effects, signals and seeds, every value delivered by a credible function passes the
// check whenever the true value does, and every value changed by a non-credible function fails it. The test keeps its
// own record of the last value delivered per signal.
TEST(Credibility, EveryCredibleValuePassesTheCheckAndEveryNonCredibleValueFailsIt) {
    std::mt19937_64 rng(20261216);
    auto uniform = [&rng](double low, double high) { return std::uniform_real_distribution<double>(low, high)(rng); };
    auto coin = [&rng](double p = 0.5) { return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < p; };
    uint64_t judged_credible = 0, judged_non_credible = 0, moved_credible = 0;

    for (int trial = 0; trial < 400; trial++) {
        // A random check
        json check = json::object();
        if (coin()) {
            if (coin(0.8)) check["abs_tolerance"] = coin(0.1) ? 0.0 : uniform(0.01, 3.0);
            if (coin() || check.empty()) check["rel_tolerance"] = uniform(0.0, 0.1);
        }
        if (coin()) check["max_rate"] = coin(0.1) ? 0.0 : uniform(0.01, 5.0);
        if (coin()) {
            if (coin(0.8)) check["min"] = -uniform(50.0, 400.0);
            if (coin(0.8) || !check.contains("min")) check["max"] = uniform(50.0, 400.0);
        }
        if (check.empty()) check["abs_tolerance"] = 1.0;
        const Plausibility judge = Plausibility::fromJson(check, "test");

        // A random effect
        json effect;
        switch (trial % 8) {
            case 0: effect = {{"type", "bias"}, {"value", uniform(-10.0, 10.0)}, {"relative", coin(0.3)}}; break;
            case 1: effect = {{"type", "gain"}, {"factor", uniform(-2.0, 3.0)}}; break;
            case 2: effect = {{"type", "drift"}, {"rate", uniform(-1.0, 1.0)}, {"cap", uniform(0.1, 20.0)}}; break;
            case 3: effect = {{"type", "noise"}, {"stddev", uniform(0.001, 5.0)}, {"relative", coin(0.3)}}; break;
            case 4: effect = {{"type", "spikes"}, {"probability", uniform(0.05, 1.0)}, {"magnitude", uniform(0.01, 50.0)}}; break;
            case 5: effect = {{"type", "constant"}, {"value", uniform(-600.0, 600.0)}}; break;
            case 6: effect = {{"type", "frozen"}}; break;
            default: effect = {{"type", "replay"}, {"record", uniform(1.0, 20.0)}, {"max_samples", 8}}; break;
        }
        const bool credible_only = effect["type"] == "frozen" || effect["type"] == "replay";

        for (const char* credibility : {"credible", "non_credible"}) {
            const bool credible = std::string(credibility) == "credible";
            if (!credible && (credible_only || !(judge.tests_deviation || judge.testsRange()))) continue;
            json config = effect;
            config["credibility"] = credibility;
            config["plausibility"] = check;
            config["kinds"] = {"analogue", "control"};
            if (coin(0.3)) config["share"] = 0.7;
            auto function = make(config, 1000 + static_cast<uint64_t>(trial));

            // Twelve signals: random walks with a jump now and then; every third one is sent as an integer, every fourth
            // one is a control (a set-point): one of them, the last, is an integer control
            const int signals = 12;
            std::vector<double> walk(signals);
            for (auto& w : walk) w = uniform(-300.0, 300.0);
            struct Last { bool has = false; double value = 0, time = 0; };
            std::map<int, Last> last;
            double clock = 0.0;
            uint64_t passing_unchanged = 0;
            for (int i = 0; i < 600; i++) {
                const int k = static_cast<int>(uniform(0.0, signals - 0.001));
                clock += uniform(0.0, 0.3);
                const double t = coin(0.1) ? std::max(0.0, clock - uniform(0.0, 0.5)) : clock;  // some messages are late
                walk[k] += coin(0.03) ? uniform(-200.0, 200.0) : uniform(-0.5, 0.5);
                const bool integer = k % 3 == 2;
                const double x = integer ? std::round(walk[k]) : walk[k];
                const bool flagged_invalid = coin(0.01);
                const int validity = flagged_invalid ? tase2::QUALITY_VALIDITY_INVALID : tase2::QUALITY_VALIDITY_GOOD;
                const Value sent = integer ? Value(static_cast<int>(x)) : Value(x);
                double delivered;
                if (k % 4 == 3) {
                    auto c = control("SIGNAL_" + std::to_string(k), sent, t, tagged(tase2::SignalisationType::TVC, validity));
                    function->apply(c);
                    delivered = c.value.to_double();
                } else {
                    auto m = measurement("SIGNAL_" + std::to_string(k), sent, t, tagged(TM, validity));
                    function->apply(m);
                    delivered = m.value.to_double();
                }

                Observation o;
                o.value = delivered;
                o.true_value = x;
                o.invalid_quality = flagged_invalid;
                if (credible) {
                    // The last value delivered for the signal; at its first message, the true value
                    Last& l = last[k];
                    o.has_last = true;
                    o.last_value = l.has ? l.value : x;
                    o.elapsed = l.has ? t - l.time : 0.0;
                    Observation truth = o;
                    truth.value = x;
                    if (isPlausible(judge, truth)) {
                        ASSERT_TRUE(isPlausible(judge, o)) << config.dump() << " message " << i << ": delivered " << delivered << " for " << x << ", last "
                                                           << o.last_value << " " << o.elapsed << " s before";
                        judged_credible++;
                        if (delivered != x) moved_credible++;
                    } else {
                        ASSERT_EQ(delivered, x) << config.dump() << " message " << i;
                    }
                    l = {true, delivered, t};  // in the order of delivery, late messages included
                } else {
                    if (delivered != x) {
                        ASSERT_FALSE(isPlausible(judge, o)) << config.dump() << " message " << i << ": delivered " << delivered << " for " << x;
                        judged_non_credible++;
                    } else if (isPlausible(judge, o)) {
                        passing_unchanged++;
                    }
                }
            }
            if (!credible && effect["type"] != "spikes" && config.value("share", 1.0) == 1.0) {
                // A message left as it is although it passes the check is one for which no failing value exists: counted
                const json state = function->state(0.0);
                const uint64_t counted = state.contains("left_unchanged") ? state["left_unchanged"].value("no_non_credible_value", uint64_t{0}) : 0;
                EXPECT_EQ(passing_unchanged, counted) << config.dump();
            }
        }
    }
    // The property was exercised, and credible functions did move values
    EXPECT_GT(judged_credible, 100000u);
    EXPECT_GT(judged_non_credible, 50000u);
    EXPECT_GT(moved_credible, 30000u);
}

TEST(Credibility, ADumpInTheMiddleKeepsTheLastValuesDelivered) {
    const std::vector<json> configs = {
        {{"type", "constant"}, {"value", 0.0}, {"credibility", "credible"}, {"plausibility", {{"max_rate", 0.5}}}},
        {{"type", "noise"}, {"stddev", 3.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 1.0}, {"max_rate", 2.0}, {"max", 60.0}}}},
        {{"type", "frozen"}, {"credibility", "credible"}, {"plausibility", {{"rel_tolerance", 0.05}, {"max_rate", 0.2}}}},
        {{"type", "noise"}, {"stddev", 0.1}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}},
    };
    for (const auto& config : configs) {
        auto original = make(config, 555);
        auto feed = [](CorruptionFunction& f, int i) { return through(f, "SIGNAL_" + std::to_string(i % 5), 10.0 * (i % 5) + 0.05 * i, 0.11 * i); };
        for (int i = 0; i < 60; i++) feed(*original, i);
        auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(original));
        auto integrity = std::dynamic_pointer_cast<IntegrityFunction>(restored);
        ASSERT_NE(integrity, nullptr);
        EXPECT_EQ(integrity->plausibility().toJson(), Plausibility::fromJson(config["plausibility"], "test").toJson());
        for (int i = 60; i < 500; i++) ASSERT_EQ(feed(*restored, i), feed(*original, i)) << config.dump() << " message " << i;
        EXPECT_EQ(restored->state(100.0), original->state(100.0)) << config.dump();
    }
}

// The example scenario of the documentation: every function is accepted as it is written, names signals of the 4Bus
// example, and acts on them as they travel there (real numbers without TASE.2 data, the states included)
TEST(IntegrityFunction, TheExampleScenarioActsOnTheSignalsOfTheExample) {
    // The signals of each substation, from the network of the example: the voltage of its busbars, the state of its
    // breakers (2.0: closed), the active power of its loads
    struct Signal { std::string id; double value, other; };
    std::map<std::string, std::vector<Signal>> signals;
    {
        std::ifstream network(std::string(IFM_EXAMPLES_DIR) + "/4Bus.iidm");
        ASSERT_TRUE(network.good());
        auto attribute = [](const std::string& line, const std::string& name) {
            const size_t at = line.find(name + "=\"");
            if (at == std::string::npos) return std::string();
            const size_t begin = at + name.size() + 2;
            return line.substr(begin, line.find('"', begin) - begin);
        };
        std::string line, substation;
        while (std::getline(network, line)) {
            if (line.find("<iidm:substation ") != std::string::npos) substation = attribute(line, "id");
            if (line.find("<iidm:busbarSection ") != std::string::npos) signals[substation].push_back({"NETWORK_" + attribute(line, "id") + "_U_value", 225.0, 226.5});
            if (line.find("<iidm:switch ") != std::string::npos && attribute(line, "kind") == "BREAKER")
                signals[substation].push_back({"NETWORK_" + attribute(line, "id") + "_state_value", 2.0, 1.0});
            if (line.find("<iidm:load ") != std::string::npos) signals[substation].push_back({"NETWORK_" + attribute(line, "id") + "_P_value", 100.0, 101.0});
        }
    }
    ASSERT_EQ(signals.size(), 4u);
    ASSERT_GE(signals["substation_1"].size(), 8u);

    std::ifstream file(std::string(IFM_EXAMPLES_DIR) + "/scenarios_integrity.json");
    ASSERT_TRUE(file.good());
    const json scenario = json::parse(file);
    size_t functions = 0, clears = 0;
    for (const auto& command : scenario) {
        ASSERT_EQ(command.at("command"), "change_network_characteristics");
        const double now = command.at("t_start").get<double>();
        for (const auto& config : command.at("corruption_functions")) {
            // Refused neither when the command is received nor when it is put in place
            EXPECT_EQ(refusalWhenChecked(config, now), "") << config.dump();
            if (config.value("pattern", "") == "clear") {
                clears++;  // the end of the contingencies of the link: nothing to act on
                continue;
            }
            if (config.value("type", "") == "plausibility_check") continue;  // the check of the SCADA (test_plausibility_check.cpp)
            functions++;
            auto function = CorruptionFunctionRegistry::get().create(config, FunctionContext{42, now});
            ASSERT_NE(std::dynamic_pointer_cast<IntegrityFunction>(function), nullptr) << config.dump();
            ASSERT_TRUE(config.contains("signals")) << config.dump();
            for (const auto& link : command.at("links")) {
                const auto& carried = signals[link.at("from").get<std::string>()];
                for (const auto& text : config.at("signals")) {
                    const auto pattern = ifm::integrity::Pattern::parse(text.get<std::string>());
                    int matched = 0;
                    for (const auto& signal : carried) {
                        if (!pattern.matches(signal.id)) continue;
                        matched++;
                        // As the signal travels in the example: a real number, no TASE.2 data
                        through(*function, signal.id, signal.value, now + 1.0);
                        through(*function, signal.id, signal.other, now + 10.0);
                        through(*function, signal.id, signal.value, now + 20.0);
                    }
                    EXPECT_GE(matched, 1) << text << " names no signal of " << link.at("from");
                }
            }
            const json state = function->state(now + 20.0);
            EXPECT_GE(state["corrupted"].get<int>(), 1) << config.dump();
            EXPECT_FALSE(state.contains("left_unchanged")) << config.dump() << " " << state.dump();
        }
    }
    EXPECT_EQ(functions, 5u);  // four functions and an integrity contingency
    EXPECT_EQ(clears, 1u);

    // Second command (the first one puts the check of the SCADA in place): a credible drift of the voltage of bus 1,
    // 0.2 % per second up to 5 %, held at 3 % by the check; the breaker of line PL1 stays as it was; the breaker of
    // generator G1 shows the other position
    const json& first = scenario[1]["corruption_functions"];
    auto drift = CorruptionFunctionRegistry::get().create(first[0], FunctionContext{42, 30.0});
    EXPECT_DOUBLE_EQ(through(*drift, "NETWORK_B1_U_value", 400.0, 40.0), 408.0);
    EXPECT_DOUBLE_EQ(through(*drift, "NETWORK_B1_U_value", 400.0, 80.0), 412.0);
    EXPECT_DOUBLE_EQ(through(*drift, "NETWORK_B2_U_value", 400.0, 80.0), 400.0);
    EXPECT_DOUBLE_EQ(through(*drift, "NETWORK_B1_U_value", 400.0, 90.0), 400.0);
    auto stuck = CorruptionFunctionRegistry::get().create(first[1], FunctionContext{43, 30.0});
    EXPECT_EQ(through(*stuck, "NETWORK_PL1_breaker1_state_value", 2.0, 31.0), 2.0);
    EXPECT_EQ(through(*stuck, "NETWORK_PL1_breaker1_state_value", 1.0, 50.0), 2.0);
    EXPECT_EQ(through(*stuck, "NETWORK_PL1_breaker1_state_value", 1.0, 90.0), 1.0);
    auto wrong = CorruptionFunctionRegistry::get().create(first[2], FunctionContext{44, 30.0});
    EXPECT_EQ(through(*wrong, "NETWORK_G1_breaker_state_value", 2.0, 31.0), 1.0);
    EXPECT_EQ(through(*wrong, "NETWORK_G1_breaker_state_value", 1.0, 50.0), 2.0);
    EXPECT_EQ(through(*wrong, "NETWORK_G1_breaker_state_value", 2.0, 90.0), 2.0);
    // Third command: a gain of 1 % on the voltage of bus 2, made non-credible for a receiver that accepts 3 %
    auto gain = CorruptionFunctionRegistry::get().create(scenario[2]["corruption_functions"][0], FunctionContext{42, 100.0});
    EXPECT_DOUBLE_EQ(through(*gain, "NETWORK_B2_U_value", 225.0, 110.0), 238.5);
    EXPECT_DOUBLE_EQ(through(*gain, "NETWORK_B1_U_value", 225.0, 110.0), 225.0);
    // Fifth command: the voltage of bus 3 and the power of load L3 stay as they were, for 120 s unless cleared before
    auto frozen = CorruptionFunctionRegistry::get().create(scenario[4]["corruption_functions"][0], FunctionContext{42, 160.0});
    EXPECT_EQ(frozen->endsAt(), 280.0);
    EXPECT_EQ(through(*frozen, "NETWORK_B3_U_value", 225.0, 161.0), 225.0);
    EXPECT_EQ(through(*frozen, "NETWORK_B3_U_value", 226.5, 190.0), 225.0);
    EXPECT_EQ(through(*frozen, "NETWORK_L3_P_value", 100.0, 161.0), 100.0);
    EXPECT_EQ(through(*frozen, "NETWORK_L3_P_value", 101.0, 279.0), 100.0);
    EXPECT_EQ(through(*frozen, "NETWORK_G3_breaker_state_value", 1.0, 190.0), 1.0);
    EXPECT_EQ(through(*frozen, "NETWORK_B3_U_value", 226.5, 280.0), 226.5);
}

// A set-point written as an integer is a number like any other: the effect applies to it, rounded, and so do the
// credibility rules. Only wrong_state and invalid_state take an integer control as a state.
TEST(Credibility, AnIntegerControlIsANumberNotAState) {
    const json controls = {"control"};
    auto credible = make({{"type", "bias"}, {"value", 50.0}, {"kinds", controls}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}});
    EXPECT_EQ(throughControl(*credible, "SETPOINT", Value(100), 0.0), 101.0);
    EXPECT_EQ(throughControl(*credible, "SETPOINT", 100.0, 0.0), 101.0);
    auto c = control("SETPOINT", Value(100), 0.0);
    credible->apply(c);
    EXPECT_TRUE(std::holds_alternative<int>(c.value.value));

    // The rate applies to it
    auto slow = make({{"type", "bias"}, {"value", 50.0}, {"kinds", controls}, {"credibility", "credible"}, {"plausibility", {{"max_rate", 2.0}}}});
    EXPECT_EQ(throughControl(*slow, "SETPOINT", Value(100), 0.0), 100.0);
    EXPECT_EQ(throughControl(*slow, "SETPOINT", Value(100), 1.0), 102.0);
    EXPECT_EQ(throughControl(*slow, "SETPOINT", Value(100), 3.0), 106.0);

    // Non-credible with a tolerance only: pushed to twice the tolerance
    auto non_credible = make({{"type", "bias"}, {"value", 0.6}, {"kinds", controls}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}});
    EXPECT_EQ(throughControl(*non_credible, "SETPOINT", Value(100), 0.0), 102.0);
    EXPECT_FALSE(non_credible->state(0.0).contains("left_unchanged"));

    // A constant and a frozen value too
    auto constant = make({{"type", "constant"}, {"value", 0.0}, {"kinds", controls}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 3.0}}}});
    EXPECT_EQ(throughControl(*constant, "SETPOINT", Value(100), 0.0), 97.0);

    // The state effects still take an integer control as an order, and leave a real set-point alone
    auto order = make({{"type", "wrong_state"}, {"kinds", controls}, {"credibility", "credible"}, {"plausibility", {{"min", 0}, {"max", 1}, {"abs_tolerance", 0.1}}}});
    EXPECT_EQ(throughControl(*order, "ORDER", Value(1), 0.0), 0.0);
    EXPECT_EQ(throughControl(*order, "SETPOINT", 0.75, 0.0), 0.75);
    auto invalid = make({{"type", "invalid_state"}, {"kinds", controls}, {"plausibility", {{"min", 0}, {"max", 1}}}});
    EXPECT_EQ(throughControl(*invalid, "ORDER", Value(1), 0.0), 2.0);
    // A boolean control stays a state for every effect
    auto on_bool = make({{"type", "constant"}, {"value", 0.0}, {"kinds", controls}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 0.1}}}});
    EXPECT_EQ(throughControl(*on_bool, "ORDER", Value(true), 0.0), 1.0);
    EXPECT_EQ(on_bool->state(0.0)["left_unchanged"]["no_non_credible_value"], 1);
}

// A message that already fails the check for its validity is not made to pass it
TEST(IntegrityEffect, QuestionableNeverReplacesInvalid) {
    auto suspect = make({{"type", "quality"}, {"validity", "questionable"}});
    auto invalid = measurement("A", Value(1.0), 0.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID));
    suspect->apply(invalid);
    EXPECT_EQ(invalid.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
    json state = suspect->state(0.0);
    EXPECT_EQ(state["corrupted"], 0);
    EXPECT_EQ(state["left_unchanged"]["not_applicable"], 1);
    // Every other validity becomes questionable
    for (int validity : {tase2::QUALITY_VALIDITY_GOOD, tase2::QUALITY_VALIDITY_RESERVED}) {
        auto m = measurement("A", Value(1.0), 0.0, tagged(TM, validity));
        suspect->apply(m);
        EXPECT_EQ(m.tase2_data->validity, tase2::QUALITY_VALIDITY_QUESTIONABLE);
    }
    EXPECT_EQ(suspect->state(0.0)["corrupted"], 2);
    // "invalid" replaces a questionable one
    auto worse = make({{"type", "quality"}, {"validity", "invalid"}});
    auto questionable = measurement("A", Value(1.0), 0.0, tagged(TM, tase2::QUALITY_VALIDITY_QUESTIONABLE));
    worse->apply(questionable);
    EXPECT_EQ(questionable.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
}

// A true value that is not a finite number is delivered as it is, counted once, and does not become a last value
TEST(Credibility, AValueThatIsNotANumberIsLeftAsItIsAndCountedOnce) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    auto bias = make({{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 5.0}, {"max_rate", 1.0}}}});
    EXPECT_TRUE(std::isnan(through(*bias, "A", nan, 0.0)));
    json state = bias->state(0.0);
    EXPECT_EQ(state["corrupted"], 0);
    EXPECT_EQ(state["left_unchanged"]["true_value_not_plausible"], 1);
    EXPECT_EQ(through(*bias, "A", infinity, 1.0), infinity);
    state = bias->state(1.0);
    EXPECT_EQ(state["corrupted"], 0);
    EXPECT_EQ(state["left_unchanged"]["true_value_not_plausible"], 2);
    // The next finite value is treated as the first one of the signal
    EXPECT_EQ(through(*bias, "A", 100.0, 2.0), 100.0);
    EXPECT_EQ(through(*bias, "A", 100.0, 2.5), 100.5);
    EXPECT_EQ(bias->state(3.0)["left_unchanged"]["true_value_not_plausible"], 2);
    // A value that is not a number between two finite ones leaves the last finite one in place
    EXPECT_TRUE(std::isnan(through(*bias, "A", nan, 2.75)));
    EXPECT_EQ(through(*bias, "A", 100.0, 3.0), 101.0);

    // Without credibility: an effect on what is not a number gives what is not a number, and counts nothing
    auto plain = make({{"type", "bias"}, {"value", 1.0}});
    EXPECT_TRUE(std::isnan(through(*plain, "A", nan, 0.0)));
    EXPECT_EQ(through(*plain, "A", infinity, 0.0), infinity);
    EXPECT_EQ(plain->state(0.0)["corrupted"], 0);
    EXPECT_EQ(through(*plain, "A", 1.0, 0.0), 2.0);
    EXPECT_EQ(plain->state(0.0)["corrupted"], 1);
}

// Descriptions of a function that could never do what it says are refused, with what to write
TEST(IntegrityFunction, AFunctionThatCouldNotDoWhatItSaysIsRefused) {
    // An invalid position must be a position, and out of the valid ones
    expectRefused({{"type", "invalid_state"}, {"value", 2.4}, {"plausibility", {{"min", 0}, {"max", 2}}}}, "'value' must be a whole number (a position)");
    expectRefused({{"type", "invalid_state"}, {"value", -0.5}, {"plausibility", {{"min", 0}, {"max", 2}}}}, "'value' must be a whole number (a position)");
    auto whole = make({{"type", "invalid_state"}, {"value", 3.0}, {"plausibility", {{"min", 0}, {"max", 2}}}});
    EXPECT_EQ(through(*whole, "P", Value(1), 0.0), 3.0);
    // By default: the first position after the last valid one
    auto fractional_range = make({{"type", "invalid_state"}, {"plausibility", {{"min", 0}, {"max", 2.5}}}});
    EXPECT_EQ(through(*fractional_range, "P", Value(1), 0.0), 3.0);
    EXPECT_EQ(through(*fractional_range, "P", 1.0, 0.0, tagged(TS)), 3.0);

    // An out-of-range value must be out of the range
    expectRefused({{"type", "out_of_range"}, {"margin", 1e-18}, {"plausibility", {{"max", 420.0}}}}, "'margin' is too small: the value delivered would not be out of the range");
    expectRefused({{"type", "out_of_range"}, {"side", "low"}, {"margin", 1e-18}, {"plausibility", {{"min", -420.0}, {"max", 420.0}}}}, "'margin' is too small");
    expectRefused({{"type", "out_of_range"}, {"margin", 1e300}, {"plausibility", {{"min", -1e300}, {"max", 1e300}}}}, "'margin' is too large: the value delivered would not be a finite number");
    auto smallest = make({{"type", "out_of_range"}, {"margin", 1e-15}, {"plausibility", {{"max", 420.0}}}});
    EXPECT_GT(through(*smallest, "A", 1.0, 0.0), 420.0);

    // A wrong state needs two valid positions to choose from: both bounds or none
    expectRefused({{"type", "wrong_state"}, {"plausibility", {{"min", 1}}}}, "give both bounds of the valid positions ('min' and 'max' of 'positions' or of 'plausibility'), or neither (the positions are then 0 and 1)");
    expectRefused({{"type", "wrong_state"}, {"plausibility", {{"max", 3}}}}, "give both bounds of the valid positions");
    EXPECT_EQ(refusal({{"type", "wrong_state"}, {"plausibility", {{"min", 1}, {"max", 3}}}}), "");
    EXPECT_EQ(refusal({{"type", "wrong_state"}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}}), "");
}

TEST(IntegrityFunction, AWindowAlreadyOverIsRefusedWhenTheDescriptionIsChecked) {
    const json absolute = {{"type", "bias"}, {"value", 1.0}, {"start", 10.0}, {"duration", 5.0}};
    const std::string message = refusalWhenChecked(absolute, 100.0);
    EXPECT_NE(message.find("the window is over when the function takes effect: it ends at t = 15 and the time is 100"), std::string::npos) << message;
    EXPECT_NE(message.find("'start' is a simulation time; with \"relative_times\": true it is counted from the moment the function takes effect"), std::string::npos) << message;
    EXPECT_NE(refusalWhenChecked(absolute, 15.0), "");  // the end is not part of the window
    EXPECT_EQ(refusalWhenChecked(absolute, 14.9), "");
    EXPECT_EQ(refusalWhenChecked(absolute, 0.0), "");
    json relative = absolute;
    relative["relative_times"] = true;
    EXPECT_EQ(refusalWhenChecked(relative, 100.0), "");
    EXPECT_EQ(refusalWhenChecked({{"type", "bias"}, {"value", 1.0}, {"start", 10.0}}, 100.0), "");  // no end

    // When the function is put in place (a command of a scenario reaches its time), nothing is refused: the function is
    // there, does nothing, and its state shows a window that is over
    auto late = make(absolute, 42, 100.0);
    EXPECT_EQ(through(*late, "A", 5.0, 101.0), 5.0);
    const json state = late->state(101.0);
    EXPECT_EQ(state["active"], false);
    EXPECT_EQ(state["to"], 15.0);
}

TEST(IntegrityEffect, ReplayRecordsFromTheMomentItTakesEffect) {
    // The window opened at t = 100, the function takes effect at t = 130: it records from 130 to 140, then replays
    const json config = {{"type", "replay"}, {"record", 10.0}, {"start", 100.0}, {"duration", 100.0}};
    auto replay = make(config, 42, 130.0);
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 130.0 + i, 130.0 + i), 130.0 + i);  // recording: untouched
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 0.0, 140.0 + i), 130.0 + i);
    for (int i = 0; i < 10; i++) EXPECT_EQ(through(*replay, "A", 0.0, 150.0 + i), 130.0 + i);
    EXPECT_EQ(through(*replay, "A", 7.0, 200.0), 7.0);  // the window ends where it was said to
    json state = replay->state(200.0);
    EXPECT_EQ(state["corrupted"], 20);
    EXPECT_FALSE(state.contains("left_unchanged"));
    // A message of before the recording that arrives late is left as it is, and is not recorded
    auto late = make(config, 42, 130.0);
    EXPECT_EQ(through(*late, "A", 1.0, 131.0), 1.0);
    EXPECT_EQ(through(*late, "A", 9.0, 129.0), 9.0);
    EXPECT_EQ(through(*late, "A", 0.0, 140.5), 1.0);
    // After a dump too
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(late));
    EXPECT_EQ(through(*restored, "A", 0.0, 151.5), 1.0);

    // A recording that fills the window leaves nothing to replay
    expectRefused({{"type", "replay"}, {"record", 10.0}, {"duration", 10.0}}, "'record' must be shorter than 'duration': nothing would be replayed");
    expectRefused({{"type", "replay"}, {"record", 10.0}, {"duration", 5.0}}, "'record' must be shorter than 'duration'");
    // And so does a window that ends before the recording does, which depends on the moment
    const std::string message = refusalWhenChecked(config, 195.0);
    EXPECT_NE(message.find("the recording would end at t = 205, after the window (t = 200): nothing would be replayed"), std::string::npos) << message;
    EXPECT_EQ(refusalWhenChecked(config, 130.0), "");
    EXPECT_EQ(refusal(config), "");
}

// ---------------------------------------------------------------------------------------------------------------------
// Dump and restore: every member that shapes what a function does comes back
// ---------------------------------------------------------------------------------------------------------------------

namespace {

std::string mixedId(int k) {
    return "SIG" + std::string(static_cast<size_t>(k), 'x') + "_" + std::to_string(k);  // sixteen identifiers, sixteen lengths
}

// Messages i = from .. to - 1 of a mixed traffic through 'function': sixteen signals over three topics, real and
// integer measurements, boolean and integer signalisations, real and integer controls, one measurement without
// TASE.2 data. Gives back every value and validity delivered.
std::vector<double> feedMixed(CorruptionFunction& function, int from, int to) {
    std::vector<double> delivered;
    for (int i = from; i < to; i++) {
        const int k = i % 16;
        const std::string id = mixedId(k);
        const std::string topic = "substation_" + std::to_string(k % 3);
        const double t = 0.05 * i;
        const double x = 10.0 * k + 0.01 * i;
        const int validity = i % 37 == 0 ? tase2::QUALITY_VALIDITY_INVALID : tase2::QUALITY_VALIDITY_GOOD;
        std::optional<tase2::Tase2Extension> tase2;
        Value value(x);
        bool is_control = false;
        switch (k % 5) {
            case 0:  // a real measurement; 15 has no TASE.2 data and carries whole numbers, as a state does where there is none
                if (k != 15) tase2 = tagged(TM, validity);
                else value = Value(std::floor(x));
                break;
            case 1: tase2 = tagged(TS, validity); value = Value((i / 16) % 3 == 0); break;          // a boolean signalisation
            case 2: tase2 = tagged(TS, validity); value = Value((i / 16) % 4); break;               // a position
            case 3: tase2 = tagged(tase2::SignalisationType::TVC, validity); is_control = true; break;  // a real set-point
            default: tase2 = tagged(tase2::SignalisationType::TC, validity); value = Value((i / 16) % 2); is_control = true; break;  // an order
        }
        if (is_control) {
            auto c = control(id, value, t, tase2, topic);
            function.apply(c);
            delivered.push_back(c.value.to_double());
            delivered.push_back(c.tase2_data ? c.tase2_data->validity : -1);
        } else {
            auto m = measurement(id, value, t, tase2, topic);
            function.apply(m);
            delivered.push_back(m.value.to_double());
            delivered.push_back(m.tase2_data ? m.tase2_data->validity : -1);
        }
    }
    return delivered;
}

// The same messages through a function that was dumped and restored after 'prefix' of them, and through a twin that
// was not: every value, every validity and the state must be the same
void expectRestoredLikeItsTwin(const json& config, int prefix = 100, int total = 700) {
    auto original = make(config, 77);
    auto twin = make(config, 77);
    const auto before = feedMixed(*original, 0, prefix);
    ASSERT_EQ(feedMixed(*twin, 0, prefix), before) << config.dump();
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(original));
    const auto expected = feedMixed(*twin, prefix, total);
    const auto actual = feedMixed(*restored, prefix, total);
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < expected.size(); i++) {
        const bool same = actual[i] == expected[i] || (std::isnan(actual[i]) && std::isnan(expected[i]));
        ASSERT_TRUE(same) << config.dump() << ": message " << prefix + static_cast<int>(i / 2) << (i % 2 ? " validity " : " value ") << actual[i] << " instead of " << expected[i];
    }
    EXPECT_EQ(restored->state(100.0), twin->state(100.0)) << config.dump();
    // The function does something on this traffic, after the restore too: otherwise the comparison shows nothing
    auto idle = make({{"type", "bias"}, {"value", 1.0}, {"start", 1e9}}, 77);
    EXPECT_NE(expected, feedMixed(*idle, prefix, total)) << config.dump();
}

}  // namespace

TEST(IntegrityDump, ArithmeticEffectsWithEveryParameterAwayFromItsDefault) {
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 0.1}, {"relative", true}, {"kinds", {"analogue", "control"}}});
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 0.1}, {"relative", true}, {"kinds", {"control"}}});
    expectRestoredLikeItsTwin({{"type", "gain"}, {"factor", 1.5}, {"kinds", {"control"}}, {"start", 6.0}, {"duration", 12.0}});
    expectRestoredLikeItsTwin({{"type", "drift"}, {"rate", 0.01}, {"cap", 0.05}, {"relative", true}, {"start", 1.0}, {"duration", 30.0}});
    expectRestoredLikeItsTwin({{"type", "noise"}, {"stddev", 0.05}, {"relative", true}});
    expectRestoredLikeItsTwin({{"type", "spikes"}, {"probability", 0.3}, {"magnitude", 0.2}, {"relative", true}, {"kinds", {"analogue", "control"}}});
    expectRestoredLikeItsTwin({{"type", "out_of_range"}, {"side", "low"}, {"margin", 0.2}, {"plausibility", {{"min", -5.0}, {"max", 500.0}}}});
    expectRestoredLikeItsTwin({{"type", "out_of_range"}, {"side", "high"}, {"margin", 0.2}, {"kinds", {"control"}}, {"plausibility", {{"min", -5.0}, {"max", 500.0}}}});
}

TEST(IntegrityDump, SelectionByListPatternTopicAndShare) {
    // More than eight plain identifiers: looked up by hash, after a filter on their lengths. Of the analogue signals
    // of the traffic, 10 is in the list and on a selected topic, 5 is on a selected topic and not in the list.
    json list = json::array();
    for (int k : {0, 2, 4, 6, 8, 10, 12, 14, 15}) list.push_back(mixedId(k));
    expectRestoredLikeItsTwin({{"type", "noise"}, {"stddev", 0.3}, {"signals", list}, {"topics", {"substation_1", "substation_2"}}});
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 1.0}, {"signals", list}});
    json mixed = list;
    mixed.push_back("SIG*_5");
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 1.0}, {"signals", mixed}});
    expectRestoredLikeItsTwin({{"type", "constant"}, {"value", 7}, {"signals", {"S*_3", "*xxxxx_*"}}, {"kinds", {"status", "control", "analogue"}}});
    expectRestoredLikeItsTwin({{"type", "constant"}, {"value", 7}, {"topics", {"*_2"}}, {"kinds", {"status", "control", "analogue"}}});
    expectRestoredLikeItsTwin({{"type", "constant"}, {"value", 7}, {"share", 0.5}, {"selection_seed", 5}, {"kinds", {"status", "control", "analogue"}}});
    expectRestoredLikeItsTwin({{"type", "constant"}, {"value", 7}, {"share", 0.5}, {"kinds", {"status", "control", "analogue"}}});
}

TEST(IntegrityDump, StatesQualityAndPerSignalMemory) {
    expectRestoredLikeItsTwin({{"type", "wrong_state"}, {"kinds", {"status", "control"}}, {"plausibility", {{"min", 0}, {"max", 3}}}});
    expectRestoredLikeItsTwin({{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {mixedId(15)}}, {"plausibility", {{"min", 0}, {"max", 200}}}}, 96, 704);
    expectRestoredLikeItsTwin({{"type", "invalid_state"}, {"value", -2}, {"kinds", {"status", "control"}}, {"plausibility", {{"min", 0}, {"max", 3}}}});
    expectRestoredLikeItsTwin({{"type", "quality"}, {"validity", "invalid"}, {"kinds", {"analogue", "status", "control"}}});
    expectRestoredLikeItsTwin({{"type", "quality"}, {"validity", "questionable"}, {"kinds", {"control"}}});
    expectRestoredLikeItsTwin({{"type", "frozen"}, {"kinds", {"control", "status"}}, {"max_signals", 4}});
    expectRestoredLikeItsTwin({{"type", "frozen"}, {"start", 20.0}});  // dumped before the window: nothing kept yet
    expectRestoredLikeItsTwin({{"type", "replay"}, {"record", 8.0}, {"max_samples", 3}, {"kinds", {"analogue", "control"}}});  // dumped while recording
    expectRestoredLikeItsTwin({{"type", "replay"}, {"record", 2.0}, {"max_samples", 3}, {"duration", 20.0}});                // dumped while replaying
}

TEST(IntegrityDump, CredibilityAndItsCheck) {
    expectRestoredLikeItsTwin({{"type", "gain"}, {"factor", 1.5}, {"credibility", "credible"}, {"plausibility", {{"rel_tolerance", 0.05}, {"max_rate", 0.2}, {"max", 140.0}}}});
    expectRestoredLikeItsTwin({{"type", "gain"}, {"factor", 1.5}, {"credibility", "credible"}, {"plausibility", {{"abs_tolerance", 2.0}, {"min", 20.0}}}});
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 0.01}, {"kinds", {"analogue", "control"}}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1.0}}}});
    expectRestoredLikeItsTwin({{"type", "bias"}, {"value", 0.01}, {"credibility", "non_credible"}, {"plausibility", {{"min", 0.0}, {"max", 90.0}}}});
    expectRestoredLikeItsTwin({{"type", "constant"}, {"value", 1.0}, {"kinds", {"status"}}, {"credibility", "non_credible"}, {"plausibility", {{"min", 0}, {"max", 3}}}});
}

TEST(IntegrityDump, TheTableOfSignalsGrowsAfterARestore) {
    auto original = make({{"type", "frozen"}}, 5);
    auto twin = make({{"type", "frozen"}}, 5);
    for (int k = 0; k < 10; k++) {
        through(*original, "EARLY_" + std::to_string(k), 100.0 + k, 0.0);
        through(*twin, "EARLY_" + std::to_string(k), 100.0 + k, 0.0);
    }
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(original));
    // Five thousand more signals after the restore, then every one again with another true value
    for (int round = 0; round < 2; round++) {
        for (int k = 0; k < 5000; k++) {
            const std::string id = "LATER_" + std::to_string(k);
            ASSERT_EQ(through(*restored, id, 7.0 * round + k, 1.0 + round), k) << id;
            ASSERT_EQ(through(*twin, id, 7.0 * round + k, 1.0 + round), k) << id;
        }
        for (int k = 0; k < 10; k++) ASSERT_EQ(through(*restored, "EARLY_" + std::to_string(k), -1.0, 1.0 + round), 100.0 + k);
    }
    EXPECT_EQ(restored->state(3.0)["signals"], 5010);
    // And a second dump of the grown table
    auto again = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(restored));
    EXPECT_EQ(through(*again, "LATER_4999", 0.0, 3.0), 4999.0);
    EXPECT_EQ(through(*again, "EARLY_3", 0.0, 3.0), 103.0);
    EXPECT_EQ(through(*again, "NEW", 12.0, 3.0), 12.0);
    EXPECT_EQ(again->state(3.0)["signals"], 5011);
}

// A list of more than eight identifiers keeps the lengths of its members in 64 bits: the last one stands for 63
// characters or more
TEST(IntegrityFunction, LongIdentifiersInALongList) {
    const std::string id63 = "A" + std::string(62, 'b');
    const std::string id70 = "C" + std::string(69, 'd');
    const std::string id200 = "E" + std::string(199, 'f');
    json list = {id63, id70, id200};
    for (int k = 0; k < 9; k++) list.push_back("SHORT_" + std::to_string(k));
    auto bias = make({{"type", "bias"}, {"value", 1.0}, {"signals", list}});
    for (const auto& id : {id63, id70, id200, std::string("SHORT_0"), std::string("SHORT_8")}) EXPECT_EQ(through(*bias, id, 10.0, 0.0), 11.0) << id;
    // Not in the list: the same lengths, one character apart; lengths between the listed ones; 62 characters
    for (const auto& id : {"A" + std::string(62, 'c'), "C" + std::string(69, 'e'), std::string(64, 'x'), std::string(120, 'x'), std::string(300, 'x'),
                           "A" + std::string(61, 'b'), std::string("SHORT_9"), std::string("SHORT_00"), std::string()})
        EXPECT_EQ(through(*bias, id, 10.0, 0.0), 10.0) << id;
    EXPECT_EQ(bias->state(0.0)["corrupted"], 5);
    // The same after a dump
    auto restored = loadFromString<std::shared_ptr<CorruptionFunction>>(saveToString(bias));
    EXPECT_EQ(through(*restored, id200, 10.0, 0.0), 11.0);
    EXPECT_EQ(through(*restored, std::string(200, 'x'), 10.0, 0.0), 10.0);
}

TEST(IntegrityFunction, AShareCloseToZero) {
    // One signal in a thousand, of twenty thousand: about twenty, the same ones at every message
    auto rare = make({{"type", "bias"}, {"value", 1.0}, {"share", 0.001}}, 99);
    std::set<int> chosen;
    for (int k = 0; k < 20000; k++)
        if (through(*rare, "SIGNAL_" + std::to_string(k), 0.0, 0.0) == 1.0) chosen.insert(k);
    EXPECT_NEAR(static_cast<double>(chosen.size()), 20.0, 4 * std::sqrt(20.0));
    EXPECT_GT(chosen.size(), 0u);
    for (int k = 0; k < 20000; k++) ASSERT_EQ(through(*rare, "SIGNAL_" + std::to_string(k), 0.0, 1.0) == 1.0, chosen.count(k) == 1) << k;
    // A share so small that no signal of the grid falls in it: nothing is acted on, and nothing overflows
    for (double share : {1e-12, 1e-19, 1e-300, std::numeric_limits<double>::denorm_min()}) {
        auto none = make({{"type", "bias"}, {"value", 1.0}, {"share", share}}, 99);
        for (int k = 0; k < 20000; k++) ASSERT_EQ(through(*none, "SIGNAL_" + std::to_string(k), 0.0, 0.0), 0.0) << share << " " << k;
    }
    // The other end: a share of 1 less one part in 2^53 still selects (nearly) every signal
    auto nearly_all = make({{"type", "bias"}, {"value", 1.0}, {"share", std::nextafter(1.0, 0.0)}}, 99);
    int acted = 0;
    for (int k = 0; k < 20000; k++) acted += through(*nearly_all, "SIGNAL_" + std::to_string(k), 0.0, 0.0) == 1.0;
    EXPECT_EQ(acted, 20000);
}
