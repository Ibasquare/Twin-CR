/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Property tests of the stochastic building blocks of the Information Flow Model.
// Every statistical test uses a fixed seed and a tolerance wide enough to never flake.

#include "StochasticProcesses.h"

#include <gtest/gtest.h>
#include <ser20/archives/binary.hpp>

#include <cmath>
#include <limits>
#include <numeric>
#include <sstream>
#include <vector>

using namespace ifm;
using json = nlohmann::json;

namespace {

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

double mean(const std::vector<double>& xs) {
    return std::accumulate(xs.begin(), xs.end(), 0.0) / static_cast<double>(xs.size());
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Seeding
// ---------------------------------------------------------------------------------------------------------------------

TEST(Seeding, Fnv1aMatchesReferenceVectors) {
    EXPECT_EQ(fnv1a64(""), 0xcbf29ce484222325ULL);
    EXPECT_EQ(fnv1a64("a"), 0xaf63dc4c8601ec8cULL);
    EXPECT_EQ(fnv1a64("foobar"), 0x85944171f73967e8ULL);
}

TEST(Seeding, DerivedSeedsAreStableAndDistinct) {
    EXPECT_EQ(deriveSeed(42, "substation_1"), deriveSeed(42, "substation_1"));
    EXPECT_NE(deriveSeed(42, "substation_1"), deriveSeed(43, "substation_1"));
    EXPECT_NE(deriveSeed(42, "substation_1"), deriveSeed(42, "substation_2"));
    EXPECT_NE(deriveSeed(42, "substation_1", 0), deriveSeed(42, "substation_1", 1));
    // Neighbouring names and streams must not give neighbouring seeds
    EXPECT_GT(std::abs(static_cast<int64_t>(deriveSeed(1, "a", 0) - deriveSeed(1, "a", 1))), 1000);
}

// ---------------------------------------------------------------------------------------------------------------------
// TimeFunction
// ---------------------------------------------------------------------------------------------------------------------

TEST(TimeFunction, ConstantStepRampHoldLinear) {
    TimeFunction c(0.5);
    EXPECT_TRUE(c.isConstant());
    EXPECT_DOUBLE_EQ(c(-1), 0.5);
    EXPECT_DOUBLE_EQ(c(1e9), 0.5);

    auto step = TimeFunction::step(10.0, 0.0, 1.0);
    EXPECT_DOUBLE_EQ(step(9.999), 0.0);
    EXPECT_DOUBLE_EQ(step(10.0), 1.0);
    EXPECT_DOUBLE_EQ(step(1000.0), 1.0);

    auto ramp = TimeFunction::ramp(10.0, 20.0, 0.0, 2.0);
    EXPECT_DOUBLE_EQ(ramp(0.0), 0.0);
    EXPECT_DOUBLE_EQ(ramp(15.0), 1.0);
    EXPECT_DOUBLE_EQ(ramp(20.0), 2.0);
    EXPECT_DOUBLE_EQ(ramp(50.0), 2.0);
    EXPECT_DOUBLE_EQ(ramp.maxValue(), 2.0);

    auto hold = TimeFunction::hold({1.0, 2.0, 3.0}, {10.0, 20.0, 30.0, 40.0});
    EXPECT_DOUBLE_EQ(hold(0.5), 10.0);
    EXPECT_DOUBLE_EQ(hold(1.0), 20.0);
    EXPECT_DOUBLE_EQ(hold(2.5), 30.0);
    EXPECT_DOUBLE_EQ(hold(3.0), 40.0);

    auto linear = TimeFunction::linear({0.0, 1.0, 3.0}, {0.0, 1.0, 0.0});
    EXPECT_DOUBLE_EQ(linear(0.5), 0.5);
    EXPECT_DOUBLE_EQ(linear(2.0), 0.5);
    EXPECT_DOUBLE_EQ(linear(-5.0), 0.0);
}

TEST(TimeFunction, SettledAfterAndFinalValue) {
    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_EQ(TimeFunction(2.0).settledAfter(), -inf);
    EXPECT_EQ(TimeFunction(2.0).finalValue(), 2.0);
    auto window = TimeFunction::hold({10, 30}, {1.0, 0.5, 1.0});
    EXPECT_EQ(window.settledAfter(), 30.0);
    EXPECT_EQ(window.finalValue(), 1.0);
    auto open = TimeFunction::step(10, 1.0, 0.5);
    EXPECT_EQ(open.settledAfter(), 10.0);
    EXPECT_EQ(open.finalValue(), 0.5);
    auto flood = TimeFunction::linear({10, 15, 29, 30}, {0.0, 1.5, 1.5, 0.0});
    EXPECT_EQ(flood.settledAfter(), 30.0);
    EXPECT_EQ(flood.finalValue(), 0.0);
    EXPECT_EQ(TimeFunction::step(10, 1.0, 0.5).makePeriodic(60).settledAfter(), inf);
}

TEST(TimeFunction, PeriodicRepeatsPattern) {
    auto f = TimeFunction::hold({5.0}, {0.0, 1.0}).makePeriodic(10.0);  // 0 on [0,5), 1 on [5,10), repeated
    EXPECT_DOUBLE_EQ(f(2.0), 0.0);
    EXPECT_DOUBLE_EQ(f(7.0), 1.0);
    EXPECT_DOUBLE_EQ(f(12.0), 0.0);
    EXPECT_DOUBLE_EQ(f(17.0), 1.0);
    EXPECT_DOUBLE_EQ(f(-3.0), 1.0);  // -3 mod 10 = 7
}

TEST(TimeFunction, JsonRoundTripAndValidation) {
    json ramp = {{"type", "ramp"}, {"start", 100}, {"end", 160}, {"from", 0.1}, {"to", 2.0}};
    auto f = TimeFunction::fromJson(ramp);
    EXPECT_DOUBLE_EQ(f(130.0), 1.05);
    auto g = TimeFunction::fromJson(f.toJson());
    EXPECT_DOUBLE_EQ(g(130.0), 1.05);

    EXPECT_DOUBLE_EQ(TimeFunction::fromJson(json(0.25))(3.0), 0.25);
    EXPECT_DOUBLE_EQ(TimeFunction::fromJson(json(0.25)).toJson().get<double>(), 0.25);

    json periodic = {{"type", "periodic"}, {"period", 60}, {"interpolation", "hold"}, {"times", {30}}, {"values", {0.0, 0.5}}};
    auto p = TimeFunction::fromJson(periodic);
    EXPECT_DOUBLE_EQ(p(45.0), 0.5);
    EXPECT_DOUBLE_EQ(p(75.0), 0.0);
    EXPECT_DOUBLE_EQ(TimeFunction::fromJson(p.toJson())(105.0), 0.5);

    EXPECT_THROW(TimeFunction::fromJson(json{{"type", "unknown"}}), std::invalid_argument);
    EXPECT_THROW(TimeFunction::fromJson(json{{"type", "ramp"}, {"start", 10}, {"end", 5}, {"from", 0}, {"to", 1}}), std::invalid_argument);
    EXPECT_THROW(TimeFunction::fromJson(json{{"type", "hold"}, {"times", {1, 2}}, {"values", {1, 2}}}), std::invalid_argument);
    EXPECT_THROW(TimeFunction::fromJson(json{{"type", "linear"}, {"times", {2, 1}}, {"values", {1, 2}}}), std::invalid_argument);
    EXPECT_THROW(TimeFunction::fromJson(json("text")), std::invalid_argument);
}

TEST(TimeFunction, SerialisationRoundTrip) {
    auto f = TimeFunction::linear({0.0, 1.0, 3.0}, {0.0, 1.0, 0.0}).makePeriodic(4.0, 0.5);
    auto g = loadFromString<TimeFunction>(saveToString(f));
    for (double t = -3.0; t < 12.0; t += 0.37) EXPECT_DOUBLE_EQ(f(t), g(t));
}

// ---------------------------------------------------------------------------------------------------------------------
// ShiftedDistribution
// ---------------------------------------------------------------------------------------------------------------------

class DistributionTest : public ::testing::TestWithParam<json> {};

TEST_P(DistributionTest, SampleMeanMatchesParametersAndIsNeverBelowShift) {
    auto dist = ShiftedDistribution::fromJson(GetParam());
    Rng rng(123);
    const int n = 200000;
    std::vector<double> xs;
    xs.reserve(n);
    double shift = GetParam().value("shift", GetParam().value("min", 0.0));
    for (int i = 0; i < n; i++) {
        double x = dist.sample(rng, 0.0);
        ASSERT_GE(x, shift - 1e-12) << GetParam().dump();
        xs.push_back(x);
    }
    double expected = dist.mean(0.0);
    EXPECT_NEAR(mean(xs), expected, 0.03 * expected) << GetParam().dump();
}

INSTANTIATE_TEST_SUITE_P(AllKinds, DistributionTest, ::testing::Values(
    json{{"type", "fixed"}, {"value", 0.1}},
    json{{"type", "gauss"}, {"mean", 1.0}, {"stddev", 0.1}, {"min", 0.0}},
    json{{"type", "lognormal"}, {"mean", 0.12}, {"stddev", 0.04}, {"shift", 0.02}},
    json{{"type", "gamma"}, {"mean", 0.5}, {"stddev", 0.25}, {"shift", 0.1}},
    json{{"type", "exponential"}, {"mean", 2.0}, {"shift", 0.5}},
    json{{"type", "uniform"}, {"min", 0.05}, {"max", 0.15}},
    json{{"type", "pareto"}, {"scale", 0.05}, {"alpha", 3.0}, {"shift", 0.01}},
    json{{"type", "weibull"}, {"scale", 100.0}, {"shape", 1.5}, {"shift", 0.0}}
));

TEST(ShiftedDistribution, LognormalMomentsAreTheDurationMoments) {
    auto dist = ShiftedDistribution::lognormal(0.1, 0.05);
    Rng rng(7);
    const int n = 400000;
    double sum = 0, sum2 = 0;
    for (int i = 0; i < n; i++) {
        double x = dist.sample(rng, 0.0);
        sum += x;
        sum2 += x * x;
    }
    double m = sum / n;
    double sd = std::sqrt(sum2 / n - m * m);
    EXPECT_NEAR(m, 0.1, 0.002);
    EXPECT_NEAR(sd, 0.05, 0.002);
}

TEST(ShiftedDistribution, GaussianIsClampedAtMin) {
    auto dist = ShiftedDistribution::fromJson(json{{"type", "gauss"}, {"mean", 0.0}, {"stddev", 1.0}, {"min", 0.0}});
    Rng rng(1);
    int at_min = 0;
    for (int i = 0; i < 10000; i++) {
        double x = dist.sample(rng, 0.0);
        ASSERT_GE(x, 0.0);
        if (x == 0.0) at_min++;
    }
    EXPECT_NEAR(at_min, 5000, 300);  // half of the mass is clamped
}

TEST(ShiftedDistribution, DegenerateParametersGiveTheConstant) {
    // The normal and lognormal distributions are not defined for a zero deviation
    Rng rng(5);
    auto gauss = ShiftedDistribution::fromJson(json{{"type", "gauss"}, {"mean", 0.2}, {"stddev", 0.0}});
    auto lognormal = ShiftedDistribution::fromJson(json{{"type", "lognormal"}, {"mean", 0.2}, {"stddev", 0.0}, {"shift", 0.05}});
    auto uniform = ShiftedDistribution::fromJson(json{{"type", "uniform"}, {"min", 0.3}, {"max", 0.3}});
    // A deviation that reaches zero during the simulation
    auto fading = ShiftedDistribution::fromJson(json{{"type", "gauss"}, {"mean", 0.2},
        {"stddev", {{"type", "step"}, {"time", 10}, {"before", 0.05}, {"after", 0.0}}}});
    for (int i = 0; i < 100; i++) {
        EXPECT_DOUBLE_EQ(gauss.sample(rng, 0.0), 0.2);
        EXPECT_DOUBLE_EQ(lognormal.sample(rng, 0.0), 0.25);
        EXPECT_DOUBLE_EQ(uniform.sample(rng, 0.0), 0.3);
        EXPECT_DOUBLE_EQ(fading.sample(rng, 20.0), 0.2);
    }    EXPECT_THROW(ShiftedDistribution::fromJson(json{{"type", "uniform"}, {"min", 0.3}, {"max", 0.2}}), std::invalid_argument);
}

TEST(ShiftedDistribution, PlainExponentialMean) {
    auto plain = ShiftedDistribution::fromJson(json{{"type", "exponential"}, {"mean", 0.004}}).plainExponentialMean();
    ASSERT_TRUE(plain);
    EXPECT_DOUBLE_EQ(*plain, 0.004);
    EXPECT_FALSE(ShiftedDistribution::fromJson(json{{"type", "exponential"}, {"mean", 0.004}, {"shift", 0.001}}).plainExponentialMean());
    json ramp = {{"type", "ramp"}, {"start", 0}, {"end", 10}, {"from", 0.004}, {"to", 0.008}};
    EXPECT_FALSE(ShiftedDistribution::fromJson(json{{"type", "exponential"}, {"mean", ramp}}).plainExponentialMean());
    EXPECT_FALSE(ShiftedDistribution::fromJson(json{{"type", "gamma"}, {"mean", 0.004}, {"stddev", 0.002}}).plainExponentialMean());
}

TEST(ShiftedDistribution, ParametersFollowTime) {
    json j = {{"type", "exponential"}, {"mean", {{"type", "step"}, {"time", 100}, {"before", 1.0}, {"after", 10.0}}}};
    auto dist = ShiftedDistribution::fromJson(j);
    EXPECT_DOUBLE_EQ(dist.mean(50.0), 1.0);
    EXPECT_DOUBLE_EQ(dist.mean(150.0), 10.0);
    Rng rng(3);
    std::vector<double> before, after;
    for (int i = 0; i < 100000; i++) {
        before.push_back(dist.sample(rng, 50.0));
        after.push_back(dist.sample(rng, 150.0));
    }
    EXPECT_NEAR(mean(before), 1.0, 0.03);
    EXPECT_NEAR(mean(after), 10.0, 0.3);
}

TEST(ShiftedDistribution, RejectsInvalidParametersAndRoundTrips) {
    EXPECT_THROW(ShiftedDistribution::fromJson(json{{"type", "pareto"}, {"scale", 0.0}, {"alpha", 2.0}}), std::invalid_argument);
    EXPECT_THROW(ShiftedDistribution::fromJson(json{{"type", "lognormal"}, {"mean", -1.0}, {"stddev", 0.1}}), std::invalid_argument);
    EXPECT_THROW(ShiftedDistribution::fromJson(json{{"type", "nope"}}), std::invalid_argument);
    EXPECT_THROW(ShiftedDistribution::fromJson(json{{"type", "gamma"}, {"mean", 1.0}}), nlohmann::json::out_of_range);

    auto d = ShiftedDistribution::fromJson(json{{"type", "gamma"}, {"mean", 0.5}, {"stddev", 0.25}, {"shift", 0.1}});
    auto e = ShiftedDistribution::fromJson(d.toJson());
    auto f = loadFromString<ShiftedDistribution>(saveToString(d));
    Rng r1(9), r2(9), r3(9);
    for (int i = 0; i < 100; i++) {
        double x = d.sample(r1, 0.0);
        EXPECT_DOUBLE_EQ(x, e.sample(r2, 0.0));
        EXPECT_DOUBLE_EQ(x, f.sample(r3, 0.0));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// FifoGuard
// ---------------------------------------------------------------------------------------------------------------------

TEST(FifoGuard, NeverDeliversBeforePreviousDeparture) {
    FifoGuard guard;
    EXPECT_DOUBLE_EQ(guard.enforce(1.0), 1.0);
    EXPECT_DOUBLE_EQ(guard.enforce(0.5), 1.0);  // raised to the previous departure
    EXPECT_DOUBLE_EQ(guard.enforce(1.5), 1.5);
    EXPECT_DOUBLE_EQ(guard.lastDeparture(), 1.5);
    auto copy = loadFromString<FifoGuard>(saveToString(guard));
    EXPECT_DOUBLE_EQ(copy.enforce(1.2), 1.5);
}

// ---------------------------------------------------------------------------------------------------------------------
// GilbertElliottProcess
// ---------------------------------------------------------------------------------------------------------------------

TEST(GilbertElliott, EmpiricalLossMatchesStationaryProbabilityAndIsBursty) {
    // Good 100 s on average, bad 2 s on average, everything lost in bad: stationary loss 2/102
    GilbertElliottProcess ge(100.0, 2.0, TimeFunction(0.0), TimeFunction(1.0), 11);
    EXPECT_NEAR(ge.stationaryLossProbability(0.0), 2.0 / 102.0, 1e-12);

    const double rate = 10.0;  // messages per second
    const int n = 2000000;     // 200 000 s of simulated traffic
    int lost = 0, runs = 0;
    bool previous_lost = false;
    for (int i = 0; i < n; i++) {
        bool l = ge.sampleLoss(i / rate);
        lost += l;
        if (l && !previous_lost) runs++;
        previous_lost = l;
    }
    double p = static_cast<double>(lost) / n;
    EXPECT_NEAR(p, 2.0 / 102.0, 0.003);
    // Bernoulli losses with the same rate would give about n * p * (1 - p) runs; bursts give far fewer.
    double bernoulli_runs = n * p * (1 - p);
    EXPECT_LT(runs, 0.2 * bernoulli_runs);
    // Mean burst length is about rate * mean_bad_duration = 20 messages
    EXPECT_NEAR(static_cast<double>(lost) / runs, 20.0, 3.0);
}

TEST(GilbertElliott, LossProbabilitiesPerStateAndTimeVarying) {
    // Always bad, with a loss probability stepping from 0.1 to 0.5 at t=1000
    GilbertElliottProcess ge(1.0, 1e9, TimeFunction(0.0), TimeFunction::step(1000.0, 0.1, 0.5), 5, 0.0, true);
    int lost_before = 0, lost_after = 0;
    const int n = 100000;
    for (int i = 0; i < n; i++) lost_before += ge.sampleLoss(i * 0.001);          // t in [0, 100)
    for (int i = 0; i < n; i++) lost_after += ge.sampleLoss(1000.0 + i * 0.001);  // t in [1000, 1100)
    EXPECT_NEAR(lost_before / static_cast<double>(n), 0.1, 0.01);
    EXPECT_NEAR(lost_after / static_cast<double>(n), 0.5, 0.01);
}

TEST(GilbertElliott, StateIsConsistentForNonMonotonicQueries) {
    // Two identical processes; one is queried in order, the other with look-ahead and back-steps
    GilbertElliottProcess ordered(3.0, 2.0, TimeFunction(0.0), TimeFunction(1.0), 21);
    GilbertElliottProcess shuffled(3.0, 2.0, TimeFunction(0.0), TimeFunction(1.0), 21);
    std::vector<double> times;
    for (int i = 0; i < 20000; i++) times.push_back(i * 0.01);
    std::vector<bool> reference;
    for (double t : times) reference.push_back(ordered.isBad(t));
    // Query in blocks of 50 reversed (max back-step 0.5 s, well inside the 60 s history window)
    for (size_t b = 0; b < times.size(); b += 50) {
        for (size_t i = std::min(b + 50, times.size()); i-- > b;) {
            EXPECT_EQ(shuffled.isBad(times[i]), reference[i]) << "t=" << times[i];
        }
    }
}

TEST(GilbertElliott, ReproducibleAndSerialisable) {
    GilbertElliottProcess a(10.0, 1.0, TimeFunction(0.01), TimeFunction(0.9), 99);
    GilbertElliottProcess b(10.0, 1.0, TimeFunction(0.01), TimeFunction(0.9), 99);
    for (int i = 0; i < 5000; i++) ASSERT_EQ(a.sampleLoss(i * 0.1), b.sampleLoss(i * 0.1));

    // Dump a in the middle of its trajectory, restore it, both continuations must be identical
    auto c = loadFromString<GilbertElliottProcess>(saveToString(a));
    for (int i = 5000; i < 10000; i++) ASSERT_EQ(a.sampleLoss(i * 0.1), c.sampleLoss(i * 0.1)) << i;

    // A different seed gives a different trajectory
    GilbertElliottProcess d(10.0, 1.0, TimeFunction(0.01), TimeFunction(0.9), 100);
    int differences = 0;
    for (int i = 0; i < 5000; i++) differences += (b.sampleLoss(500 + i * 0.1) != d.sampleLoss(500 + i * 0.1));
    EXPECT_GT(differences, 100);
}

TEST(GilbertElliott, FromJsonDefaultsAndValidation) {
    auto ge = GilbertElliottProcess::fromJson(json{{"mean_good_duration", 600}, {"mean_bad_duration", 2}}, 1);
    EXPECT_NEAR(ge.stationaryLossProbability(0.0), 2.0 / 602.0, 1e-12);
    EXPECT_THROW(GilbertElliottProcess::fromJson(json{{"mean_good_duration", 0}, {"mean_bad_duration", 2}}, 1), std::invalid_argument);
    EXPECT_THROW(GilbertElliottProcess::fromJson(json{{"mean_good_duration", 1}, {"mean_bad_duration", 2}, {"p_loss_bad", 1.5}}, 1), std::invalid_argument);
    EXPECT_THROW(GilbertElliottProcess::fromJson(json{{"mean_bad_duration", 2}}, 1), nlohmann::json::out_of_range);
}

// ---------------------------------------------------------------------------------------------------------------------
// OutageRepairProcess
// ---------------------------------------------------------------------------------------------------------------------

TEST(OutageRepair, TimeAverageAvailabilityMatchesMttfOverMttfPlusMttr) {
    // MTTF 1000 s, MTTR 100 s (lognormal repair): availability 1000/1100
    auto process = OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "exponential"}, {"mean", 1000.0}}},
        {"down_duration", {{"type", "lognormal"}, {"mean", 100.0}, {"stddev", 50.0}}}
    }, 31);
    EXPECT_NEAR(process.availability(0.0), 1000.0 / 1100.0, 1e-12);
    const double horizon = 2e6, dt = 0.5;
    long up = 0, total = 0;
    for (double t = 0; t < horizon; t += dt) {
        up += process.isUp(t);
        total++;
    }
    EXPECT_NEAR(static_cast<double>(up) / total, 1000.0 / 1100.0, 0.01);
}

