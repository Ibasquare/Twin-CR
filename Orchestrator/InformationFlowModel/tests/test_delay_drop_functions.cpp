/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the IFM delay and drop function classes built on the stochastic building blocks (issue #88, track A).

#include "DelayFunctions.h"
#include "DropFunctions.h"

#include <gtest/gtest.h>

#include <memory>
#include <sstream>

using json = nlohmann::json;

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

TEST(FixedDelayFunction, TimeVaryingDelayAndFifo) {
    FixedDelay ramp(ifm::TimeFunction::ramp(100.0, 160.0, 0.1, 2.0), /*fifo=*/true);
    auto early = makeInfo(50.0);
    ramp.apply(early);
    EXPECT_DOUBLE_EQ(early.time_received, 50.1);

    auto during = makeInfo(130.0);
    ramp.apply(during);
    EXPECT_DOUBLE_EQ(during.time_received, 131.05);

    // A message arriving later than the previous one is never delivered before it
    FixedDelay step(ifm::TimeFunction::step(10.0, 5.0, 0.0), true);
    auto a = makeInfo(9.0);
    step.apply(a);  // delivered at 14
    auto b = makeInfo(10.0);
    step.apply(b);  // raw delay 0 -> 10, raised to 14
    EXPECT_DOUBLE_EQ(a.time_received, 14.0);
    EXPECT_DOUBLE_EQ(b.time_received, 14.0);
    EXPECT_DOUBLE_EQ(step.state()["last_departure"].get<double>(), 14.0);

    // Legacy constructor still works
    FixedDelay legacy(0.1);
    auto c = makeInfo(1.0);
    legacy.apply(c);
    EXPECT_DOUBLE_EQ(c.time_received, 1.1);
}

TEST(GaussianDelayFunction, NeverNegativeAndFifoPreservesOrder) {
    GaussianDelay jitter(0.0, 1.0, 5, /*min_delay=*/0.0, /*fifo=*/true);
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
        DistributionDelay delay(ifm::ShiftedDistribution::fromJson(config), 7);
        for (int i = 0; i < 1000; i++) {
            auto info = makeInfo(3.0);
            delay.apply(info);
            ASSERT_GE(info.time_received, 3.01) << type;
        }
        EXPECT_TRUE(delay.state().contains("mean_delay"));
    }
}

TEST(DelayFunctions, PolymorphicSerialisationContinuesTheSameTrajectory) {
    std::shared_ptr<DelayFunction> delay = std::make_shared<DistributionDelay>(ifm::ShiftedDistribution::lognormal(0.1, 0.05), 123, true);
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

TEST(RandomDropFunction, TimeVaryingRateAndAvailability) {
    RandomDrop drop(ifm::TimeFunction::step(300.0, 0.0, 1.0), 4);
    EXPECT_FALSE(drop.apply(299.0));
    EXPECT_TRUE(drop.apply(300.0));
    EXPECT_FALSE(drop.makesUnavailable());  // time-varying rate: never reported unavailable
    EXPECT_TRUE(drop.state().contains("drop_rate"));

    RandomDrop blocked(1.0, 4);
    EXPECT_TRUE(blocked.makesUnavailable());
    RandomDrop lossy(0.3, 4);
    EXPECT_FALSE(lossy.makesUnavailable());
    int lost = 0;
    for (int i = 0; i < 100000; i++) lost += lossy.apply(i * 0.1);
    EXPECT_NEAR(lost / 100000.0, 0.3, 0.01);

    EXPECT_THROW(RandomDrop(1.5, 4), std::invalid_argument);

    // Serialisation keeps the rate (regression: the legacy class did not serialise it)
    auto copy = loadFromString<std::shared_ptr<DropFunction>>(saveToString(std::shared_ptr<DropFunction>(std::make_shared<RandomDrop>(0.3, 4))));
    int lost_copy = 0;
    for (int i = 0; i < 100000; i++) lost_copy += copy->apply(i * 0.1);
    EXPECT_NEAR(lost_copy / 100000.0, 0.3, 0.01);
}

TEST(GilbertElliottDropFunction, WrapsProcessAndReportsState) {
    GilbertElliottDrop drop(ifm::GilbertElliottProcess::fromJson(json{{"mean_good_duration", 600}, {"mean_bad_duration", 2}}, 8));
    EXPECT_FALSE(drop.makesUnavailable());
    auto state = drop.state();
    EXPECT_TRUE(state.contains("state"));
    EXPECT_NEAR(state["stationary_loss_probability"].get<double>(), 2.0 / 602.0, 1e-12);
    int lost = 0;
    const int n = 1000000;
    for (int i = 0; i < n; i++) lost += drop.apply(i * 0.1);
    EXPECT_NEAR(lost / static_cast<double>(n), 2.0 / 602.0, 0.002);
}

TEST(OutageRepairDropFunction, AvailabilityFollowsTheProcess) {
    OutageRepairDrop drop(ifm::OutageRepairProcess::fromJson(json{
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
    EXPECT_EQ(drop.state()["state"], "up");

    auto copy = loadFromString<std::shared_ptr<DropFunction>>(saveToString(std::shared_ptr<DropFunction>(std::make_shared<OutageRepairDrop>(drop))));
    EXPECT_FALSE(copy->makesUnavailable());
    EXPECT_DOUBLE_EQ(copy->nextAvailabilityTransition(150.0), drop.nextAvailabilityTransition(150.0));
}

TEST(FunctionNames, StringMapping) {
    EXPECT_EQ(stringToDelayFunction("fixed"), DelayFunctions::FixedDelay);
    EXPECT_EQ(stringToDelayFunction("gauss"), DelayFunctions::GaussianDelay);
    EXPECT_EQ(stringToDelayFunction("lognormal"), DelayFunctions::DistributionDelay);
    EXPECT_EQ(stringToDelayFunction("distribution"), DelayFunctions::DistributionDelay);
    EXPECT_THROW(stringToDelayFunction("nope"), std::invalid_argument);
    EXPECT_EQ(stringToDropFunction("random"), DropFunctions::RandomDrop);
    EXPECT_EQ(stringToDropFunction("gilbert_elliott"), DropFunctions::GilbertElliottDrop);
    EXPECT_EQ(stringToDropFunction("outage_repair"), DropFunctions::OutageRepairDrop);
    EXPECT_THROW(stringToDropFunction("nope"), std::invalid_argument);
}
