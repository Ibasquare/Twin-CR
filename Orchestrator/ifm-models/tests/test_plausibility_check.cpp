/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the corruption function "plausibility_check" (PlausibilityCheck.h): the check of a receiver applied by an
// element to the messages it forwards. Each criterion and each action on its own; the selection; several checks on
// one element; what a check on a later element does to the output of each kind of falsification (integrity
// functions, IntegrityFunctions.h), on its own and through the elements of a network; dumps, refusals, live
// replacement and integrity contingencies on an element that has a check. The registry, the models and the core
// library are linked in.

#include "CommunicationLinks.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "IntegrityFunctions.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "PlausibilityCheck.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <toml++/toml.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <functional>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using ifm::CorruptionFunctionRegistry;
using ifm::FunctionContext;

namespace {

const tase2::SignalisationType TM = tase2::SignalisationType::TM;
const tase2::SignalisationType TS = tase2::SignalisationType::TS;
const tase2::SignalisationType CG = tase2::SignalisationType::CG;
const double kNaN = std::numeric_limits<double>::quiet_NaN();
const double kInf = std::numeric_limits<double>::infinity();

tase2::Tase2Extension tagged(tase2::SignalisationType type, int validity = tase2::QUALITY_VALIDITY_GOOD) {
    return tase2::Tase2Extension("tase2_id", type, tase2::getDefaultCause(type), validity, false);
}

MeasurementReceived measurement(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = tagged(TM),
                                const std::string& topic = "substation_1") {
    MeasurementSent sent(id, value, time, "SCADA", {}, topic, std::move(tase2));
    return MeasurementReceived(sent, time);
}

ControlReceived control(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = std::nullopt) {
    ControlSent sent(id, value, time, "RTU_1", {}, "HMI", std::move(tase2));
    return ControlReceived(sent, time);
}

std::shared_ptr<CorruptionFunction> make(const json& config, uint64_t seed = 42, double now = 0.0) {
    return CorruptionFunctionRegistry::get().create(config, FunctionContext{seed, now});
}

json check(json plausibility, json more = json::object()) {
    json c = {{"type", "plausibility_check"}, {"plausibility", std::move(plausibility)}};
    c.update(more);
    return c;
}

// What a message is after the function: its value and whether its validity says invalid
struct Out {
    double value;
    bool invalid;
};

Out pass(CorruptionFunction& f, MeasurementReceived m) {
    f.apply(m);
    return {m.value.to_double(), m.tase2_data && m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID};
}

Out pass(CorruptionFunction& f, const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = tagged(TM)) {
    return pass(f, measurement(id, value, time, std::move(tase2)));
}

std::string refusal(const json& config, bool validate_only = false) {
    try {
        FunctionContext context{42, 0.0};
        context.validate_only = validate_only;
        CorruptionFunctionRegistry::get().create(config, context);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

void expectRefused(const json& config, const std::string& must_say) {
    for (bool validate_only : {false, true}) {
        const std::string what = refusal(config, validate_only);
        EXPECT_FALSE(what.empty()) << "accepted: " << config.dump();
        EXPECT_NE(what.find(must_say), std::string::npos) << config.dump() << " refused with: " << what;
    }
}

int64_t count(const json& state, const char* key) { return state.at(key).get<int64_t>(); }
int64_t rejectedBy(const json& state, const char* criterion) { return state.at("rejected_by").at(criterion).get<int64_t>(); }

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

}  // namespace

// --- Each criterion ---------------------------------------------------------------------------------------------------

TEST(PlausibilityCheckFunction, TheModelsRegisterIt) {
    const auto types = CorruptionFunctionRegistry::get().types();
    EXPECT_NE(std::find(types.begin(), types.end(), "plausibility_check"), types.end());
    auto f = make(check({{"min", 0}, {"max", 420}}));
    EXPECT_NE(std::dynamic_pointer_cast<ifm::PlausibilityCheckFunction>(f), nullptr);
}

TEST(PlausibilityCheckFunction, RangeBoundsIncluded) {
    auto f = make(check({{"min", 0}, {"max", 420}}, {{"action", "count"}}));
    for (double v : {0.0, 420.0, 225.0}) EXPECT_FALSE(pass(*f, "U", v, 1.0).invalid);
    for (double v : {-0.001, 420.5}) EXPECT_FALSE(pass(*f, "U", v, 2.0).invalid);  // counted only
    const json s = f->state(3.0);
    EXPECT_EQ(count(s, "judged"), 5);
    EXPECT_EQ(count(s, "accepted"), 3);
    EXPECT_EQ(count(s, "rejected"), 2);
    EXPECT_EQ(rejectedBy(s, "range"), 2);
    EXPECT_EQ(rejectedBy(s, "rate"), 0);
    EXPECT_EQ(rejectedBy(s, "finite"), 0);
    EXPECT_EQ(rejectedBy(s, "quality"), 0);
}

TEST(PlausibilityCheckFunction, ANumberThatIsNotFiniteIsRejectedByFinite) {
    // Without a range too: finite is always tested. A value that fails several criteria is counted under the first
    // of finite, quality, range, rate.
    auto f = make(check({{"max_rate", 1.0}}));
    EXPECT_TRUE(pass(*f, "U", kNaN, 1.0).invalid);
    EXPECT_TRUE(pass(*f, "U", kInf, 2.0).invalid);
    EXPECT_TRUE(pass(*f, "U", -kInf, 3.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID)).invalid);
    const json s = f->state(4.0);
    EXPECT_EQ(rejectedBy(s, "finite"), 3);
    EXPECT_EQ(count(s, "rejected"), 3);
    // A number that is not finite is never a reference: the next value has no last value to be compared with
    EXPECT_FALSE(pass(*f, "U", 1000.0, 4.0).invalid);
}

TEST(PlausibilityCheckFunction, AValueFlaggedInvalidIsRejectedByQuality) {
    auto f = make(check({{"min", 0}, {"max", 420}}));
    EXPECT_TRUE(pass(*f, "U", 225.0, 1.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID)).invalid);
    EXPECT_FALSE(pass(*f, "U", 225.0, 2.0, tagged(TM, tase2::QUALITY_VALIDITY_QUESTIONABLE)).invalid);
    // Out of the range and invalid: counted by quality, which comes first
    EXPECT_TRUE(pass(*f, "U", 500.0, 3.0, tagged(TM, tase2::QUALITY_VALIDITY_INVALID)).invalid);
    const json s = f->state(4.0);
    EXPECT_EQ(rejectedBy(s, "quality"), 2);
    EXPECT_EQ(rejectedBy(s, "range"), 0);
    EXPECT_EQ(count(s, "accepted"), 1);
}

TEST(PlausibilityCheckFunction, RateAgainstTheLastAcceptedValueOfTheSignal) {
    auto f = make(check({{"max_rate", 2.0}}));
    EXPECT_FALSE(pass(*f, "U", 100.0, 10.0).invalid);  // first value: no last value, accepted
    EXPECT_FALSE(pass(*f, "U", 101.9, 11.0).invalid);  // 1.9 in 1 s
    EXPECT_TRUE(pass(*f, "U", 110.0, 12.0).invalid);   // 8.1 in 1 s: rejected, not a reference
    EXPECT_TRUE(pass(*f, "U", 110.0, 13.0).invalid);   // 8.1 in 2 s from 101.9 at 11
    EXPECT_FALSE(pass(*f, "U", 110.0, 15.5).invalid);  // 8.1 in 4.5 s: accepted, the new reference
    EXPECT_FALSE(pass(*f, "U", 111.0, 16.0).invalid);
    // Each signal has its own reference
    EXPECT_FALSE(pass(*f, "P", 0.0, 16.0).invalid);
    EXPECT_TRUE(pass(*f, "P", 5.0, 16.5).invalid);
    const json s = f->state(17.0);
    EXPECT_EQ(rejectedBy(s, "rate"), 3);
    EXPECT_EQ(count(s, "accepted"), 5);
    EXPECT_EQ(count(s, "signals"), 2);
}

TEST(PlausibilityCheckFunction, AGenuineStepIsRejectedToo) {
    // The receiver does not know the true value: the rate test has no exception for a step the value really made
    auto f = make(check({{"max_rate", 1.0}}));
    EXPECT_FALSE(pass(*f, "U", 225.0, 0.0).invalid);
    EXPECT_TRUE(pass(*f, "U", 215.0, 1.0).invalid);
    EXPECT_TRUE(pass(*f, "U", 215.0, 5.0).invalid);
    EXPECT_FALSE(pass(*f, "U", 215.0, 10.0).invalid);  // accepted once the time since the last accepted value allows it
}

TEST(PlausibilityCheckFunction, AStateIsJudgedOnFiniteQualityAndRangeOnly) {
    auto f = make(check({{"min", 0}, {"max", 2}, {"max_rate", 0.1}}, {{"kinds", {"status"}}}));
    EXPECT_FALSE(pass(*f, "BREAKER", Value(1), 0.0, tagged(TS)).invalid);
    EXPECT_FALSE(pass(*f, "BREAKER", Value(2), 0.1, tagged(TS)).invalid);  // a step the rate would refuse
    EXPECT_TRUE(pass(*f, "BREAKER", Value(3), 0.2, tagged(TS)).invalid);
    EXPECT_FALSE(pass(*f, "SWITCH", Value(true), 0.3, tagged(TS)).invalid);
    EXPECT_FALSE(pass(*f, "SWITCH", Value(false), 0.4, tagged(TS)).invalid);
    const json s = f->state(1.0);
    EXPECT_EQ(rejectedBy(s, "range"), 1);
    EXPECT_EQ(rejectedBy(s, "rate"), 0);
}

