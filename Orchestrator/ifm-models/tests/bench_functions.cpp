/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Throughput of the IFM delay, drop and corruption functions: messages per second per function, single core.
// The PSCC 2026 national case needs about 500 000 signals/s through paths of ~5 elements, i.e. a few million
// element applications per second. Run: ./ifm_bench_functions

#include "CommunicationLinks.h"
#include "ContingencyPatterns.h"
#include "IntegrityCheck.h"
#include "IntegrityFunctions.h"
#include "IntegrityPatterns.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "PlausibilityCheck.h"
#include "QueueDelayFunction.h"
#include "SelectiveDrop.h"
#include "StochasticDelayFunctions.h"
#include "StochasticDropFunctions.h"

#include <toml++/toml.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

struct BenchInfo : public InformationReceived {
    BenchInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    operator std::string() const override { return "BenchInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

/** A link of the core given a drop function directly (no registry, no orchestrator). */
struct BenchLink : public CommunicationLink {
    explicit BenchLink(std::shared_ptr<DropFunction> function) : CommunicationLink("SUBSTATION_12", "SCADA", "bench") { drop_function_ = std::move(function); }
};

/** A link of the core given corruption functions directly. */
struct BenchCheckLink : public CommunicationLink {
    BenchCheckLink() : CommunicationLink("SUBSTATION_12", "SCADA", "bench") {}
    void add(std::shared_ptr<CorruptionFunction> function) { corruption_functions_.push_back(std::move(function)); }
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

    // Drop functions as an element applies them: a link of the core with the function, and a measurement or a control
    // through CommunicationElement::apply (the whole path of an element without delay or corruption function).
    const auto wan_drops = [](uint64_t seed) {
        std::vector<std::shared_ptr<DropFunction>> drops;
        drops.push_back(std::make_shared<ifm::GilbertElliottDrop>(GilbertElliottProcess(3600.0, 0.5, TimeFunction(1e-6), TimeFunction(0.7), seed)));
        drops.push_back(std::make_shared<ifm::OutageRepairDrop>(
            OutageRepairProcess(ShiftedDistribution::exponential(1e7), ShiftedDistribution::lognormal(300.0, 150.0), seed + 1)));
        return std::make_shared<ifm::CombinedDrop>(std::move(drops));
    };
    const auto tm = tase2::Tase2Extension("id", tase2::SignalisationType::TM, tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false);
    MeasurementReceived element_measurement(MeasurementSent("SUBSTATION_12_BAY_1_P_value", Value(100.0), 0.0, "SCADA", {}, "substation_12", tm), 0.0);
    ControlReceived element_control(ControlSent("SUBSTATION_12_BAY_1_breaker", Value(true), 0.0, "SUBSTATION_12", {}, "SCADA", std::nullopt), 0.0);
    auto element_drop = [&](const char* name, std::shared_ptr<DropFunction> function, bool control = false) {
        BenchLink link(std::move(function));
        if (control) {
            bench(name, [&](double t) { element_control.time_received = t; return link.apply(element_control) ? 1.0 : 0.0; });
        } else {
            bench(name, [&](double t) { element_measurement.time_received = t; return link.apply(element_measurement) ? 1.0 : 0.0; });
        }
    };
    element_drop("Element: random drop 1 %", std::make_shared<ifm::TimeVaryingRandomDrop>(TimeFunction(0.01), 23));
    element_drop("Element: random drop 1 %, a control", std::make_shared<ifm::TimeVaryingRandomDrop>(TimeFunction(0.01), 23), true);
    element_drop("Element: WAN profile combined drops", wan_drops(24));
    element_drop("Element: packet_loss over the WAN drops",
                 std::make_shared<ifm::WindowedDrop>(wan_drops(26), std::make_shared<ifm::TimeVaryingRandomDrop>(TimeFunction(0.01), 28), 0.0, 500.0, "packet_loss", 0.0));

    // Selective loss: the message of substation_12 is not selected by three other topics, then selected by its own
    const nlohmann::json other_topics = {"substation_1", "substation_2", "PL*"};
    const nlohmann::json own_topic = {"substation_1", "substation_12", "PL*"};
    element_drop("Element: selective, 3 topics, not selected", ifm::SelectiveDrop::fromJson({{"topics", other_topics}}, 29));
    element_drop("Element: selective, 3 topics, selected", ifm::SelectiveDrop::fromJson({{"topics", own_topic}}, 29));
    element_drop("Element: selective, commands, a measurement", ifm::SelectiveDrop::fromJson({{"kinds", {"control"}}}, 29));
    element_drop("Element: selective, commands, a command", ifm::SelectiveDrop::fromJson({{"kinds", {"control"}}}, 29), true);
    element_drop("Element: selective, 3 topics, rate 0.5", ifm::SelectiveDrop::fromJson({{"topics", own_topic}, {"rate", 0.5}}, 29));
    element_drop("Element: selective_loss over the WAN drops",
                 std::make_shared<ifm::WindowedDrop>(wan_drops(30), ifm::SelectiveDrop::fromJson({{"topics", own_topic}}, 32), 0.0, 500.0, "selective_loss", 0.0));
    {
        // A share of the sources: 64 substations in turn, each message hashed by its topic
        std::vector<MeasurementReceived> sources;
        for (int k = 0; k < 64; k++)
            sources.emplace_back(MeasurementSent("BAY_1_P_value", Value(100.0), 0.0, "SCADA", {}, "substation_" + std::to_string(k), tm), 0.0);
        BenchLink link(ifm::SelectiveDrop::fromJson({{"share", 0.5}}, 33));
        int turn = 0;
        bench("Element: selective, share 0.5 of 64 sources", [&](double t) {
            MeasurementReceived& m = sources[static_cast<size_t>(turn++ & 63)];
            m.time_received = t;
            return link.apply(m) ? 1.0 : 0.0;
        });
    }
    {
        // A link of a network whose queue is stalled: the element keeps each message the queue holds, then lets them go
        // at the clear (the rest of the path and the emission, through the event loop of the orchestrator)
        const auto dir = std::filesystem::temp_directory_path() / ("ifm_bench_functions_" + std::to_string(getpid()));
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "cyber_config.json") << R"({"links": [{"from": "SUBSTATION_12", "fromtype": "FIELD", "to": "SCADA", "totype": "SCADA"}]})";
        Orchestrator::create(dir, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), 0.0, 1e7, "ifm_bench_functions");
        {
            NetworkGraph graph(dir / "cyber_config.json", "SCADA", std::nullopt, 1);
            CommunicationLink& stalled = graph.getLinkOrThrow("SUBSTATION_12", "SCADA");
            stalled.setDelayFunction({{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 60}});
            stalled.setDelayFunction({{"type", "pattern"}, {"pattern", "stall"}, {"duration", 1e6}});
            MeasurementReceived m(MeasurementSent("SUBSTATION_12_BAY_1_P_value", Value(100.0), 0.0, "SCADA", graph.getPath("SUBSTATION_12", "SCADA"), "substation_12", tm), 0.0);
            const int n = 200000;
            bench("Element: queue stalled, a message held", [&](double t) { m.time_received = t; return stalled.apply(m) ? 1.0 : 0.0; }, n);
            double delivered = 0;
            Orchestrator::get().subscribe<MeasurementReceived>([&delivered](const MeasurementReceived&) { delivered++; });
            const auto start = std::chrono::steady_clock::now();
            stalled.setDelayFunction({{"type", "pattern"}, {"pattern", "clear"}});
            Orchestrator::get().run(1e6);
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            std::printf("%-44s %8.1f M msg/s   (%5.1f ns/msg, checksum %.3g)\n", "Element: queue stalled, released at the clear", n / seconds / 1e6,
                        seconds / n * 1e9, delivered);
        }
        // A backup path: idle (the primary is up), then carrying (the primary has failed; same queue on both paths)
        const nlohmann::json queue = {{"type", "queue"}, {"link_rate_bps", 100e6}, {"message_size_bytes", 60}, {"propagation_delay", 0.01}};
        const auto element_with = [&](const char* name, bool with_queue, const nlohmann::json& backup, bool failed) {
            NetworkGraph graph(dir / "cyber_config.json", "SCADA", std::nullopt, 1);
            CommunicationLink& link = graph.getLinkOrThrow("SUBSTATION_12", "SCADA");
            if (with_queue) link.setDelayFunction(queue);
            if (!backup.is_null()) link.setBackup(backup);
            if (failed) link.setDropFunction({{"type", "pattern"}, {"pattern", "failure"}});
            MeasurementReceived m(MeasurementSent("SUBSTATION_12_BAY_1_P_value", Value(100.0), 0.0, "SCADA", graph.getPath("SUBSTATION_12", "SCADA"), "substation_12", tm), 0.0);
            // Messages from the clock on (the run above has moved it): the failure has begun for all of them
            const double now = Orchestrator::get().getCurrentTime();
            bench(name, [&](double t) { m.time_received = now + t; return link.apply(m) ? 1.0 : m.time_received - now - t; });
        };
        const nlohmann::json same_queue = {{"switchover", 0}, {"delay_function", queue}};
        element_with("Element: no function, no backup", false, nullptr, false);
        element_with("Element: no function, idle backup", false, same_queue, false);
        element_with("Element: queue, no backup", true, nullptr, false);
        element_with("Element: queue, idle backup", true, same_queue, false);
        element_with("Element: queue, carried by the backup", true, same_queue, true);
        element_with("Element: queue, failed, no backup", true, nullptr, true);
        {
            // What a message without a mark costs at the end of its path: the test of its mark (NetworkGraph::pathEnded)
            NetworkGraph graph(dir / "cyber_config.json", "SCADA", std::nullopt, 1);
            MeasurementReceived m(MeasurementSent("SUBSTATION_12_BAY_1_P_value", Value(100.0), 0.0, "SCADA", graph.getPath("SUBSTATION_12", "SCADA"), "substation_12", tm), 0.0);
            bench("Delivery: the loop alone", [&](double t) { m.time_received = t; return m.time_received; });
            bench("Delivery: the test of the mark, no mark", [&](double t) { m.time_received = t; graph.pathEnded(m, false); return m.time_received; });
        }
        std::filesystem::remove_all(dir);
    }

