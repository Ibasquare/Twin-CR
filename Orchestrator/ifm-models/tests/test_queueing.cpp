/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the queue delay function (issue #88, track B) against queueing theory, composition along IFM paths and
// deterministic flood scenarios. Fixed seeds, sample sizes and tolerances chosen so that the tests never flake.

#include "QueueDelayFunction.h"
#include "RelativeTimes.h"

#include <gtest/gtest.h>
#include <ser20/archives/binary.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

struct TestInfo : public InformationReceived {
    TestInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

std::shared_ptr<QueueDelay> makeQueue(const json& config, uint64_t seed = 1, double now = 0.0) {
    return QueueDelay::fromJson(resolveRelativeTimes(config, now), seed, now);
}

/** Poisson arrival times of rate 'rate' over 'n' messages. */
std::vector<double> poissonArrivals(double rate, size_t n, uint64_t seed) {
    Rng rng(seed);
    std::exponential_distribution<double> gap(rate);
    std::vector<double> times(n);
    double t = 0;
    for (auto& x : times) {
        t += gap(rng);
        x = t;
    }
    return times;
}

/** Mean sojourn (time_received - arrival) of messages pushed in order through 'q'; skips a warm-up. */
double meanSojourn(QueueDelay& q, const std::vector<double>& arrivals, size_t warmup = 5000) {
    double sum = 0;
    size_t count = 0;
    for (size_t i = 0; i < arrivals.size(); i++) {
        TestInfo info(arrivals[i]);
        bool lost = q.applyWithLoss(info);
        if (!lost && i >= warmup) {
            sum += info.time_received - arrivals[i];
            count++;
        }
    }
    return sum / static_cast<double>(count);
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

// ---------------------------------------------------------------------------------------------------------------------
// Server schedule
// ---------------------------------------------------------------------------------------------------------------------

TEST(ServerSchedule, InOrderIsLindleyAndIdleFragmentsAreUsed) {
    ServerSchedule s;
    ServerSchedule::Fragments f;
    // In order: plain FIFO
    EXPECT_DOUBLE_EQ(s.plan(0.0, 1.0, f), 1.0);
    s.commit(f);
    EXPECT_DOUBLE_EQ(s.plan(0.5, 1.0, f), 2.0);
    s.commit(f);
    EXPECT_EQ(s.periods(), 1u);  // contiguous periods merged: [0, 2)
    // A message committed in the future leaves a gap [2, 5)
    s.reserve(5.0, 6.0);
    EXPECT_EQ(s.periods(), 2u);
    // Out of order: a short message is served in the gap; a long one uses the gap then resumes after [5, 6)
    EXPECT_DOUBLE_EQ(s.plan(2.5, 1.0, f), 3.5);
    EXPECT_DOUBLE_EQ(s.plan(2.5, 3.0, f), 6.5);
    ASSERT_EQ(f.size(), 2u);
    EXPECT_DOUBLE_EQ(f[0].first, 2.5);
    EXPECT_DOUBLE_EQ(f[0].second, 5.0);
    EXPECT_DOUBLE_EQ(f[1].first, 6.0);
    EXPECT_DOUBLE_EQ(f[1].second, 6.5);
    s.commit(f);  // [0, 2) [2.5, 6.5)
    EXPECT_EQ(s.periods(), 2u);
    EXPECT_DOUBLE_EQ(s.busyUntil(), 6.5);
    s.forgetBefore(2.2);  // one stale period out of two: erased (batched pruning erases when half or more are stale)
    EXPECT_EQ(s.periods(), 1u);
}

TEST(ServerSchedule, PruningStaysCheapAtHighMessageRates) {
    // 2 million messages, each its own busy period (service 1 us, one message every 100 us), 60 s of history:
    // pruning must not be quadratic (this took minutes before batching)
    ServerSchedule s;
    ServerSchedule::Fragments f;
    for (int i = 0; i < 2000000; i++) {
        double t = i * 1e-4;
        s.plan(t, 1e-6, f);
        s.commit(f);
        s.forgetBefore(t - 60.0);
    }
    EXPECT_LE(s.periods(), 600000u + ServerSchedule::kPruneBatch);
}

// ---------------------------------------------------------------------------------------------------------------------
// Queueing theory
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueTheory, MM1MeanSojourn) {
    // lambda = 70/s, exponential service of mean 10 ms (mu = 100/s): T = 1 / (mu - lambda) = 33.3 ms
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    double t = meanSojourn(*q, poissonArrivals(70.0, 600000, 2));
    EXPECT_NEAR(t, 1.0 / 30.0, 0.04 / 30.0);
    EXPECT_NEAR(q->state(0.0)["utilisation"].get<double>(), 0.7, 0.01);
}

TEST(QueueTheory, MD1MeanSojournFromLinkRate) {
    // 100-byte messages on 80 kbit/s: deterministic service s = 10 ms; lambda = 70/s, rho = 0.7
    // Pollaczek-Khinchine: Wq = rho s / (2 (1 - rho)) = 11.67 ms, T = 21.67 ms
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 80000}, {"message_size_bytes", 100}});
    double t = meanSojourn(*q, poissonArrivals(70.0, 600000, 3));
    double expected = 0.01 + 0.7 * 0.01 / (2 * 0.3);
    EXPECT_NEAR(t, expected, 0.03 * expected);
}