// --- Each action ------------------------------------------------------------------------------------------------------

TEST(PlausibilityCheckFunction, CountChangesNothing) {
    auto f = make(check({{"max", 10}}, {{"action", "count"}}));
    const Out out = pass(*f, "U", 50.0, 1.0);
    EXPECT_EQ(out.value, 50.0);
    EXPECT_FALSE(out.invalid);
    auto bare = measurement("U", 50.0, 2.0, std::nullopt);
    f->apply(bare);
    EXPECT_FALSE(bare.tase2_data.has_value());
    const json s = f->state(3.0);
    EXPECT_EQ(count(s, "rejected"), 2);
    EXPECT_EQ(count(s, "not_flagged"), 0);  // nothing was to be flagged
}

TEST(PlausibilityCheckFunction, FlagMarksTheValidityAndKeepsTheValue) {
    auto f = make(check({{"max", 10}}));  // "flag" is the default
    const Out out = pass(*f, "U", 50.0, 1.0);
    EXPECT_EQ(out.value, 50.0);
    EXPECT_TRUE(out.invalid);
    // An accepted value is left as it is, a questionable one included
    auto questionable = measurement("U", 5.0, 2.0, tagged(TM, tase2::QUALITY_VALIDITY_QUESTIONABLE));
    f->apply(questionable);
    EXPECT_EQ(questionable.tase2_data->validity, tase2::QUALITY_VALIDITY_QUESTIONABLE);
    // A message without quality information cannot be flagged: it is left as it is and counted apart
    auto bare = measurement("U", 50.0, 3.0, std::nullopt);
    f->apply(bare);
    EXPECT_EQ(bare.value.to_double(), 50.0);
    EXPECT_FALSE(bare.tase2_data.has_value());
    const json s = f->state(4.0);
    EXPECT_EQ(count(s, "rejected"), 2);
    EXPECT_EQ(count(s, "not_flagged"), 1);
    EXPECT_FALSE(s.at("description").contains("action"));  // the description as given: no action written
}

TEST(PlausibilityCheckFunction, HoldLastDeliversTheLastAcceptedValueFlagged) {
    auto f = make(check({{"min", 0}, {"max", 420}}, {{"action", "hold_last"}}));
    // No accepted value yet: as flag
    Out out = pass(*f, "U", 500.0, 0.0);
    EXPECT_EQ(out.value, 500.0);
    EXPECT_TRUE(out.invalid);
    EXPECT_FALSE(pass(*f, "U", 225.0, 1.0).invalid);
    out = pass(*f, "U", 500.0, 2.0);
    EXPECT_EQ(out.value, 225.0);
    EXPECT_TRUE(out.invalid);
    out = pass(*f, "U", -1.0, 3.0);
    EXPECT_EQ(out.value, 225.0);
    // A message without quality information gets the value, and is counted as not flagged
    auto bare = measurement("U", 600.0, 4.0, std::nullopt);
    f->apply(bare);
    EXPECT_EQ(bare.value.to_double(), 225.0);
    EXPECT_FALSE(pass(*f, "U", 226.0, 5.0).invalid);
    EXPECT_EQ(pass(*f, "U", 900.0, 6.0).value, 226.0);
    // The type of the value stays: an integer stays an integer
    auto f2 = make(check({{"max", 10}}, {{"action", "hold_last"}}));
    pass(*f2, "N", Value(7), 0.0);
    auto m = measurement("N", Value(12), 1.0);
    f2->apply(m);
    EXPECT_TRUE(std::holds_alternative<int>(m.value.value));
    EXPECT_EQ(m.value.to_double(), 7.0);
    const json s = f->state(7.0);
    EXPECT_EQ(count(s, "rejected"), 5);
    EXPECT_EQ(count(s, "not_flagged"), 1);
    EXPECT_EQ(count(s, "signals"), 1);
}

