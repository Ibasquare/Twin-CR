/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the contingency patterns that come in bursts, on a schedule, with a stall or with a recovery.
// The registry and the models are linked in, so every pattern is expanded and built exactly as the orchestrator does.

#include "ContingencyPatterns.h"
#include "FunctionRegistry.h"
#include "QueueDelayFunction.h"
#include "StochasticProcesses.h"

#include <gtest/gtest.h>
#include <ser20/archives/binary.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

struct TestInfo : public InformationReceived {
    TestInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    TestInfo(double arrival, double sent) : InformationReceived("TM_1", Value(1.0), sent, "SCADA", {}, "topic", std::nullopt, arrival) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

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

std::shared_ptr<QueueDelay> makeQueue(const json& config, uint64_t seed = 1, double now = 0.0) {
    return std::dynamic_pointer_cast<QueueDelay>(DelayFunctionRegistry::get().create(config, FunctionContext{seed, now}));
}

double delayAt(DelayFunction& q, double t, bool* lost = nullptr) {
    TestInfo info(t);
    bool l = q.applyWithLoss(info);
    if (lost) *lost = l;
    return info.time_received - t;
}

/** Send 'command' to the queue at 'now', as the element does, and keep the description it leaves. */
void sendCommand(QueueDelay& q, json& description, json command, double now) {
    ASSERT_TRUE(q.reconfigure(command, description, now, true));
    description = std::move(command);
}

json pattern(const char* name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

/** What a refused drop or queue pattern says. */
std::string refusal(const json& p, bool as_drop = false, const json& description = {{"type", "queue"}, {"link_rate_bps", 256000}}) {
    try {
        if (as_drop) makeDrop(p);
        else expandQueuePattern(p, description, 0.0);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

bool contains(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

double before(double t) {
    return std::nextafter(t, -std::numeric_limits<double>::infinity());
}

struct BatchStats {
    size_t sent = 0, lost = 0;
    double sum = 0, largest = 0;
    double mean() const { return sum / static_cast<double>(sent - lost); }
};

/** 'per_step' messages at each integer instant of [from, to), as the orchestrator emits a coupling step. */
BatchStats feedBatches(DelayFunction& q, int per_step, int from, int to) {
    BatchStats stats;
    for (int t = from; t < to; t++) {
        for (int i = 0; i < per_step; i++) {
            TestInfo info(static_cast<double>(t));
            stats.sent++;
            if (q.applyWithLoss(info)) {
                stats.lost++;
                continue;
            }
            const double delay = info.time_received - t;
            stats.sum += delay;
            stats.largest = std::max(stats.largest, delay);
        }
    }
    return stats;
}

// 60-byte messages on 256 kbit/s: 1.875 ms each, 5 ms of propagation, a buffer of 2 s of work
const double kService = 60 * 8.0 / 256000;
const json kLink = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}, {"max_backlog_seconds", 2.0}};
// 60-byte messages on 48 kbit/s: 10 ms each; 70 per second is a utilisation of 0.7
const json kSteadyLink = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"offered_messages_per_second", 70}, {"max_backlog_seconds", 0.71}};
const double kSteadySojourn = 0.01 + 0.7 * 0.01 / 0.6;  // Pollaczek-Khinchine, constant service

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Pulsed flood
// ---------------------------------------------------------------------------------------------------------------------

TEST(PulsedFlood, ExpandsToOneBurstPerPeriodUntilTheEnd) {
    // Sent at t = 100: from t = 105 for 25 s, 2.5 s of flood at 4 times the capacity every 10 s
    const json update = expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.25}, {"intensity", 4}, {"delay", 5}, {"duration", 25}}), kLink, 100.0);
    EXPECT_EQ(update.at("background_load"), json({{"type", "hold"}, {"times", {105.0, 107.5, 115.0, 117.5, 125.0, 127.5}}, {"values", {0.0, 4.0, 0.0, 4.0, 0.0, 4.0, 0.0}}}));
    // Nothing else of the queue changes; the load to give back at a "clear" is recorded: none
    EXPECT_EQ(update.at("_nominal"), json({{"background_load", nullptr}}));
    EXPECT_EQ(update.size(), 2u);
    // The end cuts the last burst
    const json cut = expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.25}, {"intensity", 4}, {"duration", 21}}), kLink, 100.0);
    EXPECT_EQ(cut.at("background_load").at("times"), json({100.0, 102.5, 110.0, 112.5, 120.0, 121.0}));
    // A duration that is a whole number of periods does not start one more burst
    const json whole = expandQueuePattern(pattern("pulsed_flood", {{"period", 0.1}, {"duration", 1}}), kLink, 100.0008);
    EXPECT_EQ(whole.at("background_load").at("times").size(), 20u);
    // Defaults: half of the period at 3 times the capacity, no ramp; alias pulsed_ddos
    const json defaults = expandQueuePattern(pattern("pulsed_ddos", {{"period", 4}, {"duration", 4}}), kLink, 0.0);
    EXPECT_EQ(defaults.at("background_load"), json({{"type", "hold"}, {"times", {0.0, 2.0}}, {"values", {0.0, 3.0, 0.0}}}));
}

TEST(PulsedFlood, ARampMakesEveryBurstRise) {
    const json update = expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.5}, {"intensity", 2}, {"ramp", 1}, {"duration", 20}}), kLink, 50.0);
    const auto load = TimeFunction::fromJson(update.at("background_load"));
    EXPECT_EQ(update.at("background_load").at("type"), "linear");
    for (double start : {50.0, 60.0}) {
        EXPECT_DOUBLE_EQ(load(start), 0.0);
        EXPECT_NEAR(load(start + 0.5), 1.0, 1e-12);
        EXPECT_DOUBLE_EQ(load(start + 1.0), 2.0);
        EXPECT_DOUBLE_EQ(load(start + 4.9), 2.0);
        EXPECT_DOUBLE_EQ(load(before(start + 5.0)), 2.0);
        EXPECT_DOUBLE_EQ(load(start + 5.0), 0.0);
        EXPECT_DOUBLE_EQ(load(start + 7.0), 0.0);
    }
    EXPECT_DOUBLE_EQ(load(49.0), 0.0);
    EXPECT_DOUBLE_EQ(load(70.0), 0.0);
    EXPECT_DOUBLE_EQ(load.settledAfter(), 65.0);
    // A ramp as long as the burst: a triangle; an end that cuts the ramp stops it where it is
    const auto triangle = TimeFunction::fromJson(expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.5}, {"intensity", 2}, {"ramp", 5}, {"duration", 12}}), kLink, 0.0).at("background_load"));
    EXPECT_NEAR(triangle(2.5), 1.0, 1e-12);
    EXPECT_NEAR(triangle(before(5.0)), 2.0, 1e-12);
    EXPECT_DOUBLE_EQ(triangle(5.0), 0.0);
    EXPECT_NEAR(triangle(11.0), 0.4, 1e-12);
    EXPECT_NEAR(triangle(before(12.0)), 0.8, 1e-12);
    EXPECT_DOUBLE_EQ(triangle(12.0), 0.0);
}