    // Corruption functions. Sixty-four measurements with their own identifiers cross the function in turn; the first
    // row is the loop alone (no function), to subtract from the others.
    std::vector<MeasurementReceived> pool;
    for (int k = 0; k < 64; k++) {
        const bool status = k % 4 == 3;
        MeasurementSent sent("SUBSTATION_12_BAY_" + std::to_string(k) + (status ? "_state_value" : "_P_value"), status ? Value(true) : Value(100.0), 0.0, "SCADA", {},
                             "substation_12", tase2::Tase2Extension("id", status ? tase2::SignalisationType::TS : tase2::SignalisationType::TM,
                                                                    tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false));
        pool.emplace_back(sent, 0.0);
    }
    int next = 0;
    auto corruption = [&](const char* name, CorruptionFunction* function) {
        next = 0;
        bench(name, [&](double t) {
            MeasurementReceived& m = pool[static_cast<size_t>(next++ & 63)];
            const bool status = std::holds_alternative<bool>(m.value.value);
            m.value = status ? Value(true) : Value(100.0 + 1e-3 * t);
            m.tase2_data->validity = tase2::QUALITY_VALIDITY_GOOD;
            m.time_received = t;
            if (function) function->apply(m);
            return m.value.to_double();
        });
    };
    auto integrity = [&](const char* name, nlohmann::json config, uint64_t seed = 21) {
        auto function = ifm::IntegrityFunction::fromJson(config, seed, 0.0);
        corruption(name, function.get());
    };
    const nlohmann::json tolerance = {{"abs_tolerance", 0.5}};
    const nlohmann::json tolerance_and_rate = {{"abs_tolerance", 0.5}, {"max_rate", 0.05}};
    nlohmann::json long_list = nlohmann::json::array(), long_list_same_length = nlohmann::json::array();
    for (int k = 0; k < 100; k++) {
        long_list.push_back("OTHER_" + std::to_string(k));
        long_list_same_length.push_back("SUBSTATION_99_BAY_" + std::to_string(10 + k % 90) + "_P_value");
    }