TEST(PlausibilityCheckFunction, HoldLastOfAStateDeliversTheLastAcceptedState) {
    auto f = make(check({{"min", 1}, {"max", 2}}, {{"action", "hold_last"}, {"kinds", {"status"}}}));
    pass(*f, "BREAKER", Value(2), 0.0, tagged(TS));
    auto m = measurement("BREAKER", Value(3), 1.0, tagged(TS));
    f->apply(m);
    EXPECT_EQ(m.value.to_double(), 2.0);
    EXPECT_EQ(m.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
}

TEST(PlausibilityCheckFunction, ARejectedValueIsNeverAReferenceUnderAnyAction) {
    for (const char* action : {"count", "flag", "hold_last"}) {
        auto f = make(check({{"max_rate", 1.0}}, {{"action", action}}));
        pass(*f, "U", 100.0, 0.0);
        pass(*f, "U", 150.0, 1.0);                                    // rejected
        EXPECT_FALSE(pass(*f, "U", 101.5, 2.0).invalid) << action;   // 1.5 in 2 s from 100: accepted
        const json s = f->state(3.0);
        EXPECT_EQ(count(s, "rejected"), 1) << action;
    }
}

// --- Selection --------------------------------------------------------------------------------------------------------

TEST(PlausibilityCheckFunction, SelectionByKindTopicAndSignal) {
    auto f = make(check({{"max", 10}}, {{"signals", {"*_U_value"}}, {"topics", {"substation_*"}}, {"kinds", {"analogue"}}}));
    EXPECT_TRUE(pass(*f, measurement("B1_U_value", 50.0, 0.0)).invalid);
    EXPECT_FALSE(pass(*f, measurement("B1_P_value", 50.0, 0.0)).invalid);                         // another signal
    EXPECT_FALSE(pass(*f, measurement("B1_U_value", 50.0, 0.0, tagged(TM), "PL1")).invalid);       // another topic
    EXPECT_FALSE(pass(*f, measurement("B1_U_value", Value(50), 0.0, tagged(TS))).invalid);         // another kind
    auto c = control("B1_U_value", 50.0, 0.0, tagged(TM));
    f->apply(c);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(count(f->state(1.0), "judged"), 1);
}

TEST(PlausibilityCheckFunction, TheDefaultKindsAreTheMeasurementsAndTheGeneralInterrogationIsNeverJudged) {
    auto f = make(check({{"max", 10}}));
    EXPECT_TRUE(pass(*f, "U", 50.0, 0.0).invalid);
    EXPECT_TRUE(pass(*f, "S", Value(50), 0.0, tagged(TS)).invalid);
    auto c = control("SETPOINT", 50.0, 0.0, tagged(TM));
    f->apply(c);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    auto cg = measurement("CG", 50.0, 0.0, tagged(CG));
    f->apply(cg);
    EXPECT_EQ(cg.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    auto all = make(check({{"max", 10}}, {{"kinds", {"analogue", "status", "control"}}}));
    all->apply(cg);
    EXPECT_EQ(cg.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(count(f->state(1.0), "judged"), 2);
    EXPECT_EQ(count(all->state(1.0), "judged"), 0);
}

TEST(PlausibilityCheckFunction, AShareChoosesTheSameSignalsAsAnIntegrityFunctionWithTheSameSeed) {
    auto f = make(check({{"max", 10}}, {{"share", 0.5}, {"selection_seed", 7}, {"action", "count"}}));
    auto bias = make({{"type", "bias"}, {"value", 1.0}, {"share", 0.5}, {"selection_seed", 7}});
    int judged = 0, chosen = 0;
    for (int k = 0; k < 400; k++) {
        const std::string id = "SIGNAL_" + std::to_string(k);
        const int64_t before = count(f->state(0.0), "judged");
        pass(*f, id, 50.0, 0.0);
        const bool judged_now = count(f->state(0.0), "judged") > before;
        const bool biased = pass(*bias, id, 0.0, 0.0).value != 0.0;
        EXPECT_EQ(judged_now, biased) << id;
        judged += judged_now;
        chosen += biased;
    }
    EXPECT_GT(judged, 150);
    EXPECT_LT(judged, 250);
    EXPECT_EQ(judged, chosen);
}

TEST(PlausibilityCheckFunction, ALongListOfIdentifiersIsLookedUpByHash) {
    json ids = json::array();
    for (int k = 0; k < 20; k++) ids.push_back("SUB_" + std::to_string(k) + "_U_value");
    auto f = make(check({{"max", 10}}, {{"signals", ids}}));
    EXPECT_TRUE(pass(*f, "SUB_13_U_value", 50.0, 0.0).invalid);
    EXPECT_FALSE(pass(*f, "SUB_99_U_value", 50.0, 0.0).invalid);
    EXPECT_FALSE(pass(*f, "SUB_13_P_value", 50.0, 0.0).invalid);
}

TEST(PlausibilityCheckFunction, MoreThanEightIdentifiersWithoutAStarAreLookedUpByHash) {
    // The rule the check shares with the integrity functions: up to eight identifiers are compared as text, more are
    // hashed (the identifier of each message is then hashed, a range only included)
    const auto hashesOf = [](int n) {
        json ids = json::array();
        for (int k = 0; k < n; k++) ids.push_back("SUB_" + std::to_string(k) + "_U_value");
        auto patterns = ifm::integrity::patternsOf(json{{"signals", ids}}, "signals", "identifiers", "test");
        std::vector<uint64_t> hashes;
        uint64_t lengths = 0;
        ifm::integrity::hashLongList(patterns, hashes, lengths);
        return hashes.size();
    };
    EXPECT_EQ(hashesOf(8), 0u);
    EXPECT_EQ(hashesOf(9), 9u);
    auto f = make(check({{"max", 10}}, {{"signals", json::array({"A1", "A2", "A3", "A4", "A5", "A6", "A7", "A8", "A9"})}}));
    EXPECT_TRUE(pass(*f, "A9", 50.0, 0.0).invalid);
    EXPECT_FALSE(pass(*f, "A10", 50.0, 0.0).invalid);
}

TEST(PlausibilityCheckFunction, ACommandIsJudgedWhenItsKindIsSelected) {
    // A set-point out of the range is counted, flagged when it carries quality information; an order (a boolean)
    // is judged as a state
    auto f = make(check({{"min", 0}, {"max", 100}, {"max_rate", 1.0}}, {{"kinds", {"control"}}}));
    auto c = control("SETPOINT", 150.0, 0.0, tagged(TM));
    f->apply(c);
    EXPECT_EQ(c.value.to_double(), 150.0);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
    auto bare = control("SETPOINT", 150.0, 1.0);
    f->apply(bare);
    auto order = control("BREAKER", Value(true), 2.0);
    f->apply(order);
    auto order2 = control("BREAKER", Value(false), 2.1);
    f->apply(order2);
    const json s = f->state(3.0);
    EXPECT_EQ(count(s, "judged"), 4);
    EXPECT_EQ(count(s, "rejected"), 2);
    EXPECT_EQ(count(s, "not_flagged"), 1);
    EXPECT_EQ(rejectedBy(s, "rate"), 0);
}

// --- Several checks, the table, a dump ----------------------------------------------------------------------------------

TEST(PlausibilityCheckFunction, SeveralChecksOnOneElementInTheOrderOfTheList) {
    // The first check flags the voltages out of their range; the second one, on every analogue signal, then rejects
    // them by their quality, and judges the powers on their own range
    auto voltages = make(check({{"min", 200}, {"max", 250}}, {{"signals", {"*_U_value"}}}), 1);
    auto powers = make(check({{"min", -500}, {"max", 500}}), 2);
    std::vector<std::shared_ptr<CorruptionFunction>> list = {voltages, powers};
    const auto through = [&](const std::string& id, double v) {
        auto m = measurement(id, v, 0.0);
        for (auto& f : list) f->apply(m);
        return m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
    };
    EXPECT_FALSE(through("B1_U_value", 225.0));
    EXPECT_TRUE(through("B1_U_value", 300.0));
    EXPECT_FALSE(through("L1_P_value", 300.0));
    EXPECT_TRUE(through("L1_P_value", 600.0));
    const json second = powers->state(1.0);
    EXPECT_EQ(rejectedBy(second, "quality"), 1);
    EXPECT_EQ(rejectedBy(second, "range"), 1);
    EXPECT_EQ(rejectedBy(voltages->state(1.0), "range"), 1);
}

TEST(PlausibilityCheckFunction, TheTableOfSignalsIsBoundedAndKeptOnlyWhenNeeded) {
    auto f = make(check({{"max", 100}, {"max_rate", 1.0}}, {{"max_signals", 2}}));
    for (const char* id : {"A", "B", "C", "C"}) pass(*f, id, 0.0, 0.0);
    EXPECT_TRUE(pass(*f, "A", 50.0, 1.0).invalid);
    // A signal beyond the table is judged on finite, quality and range, not on the rate
    EXPECT_FALSE(pass(*f, "C", 50.0, 1.0).invalid);
    EXPECT_TRUE(pass(*f, "C", 500.0, 2.0).invalid);
    EXPECT_TRUE(pass(*f, "C", kNaN, 3.0).invalid);
    json s = f->state(4.0);
    EXPECT_EQ(count(s, "signals"), 2);
    EXPECT_EQ(count(s, "over_max_signals"), 5);
    EXPECT_EQ(count(s, "judged"), 8);
    EXPECT_EQ(rejectedBy(s, "range"), 1);
    EXPECT_EQ(rejectedBy(s, "finite"), 1);
    EXPECT_EQ(rejectedBy(s, "rate"), 1);
    // Beyond the table, "hold_last" has no last value: a rejected value is flagged and keeps its own value
    auto hold = make(check({{"max", 100}}, {{"action", "hold_last"}, {"max_signals", 1}}));
    pass(*hold, "A", 5.0, 0.0);
    pass(*hold, "B", 5.0, 0.0);
    const Out out = pass(*hold, "B", 500.0, 1.0);
    EXPECT_EQ(out.value, 500.0);
    EXPECT_TRUE(out.invalid);
    EXPECT_EQ(count(hold->state(2.0), "over_max_signals"), 2);
    // A range with "count" or "flag" keeps nothing per signal
    for (const char* action : {"count", "flag"}) {
        auto range = make(check({{"max", 10}}, {{"max_signals", 1}, {"action", action}}));
        for (const char* id : {"A", "B", "C"}) pass(*range, id, 50.0, 0.0);
        s = range->state(1.0);
        EXPECT_FALSE(s.contains("signals")) << action;
        EXPECT_EQ(count(s, "over_max_signals"), 0) << action;
        EXPECT_EQ(count(s, "rejected"), 3) << action;
    }
    // hold_last keeps the last accepted value of each signal
    auto keep = make(check({{"max", 10}}, {{"action", "hold_last"}}));
    pass(*keep, "A", 5.0, 0.0);
    EXPECT_EQ(count(keep->state(1.0), "signals"), 1);
}

TEST(PlausibilityCheckFunction, AStateTakesNoEntryWhenOnlyTheRateWouldNeedOne) {
    // The rate is not tested on a state: with a rate and "flag", states take no entry of the table
    auto f = make(check({{"min", 0}, {"max", 300}, {"max_rate", 1.0}}, {{"max_signals", 2}}));
    EXPECT_FALSE(pass(*f, "BRK1", Value(1), 0.0, tagged(TS)).invalid);
    EXPECT_FALSE(pass(*f, "BRK2", Value(1), 0.0, tagged(TS)).invalid);
    EXPECT_FALSE(pass(*f, "ON", Value(true), 0.0).invalid);  // a boolean is a state too
    EXPECT_TRUE(pass(*f, "U", 9999.0, 0.0).invalid);
    EXPECT_FALSE(pass(*f, "U", 100.0, 1.0).invalid);
    EXPECT_TRUE(pass(*f, "U", 150.0, 2.0).invalid);  // the rate, from 100 at 1
    const json s = f->state(3.0);
    EXPECT_EQ(count(s, "signals"), 1);
    EXPECT_EQ(count(s, "over_max_signals"), 0);
    // With "hold_last" a state takes an entry: its last accepted value is delivered in place of a rejected one
    auto hold = make(check({{"min", 1}, {"max", 2}, {"max_rate", 1.0}}, {{"action", "hold_last"}, {"kinds", {"status"}}}));
    pass(*hold, "BRK1", Value(2), 0.0, tagged(TS));
    EXPECT_EQ(pass(*hold, "BRK1", Value(3), 1.0, tagged(TS)).value, 2.0);
    EXPECT_EQ(count(hold->state(2.0), "signals"), 1);
}

TEST(PlausibilityCheckFunction, ACommandAndAMeasurementWithTheSameIdentifierHaveTheirOwnReference) {
    auto f = make(check({{"max_rate", 1.0}}, {{"kinds", {"analogue", "control"}}}));
    pass(*f, "P1", 100.0, 0.0);
    auto c = control("P1", 500.0, 10.0, tagged(TM));  // a set-point named like the measurement: its first value
    f->apply(c);
    EXPECT_EQ(c.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_FALSE(pass(*f, "P1", 101.0, 11.0).invalid);  // from 100 at 0, not from the command
    auto c2 = control("P1", 500.5, 11.0, tagged(TM));
    f->apply(c2);
    EXPECT_EQ(c2.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(count(f->state(12.0), "signals"), 2);
}

TEST(PlausibilityCheckFunction, AMessageOlderThanTheReferenceIsJudgedAgainstItAndNeverReplacesIt) {
    // The path is applied when a message is sent: a check can see a message that leaves it before the reference. It
    // is judged against the reference (the time between them taken without its sign) and never replaces it.
    auto f = make(check({{"max_rate", 1.0}}));
    pass(*f, "U", 100.0, 10.0);
    EXPECT_FALSE(pass(*f, "U", 101.5, 8.0).invalid);   // 1.5 in |8 - 10| = 2 s: accepted
    EXPECT_TRUE(pass(*f, "U", 104.0, 9.0).invalid);    // 4 in 1 s from 100 at 10
    EXPECT_TRUE(pass(*f, "U", 101.9, 10.5).invalid);   // 1.9 in 0.5 s from 100 at 10, not 0.4 in 2.5 s from 101.5 at 8
    EXPECT_FALSE(pass(*f, "U", 100.4, 10.5).invalid);  // the reference is still 100 at 10
    // A stale message accepted does not open the rate test to a jump
    auto g = make(check({{"max_rate", 1.0}}));
    pass(*g, "U", 100.0, 10.0);
    EXPECT_FALSE(pass(*g, "U", 100.0, 0.0).invalid);
    EXPECT_TRUE(pass(*g, "U", 110.0, 10.1).invalid);   // 10 in 0.1 s from 100 at 10
    // Two values with the same time: any change is rejected by a rate
    auto h = make(check({{"max_rate", 1000.0}}));
    pass(*h, "U", 100.0, 5.0);
    EXPECT_TRUE(pass(*h, "U", 100.001, 5.0).invalid);
    EXPECT_FALSE(pass(*h, "U", 100.0, 5.0).invalid);
}

TEST(PlausibilityCheckFunction, HoldLastNeverDeliversTheValueOfALaterMessage) {
    // m1 is sent first and leaves the element at 2.0; m2, sent after it, leaves at 1.1. Rejected, m2 keeps its own
    // value (flagged): the value of m1 has not left the element yet.
    auto f = make(check({{"min", 0}, {"max", 200}, {"max_rate", 1.0}}, {{"action", "hold_last"}}));
    auto m1 = measurement("U", 150.0, 0.0);
    m1.time_received = 2.0;
    EXPECT_FALSE(pass(*f, m1).invalid);
    auto m2 = measurement("U", 100.0, 1.0);
    m2.time_received = 1.1;
    const Out out = pass(*f, m2);
    EXPECT_EQ(out.value, 100.0);
    EXPECT_TRUE(out.invalid);
    // A rejected message that leaves after the reference gets its value
    const Out later = pass(*f, "U", 100.0, 3.0);
    EXPECT_EQ(later.value, 150.0);
    EXPECT_TRUE(later.invalid);
    EXPECT_EQ(rejectedBy(f->state(4.0), "rate"), 2);
}

TEST(PlausibilityCheckFunction, ADumpInTheMiddleKeepsReferencesAndCounters) {
    for (const char* action : {"count", "flag", "hold_last"}) {
        const json config = check({{"min", 0}, {"max", 120}, {"max_rate", 2.0}}, {{"action", action}, {"signals", {"S_*"}}});
        auto original = std::dynamic_pointer_cast<ifm::PlausibilityCheckFunction>(make(config));
        const auto value = [](int i, int k) { return 100.0 + 15.0 * std::sin(0.7 * i + k) + (i % 17 == 0 ? 40.0 : 0.0); };
        const auto feed = [&](ifm::PlausibilityCheckFunction& f, int i) {
            std::vector<double> out;
            for (int k = 0; k < 5; k++) {
                const Out o = pass(f, "S_" + std::to_string(k), value(i, k), 0.5 * i);
                out.push_back(o.value);
                out.push_back(o.invalid);
            }
            return out;
        };
        for (int i = 0; i < 40; i++) feed(*original, i);
        auto restored = loadFromString<ifm::PlausibilityCheckFunction>(saveToString(*original));
        EXPECT_EQ(restored.state(20.0), original->state(20.0)) << action;
        for (int i = 40; i < 120; i++) ASSERT_EQ(feed(restored, i), feed(*original, i)) << action << " message " << i;
        EXPECT_EQ(restored.state(60.0), original->state(60.0)) << action;
        EXPECT_GT(count(original->state(60.0), "rejected"), 0) << action;
    }
}

TEST(PlausibilityCheckFunction, TwoRunsGiveTheSameResult) {
    const json config = check({{"min", 0}, {"max", 120}, {"max_rate", 2.0}}, {{"action", "hold_last"}, {"share", 0.5}});
    std::vector<double> runs[2];
    for (int run = 0; run < 2; run++) {
        auto f = make(config, 1234);
        for (int i = 0; i < 300; i++) runs[run].push_back(pass(*f, "S_" + std::to_string(i % 7), 100.0 + 30.0 * std::sin(0.9 * i), 0.3 * i).value);
    }
    EXPECT_EQ(runs[0], runs[1]);
}

// --- Refusals ---------------------------------------------------------------------------------------------------------

TEST(PlausibilityCheckFunction, AWrongDescriptionIsRefusedWithWhatToWrite) {
    const json range = {{"min", 0}, {"max", 420}};
    expectRefused({{"type", "plausibility_check"}}, "give 'plausibility' with a range (min, max) or a rate (max_rate)");
    expectRefused(check(json::object()), "give a range (min, max) or a rate (max_rate) in 'plausibility'");
    expectRefused(check({{"abs_tolerance", 0.5}, {"max", 10}}), "'abs_tolerance' and 'rel_tolerance' need the true value, which a receiver does not know");
    expectRefused(check({{"rel_tolerance", 0.02}, {"max_rate", 1}}), "'abs_tolerance' and 'rel_tolerance' need the true value");
    expectRefused(check({{"min", 5}, {"max", 1}}), "'min' of 'plausibility' must not be above 'max'");
    expectRefused(check({{"maximum", 1}}), "unknown parameter 'maximum' in 'plausibility'");
    expectRefused(check(range, {{"action", "reject"}}), "'action' must be \"count\", \"flag\", \"hold_last\" or \"drop\"");
    expectRefused(check(range, {{"action", true}}), "'action' must be \"count\", \"flag\", \"hold_last\" or \"drop\"");
    expectRefused(check(range, {{"start", 10}}), "unknown parameter 'start' (action, kinds, max_signals, plausibility, selection_seed, share, signals, topics)");
    expectRefused(check(range, {{"credibility", "credible"}}), "unknown parameter 'credibility'");
    expectRefused(check(range, {{"kinds", json::array()}}), "'kinds' must not be empty");
    expectRefused(check(range, {{"kinds", {"breaker"}}}), "unknown kind 'breaker' (analogue, status, control)");
    expectRefused(check(range, {{"kinds", {"control"}}, {"action", "hold_last"}}),
                  "a command has no last value to repeat: with kind 'control' use \"count\" or \"flag\"");
    expectRefused(check(range, {{"signals", json::array()}}), "'signals' must not be empty");
    expectRefused(check(range, {{"topics", "substation_1"}}), "'topics' must be a list of topics");
    expectRefused(check(range, {{"share", 0}}), "'share' must be in ]0, 1]");
    expectRefused(check(range, {{"selection_seed", -1}}), "'selection_seed' must be a non-negative integer");
    expectRefused(check(range, {{"max_signals", 0}}), "'max_signals' must be a positive integer");
    // The owner of a refusal is named
    EXPECT_EQ(refusal(check(range, {{"action", "reject"}})).rfind("Corruption function 'plausibility_check': ", 0), 0u);
}

// --- What a check on a later element does to each kind of falsification ------------------------------------------------

namespace {

// A signal that the true value moves no faster than 'speed' per second
double trueValue(double t, double speed) { return 100.0 + (speed / 0.2) * std::sin(0.2 * t); }

struct Verdicts {
    int judged = 0, rejected = 0, rejected_by_rate = 0, rejected_other = 0, changed = 0, changed_rejected = 0;
    // Rejections of a value whose signal had its previous value accepted (the check then judges against the value the
    // falsifier delivered last), and among them those that lie between that value and the true value
    int rejected_after_accepted = 0, towards_truth = 0;
};

// A falsifying function on one element, a check on a later one: every 0.5 s a message of each of three signals leaves
// the falsifier at t and the checking element at t + delay(t), in the order of emission. The check sees the true
// values for 10 s before the window of the falsifier opens.
Verdicts falsifyThenCheck(const json& falsifier_config, const json& check_config, uint64_t seed, double speed,
                          const std::function<double(int)>& delay = [](int) { return 0.05; }) {
    auto falsifier = make(falsifier_config, seed);
    auto receiver = make(check_config, seed + 1);
    Verdicts v;
    std::map<std::string, double> last_delivered;
    std::map<std::string, bool> last_accepted;
    for (int i = 0; i < 400; i++) {
        const double t = 0.5 * i;
        for (int k = 0; k < 3; k++) {
            const std::string id = "SIG_" + std::to_string(k);
            const double x = trueValue(t + 3.0 * k, speed);
            auto m = measurement(id, x, t);
            falsifier->apply(m);
            const double delivered = m.value.to_double();
            m.time_received = t + delay(i);
            const bool already_invalid = m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
            receiver->apply(m);
            const bool rejected = !already_invalid && m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
            const bool changed = delivered != x;
            v.changed += changed;
            v.rejected += rejected;
            v.changed_rejected += changed && rejected;
            if (rejected && last_delivered.count(id) && last_accepted[id]) {
                v.rejected_after_accepted++;
                const double last = last_delivered[id];
                if (delivered >= std::min(last, x) && delivered <= std::max(last, x)) v.towards_truth++;
            }
            last_delivered[id] = delivered;
            last_accepted[id] = !rejected && !already_invalid;
        }
    }
    const json s = receiver->state(1000.0);
    v.judged = static_cast<int>(count(s, "judged"));
    v.rejected_by_rate = static_cast<int>(rejectedBy(s, "rate"));
    v.rejected_other = static_cast<int>(rejectedBy(s, "range") + rejectedBy(s, "finite") + rejectedBy(s, "quality"));
    EXPECT_EQ(v.rejected, count(s, "rejected"));
    return v;
}

// The window of a falsifier: from t = 10, to t = 160 or to the end of the run
json withWindow(json f, bool ends = true) {
    f["start"] = 10.0;
    if (ends) f["duration"] = 150.0;
    return f;
}

const std::function<double(int)> kNoDelay = [](int) { return 0.0; };

// The effects of the integrity functions that can be credible, with parameters that move a value of about 100
const std::vector<json>& credibleEffects() {
    static const std::vector<json> effects = {
        {{"type", "bias"}, {"value", 8.0}},
        {{"type", "bias"}, {"value", -0.05}, {"relative", true}},
        {{"type", "gain"}, {"factor", 1.07}},
        {{"type", "drift"}, {"rate", 0.5}, {"cap", 9.0}},
        {{"type", "constant"}, {"value", 50.0}},
        {{"type", "frozen"}},
        {{"type", "noise"}, {"stddev", 4.0}},
        {{"type", "spikes"}, {"probability", 0.2}, {"magnitude", 20.0}},
        {{"type", "replay"}, {"record", 20.0}},
    };
    return effects;
}

}  // namespace

TEST(WhatACheckDetects, ACredibleFalsificationWithARangeOnlyIsNeverRejectedByTheSameRange) {
    // Property, over effects, seeds and the speed of the true value: whatever the falsifier's tolerance and rate
    const json range = {{"min", 90.0}, {"max", 110.0}};
    for (const json& effect : credibleEffects()) {
        for (uint64_t seed = 1; seed <= 12; seed++) {
            for (double speed : {0.2, 1.0, 1.8}) {
                json falsifier = withWindow(effect);
                falsifier["credibility"] = "credible";
                falsifier["plausibility"] = {{"min", 90.0}, {"max", 110.0}, {"abs_tolerance", 6.0}, {"max_rate", 0.5}};
                const Verdicts v = falsifyThenCheck(falsifier, check(range), seed, speed);
                EXPECT_EQ(v.rejected, 0) << effect.dump() << " seed " << seed << " speed " << speed;
                EXPECT_GT(v.changed, 0) << effect.dump();
            }
        }
    }
}

TEST(WhatACheckDetects, ACredibleFalsificationIsRejectedByTheRangeWhereTheTrueValueLeavesIt) {
    // The true value between 85 and 115, the range of P and of the check 90 to 110: values are rejected by the range,
    // as the true values are without falsification
    const json range = {{"min", 90.0}, {"max", 110.0}};
    json falsifier = withWindow({{"type", "bias"}, {"value", 8.0}});
    falsifier["credibility"] = "credible";
    falsifier["plausibility"] = {{"min", 90.0}, {"max", 110.0}, {"abs_tolerance", 6.0}};
    const Verdicts v = falsifyThenCheck(falsifier, check(range), 1, 3.0);
    EXPECT_GT(v.rejected, 0);
    EXPECT_EQ(v.rejected_by_rate, 0);
    const Verdicts unfalsified = falsifyThenCheck({{"type", "bias"}, {"value", 8.0}, {"start", 1e9}}, check(range), 1, 3.0);
    EXPECT_GT(unfalsified.rejected, 0);
}

TEST(WhatACheckDetects, ACredibleFalsificationWithARateIsRejectedOnlyWhereItMovesBackTowardsTheTrueValue) {
    // Property, over effects, seeds and the speed of the true value (no faster than the rate divided by the factor of
    // the gain, 1.07), the messages arriving in order at the times at which they left the falsifier (no delay between
    // the two elements): the check rejects nothing by
    // its range. Where the previous value of the signal was accepted, a value the check rejects is one that the
    // falsifier let jump back towards the true value (the exception of the rate test that the receiver does not have);
    // after a rejection the check judges against an older value than the falsifier does, and more values can follow
    // it. Effects that only move away from the true value are never rejected.
    const double rate = 2.0;
    const json receiver = check({{"min", 80.0}, {"max", 120.0}, {"max_rate", rate}});
    std::map<std::string, int> rejected_per_effect, following_per_effect;
    for (const json& effect : credibleEffects()) {
        for (const bool with_tolerance : {false, true}) {
            for (uint64_t seed = 1; seed <= 12; seed++) {
                for (const double speed : {0.4 * rate, 0.8 * rate, 0.93 * rate}) {
                    json falsifier = withWindow(effect, false);
                    falsifier["credibility"] = "credible";
                    falsifier["plausibility"] = {{"min", 80.0}, {"max", 120.0}, {"max_rate", rate}};
                    if (with_tolerance) falsifier["plausibility"]["abs_tolerance"] = 6.0;
                    const Verdicts v = falsifyThenCheck(falsifier, receiver, seed, speed, kNoDelay);
                    EXPECT_EQ(v.rejected_other, 0) << falsifier.dump() << " seed " << seed << " speed " << speed;
                    EXPECT_EQ(v.towards_truth, v.rejected_after_accepted) << falsifier.dump() << " seed " << seed << " speed " << speed;
                    rejected_per_effect[effect.dump()] += v.rejected;
                    following_per_effect[effect.dump()] += v.rejected - v.rejected_after_accepted;
                }
            }
        }
    }
    for (const json& effect : credibleEffects()) {
        const std::string type = effect.at("type");
        const bool moves_away_only = type == "bias" || type == "gain" || type == "drift" || type == "constant" || type == "frozen";
        if (moves_away_only) {
            EXPECT_EQ(rejected_per_effect[effect.dump()], 0) << effect.dump();
        } else {
            EXPECT_GT(rejected_per_effect[effect.dump()], 0) << effect.dump() << ": the property above is then vacuous for it";
            EXPECT_GT(following_per_effect[effect.dump()], 0) << effect.dump() << ": values that follow a rejected one";
        }
    }
}

TEST(WhatACheckDetects, ACredibleFalsificationIsRejectedWhenTheTrueValueMovesFasterThanTheRate) {
    // The falsifier forgives a step of the true value; the receiver does not, and rejects the true value too
    const json falsifier = withWindow({{"type", "bias"}, {"value", 8.0}, {"credibility", "credible"},
                                       {"plausibility", {{"max_rate", 0.5}}}});
    const Verdicts v = falsifyThenCheck(falsifier, check({{"max_rate", 0.5}}), 3, 3.0);
    EXPECT_GT(v.rejected, 0);
    // With no falsification at all, the same check rejects the same true traffic
    const Verdicts unfalsified = falsifyThenCheck({{"type", "bias"}, {"value", 8.0}, {"start", 1e9}}, check({{"max_rate", 0.5}}), 3, 3.0);
    EXPECT_GT(unfalsified.rejected, 0);
    EXPECT_EQ(unfalsified.changed, 0);
}

TEST(WhatACheckDetects, ACredibleFalsificationCanBeRejectedWhenTheDelayBetweenTheTwoElementsVaries) {
    // Example: the falsifier keeps the rate on the times at which the values leave it; a later element sees them at
    // other times, closer together for some. A drift at half the rate passes with a constant delay, not with a delay
    // that alternates between 0 and 0.4 s.
    const json falsifier = withWindow({{"type", "drift"}, {"rate", 0.5}, {"cap", 9.0}, {"credibility", "credible"},
                                       {"plausibility", {{"max_rate", 1.0}}}}, false);
    const Verdicts steady = falsifyThenCheck(falsifier, check({{"max_rate", 1.0}}), 5, 0.0);
    EXPECT_EQ(steady.rejected, 0);
    EXPECT_GT(steady.changed, 0);
    const Verdicts jitter = falsifyThenCheck(falsifier, check({{"max_rate", 1.0}}), 5, 0.0, [](int i) { return i % 2 ? 0.4 : 0.0; });
    EXPECT_GT(jitter.rejected, 0);
}

TEST(WhatACheckDetects, AConstantDelayBetweenTheTwoElementsRejectsNothingMoreUpToTheRoundingOfTheTimes) {
    // Property, over the effects that move away from the true value, delays and speeds of the true value no faster than
    // the rate divided by the factor of the gain: a check with the same rate, on an element that the values reach after
    // a constant delay, accepts them all (the delays tested: 1 ms to 7.77 s). The drift is asked to go faster than the
    // rate: it moves at the rate exactly.
    const std::vector<json> effects = {
        {{"type", "bias"}, {"value", 8.0}},   {{"type", "bias"}, {"value", -0.05}, {"relative", true}},
        {{"type", "gain"}, {"factor", 1.07}}, {{"type", "drift"}, {"rate", 5.0}, {"cap", 9.0}},
        {{"type", "frozen"}},
    };
    const auto credible = [](json effect) {
        json f = withWindow(std::move(effect), false);
        f["credibility"] = "credible";
        f["plausibility"] = {{"max_rate", 1.0}};
        return f;
    };
    const std::vector<double> delays = {0.0, 0.25, 0.5, 2.0, 0.001, 0.0333, 0.05, 0.07, 0.1, 0.123, 0.3, 7.77};
    for (const json& effect : effects) {
        for (double d : delays) {
            for (double speed : {0.0, 0.3, 0.9}) {
                const Verdicts v = falsifyThenCheck(credible(effect), check({{"max_rate", 1.0}}), 5, speed, [d](int) { return d; });
                EXPECT_EQ(v.rejected, 0) << effect.dump() << " delay " << d << " speed " << speed;
                if (speed > 0) {
                    EXPECT_GT(v.changed, 0) << effect.dump();
                }
            }
        }
    }
    // A credible constant far from the true value moves towards it at the rate exactly: after a delay that the sum
    // with the times does not keep exactly, the time between two values seen by the check can be a rounding below
    // the one seen by the falsifier, and values are rejected (here after 1 ms, 33.3 ms, 50 ms, 123 ms, 0.3 s, 7.77 s);
    // after a delay of 0, 0.25, 0.5 or 2 s, none.
    for (double d : delays) {
        const Verdicts v = falsifyThenCheck(credible({{"type", "constant"}, {"value", 50.0}}), check({{"max_rate", 1.0}}), 5, 0.3, [d](int) { return d; });
        const bool rounded = d == 0.001 || d == 0.0333 || d == 0.05 || d == 0.123 || d == 0.3 || d == 7.77;
        EXPECT_EQ(v.rejected > 0, rounded) << "delay " << d << ": " << v.rejected << " rejected";
        EXPECT_EQ(v.rejected_other, 0);
    }
}

TEST(WhatACheckDetects, ACredibleGainOrRelativeBiasStepsByItsFactorTimesTheTrueStep) {
    // A gain of 1.07 (or a relative bias of +0.07) makes each step of the true value 1.07 times larger: with the true
    // value moving at 0.97 times the rate, the falsified values move faster than the rate and the check rejects some;
    // at 0.9 / 1.07 times the rate, none.
    const double rate = 2.0;
    const json receiver = check({{"min", 80.0}, {"max", 130.0}, {"max_rate", rate}});
    for (const json& effect : {json{{"type", "gain"}, {"factor", 1.07}}, json{{"type", "bias"}, {"value", 0.07}, {"relative", true}}}) {
        json falsifier = withWindow(effect, false);
        falsifier["credibility"] = "credible";
        falsifier["plausibility"] = {{"min", 80.0}, {"max", 130.0}, {"max_rate", rate}};
        const Verdicts fast = falsifyThenCheck(falsifier, receiver, 1, 0.97 * rate, kNoDelay);
        EXPECT_GT(fast.rejected_by_rate, 0) << effect.dump();
        EXPECT_EQ(fast.rejected_other, 0) << effect.dump();
        const Verdicts slow = falsifyThenCheck(falsifier, receiver, 1, 0.9 * rate / 1.07, kNoDelay);
        EXPECT_EQ(slow.rejected, 0) << effect.dump();
        EXPECT_GT(slow.changed, 0) << effect.dump();
        // Without the falsification, the true values at 0.97 times the rate pass
        EXPECT_EQ(falsifyThenCheck({{"type", "gain"}, {"factor", 1.07}, {"start", 1e9}}, receiver, 1, 0.97 * rate, kNoDelay).rejected, 0);
    }
}

TEST(WhatACheckDetects, TheEndOfACredibleFalsificationIsAStepTheRateCanReject) {
    // Example: a credible drift held at 9 above the true value by its cap ends at t = 160; the value goes back to the
    // true value in one step, which a check with a rate of 1 per second rejects until 9 s have passed since the last
    // value it accepted
    const json falsifier = withWindow({{"type", "drift"}, {"rate", 1.0}, {"cap", 9.0}, {"credibility", "credible"},
                                       {"plausibility", {{"max_rate", 1.0}}}});
    auto f = make(falsifier, 5);
    auto receiver = make(check({{"max_rate", 1.0}}), 6);
    std::vector<double> rejected_at;
    for (int i = 0; i < 400; i++) {
        auto m = measurement("U", 100.0, 0.5 * i);
        f->apply(m);
        receiver->apply(m);
        if (m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID) rejected_at.push_back(0.5 * i);
    }
    ASSERT_EQ(rejected_at.size(), 17u);  // t = 160 to 168: 9 from the last accepted value, at 159.5
    EXPECT_EQ(rejected_at.front(), 160.0);
    EXPECT_EQ(rejected_at.back(), 168.0);
}

TEST(WhatACheckDetects, ANonCredibleFalsificationByItsRangeIsAlwaysRejectedByTheRange) {
    // Property, over effects and seeds: every value changed is rejected, by the range
    const json range = {{"min", 80.0}, {"max", 120.0}};
    const std::vector<json> effects = {
        {{"type", "bias"}, {"value", 1.0}},  {{"type", "gain"}, {"factor", 1.01}},          {{"type", "noise"}, {"stddev", 2.0}},
        {{"type", "constant"}, {"value", 100.0}}, {{"type", "spikes"}, {"probability", 0.3}, {"magnitude", 5.0}},
        {{"type", "drift"}, {"rate", 0.1}},
    };
    for (const json& effect : effects) {
        for (uint64_t seed = 1; seed <= 10; seed++) {
            json falsifier = withWindow(effect);
            falsifier["credibility"] = "non_credible";
            falsifier["plausibility"] = range;
            const Verdicts v = falsifyThenCheck(falsifier, check(range, {{"action", "flag"}}), seed, 1.0);
            EXPECT_GT(v.changed, 0) << effect.dump();
            EXPECT_EQ(v.changed_rejected, v.changed) << effect.dump() << " seed " << seed;
            EXPECT_EQ(v.rejected, v.changed) << effect.dump() << " seed " << seed;
            EXPECT_EQ(v.rejected_other, v.rejected) << effect.dump();
        }
    }
    // out_of_range is non-credible by nature
    const Verdicts v = falsifyThenCheck(withWindow({{"type", "out_of_range"}, {"plausibility", range}}), check(range), 1, 1.0);
    EXPECT_EQ(v.rejected, v.changed);
    EXPECT_EQ(v.rejected_other, v.rejected);
}

TEST(WhatACheckDetects, ANonCredibleFalsificationWithARangeAndAToleranceIsRejectedByTheRangeOnlyWhereItLeavesIt) {
    // P has a range and a tolerance: the value is moved by twice the tolerance, which can stay in the range. Property,
    // over effects and the speed of the true value: a value changed is rejected by the range exactly when it is out of
    // the range. At speed 1 (the true value between 95 and 105) nothing leaves the range: nothing is rejected.
    const json range = {{"min", 80.0}, {"max", 120.0}};
    for (const json& effect : {json{{"type", "bias"}, {"value", 1.0}}, json{{"type", "noise"}, {"stddev", 1.0}}}) {
        for (double speed : {1.0, 3.6}) {
            json config = withWindow(effect);
            config["credibility"] = "non_credible";
            config["plausibility"] = {{"min", 80.0}, {"max", 120.0}, {"abs_tolerance", 3.0}};
            auto falsifier = make(config, 3);
            auto receiver = make(check(range), 4);
            int changed = 0, out = 0, rejected = 0;
            for (int i = 0; i < 400; i++) {
                const double t = 0.5 * i;
                const double x = trueValue(t, speed);
                auto m = measurement("U", x, t);
                falsifier->apply(m);
                const double delivered = m.value.to_double();
                receiver->apply(m);
                const bool is_rejected = m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
                changed += delivered != x;
                out += delivered < 80.0 || delivered > 120.0;
                rejected += is_rejected;
                EXPECT_EQ(is_rejected, delivered < 80.0 || delivered > 120.0) << effect.dump() << " at " << t;
            }
            EXPECT_GT(changed, 0);
            EXPECT_EQ(rejected, out);
            if (speed == 1.0) EXPECT_EQ(rejected, 0) << effect.dump();
            else EXPECT_GT(rejected, 0) << effect.dump();
        }
    }
}

TEST(WhatACheckDetects, ANonCredibleNoiseByItsDeviationKeepsBeingRejectedByARate) {
    // Unlike a bias, whose distance to the true value is constant, a non-credible noise jumps from one side of the true
    // value to the other: a check with a rate keeps rejecting values long after the first jump
    for (const char* action : {"flag", "hold_last"}) {
        auto falsifier = make({{"type", "noise"}, {"stddev", 0.5}, {"start", 10.0}, {"duration", 150.0}, {"credibility", "non_credible"},
                               {"plausibility", {{"abs_tolerance", 2.0}}}}, 1);
        auto receiver = make(check({{"max_rate", 1.0}}, {{"action", action}}), 2);
        int late = 0;
        for (int i = 0; i < 400; i++) {
            const double t = 0.5 * i;
            auto m = measurement("U", 100.0, t);
            falsifier->apply(m);
            receiver->apply(m);
            late += m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID && t > 30.0 && t < 160.0;
        }
        EXPECT_GT(late, 20) << action;
    }
}

TEST(WhatACheckDetects, ANonCredibleFalsificationByItsDeviationIsRejectedWhereTheRateSeesTheJump) {
    // Property: a check without a rate rejects nothing of it (the deviation cannot be tested without the true value)
    for (uint64_t seed = 1; seed <= 10; seed++) {
        const json falsifier = withWindow({{"type", "noise"}, {"stddev", 0.1}, {"credibility", "non_credible"}, {"plausibility", {{"abs_tolerance", 3.0}}}});
        const Verdicts v = falsifyThenCheck(falsifier, check({{"min", 0.0}, {"max", 200.0}}), seed, 1.0);
        EXPECT_GT(v.changed, 0);
        EXPECT_EQ(v.rejected, 0) << seed;
    }
}

TEST(WhatACheckDetects, ANonCredibleJumpThenTheValuesThatFollowWithFlagAndHoldLast) {
    // Example: the true value is 100; from t = 10 a bias made non-credible for a tolerance of 2 delivers 104 (twice
    // the tolerance). A check with a rate of 1 per second rejects the jump; the reference stays 100 at t = 9.5, so
    // the values that follow are rejected until 4 / 1 = 4 s have passed since it (t = 13.5), and accepted from then
    // on. When the window closes at t = 20 the true value jumps back by 4 and is rejected in the same way until t = 23.5.
    for (const char* action : {"flag", "hold_last"}) {
        auto falsifier = make({{"type", "bias"}, {"value", 0.5}, {"start", 10.0}, {"duration", 10.0}, {"credibility", "non_credible"},
                               {"plausibility", {{"abs_tolerance", 2.0}}}});
        auto receiver = make(check({{"max_rate", 1.0}}, {{"action", action}}));
        std::vector<double> rejected_at, held;
        for (int i = 0; i < 60; i++) {
            const double t = 0.5 * i;
            auto m = measurement("U", 100.0, t);
            falsifier->apply(m);
            receiver->apply(m);
            if (m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID) {
                rejected_at.push_back(t);
                held.push_back(m.value.to_double());
            }
        }
        const std::vector<double> expected = {10.0, 10.5, 11.0, 11.5, 12.0, 12.5, 13.0, 20.0, 20.5, 21.0, 21.5, 22.0, 22.5, 23.0};
        EXPECT_EQ(rejected_at, expected) << action;
        // flag: the value as it came; hold_last: the last accepted value (100 before t = 13.5, 104 after)
        for (size_t k = 0; k < held.size(); k++) {
            const double came = rejected_at[k] < 20.0 ? 104.0 : 100.0;
            const double last_accepted = rejected_at[k] < 20.0 ? 100.0 : 104.0;
            EXPECT_EQ(held[k], std::string(action) == "flag" ? came : last_accepted) << action << " at " << rejected_at[k];
        }
    }
}

TEST(WhatACheckDetects, TheCriterionThatRejectsEachEffectThatFailsByNature) {
    // out_of_range: range; invalid_state: range; quality "invalid": quality; a value that is not a number: finite
    auto receiver = make(check({{"min", 0.0}, {"max", 2.0}}, {{"kinds", {"analogue", "status"}}}));
    auto out_of_range = make({{"type", "out_of_range"}, {"plausibility", {{"min", 0.0}, {"max", 2.0}}}});
    auto invalid_state = make({{"type", "invalid_state"}, {"plausibility", {{"min", 0.0}, {"max", 2.0}}}});
    auto bad_quality = make({{"type", "quality"}, {"validity", "invalid"}});
    const auto through = [&](CorruptionFunction& falsifier, MeasurementReceived m) {
        falsifier.apply(m);
        receiver->apply(m);
    };
    json before = receiver->state(0.0);
    through(*out_of_range, measurement("U", 1.0, 0.0));
    EXPECT_EQ(rejectedBy(receiver->state(0.0), "range"), 1);
    through(*invalid_state, measurement("BREAKER", Value(1), 0.0, tagged(TS)));
    EXPECT_EQ(rejectedBy(receiver->state(0.0), "range"), 2);
    through(*bad_quality, measurement("U", 1.0, 0.0));
    EXPECT_EQ(rejectedBy(receiver->state(0.0), "quality"), 1);
    auto nan = measurement("U", kNaN, 0.0);
    receiver->apply(nan);
    EXPECT_EQ(rejectedBy(receiver->state(0.0), "finite"), 1);
    EXPECT_EQ(count(receiver->state(0.0), "rejected"), 4);
    EXPECT_EQ(count(before, "rejected"), 0);
}

TEST(WhatACheckDetects, ACredibleWrongStateOrFrozenStateIsNeverRejected) {
    // A wrong but valid state passes: a state is judged on its range and validity only
    auto receiver = make(check({{"min", 1.0}, {"max", 2.0}}, {{"kinds", {"status"}}}));
    auto wrong = make({{"type", "wrong_state"}, {"plausibility", {{"min", 1}, {"max", 2}}}});
    for (int i = 0; i < 20; i++) {
        auto m = measurement("BREAKER", Value(1 + i % 2), i, tagged(TS));
        wrong->apply(m);
        receiver->apply(m);
    }
    EXPECT_EQ(count(receiver->state(30.0), "judged"), 20);
    EXPECT_EQ(count(receiver->state(30.0), "rejected"), 0);
    auto frozen = make({{"type", "frozen"}, {"kinds", {"status"}}});
    for (int i = 0; i < 20; i++) {
        auto m = measurement("BREAKER", Value(1 + i % 2), i, tagged(TS));
        frozen->apply(m);
        receiver->apply(m);
    }
    EXPECT_EQ(count(receiver->state(30.0), "judged"), 40);
    EXPECT_EQ(count(receiver->state(30.0), "rejected"), 0);
    EXPECT_GT(count(frozen->state(30.0), "corrupted"), 0);
}

// --- On the elements of a network ---------------------------------------------------------------------------------------

namespace {

void nothing() {}

// RTU_1 and RTU_2 send to SCADA through ROUTER; every link delays by 50 ms. The SCADA node judges the voltages.
const json kCheckAtScada = {{"type", "plausibility_check"}, {"kinds", {"analogue"}}, {"signals", {"*_U_value"}},
                            {"plausibility", {{"min", 200.0}, {"max", 250.0}, {"max_rate", 2.0}}}};

const json kNetwork = {
    {"links",
     {{{"from", "RTU_1"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "RTU_2"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "ROUTER"}, {"fromtype", "ROUTER"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
    {"links_characteristics_by_link_type",
     {{{"fromtype", "FIELD"}, {"totype", "ROUTER"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.05}}}},
      {{"fromtype", "ROUTER"}, {"totype", "SCADA"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.05}}}}}},
    {"nodes_characteristics", {{{"node", "SCADA"}, {"corruption_functions", {kCheckAtScada}}}}},
};

class CheckOnElements : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_check_" + std::to_string(getpid()) + "_" + test->name());
            std::filesystem::create_directories(dir_);
            spdlog::set_level(spdlog::level::warn);
            std::ofstream(dir_ / "cyber_config.json") << kNetwork.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        }

        void TearDown() override {
            graph_.reset();
            std::filesystem::remove_all(dir_);
        }

        void start(double t) { Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_check_test"); }

        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        // A message sent now by 'rtu', as the information flow model carries it: every node and link of its path
        MeasurementReceived send(const std::string& rtu, const std::string& id, double value) {
            const auto path = graph_->getPath(rtu, "SCADA");
            MeasurementReceived m(MeasurementSent(id, Value(value), now(), "SCADA", path, rtu, tagged(TM)), now());
            for (size_t i = 0; i < path.size(); i++) {
                EXPECT_FALSE(graph_->getNode(path[i]).apply(m));
                if (i + 1 < path.size()) {
                    EXPECT_FALSE(graph_->getLink(path[i], path[i + 1]).apply(m));
                }
            }
            return m;
        }

        bool rejected(const MeasurementReceived& m) { return m.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID; }

        CommunicationNode& scada() { return graph_->getNode(graph_->getPath("RTU_1", "SCADA").back()); }

        json checkState() { return graph_->getNodeState("SCADA").at("corruption_functions").at(0); }

        void command(const std::string& from, const std::string& to, const json& characteristics) {
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Execute);
        }

        void nodeCommand(const std::string& node, const json& characteristics) {
            graph_->addCharacteristicsToNode(node, characteristics, Mode::Validate);
            graph_->addCharacteristicsToNode(node, characteristics, Mode::Execute);
        }

        std::string dump() {
            std::ostringstream os(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(os);
                ar(*graph_);
            }
            return os.str();
        }

        void restore(const std::string& data, double t) {
            start(t);
            graph_ = std::make_unique<NetworkGraph>();
            std::istringstream is(data, std::ios::binary);
            ser20::BinaryInputArchive ar(is);
            ar(*graph_);
        }

        std::filesystem::path dir_;
        std::unique_ptr<NetworkGraph> graph_;
};

}  // namespace

TEST_F(CheckOnElements, TheStateOfTheElementShowsTheCheckWithItsDescriptionAndCounters) {
    at(1.0);
    send("RTU_1", "B1_U_value", 225.0);
    send("RTU_1", "L1_P_value", 1000.0);  // not selected
    const json s = checkState();
    EXPECT_EQ(s.at("type"), "plausibility_check");
    EXPECT_EQ(s.at("description"), kCheckAtScada);
    EXPECT_EQ(count(s, "judged"), 1);
    EXPECT_EQ(count(s, "accepted"), 1);
    EXPECT_EQ(count(s, "signals"), 1);
    EXPECT_EQ(scada().getCorruptionFunctionConfigs(), json::array({kCheckAtScada}));
}

TEST_F(CheckOnElements, ANonCredibleFalsificationIsRejectedAtTheScadaAndACredibleOneIsNot) {
    // A credible drift of the voltage of RTU_1, a non-credible bias of that of RTU_2, from t = 10, on their links
    command("RTU_1", "ROUTER", {{"corruption_functions", {{{"type", "drift"}, {"rate", 0.5}, {"cap", 15.0}, {"signals", {"B1_U_value"}}, {"start", 10.0},
                                                          {"credibility", "credible"}, {"plausibility", {{"min", 200.0}, {"max", 250.0}, {"max_rate", 2.0}}}}}}});
    command("RTU_2", "ROUTER", {{"corruption_functions", {{{"type", "bias"}, {"value", 1.0}, {"signals", {"B2_U_value"}}, {"start", 10.0},
                                                          {"credibility", "non_credible"}, {"plausibility", {{"min", 200.0}, {"max", 250.0}}}}}}});
    int rejected_1 = 0, rejected_2 = 0, changed_1 = 0;
    for (int i = 1; i <= 60; i++) {
        at(0.5 * i);
        const auto m1 = send("RTU_1", "B1_U_value", 225.0 + std::sin(0.1 * i));
        const auto m2 = send("RTU_2", "B2_U_value", 226.0);
        rejected_1 += rejected(m1);
        rejected_2 += rejected(m2);
        changed_1 += m1.value.to_double() != 225.0 + std::sin(0.1 * i);
        EXPECT_EQ(rejected(m2), now() >= 10.0) << now();
    }
    EXPECT_GT(changed_1, 30);
    EXPECT_EQ(rejected_1, 0);
    EXPECT_EQ(rejected_2, 41);  // t = 10 to 30
    EXPECT_EQ(rejectedBy(checkState(), "range"), 41);
}

TEST_F(CheckOnElements, ACheckRunsBeforeTheContingenciesLaidOverItsOwnElement) {
    // An integrity contingency on the SCADA node is applied after the configured check: the check does not see it
    at(1.0);
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "pattern"}, {"pattern", "falsified_values"}, {"bias", 100.0}, {"signals", {"B1_U_value"}}}}}});
    EXPECT_EQ(scada().corruptionFunctionsApplied(), 2u);
    const auto m = send("RTU_1", "B1_U_value", 225.0);
    EXPECT_EQ(m.value.to_double(), 325.0);  // out of the range of the check, which judged 225
    EXPECT_FALSE(rejected(m));
    EXPECT_EQ(count(checkState(), "accepted"), 1);
    // The same contingency on the link before the node is seen by it
    command("RTU_1", "ROUTER", {{"corruption_functions", {{{"type", "pattern"}, {"pattern", "falsified_values"}, {"bias", 100.0}, {"signals", {"B2_U_value"}}}}}});
    EXPECT_TRUE(rejected(send("RTU_1", "B2_U_value", 225.0)));
}