TEST(PulsedFlood, WithoutADurationItRepeatsUntilCleared) {
    const json update = expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.25}, {"intensity", 4}}), kLink, 100.0);
    EXPECT_EQ(update.at("background_load"), json({{"type", "periodic"}, {"period", 10.0}, {"phase", 100.0}, {"interpolation", "hold"}, {"times", {0.0, 2.5}}, {"values", {0.0, 4.0, 0.0}}}));
    const auto load = TimeFunction::fromJson(update.at("background_load"));
    for (int k : {0, 1, 7, 1000}) {
        EXPECT_DOUBLE_EQ(load(100.0 + 10.0 * k + 1.0), 4.0) << k;
        EXPECT_DOUBLE_EQ(load(100.0 + 10.0 * k + 3.0), 0.0) << k;
    }
    const auto ramped = TimeFunction::fromJson(expandQueuePattern(pattern("pulsed_flood", {{"period", 10}, {"duty", 0.5}, {"intensity", 2}, {"ramp", 1}}), kLink, 100.0).at("background_load"));
    for (int k : {0, 3}) {
        EXPECT_NEAR(ramped(100.0 + 10.0 * k + 0.5), 1.0, 1e-9) << k;
        EXPECT_NEAR(ramped(100.0 + 10.0 * k + 3.0), 2.0, 1e-9) << k;
        EXPECT_NEAR(ramped(100.0 + 10.0 * k + 6.0), 0.0, 1e-9) << k;
    }
}

TEST(PulsedFlood, IsExactlyTheLoadItStandsFor) {
    auto by_pattern = makeQueue(kLink), by_hand = makeQueue(kLink);
    json sent = pattern("pulsed_flood", {{"period", 10}, {"duty", 0.5}, {"intensity", 3}, {"delay", 5}, {"duration", 30}});
    json update = {{"type", "queue"}, {"update", true},
                   {"background_load", {{"type", "hold"}, {"times", {40.0, 45.0, 50.0, 55.0, 60.0, 65.0}}, {"values", {0.0, 3.0, 0.0, 3.0, 0.0, 3.0, 0.0}}}}};
    for (int i = 0; i < 350; i++) ASSERT_EQ(delayAt(*by_pattern, i * 0.1), delayAt(*by_hand, i * 0.1));
    ASSERT_TRUE(by_pattern->reconfigure(sent, kLink, 35.0, true));
    ASSERT_TRUE(by_hand->reconfigure(update, kLink, 35.0, true));
    // What the element now records as its description: the same load, and the load to give back at a "clear"
    EXPECT_EQ(sent.at("_nominal"), json({{"background_load", nullptr}}));
    EXPECT_EQ(sent.at("_added"), json({"background_load"}));
    sent.erase("_nominal");
    sent.erase("_added");
    EXPECT_EQ(sent, update);
    for (int i = 350; i < 900; i++) {
        // every third message arrives 30 ms late, behind the next one
        const double t = i * 0.1 + (i % 3 == 0 ? 0.13 : 0.0);
        bool lost_a = false, lost_b = false;
        const double a = delayAt(*by_pattern, t, &lost_a), b = delayAt(*by_hand, t, &lost_b);
        ASSERT_EQ(a, b) << i;
        ASSERT_EQ(lost_a, lost_b) << i;
    }
}

TEST(PulsedFlood, FillsTheBufferInEveryBurstAndDrainsInEveryGap) {
    // Reference: the backlog of the flood grows at (intensity - 1) seconds per second in a burst, up to the buffer, and
    // falls at one second per second in a gap; a message waits for it, then for the messages ahead of it.
    const double from = 40.0, to = 70.0, period = 10.0, burst = 5.0, intensity = 3.0, buffer = 2.0;
    auto backlog = [&](double t) {
        if (t < from) return 0.0;
        const double start = from + std::floor((std::min(t, to) - from) / period) * period;  // of the burst at or before t
        const double end = std::min(start + burst, to);
        const double at_end = std::min(buffer, (intensity - 1.0) * (end - start));
        return t < end ? std::min(buffer, (intensity - 1.0) * (t - start)) : std::max(0.0, at_end - (t - end));
    };
    json description = kLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", period}, {"duty", burst / period}, {"intensity", intensity}, {"delay", 5}, {"duration", 30}}), 35.0);
    int lost_count = 0, lost_reference = 0, lost_in_gaps = 0;
    double previous_departure = 0.0;
    for (int i = 350; i < 900; i++) {
        const double t = i * 0.1;
        bool lost = false;
        const double delay = delayAt(*q, t, &lost);
        const double departure = std::max(t + backlog(t), previous_departure) + kService;
        const bool lost_expected = departure - t > buffer;
        if (!lost_expected) previous_departure = departure;
        lost_count += lost;
        lost_reference += lost_expected;
        const double in_period = std::fmod(t - from, period);
        if (t >= from && t < to + 5.0 && in_period > burst + buffer + 0.05) {
            lost_in_gaps += lost;
            EXPECT_NEAR(delay, kService + 0.005, 1e-9) << t;  // 2 s after the burst the queue is empty again
        }
        // one fluid step of the queue (10 ms) at each end of a burst, at 3 times the capacity
        if (!lost && !lost_expected) {
            EXPECT_NEAR(delay, departure - t + 0.005, 0.035) << t;
        }
    }
    EXPECT_GT(lost_count, 3 * 35);             // 4 s of each 5 s burst find the buffer full
    EXPECT_NEAR(lost_count, lost_reference, 4);
    EXPECT_EQ(lost_in_gaps, 0);
    EXPECT_NEAR(delayAt(*q, 95.0), kService + 0.005, 1e-9);   // and it is over by itself
    EXPECT_TRUE(q->state(95.0).contains("background_backlog_seconds"));
}

