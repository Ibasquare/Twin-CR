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
    // Nothing else of the queue changes; the load to give back at a "clear" is recorded (none), and the pattern joins
    // the list of those in force
    EXPECT_EQ(update.at("_nominal"), json({{"background_load", nullptr}}));
    EXPECT_EQ(update.at("_patterns"), json::array({{{"pattern", "pulsed_flood"}, {"from", 105.0}, {"to", 130.0}, {"sets", {"background_load"}}}}));
    EXPECT_EQ(update.size(), 3u);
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
    // What the element now records as its description: the same load, the load to give back at a "clear", and the
    // pattern that set it
    EXPECT_EQ(sent.at("_nominal"), json({{"background_load", nullptr}}));
    EXPECT_EQ(sent.at("_added"), json({"background_load"}));
    EXPECT_EQ(sent.at("_patterns"), json::array({{{"pattern", "pulsed_flood"}, {"from", 40.0}, {"to", 70.0}, {"sets", {"background_load"}}}}));
    sent.erase("_nominal");
    sent.erase("_added");
    sent.erase("_patterns");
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
 * messages given in order of arrival. A message in service when the stall starts is finished after its end; the
 * buffer holds messages ('max_messages') or work ('max_work' seconds, the service of the message included), and the
 * wait for the end of the stall is not work.
 */
struct StalledServer {
    double from, to, service, propagation;
    size_t max_messages = 0;  // in the element, waiting or in service; 0: no limit
    double max_work = std::numeric_limits<double>::infinity();
    std::vector<std::pair<double, double>> accepted = {};  // arrival, departure

    /** Instant at which the server has worked 'work' seconds from t on. */
    double after(double t, double work) const {
        if (t >= to || t + work <= from) return t + work;
        return t >= from ? to + work : to + (work - (from - t));
    }

    /** Seconds that the server works between a and b. */
    double worked(double a, double b) const { return (b - a) - std::max(0.0, std::min(b, to) - std::max(a, from)); }

    /** Delivery time, or a negative number when the message is lost. */
    double deliver(double arrival) {
        if (max_messages > 0) {
            size_t in_element = 0;
            for (const auto& [a, d] : accepted) in_element += a <= arrival && d > arrival;
            if (in_element >= max_messages) return -1.0;
        }
        const double departure = after(std::max(arrival, accepted.empty() ? arrival : accepted.back().second), service);
        if (worked(arrival, departure) > max_work * (1 + 1e-12)) return -1.0;
        accepted.emplace_back(arrival, departure);
        return departure + propagation;
    }
};

const json kPlainLink = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};
// The link of the 4-bus example: 300-byte messages on 570 kbit/s, 54 of them per second
const double kBusService = 300 * 8.0 / 570000;
const json kBusLink = {{"type", "queue"}, {"link_rate_bps", 570000}, {"message_size_bytes", 300}};

/** What the state of a queue says of its patterns, [] when it names none. */
json patternsAt(const QueueDelay& q, double now) {
    return q.state(now).value("patterns", json::array());
}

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

TEST(Stall, IsAPauseOfTheServers) {
    // Sent at t = 35 for 5 s later: the description of the queue takes the pause, and records the one to give back at a
    // "clear" (none); nothing else
    const json update = expandQueuePattern(pattern("stall", {{"delay", 5}, {"duration", 10}}), kPlainLink, 35.0);
    EXPECT_EQ(update.at("pause"), json({{"start", 40.0}, {"end", 50.0}}));
    EXPECT_FALSE(update.contains("background_load"));
    EXPECT_FALSE(update.contains("propagation_delay"));
    EXPECT_EQ(update.at("_nominal"), json({{"pause", nullptr}}));
}

TEST(Stall, HoldsWhatArrivesAndDeliversItFromTheEndOn) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    StalledServer reference{40.0, 50.0, kService, 0.005};
    for (int i = 0; i < 350; i++) ASSERT_NEAR(delayAt(*q, i * 0.1 + 0.05), kService + 0.005, 1e-12);
    // Sent at t = 35: from t = 40, nothing is forwarded for 10 s
    sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 10}}), 35.0);
    EXPECT_FALSE(q->state(39.0).contains("paused_until"));
    EXPECT_EQ(q->state(45.0).at("paused_until"), 50.0);
    EXPECT_FALSE(q->state(45.0).contains("background_backlog_seconds"));   // no flood on this queue
    double previous = 0.0;
    int held = 0;
    for (int i = 350; i < 700; i++) {
        const double t = i * 0.1 + 0.05;
        bool lost = false;
        const double received = t + delayAt(*q, t, &lost);
        ASSERT_FALSE(lost) << t;   // no buffer limit: everything is kept
        EXPECT_NEAR(received, reference.deliver(t), 1e-9) << t;
        EXPECT_FALSE(received >= 40.0 + 0.005 && received < 50.0 + 0.005) << t;   // nothing comes out during the stall
        EXPECT_GT(received, previous) << t;                                       // and the order is kept
        previous = received;
        held += t >= 40.0 && t < 50.0;
    }
    EXPECT_EQ(held, 100);
    EXPECT_NEAR(delayAt(*q, 39.99, nullptr), kService + 0.005, 1e-12);   // an arrival before the stall, processed late, is not held
    EXPECT_FALSE(q->state(70.0).contains("paused_until"));
}