TEST(OutageRepair, ScheduledFirstOutageAndNextTransition) {
    auto process = OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", 30.0}}},
        {"first_transition_at", 120.0}
    }, 2, 0.0);
    EXPECT_TRUE(process.isUp(0.0));
    EXPECT_TRUE(process.isUp(119.999));
    EXPECT_DOUBLE_EQ(process.nextTransitionAfter(0.0), 120.0);
    EXPECT_FALSE(process.isUp(120.0));
    EXPECT_FALSE(process.isUp(149.0));
    EXPECT_DOUBLE_EQ(process.nextTransitionAfter(120.0), 150.0);
    EXPECT_TRUE(process.isUp(150.0));
    EXPECT_TRUE(process.isUp(130.0) == false);  // back-step: state at 130 is still down
    EXPECT_GT(process.nextTransitionAfter(150.0), 150.0);
}

TEST(OutageRepair, FirstTransitionBeforeTheStartIsRejected) {
    // A process that takes effect at t = 50 cannot have its first transition at t = 30: the owning element would
    // schedule the availability check in the past
    json config = {
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", 30.0}}},
        {"first_transition_at", 30.0}
    };
    EXPECT_THROW(OutageRepairProcess::fromJson(config, 2, 50.0), std::invalid_argument);
    EXPECT_NO_THROW(OutageRepairProcess::fromJson(config, 2, 30.0));
    // A transition exactly at the start is an immediate outage
    auto process = OutageRepairProcess::fromJson(config, 2, 30.0);
    EXPECT_FALSE(process.isUp(30.0));
    EXPECT_GE(process.nextTransitionAfter(30.0), 30.0);
    EXPECT_TRUE(process.isUp(60.0));
}

