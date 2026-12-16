/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Throughput of the IFM delay and drop functions: messages per second per function, single core.
// The PSCC 2026 national case needs about 500 000 signals/s through paths of ~5 elements, i.e. a few million
// element applications per second. Run: ./ifm_bench_functions

#include "ContingencyPatterns.h"
#include "QueueDelayFunction.h"
#include "StochasticDelayFunctions.h"
#include "StochasticDropFunctions.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

namespace {

struct BenchInfo : public InformationReceived {
    BenchInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    operator std::string() const override { return "BenchInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

template <class F>
void bench(const char* name, F&& apply, int n = 5000000) {
    auto start = std::chrono::steady_clock::now();
    double do_not_optimize = 0;
    for (int i = 0; i < n; i++) do_not_optimize += apply(i * 1e-4);
    auto end = std::chrono::steady_clock::now();
    double seconds = std::chrono::duration<double>(end - start).count();
    std::printf("%-44s %8.1f M msg/s   (%5.1f ns/msg, checksum %.3g)\n", name, n / seconds / 1e6, seconds / n * 1e9, do_not_optimize);
}

}  // namespace

int main() {
    using namespace ifm;

    FixedDelay fixed(0.1);  // core legacy
    bench("FixedDelay (legacy constant)", [&](double t) { BenchInfo i(t); fixed.apply(i); return i.time_received; });

    ifm::TimeVaryingFixedDelay ramp(TimeFunction::ramp(100.0, 160.0, 0.1, 2.0), true);
    bench("FixedDelay (ramp + fifo)", [&](double t) { BenchInfo i(t); ramp.apply(i); return i.time_received; });

    GaussianDelay gauss(0.1, 0.01, 1);  // core legacy
    bench("GaussianDelay (legacy)", [&](double t) { BenchInfo i(t); gauss.apply(i); return i.time_received; });

    ifm::DistributionDelay lognormal(ShiftedDistribution::lognormal(0.1, 0.03, 0.01), 2, true);
    bench("DistributionDelay lognormal + fifo", [&](double t) { BenchInfo i(t); lognormal.apply(i); return i.time_received; });

    ifm::DistributionDelay gamma(ShiftedDistribution::fromJson({{"type", "gamma"}, {"mean", 0.1}, {"stddev", 0.03}}), 3);
    bench("DistributionDelay gamma", [&](double t) { BenchInfo i(t); gamma.apply(i); return i.time_received; });

    ifm::DistributionDelay pareto(ShiftedDistribution::fromJson({{"type", "pareto"}, {"scale", 0.05}, {"alpha", 2.5}}), 4);
    bench("DistributionDelay pareto", [&](double t) { BenchInfo i(t); pareto.apply(i); return i.time_received; });

    ifm::DistributionDelay varying(ShiftedDistribution::fromJson({{"type", "exponential"}, {"mean", {{"type", "ramp"}, {"start", 100}, {"end", 200}, {"from", 0.1}, {"to", 1.0}}}}), 5);
    bench("DistributionDelay exponential, mean(t)", [&](double t) { BenchInfo i(t); varying.apply(i); return i.time_received; });

    ifm::TimeVaryingRandomDrop random(TimeFunction(0.01), 6);
    bench("RandomDrop (constant rate)", [&](double t) { return random.apply(t) ? 1.0 : 0.0; });

    ifm::TimeVaryingRandomDrop random_t(TimeFunction::step(300.0, 0.0, 0.3), 7);
    bench("RandomDrop (step rate)", [&](double t) { return random_t.apply(t) ? 1.0 : 0.0; });

    ifm::GilbertElliottDrop ge(GilbertElliottProcess(100.0, 2.0, TimeFunction(0.0), TimeFunction(1.0), 8));
    bench("GilbertElliottDrop", [&](double t) { return ge.apply(t) ? 1.0 : 0.0; });

    ifm::GilbertElliottDrop ge_fast(GilbertElliottProcess(0.01, 0.01, TimeFunction(0.1), TimeFunction(0.9), 9));
    bench("ifm::GilbertElliottDrop (10 ms sojourns)", [&](double t) { return ge_fast.apply(t) ? 1.0 : 0.0; });

    ifm::OutageRepairDrop outage(OutageRepairProcess(ShiftedDistribution::exponential(3600.0), ShiftedDistribution::lognormal(600.0, 300.0), 10));
    bench("OutageRepairDrop", [&](double t) { return outage.apply(t) ? 1.0 : 0.0; });

    std::vector<std::shared_ptr<DropFunction>> profile_drops;
    profile_drops.push_back(std::make_shared<ifm::GilbertElliottDrop>(
        GilbertElliottProcess(3600.0, 0.5, TimeFunction(1e-6), TimeFunction(0.7), 11)));
    profile_drops.push_back(std::make_shared<ifm::OutageRepairDrop>(
        OutageRepairProcess(ShiftedDistribution::exponential(1e7), ShiftedDistribution::lognormal(300.0, 150.0), 12)));
    ifm::CombinedDrop combined(std::move(profile_drops));
    bench("Generated WAN profile combined drops", [&](double t) { return combined.apply(t) ? 1.0 : 0.0; });

    // Queues (arrivals every 0.1 ms in the bench loop, so the link must be fast enough not to saturate)
    auto link = ifm::QueueDelay::fromJson({{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}}, 11, 0.0);
    bench("Queue, link rate (in order)", [&](double t) { BenchInfo i(t); link->applyWithLoss(i); return i.time_received; });

    auto mm1 = ifm::QueueDelay::fromJson({{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.00007}}}, {"max_queue_messages", 50}}, 12, 0.0);
    bench("Queue, exponential service + buffer", [&](double t) { BenchInfo i(t); mm1->applyWithLoss(i); return i.time_received; });