TEST(Stall, AMessageBeingServedIsFinishedAfterTheEnd) {
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};   // 10 ms per message
    auto q = makeQueue(description);
    // Sent at t = 9 for t = 10. A batch of 50 messages arrives 0.195 s before the stall: the 20th is half served when
    // it starts and 30 are waiting
    sendCommand(*q, description, pattern("stall", {{"delay", 1}, {"duration", 5}}), 9.0);
    std::vector<double> received;
    for (int i = 0; i < 50; i++) received.push_back(9.805 + delayAt(*q, 9.805));
    // A batch at the very instant of the start, and one in the middle
    for (int i = 0; i < 20; i++) received.push_back(10.0 + delayAt(*q, 10.0));
    for (int i = 0; i < 20; i++) received.push_back(12.0 + delayAt(*q, 12.0));
    for (size_t i = 0; i < received.size(); i++) {
        // 19 left before the stall; the others take up, 5 s later, where the server stopped
        EXPECT_NEAR(received[i], 9.805 + 0.01 * static_cast<double>(i + 1) + (i < 19 ? 0.0 : 5.0), 1e-9) << i;
    }
    EXPECT_NEAR(received[19], 15.005, 1e-9);   // the half that was left of the one in service
}

TEST(Stall, ItsStartAndEndFallAnywhere) {
    // The command and the start fall anywhere between the integration steps of the background load (10 ms)
    for (const double buffer : {0.0, 2.0}) {
        json description = buffer > 0 ? kLink : kPlainLink;
        auto q = makeQueue(description);
        const double now = 35.0037, from = now + 4.9981, to = from + 10.0;
        StalledServer reference{from, to, kService, 0.005};
        if (buffer > 0) reference.max_work = buffer;
        sendCommand(*q, description, pattern("stall", {{"delay", 4.9981}, {"duration", 10}}), now);
        int kept = 0;
        for (int i = 5010; i < 9000; i++) {
            const double t = i * 0.007;
            bool lost = false;
            const double received = t + delayAt(*q, t, &lost);
            const double expected = reference.deliver(t);
            ASSERT_EQ(lost, expected < 0) << t;
            if (lost) continue;
            ASSERT_NEAR(received, expected, 1e-9) << t;
            kept += t >= from && t < to;
        }
        if (buffer > 0) {
            EXPECT_NEAR(kept, 2.0 / kService, 1.0);   // 2 s of work, whenever it arrived
        }
        EXPECT_NEAR(delayAt(*q, 63.5), kService + 0.005, 1e-9) << buffer;
    }
}

TEST(Stall, ALoneMessageIsKeptWheneverItArrives) {
    // A buffer of 2 s of work and a stall of 10 s: the wait for the end is not work, so a message alone in the element
    // is kept, 9.9 s before the end as well as 0.1 s before
    for (const double arrival : {40.1, 44.0, 48.2, 49.9}) {
        json description = kLink;
        auto q = makeQueue(description);
        sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 10}}), 35.0);
        bool lost = true;
        EXPECT_NEAR(arrival + delayAt(*q, arrival, &lost), 50.0 + kService + 0.005, 1e-9) << arrival;
        EXPECT_FALSE(lost) << arrival;
        EXPECT_NEAR(delayAt(*q, 50.5), kService + 0.005, 1e-9) << arrival;
    }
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
            EXPECT_NEAR(received, expected, 1e-9) << t;
        }
        lost_count += lost;
    }
    EXPECT_EQ(lost_count, 70);   // 100 messages arrive during the stall, the buffer keeps 30
}

