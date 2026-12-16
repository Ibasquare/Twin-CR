/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/*
 * Cost of the state commands on a network of the size of a national grid (not a test, not built by default):
 *
 *   make ifm_bench_state_commands && ./ScenarioHandler/ifm_bench_state_commands [substations] [concentrators]
 *
 * For each network (queues only, then every link with a loss process and two integrity functions) and each number of
 * elements in one get_network_state command, it prints the time the handler takes to check the command and build
 * the reply, the time to write the reply as text, and the size of that text, compact and indented as the Game Master
 * interface sends it. The last line of each network is the whole network read in commands of the largest size.
 */

#include "ScenarioHandlerHarness.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace scenario_handler_tests;

namespace {

double secondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

struct Cost {
    double build_seconds = 0;   // check and reply, as the Game Master interface calls the handler
    double write_seconds = 0;   // reply written as indented text
    size_t compact_bytes = 0;
    size_t indented_bytes = 0;
};

Cost costOf(Session& session, const json& command) {
    Cost best;
    best.build_seconds = best.write_seconds = 1e9;
    for (int repetition = 0; repetition < 7; repetition++) {
        auto start = std::chrono::steady_clock::now();
        const json reply = session.send(command);
        const double build = secondsSince(start);
        if (reply.at("status") != "OK") {
            std::fprintf(stderr, "refused: %s\n", reply.at("status").get<std::string>().c_str());
            std::exit(1);
        }
        start = std::chrono::steady_clock::now();
        const std::string indented = reply.dump(4);
        const double write = secondsSince(start);
        best.build_seconds = std::min(best.build_seconds, build);
        best.write_seconds = std::min(best.write_seconds, write);
        best.compact_bytes = reply.dump().size();
        best.indented_bytes = indented.size();
    }
    return best;
}

void measure(const char* label, int substations, int concentrators, bool loaded) {
    SessionDirectory directory;
    SessionOptions options;
    options.cyber_config = nationalNetwork(substations, concentrators, loaded);
    auto start = std::chrono::steady_clock::now();
    Session session(directory, options);
    const double load_seconds = secondsSince(start);
    for (int s = 0; s < substations; s++) session.sendMeasurement("substation_" + std::to_string(s), "substation_" + std::to_string(s) + "_U_value", 0.5);
    session.run(3);

    // Every node and every link towards the SCADA, as a client that shows the network would list them
    std::vector<json> nodes, links;
    nodes.push_back("SCADA");
    for (int c = 0; c < concentrators; c++) {
        nodes.push_back("ARP_" + std::to_string(c));
        links.push_back({{"from", "ARP_" + std::to_string(c)}, {"to", "SCADA"}});
    }
    for (int s = 0; s < substations; s++) {
        nodes.push_back("substation_" + std::to_string(s));
        links.push_back({{"from", "substation_" + std::to_string(s)}, {"to", "ARP_" + std::to_string(s % concentrators)}});
    }
    std::printf("%s: %d substations, %d concentrators, %zu nodes and %zu links towards the SCADA, loaded in %.2f s\n",
                label, substations, concentrators, nodes.size(), links.size(), load_seconds);
    std::printf("  %-28s %12s %12s %14s %14s %12s\n", "elements in one command", "build ms", "write ms", "compact bytes", "indented bytes", "bytes/elem");

    auto row = [&](const char* kind, const std::vector<json>& elements, size_t count, const char* key) {
        json command = {{"command", "get_network_state"}};
        command[key] = json(std::vector<json>(elements.begin(), elements.begin() + static_cast<long>(std::min(count, elements.size()))));
        const Cost cost = costOf(session, command);
        const size_t n = command[key].size();
        std::printf("  %-6zu %-21s %12.3f %12.3f %14zu %14zu %12.0f\n", n, kind, cost.build_seconds * 1e3, cost.write_seconds * 1e3,
                    cost.compact_bytes, cost.indented_bytes, static_cast<double>(cost.indented_bytes) / static_cast<double>(n));
    };
    for (size_t count : {size_t(1), size_t(50), size_t(200), ScenarioHandler::kMaxStateElements}) {
        row("links", links, count, "links");
        row("nodes", nodes, count, "nodes");
    }

    // The whole network, in commands of the largest size
    std::vector<json> all_nodes(nodes), all_links(links);
    double total_build = 0, total_write = 0, worst_build = 0;
    size_t total_bytes = 0, worst_bytes = 0, commands = 0;
    auto sweep = [&](const std::vector<json>& elements, const char* key) {
        for (size_t first = 0; first < elements.size(); first += ScenarioHandler::kMaxStateElements) {
            const size_t last = std::min(elements.size(), first + ScenarioHandler::kMaxStateElements);
            json command = {{"command", "get_network_state"}};
            command[key] = json(std::vector<json>(elements.begin() + static_cast<long>(first), elements.begin() + static_cast<long>(last)));
            const Cost cost = costOf(session, command);
            total_build += cost.build_seconds;
            total_write += cost.write_seconds;
            total_bytes += cost.indented_bytes;
            worst_build = std::max(worst_build, cost.build_seconds);
            worst_bytes = std::max(worst_bytes, cost.indented_bytes);
            commands++;
        }
    };
    sweep(all_nodes, "nodes");
    sweep(all_links, "links");
    std::printf("  whole network: %zu commands, build %.1f ms in all (largest %.3f ms), write %.1f ms, %zu bytes in all (largest reply %zu)\n\n",
                commands, total_build * 1e3, worst_build * 1e3, total_write * 1e3, total_bytes, worst_bytes);
}

}  // namespace

int main(int argc, char** argv) {
    spdlog::set_level(spdlog::level::warn);
    const int substations = argc > 1 ? std::atoi(argv[1]) : 6000;
    const int concentrators = argc > 2 ? std::atoi(argv[2]) : 60;
    measure("queues", substations, concentrators, false);
    measure("queues, loss processes and integrity functions", substations, concentrators, true);
    return 0;
}
