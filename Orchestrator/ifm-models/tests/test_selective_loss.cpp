/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the drop functions that decide from the message (DropFunction::applyTo), of the element that calls them,
// of the functions that wrap others (WindowedDrop, CombinedDrop), and of the selective loss: the drop function
// "selective" and the pattern "selective_loss". The registry and the models are linked in, and the core library for
// the elements.

#include "CommunicationLinks.h"
#include "ContingencyPatterns.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "SelectiveDrop.h"
#include "StochasticDropFunctions.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <toml++/toml.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

/** A drop function that counts its calls. With 'by_message' it decides from the message: it loses the controls. */
class Probe : public DropFunction {
    public:
        explicit Probe(bool by_message, bool loses = false) : loses_(loses) { decides_from_message_ = by_message; }

        bool apply(double time_received) override {
            (void) time_received;
            by_time++;
            return loses_;
        }

        bool applyTo(const InformationReceived& info, bool is_control) override {
            by_message++;
            last_id = info.id;
            return is_control;
        }

        bool makesUnavailable() override { return false; }

        int by_time = 0;
        int by_message = 0;
        std::string last_id;

    private:
        bool loses_ = false;
};

/** A drop function that decides from the time only and does not override applyTo. */
class LosesAfter : public DropFunction {
    public:
        explicit LosesAfter(double t) : t_(t) {}
        bool apply(double time_received) override { return time_received >= t_; }
        bool makesUnavailable() override { return false; }

    private:
        double t_;
};

/** A link of the core given a drop function directly. */
struct TestLink : public CommunicationLink {
    explicit TestLink(std::shared_ptr<DropFunction> function) : CommunicationLink("SUBSTATION_1", "SCADA", "test") { drop_function_ = std::move(function); }
};

tase2::Tase2Extension extension(tase2::SignalisationType type) {
    return tase2::Tase2Extension("id", type, tase2::getDefaultCause(type), tase2::QUALITY_VALIDITY_GOOD, false);
}

MeasurementReceived measurement(const std::string& id, double t = 0.0, const std::string& topic = "substation_1",
                                tase2::SignalisationType type = tase2::SignalisationType::TM) {
    const Value value = type == tase2::SignalisationType::TS ? Value(true) : Value(1.0);
    return MeasurementReceived(MeasurementSent(id, value, t, "SCADA", {}, topic, extension(type)), t);
}

ControlReceived control(const std::string& id, double t = 0.0, const std::string& topic = "SCADA") {
    return ControlReceived(ControlSent(id, Value(true), t, "SUBSTATION_1", {}, topic, std::nullopt), t);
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

std::shared_ptr<DropFunction> makeDrop(const json& config, double now = 0.0, std::shared_ptr<DropFunction> replaced = nullptr, uint64_t seed = 42) {
    return DropFunctionRegistry::get().create(config, FunctionContext{seed, now, std::move(replaced)});
}

}  // namespace

// --- The element and the interface of a drop function -------------------------------------------------------------------

TEST(DropFromMessage, AnElementCallsAnOrdinaryFunctionOnceByTheTimeAlone) {
    auto probe = std::make_shared<Probe>(false);
    TestLink link(probe);
    auto m = measurement("U", 1.0);
    auto c = control("BREAKER", 2.0);
    EXPECT_FALSE(link.apply(m));
    EXPECT_FALSE(link.apply(c));
    EXPECT_EQ(probe->by_time, 2);
    EXPECT_EQ(probe->by_message, 0);
    EXPECT_FALSE(probe->decidesFromMessage());
}

TEST(DropFromMessage, AnElementGivesTheMessageAndItsKindToAFunctionThatDecidesFromIt) {
    auto probe = std::make_shared<Probe>(true);
    TestLink link(probe);
    auto m = measurement("U", 1.0);
    auto c = control("BREAKER", 2.0);
    EXPECT_FALSE(link.apply(m));  // a measurement passes
    EXPECT_EQ(probe->last_id, "U");
    EXPECT_TRUE(link.apply(c));   // a control is lost
    EXPECT_EQ(probe->last_id, "BREAKER");
    EXPECT_EQ(probe->by_message, 2);
    EXPECT_EQ(probe->by_time, 0);
    EXPECT_TRUE(probe->decidesFromMessage());
}

TEST(DropFromMessage, ByDefaultTheMessageGivesItsTime) {
    LosesAfter f(5.0);
    EXPECT_FALSE(f.decidesFromMessage());
    EXPECT_FALSE(f.applyTo(measurement("U", 4.0), false));
    EXPECT_TRUE(f.applyTo(measurement("U", 5.0), false));
    EXPECT_FALSE(f.drops(measurement("U", 4.0), false));
    EXPECT_TRUE(f.drops(control("B", 6.0), true));
}

TEST(DropFromMessage, AWindowOverOrdinaryFunctionsCallsThemByTheTime) {
    auto base = std::make_shared<Probe>(false);
    auto overlay = std::make_shared<Probe>(false);
    WindowedDrop windowed(base, overlay, 10.0, 20.0, "packet_loss", 0.0);
    EXPECT_FALSE(windowed.decidesFromMessage());
    windowed.drops(measurement("U", 5.0), false);
    windowed.drops(measurement("U", 15.0), false);
    EXPECT_EQ(base->by_time, 2);
    EXPECT_EQ(overlay->by_time, 1);  // in the window only
    EXPECT_EQ(base->by_message + overlay->by_message, 0);
}