TEST(Stall, OnTheBusLinkTheBufferFillsInThreeSecondsAndEmptiesWithinItsLengthOfTheEnd) {
    // 54 messages per second of 300 bytes on 570 kbit/s, a stall of 10 s. A buffer of 0.71 s of work is 168 messages
    // (168 x 4.21 ms = 0.707 s), or 50 587 bytes: it is full 3.1 s into the stall, what arrives then is lost, and what
    // it holds leaves within 0.71 s of the end. The same with the buffer given in seconds, in bytes or in messages.
    for (const char* buffer : {"max_backlog_seconds", "max_queue_bytes", "max_queue_messages"}) {
        json description = kBusLink;
        description[buffer] = std::string(buffer) == "max_backlog_seconds" ? json(0.71) : std::string(buffer) == "max_queue_bytes" ? json(0.71 * 570000 / 8) : json(168);
        auto q = makeQueue(description);
        for (int i = 0; i < 5400; i++) ASSERT_NEAR(delayAt(*q, i / 54.0), kBusService, 1e-12);
        sendCommand(*q, description, pattern("stall", {{"duration", 10}}), 100.0);
        size_t held = 0, lost_count = 0;
        double first_loss = 0.0, last_delivery = 0.0;
        for (int i = 5400; i < 5400 + 540; i++) {
            const double t = i / 54.0;
            bool lost = false;
            const double received = t + delayAt(*q, t, &lost);
            if (lost) {
                if (lost_count++ == 0) first_loss = t;
                continue;
            }
            held++;
            EXPECT_NEAR(received, 110.0 + static_cast<double>(held) * kBusService, 1e-9) << buffer << " " << t;
            last_delivery = received;
        }
        EXPECT_EQ(held, 168u) << buffer;
        EXPECT_EQ(lost_count, 540u - 168u) << buffer;
        EXPECT_NEAR(first_loss, 100.0 + 168 / 54.0, 1e-9) << buffer;   // 3.1 s
        EXPECT_GT(last_delivery, 110.7) << buffer;
        EXPECT_LE(last_delivery, 110.71) << buffer;
        // Once what was held has left, the link is as before
        size_t lost_after = 0;
        for (int i = 5400 + 540; i < 5400 + 1080; i++) {
            bool lost = false;
            const double delay = delayAt(*q, i / 54.0, &lost);
            lost_after += lost;
            if (i / 54.0 > 111.0) {
                ASSERT_NEAR(delay, kBusService, 1e-9) << buffer << " " << i;
            }
        }
        EXPECT_LE(lost_after, 1u) << buffer;   // the one that arrives at the very end, before any has left
    }
}

TEST(Stall, PausesEveryServer) {
    // Two servers of 10 ms: four messages in the middle of the stall leave two by two from its end
    json description = {{"type", "queue"}, {"service_time", 0.01}, {"servers", 2}};
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"duration", 5}}), 10.0);
    std::vector<double> received;
    for (int i = 0; i < 4; i++) received.push_back(12.0 + delayAt(*q, 12.0));
    std::sort(received.begin(), received.end());
    EXPECT_NEAR(received[0], 15.01, 1e-9);
    EXPECT_NEAR(received[1], 15.01, 1e-9);
    EXPECT_NEAR(received[2], 15.02, 1e-9);
    EXPECT_NEAR(received[3], 15.02, 1e-9);
}

TEST(Stall, CombinesWithAFlood) {
    // A flood at 80 % of the capacity makes no backlog while the server works. With a stall from t = 20 to t = 25 on
    // top of it, the flood keeps arriving: 0.8 s of work per second of stall, served before what arrives behind it
    for (const bool flood_first : {true, false}) {
        json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};
        const json link = description;
        auto q = makeQueue(description);
        if (flood_first) {
            sendCommand(*q, description, pattern("ddos", {{"intensity", 0.8}, {"ramp", 0}, {"duration", 30}}), 10.0);
            sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 5}}), 15.0);
        } else {
            sendCommand(*q, description, pattern("stall", {{"delay", 5}, {"duration", 5}}), 15.0);
            sendCommand(*q, description, pattern("ddos", {{"intensity", 0.8}, {"ramp", 0}, {"delay", 2}, {"duration", 30}}), 18.0);
        }
        EXPECT_TRUE(description.contains("pause") && description.contains("background_load")) << flood_first;
        EXPECT_EQ(patternsAt(*q, 21.0).size(), 2u) << flood_first;
        bool lost = true;
        EXPECT_NEAR(22.0 + delayAt(*q, 22.0, &lost), 25.0 + 1.6 + 0.01, 1e-9) << flood_first;
        EXPECT_FALSE(lost);
        delayAt(*q, 24.0, &lost);   // the flood has filled the 3 s of the buffer at t = 23.75
        EXPECT_TRUE(lost) << flood_first;
        // The stall ends while the flood is still in force: the buffer empties by 0.2 s per second
        EXPECT_NEAR(30.0 + delayAt(*q, 30.0, &lost), 30.0 + 2.0 + 0.01, 1e-9) << flood_first;
        EXPECT_FALSE(lost);
        EXPECT_EQ(patternsAt(*q, 30.0).size(), 1u) << flood_first;
        EXPECT_EQ(patternsAt(*q, 30.0)[0].at("pattern"), "ddos");
        sendCommand(*q, description, pattern("clear"), 60.0);
        EXPECT_EQ(description, link) << flood_first;
    }
}

