/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// National-scale benchmark of the IFM delay functions: cost of the delay path of every message of a
// French-network-size cyber graph, in CPU seconds per simulated second, and the memory the functions keep.
//
// The synthetic graph has the public orders of magnitude of the national case: 6000 substations and 500 000 signals/s.
// As in the orchestrator, every substation (RTU) emits its batch of measurements at each coupling step and each
// message crosses the delay functions of its path at emission:
//   star: RTU link -> SCADA                       (the shape of the national configuration used today)
//   tree: RTU link -> ARP link (shared) -> SCADA  (the shape of the 4-bus example, 100 RTUs per ARP)
// Emission order: "grouped" (one RTU after the other, so a shared element sees arrivals far out of order, the hard
// case) or "interleaved" (message i of every RTU, then message i + 1, nearly in order).
//
// Real time on one core needs a result well below 1 CPU s per simulated second: the orchestrator also has to route,
// log and publish every message.
//
//   ./ifm_bench_national                       all scenarios
//   ./ifm_bench_national <scenario> [seconds]  one scenario (see the list printed by --list)
//
// Each line ends with a checksum of every delivery time of the run, bit for bit: a change of the functions that is
// meant to keep the results must keep it, for the same scenario and duration. A scenario with corruption functions
// has the delivery times of the same scenario without them (a corruption function never changes a time), and prints a
// checksum of the values delivered through the falsified links. A scenario that gives the same functions as integrity
// contingencies, by a live command, has both checksums of the scenario that configures them. A scenario with an
// integrity check prints what the check verified and rejected and, on a tree, the messages that entered the ARP links.

#include "IntegrityCheck.h"
#include "IntegrityFunctions.h"
#include "IntegrityPatterns.h"
#include "QueueDelayFunction.h"
#include "StochasticDelayFunctions.h"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