TEST(QueueTheory, MMcErlangC) {
    // Two servers of mu = 100/s, lambda = 150/s (rho = 0.75)
    const double lambda = 150, mu = 100;
    const int c = 2;
    double a = lambda / mu, rho = a / c;
    double sum = 0, term = 1;
    for (int k = 0; k < c; k++) {
        if (k > 0) term *= a / k;
        sum += term;
    }
    double last = term * a / c / (1 - rho);  // a^c / (c! (1 - rho))
    double erlang_c = last / (sum + last);
    double expected = erlang_c / (c * mu - lambda) + 1 / mu;

    auto q = makeQueue(json{{"type", "queue"}, {"servers", 2}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    double t = meanSojourn(*q, poissonArrivals(lambda, 600000, 4));
    EXPECT_NEAR(t, expected, 0.04 * expected);
}

TEST(QueueTheory, MM1KBlockingProbability) {
    // K = 5 messages in the element, rho = 0.9: P_block = (1 - rho) rho^K / (1 - rho^(K+1))
    const double rho = 0.9;
    const int K = 5;
    double expected = (1 - rho) * std::pow(rho, K) / (1 - std::pow(rho, K + 1));
    auto q = makeQueue(json{{"type", "queue"}, {"max_queue_messages", K}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    auto arrivals = poissonArrivals(90.0, 400000, 5);
    size_t lost = 0;
    for (double a : arrivals) {
        TestInfo info(a);
        lost += q->applyWithLoss(info);
    }
    double p = static_cast<double>(lost) / static_cast<double>(arrivals.size());
    EXPECT_NEAR(p, expected, 0.05 * expected);
    EXPECT_EQ(q->dropped(), lost);
    EXPECT_EQ(q->served() + q->dropped(), arrivals.size());
}

// ---------------------------------------------------------------------------------------------------------------------
// Composition along paths
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueComposition, TandemDelaysAdd) {
    // Jackson / Burke: two exponential servers in series fed by Poisson traffic behave as independent M/M/1 queues
    auto q1 = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"propagation_delay", 0.002}}, 10);
    auto q2 = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.008}}}, {"propagation_delay", 0.003}}, 11);
    const double lambda = 60;
    auto arrivals = poissonArrivals(lambda, 600000, 12);
    double sum = 0;
    size_t count = 0;
    for (size_t i = 0; i < arrivals.size(); i++) {
        TestInfo info(arrivals[i]);
        q1->applyWithLoss(info);
        q2->applyWithLoss(info);
        if (i >= 5000) {
            sum += info.time_received - arrivals[i];
            count++;
        }
    }
    double expected = 1 / (100 - lambda) + 0.002 + 1 / (125 - lambda) + 0.003;
    EXPECT_NEAR(sum / count, expected, 0.04 * expected);
}

