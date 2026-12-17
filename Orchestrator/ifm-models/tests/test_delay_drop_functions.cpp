/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the ifm-models delay and drop function classes, built on the core interface.

#include "CorruptionFunctions.h"
#include "StochasticDelayFunctions.h"
#include "StochasticDropFunctions.h"

#include <gtest/gtest.h>

#include <memory>
#include <sstream>

using json = nlohmann::json;
using namespace ifm;

namespace {

// InformationReceived is abstract (type tag and printing are defined by MeasurementReceived / ControlReceived)
struct TestInfo : public InformationReceived {
    TestInfo(double time_sent) : InformationReceived("TM_1", Value(1.0), time_sent, "SCADA", {}, "topic", std::nullopt, time_sent) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

TestInfo makeInfo(double time_sent) {
    return TestInfo(time_sent);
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

}  // namespace

TEST(TimeVaryingFixedDelayFunction, TimeVaryingDelayAndFifo) {
    TimeVaryingFixedDelay ramp(TimeFunction::ramp(100.0, 160.0, 0.1, 2.0), /*fifo=*/true);
    auto early = makeInfo(50.0);
    ramp.apply(early);
    EXPECT_DOUBLE_EQ(early.time_received, 50.1);

    auto during = makeInfo(130.0);
    ramp.apply(during);
    EXPECT_DOUBLE_EQ(during.time_received, 131.05);

    // A message arriving later than the previous one is never delivered before it
    TimeVaryingFixedDelay step(TimeFunction::step(10.0, 5.0, 0.0), true);
    auto a = makeInfo(9.0);
    step.apply(a);  // delivered at 14
    auto b = makeInfo(10.0);
    step.apply(b);  // raw delay 0 -> 10, raised to 14
    EXPECT_DOUBLE_EQ(a.time_received, 14.0);
    EXPECT_DOUBLE_EQ(b.time_received, 14.0);
    EXPECT_DOUBLE_EQ(step.state(0.0)["last_departure"].get<double>(), 14.0);

    // The core legacy class is untouched
    FixedDelay legacy(0.1);
    auto c = makeInfo(1.0);
    legacy.apply(c);
    EXPECT_DOUBLE_EQ(c.time_received, 1.1);
}

TEST(ClampedGaussianDelayFunction, NeverNegativeAndFifoPreservesOrder) {
    ClampedGaussianDelay jitter(0.0, 1.0, 5, /*min_delay=*/0.0, /*fifo=*/true);
    double last = -1;
    for (int i = 0; i < 10000; i++) {
        auto info = makeInfo(i * 0.001);
        jitter.apply(info);
        ASSERT_GE(info.time_received, info.time_sent);
        ASSERT_GE(info.time_received, last);
        last = info.time_received;
    }
}

TEST(DistributionDelayFunction, ParsesEveryDistributionAndStaysCausal) {
    for (const char* type : {"lognormal", "gamma", "exponential", "pareto", "weibull"}) {
        json config = {{"type", type}, {"mean", 0.1}, {"stddev", 0.05}, {"scale", 0.05}, {"alpha", 2.5}, {"shape", 1.5}, {"shift", 0.01}};
        DistributionDelay delay(ShiftedDistribution::fromJson(config), 7);
        for (int i = 0; i < 1000; i++) {
            auto info = makeInfo(3.0);
            delay.apply(info);
            ASSERT_GE(info.time_received, 3.01) << type;
        }
        EXPECT_TRUE(delay.state(0.0).contains("mean_delay"));
    }
}

TEST(DistributionDelayFunction, StateReportsTheMeanAtTheCurrentTime) {
    json config = {{"type", "exponential"}, {"mean", {{"type", "ramp"}, {"start", 10}, {"end", 20}, {"from", 0.1}, {"to", 1.1}}}};
    DistributionDelay delay(ShiftedDistribution::fromJson(config), 7);
    EXPECT_DOUBLE_EQ(delay.state(0.0)["mean_delay"].get<double>(), 0.1);
    EXPECT_DOUBLE_EQ(delay.state(15.0)["mean_delay"].get<double>(), 0.6);
    EXPECT_DOUBLE_EQ(delay.state(30.0)["mean_delay"].get<double>(), 1.1);
}

TEST(DelayFunctions, PolymorphicSerialisationContinuesTheSameTrajectory) {
    std::shared_ptr<DelayFunction> delay = std::make_shared<DistributionDelay>(ShiftedDistribution::lognormal(0.1, 0.05), 123, true);
    for (int i = 0; i < 100; i++) {
        auto info = makeInfo(i * 0.01);
        delay->apply(info);
    }
    auto copy = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(delay));
    ASSERT_NE(copy, nullptr);
    for (int i = 100; i < 1100; i++) {
        auto a = makeInfo(i * 0.01), b = makeInfo(i * 0.01);
        delay->apply(a);
        copy->apply(b);
        ASSERT_DOUBLE_EQ(a.time_received, b.time_received) << i;
    }
}

TEST(CorruptionFunctions, EveryTypeSerialisesThroughTheBaseClass) {
    const std::pair<double, double> noise{-1, 1};
    for (std::shared_ptr<CorruptionFunction> corruption : std::initializer_list<std::shared_ptr<CorruptionFunction>>{
            std::make_shared<NoCorruption>(1, 1), std::make_shared<RandomNoiseMeasurementCorruption>(1, 1, noise),
            std::make_shared<RandomNoiseControlCorruption>(1, 1, noise), std::make_shared<ZeroOutMeasurementCorruption>(1, 1, 5),
            std::make_shared<ShiftMeasurementCorruption>(1, 1, 5), std::make_shared<InvertControlCorruption>(1, 1)}) {
        const std::string dump = saveToString(corruption);
        EXPECT_EQ(saveToString(loadFromString<std::shared_ptr<CorruptionFunction>>(dump)), dump);
    }
}

TEST(TimeVaryingRandomDropFunction, TimeVaryingRateAndAvailability) {
    TimeVaryingRandomDrop drop(TimeFunction::step(300.0, 0.0, 1.0), 4);
    EXPECT_FALSE(drop.apply(299.0));
    EXPECT_TRUE(drop.apply(300.0));
    EXPECT_FALSE(drop.makesUnavailable());  // time-varying rate: never reported unavailable
    EXPECT_TRUE(drop.state(0.0).contains("drop_rate"));

    TimeVaryingRandomDrop blocked(TimeFunction(1.0), 4);
    EXPECT_TRUE(blocked.makesUnavailable());
    TimeVaryingRandomDrop lossy(TimeFunction(0.3), 4);
    EXPECT_FALSE(lossy.makesUnavailable());
    int lost = 0;
    for (int i = 0; i < 100000; i++) lost += lossy.apply(i * 0.1);
    EXPECT_NEAR(lost / 100000.0, 0.3, 0.01);

    EXPECT_THROW(TimeVaryingRandomDrop(TimeFunction(1.5), 4), std::invalid_argument);

    // Serialisation keeps the rate and the stream
    auto copy = loadFromString<std::shared_ptr<DropFunction>>(saveToString(std::shared_ptr<DropFunction>(std::make_shared<TimeVaryingRandomDrop>(TimeFunction(0.3), 4))));
    int lost_copy = 0;
    for (int i = 0; i < 100000; i++) lost_copy += copy->apply(i * 0.1);
    EXPECT_NEAR(lost_copy / 100000.0, 0.3, 0.01);
}

TEST(GilbertElliottDropFunction, WrapsProcessAndReportsState) {
    GilbertElliottDrop drop(GilbertElliottProcess::fromJson(json{{"mean_good_duration", 600}, {"mean_bad_duration", 2}}, 8));
    EXPECT_FALSE(drop.makesUnavailable());
    auto state = drop.state(0.0);
    EXPECT_TRUE(state.contains("state"));
    EXPECT_NEAR(state["stationary_loss_probability"].get<double>(), 2.0 / 602.0, 1e-12);
    int lost = 0;
    const int n = 1000000;
    for (int i = 0; i < n; i++) lost += drop.apply(i * 0.1);
    EXPECT_NEAR(lost / static_cast<double>(n), 2.0 / 602.0, 0.002);
}

TEST(OutageRepairDropFunction, AvailabilityFollowsTheProcess) {
    OutageRepairDrop drop(OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", 30.0}}},
        {"first_transition_at", 120.0}
    }, 3, 0.0));
    EXPECT_FALSE(drop.makesUnavailable());
    EXPECT_DOUBLE_EQ(drop.nextAvailabilityTransition(0.0), 120.0);
    EXPECT_FALSE(drop.apply(10.0));
    EXPECT_TRUE(drop.availableAt(119.0));
    EXPECT_FALSE(drop.availableAt(120.0));
    EXPECT_TRUE(drop.apply(125.0));                 // dropped while down
    EXPECT_TRUE(drop.makesUnavailable());           // last drawn state is down
    EXPECT_DOUBLE_EQ(drop.nextAvailabilityTransition(120.0), 150.0);
    EXPECT_TRUE(drop.availableAt(150.0));
    EXPECT_FALSE(drop.apply(151.0));
    EXPECT_EQ(drop.state(0.0)["state"], "up");

    auto copy = loadFromString<std::shared_ptr<DropFunction>>(saveToString(std::shared_ptr<DropFunction>(std::make_shared<OutageRepairDrop>(drop))));
    EXPECT_FALSE(copy->makesUnavailable());
    EXPECT_DOUBLE_EQ(copy->nextAvailabilityTransition(150.0), drop.nextAvailabilityTransition(150.0));
}