TEST(PulsedFlood, EndsWhileItsBacklogIsStillQueued) {
    json description = kLink;
    auto q = makeQueue(description);
    // One burst of 4 s at twice the capacity, cut after 1.5 s: 1.5 s of backlog are left at the end
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 8}, {"duty", 0.5}, {"intensity", 2}, {"duration", 1.5}}), 10.0);
    EXPECT_NEAR(delayAt(*q, 11.0), 1.0 + kService + 0.005, 0.02);
    EXPECT_NEAR(delayAt(*q, 11.5), 1.5 + kService + 0.005, 0.02);
    EXPECT_NEAR(delayAt(*q, 12.0), 1.0 + kService + 0.005 + kService, 0.02);   // behind the message of t = 11.5
    EXPECT_NEAR(delayAt(*q, 13.5), kService + 0.005, 1e-9);
    // "clear" in the middle of a burst: the flood stops, what it left drains
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 8}, {"duty", 0.5}, {"intensity", 2}}), 20.0);
    EXPECT_NEAR(delayAt(*q, 21.0), 1.0 + kService + 0.005, 0.02);
    sendCommand(*q, description, pattern("clear"), 21.0);
    EXPECT_FALSE(description.contains("background_load"));
    EXPECT_NEAR(delayAt(*q, 21.5), 0.5 + kService + 0.005 + kService, 0.02);
    EXPECT_NEAR(delayAt(*q, 23.0), kService + 0.005, 1e-9);
    EXPECT_NEAR(delayAt(*q, 29.0), kService + 0.005, 1e-9);   // no second burst
}

TEST(PulsedFlood, OnASteadyStateQueueIsSimulatedThenBack) {
    json description = kSteadyLink;
    auto q = makeQueue(description);
    EXPECT_EQ(feedBatches(*q, 70, 0, 10).lost, 0u);
    EXPECT_EQ(q->state(9.0).at("mode"), "steady_state");
    // Bursts of 4 s at 250 % every 10 s, from t = 10 to t = 40
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 10}, {"duty", 0.4}, {"intensity", 2.5}, {"duration", 30}}), 10.0);
    EXPECT_GT(feedBatches(*q, 70, 10, 14).lost, 0u);  // the 0.71 s buffer is full within half a second
    EXPECT_EQ(q->state(13.0).at("mode"), "simulated");
    feedBatches(*q, 70, 14, 19);
    EXPECT_EQ(feedBatches(*q, 70, 19, 20).lost, 0u);  // a gap: the element is still simulated, the batch of a step is queued
    EXPECT_EQ(q->state(19.0).at("mode"), "simulated");
    EXPECT_GT(feedBatches(*q, 70, 20, 40).lost, 0u);
    feedBatches(*q, 70, 40, 50);                      // over by itself; what it left drains
    const auto after = feedBatches(*q, 70, 50, 150);
    EXPECT_EQ(q->state(149.0).at("mode"), "steady_state");
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kSteadySojourn, 0.05 * kSteadySojourn);
    // Without a duration: until the clear
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 10}, {"duty", 0.4}, {"intensity", 2.5}}), 150.0);
    feedBatches(*q, 70, 150, 400);
    EXPECT_EQ(q->state(399.0).at("mode"), "simulated");
    EXPECT_GT(feedBatches(*q, 70, 400, 404).lost, 0u);
    sendCommand(*q, description, pattern("clear"), 404.0);
    feedBatches(*q, 70, 404, 420);
    const auto cleared = feedBatches(*q, 70, 420, 520);
    EXPECT_EQ(q->state(519.0).at("mode"), "steady_state");
    EXPECT_EQ(cleared.lost, 0u);
    EXPECT_NEAR(cleared.mean(), kSteadySojourn, 0.05 * kSteadySojourn);
}

TEST(PulsedFlood, DumpAndRestoreBetweenTwoBurstsContinuesIdentically) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_backlog_seconds", 1.0}};
    auto q = makeQueue(description, 5);
    for (int i = 0; i < 500; i++) delayAt(*q, i * 0.02);
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 6}, {"duty", 0.5}, {"intensity", 1.8}, {"ramp", 1}, {"duration", 30}}), 10.0);
    for (int i = 500; i < 700; i++) delayAt(*q, i * 0.02);   // until t = 14: the first burst is over
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (int i = 700; i < 3000; i++) {
        TestInfo x(i * 0.02), y(i * 0.02);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_GT(q->dropped(), 0u);
    EXPECT_EQ(q->state(60.0), restored->state(60.0));
}

TEST(PulsedFlood, InvalidParametersAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood")), "give the 'period'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 0}})), "'period' must be positive"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"duty", 1}})), "'duty'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"duty", 1}})), "'ddos'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"duty", 0}})), "'duty'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"intensity", 0}})), "'intensity'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"ramp", 6}})), "'ramp'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"ramp", -1}})), "'ramp'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"duty_cycle", 0.5}})), "unknown parameter 'duty_cycle' (delay, duration, period, duty, intensity, ramp)"));
    // A burst or a gap shorter than the integration step of the flood cannot be represented
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 0.015}})), "'fluid_step'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 1}, {"duty", 0.995}})), "'fluid_step'"));
    EXPECT_EQ(refusal(pattern("pulsed_flood", {{"period", 0.015}}), false, {{"type", "queue"}, {"link_rate_bps", 256000}, {"fluid_step", 0.001}}), "");
    // Too many bursts to list, and a later start without an end
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 1}, {"duration", 3600}})), "at most 1000"));
    EXPECT_EQ(refusal(pattern("pulsed_flood", {{"period", 1}, {"duration", 1000}})), "");
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}, {"delay", 5}})), "'duration'"));
    // Sent in the wrong place
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 10}}), true), "send it as \"delay_function\""));
    EXPECT_TRUE(contains(refusal(pattern("meteor")), "pulsed_flood"));  // the list of an unknown pattern names it
}

TEST(SlowRamp, DdosAlreadyGivesALongRampWithAPlateauAndAnEnd) {
    // 10 minutes of ramp to 120 % of the capacity, a plateau, and the end 30 minutes after the start
    const json update = expandQueuePattern(pattern("ddos", {{"intensity", 1.2}, {"ramp", 600}, {"duration", 1800}}), kLink, 1000.0);
    const auto load = TimeFunction::fromJson(update.at("background_load"));
    EXPECT_DOUBLE_EQ(load(1000.0), 0.0);
    EXPECT_NEAR(load(1300.0), 0.6, 1e-12);
    EXPECT_DOUBLE_EQ(load(1600.0), 1.2);
    EXPECT_DOUBLE_EQ(load(2799.0), 1.2);
    EXPECT_DOUBLE_EQ(load(2800.0), 0.0);
    EXPECT_DOUBLE_EQ(load.settledAfter(), 2800.0);
    // The ramp takes at most half of the duration
    const auto capped = TimeFunction::fromJson(expandQueuePattern(pattern("ddos", {{"intensity", 1.2}, {"ramp", 600}, {"duration", 800}}), kLink, 1000.0).at("background_load"));
    EXPECT_DOUBLE_EQ(capped(1400.0), 1.2);
}

