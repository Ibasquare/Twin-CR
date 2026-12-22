/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the integrity contingencies: the patterns of IntegrityPatterns.h, built through the registry like a command
// does, compared with the integrity functions they stand for.

#include "CorruptionFunctions.h"
#include "FunctionRegistry.h"
#include "IntegrityFunctions.h"
#include "Seeding.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using json = nlohmann::json;
using ifm::CorruptionFunctionRegistry;
using ifm::FunctionContext;

namespace {

MeasurementReceived measurement(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt,
                                const std::string& topic = "topic") {
    MeasurementSent sent(id, value, time, "SCADA", {}, topic, std::move(tase2));
    return MeasurementReceived(sent, time);
}

ControlReceived control(const std::string& id, Value value, double time) {
    ControlSent sent(id, value, time, "RTU_1", {}, "topic", std::nullopt);
    return ControlReceived(sent, time);
}

tase2::Tase2Extension tagged(tase2::SignalisationType type, int validity = tase2::QUALITY_VALIDITY_GOOD) {
    return tase2::Tase2Extension("tase2_id", type, tase2::getDefaultCause(type), validity, false);
}

const tase2::SignalisationType TM = tase2::SignalisationType::TM;
const tase2::SignalisationType TS = tase2::SignalisationType::TS;

// A function as an element builds it from a description: 'now' is the moment the command takes effect
std::shared_ptr<CorruptionFunction> make(const json& config, double now = 0.0, uint64_t seed = 42) {
    return CorruptionFunctionRegistry::get().create(config, FunctionContext{seed, now});
}

json pattern(const std::string& name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

// The value delivered for a measurement of 'value' at 'time'
double through(CorruptionFunction& function, const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt,
               const std::string& topic = "topic") {
    auto m = measurement(id, value, time, std::move(tase2), topic);
    function.apply(m);
    return m.value.to_double();
}

double throughControl(CorruptionFunction& function, const std::string& id, Value value, double time) {
    auto c = control(id, value, time);
    function.apply(c);
    return c.value.to_double();
}

std::string refusal(const json& config, double now = 0.0, bool validate_only = false) {
    try {
        FunctionContext context{42, now};
        context.validate_only = validate_only;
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

// A pattern applied at 'now' and the function it stands for deliver the same values, message after message: analogue
// and status measurements of several signals and controls, before, during and after the window
void expectSameAs(const json& contingency, const json& function, double now, const std::string& what) {
    auto a = make(contingency, now, 7);
    auto b = make(function, now, 7);
    for (int i = 0; i < 400; i++) {
        const double t = now - 5.0 + 0.25 * i;
        const std::string id = "SIGNAL_" + std::to_string(i % 5);
        const double x = 100.0 + 10.0 * (i % 5) + std::sin(0.37 * i);
        EXPECT_EQ(through(*a, id, x, t, tagged(TM)), through(*b, id, x, t, tagged(TM))) << what << ", measurement " << i;
        const std::string state = "STATE_" + std::to_string(i % 3);
        EXPECT_EQ(through(*a, state, (i / 7) % 2 == 0, t, tagged(TS)), through(*b, state, (i / 7) % 2 == 0, t, tagged(TS))) << what << ", state " << i;
        EXPECT_EQ(throughControl(*a, "SETPOINT", 50.0 + i, t), throughControl(*b, "SETPOINT", 50.0 + i, t)) << what << ", control " << i;
    }
    json state_a = a->state(now + 1.0), state_b = b->state(now + 1.0);
    EXPECT_EQ(state_a, state_b) << what;
}

}  // namespace

// --- The window ------------------------------------------------------------------------------------------------------

TEST(IntegrityPattern, DelayAndDurationAreCountedFromTheCommand) {
    auto f = make(pattern("falsified_values", {{"bias", 5.0}, {"delay", 10}, {"duration", 20}}), 100.0);
    EXPECT_EQ(through(*f, "U", 400.0, 100.0), 400.0);   // before the delay
    EXPECT_EQ(through(*f, "U", 400.0, 109.99), 400.0);
    EXPECT_EQ(through(*f, "U", 400.0, 110.0), 405.0);   // the window opens 10 s after the command
    EXPECT_EQ(through(*f, "U", 400.0, 129.99), 405.0);
    EXPECT_EQ(through(*f, "U", 400.0, 130.0), 400.0);   // and lasts 20 s; its end is not part of it
    EXPECT_EQ(f->endsAt(), 130.0);
    const json state = f->state(115.0);
    EXPECT_EQ(state["from"], 110.0);
    EXPECT_EQ(state["to"], 130.0);
    EXPECT_EQ(state["active"], true);
    EXPECT_EQ(state["corrupted"], 2);
}

TEST(IntegrityPattern, WithoutADurationItLastsUntilItIsCleared) {
    auto f = make(pattern("falsified_values", {{"gain", 2.0}}), 50.0);
    EXPECT_EQ(through(*f, "U", 400.0, 50.0), 800.0);
    EXPECT_EQ(through(*f, "U", 400.0, 1e9), 800.0);
    EXPECT_TRUE(std::isinf(f->endsAt()));
    EXPECT_FALSE(f->state(60.0).contains("to"));
}

TEST(IntegrityPattern, AFunctionThatIsNotAContingencyHasNoEndForTheElement) {
    // Only what the element removes by itself needs an end: the functions of the core never end
    NoCorruption none(1, 1.0);
    EXPECT_TRUE(std::isinf(none.endsAt()));
    // An integrity function says when its window closes
    EXPECT_EQ(make({{"type", "bias"}, {"value", 1.0}, {"start", 10}, {"duration", 5}})->endsAt(), 15.0);
}

// --- Each pattern is the integrity function it names -------------------------------------------------------------------

TEST(IntegrityPattern, FalsifiedValuesIsABiasAGainOrAValue) {
    expectSameAs(pattern("falsified_values", {{"bias", 2.5}, {"delay", 3}, {"duration", 40}}),
                 {{"type", "bias"}, {"value", 2.5}, {"start", 23.0}, {"duration", 40}}, 20.0, "bias");
    expectSameAs(pattern("falsified_values", {{"bias", -0.02}, {"relative", true}, {"duration", 40}}),
                 {{"type", "bias"}, {"value", -0.02}, {"relative", true}, {"start", 20.0}, {"duration", 40}}, 20.0, "relative bias");
    expectSameAs(pattern("falsified_values", {{"gain", 1.1}, {"duration", 40}, {"kinds", {"analogue", "control"}}}),
                 {{"type", "gain"}, {"factor", 1.1}, {"start", 20.0}, {"duration", 40}, {"kinds", {"analogue", "control"}}}, 20.0, "gain");
    expectSameAs(pattern("falsified_values", {{"value", 0.0}, {"duration", 40}}),
                 {{"type", "constant"}, {"value", 0.0}, {"start", 20.0}, {"duration", 40}}, 20.0, "value");
}

TEST(IntegrityPattern, FalsifiedValuesCanBeCredibleOrNonCredible) {
    const json check = {{"abs_tolerance", 1.0}};
    auto credible = make(pattern("falsified_values", {{"bias", 5.0}, {"credibility", "credible"}, {"plausibility", check}}));
    EXPECT_DOUBLE_EQ(through(*credible, "U", 400.0, 1.0), 401.0);  // brought back to the edge of the tolerance
    auto non_credible = make(pattern("falsified_values", {{"bias", 0.1}, {"credibility", "non_credible"}, {"plausibility", check}}));
    EXPECT_DOUBLE_EQ(through(*non_credible, "U", 400.0, 1.0), 402.0);  // pushed to twice the tolerance
    expectSameAs(pattern("falsified_values", {{"gain", 1.01}, {"duration", 30}, {"credibility", "non_credible"}, {"plausibility", {{"rel_tolerance", 0.03}}}}),
                 {{"type", "gain"}, {"factor", 1.01}, {"start", 5.0}, {"duration", 30}, {"credibility", "non_credible"}, {"plausibility", {{"rel_tolerance", 0.03}}}},
                 5.0, "non-credible gain");
}

TEST(IntegrityPattern, FrozenValuesKeepsTheFirstValueOfTheWindow) {
    auto f = make(pattern("frozen_values", {{"delay", 5}, {"duration", 10}}), 100.0);
    EXPECT_EQ(through(*f, "U", 400.0, 101.0), 400.0);
    EXPECT_EQ(through(*f, "U", 401.0, 105.0), 401.0);  // first value of the window
    EXPECT_EQ(through(*f, "U", 407.0, 110.0), 401.0);
    EXPECT_EQ(through(*f, "U", 409.0, 115.0), 409.0);
    expectSameAs(pattern("frozen_values", {{"duration", 30}}), {{"type", "frozen"}, {"start", 12.0}, {"duration", 30}}, 12.0, "frozen");
}

TEST(IntegrityPattern, ReplayedValuesRecordsThenPlaysAgain) {
    auto f = make(pattern("replayed_values", {{"record", 10}, {"delay", 5}, {"duration", 60}}), 100.0);
    EXPECT_EQ(through(*f, "U", 1.0, 106.0), 1.0);   // recorded
    EXPECT_EQ(through(*f, "U", 2.0, 112.0), 2.0);
    EXPECT_EQ(through(*f, "U", 9.0, 116.5), 1.0);   // 1.5 s into the recording, played again
    EXPECT_EQ(through(*f, "U", 9.0, 123.0), 2.0);
    EXPECT_EQ(through(*f, "U", 9.0, 165.0), 9.0);   // after the window
    // Each signal shows three or four values in the recording: two of them are kept
    expectSameAs(pattern("replayed_values", {{"record", 4}, {"max_samples", 2}, {"duration", 30}}),
                 {{"type", "replay"}, {"record", 4}, {"max_samples", 2}, {"start", 12.0}, {"duration", 30}}, 12.0, "replay");
}

TEST(IntegrityPattern, SensorDriftGrowsFromTheStartOfTheWindow) {
    auto f = make(pattern("sensor_drift", {{"rate", 0.5}, {"cap", 3.0}, {"delay", 10}}), 100.0);
    EXPECT_EQ(through(*f, "U", 400.0, 105.0), 400.0);
    EXPECT_DOUBLE_EQ(through(*f, "U", 400.0, 114.0), 402.0);
    EXPECT_DOUBLE_EQ(through(*f, "U", 400.0, 200.0), 403.0);
    expectSameAs(pattern("sensor_drift", {{"rate", -0.001}, {"relative", true}, {"duration", 60}}),
                 {{"type", "drift"}, {"rate", -0.001}, {"relative", true}, {"start", 12.0}, {"duration", 60}}, 12.0, "drift");
}

TEST(IntegrityPattern, NoisyValuesDrawsFromTheStreamItIsGiven) {
    expectSameAs(pattern("noisy_values", {{"stddev", 0.5}, {"duration", 60}}), {{"type", "noise"}, {"stddev", 0.5}, {"start", 12.0}, {"duration", 60}}, 12.0, "noise");
    expectSameAs(pattern("noisy_values", {{"stddev", 0.01}, {"relative", true}}), {{"type", "noise"}, {"stddev", 0.01}, {"relative", true}, {"start", 12.0}}, 12.0,
                 "relative noise");
    // Two applications with different seeds draw different noise
    auto a = make(pattern("noisy_values", {{"stddev", 1.0}}), 0.0, 1);
    auto b = make(pattern("noisy_values", {{"stddev", 1.0}}), 0.0, 2);
    EXPECT_NE(through(*a, "U", 400.0, 1.0), through(*b, "U", 400.0, 1.0));
}

TEST(IntegrityPattern, WrongStatesGivesAnotherValidStateOrAnInvalidOne) {
    auto wrong = make(pattern("wrong_states"));
    EXPECT_EQ(through(*wrong, "BREAKER", true, 1.0, tagged(TS)), 0.0);
    EXPECT_EQ(through(*wrong, "BREAKER", false, 2.0, tagged(TS)), 1.0);
    EXPECT_EQ(through(*wrong, "U", 400.0, 2.0, tagged(TM)), 400.0);  // not a state
    expectSameAs(pattern("wrong_states", {{"duration", 30}, {"plausibility", {{"min", 0}, {"max", 3}}}}),
                 {{"type", "wrong_state"}, {"start", 12.0}, {"duration", 30}, {"plausibility", {{"min", 0}, {"max", 3}}}}, 12.0, "wrong state");

    // Where the states travel as real numbers: named signals and both bounds of the positions
    const json real_states = {{"kinds", {"analogue"}}, {"signals", {"BREAKER_*"}}, {"plausibility", {{"min", 1}, {"max", 2}}}};
    auto as_real = make(pattern("wrong_states", real_states));
    EXPECT_EQ(through(*as_real, "BREAKER_1", 2.0, 1.0), 1.0);
    EXPECT_EQ(through(*as_real, "BREAKER_1", 1.0, 2.0), 2.0);
    EXPECT_EQ(through(*as_real, "U", 2.0, 2.0), 2.0);

    // Non-credible: a position that does not exist, the first one after the range or the one given
    json invalid = real_states;
    invalid["credibility"] = "non_credible";
    auto out = make(pattern("wrong_states", invalid));
    EXPECT_EQ(through(*out, "BREAKER_1", 2.0, 1.0), 3.0);
    invalid["value"] = 0;
    auto zero = make(pattern("wrong_states", invalid));
    EXPECT_EQ(through(*zero, "BREAKER_1", 2.0, 1.0), 0.0);
    json as_function = {{"type", "invalid_state"}, {"value", 0}, {"start", 12.0}};
    as_function.update(real_states);
    expectSameAs(pattern("wrong_states", invalid), as_function, 12.0, "invalid state");
}

TEST(IntegrityPattern, BadQualityFlagsTheMessagesAndKeepsTheirValues) {
    for (const char* name : {"bad_quality", "invalid_quality"}) {
        auto f = make(pattern(name, {{"duration", 10}}));
        auto m = measurement("U", 400.0, 1.0, tagged(TM));
        f->apply(m);
        EXPECT_EQ(m.value.to_double(), 400.0) << name;
        EXPECT_EQ(m.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID) << name;
        auto after = measurement("U", 400.0, 10.0, tagged(TM));
        f->apply(after);
        EXPECT_EQ(after.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD) << name;
    }
    auto questionable = make(pattern("bad_quality", {{"validity", "questionable"}}));
    auto m = measurement("BREAKER", true, 1.0, tagged(TS));
    questionable->apply(m);
    EXPECT_EQ(m.tase2_data->validity, tase2::QUALITY_VALIDITY_QUESTIONABLE);
}

TEST(IntegrityPattern, TheSelectionKeysAreThoseOfTheFunctions) {
    auto f = make(pattern("falsified_values", {{"bias", 1.0}, {"signals", {"SUB1_*"}}, {"topics", {"measurements"}}, {"kinds", {"analogue"}}}));
    EXPECT_EQ(through(*f, "SUB1_U", 400.0, 1.0, std::nullopt, "measurements"), 401.0);
    EXPECT_EQ(through(*f, "SUB2_U", 400.0, 1.0, std::nullopt, "measurements"), 400.0);
    EXPECT_EQ(through(*f, "SUB1_U", 400.0, 1.0, std::nullopt, "other"), 400.0);
    EXPECT_EQ(throughControl(*f, "SUB1_U", 400.0, 1.0), 400.0);

    // A share of the signals, the same ones for two patterns with the same selection seed
    auto half = make(pattern("frozen_values", {{"share", 0.5}, {"selection_seed", 11}}), 0.0, 1);
    auto same_half = make(pattern("falsified_values", {{"bias", 1.0}, {"share", 0.5}, {"selection_seed", 11}}), 0.0, 2);
    int frozen = 0;
    for (int i = 0; i < 200; i++) {
        const std::string id = "SIGNAL_" + std::to_string(i);
        through(*half, id, 1.0, 1.0);
        const bool is_frozen = through(*half, id, 2.0, 2.0) == 1.0;
        frozen += is_frozen;
        EXPECT_EQ(through(*same_half, id, 1.0, 1.0) == 2.0, is_frozen) << id;
    }
    EXPECT_GT(frozen, 70);
    EXPECT_LT(frozen, 130);

    // The state kept per signal is bounded the same way
    auto bounded = make(pattern("frozen_values", {{"max_signals", 1}}));
    EXPECT_EQ(through(*bounded, "A", 1.0, 1.0), 1.0);
    EXPECT_EQ(through(*bounded, "B", 1.0, 1.0), 1.0);
    EXPECT_EQ(through(*bounded, "A", 2.0, 2.0), 1.0);
    EXPECT_EQ(through(*bounded, "B", 2.0, 2.0), 2.0);
    EXPECT_EQ(bounded->state(2.0)["left_unchanged"]["over_max_signals"], 2);
}

// --- Clear ------------------------------------------------------------------------------------------------------------

TEST(IntegrityPattern, ClearIsAcceptedAndDoesNothingByItself) {
    // The element ends its contingencies when it is sent a clear; the function built for it changes no message
    auto f = make(pattern("clear"));
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(through(*f, "U", 400.0, 1.0), 400.0);
    expectRefused(pattern("clear", {{"signals", {"U"}}}), "unknown parameter 'signals'");
}

TEST(IntegrityPattern, ClearActsAtOnceAndTakesNoParameter) {
    // It has no window: a clear for later is a command sent later, and a contingency that ends by itself has a duration
    for (const char* key : {"delay", "duration"}) {
        const std::string what = refusal(pattern("clear", {{key, 5}}));
        EXPECT_NE(what.find("Pattern 'clear': '" + std::string(key) + "' is not taken: the clear acts at once"), std::string::npos) << what;
        EXPECT_NE(what.find("\"duration\""), std::string::npos) << what;  // what to write instead
        EXPECT_NE(what.find("t_start"), std::string::npos) << what;
    }
    // No other key either, and the refusal names none that the clear does not take
    for (const json& parameters : {json{{"relative_times", true}}, json{{"signals", {"U"}}}, json{{"credibility", "credible"}}, json{{"bias", 1.0}}}) {
        const std::string what = refusal(pattern("clear", parameters));
        const std::string key = parameters.begin().key();
        EXPECT_NE(what.find("Pattern 'clear': unknown parameter '" + key + "'"), std::string::npos) << what;
        EXPECT_NE(what.find("takes no parameter"), std::string::npos) << what;
        for (const char* other : {"delay", "duration", "signals", "topics", "kinds", "share", "selection_seed", "max_signals", "credibility", "plausibility"}) {
            if (key != other) {
                EXPECT_EQ(what.find(other), std::string::npos) << "names '" << other << "': " << what;
            }
        }
    }
    // The same when the command is only checked
    EXPECT_FALSE(refusal(pattern("clear", {{"delay", 5}}), 0.0, true).empty());
    EXPECT_TRUE(refusal(pattern("clear"), 0.0, true).empty());
}

TEST(IntegrityPattern, TheWindowOfAPatternIsAlwaysCountedFromTheCommand) {
    // 'relative_times' belongs to the functions, whose 'start' is a simulation time unless it is given: a pattern has
    // no such choice, and does not take a key it would ignore
    const std::string what = refusal(pattern("frozen_values", {{"delay", 5}, {"relative_times", true}}));
    EXPECT_NE(what.find("Pattern 'frozen_values': unknown parameter 'relative_times' (delay, duration, signals"), std::string::npos) << what;
    EXPECT_FALSE(refusal(pattern("bad_quality", {{"relative_times", false}})).empty());
}

// --- Refusals ---------------------------------------------------------------------------------------------------------

TEST(IntegrityPattern, AWrongPatternIsRefusedWithWhatToWrite) {
    expectRefused({{"type", "pattern"}}, "\"pattern\" name");
    expectRefused(pattern("melted_values"), "falsified_values, frozen_values, replayed_values, sensor_drift, noisy_values, wrong_states, bad_quality, forged_messages, clear");
    // A pattern of another function is sent under its own key
    expectRefused(pattern("failure"), "send it as \"drop_function\"");
    expectRefused(pattern("packet_loss", {{"rate", 0.1}}), "send it as \"drop_function\"");
    expectRefused(pattern("ddos"), "send it as \"delay_function\"");

    // Unknown keys, with the keys of the pattern
    expectRefused(pattern("frozen_values", {{"bias", 1.0}}), "Pattern 'frozen_values': unknown parameter 'bias'");
    expectRefused(pattern("falsified_values", {{"bias", 1.0}, {"stddev", 1.0}}), "unknown parameter 'stddev' (delay, duration, bias, gain, value, relative");
    expectRefused(pattern("falsified_values", {{"bias", 1.0}, {"start", 5}}), "unknown parameter 'start'");

    // The window
    expectRefused(pattern("frozen_values", {{"delay", -1}}), "'delay' must be non-negative");
    expectRefused(pattern("frozen_values", {{"duration", 0}}), "'duration' must be positive");

    // The effect
    expectRefused(pattern("falsified_values"), "Pattern 'falsified_values': give one of 'bias', 'gain' or 'value'");
    expectRefused(pattern("falsified_values", {{"bias", 1.0}, {"gain", 2.0}}), "give one of 'bias', 'gain' or 'value', not several");
    expectRefused(pattern("falsified_values", {{"bias", "big"}}), "'bias' must be a number");
    expectRefused(pattern("falsified_values", {{"gain", 2.0}, {"relative", true}}), "'relative' goes with 'bias'");
    expectRefused(pattern("replayed_values"), "Pattern 'replayed_values': give 'record'");
    expectRefused(pattern("replayed_values", {{"record", 0}}), "'record' must be positive");
    expectRefused(pattern("replayed_values", {{"record", 30}, {"duration", 30}}), "Pattern 'replayed_values': 'record' must be shorter than 'duration'");
    expectRefused(pattern("sensor_drift"), "Pattern 'sensor_drift': give 'rate'");
    expectRefused(pattern("sensor_drift", {{"rate", 1.0}, {"cap", 0}}), "Pattern 'sensor_drift': 'cap' must be positive");
    expectRefused(pattern("noisy_values"), "Pattern 'noisy_values': give 'stddev'");
    expectRefused(pattern("noisy_values", {{"stddev", -1}}), "Pattern 'noisy_values': 'stddev' must be non-negative");
    expectRefused(pattern("bad_quality", {{"validity", "bad"}}), "'validity' must be \"invalid\" or \"questionable\"");
    expectRefused(pattern("bad_quality", {{"credibility", "credible"}}), "is non-credible by nature: it cannot be \"credible\"");
    expectRefused(pattern("bad_quality", {{"plausibility", {{"min", 0}}}}), "unknown parameter 'plausibility'");

    // Credibility
    expectRefused(pattern("falsified_values", {{"bias", 1.0}, {"credibility", "credible"}}), "Pattern 'falsified_values': 'credibility' needs a 'plausibility' check");
    expectRefused(pattern("falsified_values", {{"bias", 1.0}, {"credibility", "maybe"}}), "'credibility' must be \"credible\" or \"non_credible\"");
    expectRefused(pattern("frozen_values", {{"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1}}}}),
                  "Pattern 'frozen_values' cannot be \"non_credible\" with a 'plausibility': it delivers values that were true");
    expectRefused(pattern("replayed_values", {{"record", 5}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 1}}}}),
                  "Pattern 'replayed_values' cannot be \"non_credible\"");
    expectRefused(pattern("wrong_states", {{"value", 7}}), "'value' is the position delivered with \"credibility\": \"non_credible\"");
    expectRefused(pattern("wrong_states", {{"credibility", "non_credible"}, {"plausibility", {{"min", 0}}}}),
                  "Pattern 'wrong_states': give the valid positions as \"positions\": {\"min\": ..., \"max\": ...} (or as the range of \"plausibility\" when the values are also checked)");
    expectRefused(pattern("wrong_states", {{"kinds", {"analogue"}}}), "Pattern 'wrong_states': with kind 'analogue' give 'signals'");

    // The selection keys are checked like those of a function, under the name of the pattern
    expectRefused(pattern("frozen_values", {{"share", 2}}), "Pattern 'frozen_values': 'share' must be in ]0, 1]");
    expectRefused(pattern("noisy_values", {{"stddev", 1.0}, {"kinds", {"status"}}}), "Pattern 'noisy_values': does not act on kind 'status'");
    expectRefused(pattern("frozen_values", {{"signals", json::array()}}), "'signals' must not be empty");
}

// The requests the Argus card can build from its catalogue: the model accepts each one, with only the fields the
// card opens with and with every field filled, for each value of each selector
TEST(IntegrityPattern, TheContingenciesOfTheArgusCardAreAccepted) {
    std::ifstream file(IFM_ARGUS_CATALOGUE);
    ASSERT_TRUE(file.good()) << IFM_ARGUS_CATALOGUE;
    const json catalogue = json::parse(file);

    // A value the card accepts for a number: its default, or one inside its bounds
    const auto number = [](const json& spec) {
        if (spec.contains("default")) return spec.at("default").get<double>();
        const std::string name = spec.at("name");
        // "min" and "max" bound the range of the check; a "value" is out of it, as an invalid position has to be
        double value = name == "max" ? 2.0 : name == "value" ? 3.0 : 1.0;
        if (spec.contains("exclusiveMin")) value = spec.at("exclusiveMin").get<double>() + 0.5;
        if (spec.contains("max")) value = std::min(value, spec.at("max").get<double>());
        return value;
    };
    const auto put = [](json& request, const json& spec, const json& value) {
        if (spec.contains("group")) request[spec.at("group").get<std::string>()][spec.at("name").get<std::string>()] = value;
        else request[spec.at("name").get<std::string>()] = value;
    };

    size_t patterns = 0, requests = 0;
    for (const auto& entry : catalogue.at("patterns")) {
        if (entry.value("functionKey", "") != "corruption_functions") continue;
        patterns++;
        json fields = entry.at("parameters");
        for (const auto& set : entry.value("parameterSets", json::array()))
            for (const auto& spec : catalogue.at("parameterSets").at(set.get<std::string>())) fields.push_back(spec);

        // As the card opens: the fields that are not optional, and the defaults
        json opened = {{"type", "pattern"}, {"pattern", entry.at("pattern")}};
        std::vector<json> selectors;
        for (const auto& spec : fields) {
            const std::string type = spec.at("type");
            if (type == "choice") selectors.push_back(spec);
            if (spec.value("optional", false) && !spec.contains("default")) continue;
            if (type == "double") put(opened, spec, number(spec));
            else if (type == "choice") put(opened, spec, spec.at("default"));
            else if (type == "node") put(opened, spec, "SCADA");  // a name: the graph checks it when the command is applied
            else ADD_FAILURE() << entry.at("id") << ": a field of type " << type << " that is not optional";
        }
        EXPECT_EQ(refusal(opened, 10.0, true), "") << opened.dump();
        requests++;

        // Every field filled
        json filled = opened;
        filled["delay"] = 5;
        filled["duration"] = 60;
        for (const auto& spec : fields) {
            const std::string type = spec.at("type");
            if (type == "double") put(filled, spec, number(spec));
            else if (type == "boolean") put(filled, spec, true);
            else if (type == "list") put(filled, spec, spec.contains("choices") ? json::array({spec.at("choices").at(0)}) : json::array({"NETWORK_B1_*"}));
        }
        EXPECT_EQ(refusal(filled, 10.0, true), "") << filled.dump();
        requests++;
        for (const auto& selector : selectors) {
            for (const auto& choice : selector.at("choices")) {
                if (choice == "") continue;
                json chosen = filled;
                put(chosen, selector, choice);
                EXPECT_EQ(refusal(chosen, 10.0, true), "") << chosen.dump();
                requests++;
            }
        }
    }
    EXPECT_EQ(patterns, 11u);
    EXPECT_GE(requests, 33u);

    // What "Clear contingencies" sends in the list
    bool clears = false;
    for (const auto& entry : catalogue.at("patterns")) {
        for (const auto& function : entry.value("functions", json::array())) {
            if (function.value("functionKey", "") != "corruption_functions") continue;
            EXPECT_EQ(refusal({{"type", "pattern"}, {"pattern", function.at("pattern")}}, 10.0, true), "");
            clears = clears || function.at("pattern") == "clear";
        }
    }
    EXPECT_TRUE(clears);
}

TEST(IntegrityPattern, APatternIsNeverRefusedForItsMoment) {
    // Its times are counted from the command: it cannot be over when it takes effect, whenever that is
    EXPECT_EQ(refusal(pattern("frozen_values", {{"duration", 1}}), 5000.0, true), "");
    EXPECT_EQ(refusal(pattern("replayed_values", {{"record", 1}, {"duration", 2}}), 5000.0, true), "");
}