TEST(OutageRepair, DegenerateDurationsCannotStallTheTrajectory) {
    // A zero repair time is rejected at construction
    EXPECT_THROW(OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "exponential"}, {"mean", 10.0}}},
        {"down_duration", {{"type", "fixed"}, {"value", 0.0}}}
    }, 1), std::invalid_argument);
    // A time-varying duration that reaches zero later is floored at kMinSojourn and the loop terminates
    auto process = OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "fixed"}, {"value", {{"type", "step"}, {"time", 5.0}, {"before", 1.0}, {"after", 0.0}}}}},
        {"down_duration", {{"type", "fixed"}, {"value", 1.0}}}
    }, 1);
    EXPECT_NO_THROW(process.isUp(100.0));
    EXPECT_GT(process.nextTransitionAfter(100.0), 100.0);
    // Far too many transitions in one query are refused instead of exhausting memory
    OutageRepairProcess fast(ShiftedDistribution::fixed(TwoStateTrajectory::kMinSojourn), ShiftedDistribution::fixed(TwoStateTrajectory::kMinSojourn), 2);
    EXPECT_THROW(fast.isUp(1e6), std::runtime_error);
}

TEST(OutageRepair, StartDownAndSerialisation) {
    auto process = OutageRepairProcess::fromJson(json{
        {"up_duration", {{"type", "weibull"}, {"scale", 500.0}, {"shape", 1.5}}},
        {"down_duration", {{"type", "gamma"}, {"mean", 60.0}, {"stddev", 30.0}}},
        {"start_up", false}
    }, 77, 10.0);
    EXPECT_FALSE(process.isUp(10.0));
    for (int i = 0; i < 2000; i++) process.isUp(10.0 + i);
    auto copy = loadFromString<OutageRepairProcess>(saveToString(process));
    for (int i = 2000; i < 20000; i++) ASSERT_EQ(process.isUp(10.0 + i * 0.7), copy.isUp(10.0 + i * 0.7)) << i;
}