// ---------------------------------------------------------------------------------------------------------------------
// Stall with buffering
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/**
 * Plain reference of a single FIFO server that serves nothing during [from, to) and keeps what it receives, for
 * messages given in order of arrival: a message that arrives during the stall is served from its end on, behind the
 * messages ahead of it; one that leaves the server during the stall is delivered at its end.
 */
struct StalledServer {
    double from, to, service, propagation;
    size_t max_messages = 0;  // in the element, waiting or in service; 0: no limit
    std::vector<std::pair<double, double>> accepted = {};  // arrival, departure

    /** Delivery time, or a negative number when the message is lost. */
    double deliver(double arrival) {
        if (max_messages > 0) {
            size_t in_element = 0;
            for (const auto& [a, d] : accepted) in_element += a <= arrival && d > arrival;
            if (in_element >= max_messages) return -1.0;
        }
        double start = std::max(arrival, accepted.empty() ? arrival : accepted.back().second);
        if (arrival >= from && arrival < to) start = std::max(start, to);
        const double departure = start + service;
        accepted.emplace_back(arrival, departure);
        return (departure >= from && departure < to ? to : departure) + propagation;
    }
};

const json kPlainLink = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};

}  // namespace

TEST(Stall, ASmallCapacityFactorIsNotAStall) {
    // degraded_capacity gives every message that arrives in the window a service time divided by the factor: with a
    // thousandth of the capacity for 10 s, a message of t = 12 is served for 1.875 s and the next ones queue behind it
    // at that pace, long after the window. Nothing is delivered together at the end, so a stall is a pattern of its own.
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.001}, {"duration", 10}}), 10.0);
    EXPECT_NEAR(delayAt(*q, 12.0), 1000 * kService + 0.005, 1e-9);
    EXPECT_NEAR(delayAt(*q, 12.5), 0.5 + 2 * 1000 * kService + 0.005 - 1.0, 1e-9);   // behind the first one
    for (int i = 0; i < 10; i++) delayAt(*q, 13.0 + 0.5 * i);
    EXPECT_GT(delayAt(*q, 19.9), 10.0);   // 12 messages of the window: 22.5 s of service, far beyond its end at t = 20
}

TEST(Stall, HoldsWhatArrivesAndDeliversItFromTheEndOn) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    StalledServer reference{40.0, 50.0, kService, 0.005};
    for (int i = 0; i < 350; i++) ASSERT_NEAR(delayAt(*q, i * 0.1 + 0.05), kService + 0.005, 1e-12);
    // Sent at t = 35: from t = 40, nothing is forwarded for 10 s
    sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 10}}), 35.0);
    double previous = 0.0;
    int held = 0;
    for (int i = 350; i < 700; i++) {
        const double t = i * 0.1 + 0.05;
        bool lost = false;
        const double received = t + delayAt(*q, t, &lost);
        ASSERT_FALSE(lost) << t;   // no buffer limit: everything is kept
        EXPECT_NEAR(received, reference.deliver(t), 1e-6) << t;
        EXPECT_FALSE(received >= 40.0 && received < 50.0 + 0.005) << t;   // nothing comes out during the stall
        EXPECT_GT(received, previous) << t;                               // and the order is kept
        previous = received;
        held += t >= 40.0 && t < 50.0;
    }
    EXPECT_EQ(held, 100);
    EXPECT_NEAR(delayAt(*q, 39.99, nullptr), kService + 0.005, 1e-12);   // an arrival before the stall, processed late, is not held
    EXPECT_TRUE(q->state(45.0).contains("background_backlog_seconds"));
}

TEST(Stall, AMessageBeingServedOrArrivingAsItStartsIsHeldToo) {
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};   // 10 ms per message
    auto q = makeQueue(description);
    // Sent at t = 9 for t = 10. A batch of 50 messages arrives 0.195 s before the stall: 31 are still waiting when it starts
    sendCommand(*q, description, pattern("stall", {{"delay", 1}, {"duration", 5}}), 9.0);
    std::vector<double> received;
    for (int i = 0; i < 50; i++) received.push_back(9.805 + delayAt(*q, 9.805));
    // A batch at the very instant of the start, and one in the middle
    for (int i = 0; i < 20; i++) received.push_back(10.0 + delayAt(*q, 10.0));
    for (int i = 0; i < 20; i++) received.push_back(12.0 + delayAt(*q, 12.0));
    for (size_t i = 0; i < received.size(); i++) {
        if (i < 19) {
            EXPECT_NEAR(received[i], 9.805 + 0.01 * (i + 1), 1e-9) << i;   // left before the stall
        } else {
            EXPECT_GE(received[i], 15.0) << i;
        }
        if (i > 0) {
            EXPECT_GT(received[i], received[i - 1]) << i;                  // in order
        }
    }
    EXPECT_LT(received[69], 15.0 + 1e-4);                        // those that were being served come out together at the end
    EXPECT_NEAR(received[70], 15.0 + 0.01, 1e-6);                // those that arrived during the stall are then served in turn
    EXPECT_NEAR(received[89], 15.0 + 0.2, 1e-6);
}

TEST(Stall, AStartBetweenTwoStepsOfTheQueueStillEndsAtTheEnd) {
    // The command and the start fall anywhere between the integration steps of the queue (10 ms)
    for (const double buffer : {0.0, 2.0}) {
        json description = buffer > 0 ? kLink : kPlainLink;
        auto q = makeQueue(description);
        const double now = 35.0037, from = now + 4.9981, to = from + 10.0;
        StalledServer reference{from, to, kService, 0.005};
        sendCommand(*q, description, pattern("stall", {{"delay", 4.9981}, {"duration", 10}}), now);
        int kept = 0;
        double previous = 0.0;
        for (int i = 5010; i < 9000; i++) {
            const double t = i * 0.007;
            bool lost = false;
            const double received = t + delayAt(*q, t, &lost);
            if (buffer > 0 && t >= from && t < to) {
                // A message that arrives more than the buffer before the end is lost. The backlog that stands for the
                // stall rises over one step of the queue, so the 2 or 3 messages of its first two steps are kept, and
                // it leaves the buffer on a step, so 2 around that instant may differ
                if (t > from + 0.02 && std::abs(to - buffer - t) > 0.02) {
                    ASSERT_EQ(lost, t < to - buffer) << t;
                }
                if (lost) continue;
                kept++;
            } else {
                ASSERT_FALSE(lost) << t;
            }
            if (t + kService >= from) {
                ASSERT_FALSE(received < to + 0.005) << t;   // nothing leaves the server during the stall
            }
            ASSERT_GT(received, previous) << t;
            previous = received;
            // the 2 or 3 messages of the first step of the stall are delivered at its end without being served after it
            if (buffer == 0) {
                ASSERT_NEAR(received, reference.deliver(t), 3 * kService + 1e-6) << t;
            }
        }
        if (buffer > 0) {
            EXPECT_NEAR(kept, 2.0 / 0.007, 5);
        }
        EXPECT_NEAR(delayAt(*q, 63.5), kService + 0.005, 1e-9) << buffer;
    }
}