struct Message : public InformationReceived {
    Message(const char* id, Value v, std::optional<tase2::Tase2Extension> ext, int type)
        : InformationReceived(id, v, 0.0, "SCADA", {}, "topic", std::move(ext), 0.0), type_(type) {}
    operator std::string() const override { return "Message"; }
    int constexpr getType() const override { return type_; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
    int type_;
};

tase2::Tase2Extension extension(tase2::SignalisationType type) {
    return tase2::Tase2Extension("id", type, tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false);
}

double rssMb() {
    FILE* f = std::fopen("/proc/self/statm", "r");
    long pages = 0, resident = 0;
    if (f) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * 4096.0 / 1e6;
}

using nlohmann::json;
using Function = std::shared_ptr<DelayFunction>;

struct Scenario {
    const char* name;
    const char* description;
    bool tree;         // false: star
    bool interleaved;  // false: grouped
    json rtu_link;     // delay function of every RTU link ("fixed" or "queue")
    json arp_link;     // delay function of every ARP link (tree only)
    json scada_node;   // delay function of the SCADA node, or null
    int flooded_links; // number of RTU links given a 150 % flood from t = 5 s (0: none)
    bool live = false; // the flood is sent at t = 5 s as a live command ("update": true) instead of being configured
    bool steady = false; // every link is told its load and the coupling step: steady state, simulated only while flooded
    bool spread = false; // every link is told the coupling step only: simulated with arrivals spread over the step
    int corrupted_links = 0; // number of RTU links whose signals are falsified from t = 5 s (0: none)
    bool contingency = false; // they are falsified by integrity contingencies, sent at t = 5 s as a live command and removed at their end
    bool stall = false; // the live command is a stall of 10 s (the links forward nothing and keep what their buffer holds) instead of a flood
    bool non_credible = false; // the falsified links falsify the measurements non-credibly, without a plausibility check (a bias)
    int check = 0; // an integrity check ("drop") on the node every path ends with (1), or on each ARP node, the middle of the paths of a tree (2)
};

Function make(const json& config, uint64_t seed) {
    if (config.is_null()) return nullptr;
    if (config.at("type") == "fixed") return std::make_shared<FixedDelay>(config.at("delay").get<double>());
    return ifm::QueueDelay::fromJson(config, seed, 0.0);
}

struct Result {
    double cpu_per_sim_s;
    double ns_per_message;
    double rss_mb;
    double mean_delay;
    double max_delay;
    double lost_share;
    double live_us_per_command;
    uint64_t checksum;  // of every delivery time, bit for bit, and of the number of lost messages
    uint64_t crossed_corrupted_links = 0;  // messages that crossed a link with corruption functions
    uint64_t corrupted = 0;                // those delivered with another value
    uint64_t value_checksum = 0;           // of every value delivered through those links, bit for bit
    uint64_t verified = 0, rejected = 0;   // by the integrity checks
    uint64_t arp_entered = 0;              // messages that entered an ARP link (tree)
};

Result run(const Scenario& s, double seconds, int rtus = 6000, int signals_per_s = 500000, double period = 1.0, int rtus_per_arp = 100) {
    const int arps = s.tree ? (rtus + rtus_per_arp - 1) / rtus_per_arp : 0;

    // Substations differ, as in a real grid: batch sizes are skewed (many small substations, a few large ones, here
    // from 0.25 to 4 times the mean) and every RTU link has its own propagation delay (5 to 15 ms). Without this, all
    // batches would reach a shared element at exactly the same instants, which hides the cost of out-of-order arrivals.
    std::vector<int> batch(static_cast<size_t>(rtus));
    std::vector<double> propagation(static_cast<size_t>(rtus));
    {
        ifm::Rng rng(20261204);
        std::lognormal_distribution<double> size(0.0, 0.7);
        std::uniform_real_distribution<double> delay(0.005, 0.015);
        double total = 0;
        std::vector<double> weight(static_cast<size_t>(rtus));
        for (auto& w : weight) { w = std::clamp(size(rng), 0.25, 4.0); total += w; }
        for (size_t r = 0; r < weight.size(); r++) {
            batch[r] = std::max(1, static_cast<int>(weight[r] / total * signals_per_s * period + 0.5));
            propagation[r] = delay(rng);
        }
    }
    int largest = 0;
    for (int b : batch) largest = std::max(largest, b);

    std::vector<Function> rtu_links(static_cast<size_t>(rtus)), arp_links(static_cast<size_t>(arps));
    std::vector<json> live_configs;
    for (int r = 0; r < rtus; r++) {
        json config = s.rtu_link;
        if (config.at("type") == "queue") config["propagation_delay"] = propagation[static_cast<size_t>(r)];
        if (s.steady) {
            config["offered_messages_per_second"] = batch[static_cast<size_t>(r)] / period;
            config["coupling_step"] = period;
        }
        if (s.spread) config["coupling_step"] = period;
        if (r < s.flooded_links && !s.live) config["background_load"] = {{"type", "hold"}, {"times", {5.0, 15.0}}, {"values", {0.0, 1.5, 0.0}}};
        rtu_links[static_cast<size_t>(r)] = make(config, 1000 + static_cast<uint64_t>(r));
        if (r < s.flooded_links && s.live) live_configs.push_back(config);
    }
    for (int a = 0; a < arps; a++) {
        json config = s.arp_link;
        if (s.steady) {
            int messages_per_step = 0;
            for (int r = a * rtus_per_arp; r < std::min(rtus, (a + 1) * rtus_per_arp); r++) messages_per_step += batch[static_cast<size_t>(r)];
            config["offered_messages_per_second"] = messages_per_step / period;
            config["coupling_step"] = period;
        }
        if (s.spread) config["coupling_step"] = period;
        arp_links[static_cast<size_t>(a)] = make(config, 500000 + static_cast<uint64_t>(a));
    }
    json scada_config = s.scada_node;
    if (s.spread && !scada_config.is_null()) scada_config["coupling_step"] = period;
    Function scada = make(scada_config, 7);

    // One reusable message per kind: 3 of 4 messages are measurements (TM), 1 of 4 a signalisation (TS)
    Message tm("NETWORK_LINE_P1_value", Value(1.0), extension(tase2::SignalisationType::TM), static_cast<int>(SerializableInfo::MeasurementReceived));
    Message ts("NETWORK_BREAKER_state_value", Value(true), extension(tase2::SignalisationType::TS), static_cast<int>(SerializableInfo::MeasurementReceived));

    // Falsified links: their signals have their own identifiers, since integrity functions tell signals apart. On each of
    // them, from t = 5 s for 10 s: a credible noise on the measurements (tolerance and rate, so a state per signal) and
    // half of the signalisations frozen.
    std::vector<std::vector<MeasurementReceived>> own_messages(static_cast<size_t>(s.corrupted_links));
    std::vector<std::vector<std::shared_ptr<CorruptionFunction>>> corruption(static_cast<size_t>(s.corrupted_links));
    for (int r = 0; r < s.corrupted_links; r++) {
        for (int i = 0; i < batch[static_cast<size_t>(r)]; i++) {
            const bool status = (i & 3) == 3;
            MeasurementSent sent("SUBSTATION_" + std::to_string(r) + (status ? "_BREAKER_" : "_LINE_") + std::to_string(i) + (status ? "_state_value" : "_P1_value"),
                                 status ? Value(true) : Value(1.0), 0.0, "SCADA", {}, "topic",
                                 extension(status ? tase2::SignalisationType::TS : tase2::SignalisationType::TM));
            own_messages[static_cast<size_t>(r)].emplace_back(sent, 0.0);
        }
        if (s.contingency) continue;  // nothing on the link until the command
        const uint64_t seed = 9000 + static_cast<uint64_t>(r);
        if (s.non_credible) {
            corruption[static_cast<size_t>(r)] = {ifm::IntegrityFunction::fromJson(
                {{"type", "bias"}, {"value", 0.5}, {"credibility", "non_credible"}, {"start", 5.0}, {"duration", 10.0}}, ifm::splitmix64(seed + 3), 0.0)};
            continue;
        }
        corruption[static_cast<size_t>(r)] = {
            ifm::IntegrityFunction::fromJson({{"type", "noise"}, {"stddev", 0.02}, {"credibility", "credible"},
                                              {"plausibility", {{"abs_tolerance", 0.05}, {"max_rate", 0.01}}}, {"start", 5.0}, {"duration", 10.0}}, ifm::splitmix64(seed + 3), 0.0),
            ifm::IntegrityFunction::fromJson({{"type", "frozen"}, {"kinds", {"status"}}, {"share", 0.5}, {"start", 5.0}, {"duration", 10.0}}, ifm::splitmix64(seed + 4), 0.0),
        };
    }

    // Integrity checks: one on the node every path ends with, or one per ARP node
    std::vector<std::shared_ptr<ifm::IntegrityCheckFunction>> checks(s.check == 1 ? 1 : s.check == 2 ? static_cast<size_t>(arps) : 0);
    for (size_t c = 0; c < checks.size(); c++) checks[c] = ifm::IntegrityCheckFunction::fromJson({{"type", "integrity_check"}}, ifm::FunctionContext{70 + c, 0.0});
    uint64_t arp_entered = 0;
    // As an element does after its delay function: the check, and the message is lost when it loses it
    const auto checked = [](ifm::IntegrityCheckFunction& check, InformationReceived& m) {
        check.applyTo(m, false);
        return (message_mark::current() & message_mark::kLost) != 0;
    };

    const double rss_before = rssMb();
    uint64_t messages = 0, lost = 0, checksum = 0;
    uint64_t crossed_corrupted_links = 0, corrupted = 0, value_checksum = 0;
    double delay_sum = 0, delay_max = 0;
    // Inlined into the loops below, as it was before the checks made it larger: the rows keep times that compare with
    // those of earlier commits
    auto cross = [&](int r, int i, double t) __attribute__((always_inline)) {
        if (r < s.corrupted_links) {
            // As in an element: the delay function, then the corruption functions of the link
            MeasurementReceived& m = own_messages[static_cast<size_t>(r)][static_cast<size_t>(i)];
            const bool status = (i & 3) == 3;
            m.value = status ? Value(((static_cast<int>(t) + i) & 4) != 0) : Value(1.0);
            const double sent_value = m.value.to_double();
            m.time_sent = t;
            m.time_received = t;
            if (s.check || s.non_credible) message_mark::current() = 0;  // a new message in progress
            messages++;
            if (rtu_links[static_cast<size_t>(r)]->applyWithLoss(m)) { lost++; return; }
            for (auto& function : corruption[static_cast<size_t>(r)]) function->apply(m);
            crossed_corrupted_links++;
            const double value = m.value.to_double();
            if (value != sent_value) corrupted++;
            uint64_t value_bits;
            std::memcpy(&value_bits, &value, sizeof value_bits);
            value_checksum ^= value_bits + 0x9e3779b97f4a7c15ULL + (value_checksum << 6) + (value_checksum >> 2);
            if (s.check == 2 && checked(*checks[static_cast<size_t>(r / rtus_per_arp)], m)) { lost++; return; }
            if (s.tree) {
                arp_entered++;
                if (arp_links[static_cast<size_t>(r / rtus_per_arp)]->applyWithLoss(m)) { lost++; return; }
            }
            if (scada && scada->applyWithLoss(m)) { lost++; return; }
            if (s.check == 1 && checked(*checks[0], m)) { lost++; return; }
            double d = m.time_received - t;
            uint64_t bits;
            std::memcpy(&bits, &m.time_received, sizeof bits);
            checksum ^= bits + 0x9e3779b97f4a7c15ULL + (checksum << 6) + (checksum >> 2);
            delay_sum += d;
            if (d > delay_max) delay_max = d;
            return;
        }
        Message& m = (i & 3) == 3 ? ts : tm;
        m.time_sent = t;
        m.time_received = t;
        if (s.check || s.non_credible) message_mark::current() = 0;  // a new message in progress, as at the end of a path
        messages++;
        if (rtu_links[static_cast<size_t>(r)]->applyWithLoss(m)) { lost++; return; }
        if (s.check == 2 && checked(*checks[static_cast<size_t>(r / rtus_per_arp)], m)) { lost++; return; }
        if (s.tree) {
            arp_entered++;
            if (arp_links[static_cast<size_t>(r / rtus_per_arp)]->applyWithLoss(m)) { lost++; return; }
        }
        if (scada && scada->applyWithLoss(m)) { lost++; return; }
        if (s.check == 1 && checked(*checks[0], m)) { lost++; return; }
        double d = m.time_received - t;
        uint64_t bits;
        std::memcpy(&bits, &m.time_received, sizeof bits);
        checksum ^= bits + 0x9e3779b97f4a7c15ULL + (checksum << 6) + (checksum >> 2);
        delay_sum += d;
        if (d > delay_max) delay_max = d;
    };

    double live_us_per_command = 0;
    auto start = std::chrono::steady_clock::now();
    const int steps = static_cast<int>(seconds / period);
    for (int k = 0; k < steps; k++) {
        const double t = k * period;
        if (s.live && k == 5) {  // the trainer applies the named DDoS pattern, or a stall, for 10 s, without restating the links
            auto begin = std::chrono::steady_clock::now();
            for (size_t r = 0; r < live_configs.size(); r++) {
                json command = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0.0}, {"duration", 10.0}};
                if (s.stall) command = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 10.0}};
                if (!rtu_links[r]->reconfigure(command, live_configs[r], t, true)) std::abort();
            }
            live_us_per_command = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() * 1e6 / static_cast<double>(live_configs.size());
        }
        if (s.contingency && k == 5) {
            // The trainer lays two integrity contingencies over each link for 10 s: the functions of the configured
            // scenario, with the same streams. As an element does, the link keeps them in its list of functions.
            auto begin = std::chrono::steady_clock::now();
            const json noisy = {{"type", "pattern"}, {"pattern", "noisy_values"}, {"stddev", 0.02}, {"credibility", "credible"},
                                {"plausibility", {{"abs_tolerance", 0.05}, {"max_rate", 0.01}}}, {"duration", 10.0}};
            const json frozen = {{"type", "pattern"}, {"pattern", "frozen_values"}, {"kinds", {"status"}}, {"share", 0.5}, {"duration", 10.0}};
            for (int r = 0; r < s.corrupted_links; r++) {
                const uint64_t seed = 9000 + static_cast<uint64_t>(r);
                uint64_t stream = 3;
                for (const json* command : {&noisy, &frozen}) {
                    const ifm::IntegrityPattern pattern = ifm::expandIntegrityPattern(*command, t);
                    corruption[static_cast<size_t>(r)].push_back(ifm::IntegrityFunction::fromJson(pattern.function, ifm::splitmix64(seed + stream++), t));
                }
            }
            live_us_per_command = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() * 1e6 / static_cast<double>(s.corrupted_links);
        }
        if (s.contingency && k == 15) {
            // The end of the contingencies: the element removes them, and the link is as it was before the command
            for (auto& functions : corruption)
                functions.erase(std::remove_if(functions.begin(), functions.end(), [t](const auto& function) { return function->endsAt() <= t; }), functions.end());
        }
        if (s.interleaved) {
            for (int i = 0; i < largest; i++)
                for (int r = 0; r < rtus; r++)
                    if (i < batch[static_cast<size_t>(r)]) cross(r, i, t);
        } else {
            for (int r = 0; r < rtus; r++)
                for (int i = 0; i < batch[static_cast<size_t>(r)]; i++) cross(r, i, t);
        }
    }
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    Result result;
    result.cpu_per_sim_s = wall / (steps * period);
    result.ns_per_message = wall / static_cast<double>(messages) * 1e9;
    result.rss_mb = rssMb() - rss_before;
    result.mean_delay = delay_sum / static_cast<double>(messages - lost);
    result.max_delay = delay_max;
    result.lost_share = static_cast<double>(lost) / static_cast<double>(messages);
    result.live_us_per_command = live_us_per_command;
    result.checksum = checksum ^ lost;
    result.crossed_corrupted_links = crossed_corrupted_links;
    result.corrupted = corrupted;
    result.value_checksum = value_checksum;
    for (const auto& check : checks) {
        const json state = check->state(seconds);
        result.verified += state.at("verified").get<uint64_t>();
        result.rejected += state.at("rejected").get<uint64_t>();
    }
    result.arp_entered = arp_entered;
    return result;
}

