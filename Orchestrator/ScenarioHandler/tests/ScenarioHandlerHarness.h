/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef SCENARIO_HANDLER_HARNESS_H
#define SCENARIO_HANDLER_HARNESS_H

/*
 * A session small enough for a test: the real orchestrator (event loop and clock), the real information flow model
 * built from a cyber configuration file, and the real scenario handler reading a scenario file, in a temporary
 * directory. There is no power system simulator, no NATS and no ClickHouse (TestDoubles.cpp). Messages are sent by
 * the test and the receptions are recorded, so a test sees what a command does to the traffic.
 */

#include "ClickHouseLogger.h"
#include "Information.h"
#include "InformationFlowModel.h"
#include "Orchestrator.h"
#include "ScenarioHandler.h"
#include "TestDoubles.h"

#include <nlohmann/json.hpp>
#include <toml++/toml.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace scenario_handler_tests {

using json = nlohmann::json;

struct Reception {
    std::string id;
    double time_sent;
    double time_received;
    double value;  // sent as 1: another value is the work of a corruption function
    bool operator==(const Reception&) const = default;
};

/** Four substations behind two concentrators: every link towards the SCADA is a queue, as in the 4Bus example. */
inline json smallNetwork() {
    return json::parse(R"({
        "links_characteristics_by_link_type": [
            {"fromtype": "RTU", "totype": "ARP",
             "delay_function": {"type": "queue", "link_rate_bps": 64000, "message_size_bytes": 60,
                                "propagation_delay": 0.01, "max_backlog_seconds": 5.0}},
            {"fromtype": "ARP", "totype": "SCADA",
             "delay_function": {"type": "queue", "link_rate_bps": 256000, "message_size_bytes": 60,
                                "propagation_delay": 0.005, "max_backlog_seconds": 2.0}}
        ],
        "links": [
            {"from": "substation_1", "fromtype": "RTU", "to": "ARP_1", "totype": "ARP"},
            {"from": "substation_2", "fromtype": "RTU", "to": "ARP_1", "totype": "ARP"},
            {"from": "substation_3", "fromtype": "RTU", "to": "ARP_2", "totype": "ARP"},
            {"from": "substation_4", "fromtype": "RTU", "to": "ARP_2", "totype": "ARP"},
            {"from": "ARP_1", "fromtype": "ARP", "to": "SCADA", "totype": "SCADA"},
            {"from": "ARP_2", "fromtype": "ARP", "to": "SCADA", "totype": "SCADA"}
        ]
    })");
}

/**
 * A network of the size of a national grid: 'substations' substations spread over 'concentrators' concentrators,
 * every link towards the SCADA a queue in steady state. With 'loaded', every such link also carries a loss process
 * and two integrity functions, so that the state of an element is as long as a session makes it.
 */
inline json nationalNetwork(int substations, int concentrators, bool loaded) {
    json rtu_link = {{"fromtype", "RTU"}, {"totype", "ARP"},
                     {"delay_function", {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"propagation_delay", 0.01},
                                         {"max_backlog_seconds", 5.0}, {"offered_messages_per_second", 80}, {"coupling_step", 1.0}}}};
    json arp_link = {{"fromtype", "ARP"}, {"totype", "SCADA"},
                     {"delay_function", {{"type", "queue"}, {"link_rate_bps", 8000000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005},
                                         {"max_backlog_seconds", 2.0}, {"offered_messages_per_second", 8000}, {"coupling_step", 1.0}}}};
    if (loaded) {
        for (json* characteristics : {&rtu_link, &arp_link}) {
            (*characteristics)["drop_function"] = {{"type", "gilbert_elliott"}, {"mean_good_duration", 60.0}, {"mean_bad_duration", 2.0}, {"p_loss_bad", 0.5}};
            (*characteristics)["corruption_functions"] = json::array({
                {{"type", "drift"}, {"rate", 0.002}, {"cap", 0.05}, {"relative", true}, {"signals", {"*_U_value"}}},
                {{"type", "frozen"}, {"signals", {"*_state_value"}}},
            });
        }
    }
    json links = json::array();
    for (int c = 0; c < concentrators; c++) {
        links.push_back({{"from", "ARP_" + std::to_string(c)}, {"fromtype", "ARP"}, {"to", "SCADA"}, {"totype", "SCADA"}});
    }
    for (int s = 0; s < substations; s++) {
        links.push_back({{"from", "substation_" + std::to_string(s)}, {"fromtype", "RTU"},
                         {"to", "ARP_" + std::to_string(s % concentrators)}, {"totype", "ARP"}});
    }
    return {{"links_characteristics_by_link_type", {rtu_link, arp_link}}, {"links", links}};
}