    corruption("Corruption: the loop alone (no function)", nullptr);
    ShiftMeasurementCorruption legacy_shift(15, 1.0, 2.0);  // core legacy: one draw per message
    corruption("ShiftMeasurementCorruption (legacy)", &legacy_shift);
    RandomNoiseMeasurementCorruption legacy_noise(16, 0.5, {-1.0, 1.0});
    corruption("RandomNoiseMeasurementCorruption (legacy)", &legacy_noise);

    integrity("Integrity, before its window", {{"type", "bias"}, {"value", 1.0}, {"start", 1e9}});
    integrity("Integrity, after its window", {{"type", "bias"}, {"value", 1.0}, {"start", -10.0}, {"duration", 5.0}});
    integrity("Integrity, no signal of its kind", {{"type", "bias"}, {"value", 1.0}, {"kinds", {"control"}}});
    integrity("Integrity, 3 identifiers, none here", {{"type", "bias"}, {"value", 1.0}, {"signals", {"OTHER_1", "OTHER_2", "SUBSTATION_12_BAY_99_P_value"}}});
    integrity("Integrity, 100 identifiers, none here", {{"type", "bias"}, {"value", 1.0}, {"signals", long_list}});
    integrity("Integrity, 100 identifiers, same length", {{"type", "bias"}, {"value", 1.0}, {"signals", long_list_same_length}});
    integrity("Integrity, pattern SUB*_Q_value, none here", {{"type", "bias"}, {"value", 1.0}, {"signals", {"SUB*_Q_value"}}});
    integrity("Integrity, pattern *BAY*_Q_*, none here", {{"type", "bias"}, {"value", 1.0}, {"signals", {"*BAY*_Q_*"}}});
    integrity("Integrity, topic of another substation", {{"type", "bias"}, {"value", 1.0}, {"topics", {"substation_13"}}});