TEST(Stall, LongerThanTheBufferItStartsToKeepMessagesExactlyOneBufferBeforeItsEnd) {
    // The start, the end and the instant one buffer before the end all fall between two integration steps of the queue.
    // A lone message in the last 2 s of the stall (the buffer) waits for the end and nothing more
    for (const double arrival : {48.2, 49.0, 49.9}) {
        json description = kLink;
        auto q = makeQueue(description);
        const double now = 35.0037, from = now + 4.9981, to = from + 10.0;
        sendCommand(*q, description, pattern("stall", {{"delay", 4.9981}, {"duration", 10}}), now);
        bool lost = false;
        EXPECT_NEAR(arrival + delayAt(*q, arrival, &lost), to + kService + 0.005, 1e-9) << arrival;
        EXPECT_FALSE(lost) << arrival;
        EXPECT_NEAR(delayAt(*q, 50.5), kService + 0.005, 1e-9) << arrival;
    }
    // One that arrives earlier would wait longer than the buffer: it is lost
    json description = kLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"delay", 4.9981}, {"duration", 10}}), 35.0037);
    bool lost = false;
    delayAt(*q, 47.9, &lost);
    EXPECT_TRUE(lost);
}

TEST(Stall, KeepsMessagesUpToTheBufferAndLosesTheRest) {
    json description = kPlainLink;
    description["max_queue_messages"] = 30;
    auto q = makeQueue(description);
    StalledServer reference{40.0, 50.0, kService, 0.005, 30};
    sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 10}}), 35.0);
    int lost_count = 0;
    for (int i = 350; i < 700; i++) {
        const double t = i * 0.1 + 0.05;
        bool lost = false;
        const double received = t + delayAt(*q, t, &lost);
        const double expected = reference.deliver(t);
        ASSERT_EQ(lost, expected < 0) << t;
        if (!lost) {
            EXPECT_NEAR(received, expected, 1e-6) << t;
        }
        lost_count += lost;
    }
    EXPECT_EQ(lost_count, 70);   // 100 messages arrive during the stall, the buffer keeps 30
}

TEST(Stall, WithABufferInSecondsTheWaitForTheEndCounts) {
    // 2 s of buffer, a stall of 10 s: a message that would wait more than the buffer for the end of the stall is lost
    json description = kLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 10}}), 35.0);
    int kept = 0;
    for (int i = 350; i < 700; i++) {
        const double t = i * 0.1 + 0.05;
        bool lost = false;
        const double received = t + delayAt(*q, t, &lost);
        if (t < 40.0 || t > 50.0) {
            EXPECT_FALSE(lost) << t;
        } else {
            // the 2 s also hold the messages kept ahead and the service of this one
            const bool fits = 50.0 - t + (kept + 1) * kService <= 2.0;
            EXPECT_EQ(lost, !fits) << t;
            if (!lost) {
                EXPECT_NEAR(received, 50.0 + (kept + 1) * kService + 0.005, 1e-6) << t;
                kept++;
            }
        }
    }
    EXPECT_EQ(kept, 20);
    // A stall that fits in the buffer loses nothing
    json fitting = kLink;
    auto short_stall = makeQueue(fitting);
    sendCommand(*short_stall, fitting, pattern("stall", {{"duration", 1.5}}), 10.0);
    for (int i = 100; i < 150; i++) {
        bool lost = false;
        delayAt(*short_stall, i * 0.1 + 0.05, &lost);
        EXPECT_FALSE(lost) << i;
    }
}

TEST(Stall, ClearGivesTheDescriptionBackButDoesNotShortenTheStall) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"duration", 10}}), 20.0);
    EXPECT_EQ(description.at("_nominal").at("propagation_delay"), 0.005);
    EXPECT_NEAR(22.0 + delayAt(*q, 22.0), 30.0 + kService + 0.005, 1e-6);
    sendCommand(*q, description, pattern("clear"), 24.0);
    EXPECT_EQ(description, kPlainLink);
    // The message held keeps its delivery time, and the next ones wait behind it
    EXPECT_NEAR(26.0 + delayAt(*q, 26.0), 30.0 + 2 * kService + 0.005, 1e-6);
    EXPECT_NEAR(delayAt(*q, 31.0), kService + 0.005, 1e-9);
}

TEST(Stall, OnASteadyStateQueueIsSimulatedThenBack) {
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"offered_messages_per_second", 70}};
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    EXPECT_EQ(q->state(9.0).at("mode"), "steady_state");
    sendCommand(*q, description, pattern("stall", {{"duration", 5}}), 10.0);
    EXPECT_EQ(q->state(10.0).at("mode"), "simulated");
    const auto during = feedBatches(*q, 70, 10, 15);
    EXPECT_EQ(during.lost, 0u);
    EXPECT_GT(during.sum / 350, 2.0);                 // held until t = 15, then served in turn
    EXPECT_GT(feedBatches(*q, 70, 15, 16).largest, 2.8);   // 2.8 s of work arrived during the stall and are ahead
    EXPECT_EQ(q->state(16.0).at("mode"), "simulated");
    feedBatches(*q, 70, 16, 40);                      // the backlog drains at 0.3 s per second
    const auto after = feedBatches(*q, 70, 40, 140);
    EXPECT_EQ(q->state(139.0).at("mode"), "steady_state");
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kSteadySojourn, 0.05 * kSteadySojourn);
}

