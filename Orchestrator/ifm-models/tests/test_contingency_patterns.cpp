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
    sent.erase("_nominal");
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