TEST(DropFromMessage, AWindowGivesTheMessageToWhatDecidesFromItAndTheTimeToTheRest) {
    auto base = std::make_shared<Probe>(false);
    auto overlay = std::make_shared<Probe>(true);
    auto windowed = std::make_shared<WindowedDrop>(base, overlay, 10.0, 20.0, "selective_loss", 0.0);
    EXPECT_TRUE(windowed->decidesFromMessage());
    TestLink link(windowed);
    auto before_window = control("B", 5.0);
    auto in_window = control("B", 15.0);
    auto measured = measurement("U", 16.0);
    EXPECT_FALSE(link.apply(before_window));  // the overlay acts in its window only
    EXPECT_TRUE(link.apply(in_window));
    EXPECT_FALSE(link.apply(measured));
    EXPECT_EQ(base->by_time, 3);
    EXPECT_EQ(base->by_message, 0);
    EXPECT_EQ(overlay->by_message, 2);
    EXPECT_EQ(overlay->by_time, 0);

    // The same with the function that decides from the message as the base
    auto base2 = std::make_shared<Probe>(true);
    auto overlay2 = std::make_shared<Probe>(false, true);
    WindowedDrop windowed2(base2, overlay2, 10.0, 20.0, "failure", 0.0);
    EXPECT_TRUE(windowed2.decidesFromMessage());
    EXPECT_TRUE(windowed2.drops(control("B", 5.0), true));
    EXPECT_FALSE(windowed2.drops(measurement("U", 5.0), false));
    EXPECT_TRUE(windowed2.drops(measurement("U", 15.0), false));  // the overlay loses everything in its window
    EXPECT_EQ(base2->by_message, 3);
    EXPECT_EQ(overlay2->by_time, 1);

    // Without a base
    auto overlay3 = std::make_shared<Probe>(true);
    WindowedDrop alone(nullptr, overlay3, 0.0, 20.0, "selective_loss", 0.0);
    EXPECT_TRUE(alone.decidesFromMessage());
    EXPECT_TRUE(alone.drops(control("B", 1.0), true));
    EXPECT_FALSE(alone.drops(control("B", 21.0), true));
    EXPECT_EQ(overlay3->by_message, 1);
}

TEST(DropFromMessage, ACombinationGivesEachFunctionTheCallItTakes) {
    auto ordinary = std::make_shared<Probe>(false);
    auto selective = std::make_shared<Probe>(true);
    CombinedDrop combined({ordinary, selective});
    EXPECT_TRUE(combined.decidesFromMessage());
    EXPECT_TRUE(combined.drops(control("B", 1.0), true));
    EXPECT_FALSE(combined.drops(measurement("U", 2.0), false));
    EXPECT_EQ(ordinary->by_time, 2);
    EXPECT_EQ(ordinary->by_message, 0);
    EXPECT_EQ(selective->by_message, 2);
    EXPECT_EQ(selective->by_time, 0);

    auto a = std::make_shared<Probe>(false), b = std::make_shared<Probe>(false);
    CombinedDrop plain({a, b});
    EXPECT_FALSE(plain.decidesFromMessage());
    plain.drops(control("B", 1.0), true);
    EXPECT_EQ(a->by_time + b->by_time, 2);
}

TEST(DropFromMessage, AWindowOverACombinationReachesTheFunctionInside) {
    auto ordinary = std::make_shared<Probe>(false);
    auto selective = std::make_shared<Probe>(true);
    auto combined = std::make_shared<CombinedDrop>(std::vector<std::shared_ptr<DropFunction>>{ordinary, selective});
    auto overlay = std::make_shared<Probe>(false);
    WindowedDrop windowed(combined, overlay, 0.0, 10.0, "packet_loss", 0.0);
    EXPECT_TRUE(windowed.decidesFromMessage());
    EXPECT_TRUE(windowed.drops(control("B", 1.0), true));
    EXPECT_EQ(selective->by_message, 1);
    EXPECT_EQ(ordinary->by_time, 1);
    EXPECT_EQ(overlay->by_time, 1);
}

TEST(DropFromMessage, EveryWrappedFunctionIsCalledWhenAnotherHasLostTheMessage) {
    // Each function draws from its own stream: skipping one because another lost the message would move its draws
    auto loses_all = std::make_shared<Probe>(false, true);
    auto selective = std::make_shared<Probe>(true);
    CombinedDrop combined({loses_all, selective});
    EXPECT_TRUE(combined.drops(measurement("U", 1.0), false));
    EXPECT_EQ(selective->by_message, 1);

    auto loses_controls = std::make_shared<Probe>(true);
    auto ordinary = std::make_shared<Probe>(false);
    CombinedDrop combined2({loses_controls, ordinary});
    EXPECT_TRUE(combined2.drops(control("B", 1.0), true));
    EXPECT_EQ(ordinary->by_time, 1);

    auto base = std::make_shared<Probe>(false, true);
    auto overlay = std::make_shared<Probe>(true);
    WindowedDrop windowed(base, overlay, 0.0, 10.0, "selective_loss", 0.0);
    EXPECT_TRUE(windowed.drops(measurement("U", 1.0), false));
    EXPECT_EQ(overlay->by_message, 1);

    auto base2 = std::make_shared<Probe>(true);
    auto overlay2 = std::make_shared<Probe>(false, true);
    WindowedDrop windowed2(base2, overlay2, 0.0, 10.0, "packet_loss", 0.0);
    EXPECT_TRUE(windowed2.drops(control("B", 1.0), true));
    EXPECT_EQ(overlay2->by_time, 1);
    EXPECT_EQ(base2->by_message, 1);
}