TEST(Stall, DumpAndRestoreInTheMiddleContinuesIdentically) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 150}};
    auto q = makeQueue(description, 5);
    for (int i = 0; i < 500; i++) delayAt(*q, i * 0.02);
    sendCommand(*q, description, pattern("stall", {{"delay", 1}, {"duration", 6}}), 10.0);
    for (int i = 500; i < 700; i++) delayAt(*q, i * 0.02);   // until t = 14, in the middle of the stall
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (int i = 700; i < 2000; i++) {
        TestInfo x(i * 0.02), y(i * 0.02);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_GT(q->dropped(), 0u);   // 300 messages arrive during the stall, the buffer keeps 150
    EXPECT_EQ(q->state(40.0), restored->state(40.0));
}

TEST(Stall, InvalidParametersAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(pattern("stall")), "give the 'duration'"));
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 0.015}})), "'fluid_step'"));
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}, {"factor", 0.1}})), "unknown parameter 'factor' (delay, duration)"));
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}}), false, {{"type", "queue"}, {"service_time", 0.01}, {"servers", 2}}), "single server"));
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}}), true), "send it as \"delay_function\""));
    EXPECT_EQ(refusal(pattern("stall", {{"duration", 5}}), false, {{"type", "queue"}, {"service_time", 0.01}}), "");
}

// ---------------------------------------------------------------------------------------------------------------------
// Outage on a schedule
// ---------------------------------------------------------------------------------------------------------------------

TEST(PeriodicOutage, ExpandsToAnOutageProcessWithFixedDurations) {
    // Sent at t = 100: from t = 105, out of service 2 s every 10 s, three times
    const DropPattern p = expandDropPattern(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"cycles", 3}, {"delay", 5}}), 100.0);
    EXPECT_EQ(p.function, json({{"type", "outage_repair"}, {"first_transition_at", 105.0},
                                {"up_duration", {{"type", "fixed"}, {"value", 8.0}}}, {"down_duration", {{"type", "fixed"}, {"value", 2.0}}}}));
    EXPECT_DOUBLE_EQ(p.from, 105.0);
    EXPECT_DOUBLE_EQ(p.to, 127.0);   // the end of the third outage
    // With a duration instead of a number of cycles, and with neither: until cleared
    EXPECT_DOUBLE_EQ(expandDropPattern(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"duration", 25}}), 100.0).to, 125.0);
    EXPECT_FALSE(std::isfinite(expandDropPattern(pattern("periodic_outage", {{"down", 2}, {"period", 10}}), 100.0).to));
}

TEST(PeriodicOutage, IsOutOfServiceOnScheduleAndReportsIt) {
    auto base = makeDrop({{"type", "random"}, {"value", 0.0}});
    auto outage = makeDrop(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"cycles", 3}, {"delay", 5}}), 100.0, base);
    EXPECT_FALSE(outage->makesUnavailable());
    // The element follows the availability: every change is announced and takes place at its instant
    double t = 100.0;
    for (const double start : {105.0, 115.0, 125.0}) {
        EXPECT_DOUBLE_EQ(outage->nextAvailabilityTransition(t), start);
        EXPECT_FALSE(outage->apply(start - 0.001));
        EXPECT_FALSE(outage->availableAt(start));
        EXPECT_TRUE(outage->makesUnavailable());
        EXPECT_TRUE(outage->apply(start));
        EXPECT_TRUE(outage->apply(start + 1.999));
        EXPECT_DOUBLE_EQ(outage->nextAvailabilityTransition(start), start + 2.0);
        EXPECT_TRUE(outage->availableAt(start + 2.0));
        EXPECT_FALSE(outage->makesUnavailable());
        EXPECT_FALSE(outage->apply(start + 2.0));
        EXPECT_FALSE(outage->apply(start + 5.0));
        t = start + 2.0;
    }
    EXPECT_FALSE(std::isfinite(outage->nextAvailabilityTransition(127.0)));   // no fourth outage
    for (int i = 0; i < 300; i++) EXPECT_FALSE(outage->apply(127.0 + i * 0.1));
    const json state = outage->state(110.0);
    EXPECT_EQ(state.at("pattern"), "periodic_outage");
    EXPECT_EQ(state.at("from"), 105.0);
    EXPECT_EQ(state.at("to"), 127.0);
    // "clear" gives the element its own function back, the very same object
    EXPECT_EQ(makeDrop(pattern("clear"), 110.0, outage), base);
}

TEST(PeriodicOutage, MessagesOutOfOrderSeeTheSameSchedule) {
    auto in_order = makeDrop(pattern("periodic_outage", {{"down", 0.3}, {"period", 1.1}}), 50.0, nullptr);
    auto shuffled = makeDrop(pattern("periodic_outage", {{"down", 0.3}, {"period", 1.1}}), 50.0, nullptr);
    EXPECT_TRUE(in_order->makesUnavailable() || !in_order->availableAt(50.0));   // starts out of service at once
    std::vector<bool> expected;
    for (int i = 0; i < 4000; i++) {
        const double t = 50.0 + i * 0.01 + 0.005;
        const bool lost = in_order->apply(t);
        expected.push_back(lost);
        ASSERT_EQ(lost, std::fmod(t - 50.0, 1.1) < 0.3) << t;   // without an end: every 1.1 s, for 0.3 s
    }
    // The same instants by blocks of 100 taken backwards: a message delayed upstream arrives behind a later one
    for (int block = 0; block < 40; block++)
        for (int i = 99; i >= 0; i--) ASSERT_EQ(shuffled->apply(50.0 + (block * 100 + i) * 0.01 + 0.005), expected[block * 100 + i]) << block << " " << i;
    // Far later it still follows the schedule
    EXPECT_TRUE(in_order->apply(50.0 + 1.1 * 5000 + 0.15));
    EXPECT_FALSE(in_order->apply(50.0 + 1.1 * 5000 + 0.7));
}

TEST(PeriodicOutage, LaysOverTheLossOfTheElementAndADurationCutsIt) {
    auto base = makeDrop({{"type", "random"}, {"value", 0.25}});
    // 4 s out of service every 10 s, cut after 26 s: the third outage lasts 2 s
    auto outage = makeDrop(pattern("periodic_outage", {{"down", 4}, {"period", 10}, {"duration", 26}}), 0.0, base);
    int lost_down = 0, lost_up = 0, lost_after = 0;
    for (int i = 0; i < 26000; i++) {
        const double t = i * 0.001;
        (std::fmod(t, 10.0) < 4.0 ? lost_down : lost_up) += outage->apply(t);
    }
    for (int i = 0; i < 4000; i++) lost_after += outage->apply(26.0 + i * 0.001);
    EXPECT_EQ(lost_down, 12000);
    EXPECT_NEAR(lost_up / 14000.0, 0.25, 0.02);       // the loss of the element itself carries on in between
    EXPECT_NEAR(lost_after / 4000.0, 0.25, 0.03);     // and the rest of the third outage does not take place
    EXPECT_TRUE(outage->availableAt(26.0));
}