TEST(QueueComposition, SharedElementSlowsEveryPathThroughIt) {
    // Two sources (e.g. two RTUs) merging on one element (e.g. the ARP to SCADA link), mu = 100/s
    const double l1 = 30, l2 = 40;
    auto a1 = poissonArrivals(l1, 300000, 20), a2 = poissonArrivals(l2, 400000, 21);
    double horizon = std::min(a1.back(), a2.back());
    struct Msg { double t; int source; };
    std::vector<Msg> merged;
    for (double t : a1) if (t < horizon) merged.push_back({t, 1});
    for (double t : a2) if (t < horizon) merged.push_back({t, 2});
    std::sort(merged.begin(), merged.end(), [](const Msg& x, const Msg& y) { return x.t < y.t; });

    auto shared = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}}, 22);
    double sum[3] = {0, 0, 0};
    size_t n[3] = {0, 0, 0};
    for (size_t i = 0; i < merged.size(); i++) {
        TestInfo info(merged[i].t);
        shared->applyWithLoss(info);
        if (i >= 5000) {
            sum[merged[i].source] += info.time_received - merged[i].t;
            n[merged[i].source]++;
        }
    }
    double expected = 1 / (100 - l1 - l2);  // both sources see the total load (PASTA)
    EXPECT_NEAR(sum[1] / n[1], expected, 0.05 * expected);
    EXPECT_NEAR(sum[2] / n[2], expected, 0.05 * expected);

    // The same source alone would see much less delay: the shared state couples the paths
    auto alone = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}}, 23);
    double t_alone = meanSojourn(*alone, a1);
    EXPECT_NEAR(t_alone, 1 / (100 - l1), 0.05 / (100 - l1));
    EXPECT_GT(sum[1] / n[1], 2.0 * t_alone);
}

struct DisorderCase {
    double extra_delay;     // upstream delay of the second source (seconds)
    double mean_tolerance;  // relative tolerance on the mean sojourn against the exact queue
};

class OutOfOrder : public ::testing::TestWithParam<DisorderCase> {};

TEST_P(OutOfOrder, ArrivalsStayCloseToTheExactQueue) {
    // Half of the messages come from a source with 'extra' more upstream delay, so at the shared element they arrive
    // later than the order in which the IFM processes them (emission order). Service 10 ms, load 0.7.
    const double lambda_total = 70, service = 0.01, extra = GetParam().extra_delay;
    auto emissions = poissonArrivals(lambda_total, 400000, 30);
    Rng pick(31);
    std::bernoulli_distribution second(0.5);
    struct Msg { double emitted; double arrival; };
    std::vector<Msg> messages;
    for (double e : emissions) messages.push_back({e, second(pick) ? e + extra : e});

    // Exact FIFO queue: served in arrival order (event-driven reference)
    std::vector<size_t> order(messages.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t i, size_t j) { return messages[i].arrival < messages[j].arrival; });
    std::vector<double> exact(messages.size());
    double free_at = 0;
    for (size_t i : order) {
        double start = std::max(messages[i].arrival, free_at);
        free_at = start + service;
        exact[i] = free_at - messages[i].arrival;
    }

    // Naive Lindley in processing (emission) order
    std::vector<double> naive(messages.size());
    free_at = 0;
    for (size_t i = 0; i < messages.size(); i++) {
        double start = std::max(messages[i].arrival, free_at);
        free_at = start + service;
        naive[i] = free_at - messages[i].arrival;
    }

    // Queue delay function, fed in processing order
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", service}}}});
    std::vector<double> model(messages.size());
    for (size_t i = 0; i < messages.size(); i++) {
        TestInfo info(messages[i].arrival);
        q->applyWithLoss(info);
        model[i] = info.time_received - messages[i].arrival;
    }

    auto mean_abs_error = [&](const std::vector<double>& x) {
        double s = 0;
        for (size_t i = 0; i < x.size(); i++) s += std::abs(x[i] - exact[i]);
        return s / static_cast<double>(x.size());
    };
    double exact_mean = std::accumulate(exact.begin(), exact.end(), 0.0) / exact.size();
    double model_mean = std::accumulate(model.begin(), model.end(), 0.0) / model.size();
    double naive_mean = std::accumulate(naive.begin(), naive.end(), 0.0) / naive.size();

    // The mean stays within a few percent of the exact queue (committed reservations keep priority, which biases the
    // mean upwards by about 4 to 6 %), at least 5 times closer than processing-order FIFO; per message the service
    // order differs from the exact queue, the error is still well below the naive one.
    EXPECT_NEAR(model_mean, exact_mean, GetParam().mean_tolerance * exact_mean);
    EXPECT_GT(std::abs(naive_mean - exact_mean), 5.0 * std::abs(model_mean - exact_mean));
    EXPECT_LT(mean_abs_error(model), 0.6 * mean_abs_error(naive));
    RecordProperty("exact_mean_ms", std::to_string(exact_mean * 1e3));
    RecordProperty("model_mean_ms", std::to_string(model_mean * 1e3));
    RecordProperty("naive_mean_ms", std::to_string(naive_mean * 1e3));
    RecordProperty("model_mae_ms", std::to_string(mean_abs_error(model) * 1e3));
    RecordProperty("naive_mae_ms", std::to_string(mean_abs_error(naive) * 1e3));
}

