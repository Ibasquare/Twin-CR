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
#include "StochasticDropFunctions.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>

#include <cmath>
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