TEST(DropFromMessage, OrdinaryWrappersKeepTheirFlagThroughADump) {
    auto combined = makeDrop({{"type", "combined"}, {"functions", {{{"type", "random"}, {"value", 0.1}}, {{"type", "fixed"}, {"value", false}}}}});
    auto windowed = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.2}, {"duration", 10}}, 0.0, combined);
    ASSERT_FALSE(windowed->decidesFromMessage());
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(windowed));
    EXPECT_FALSE(restored->decidesFromMessage());
    for (int i = 0; i < 1000; i++) {
        const double t = i * 0.01;
        ASSERT_EQ(windowed->drops(measurement("U", t), false), restored->drops(measurement("U", t), false)) << "at " << t;
    }
}

// --- The drop function "selective" ---------------------------------------------------------------------------------------

namespace {

json selective(json parameters) {
    json f = {{"type", "selective"}};
    f.update(parameters);
    return f;
}

/** Whether the function loses a measurement of 'topic' and 'id' (an analogue one unless 'type' says otherwise). */
bool loses(DropFunction& f, const std::string& topic, const std::string& id, tase2::SignalisationType type = tase2::SignalisationType::TM, double t = 1.0) {
    return f.drops(measurement(id, t, topic, type), false);
}

bool losesControl(DropFunction& f, const std::string& topic, const std::string& id, double t = 1.0) {
    return f.drops(control(id, t, topic), true);
}

/** Whether the function loses a command as the HMI or a scenario sends it: its topic is "HMI", whatever its destination. */
bool losesCommandTo(DropFunction& f, const std::string& destination, const std::string& id = "C", double t = 1.0) {
    return f.drops(ControlReceived(ControlSent(id, Value(true), t, destination, {}, "HMI", std::nullopt), t), true);
}

std::string refusal(const json& config) {
    try {
        makeDrop(config);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST(Selective, IsRegisteredAndDecidesFromTheMessage) {
    auto f = makeDrop(selective({{"kinds", {"control"}}}));
    ASSERT_NE(std::dynamic_pointer_cast<SelectiveDrop>(f), nullptr);
    EXPECT_TRUE(f->decidesFromMessage());
    EXPECT_FALSE(f->makesUnavailable());
    EXPECT_FALSE(f->apply(1.0));  // without the message nothing is selected
}

TEST(Selective, ByTopics) {
    auto f = makeDrop(selective({{"topics", {"substation_1", "PL*"}}}));
    EXPECT_TRUE(loses(*f, "substation_1", "A"));
    EXPECT_TRUE(loses(*f, "PL7", "A"));
    EXPECT_TRUE(loses(*f, "PL", "A"));
    EXPECT_FALSE(loses(*f, "substation_10", "A"));
    EXPECT_FALSE(loses(*f, "XPL7", "A"));
    EXPECT_TRUE(losesControl(*f, "PL2", "B"));  // every kind by default
    EXPECT_TRUE(loses(*f, "PL2", "S", tase2::SignalisationType::TS));
}

TEST(Selective, ByDestinationsItLosesTheCommandsSentToSomeSubstations) {
    auto f = makeDrop(selective({{"kinds", {"control"}}, {"destinations", {"substation_1", "PL*"}}}));
    EXPECT_TRUE(losesCommandTo(*f, "substation_1"));
    EXPECT_TRUE(losesCommandTo(*f, "PL7"));
    EXPECT_FALSE(losesCommandTo(*f, "substation_10"));
    EXPECT_FALSE(loses(*f, "substation_1", "A"));  // a measurement of that substation: not a control, and sent to SCADA
    // The topic of a command is its sender: 'topics' cannot tell the substations apart
    auto by_topic = makeDrop(selective({{"kinds", {"control"}}, {"topics", {"substation_1"}}}));
    EXPECT_FALSE(losesCommandTo(*by_topic, "substation_1"));
    // Without 'kinds' the measurements sent to a destination are selected as well
    auto to_scada = makeDrop(selective({{"destinations", {"SCADA"}}}));
    EXPECT_TRUE(loses(*to_scada, "substation_1", "A"));
    EXPECT_FALSE(losesCommandTo(*to_scada, "substation_1"));
}

TEST(Selective, AShareOfTheDestinationsLosesTheCommandsOfThatShareOfTheSubstations) {
    constexpr int kSubstations = 4000;
    constexpr double kShare = 0.3;
    auto f = makeDrop(selective({{"kinds", {"control"}}, {"share", kShare}, {"per", "destination"}}));
    int lost = 0;
    for (int k = 0; k < kSubstations; k++) {
        const std::string substation = "substation_" + std::to_string(k);
        const bool first = losesCommandTo(*f, substation);
        for (int m = 0; m < 3; m++) ASSERT_EQ(losesCommandTo(*f, substation, "C" + std::to_string(m), 10.0 * m), first) << substation;
        lost += first ? 1 : 0;
    }
    const double sigma = std::sqrt(kShare * (1 - kShare) / kSubstations);
    EXPECT_NEAR(static_cast<double>(lost) / kSubstations, kShare, 4 * sigma);
    // Per topic, the commands have one topic: all or none
    auto per_topic = makeDrop(selective({{"kinds", {"control"}}, {"share", kShare}}));
    const bool all = losesCommandTo(*per_topic, "substation_0");
    for (int k = 1; k < 50; k++) ASSERT_EQ(losesCommandTo(*per_topic, "substation_" + std::to_string(k)), all);
}

TEST(Selective, BySignalsShortAndLongLists) {
    auto f = makeDrop(selective({{"signals", {"*_U_value", "BREAKER_1"}}}));
    EXPECT_TRUE(loses(*f, "any", "SUB1_U_value"));
    EXPECT_TRUE(loses(*f, "any", "BREAKER_1"));
    EXPECT_FALSE(loses(*f, "any", "SUB1_P_value"));
    EXPECT_FALSE(loses(*f, "any", "BREAKER_10"));

    // More than eight plain identifiers are looked up by hash
    json list = json::array();
    for (int k = 0; k < 20; k++) list.push_back("SIG_" + std::to_string(k));
    list.push_back("*_Q_value");
    auto g = makeDrop(selective({{"signals", list}}));
    for (int k = 0; k < 20; k++) EXPECT_TRUE(loses(*g, "any", "SIG_" + std::to_string(k))) << k;
    EXPECT_FALSE(loses(*g, "any", "SIG_20"));
    EXPECT_FALSE(loses(*g, "any", "SIG_1X"));
    EXPECT_TRUE(loses(*g, "any", "X_Q_value"));
}

TEST(Selective, ByKinds) {
    auto commands = makeDrop(selective({{"kinds", {"control"}}}));
    EXPECT_TRUE(losesControl(*commands, "SCADA", "BREAKER"));
    EXPECT_FALSE(loses(*commands, "s", "U"));
    EXPECT_FALSE(loses(*commands, "s", "S", tase2::SignalisationType::TS));

    auto states = makeDrop(selective({{"kinds", {"status"}}}));
    EXPECT_TRUE(loses(*states, "s", "S", tase2::SignalisationType::TS));
    EXPECT_FALSE(loses(*states, "s", "U"));
    EXPECT_FALSE(losesControl(*states, "SCADA", "BREAKER"));
    // A measurement without TASE.2 data: a boolean is a status, a real number an analogue
    MeasurementReceived plain_bool(MeasurementSent("S", Value(true), 1.0, "SCADA", {}, "s", std::nullopt), 1.0);
    MeasurementReceived plain_real(MeasurementSent("U", Value(2.0), 1.0, "SCADA", {}, "s", std::nullopt), 1.0);
    EXPECT_TRUE(states->drops(plain_bool, false));
    EXPECT_FALSE(states->drops(plain_real, false));

    auto measurements = makeDrop(selective({{"kinds", {"analogue", "status"}}}));
    EXPECT_TRUE(loses(*measurements, "s", "U"));
    EXPECT_TRUE(loses(*measurements, "s", "S", tase2::SignalisationType::TS));
    EXPECT_FALSE(losesControl(*measurements, "SCADA", "BREAKER"));
}

TEST(Selective, AMessageMustPassEverySelectorGiven) {
    auto f = makeDrop(selective({{"topics", {"substation_1"}}, {"signals", {"*_U_value"}}, {"kinds", {"analogue"}}}));
    EXPECT_TRUE(loses(*f, "substation_1", "A_U_value"));
    EXPECT_FALSE(loses(*f, "substation_2", "A_U_value"));                                    // topic
    EXPECT_FALSE(loses(*f, "substation_1", "A_P_value"));                                    // signal
    EXPECT_FALSE(loses(*f, "substation_1", "A_U_value", tase2::SignalisationType::TS));      // kind
    EXPECT_FALSE(losesControl(*f, "substation_1", "A_U_value"));                             // kind
}

TEST(Selective, TheGeneralInterrogationIsNeverSelected) {
    for (const json& config : {selective({{"topics", {"*"}}}), selective({{"kinds", {"analogue", "status", "control"}}}), selective({{"destinations", {"*"}}, {"share", 1.0}})}) {
        auto f = makeDrop(config);
        EXPECT_FALSE(loses(*f, "substation_1", "CG", tase2::SignalisationType::CG)) << config.dump();
        ControlReceived cg(ControlSent("CG", Value(true), 1.0, "RTU", {}, "SCADA", extension(tase2::SignalisationType::CG)), 1.0);
        EXPECT_FALSE(f->drops(cg, true)) << config.dump();
        EXPECT_EQ(f->state(1.0).at("selected"), 0) << config.dump();
    }
}

TEST(Selective, AShareOfTheTopicsIsStableOverTheRunAndCloseToTheShare) {
    constexpr int kTopics = 4000;
    constexpr double kShare = 0.3;
    auto f = makeDrop(selective({{"share", kShare}}), 0.0, nullptr, 7);
    int lost_topics = 0;
    for (int k = 0; k < kTopics; k++) {
        const std::string topic = "substation_" + std::to_string(k);
        const bool first = loses(*f, topic, "A_P_value");
        // Every message of the topic, whatever its signal, its kind and its time, gets the same answer
        for (int m = 0; m < 5; m++) {
            ASSERT_EQ(loses(*f, topic, "S" + std::to_string(m), tase2::SignalisationType::TS, 10.0 * m), first) << topic;
            ASSERT_EQ(losesControl(*f, topic, "C" + std::to_string(m), 3.0 * m), first) << topic;
        }
        lost_topics += first ? 1 : 0;
    }
    const double sigma = std::sqrt(kShare * (1 - kShare) / kTopics);
    EXPECT_NEAR(static_cast<double>(lost_topics) / kTopics, kShare, 4 * sigma);
}

TEST(Selective, AShareOfTheSignalsIsDecidedByTheIdentifier) {
    constexpr int kSignals = 4000;
    constexpr double kShare = 0.6;
    auto f = makeDrop(selective({{"share", kShare}, {"per", "signal"}}), 0.0, nullptr, 9);
    int lost = 0;
    bool topics_differ = false;
    for (int k = 0; k < kSignals; k++) {
        const std::string id = "SIG_" + std::to_string(k);
        const bool first = loses(*f, "substation_1", id);
        ASSERT_EQ(loses(*f, "substation_2", id, tase2::SignalisationType::TM, 50.0), first) << id;  // the topic plays no part
        lost += first ? 1 : 0;
        if (k > 0 && first != loses(*f, "substation_1", "SIG_0")) topics_differ = true;
    }
    EXPECT_TRUE(topics_differ);  // signals of one topic are not all in or all out
    const double sigma = std::sqrt(kShare * (1 - kShare) / kSignals);
    EXPECT_NEAR(static_cast<double>(lost) / kSignals, kShare, 4 * sigma);
}

TEST(Selective, AShareChoosesTheSameSourcesOnEveryElementAndAnotherSelectionSeedChoosesOthers) {
    const auto chosen = [](const json& config, uint64_t seed, double now = 0.0) {
        auto f = makeDrop(config, now, nullptr, seed);
        std::vector<bool> lost;
        for (int k = 0; k < 500; k++) lost.push_back(loses(*f, "substation_" + std::to_string(k), "A"));
        return lost;
    };
    // Two elements of a path, or the two directions of a link, lose the same sources: the share is that of the path
    const json without = selective({{"share", 0.5}});
    EXPECT_EQ(chosen(without, 1), chosen(without, 2));
    EXPECT_EQ(chosen(without, 1), chosen(selective({{"share", 0.5}, {"selection_seed", 0}}), 3));
    const json with_seed = selective({{"share", 0.5}, {"selection_seed", 7}});
    EXPECT_EQ(chosen(with_seed, 1), chosen(with_seed, 2));
    EXPECT_NE(chosen(with_seed, 1), chosen(without, 1));
    EXPECT_NE(chosen(with_seed, 1), chosen(selective({{"share", 0.5}, {"selection_seed", 8}}), 1));
    // A larger share on another element keeps the sources of the smaller one
    const auto small = chosen(selective({{"share", 0.2}}), 1), large = chosen(selective({{"share", 0.6}}), 2);
    for (size_t k = 0; k < small.size(); k++) ASSERT_TRUE(!small[k] || large[k]) << k;
    // As a pattern too, on two elements and at two moments
    const json pattern = {{"type", "pattern"}, {"pattern", "selective_loss"}, {"share", 0.5}, {"duration", 100}};
    EXPECT_EQ(chosen(pattern, 1, 0.0), chosen(pattern, 2, 0.5));
}

TEST(Selective, PerSignalItChoosesTheSignalsAnIntegrityFunctionWithTheSameSeedChooses) {
    auto drop = makeDrop(selective({{"share", 0.5}, {"per", "signal"}, {"selection_seed", 7}}), 0.0, nullptr, 1);
    auto bias = CorruptionFunctionRegistry::get().create({{"type", "bias"}, {"value", 1.0}, {"share", 0.5}, {"selection_seed", 7}}, FunctionContext{2, 0.0});
    for (int k = 0; k < 500; k++) {
        const std::string id = "SIG_" + std::to_string(k);
        auto m = measurement(id, 1.0);
        bias->apply(m);
        EXPECT_EQ(loses(*drop, "topic", id), m.value.to_double() != 1.0) << id;
    }
}

TEST(Selective, ARateBelowOneLosesThatShareOfTheSelectedMessages) {
    constexpr int kMessages = 200000;
    constexpr double kRate = 0.25;
    auto f = makeDrop(selective({{"kinds", {"control"}}, {"rate", kRate}}), 0.0, nullptr, 11);
    int lost = 0;
    for (int i = 0; i < kMessages; i++) lost += losesControl(*f, "SCADA", "B", i * 1e-3) ? 1 : 0;
    const double sigma = std::sqrt(kRate * (1 - kRate) / kMessages);
    EXPECT_NEAR(static_cast<double>(lost) / kMessages, kRate, 4 * sigma);
    EXPECT_EQ(f->state(0.0).at("selected"), kMessages);
    EXPECT_EQ(f->state(0.0).at("lost"), lost);
}

TEST(Selective, AMessageThatIsNotSelectedTakesNoDraw) {
    const json config = selective({{"kinds", {"control"}}, {"rate", 0.5}});
    auto only_controls = makeDrop(config, 0.0, nullptr, 12);
    auto mixed = makeDrop(config, 0.0, nullptr, 12);
    for (int i = 0; i < 2000; i++) {
        for (int m = 0; m < i % 4; m++) EXPECT_FALSE(loses(*mixed, "s", "U", tase2::SignalisationType::TM, i));
        ASSERT_EQ(losesControl(*mixed, "SCADA", "B", i), losesControl(*only_controls, "SCADA", "B", i)) << i;
    }
}

TEST(Selective, TheLossesOfAnotherFunctionOnTheElementDoNotMove) {
    // The element loses a share of everything (random) and, from a selective loss in a combination, the controls
    const json random = {{"type", "random"}, {"value", 0.1}};
    auto alone = makeDrop({{"type", "combined"}, {"functions", {random}}}, 0.0, nullptr, 5);
    auto with_selective = makeDrop({{"type", "combined"}, {"functions", {random, selective({{"kinds", {"control"}}, {"rate", 0.5}})}}}, 0.0, nullptr, 5);
    int lost = 0;
    for (int i = 0; i < 5000; i++) {
        const bool a = loses(*alone, "s", "U", tase2::SignalisationType::TM, i);
        ASSERT_EQ(loses(*with_selective, "s", "U", tase2::SignalisationType::TM, i), a) << i;  // a measurement: the same losses
        const bool c = losesControl(*alone, "SCADA", "B", i);
        const bool d = losesControl(*with_selective, "SCADA", "B", i);
        ASSERT_TRUE(!c || d) << i;  // a control lost by the random loss is lost with the selective one too
        lost += (d && !c) ? 1 : 0;
    }
    EXPECT_GT(lost, 2000);  // and the selective loss loses about half of the others
    EXPECT_LT(lost, 2500);
}

TEST(Selective, StateShowsTheSelectorsAndTheCounters) {
    const json config = selective({{"topics", {"substation_1", "PL*"}}, {"kinds", {"control"}}, {"rate", 0.5}, {"share", 0.9}, {"selection_seed", 3}});
    auto f = makeDrop(config);
    for (int i = 0; i < 100; i++) losesControl(*f, "substation_1", "B", i);
    for (int i = 0; i < 100; i++) loses(*f, "substation_1", "U", tase2::SignalisationType::TM, i);
    const json s = f->state(100.0);
    EXPECT_EQ(s.at("topics"), config.at("topics"));
    EXPECT_EQ(s.at("kinds"), config.at("kinds"));
    EXPECT_EQ(s.at("rate"), 0.5);
    EXPECT_EQ(s.at("share"), 0.9);
    EXPECT_EQ(s.at("selection_seed"), 3);
    EXPECT_FALSE(s.contains("type"));
    const uint64_t selected = s.at("selected"), lost = s.at("lost");
    EXPECT_TRUE(selected == 100 || selected == 0);  // substation_1 is in the share or not, for all its controls
    EXPECT_LE(lost, selected);
    auto all = makeDrop(selective({{"kinds", {"control"}}}));
    for (int i = 0; i < 10; i++) losesControl(*all, "x", "B", i);
    EXPECT_EQ(all->state(0.0).at("selected"), 10);
    EXPECT_EQ(all->state(0.0).at("lost"), 10);
}

TEST(Selective, DumpAndRestoreContinueIdenticallyWithTheCounters) {
    auto f = makeDrop(selective({{"topics", {"substation_*"}}, {"share", 0.5}, {"rate", 0.3}}), 0.0, nullptr, 13);
    const auto send = [](DropFunction& g, int i) { return loses(g, "substation_" + std::to_string(i % 37), "U", tase2::SignalisationType::TM, i); };
    for (int i = 0; i < 1000; i++) send(*f, i);
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(f));
    EXPECT_TRUE(restored->decidesFromMessage());
    EXPECT_EQ(restored->state(0.0), f->state(0.0));
    for (int i = 1000; i < 3000; i++) ASSERT_EQ(send(*restored, i), send(*f, i)) << i;
    EXPECT_EQ(restored->state(0.0), f->state(0.0));
    EXPECT_GT(f->state(0.0).at("lost").get<uint64_t>(), 0u);
}

TEST(Selective, DumpAndRestoreKeepTheDestinationsAndWhatTheShareIsTakenOver) {
    auto f = makeDrop(selective({{"kinds", {"control"}}, {"destinations", {"substation_1*"}}, {"share", 0.5}, {"per", "destination"}}));
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(f));
    int lost = 0;
    for (int k = 0; k < 200; k++) {
        const std::string substation = "substation_" + std::to_string(k);
        const bool first = losesCommandTo(*f, substation);
        ASSERT_EQ(losesCommandTo(*restored, substation), first) << substation;
        if (substation.rfind("substation_1", 0) != 0) {
            ASSERT_FALSE(first) << substation;
        }
        lost += first ? 1 : 0;
    }
    EXPECT_GT(lost, 20);   // of the 111 substations whose name starts so, about half
    EXPECT_LT(lost, 90);
}

TEST(Selective, WrongDescriptionsAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(selective(json::object())), "give at least one of 'topics', 'destinations', 'signals', 'kinds', or a 'share' below 1"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 1}})), "give at least one of"));  // a share of 1 selects everything
    EXPECT_TRUE(contains(refusal(selective({{"share", 1}, {"rate", 0.2}})), "'random'"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"selection_seed", 3}})), "'selection_seed' says how the 'share' is chosen: give 'share' too"));
    EXPECT_TRUE(contains(refusal(selective({{"destinations", json::array()}})), "'destinations' must not be empty"));
    EXPECT_EQ(refusal(selective({{"share", 0.5}, {"per", "destination"}})), "");
    EXPECT_EQ(refusal(selective({{"destinations", {"substation_*"}}})), "");
    EXPECT_TRUE(contains(refusal(selective({{"rate", 0.5}})), "'random'"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"topic", {"a"}}})), "unknown parameter 'topic' (topics, destinations, signals, kinds, share, per, rate, selection_seed)"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", "control"}})), "'kinds' must be a list of analogue, status, control"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", json::array()}})), "'kinds' must not be empty"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"command"}}})), "unknown kind 'command' (analogue, status, control)"));
    EXPECT_TRUE(contains(refusal(selective({{"topics", "substation_1"}})), "'topics' must be a list of topics"));
    EXPECT_TRUE(contains(refusal(selective({{"topics", json::array()}})), "'topics' must not be empty"));
    EXPECT_TRUE(contains(refusal(selective({{"signals", {""}}})), "an entry of 'signals' is empty"));
    EXPECT_TRUE(contains(refusal(selective({{"signals", {1}}})), "'signals' must be a list of identifiers"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 1.5}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", "half"}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"per", "source"}})), "'per' must be \"topic\" (a source is in or out as a whole), \"destination\""));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"per", "signal"}})), "give 'share' too"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", 0}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", 1.5}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", "all"}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"selection_seed", -1}})), "'selection_seed' must be a non-negative integer"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"selection_seed", 1.5}})), "'selection_seed' must be a non-negative integer"));
    EXPECT_EQ(refusal(selective({{"kinds", {"control"}}})), "");
    EXPECT_EQ(refusal(selective({{"kinds", {"status"}}, {"share", 1}, {"per", "signal"}, {"rate", 1}})), "");
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"x"}}})), "Drop function 'selective': "));
}