    integrity("bias, every analogue signal", {{"type", "bias"}, {"value", 1.0}});
    integrity("bias, pattern SUBSTATION_12_*", {{"type", "bias"}, {"value", 1.0}, {"signals", {"SUBSTATION_12_*"}}});
    integrity("bias, share 0.5 of the signals", {{"type", "bias"}, {"value", 1.0}, {"share", 0.5}});
    integrity("gain", {{"type", "gain"}, {"factor", 1.05}});
    integrity("drift", {{"type", "drift"}, {"rate", 0.01}, {"cap", 5.0}});
    integrity("noise", {{"type", "noise"}, {"stddev", 0.5}});
    integrity("spikes, 1 % of the messages", {{"type", "spikes"}, {"probability", 0.01}, {"magnitude", 20.0}});
    integrity("constant", {{"type", "constant"}, {"value", 0.0}});
    integrity("out_of_range", {{"type", "out_of_range"}, {"plausibility", {{"min", 0.0}, {"max", 400.0}}}});
    integrity("frozen (state per signal)", {{"type", "frozen"}});
    integrity("replay, 10 s recorded (state per signal)", {{"type", "replay"}, {"record", 10.0}});
    integrity("wrong_state", {{"type", "wrong_state"}});
    integrity("quality", {{"type", "quality"}, {"validity", "questionable"}});
    integrity("bias, credible (tolerance)", {{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}, {"plausibility", tolerance}});
    integrity("bias, credible (tolerance and rate)", {{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}, {"plausibility", tolerance_and_rate}});
    integrity("noise, credible (tolerance and rate)", {{"type", "noise"}, {"stddev", 0.5}, {"credibility", "credible"}, {"plausibility", tolerance_and_rate}});
    integrity("bias, non-credible (tolerance)", {{"type", "bias"}, {"value", 0.1}, {"credibility", "non_credible"}, {"plausibility", tolerance}});
    integrity("bias, non-credible, no plausibility (marks)", {{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}});