std::vector<Scenario> scenarios() {
    // 83 messages of 60 bytes per RTU and per second on average, up to 4 times that: at most 160 kbit/s on a 256 kbit/s link;
    // 100 RTUs per ARP: 4 Mbit/s on a 10 Mbit/s link (load 0.4); SCADA front end: 2 us per message (load 1.0 at 500 000/s
    // would saturate, so 1 us: load 0.5)
    const json fixed = {{"type", "fixed"}, {"delay", 0.1}};
    const json rtu_queue = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.01}};
    json rtu_queue_buffer = rtu_queue;
    rtu_queue_buffer["max_queue_messages"] = 200;
    json rtu_queue_backlog = rtu_queue;
    rtu_queue_backlog["max_backlog_seconds"] = 2.0;
    const json arp_queue = {{"type", "queue"}, {"link_rate_bps", 10e6}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};
    // Sizes per class: measurements (TM) 68 bytes, signalisations (TS) 36 bytes: 60 bytes on average with 1 TS in 4
    const json sizes = {{"TM", 68}, {"TS", 36}, {"control", 40}};
    json rtu_queue_sizes = rtu_queue, arp_queue_sizes = arp_queue;
    rtu_queue_sizes["message_sizes_bytes"] = sizes;
    arp_queue_sizes["message_sizes_bytes"] = sizes;
    json rtu_queue_bytes = rtu_queue_sizes;
    rtu_queue_bytes["max_queue_bytes"] = 64000;  // 2 s of work at 256 kbit/s
    const json scada_queue = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 1e-6}}}};
    json scada_queue_seconds = scada_queue, scada_queue_messages = scada_queue;
    scada_queue_seconds["max_backlog_seconds"] = 0.05;
    scada_queue_messages["max_queue_messages"] = 50000;
    json arp_queue_messages = arp_queue;
    arp_queue_messages["max_queue_messages"] = 2000;
    return {
        {"star-fixed", "star, legacy fixed delay on every link (reference)", false, false, fixed, nullptr, nullptr, 0},
        {"star-queue", "star, queue on every RTU link", false, false, rtu_queue, nullptr, nullptr, 0},
        {"star-queue-buffer", "star, queue with a 200-message buffer on every RTU link", false, false, rtu_queue_buffer, nullptr, nullptr, 0},
        {"star-queue-flood", "star, queue on every RTU link, 600 of them flooded at 150 % for 10 s", false, false, rtu_queue_backlog, nullptr, nullptr, 600},
        {"star-queue-sizes", "star, queue with sizes per class of message on every RTU link", false, false, rtu_queue_sizes, nullptr, nullptr, 0},
        {"star-queue-live-flood", "star, sizes and a byte buffer, 600 links flooded by a live command at t = 5 s", false, false, rtu_queue_bytes, nullptr, nullptr, 600, true},
        {"star-queue-corruption", "star, queue on every RTU link, the signals of 600 of them falsified from t = 5 s", false, false, rtu_queue, nullptr, nullptr, 0, false, false, false, 600},
        {"star-queue-scada", "star, queue on every RTU link and on the SCADA node (shared, out of order)", false, false, rtu_queue, nullptr, scada_queue, 0},
        {"star-queue-scada-interleaved", "same, interleaved emission", false, true, rtu_queue, nullptr, scada_queue, 0},
        {"star-queue-scada-seconds", "star, SCADA node queue with a buffer in seconds of work (cheap on a shared element)", false, false, rtu_queue, nullptr, scada_queue_seconds, 0},
        {"star-queue-scada-messages", "star, SCADA node queue with a buffer counted in messages (shared, out of order)", false, false, rtu_queue, nullptr, scada_queue_messages, 0},
        {"star-queue-scada-spread", "star, RTU links and the SCADA node simulated with arrivals spread over the step", false, false, rtu_queue, nullptr, scada_queue, 0, false, false, true},
        {"tree-fixed", "tree, legacy fixed delay on every link (reference)", true, false, fixed, fixed, nullptr, 0},
        {"tree-queue", "tree, queue on every RTU and ARP link (shared, out of order)", true, false, rtu_queue, arp_queue, nullptr, 0},
        {"tree-queue-interleaved", "same, interleaved emission", true, true, rtu_queue, arp_queue, nullptr, 0},
        {"tree-queue-sizes", "tree, queues with sizes per class on every RTU and ARP link", true, false, rtu_queue_sizes, arp_queue_sizes, nullptr, 0},
        {"tree-queue-messages", "tree, buffers counted in messages on every RTU and ARP link", true, false, rtu_queue_buffer, arp_queue_messages, nullptr, 0},
        {"tree-queue-spread", "tree, every RTU and ARP link simulated with arrivals spread over the step", true, false, rtu_queue, arp_queue, nullptr, 0, false, false, true},
        {"tree-queue-steady", "tree, every RTU and ARP link a queue in steady state", true, false, rtu_queue, arp_queue, nullptr, 0, false, true},
        {"tree-queue-steady-flood", "same, 600 RTU links flooded by a live command at t = 5 s and simulated meanwhile", true, false, rtu_queue_backlog, arp_queue, nullptr, 600, true, true},
        {"star-queue-contingency", "star, queue on every RTU link, the signals of 600 of them falsified by integrity contingencies sent at t = 5 s", false, false, rtu_queue, nullptr, nullptr, 0, false, false, false, 600, true},
        {"star-queue-live-stall", "star, queue with a 2 s buffer on every RTU link, 600 of them stalled for 10 s by a live command at t = 5 s", false, false, rtu_queue_backlog, nullptr, nullptr, 600, true, false, false, 0, false, true},
        {"tree-queue-steady-stall", "tree, queues in steady state, 600 RTU links stalled for 10 s by a live command at t = 5 s and simulated meanwhile", true, false, rtu_queue_backlog, arp_queue, nullptr, 600, true, true, false, 0, false, true},
        {"tree-queue-spread-stall", "tree, arrivals spread over the step, 600 RTU links stalled for 10 s by a live command at t = 5 s", true, false, rtu_queue_backlog, arp_queue, nullptr, 600, true, false, true, 0, false, true},
        {"star-queue-check", "star, queue on every RTU link, an integrity check on the SCADA node, nothing non-credible", false, false, rtu_queue, nullptr, nullptr, 0, false, false, false, 0, false, false, false, 1},
        {"star-queue-check-falsified", "same, the measurements of 600 RTU links falsified non-credibly from t = 5 s for 10 s", false, false, rtu_queue, nullptr, nullptr, 0, false, false, false, 600, false, false, true, 1},
        {"tree-queue-falsified", "tree, queue on every RTU and ARP link, the measurements of 600 RTU links falsified non-credibly from t = 5 s for 10 s", true, false, rtu_queue, arp_queue, nullptr, 0, false, false, false, 600, false, false, true, 0},
        {"tree-queue-check-middle", "same, an integrity check on each ARP node, before the ARP link", true, false, rtu_queue, arp_queue, nullptr, 0, false, false, false, 600, false, false, true, 2},
    };
}

}  // namespace