// --- On the elements of a network --------------------------------------------------------------------------------------

namespace {

void nothing() {}

// substation_1 and substation_2 send to the SCADA through ROUTER; the SCADA sends its controls back the same way
const json kNetwork = {
    {"links",
     {{{"from", "substation_1"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "substation_2"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "ROUTER"}, {"fromtype", "ROUTER"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
};

class SelectiveOnElements : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_selective_" + std::to_string(getpid()) + "_" + test->name());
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

        void start(double t) {
            Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_selective_test");
        }

        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        CommunicationLink& router() { return graph_->getLinkOrThrow("ROUTER", "SCADA"); }

        // A command for the link ROUTER -> SCADA, as the scenario handler passes it on: checked first, then put in place
        void command(const json& characteristics) {
            graph_->addCharacteristicsToLink("ROUTER", "SCADA", characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink("ROUTER", "SCADA", characteristics, Mode::Execute);
        }

        std::string refusal(const json& characteristics) {
            try {
                graph_->addCharacteristicsToLink("ROUTER", "SCADA", characteristics, Mode::Validate);
            } catch (const std::invalid_argument& e) {
                return e.what();
            }
            return "";
        }

        // Whether the link loses a measurement of 'topic' that enters it now, and a control
        bool losesMeasurement(const std::string& topic, const std::string& id = "A_P_value") {
            auto m = measurement(id, now(), topic);
            return router().apply(m);
        }

        bool losesControl(const std::string& id = "BREAKER") {
            auto c = control(id, now());
            return router().apply(c);
        }

        json dropState() { return router().getElementState().value("drop_function", json::object()); }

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

json lossPattern(json parameters) {
    json p = {{"type", "pattern"}, {"pattern", "selective_loss"}};
    p.update(parameters);
    return p;
}

}  // namespace

TEST_F(SelectiveOnElements, ConfiguredOnALinkItLosesTheCommandsOnly) {
    command({{"drop_function", selective({{"kinds", {"control"}}})}});
    for (int i = 0; i < 10; i++) {
        EXPECT_TRUE(losesControl());
        EXPECT_FALSE(losesMeasurement("substation_1"));
        EXPECT_FALSE(losesMeasurement("substation_2", "S"));
    }
    EXPECT_TRUE(router().isAvailable());
    EXPECT_EQ(dropState().at("selected"), 10);
    EXPECT_EQ(dropState().at("lost"), 10);
}

TEST_F(SelectiveOnElements, ConfiguredOnALinkItLosesTheMeasurementsOfOneSource) {
    command({{"drop_function", selective({{"topics", {"substation_2"}}, {"kinds", {"analogue", "status"}}})}});
    EXPECT_TRUE(losesMeasurement("substation_2"));
    EXPECT_FALSE(losesMeasurement("substation_1"));
    EXPECT_FALSE(losesControl());
}

TEST_F(SelectiveOnElements, APatternLosesForItsWindowAndSurvivesADump) {
    command({{"drop_function", {{"type", "random"}, {"value", 0.2}}}});
    at(10.0);
    command({{"drop_function", lossPattern({{"topics", {"substation_*"}}, {"share", 0.5}, {"rate", 0.5}, {"duration", 20}})}});
    EXPECT_TRUE(router().isAvailable());
    const auto exchange = [this](int n) {
        std::vector<bool> lost;
        for (int k = 0; k < n; k++) {
            lost.push_back(losesMeasurement("substation_" + std::to_string(k % 23)));
            lost.push_back(losesControl());
        }
        return lost;
    };
    at(15.0);
    exchange(200);
    const json before = dropState();
    EXPECT_EQ(before.at("pattern"), "selective_loss");
    EXPECT_EQ(before.at("to"), 30.0);
    EXPECT_GT(before.at("overlay").at("selected").get<uint64_t>(), 0u);

    // A dump in the middle of the window: the restored network goes on as the original, counters included
    const std::string data = dump();
    at(20.0);
    const std::vector<bool> original = exchange(300);
    const json original_state = dropState();
    at(40.0);
    const std::vector<bool> original_after = exchange(300);  // the window is over: the random loss alone

    restore(data, 15.0);
    EXPECT_EQ(dropState(), before);
    at(20.0);
    EXPECT_EQ(exchange(300), original);
    EXPECT_EQ(dropState(), original_state);
    at(40.0);
    EXPECT_EQ(exchange(300), original_after);
    EXPECT_EQ(dropState().at("overlay"), original_state.at("overlay"));  // nothing more selected after the window
}

TEST_F(SelectiveOnElements, ARefusedSelectionSaysWhatToWrite) {
    EXPECT_NE(refusal({{"drop_function", lossPattern({{"rate", 0.5}})}}).find("give at least one of 'topics', 'destinations', 'signals', 'kinds', or a 'share' below 1"), std::string::npos);
    EXPECT_EQ(refusal({{"drop_function", lossPattern({{"kinds", {"control"}}, {"destinations", {"substation_1"}}, {"duration", 5}})}}), "");
    EXPECT_NE(refusal({{"drop_function", selective({{"per", "signal"}, {"kinds", {"status"}}})}}).find("give 'share' too"), std::string::npos);
    EXPECT_EQ(refusal({{"drop_function", lossPattern({{"kinds", {"control"}}, {"duration", 5}})}}), "");
}

// --- The Argus catalogue ---------------------------------------------------------------------------------------------

TEST(SelectiveLossCatalogue, WhatTheCardSendsIsAcceptedOnceASelectorIsGiven) {
    std::ifstream file(IFM_ARGUS_CATALOGUE);
    ASSERT_TRUE(file.good()) << IFM_ARGUS_CATALOGUE;
    const json catalogue = json::parse(file);
    json entry;
    for (const auto& p : catalogue.at("patterns"))
        if (p.value("pattern", "") == "selective_loss") entry = p;
    ASSERT_FALSE(entry.is_null()) << "no entry for selective_loss";
    EXPECT_EQ(entry.at("functionKey"), "drop_function");
    const auto made = [](const json& request) {
        try {
            makeDrop(request, 10.0);
        } catch (const std::invalid_argument& e) {
            return std::string(e.what());
        }
        return std::string();
    };

    // As the card opens nothing is selected: the request is refused, and the refusal says what to give
    json opened = {{"type", "pattern"}, {"pattern", "selective_loss"}};
    for (const auto& spec : entry.at("parameters")) {
        EXPECT_TRUE(spec.value("optional", false)) << spec.dump();
        EXPECT_FALSE(spec.contains("default")) << spec.dump();
    }
    EXPECT_NE(made(opened).find("give at least one of"), std::string::npos);

    // Every field filled, and each choice of each selector
    json filled = opened;
    filled["delay"] = 5;
    filled["duration"] = 60;
    std::vector<json> selectors;
    for (const auto& spec : entry.at("parameters")) {
        const std::string name = spec.at("name"), type = spec.at("type");
        if (type == "double") filled[name] = spec.contains("max") ? spec.at("max").get<double>() / 2 : 1.0;
        else if (type == "list") filled[name] = spec.contains("choices") ? json::array({spec.at("choices").at(0)}) : json::array({"substation_*"});
        else if (type == "choice") selectors.push_back(spec);
        else ADD_FAILURE() << "a field of type " << type;
    }
    EXPECT_EQ(made(filled), "") << filled.dump();
    size_t chosen = 0;
    for (const auto& selector : selectors) {
        for (const auto& choice : selector.at("choices")) {
            json request = filled;
            if (choice != "") request[selector.at("name").get<std::string>()] = choice;
            EXPECT_EQ(made(request), "") << request.dump();
            chosen++;
        }
    }
    EXPECT_GE(chosen, 2u);
    for (const auto& kind : {"analogue", "status", "control"}) EXPECT_EQ(made({{"type", "pattern"}, {"pattern", "selective_loss"}, {"kinds", {kind}}}), "");
}