    // Integrity contingencies, as an element applies them: each message crosses its list of corruption functions, the
    // configured ones then the contingencies laid over them. The first row is an element that has neither; the last
    // one is the cost of a contingency that is over, which an element pays until it removes it at the end of its window.
    auto element = [&](const char* name, std::vector<std::shared_ptr<CorruptionFunction>> functions) {
        next = 0;
        bench(name, [&](double t) {
            MeasurementReceived& m = pool[static_cast<size_t>(next++ & 63)];
            const bool status = std::holds_alternative<bool>(m.value.value);
            m.value = status ? Value(true) : Value(100.0 + 1e-3 * t);
            m.tase2_data->validity = tase2::QUALITY_VALIDITY_GOOD;
            m.time_received = t;
            for (auto& function : functions) function->apply(m);
            return m.value.to_double();
        });
    };
    auto contingency = [](nlohmann::json command, uint64_t seed, double now = 0.0) -> std::shared_ptr<CorruptionFunction> {
        command["type"] = "pattern";
        const ifm::IntegrityPattern pattern = ifm::expandIntegrityPattern(command, now);
        return ifm::IntegrityFunction::fromJson(pattern.function, seed, now);
    };
    auto configured_bias = [] { return ifm::IntegrityFunction::fromJson({{"type", "bias"}, {"value", 1.0}}, 30, 0.0); };
    element("Element: no function, no contingency", {});
    element("Element: contingency falsified_values", {contingency({{"pattern", "falsified_values"}, {"bias", 1.0}}, 31)});
    element("Element: contingency noisy_values", {contingency({{"pattern", "noisy_values"}, {"stddev", 0.5}}, 32)});
    element("Element: contingency frozen_values", {contingency({{"pattern", "frozen_values"}}, 33)});
    element("Element: contingency replayed_values", {contingency({{"pattern", "replayed_values"}, {"record", 10.0}}, 34)});
    element("Element: contingency sensor_drift", {contingency({{"pattern", "sensor_drift"}, {"rate", 0.01}, {"cap", 5.0}}, 35)});
    element("Element: contingency wrong_states", {contingency({{"pattern", "wrong_states"}}, 36)});
    element("Element: contingency bad_quality", {contingency({{"pattern", "bad_quality"}}, 37)});
    element("Element: contingency noisy_values, credible", {contingency({{"pattern", "noisy_values"}, {"stddev", 0.5}, {"credibility", "credible"}, {"plausibility", tolerance_and_rate}}, 38)});
    element("Element: bias configured, no contingency", {configured_bias()});
    element("Element: bias configured + noisy_values", {configured_bias(), contingency({{"pattern", "noisy_values"}, {"stddev", 0.5}}, 39)});
    element("Element: bias configured + two contingencies", {configured_bias(), contingency({{"pattern", "noisy_values"}, {"stddev", 0.5}}, 40),
                                                             contingency({{"pattern", "frozen_values"}, {"kinds", {"status"}}}, 41)});
    element("Element: bias configured + one that is over", {configured_bias(), contingency({{"pattern", "noisy_values"}, {"stddev", 0.5}, {"duration", 5.0}}, 42, -10.0)});

