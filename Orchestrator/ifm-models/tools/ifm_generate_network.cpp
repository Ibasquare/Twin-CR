/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Command-line front end of the network generator (NetworkGenerator.h):
//
//   ifm_generate_network graph.json -o cyber_config.json [--seed N] [--report report.json]
//   ifm_generate_network --profiles            the built-in profiles
//
// 'graph.json' is a cyber configuration with "links" and a "generator" object. The generated configuration goes to
// the file given with -o (standard output otherwise) and a summary to the standard error.

#include "NetworkGenerator.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::string input, output, report_path;
    std::optional<uint64_t> seed;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--profiles") {
            std::cout << ifm::builtinProfiles().dump(2) << "\n";
            return 0;
        } else if (arg == "-o" && i + 1 < argc) {
            output = argv[++i];
        } else if (arg == "--seed" && i + 1 < argc) {
            seed = std::stoull(argv[++i]);
        } else if (arg == "--report" && i + 1 < argc) {
            report_path = argv[++i];
        } else if (arg.rfind("-", 0) == 0 || !input.empty()) {
            std::fprintf(stderr, "usage: %s graph.json [-o cyber_config.json] [--seed N] [--report report.json] | --profiles\n", argv[0]);
            return 2;
        } else {
            input = arg;
        }
    }
    if (input.empty()) {
        std::fprintf(stderr, "usage: %s graph.json [-o cyber_config.json] [--seed N] [--report report.json] | --profiles\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream file(input);
        if (!file) throw std::runtime_error("cannot read " + input);
        const ifm::GeneratedNetwork network = ifm::generateNetwork(nlohmann::json::parse(file), seed);
        if (output.empty()) {
            std::cout << network.config.dump(4) << "\n";
        } else {
            std::ofstream out(output);
            if (!out) throw std::runtime_error("cannot write " + output);
            out << network.config.dump(4) << "\n";
        }
        if (!report_path.empty()) {
            std::ofstream out(report_path);
            if (!out) throw std::runtime_error("cannot write " + report_path);
            out << network.report.dump(2) << "\n";
        }
        const auto& report = network.report;
        std::fprintf(stderr, "seed %llu\n", static_cast<unsigned long long>(report.at("seed").get<uint64_t>()));
        for (const auto& [profile, count] : report.at("profiles").items())
            std::fprintf(stderr, "  %-20s %zu elements\n", profile.c_str(), count.get<size_t>());
        if (report.contains("summary")) {
            const auto& summary = report.at("summary");
            size_t more_capacity = 0, larger_buffer = 0;
            for (const auto& change : report.at("adjusted_for_load")) {
                more_capacity += change.contains("link_rate_bps") || change.contains("service_time_mean") || change.contains("service_time_value");
                larger_buffer += change.contains("max_backlog_seconds") || change.contains("max_queue_messages") || change.contains("max_queue_bytes");
            }
            std::fprintf(stderr, "%zu sources, highest utilisation %.2f, %zu elements given more capacity for their load\n",
                         summary.at("sources").get<size_t>(), summary.at("highest_utilisation").get<double>(), more_capacity);
            if (larger_buffer > 0)
                std::fprintf(stderr, "%zu elements given a larger buffer for the batches of a coupling step\n", larger_buffer);
            if (summary.contains("steady_state_elements"))
                std::fprintf(stderr, "%zu elements in steady state, %zu simulated with spread arrivals, %zu given elements left as they are\n",
                             summary.at("steady_state_elements").get<size_t>(), summary.at("simulated_elements").get<size_t>(),
                             report.at("left_as_given").size());
            if (!summary.at("unstable_elements").empty())
                std::fprintf(stderr, "WARNING: %zu elements cannot carry their load: %s\n", summary.at("unstable_elements").size(),
                             summary.at("unstable_elements").dump().c_str());
            if (summary.contains("mean_path_seconds"))
                std::fprintf(stderr, "mean time from a source to the sink %.4f s, slowest path %.4f s (Poisson sources)\n",
                             summary.at("mean_path_seconds").get<double>(), summary.at("slowest_path_mean_seconds").get<double>());
            if (summary.contains("slowest_path_one_step_of_batches_seconds"))
                std::fprintf(stderr, "slowest path when every batch of a coupling step arrives at once: %.4f s\n",
                             summary.at("slowest_path_one_step_of_batches_seconds").get<double>());
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