/** A directory of its own under the temporary directory of the system, removed with the object. */
class SessionDirectory {
    public:
        SessionDirectory() {
            std::mt19937 generator{std::random_device{}()};
            std::uniform_int_distribution<unsigned long> suffix(0, 0xFFFFFFUL);
            for (int attempt = 0; attempt < 100; attempt++) {
                auto candidate = std::filesystem::temp_directory_path() / ("scenario_handler_test_" + std::to_string(suffix(generator)));
                std::error_code failed;
                if (std::filesystem::create_directory(candidate, failed) && !failed) {
                    path_ = candidate;
                    return;
                }
            }
            throw std::runtime_error("Cannot create a temporary directory for a test of the scenario handler");
        }
        ~SessionDirectory() {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
        SessionDirectory(const SessionDirectory&) = delete;
        SessionDirectory& operator=(const SessionDirectory&) = delete;

        const std::filesystem::path& path() const { return path_; }

        void write(const std::string& name, const std::string& content) const {
            std::ofstream(path_ / name) << content;
        }

    private:
        std::filesystem::path path_;
};

struct SessionOptions {
    json cyber_config = smallNetwork();
    std::optional<std::string> scenario_text;  // content of the scenario file, as written (none: no scenario file)
    double end_time = 1000.0;
    double period = 1.0;
    double dump_period = -1.0;  // seconds between two dumps of the state (none by default)
    long seed = 20261216;
    std::string control_centre = "SCADA";  // the node where the operator sits ([hmi] location)
};

/**
 * One run of the orchestrator on a directory. A second Session on the same directory with 'restart_from' set
 * continues from the dump taken at that time, the way the launcher does: the information flow model comes from the
 * dump and the scenario handler is built again from the scenario file.
 */
class Session {
    public:
        Session(const SessionDirectory& directory, const SessionOptions& options, std::optional<double> restart_from = std::nullopt) {
            directory.write("cyber_config.json", options.cyber_config.dump(2));
            std::string config_text =
                "[master]\nperiod = " + std::to_string(options.period) + "\nspeedup = 1e9\nlog_all_events = false\n";
            if (options.dump_period > 0) config_text += "dump_period = " + std::to_string(options.dump_period) + "\n";
            config_text += "[hmi]\nlocation = \"" + options.control_centre + "\"\n[information_flow_model]\nseed = " + std::to_string(options.seed) + "\n";
            config_text += "[input_files]\ncyber_config_file = \"cyber_config.json\"\n";
            if (options.scenario_text) {
                directory.write("scenarios.json", *options.scenario_text);
                config_text += "scenario_file = \"scenarios.json\"\n";
            }
            const double start_time = restart_from.value_or(0.0);
            Orchestrator::create(directory.path(), toml::parse(config_text), start_time, options.end_time, "scenario_handler_test");
            logger_ = std::make_unique<ClickHouseLogger>(directory.path() / "config.toml", "", start_time, false);
            if (restart_from) {
                model_ = std::make_unique<InformationFlowModel>(*logger_, *restart_from);
            } else {
                model_ = std::make_unique<InformationFlowModel>(true, *logger_, std::nullopt);
            }
            Orchestrator::get().subscribe<MeasurementReceived>([this](const MeasurementReceived& info) {
                receptions_.push_back({info.id, info.time_sent, info.time_received, info.value.to_double()});
            });
            handler_ = std::make_unique<ScenarioHandler>(*model_, start_time, restart_from.has_value());
        }

        ScenarioHandler& handler() { return *handler_; }
        InformationFlowModel& model() { return *model_; }

        /** Advance the simulation to 'time': every event up to it is processed. */
        void run(double time) { Orchestrator::get().run(time); }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        /**
         * A command as the Game Master interface handles it: checked, then executed, and a refusal becomes the status
         * of the reply.
         */
        json send(const json& command) {
            json reply = {{"status", "OK"}};
            try {
                handler_->applyScenario(command, Mode::Validate);
                reply = handler_->applyScenario(command, Mode::Execute);
            } catch (const nlohmann::detail::type_error& e) {
                reply["status"] = "Invalid message: " + std::string(e.what()) + " in: " + command.dump();
            } catch (const std::invalid_argument& e) {
                reply["status"] = e.what();
            }
            return reply;
        }

        /** Same, from another thread, as a command that arrives while the simulation runs. */
        json sendLive(const json& command) {
            json reply;
            std::thread sender([&] { reply = send(command); });
            sender.join();
            return reply;
        }

        /** A measurement sent by 'source' to the SCADA at 'time', on 'topic'. */
        void sendMeasurement(const std::string& source, const std::string& id, double time, const std::string& topic = "test") {
            Orchestrator::get().emitLater(MeasurementSent(id, Value(1.0), time, "SCADA", model_->getPath(source, "SCADA"), topic, std::nullopt), time);
        }

        /** One measurement per 'step' seconds from 'source', from 'from' (included) to 'to' (excluded). */
        void sendMeasurements(const std::string& source, double from, double to, double step) {
            int index = 0;
            for (double time = from; time < to; time = from + (++index) * step) {
                sendMeasurement(source, source + "#" + std::to_string(index), time);
            }
        }

        const std::vector<Reception>& receptions() const { return receptions_; }

        std::vector<Reception> receptionsOf(const std::string& source) const {
            std::vector<Reception> selected;
            for (const auto& reception : receptions_) {
                if (reception.id.rfind(source + "#", 0) == 0) selected.push_back(reception);
            }
            return selected;
        }

    private:
        std::unique_ptr<ClickHouseLogger> logger_;
        std::unique_ptr<InformationFlowModel> model_;
        std::unique_ptr<ScenarioHandler> handler_;
        std::vector<Reception> receptions_;
};

}  // namespace scenario_handler_tests

#endif // SCENARIO_HANDLER_HARNESS_H