TEST_F(CheckOnElements, ANewListReplacesTheCheckAndStartsAfresh) {
    at(1.0);
    send("RTU_1", "B1_U_value", 225.0);
    at(2.0);
    send("RTU_1", "B1_U_value", 300.0);
    EXPECT_EQ(count(checkState(), "rejected"), 1);
    // A list of contingencies only leaves the configured check with its counters and references
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "pattern"}, {"pattern", "falsified_values"}, {"bias", 0.0}, {"signals", {"X"}}}}}});
    EXPECT_EQ(count(checkState(), "rejected"), 1);
    at(3.0);
    EXPECT_TRUE(rejected(send("RTU_1", "B1_U_value", 240.0)));  // 15 in 2 s from 225 at 1
    // The same check sent again replaces it: counters at zero, no reference
    nodeCommand("SCADA", {{"corruption_functions", {kCheckAtScada}}});
    EXPECT_EQ(count(checkState(), "judged"), 0);
    EXPECT_EQ(count(checkState(), "signals"), 0);
    at(4.0);
    EXPECT_FALSE(rejected(send("RTU_1", "B1_U_value", 240.0)));  // the first value of the signal for this check
    // An empty list removes it
    nodeCommand("SCADA", {{"corruption_functions", json::array()}});
    EXPECT_FALSE(graph_->getNodeState("SCADA").contains("corruption_functions"));
}