TEST(PeriodicOutage, DumpAndRestoreInTheMiddleContinuesIdentically) {
    auto base = makeDrop({{"type", "gilbert_elliott"}, {"mean_good_duration", 5.0}, {"mean_bad_duration", 0.5}});
    auto a = makeDrop(pattern("periodic_outage", {{"down", 1.5}, {"period", 4}, {"cycles", 20}}), 10.0, base);
    for (int i = 1000; i < 3000; i++) a->apply(i * 0.01);
    auto b = loadFromString<std::shared_ptr<DropFunction>>(saveToString(a));
    for (int i = 3000; i < 12000; i++) {
        ASSERT_EQ(a->apply(i * 0.01), b->apply(i * 0.01)) << i;
        ASSERT_EQ(a->nextAvailabilityTransition(i * 0.01), b->nextAvailabilityTransition(i * 0.01)) << i;
        ASSERT_EQ(a->availableAt(i * 0.01), b->availableAt(i * 0.01)) << i;
    }
    EXPECT_EQ(a->state(120.0), b->state(120.0));
}

TEST(PeriodicOutage, InvalidParametersAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"period", 10}}), true), "give 'down'"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}}), true), "'period'"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 10}, {"period", 10}}), true), "'down' must be shorter than 'period'"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 0}, {"period", 10}}), true), "at least"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"cycles", 0}}), true), "'cycles'"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"cycles", 2.5}}), true), "'cycles'"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"cycles", 3}, {"duration", 30}}), true), "not both"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}, {"period", 10}, {"mean_up", 3}}), true), "unknown parameter 'mean_up' (delay, duration, down, period, cycles)"));
    EXPECT_TRUE(contains(refusal(pattern("periodic_outage", {{"down", 2}, {"period", 10}})), "send it as \"drop_function\""));
    EXPECT_TRUE(contains(refusal(pattern("meteor"), true), "periodic_outage"));   // the list of an unknown pattern names it
}

// ---------------------------------------------------------------------------------------------------------------------
// Progressive recovery at the end of a delay pattern
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// 80-byte messages on 64 kbit/s: 10 ms each, 10 ms of propagation
const json kSlowLink = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"propagation_delay", 0.01}};

}  // namespace

TEST(Recovery, WithoutItTheExpansionsAreWhatTheyWere) {
    for (const json& p : {pattern("ddos", {{"duration", 30}}), pattern("ddos", {{"ramp", 0}, {"duration", 30}}), pattern("ddos"),
                          pattern("degraded_capacity", {{"factor", 0.1}, {"extra_delay", 0.05}, {"duration", 30}}), pattern("degraded_capacity", {{"factor", 0.1}}),
                          pattern("latency", {{"extra_delay", 0.2}, {"duration", 30}}), pattern("latency", {{"extra_delay", 0.2}})}) {
        json with_zero = p;
        with_zero["recovery"] = 0;
        EXPECT_EQ(expandQueuePattern(with_zero, kSlowLink, 10.0), expandQueuePattern(p, kSlowLink, 10.0)) << p.dump();
    }
    const json degraded = expandQueuePattern(pattern("degraded_capacity", {{"factor", 0.1}, {"duration", 30}}), kSlowLink, 10.0);
    EXPECT_EQ(degraded.at("link_rate_bps"), json({{"type", "hold"}, {"times", {10.0, 40.0}}, {"values", {64000.0, 6400.0, 64000.0}}}));
}

TEST(Recovery, TheCapacityOfALinkComesBackLinearly) {
    json description = kSlowLink;
    auto q = makeQueue(description);
    // A tenth of the rate and 50 ms more from t = 10 to t = 40, then 20 s to come back
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.1}, {"extra_delay", 0.05}, {"duration", 30}, {"recovery", 20}}), 10.0);
    EXPECT_EQ(description.at("link_rate_bps"), json({{"type", "linear"}, {"times", {before(10.0), 10.0, 40.0, 60.0}}, {"values", {64000.0, 6400.0, 6400.0, 64000.0}}}));
    EXPECT_EQ(description.at("_nominal"), json({{"link_rate_bps", 64000.0}, {"propagation_delay", 0.01}}));
    auto expected = [](double t) {
        const double back = std::clamp((t - 40.0) / 20.0, 0.0, 1.0);          // share of the way back at t
        const double service = 640.0 / (t < 10.0 ? 64000.0 : 6400.0 + back * 57600.0);
        const double leaves = t + service;                                    // the propagation is that of the instant it leaves
        const double extra = leaves < 10.0 ? 0.0 : 0.05 * (1.0 - std::clamp((leaves - 40.0) / 20.0, 0.0, 1.0));
        return service + 0.01 + extra;
    };
    for (const double t : {9.0, 20.0, 39.0, 41.0, 45.0, 50.0, 55.0, 59.0, 61.0, 100.0}) EXPECT_NEAR(delayAt(*q, t), expected(t), 1e-12) << t;
    EXPECT_NEAR(expected(50.0), 640.0 / 35200.0 + 0.01 + 0.05 * (1 - (10.0 + 640.0 / 35200.0) / 20.0), 1e-15);   // half of the way
    EXPECT_NEAR(delayAt(*q, 101.0), 0.02, 1e-12);
    // A second pattern after the recovery still knows the nominal values, and "clear" gives them back at once
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.5}, {"duration", 10}, {"recovery", 10}}), 200.0);
    EXPECT_NEAR(delayAt(*q, 205.0), 0.02 + 0.01, 1e-12);
    EXPECT_NEAR(delayAt(*q, 215.0), 640.0 / 48000.0 + 0.01, 1e-12);
    sendCommand(*q, description, pattern("clear"), 216.0);
    EXPECT_EQ(description, kSlowLink);
    EXPECT_NEAR(delayAt(*q, 217.0), 0.02, 1e-12);
}

TEST(Recovery, TheServiceRateOfANodeComesBackLinearly) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.004}}}};
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.25}, {"delay", 5}, {"duration", 10}, {"recovery", 30}}), 0.0);
    EXPECT_NEAR(delayAt(*q, 4.0), 0.004, 1e-12);
    EXPECT_NEAR(delayAt(*q, 10.0), 0.016, 1e-12);
    EXPECT_NEAR(delayAt(*q, 30.0), 0.004 / 0.625, 1e-12);   // half of the way from 0.25 to 1
    EXPECT_NEAR(delayAt(*q, 46.0), 0.004, 1e-12);
}