int main(int argc, char** argv) {
    auto all = scenarios();
    if (argc > 1 && std::strcmp(argv[1], "--list") == 0) {
        for (const auto& s : all) std::printf("%-30s %s\n", s.name, s.description);
        return 0;
    }
    const double seconds = argc > 2 ? std::atof(argv[2]) : 30.0;
    if (argc > 1) {
        // One scenario per process, so that the memory figure is that of the scenario alone
        for (const auto& s : all) {
            if (std::strcmp(argv[1], s.name) != 0) continue;
            Result r = run(s, seconds);
            std::printf("%-30s %7.3f CPU s per sim s  %6.1f ns/msg  %7.1f MB  delay mean %.3f s max %.3f s  lost %.2f %%  checksum %016llx\n",
                        s.name, r.cpu_per_sim_s, r.ns_per_message, r.rss_mb, r.mean_delay, r.max_delay, 100.0 * r.lost_share,
                        static_cast<unsigned long long>(r.checksum));
            if (s.live) std::printf("%-30s live command: %.1f us per link\n", "", r.live_us_per_command);
            if (s.contingency) std::printf("%-30s contingencies: %.1f us per link for the two of the command\n", "", r.live_us_per_command);
            if (s.corrupted_links)
                std::printf("%-30s corruption: %llu values changed of %llu through the falsified links, value checksum %016llx\n", "",
                            static_cast<unsigned long long>(r.corrupted), static_cast<unsigned long long>(r.crossed_corrupted_links),
                            static_cast<unsigned long long>(r.value_checksum));
            if (s.check)
                std::printf("%-30s integrity check: %llu verified, %llu rejected\n", "", static_cast<unsigned long long>(r.verified), static_cast<unsigned long long>(r.rejected));
            if (s.tree && (s.check || s.non_credible))
                std::printf("%-30s ARP links: %llu messages entered\n", "", static_cast<unsigned long long>(r.arp_entered));
            return 0;
        }
        std::fprintf(stderr, "unknown scenario %s (see --list)\n", argv[1]);
        return 1;
    }
    std::printf("6000 RTUs, 500 000 messages per simulated second, %.0f simulated seconds per scenario\n", seconds);
    for (const auto& s : all) {
        std::string command = std::string(argv[0]) + " " + s.name + " " + std::to_string(seconds);
        std::fflush(stdout);
        if (std::system(command.c_str()) != 0) return 1;
    }
    return 0;
}