TEST_F(CheckOnElements, ADumpOfTheNetworkKeepsTheCheck) {
    const auto drive = [this](double from, double to, std::vector<double>& out) {
        for (double t = from; t < to; t += 0.5) {
            at(t);
            const auto m = send("RTU_1", "B1_U_value", 225.0 + (static_cast<int>(t) % 7 == 0 ? 10.0 : 0.0) + std::sin(t));
            out.push_back(m.value.to_double());
            out.push_back(rejected(m));
        }
    };
    std::vector<double> straight;
    drive(1.0, 30.0, straight);
    const json final_state = checkState();
    EXPECT_GT(count(final_state, "rejected"), 0);

    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    std::vector<double> resumed;
    drive(1.0, 15.0, resumed);
    const std::string data = dump();
    restore(data, 15.0);
    drive(15.0, 30.0, resumed);
    EXPECT_EQ(resumed, straight);
    EXPECT_EQ(checkState(), final_state);
}

TEST_F(CheckOnElements, TheCommandIsCheckedWhenItIsReceived) {
    try {
        graph_->addCharacteristicsToNode("SCADA", {{"corruption_functions", {check({{"abs_tolerance", 1.0}})}}}, Mode::Validate);
        FAIL() << "accepted";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("need the true value"), std::string::npos) << e.what();
    }
    EXPECT_EQ(scada().getCorruptionFunctionConfigs(), json::array({kCheckAtScada}));
}