// ---------------------------------------------------------------------------------------------------------------------
// Composition along a path
// ---------------------------------------------------------------------------------------------------------------------

TEST(Composition, SurvivalProbabilityOfIndependentElementsMultiplies) {
    // Three Gilbert-Elliott channels in series with different parameters and independent seeds
    std::vector<GilbertElliottProcess> path = {
        GilbertElliottProcess(50.0, 5.0, TimeFunction(0.0), TimeFunction(1.0), deriveSeed(42, "link_1")),
        GilbertElliottProcess(20.0, 1.0, TimeFunction(0.01), TimeFunction(0.8), deriveSeed(42, "node_2")),
        GilbertElliottProcess(100.0, 10.0, TimeFunction(0.0), TimeFunction(0.5), deriveSeed(42, "link_3")),
    };
    double expected_survival = 1.0;
    for (auto& p : path) expected_survival *= 1.0 - p.stationaryLossProbability(0.0);

    const int n = 1000000;
    int survived = 0;
    for (int i = 0; i < n; i++) {
        double t = i * 0.1;
        bool dropped = false;
        for (auto& p : path) {
            if (p.sampleLoss(t)) { dropped = true; break; }  // a drop anywhere drops the message (short-circuit as in the IFM)
            t += 0.05;                                        // each element adds latency before the next
        }
        survived += !dropped;
    }
    EXPECT_NEAR(static_cast<double>(survived) / n, expected_survival, 0.01);
}