// Measured on 400 000 messages, exact / model / processing-order FIFO mean sojourn:
//   30 ms of disorder (3 service times):    21.6 / 22.4 / 31.3 ms, per-message mean absolute error 6.8 vs 13.7 ms
//   200 ms of disorder (20 service times):  21.6 / 22.9 / 115.2 ms, per-message mean absolute error 10.2 vs 99.2 ms
INSTANTIATE_TEST_SUITE_P(Disorder, OutOfOrder, ::testing::Values(DisorderCase{0.03, 0.08}, DisorderCase{0.2, 0.08}));

TEST(QueueComposition, BurstIsSerialisedAtTheLinkRate) {
    // 35 measurements emitted at one instant on 64 kbit/s with 60-byte messages: 7.5 ms each, last one after 262.5 ms
    // (network calculus: a burst b on a rate-latency server R, T has delay at most b / R + T, reached here)
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"propagation_delay", 0.01}});
    double last = 0;
    for (int i = 0; i < 35; i++) {
        TestInfo info(100.0);
        q->applyWithLoss(info);
        EXPECT_NEAR(info.time_received - 100.0, (i + 1) * 0.0075 + 0.01, 1e-12);
        last = info.time_received;
    }
    EXPECT_NEAR(last - 100.0, 35 * 60 * 8 / 64000.0 + 0.01, 1e-12);
}

// ---------------------------------------------------------------------------------------------------------------------
// Fluid background load (flood, DoS)
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueFlood, BacklogGrowsDuringOverloadAndDrains) {
    // Flood at 120 % of capacity on [10, 20): backlog grows by 0.2 s per s, then drains at 1 s per s
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}},
                            {"background_load", {{"type", "hold"}, {"times", {10, 20}}, {"values", {0.0, 1.2, 0.0}}}}});
    auto delay_at = [&](double t) {
        TestInfo info(t);
        EXPECT_FALSE(q->applyWithLoss(info));
        return info.time_received - t;
    };
    EXPECT_NEAR(delay_at(5.0), 0.001, 1e-9);
    EXPECT_NEAR(delay_at(15.0), 1.0 + 0.001, 1e-9);
    EXPECT_NEAR(delay_at(20.0), 2.0 + 0.001, 1e-9);
    // FIFO: the message of t = 21 also waits for the one of t = 20, still queued behind the flood until 22
    EXPECT_NEAR(delay_at(21.0), 1.0 + 0.001 + 0.001, 1e-9);
    EXPECT_NEAR(delay_at(23.0), 0.001, 1e-9);
    EXPECT_NEAR(q->state(0.0)["background_backlog_seconds"].get<double>(), 0.0, 1e-12);

    // Below capacity a fluid creates no backlog (documented limit)
    auto calm = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}, {"background_load", 0.5}});
    TestInfo info(30.0);
    calm->applyWithLoss(info);
    EXPECT_NEAR(info.time_received - 30.0, 0.001, 1e-12);
}