// --- The example of the documentation -------------------------------------------------------------------------------------

TEST_F(CheckOnElements, TheIntegrityExampleRejectsTheNonCredibleGainAndAcceptsTheCredibleDrift) {
    // The 4-bus example, its integrity scenario applied in order at the times of its commands; every substation sends
    // the voltage of its busbar every second, near 225 kV, as a real number without TASE.2 data
    std::ifstream file(std::string(IFM_EXAMPLES_DIR) + "/scenarios_integrity.json");
    ASSERT_TRUE(file.good());
    const json scenario = json::parse(file);
    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(std::filesystem::path(IFM_EXAMPLES_DIR) / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    size_t next = 0;
    std::map<std::string, int> rejected_between_100_and_130, rejected_elsewhere;
    std::map<std::string, double> largest_change;
    int64_t last_rejected = 0;
    for (int second = 0; second <= 300; second++) {
        while (next < scenario.size() && scenario[next].at("t_start").get<double>() <= second) {
            at(scenario[next].at("t_start").get<double>());
            const json& c = scenario[next];
            json characteristics = {{"corruption_functions", c.at("corruption_functions")}};
            for (const auto& link : c.at("links")) command(link.at("from"), link.at("to"), characteristics);
            for (const auto& node : c.value("nodes", json::array())) nodeCommand(node, characteristics);
            next++;
        }
        at(second + 0.25);
        for (int k = 1; k <= 4; k++) {
            const std::string id = "NETWORK_B" + std::to_string(k) + "_U_value";
            const std::string rtu = "substation_" + std::to_string(k);
            const double truth = 225.0 + 0.2 * k;
            const auto path = graph_->getPath(rtu, "SCADA");
            MeasurementReceived m(MeasurementSent(id, Value(truth), now(), "SCADA", path, rtu, std::nullopt), now());
            for (size_t i = 0; i < path.size(); i++) {
                ASSERT_FALSE(graph_->getNode(path[i]).apply(m));
                if (i + 1 < path.size()) {
                    ASSERT_FALSE(graph_->getLink(path[i], path[i + 1]).apply(m));
                }
            }
            largest_change[id] = std::max(largest_change[id], std::fabs(m.value.to_double() - truth));
            const json state = graph_->getNodeState("SCADA").at("corruption_functions").at(0);
            const int64_t rejected_now = count(state, "rejected");
            if (rejected_now > last_rejected) {
                if (second >= 100 && second < 130) rejected_between_100_and_130[id]++;
                else rejected_elsewhere[id]++;
            }
            last_rejected = rejected_now;
        }
    }
    EXPECT_EQ(next, scenario.size());
    // The drift of bus 1 (credible, up to 3 %) changed the values and none was rejected
    EXPECT_GT(largest_change["NETWORK_B1_U_value"], 5.0);
    EXPECT_EQ(rejected_elsewhere["NETWORK_B1_U_value"], 0);
    // The gain of bus 2 (non-credible, 6 %) is rejected on every message of its window, by the range
    EXPECT_GT(largest_change["NETWORK_B2_U_value"], 13.0);
    EXPECT_EQ(rejected_between_100_and_130["NETWORK_B2_U_value"], 30);
    // Nothing else is rejected: the frozen voltage of bus 3 and the true values pass
    int others = 0;
    for (const auto& [id, n] : rejected_elsewhere) others += n;
    for (const auto& [id, n] : rejected_between_100_and_130) others += id == "NETWORK_B2_U_value" ? 0 : n;
    EXPECT_EQ(others, 0);
    const json state = graph_->getNodeState("SCADA").at("corruption_functions").at(0);
    EXPECT_EQ(rejectedBy(state, "range"), 30);
    EXPECT_EQ(count(state, "judged"), 4 * 301);
    EXPECT_EQ(count(state, "not_flagged"), 0);  // "count": nothing to flag
}