TEST(Recovery, AFloodFadesAndALatencyComesBack) {
    // ddos: the load falls linearly after the end instead of at once; the same load written by hand gives the same delays
    auto by_pattern = makeQueue(kLink), by_hand = makeQueue(kLink);
    json sent = pattern("ddos", {{"intensity", 1.5}, {"ramp", 4}, {"duration", 20}, {"recovery", 10}});
    json update = {{"type", "queue"}, {"update", true}, {"background_load", {{"type", "linear"}, {"times", {30.0, 34.0, 50.0, 60.0}}, {"values", {0.0, 1.5, 1.5, 0.0}}}}};
    ASSERT_TRUE(by_pattern->reconfigure(sent, kLink, 30.0, true));
    ASSERT_TRUE(by_hand->reconfigure(update, kLink, 30.0, true));
    EXPECT_EQ(sent.at("_nominal"), json({{"background_load", nullptr}}));  // the load to give back at a "clear": none
    EXPECT_EQ(sent.at("_added"), json({"background_load"}));
    sent.erase("_nominal");
    sent.erase("_added");
    EXPECT_EQ(sent, update);
    int lost_after_the_end = 0;
    for (int i = 300; i < 800; i++) {
        bool lost_a = false, lost_b = false;
        ASSERT_EQ(delayAt(*by_pattern, i * 0.1, &lost_a), delayAt(*by_hand, i * 0.1, &lost_b)) << i;
        ASSERT_EQ(lost_a, lost_b) << i;
        if (i >= 500 && i < 530) lost_after_the_end += lost_a;
    }
    EXPECT_EQ(lost_after_the_end, 30);   // still above the capacity for a third of the recovery: the buffer stays full
    EXPECT_NEAR(delayAt(*by_pattern, 80.0), kService + 0.005, 1e-9);
    // without a ramp
    const json step = expandQueuePattern(pattern("ddos", {{"intensity", 2}, {"ramp", 0}, {"duration", 20}, {"recovery", 10}}), kLink, 30.0);
    EXPECT_EQ(step.at("background_load"), json({{"type", "linear"}, {"times", {before(30.0), 30.0, 50.0, 60.0}}, {"values", {0.0, 2.0, 2.0, 0.0}}}));

    // latency: the added delay comes back to zero linearly
    json description = kSlowLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("latency", {{"extra_delay", 0.3}, {"duration", 10}, {"recovery", 5}}), 100.0);
    EXPECT_NEAR(delayAt(*q, 105.0), 0.02 + 0.3, 1e-12);
    EXPECT_NEAR(delayAt(*q, 112.49), 0.02 + 0.15, 1e-12);   // leaves the server at t = 112.5
    EXPECT_NEAR(delayAt(*q, 116.0), 0.02, 1e-12);
}

TEST(Recovery, OnASteadyStateQueueTheElementIsSimulatedUntilTheCapacityIsBack) {
    json description = kSteadyLink;
    description.erase("max_backlog_seconds");
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    // 80 % of the capacity for 10 s (a utilisation of 0.875), then 30 s to come back
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.8}, {"duration", 10}, {"recovery", 30}}), 10.0);
    feedBatches(*q, 70, 10, 20);
    EXPECT_EQ(q->state(19.0).at("mode"), "simulated");
    feedBatches(*q, 70, 20, 49);
    EXPECT_EQ(q->state(48.0).at("mode"), "simulated");   // the pattern has ended, the capacity is still coming back
    feedBatches(*q, 70, 49, 60);
    const auto after = feedBatches(*q, 70, 60, 160);
    EXPECT_EQ(q->state(159.0).at("mode"), "steady_state");
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kSteadySojourn, 0.05 * kSteadySojourn);
    // A latency that comes back keeps the element in its steady state
    sendCommand(*q, description, pattern("latency", {{"extra_delay", 0.2}, {"duration", 10}, {"recovery", 10}}), 160.0);
    feedBatches(*q, 70, 160, 175);
    EXPECT_EQ(q->state(174.0).at("mode"), "steady_state");
}

TEST(Recovery, DumpAndRestoreDuringTheRecoveryContinuesIdentically) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_backlog_seconds", 1.0}};
    auto q = makeQueue(description, 5);
    for (int i = 0; i < 500; i++) delayAt(*q, i * 0.02);
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.3}, {"duration", 4}, {"recovery", 20}}), 10.0);
    for (int i = 500; i < 900; i++) delayAt(*q, i * 0.02);   // until t = 18, in the recovery
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (int i = 900; i < 3000; i++) {
        TestInfo x(i * 0.02), y(i * 0.02);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_GT(q->dropped(), 0u);
}

TEST(Recovery, InvalidParametersAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(pattern("degraded_capacity", {{"factor", 0.1}, {"recovery", 20}})), "'recovery' needs a 'duration'"));
    EXPECT_TRUE(contains(refusal(pattern("ddos", {{"recovery", 20}})), "'recovery' needs a 'duration'"));
    EXPECT_TRUE(contains(refusal(pattern("latency", {{"extra_delay", 0.1}, {"recovery", 20}})), "'recovery' needs a 'duration'"));
    EXPECT_TRUE(contains(refusal(pattern("latency", {{"extra_delay", 0.1}, {"duration", 5}, {"recovery", -1}})), "'recovery' must be non-negative"));
    EXPECT_TRUE(contains(refusal(pattern("degraded_capacity", {{"factor", 0.1}, {"recover", 20}})), "unknown parameter 'recover' (delay, duration, factor, extra_delay, recovery)"));
    // The patterns that have no capacity to bring back do not take it
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}, {"recovery", 2}})), "unknown parameter 'recovery'"));
    EXPECT_TRUE(contains(refusal(pattern("pulsed_flood", {{"period", 5}, {"recovery", 2}})), "unknown parameter 'recovery'"));
    EXPECT_TRUE(contains(refusal(pattern("failure", {{"duration", 5}, {"recovery", 2}}), true), "unknown parameter 'recovery'"));
}

TEST(DegradedCapacity, TheRefusalWithoutAFactorNamesBothCapacities) {
    // The factor applies to the link rate, or to the service rate of a queue described by its service time
    const std::string on_a_link = refusal(pattern("degraded_capacity"));
    EXPECT_TRUE(contains(on_a_link, "give the 'factor' applied to the capacity")) << on_a_link;
    EXPECT_TRUE(contains(on_a_link, "the link rate")) << on_a_link;
    EXPECT_TRUE(contains(on_a_link, "'service_time'")) << on_a_link;
}