    auto flood = ifm::QueueDelay::fromJson({{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 60}, {"max_backlog_seconds", 2.0},
                                            {"background_load", {{"type", "hold"}, {"times", {100, 300}}, {"values", {0.2, 1.3, 0.2}}}}}, 13, 0.0);
    bench("Queue, fluid flood background", [&](double t) { BenchInfo i(t); flood->applyWithLoss(i); return i.time_received; });

    // Out of order: two interleaved sources, the second one 30 ms later at the element
    auto shared = ifm::QueueDelay::fromJson({{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 600}}, 14, 0.0);
    int k = 0;
    bench("Queue, out-of-order arrivals", [&](double t) { BenchInfo i(t); if (k++ & 1) i.time_received += 0.03; shared->applyWithLoss(i); return i.time_received; });

    // Contingency patterns while they act (the bench loop covers 500 s; every pattern is sent at t = 0)
    const nlohmann::json pattern_link = {{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};
    const auto with_pattern = [&pattern_link](nlohmann::json pattern, uint64_t seed) {
        auto queue = ifm::QueueDelay::fromJson(pattern_link, seed, 0.0);
        pattern["type"] = "pattern";
        queue->reconfigure(pattern, pattern_link, 0.0, true);
        return queue;
    };
    auto pulsed = with_pattern({{"pattern", "pulsed_flood"}, {"period", 10}, {"duty", 0.5}, {"intensity", 1.3}, {"duration", 500}}, 15);
    bench("Queue, pattern pulsed_flood, 50 bursts", [&](double t) { BenchInfo i(t); pulsed->applyWithLoss(i); return i.time_received; });

    auto pulsed_forever = with_pattern({{"pattern", "pulsed_flood"}, {"period", 10}, {"duty", 0.5}, {"intensity", 1.3}}, 16);
    bench("Queue, pattern pulsed_flood, no end", [&](double t) { BenchInfo i(t); pulsed_forever->applyWithLoss(i); return i.time_received; });

    auto stalled = with_pattern({{"pattern", "stall"}, {"duration", 500}}, 17);
    bench("Queue, pattern stall, every message held", [&](double t) { BenchInfo i(t); stalled->applyWithLoss(i); return i.time_received; });

    auto recovering = with_pattern({{"pattern", "degraded_capacity"}, {"factor", 0.5}, {"extra_delay", 0.01}, {"duration", 100}, {"recovery", 400}}, 18);
    bench("Queue, pattern degraded_capacity, recovery", [&](double t) { BenchInfo i(t); recovering->applyWithLoss(i); return i.time_received; });

    auto fading = with_pattern({{"pattern", "ddos"}, {"intensity", 1.2}, {"ramp", 5}, {"duration", 100}, {"recovery", 400}}, 19);
    bench("Queue, pattern ddos, recovery", [&](double t) { BenchInfo i(t); fading->applyWithLoss(i); return i.time_received; });

    // An outage of 2 s every 10 s laid over the drops of the generated WAN profile, as the pattern periodic_outage does
    std::vector<std::shared_ptr<DropFunction>> base_drops;
    base_drops.push_back(std::make_shared<ifm::GilbertElliottDrop>(
        GilbertElliottProcess(3600.0, 0.5, TimeFunction(1e-6), TimeFunction(0.7), 20)));
    base_drops.push_back(std::make_shared<ifm::OutageRepairDrop>(
        OutageRepairProcess(ShiftedDistribution::exponential(1e7), ShiftedDistribution::lognormal(300.0, 150.0), 21)));
    ifm::WindowedDrop periodic(std::make_shared<ifm::CombinedDrop>(std::move(base_drops)),
                               std::make_shared<ifm::OutageRepairDrop>(OutageRepairProcess(ShiftedDistribution::fixed(8.0), ShiftedDistribution::fixed(2.0), 22, 0.0, true, 0.0)),
                               0.0, 500.0, "periodic_outage", 0.0);
    bench("Pattern periodic_outage over the WAN drops", [&](double t) { return periodic.apply(t) ? 1.0 : 0.0; });

    return 0;
}