TEST(Stall, AFloodSentDuringItDoesNotEndIt) {
    // Stalled from t = 20 to t = 25; at t = 22 a flood at 80 % of the capacity starts. At t = 24 it has brought 1.6 s
    // of work, which the server takes up at t = 25, before the message that arrived behind it
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"duration", 5}}), 20.0);
    EXPECT_NEAR(21.0 + delayAt(*q, 21.0), 25.0 + 0.01, 1e-9);
    sendCommand(*q, description, pattern("ddos", {{"intensity", 0.8}, {"ramp", 0}, {"duration", 30}}), 22.0);
    EXPECT_EQ(q->state(22.0).at("paused_until"), 25.0);
    EXPECT_NEAR(24.0 + delayAt(*q, 24.0), 25.0 + 1.6 + 0.01, 1e-9);   // behind the work of the flood
    EXPECT_NEAR(q->state(24.0).at("background_backlog_seconds").get<double>(), 1.6, 1e-9);
}

TEST(Stall, CombinesWithAFloodInBurstsAndWithALatency) {
    // A latency of 0.2 s from t = 10 on, bursts of flood at twice the capacity for 1 s every 4 s from t = 12 on, and a
    // stall from t = 20 to t = 24, over a whole period of the bursts: none ends another
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};
    const json link = description;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("latency", {{"extra_delay", 0.2}}), 10.0);
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 4}, {"duty", 0.25}, {"intensity", 2.0}, {"duration", 40}}), 12.0);
    EXPECT_NEAR(delayAt(*q, 11.0), 0.01 + 0.205, 1e-9);
    EXPECT_NEAR(delayAt(*q, 13.0), 1.0 + 0.01 + 0.205, 1e-9);   // the first burst left 1 s of work
    sendCommand(*q, description, pattern("stall", {{"duration", 4}}), 20.0);
    const json in_force = patternsAt(*q, 21.0);
    ASSERT_EQ(in_force.size(), 3u);
    EXPECT_EQ(in_force[0], json({{"pattern", "latency"}, {"from", 10.0}}));
    EXPECT_EQ(in_force[1], json({{"pattern", "pulsed_flood"}, {"from", 12.0}, {"to", 52.0}}));
    EXPECT_EQ(in_force[2], json({{"pattern", "stall"}, {"from", 20.0}, {"to", 24.0}}));
    // The burst of t = 20 brings 2 s of work that the server does not touch before t = 24; a message of t = 22 waits
    // for the end, for that work, and takes the latency
    EXPECT_NEAR(22.0 + delayAt(*q, 22.0), 24.0 + 2.0 + 0.01 + 0.205, 1e-9);
    // After the stall the burst of t = 24 adds its second of work to the 2 s left: 3 s at t = 25, 1 s at t = 27
    EXPECT_NEAR(delayAt(*q, 27.0), 1.0 + 0.01 + 0.205, 1e-9);
    sendCommand(*q, description, pattern("clear"), 60.0);
    EXPECT_EQ(description, link);
    EXPECT_NEAR(delayAt(*q, 61.0), 0.01 + 0.005, 1e-9);
}

TEST(Stall, ClearEndsItFromThatInstant) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"duration", 10}}), 20.0);
    EXPECT_EQ(description.at("pause"), json({{"start", 20.0}, {"end", 30.0}}));
    // Three messages are held. Their delivery time is given when they arrive, for the end that the stall then has
    for (int i = 0; i < 3; i++) EXPECT_NEAR(22.0 + delayAt(*q, 22.0), 30.0 + (i + 1) * kService + 0.005, 1e-9);
    EXPECT_EQ(q->state(23.0).at("paused_until"), 30.0);
    sendCommand(*q, description, pattern("clear"), 24.0);
    EXPECT_EQ(description, kPlainLink);
    EXPECT_FALSE(q->state(24.0).contains("paused_until"));
    EXPECT_TRUE(patternsAt(*q, 24.0).empty());
    // The server works again from t = 24: it has the three held messages to serve, then what arrives
    EXPECT_NEAR(q->state(24.0).at("busy_until").get<double>(), 24.0 + 3 * kService, 1e-9);
    EXPECT_NEAR(24.0 + delayAt(*q, 24.0), 24.0 + 4 * kService + 0.005, 1e-9);
    EXPECT_NEAR(delayAt(*q, 26.0), kService + 0.005, 1e-9);
    EXPECT_NEAR(delayAt(*q, 31.0), kService + 0.005, 1e-9);
    // A clear on a queue without a pattern changes nothing
    json same = kPlainLink;
    sendCommand(*q, same, pattern("clear"), 40.0);
    EXPECT_EQ(same, kPlainLink);
}