    // Plausibility checks applied by a link of the core (CommunicationElement::apply, no delay or drop function): the
    // 64 measurements in turn, all accepted (a value moves by 1e-3 per second). The first row is the link without a
    // function, to subtract from the others.
    {
        const nlohmann::json range = {{"min", 0.0}, {"max", 420.0}};
        const nlohmann::json range_and_rate = {{"min", 0.0}, {"max", 420.0}, {"max_rate", 2.0}};
        auto checked = [&](const char* name, std::vector<nlohmann::json> configs) {
            BenchCheckLink link;
            uint64_t seed = 50;
            for (const auto& config : configs) link.add(ifm::PlausibilityCheckFunction::fromJson(config, seed++));
            next = 0;
            bench(name, [&](double t) {
                MeasurementReceived& m = pool[static_cast<size_t>(next++ & 63)];
                const bool status = std::holds_alternative<bool>(m.value.value);
                m.value = status ? Value(true) : Value(100.0 + 1e-3 * t);
                m.tase2_data->validity = tase2::QUALITY_VALIDITY_GOOD;
                m.time_received = t;
                return link.apply(m) ? -1.0 : m.value.to_double() + m.tase2_data->validity;
            });
        };
        const auto check = [](const nlohmann::json& plausibility, nlohmann::json more = nlohmann::json::object()) {
            nlohmann::json c = {{"type", "plausibility_check"}, {"plausibility", plausibility}};
            c.update(more);
            return c;
        };
        checked("Element: no corruption function", {});
        checked("Check, not selected by its kind", {check(range, {{"kinds", {"control"}}})});
        checked("Check, not selected by its topic", {check(range, {{"topics", {"substation_13"}}})});
        checked("Check, not selected by its signals", {check(range, {{"signals", {"*_Q_value"}}})});
        checked("Check, range only", {check(range)});
        checked("Check, range and rate", {check(range_and_rate)});
        checked("Check, range, hold_last", {check(range, {{"action", "hold_last"}})});
        checked("Check, range and rate, hold_last", {check(range_and_rate, {{"action", "hold_last"}})});

        // The same with 131072 signals in turn, whose states do not stay in the caches (the first row: no function)
        std::vector<MeasurementReceived> many;
        many.reserve(131072);
        const auto tm = tase2::Tase2Extension("id", tase2::SignalisationType::TM, tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false);
        for (int k = 0; k < 131072; k++)
            many.emplace_back(MeasurementSent("SUBSTATION_" + std::to_string(k / 16) + "_BAY_" + std::to_string(k % 16) + "_P_value", Value(100.0), 0.0, "SCADA", {},
                                              "substation_" + std::to_string(k / 16), tm), 0.0);
        auto checked_many = [&](const char* name, std::vector<nlohmann::json> configs) {
            BenchCheckLink link;
            uint64_t seed = 60;
            for (const auto& config : configs) link.add(ifm::PlausibilityCheckFunction::fromJson(config, seed++));
            size_t turn = 0;
            bench(name, [&](double t) {
                MeasurementReceived& m = many[turn++ & 131071];
                m.value = Value(100.0 + 1e-3 * t);
                m.time_received = t;
                return link.apply(m) ? -1.0 : m.value.to_double() + m.tase2_data->validity;
            });
        };
        checked_many("131072 signals: no corruption function", {});
        checked_many("131072 signals: check, range only", {check(range)});
        checked_many("131072 signals: check, range and rate", {check(range_and_rate, {{"max_signals", 131072}})});
        checked_many("131072 signals: check, rate, hold_last", {check(range_and_rate, {{"max_signals", 131072}, {"action", "hold_last"}})});
    }

    // Integrity checks applied by a link of the core: the 64 measurements in turn, credible or all non-credible. The
    // first row is the link without a function, to subtract from the others.
    {
        auto integrity_checked = [&](const char* name, const nlohmann::json& config, uint8_t mark, bool reset = false) {
            BenchCheckLink link;
            auto function = config.is_null() ? nullptr : ifm::IntegrityCheckFunction::fromJson(config, ifm::FunctionContext{80, 0.0});
            if (reset) {
                // A rejection that starts a reset of every message of the neighbour for the whole run
                MeasurementReceived first = pool[0];
                message_mark::current() = message_mark::kNonCredible;
                function->apply(first);
                message_mark::current() = 0;
            }
            if (function) link.add(function);
            next = 0;
            bench(name, [&](double t) {
                MeasurementReceived& m = pool[static_cast<size_t>(next++ & 63)];
                const bool status = std::holds_alternative<bool>(m.value.value);
                m.value = status ? Value(true) : Value(100.0 + 1e-3 * t);
                m.tase2_data->validity = tase2::QUALITY_VALIDITY_GOOD;
                message_mark::current() = mark;
                m.time_received = t;
                return link.apply(m) ? -1.0 : m.value.to_double() + m.tase2_data->validity + message_mark::current();
            });
        };
        const nlohmann::json integrity_check = {{"type", "integrity_check"}};
        integrity_checked("Element: no corruption function, a mark", nullptr, 0);
        integrity_checked("Integrity check, a credible message", integrity_check, 0);
        integrity_checked("Integrity check, non-credible, drop", integrity_check, message_mark::kNonCredible);
        integrity_checked("Integrity check, non-credible, flag", {{"type", "integrity_check"}, {"action", "flag"}}, message_mark::kNonCredible);
        integrity_checked("Integrity check, non-credible, count", {{"type", "integrity_check"}, {"action", "count"}}, message_mark::kNonCredible);
        integrity_checked("Integrity check, non-credible, trust", {{"type", "integrity_check"}, {"action", "trust"}}, message_mark::kNonCredible);
        integrity_checked("Integrity check, non-credible, not covered", {{"type", "integrity_check"}, {"kinds", {"control"}}}, message_mark::kNonCredible);
        integrity_checked("Integrity check, credible, reset in progress", {{"type", "integrity_check"}, {"session_reset", 1e12}}, 0, true);
    }

    return 0;
}