TEST(Composition, PathDelayIsTheSumOfElementDelaysAndFifoHoldsEndToEnd) {
    std::vector<ShiftedDistribution> path = {
        ShiftedDistribution::lognormal(0.10, 0.03, 0.01),
        ShiftedDistribution::exponential(0.05),
        ShiftedDistribution::fixed(0.02),
    };
    std::vector<Rng> rngs = {Rng(1), Rng(2), Rng(3)};
    std::vector<FifoGuard> guards(3);
    double expected = 0;
    for (auto& d : path) expected += d.mean(0.0);

    const int n = 200000;
    double sum = 0;
    double last_arrival = -1;
    for (int i = 0; i < n; i++) {
        double t_sent = i * 0.001;  // 1000 msg/s, faster than the jitter: FIFO must act
        double t = t_sent;
        for (size_t k = 0; k < path.size(); k++) {
            t += path[k].sample(rngs[k], t);
            t = guards[k].enforce(t);
        }
        ASSERT_GE(t, last_arrival);  // end-to-end order preserved
        last_arrival = t;
        sum += t - t_sent;
    }
    // FIFO only delays messages, so the mean path delay is at least the sum of the element means
    EXPECT_GE(sum / n, expected * 0.99);
}

// ---------------------------------------------------------------------------------------------------------------------
// Relative times (RelativeTimes.h)
// ---------------------------------------------------------------------------------------------------------------------