TEST(Stall, ANewOneReplacesTheOneInProgress) {
    // From t = 20 to t = 30. At t = 25 a stall of 2 s is sent: the element forwards again at t = 27
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("stall", {{"duration", 10}}), 20.0);
    sendCommand(*q, description, pattern("stall", {{"duration", 2}}), 25.0);
    EXPECT_EQ(patternsAt(*q, 25.0), json::array({{{"pattern", "stall"}, {"from", 25.0}, {"to", 27.0}}}));
    EXPECT_NEAR(26.0 + delayAt(*q, 26.0), 27.0 + kService + 0.005, 1e-9);
    EXPECT_NEAR(delayAt(*q, 28.0), kService + 0.005, 1e-9);
    // One that starts later: the stall in progress ends at the command, the new one comes at its time
    json later = kPlainLink;
    auto r = makeQueue(later);
    sendCommand(*r, later, pattern("stall", {{"duration", 10}}), 20.0);
    sendCommand(*r, later, pattern("stall", {{"delay", 3}, {"duration", 2}}), 25.0);
    EXPECT_NEAR(delayAt(*r, 26.0), kService + 0.005, 1e-9);
    EXPECT_NEAR(29.0 + delayAt(*r, 29.0), 30.0 + kService + 0.005, 1e-9);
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
    EXPECT_GT(feedBatches(*q, 70, 15, 16).largest, 2.8);   // 3.5 s of work arrived during the stall and are ahead
    EXPECT_EQ(q->state(16.0).at("mode"), "simulated");
    feedBatches(*q, 70, 16, 40);                      // the queue empties at 0.3 s per second
    const auto after = feedBatches(*q, 70, 40, 140);
    EXPECT_EQ(q->state(139.0).at("mode"), "steady_state");
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kSteadySojourn, 0.05 * kSteadySojourn);
    EXPECT_EQ(q->historySize(), 0u);
}

TEST(Stall, DumpAndRestoreInTheMiddleContinuesIdentically) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 150}};
    auto q = makeQueue(description, 5);
    for (int i = 0; i < 500; i++) delayAt(*q, i * 0.02);
    sendCommand(*q, description, pattern("stall", {{"delay", 1}, {"duration", 6}}), 10.0);
    for (int i = 500; i < 700; i++) delayAt(*q, i * 0.02);   // until t = 14, in the middle of the stall
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    EXPECT_EQ(q->state(14.0), restored->state(14.0));
    EXPECT_EQ(restored->state(14.0).at("patterns"), json::array({{{"pattern", "stall"}, {"from", 11.0}, {"to", 17.0}}}));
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
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}, {"factor", 0.1}})), "unknown parameter 'factor' (delay, duration)"));
    EXPECT_TRUE(contains(refusal(pattern("stall", {{"duration", 5}}), true), "send it as \"delay_function\""));
    EXPECT_EQ(refusal(pattern("stall", {{"duration", 5}}), false, {{"type", "queue"}, {"service_time", 0.01}}), "");
    // Any number of servers, and a stall as short as wanted
    EXPECT_EQ(refusal(pattern("stall", {{"duration", 5}}), false, {{"type", "queue"}, {"service_time", 0.01}, {"servers", 2}}), "");
    EXPECT_EQ(refusal(pattern("stall", {{"duration", 0.015}})), "");
}

// ---------------------------------------------------------------------------------------------------------------------
// The state of a queue names the patterns in force
// ---------------------------------------------------------------------------------------------------------------------

TEST(PatternsInForce, EveryQueuePatternIsNamedWithItsWindow) {
    const std::vector<std::pair<const char*, json>> all = {
        {"ddos", {{"intensity", 1.2}}}, {"flood", json::object()}, {"pulsed_flood", {{"period", 4}}}, {"pulsed_ddos", {{"period", 4}}},
        {"stall", json::object()}, {"degraded_capacity", {{"factor", 0.5}}}, {"latency", {{"extra_delay", 0.1}}}};
    for (const auto& [name, parameters] : all) {
        json description = kPlainLink;
        auto q = makeQueue(description);
        EXPECT_FALSE(q->state(5.0).contains("patterns")) << name;
        json command = pattern(name, parameters);
        command["delay"] = 2;
        command["duration"] = 20;
        sendCommand(*q, description, command, 10.0);
        const json expected = json::array({{{"pattern", name}, {"from", 12.0}, {"to", 32.0}}});   // the name that was sent
        EXPECT_EQ(q->state(10.0).at("patterns"), expected) << name;   // announced before it starts
        EXPECT_EQ(q->state(31.9).at("patterns"), expected) << name;
        EXPECT_FALSE(q->state(32.0).contains("patterns")) << name;    // over by itself
        // A clear ends it and leaves the description as it was
        sendCommand(*q, description, pattern("clear"), 15.0);
        EXPECT_FALSE(q->state(15.0).contains("patterns")) << name;
        EXPECT_EQ(description, kPlainLink) << name;
    }
}