TEST(QueueFlood, FullBufferLosesMessages) {
    // Buffer of 1.5 s of work: the flood fills it at t = 17.5; messages are lost until it drains below its capacity
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}, {"max_backlog_seconds", 1.5},
                            {"background_load", {{"type", "hold"}, {"times", {10, 20}}, {"values", {0.0, 1.2, 0.0}}}}});
    auto lost_at = [&](double t, double* delay = nullptr) {
        TestInfo info(t);
        bool lost = q->applyWithLoss(info);
        if (delay) *delay = info.time_received - t;
        return lost;
    };
    double d = 0;
    EXPECT_FALSE(lost_at(16.0, &d));
    EXPECT_NEAR(d, 1.2 + 0.001, 1e-9);
    EXPECT_TRUE(lost_at(18.0));   // backlog capped at 1.5: no room for the message
    EXPECT_TRUE(lost_at(19.9));
    EXPECT_FALSE(lost_at(20.5, &d));  // drained to 1.0
    EXPECT_NEAR(d, 1.0 + 0.001, 1e-9);
    EXPECT_EQ(q->dropped(), 2u);
}

TEST(QueueFlood, RelativeTimesShiftTheFloodToActivation) {
    // A trainer's live command at t = 300: flood at 150 % for 4 s starting 1 s after activation
    json config = {{"type", "queue"}, {"relative_times", true}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}},
                   {"background_load", {{"type", "hold"}, {"times", {1, 5}}, {"values", {0.0, 1.5, 0.0}}}}};
    auto q = makeQueue(config, 1, 300.0);
    TestInfo before(300.9), after(305.0);
    q->applyWithLoss(before);
    q->applyWithLoss(after);
    EXPECT_NEAR(before.time_received - 300.9, 0.001, 1e-9);
    EXPECT_NEAR(after.time_received - 305.0, 2.0 + 0.001, 1e-9);  // 4 s at +0.5 s per s
}

// ---------------------------------------------------------------------------------------------------------------------
// Configuration, reproducibility, serialisation
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueConfig, RejectsInvalidConfigurations) {
    EXPECT_THROW(makeQueue(json{{"type", "queue"}}), std::invalid_argument);  // no service
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"service_time", 0.01}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 0}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"servers", 0}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"servers", 2}, {"background_load", 1.2}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"max_backlog_seconds", 0}}), std::invalid_argument);
}

TEST(QueueConfig, SameSeedSameTrajectoryAndDumpRestoreContinues) {
    json config = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 20},
                   {"background_load", {{"type", "hold"}, {"times", {100, 110}}, {"values", {0.0, 1.3, 0.0}}}}};
    auto a = makeQueue(config, 77), b = makeQueue(config, 77);
    auto arrivals = poissonArrivals(80.0, 40000, 78);
    for (size_t i = 0; i < 20000; i++) {
        TestInfo x(arrivals[i]), y(arrivals[i]);
        ASSERT_EQ(a->applyWithLoss(x), b->applyWithLoss(y));
        ASSERT_DOUBLE_EQ(x.time_received, y.time_received);
    }
    std::shared_ptr<DelayFunction> base = a;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (size_t i = 20000; i < arrivals.size(); i++) {
        TestInfo x(arrivals[i]), y(arrivals[i]);
        ASSERT_EQ(a->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_DOUBLE_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_EQ(a->state(0.0), restored->state(0.0));
}