#include "RelativeTimes.h"

TEST(RelativeTimes, AbsoluteConfigsAreUnchanged) {
    json absolute = {{"type", "fixed"}, {"delay", {{"type", "step"}, {"time", 10}, {"before", 0.1}, {"after", 1.0}}}};
    EXPECT_EQ(resolveRelativeTimes(absolute, 500.0), absolute);
    json explicit_false = absolute;
    explicit_false["relative_times"] = false;
    EXPECT_EQ(resolveRelativeTimes(explicit_false, 500.0), explicit_false);
}

TEST(RelativeTimes, InstantsAreShiftedDurationsAreNot) {
    json outage = {
        {"type", "outage_repair"}, {"relative_times", true}, {"first_transition_at", 5.0},
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", {{"type", "ramp"}, {"start", 0}, {"end", 60}, {"from", 10}, {"to", 30}}}}}
    };
    auto r = resolveRelativeTimes(outage, 200.0);
    EXPECT_FALSE(r.contains("relative_times"));
    EXPECT_DOUBLE_EQ(r["first_transition_at"].get<double>(), 205.0);
    EXPECT_DOUBLE_EQ(r["up_duration"]["mean"].get<double>(), 1e6);                    // a duration
    EXPECT_DOUBLE_EQ(r["down_duration"]["value"]["start"].get<double>(), 200.0);      // instants of a time function
    EXPECT_DOUBLE_EQ(r["down_duration"]["value"]["end"].get<double>(), 260.0);
    EXPECT_DOUBLE_EQ(r["down_duration"]["value"]["from"].get<double>(), 10.0);        // values are not times

    json drop = {{"type", "random"}, {"relative_times", true},
                 {"value", {{"type", "hold"}, {"times", {0, 30}}, {"values", {0.0, 0.5, 0.0}}}}};
    auto d = resolveRelativeTimes(drop, 42.0);
    EXPECT_EQ(d["value"]["times"], json({42.0, 72.0}));
    auto f = TimeFunction::fromJson(d["value"]);
    EXPECT_DOUBLE_EQ(f(41.0), 0.0);
    EXPECT_DOUBLE_EQ(f(50.0), 0.5);
    EXPECT_DOUBLE_EQ(f(80.0), 0.0);

    json periodic = {{"type", "fixed"}, {"relative_times", true},
                     {"delay", {{"type", "periodic"}, {"period", 10}, {"interpolation", "hold"}, {"times", {5}}, {"values", {0.1, 1.0}}}}};
    auto p = TimeFunction::fromJson(resolveRelativeTimes(periodic, 3.0)["delay"]);
    EXPECT_DOUBLE_EQ(p(3.0 + 2.0), 0.1);   // 2 s after activation: first half of the period
    EXPECT_DOUBLE_EQ(p(3.0 + 7.0), 1.0);   // 7 s after activation: second half
}