TEST(PatternsInForce, WithoutADurationThereIsNoEndAndARecoveryIsCounted) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("ddos"), 10.0);
    EXPECT_EQ(patternsAt(*q, 1e6), json::array({{{"pattern", "ddos"}, {"from", 10.0}}}));
    // In force until the element is back to normal: 20 s of pattern and 5 s of recovery
    sendCommand(*q, description, pattern("ddos", {{"duration", 20}, {"recovery", 5}}), 30.0);
    const json expected = json::array({{{"pattern", "ddos"}, {"from", 30.0}, {"to", 50.0}, {"recovery", 5.0}}});
    EXPECT_EQ(patternsAt(*q, 54.9), expected);
    EXPECT_TRUE(patternsAt(*q, 55.0).empty());
}

TEST(PatternsInForce, APatternLeavesTheListWhenAnotherTakesAllItSet) {
    json description = kPlainLink;
    auto q = makeQueue(description);
    sendCommand(*q, description, pattern("degraded_capacity", {{"factor", 0.5}, {"extra_delay", 0.1}, {"duration", 100}}), 10.0);
    sendCommand(*q, description, pattern("ddos", {{"duration", 100}}), 11.0);
    // A latency takes the propagation delay: the degraded capacity still holds the rate
    sendCommand(*q, description, pattern("latency", {{"extra_delay", 0.3}, {"duration", 100}}), 12.0);
    json names = json::array();
    for (const auto& entry : patternsAt(*q, 12.0)) names.push_back(entry.at("pattern"));
    EXPECT_EQ(names, json::array({"degraded_capacity", "ddos", "latency"}));
    // A flood in bursts takes the background load of the flood; a second latency takes the place of the first
    sendCommand(*q, description, pattern("pulsed_flood", {{"period", 4}, {"duration", 100}}), 13.0);
    sendCommand(*q, description, pattern("latency", {{"extra_delay", 0.2}, {"duration", 50}}), 14.0);
    names = json::array();
    for (const auto& entry : patternsAt(*q, 14.0)) names.push_back(entry.at("pattern"));
    EXPECT_EQ(names, json::array({"degraded_capacity", "pulsed_flood", "latency"}));
    EXPECT_EQ(patternsAt(*q, 14.0)[2], json({{"pattern", "latency"}, {"from", 14.0}, {"to", 64.0}}));
    // So does a parameter rewritten by hand: the flood is not the one of the pattern any more
    sendCommand(*q, description, {{"type", "queue"}, {"update", true}, {"background_load", 0.3}}, 15.0);
    names = json::array();
    for (const auto& entry : patternsAt(*q, 15.0)) names.push_back(entry.at("pattern"));
    EXPECT_EQ(names, json::array({"degraded_capacity", "latency"}));
    // A queue made from that description (a restart of the element) names the same patterns
    auto made = makeQueue(description, 1, 16.0);
    EXPECT_EQ(patternsAt(*made, 16.0), patternsAt(*q, 16.0));
    sendCommand(*q, description, pattern("clear"), 20.0);
    json own_load = kPlainLink;  // the load written by hand is the queue's own: "clear" leaves it
    own_load["background_load"] = 0.3;
    EXPECT_EQ(description, own_load);
    // The list is kept by the queue: a description cannot bring its own
    json written = kPlainLink;
    written["_patterns"] = "stall";
    EXPECT_THROW(makeQueue(written), std::invalid_argument);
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
    EXPECT_EQ(sent.at("_patterns"), json::array({{{"pattern", "ddos"}, {"from", 30.0}, {"to", 50.0}, {"recovery", 10}, {"sets", {"background_load"}}}}));
    sent.erase("_nominal");
    sent.erase("_added");
    sent.erase("_patterns");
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

// --- Selective loss --------------------------------------------------------------------------------------------------

namespace {

/** A message of 'topic' and 'id' at time t: a real value, so an analogue measurement, or a control with is_control. */
struct Sourced : public InformationReceived {
    Sourced(double t, const std::string& topic, const std::string& id = "U") : InformationReceived(id, Value(1.0), t, "SCADA", {}, topic, std::nullopt, t) {}
    operator std::string() const override { return "Sourced"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

bool losesMeasurement(DropFunction& f, double t, const std::string& topic = "substation_1") {
    return f.drops(Sourced(t, topic), false);
}

bool losesControl(DropFunction& f, double t, const std::string& topic = "SCADA") {
    return f.drops(Sourced(t, topic, "BREAKER"), true);
}

}  // namespace

TEST(SelectiveLoss, ExpandsToTheSelectiveFunctionForItsWindow) {
    const DropPattern p = expandDropPattern(pattern("selective_loss", {{"topics", {"substation_1"}}, {"kinds", {"control"}}, {"share", 0.5}, {"per", "signal"},
                                                                       {"rate", 0.5}, {"selection_seed", 3}, {"delay", 10}, {"duration", 20}}), 100.0);
    EXPECT_EQ(p.name, "selective_loss");
    EXPECT_EQ(p.from, 110.0);
    EXPECT_EQ(p.to, 130.0);
    EXPECT_EQ(p.function, (json{{"type", "selective"}, {"topics", {"substation_1"}}, {"kinds", {"control"}}, {"share", 0.5}, {"per", "signal"},
                                {"rate", 0.5}, {"selection_seed", 3}}));
    EXPECT_TRUE(patterns::isDropPattern("selective_loss"));
}

TEST(SelectiveLoss, IsLaidOverTheFunctionOfTheElementForItsWindow) {
    // The element loses 10 % of everything; for 20 s from t = 100 it also loses every control
    const json random = {{"type", "random"}, {"value", 0.1}};
    auto reference = makeDrop(random, 0.0, nullptr, 5);
    auto base = makeDrop(random, 0.0, nullptr, 5);
    auto laid = makeDrop(pattern("selective_loss", {{"kinds", {"control"}}, {"duration", 20}}), 100.0, base);
    EXPECT_TRUE(laid->decidesFromMessage());
    EXPECT_FALSE(laid->makesUnavailable());
    int controls_lost_outside = 0;
    for (int i = 0; i < 3000; i++) {
        const double t = i * 0.1;
        const bool control = i % 2 == 1;
        const bool by_base = control ? losesControl(*reference, t) : losesMeasurement(*reference, t);
        const bool lost = control ? losesControl(*laid, t) : losesMeasurement(*laid, t);
        if (control && t >= 100 && t < 120) {
            ASSERT_TRUE(lost) << t;
        } else {
            ASSERT_EQ(lost, by_base) << t;  // the base function keeps its own losses, draw for draw
            if (control) controls_lost_outside += lost ? 1 : 0;
        }
    }
    EXPECT_GT(controls_lost_outside, 0);
    const json state = laid->state(110.0);
    EXPECT_EQ(state.at("pattern"), "selective_loss");
    EXPECT_EQ(state.at("from"), 100.0);
    EXPECT_EQ(state.at("to"), 120.0);
    EXPECT_EQ(state.at("overlay").at("selected"), 100);  // the controls of the window
    EXPECT_EQ(state.at("overlay").at("lost"), 100);
    EXPECT_EQ(state.at("overlay").at("kinds"), json({"control"}));
}

TEST(SelectiveLoss, TheStateOfOtherPatternsIsUnchanged) {
    auto laid = makeDrop(pattern("packet_loss", {{"rate", 0.5}, {"duration", 20}}), 100.0, makeDrop({{"type", "random"}, {"value", 0.1}}));
    EXPECT_EQ(laid->state(110.0), (json{{"pattern", "packet_loss"}, {"from", 100.0}, {"to", 120.0}, {"base", json::object()}}));
}

TEST(SelectiveLoss, OverACombinationAndInsideOne) {
    // selective_loss over a combination of the WAN drops
    const json wan = {{"type", "combined"}, {"functions", {{{"type", "gilbert_elliott"}, {"mean_good_duration", 50}, {"mean_bad_duration", 1}},
                                                           {{"type", "random"}, {"value", 0.05}}}}};
    auto reference = makeDrop(wan, 0.0, nullptr, 8);
    auto laid = makeDrop(pattern("selective_loss", {{"topics", {"substation_2"}}}), 0.0, makeDrop(wan, 0.0, nullptr, 8));
    for (int i = 0; i < 4000; i++) {
        const double t = i * 0.05;
        const std::string topic = i % 3 == 0 ? "substation_2" : "substation_1";
        const bool by_base = losesMeasurement(*reference, t, topic);
        const bool lost = losesMeasurement(*laid, t, topic);
        if (topic == "substation_2") ASSERT_TRUE(lost) << t;
        else ASSERT_EQ(lost, by_base) << t;
    }

    // A combination that holds a selective function, as an element configured with both
    const json members = json::array({{{"type", "random"}, {"value", 0.0}}, {{"type", "selective"}, {"kinds", {"control"}}}});
    auto combined = makeDrop({{"type", "combined"}, {"functions", members}});
    EXPECT_TRUE(combined->decidesFromMessage());
    EXPECT_TRUE(losesControl(*combined, 1.0));
    EXPECT_FALSE(losesMeasurement(*combined, 1.0));
    EXPECT_EQ(combined->state(1.0).at("functions").at(1).at("lost"), 1);
}

TEST(SelectiveLoss, TwoPatternsOneOverTheOther) {
    // packet_loss over selective_loss: the controls of substation_1 are lost, and everything with packet_loss rate 1
    auto selective_first = makeDrop(pattern("selective_loss", {{"topics", {"substation_1"}}, {"duration", 100}}), 0.0, nullptr);
    auto both = makeDrop(pattern("packet_loss", {{"rate", 1.0}, {"delay", 10}, {"duration", 10}}), 0.0, selective_first);
    EXPECT_TRUE(both->decidesFromMessage());
    EXPECT_TRUE(losesMeasurement(*both, 5.0, "substation_1"));
    EXPECT_FALSE(losesMeasurement(*both, 5.0, "substation_2"));
    EXPECT_TRUE(losesMeasurement(*both, 15.0, "substation_2"));   // the packet loss in its window
    EXPECT_FALSE(losesMeasurement(*both, 25.0, "substation_2"));
    EXPECT_TRUE(losesMeasurement(*both, 25.0, "substation_1"));   // the selective loss carries on under it
    EXPECT_FALSE(losesMeasurement(*both, 105.0, "substation_1")); // and ends

    // selective_loss over selective_loss: each one keeps its selection
    auto commands = makeDrop(pattern("selective_loss", {{"kinds", {"control"}}}), 0.0, nullptr);
    auto and_source = makeDrop(pattern("selective_loss", {{"topics", {"substation_3"}}, {"duration", 10}}), 0.0, commands);
    EXPECT_TRUE(losesControl(*and_source, 1.0));
    EXPECT_TRUE(losesMeasurement(*and_source, 1.0, "substation_3"));
    EXPECT_FALSE(losesMeasurement(*and_source, 1.0, "substation_4"));
    EXPECT_FALSE(losesMeasurement(*and_source, 11.0, "substation_3"));
    EXPECT_TRUE(losesControl(*and_source, 11.0));

    // clear gives the element its function back
    auto cleared = makeDrop(pattern("clear"), 12.0, and_source);
    EXPECT_FALSE(cleared->decidesFromMessage());
    EXPECT_FALSE(losesControl(*cleared, 13.0));
}

TEST(SelectiveLoss, DumpAndRestoreInTheMiddleOfTheWindowContinuesIdenticallyWithTheCounters) {
    auto base = makeDrop({{"type", "random"}, {"value", 0.1}}, 0.0, nullptr, 21);
    auto laid = makeDrop(pattern("selective_loss", {{"share", 0.5}, {"rate", 0.4}, {"duration", 100}}), 0.0, base, 22);
    const auto send = [](DropFunction& f, int i) { return losesMeasurement(f, i * 0.05, "substation_" + std::to_string(i % 41)); };
    for (int i = 0; i < 1000; i++) send(*laid, i);  // until t = 50
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(laid));
    EXPECT_TRUE(restored->decidesFromMessage());
    EXPECT_EQ(restored->state(50.0), laid->state(50.0));
    for (int i = 1000; i < 3000; i++) ASSERT_EQ(send(*restored, i), send(*laid, i)) << i;  // past the end of the window
    EXPECT_EQ(restored->state(150.0), laid->state(150.0));
    EXPECT_GT(laid->state(150.0).at("overlay").at("lost").get<uint64_t>(), 0u);
}

TEST(SelectiveLoss, InvalidParametersAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"rate", 0.5}}), true), "Pattern 'selective_loss': give at least one of 'topics', 'destinations', 'signals', 'kinds', or a 'share' below 1"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"kinds", {"control"}}, {"source", "x"}}), true),
                         "Pattern 'selective_loss': unknown parameter 'source' (delay, duration, topics, destinations, signals, kinds, share, per, rate, selection_seed)"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"kinds", {"command"}}}), true), "Pattern 'selective_loss': unknown kind 'command'"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"share", 2}}), true), "Pattern 'selective_loss': 'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"kinds", {"control"}}, {"rate", 0}}), true), "Pattern 'selective_loss': 'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"kinds", {"control"}}, {"duration", 0}}), true), "'duration' must be positive"));
    EXPECT_TRUE(contains(refusal(pattern("selective_loss", {{"kinds", {"control"}}})), "send it as \"drop_function\""));
    EXPECT_TRUE(contains(refusal(pattern("grey_hole"), true), "packet_loss, selective_loss, clear"));
}
