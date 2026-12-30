/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/*
 * Runs one DSL regression case and compares what the engine did against a golden file.
 *
 * A case is a directory holding:
 *   script.dsl     the DSL the engine loads at startup
 *   expected.json  the golden recording, regenerated with --update
 *   case.toml      optional: duration, period, a command submitted mid-run (command_at/command),
 *                  measurements to feed when/when_rearming clauses (keyed by
 *                  iidm_id, or by dynamic_model for an output on a purely dynamic model), and a
 *                  reload_at / cancel_at / replace_at point, partial statements to complete, statements that
 *                  must be refused (rejected), elements whose characteristics are read at the end (read_back),
 *                  events whose status is read at the end, with the reason of those that were refused when
 *                  they came due (status_of), whether the golden holds the replay log of the run (replay), and
 *                  commands that fail when they are applied, which no check at load can foresee
 *                  (fails_when_applied), and JSON commands sent mid-run as the Game Master interface sends them,
 *                  from another thread than the simulation's (json_commands, needs a cyber_config.json); the golden
 *                  then holds their replies and the events that report those refused after their reply
 *   cyber_config.json  optional: the communication network of the case. With it, the commands that change the
 *                  network go through the real ScenarioHandler and the real information flow model, which check
 *                  them when the statement is loaded and apply them when it comes due. Without it, they are
 *                  recorded and nothing checks them.
 *
 * What is recorded is the stream of commands the engine hands its ScenarioHandlerInterface, each stamped with the
 * simulation time it was applied at. That is the engine's entire observable output, so a case pins down timing,
 * ordering, id resolution and payload shape at once, without Dynawo, NATS or ClickHouse.
 */

#include "ClickHouseLogger.h"
#include "DSLEngine.h"
#include "ExampleDynawoInterface.h"
#include "Information.h"
#include "InformationFlowModel.h"
#include "Orchestrator.h"
#include "RecordingScenarioHandler.h"
#include "ScenarioHandler.h"
#include "TmpDirClickHouseLogger.h"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <toml++/toml.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>


struct Measurement {
    double time = 0.0;
    std::string iidm_id;
    std::string dynamic_model;  // Set instead of iidm_id for an output on a purely dynamic model
    std::string attribute;
    double value = 0.0;
};

struct JsonCommand {
    double at = 0.0;
    nlohmann::json command;
};

struct CaseSpec {
    double duration = 30.0;
    double period = 1.0;
    // When set, the engine is dumped at this time, thrown away, and rebuilt from the dump before the run continues.
    std::optional<double> reload_at;
    // When set, the run pauses here and cancels the one event whose description contains cancel_match.
    std::optional<double> cancel_at;
    std::string cancel_match;
    // Same, for the edit path: the matched event is replaced by replace_with, whose times are absolute.
    std::optional<double> replace_at;
    std::string replace_match;
    std::string replace_with;
    // DSL submitted mid-run the way the terminal does it, so 'at' and 'after' can be told apart: at t=0 they
    // resolve to the same instant, and only a later submission separates them.
    std::optional<double> command_at;
    std::string command;
    // Partially typed statements to ask the engine to complete, once the script is loaded
    std::vector<std::string> completions;
    // Statements submitted one by one once the script is loaded, each of which the engine must refuse
    std::vector<std::string> rejected;
    // Elements of the communication network whose characteristics are read from the model at the end of the run:
    // "node <name>" or "link <from> <to>". Needs a cyber_config.json.
    std::vector<std::string> read_back;
    // Events whose status is read at the end of the run: each entry is a text that one event shows, and no other
    std::vector<std::string> status_of;
    // Texts of commands that the handler refuses when it is asked to apply them, though it accepted them at load:
    // the state of a simulation that the load could not foresee. A command whose JSON holds one of them fails.
    std::vector<std::string> fails_when_applied;
    // Whether the golden holds the replay log: the statements the engine recorded as applied, in order
    bool replay = false;
    std::vector<Measurement> measurements;
    // JSON commands for the real handler, in the order of their times; those of before reload_at only
    std::vector<JsonCommand> json_commands;
};

CaseSpec readCaseSpec(const std::filesystem::path& case_dir) {
    CaseSpec spec;
    auto path = case_dir / "case.toml";
    if (!std::filesystem::exists(path)) return spec;

    auto table = toml::parse_file(path.string());
    spec.duration = table["duration"].value_or(spec.duration);
    spec.period = table["period"].value_or(spec.period);
    if (auto reload_at = table["reload_at"].value<double>()) spec.reload_at = *reload_at;
    if (auto cancel_at = table["cancel_at"].value<double>()) spec.cancel_at = *cancel_at;
    spec.cancel_match = table["cancel_match"].value_or(std::string());
    if (auto replace_at = table["replace_at"].value<double>()) spec.replace_at = *replace_at;
    spec.replace_match = table["replace_match"].value_or(std::string());
    spec.replace_with = table["replace_with"].value_or(std::string());
    if (auto command_at = table["command_at"].value<double>()) spec.command_at = *command_at;
    spec.command = table["command"].value_or(std::string());
    spec.replay = table["replay"].value_or(false);
    if (auto* completions = table["completions"].as_array()) {
        for (auto& node : *completions) {
            if (auto partial = node.value<std::string>()) spec.completions.push_back(*partial);
        }
    }
    for (auto [key, list] : {std::pair{"rejected", &spec.rejected}, std::pair{"read_back", &spec.read_back},
                             std::pair{"status_of", &spec.status_of},
                             std::pair{"fails_when_applied", &spec.fails_when_applied}}) {
        if (auto* entries = table[key].as_array()) {
            for (auto& node : *entries) {
                if (auto entry = node.value<std::string>()) list->push_back(*entry);
            }
        }
    }
    if (auto* commands = table["json_commands"].as_array()) {
        for (auto& node : *commands) {
            auto* command = node.as_table();
            if (!command) continue;
            spec.json_commands.push_back({(*command)["at"].value_or(0.0),
                                          nlohmann::json::parse((*command)["command"].value_or(std::string()))});
        }
    }
    if (auto* measurements = table["measurements"].as_array()) {
        for (auto& node : *measurements) {
            auto* measurement = node.as_table();
            if (!measurement) continue;
            spec.measurements.push_back({
                (*measurement)["time"].value_or(0.0),
                (*measurement)["iidm_id"].value_or(std::string()),
                (*measurement)["dynamic_model"].value_or(std::string()),
                (*measurement)["attribute"].value_or(std::string()),
                (*measurement)["value"].value_or(0.0),
            });
        }
    }
    return spec;
}

/**
 * Cancel the single event whose describe() contains 'match', and report what happened so a golden can assert on it.
 * Only cancel one as listEvents() walks an unordered map, so a case that matches more than one event would have an unstable result;
 */
std::optional<nlohmann::json> findSingleEvent(DSLEngine& engine, const std::string& match) {
    std::vector<nlohmann::json> matched;
    for (auto& entry : engine.listEvents()) {
        if (entry.value("describe", std::string()).find(match) != std::string::npos) matched.push_back(entry);
    }
    if (matched.size() != 1) return std::nullopt;
    return matched.front();
}

/** The status of each event that the case names, where the run has left it, and why it was refused if it was. */
void readStatuses(DSLEngine& engine, const CaseSpec& spec, nlohmann::json& result) {
    for (auto& match : spec.status_of) {
        auto found = findSingleEvent(engine, match);
        result["statuses"][match] = found ? found->value("status", std::string()) : "did not match exactly one event";
        if (found && found->contains("refusal")) result["refusals"][match] = found->at("refusal");
        if (found && found->contains("passed_over")) result["passed_over_reported_by"][match] = found->at("passed_over");
    }
}

/** The events that report a JSON command, without their ids, in the order of their times then of their texts. */
nlohmann::json jsonCommandEvents(DSLEngine& engine) {
    std::vector<nlohmann::json> events;
    for (auto& entry : engine.listEvents()) {
        if (entry.at("kind") != "json_command") continue;
        entry.erase("id");
        events.push_back(entry);
    }
    std::ranges::sort(events, {}, [](const nlohmann::json& entry) {
        return std::pair{entry.at("execution_time").get<double>(), entry.at("describe").get<std::string>()};
    });
    return events;
}

/** The status of the reply to a JSON command that arrives while the simulation runs: checked, then executed. */
std::string sendJsonCommand(ScenarioHandler& handler, const nlohmann::json& command) {
    std::string status;
    std::thread sender([&] {
        try {
            handler.applyScenario(command, Mode::Validate);
            status = handler.applyScenario(command, Mode::Execute).at("status").get<std::string>();
        } catch (const std::exception& e) {
            status = e.what();
        }
    });
    sender.join();
    return status;
}

nlohmann::json cancelMatchingEvent(DSLEngine& engine, const std::string& match) {
    auto found = findSingleEvent(engine, match);
    if (!found) return {{"match", match}, {"cancelled", false}, {"error", "did not match exactly one event"}};
    return {
        {"match", match},
        {"kind", found->value("kind", std::string())},
        {"status_before", found->value("status", std::string())},
        {"cancelled", engine.cancelEvent(found->at("id").get<unsigned long>())},
    };
}

nlohmann::json replaceMatchingEvent(DSLEngine& engine, const std::string& match, const std::string& new_text) {
    auto found = findSingleEvent(engine, match);
    if (!found) return {{"match", match}, {"replaced", false}, {"error", "did not match exactly one event"}};
    try {
        engine.replaceEventIfReady(found->at("id").get<unsigned long>(), new_text, "dsl_test");
        return {{"match", match}, {"replaced", true}, {"kind", found->value("kind", std::string())}};
    } catch (const std::exception& e) {
        return {{"match", match}, {"replaced", false}, {"error", e.what()}};
    }
}

/**
 * The recording handler of a case that has a communication network. A command that changes the network goes to the
 * real ScenarioHandler first, on the real information flow model, so the case asserts on what the model accepts and
 * refuses rather than on what a mock lets through; a refusal is an exception, as the real handler raises it, and a
 * refused command is not recorded. Without a real handler it is the plain RecordingScenarioHandler.
 */
class ModelCheckedScenarioHandler : public RecordingScenarioHandler {
    public:
        void checkWith(ScenarioHandler* handler) { handler_ = handler; }
        void failWhenApplied(std::vector<std::string> texts) { fails_when_applied_ = std::move(texts); }

        nlohmann::json applyScenario(const nlohmann::json& scenario, Mode mode) override {
            if (mode == Mode::Execute) {
                const std::string text = scenario.dump();
                for (auto& failing : fails_when_applied_) {
                    if (text.find(failing) != std::string::npos) throw std::runtime_error("the simulator refuses " + failing);
                }
            }
            std::string command = scenario.value("command", std::string());
            if (handler_ && (command == "change_network_characteristics" || command == "clear_network_contingencies")) {
                nlohmann::json reply = handler_->applyScenario(scenario, mode);
                if (reply.value("status", std::string("OK")) != "OK") return reply;
            }
            return RecordingScenarioHandler::applyScenario(scenario, mode);
        }

        std::vector<PassedOverElement> passedOverByStaggeredChanges(size_t from = 0) override {
            return handler_ ? handler_->passedOverByStaggeredChanges(from) : RecordingScenarioHandler::passedOverByStaggeredChanges(from);
        }
        std::vector<ChangeNotApplied> changesNotApplied(size_t from = 0) override {
            return handler_ ? handler_->changesNotApplied(from) : RecordingScenarioHandler::changesNotApplied(from);
        }
        std::vector<std::string> listNodes() override {
            return handler_ ? handler_->listNodes() : RecordingScenarioHandler::listNodes();
        }
        std::vector<std::string> listDestinations(const std::string& source) override {
            return handler_ ? handler_->listDestinations(source) : RecordingScenarioHandler::listDestinations(source);
        }

    private:
        ScenarioHandler* handler_ = nullptr;
        std::vector<std::string> fails_when_applied_;
};

/** The characteristics the model holds for "node <name>" or "link <from> <to>", or why they cannot be read. */
nlohmann::json readBack(ScenarioHandler& handler, const std::string& element) {
    std::istringstream words(element);
    std::string kind, first, second;
    words >> kind >> first >> second;
    try {
        nlohmann::json request = kind == "link"
            ? nlohmann::json{{"command", "get_link_characteristics"}, {"link", {{"from", first}, {"to", second}}}}
            : nlohmann::json{{"command", "get_node_characteristics"}, {"node", first}};
        return handler.applyScenario(request, Mode::Execute).at("reply");
    } catch (const std::exception& e) {
        return {{"error", e.what()}};
    }
}

nlohmann::json readJson(const std::filesystem::path& path) {
    std::ifstream stream(path);
    return nlohmann::json::parse(stream);
}

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    bool update = std::find(args.begin(), args.end(), "--update") != args.end();
    std::erase(args, "--update");
    if (args.size() != 1) {
        std::cerr << "usage: dsl_test <case directory> [--update]\n";
        return 2;
    }
    std::filesystem::path case_dir = args.front();

    spdlog::set_level(spdlog::level::trace);  // Only printed for failing tests, so allowed to be verbose

    CaseSpec spec = readCaseSpec(case_dir);

    // Build a mock of the usual config.toml, use a very high speedup instead of running the cases in real-time for responsiveness of the tests
    std::string config_text = "[master]\nperiod = " + std::to_string(spec.period) + "\nspeedup = 1e9\n";
    if (spec.reload_at) {
        // The Orchestrator emits its DumpStateEvent every dump_period, so one dump event lands at reload_at
        config_text += "dump_period = " + std::to_string(*spec.reload_at) + "\n";
    }
    // A case with a communication network of its own runs on the real information flow model
    const bool has_network = std::filesystem::exists(case_dir / "cyber_config.json");
    if (has_network) config_text += "[hmi]\nlocation = \"SCADA\"\n[information_flow_model]\nseed = 1\n";
    config_text += "[input_files]\ndsl_file = \"script.dsl\"\n";
    if (has_network) config_text += "cyber_config_file = \"cyber_config.json\"\n";
    toml::table config = toml::parse(config_text);

    // One simulation name per run: the engine writes its replay log in a directory of that name, so that a run reads
    // its own log and no other. The logger archives the log in its own directory when the engine ends.
    TmpDirClickHouseLogger logger("dsl_test_" + case_dir.filename().string());
    const std::string simulation_name = logger.directory().filename().string() + "_run";
    struct RemovedAtTheEnd {
        std::filesystem::path directory;
        ~RemovedAtTheEnd() {
            std::error_code ignored;
            std::filesystem::remove_all(directory, ignored);
        }
    } replay_directory{std::filesystem::path("/tmp") / simulation_name};

    Orchestrator::create(case_dir, config, 0.0, spec.duration, simulation_name);

    ExampleDynawoInterface dynawo_interface(NORDIC_NETWORK_FILE, NORDIC_OUTPUTS_FILE, NORDIC_INPUTS_FILE);

    // The model and its handler, when the case has a network. They belong to one Orchestrator: a reload builds
    // them again, from the dump of the model.
    std::unique_ptr<ClickHouseLogger> model_logger;
    std::unique_ptr<InformationFlowModel> model;
    std::unique_ptr<ScenarioHandler> model_handler;

    ModelCheckedScenarioHandler scenario_handler;
    scenario_handler.failWhenApplied(spec.fails_when_applied);
    if (has_network) {
        model_logger = std::make_unique<ClickHouseLogger>(case_dir / "config.toml", "", 0.0, false);
        model = std::make_unique<InformationFlowModel>(true, *model_logger, std::nullopt);
        model_handler = std::make_unique<ScenarioHandler>(*model, 0.0, false);
        scenario_handler.checkWith(model_handler.get());
    }
    scenario_handler.setNetwork(
        {"CC", "SCADA", "substation_1", "substation_2"},
        {{"substation_1", {"CC"}}, {"substation_2", {"CC"}}, {"CC", {"SCADA", "substation_1", "substation_2"}}});
    scenario_handler.failValidationWhen([&dynawo_interface](const nlohmann::json& scenario) -> std::string {
        // Mock of the ScenarioHandler validation step, fails for the commands whose input the dynawo interface does not have
        std::string command = scenario.value("command", std::string());
        std::string attribute = scenario.value("attribute", std::string());
        if (command == "iidm_command" || command == "scale_multiplier") {
            std::string iidm_id = scenario.value("iidm_id", std::string());
            if (!dynawo_interface.hasInput(iidm_id, attribute)) {
                return "No game master input with iidm " + iidm_id + " and attribute " + attribute;
            }
        } else if (command == "dynamic_model_command" || command == "dynamic_model_scale_multiplier") {
            std::string dynamic_model = scenario.value("dynamic_model", std::string());
            try {
                dynawo_interface.getInputFromDynamicModel(dynamic_model, attribute);
            } catch (const std::exception& e) {
                return e.what();
            }
        }
        return "OK";
    });

    // Only the measurements inside a phase's window, so a reload's second half does not replay the first's
    auto schedule_measurements = [&](double from, double to) {
        for (auto& measurement : spec.measurements) {
            if (measurement.time < from || measurement.time >= to) continue;
            Orchestrator::get().emitLater(
                ActualMeasurement(measurement.dynamic_model.empty()
                                      ? dynawo_interface.getOutputFromIidm(measurement.iidm_id, measurement.attribute)
                                      : dynawo_interface.getOutputFromDynamicModel(measurement.dynamic_model, measurement.attribute),
                                   Value(measurement.value), measurement.time, "dsl_test"),
                measurement.time);
        }
    };

    nlohmann::json result;
    bool loaded = false;
    {
        // Scoped so the engine is destroyed, and its replay log archived, before any reload below
        std::optional<DSLEngine> engine;
        try {
            engine.emplace(true, scenario_handler, dynawo_interface, logger, 0.0);
            loaded = true;
        } catch (const std::exception& e) {
            // A case can assert on a rejection just as well as on a run
            result["load_error"] = e.what();
        }

        if (engine) {
            for (auto& partial : spec.completions) {
                auto completions = engine->complete(partial);
                result["completions"][partial] = {{"suggestions", completions.suggestions},
                                                 {"replace_from", completions.replace_from}};
            }
            for (auto& statement : spec.rejected) {
                try {
                    engine->loadScript(statement, "dsl_terminal");
                    result["rejections"][statement] = "accepted";
                } catch (const std::exception& e) {
                    result["rejections"][statement] = e.what();
                }
            }
            schedule_measurements(0.0, spec.reload_at.value_or(spec.duration));
            if (spec.cancel_at) {
                Orchestrator::get().run(spec.cancel_at);  // Leaves the queue intact, so the run below resumes it
                result["cancellation"] = cancelMatchingEvent(*engine, spec.cancel_match);
            }
            if (spec.command_at) {
                Orchestrator::get().run(spec.command_at);
                try {
                    engine->loadScript(spec.command, "dsl_terminal");
                } catch (const std::exception& e) {
                    result["command_error"] = e.what();
                }
            }
            if (spec.replace_at) {
                Orchestrator::get().run(spec.replace_at);
                result["replacement"] = replaceMatchingEvent(*engine, spec.replace_match, spec.replace_with);
            }
            for (auto& [at, command] : spec.json_commands) {
                if (!model_handler) throw std::invalid_argument("json_commands need a cyber_config.json");
                Orchestrator::get().run(at);
                result["json_replies"].push_back(sendJsonCommand(*model_handler, command));
            }
            Orchestrator::get().run(spec.reload_at);
            if (!spec.json_commands.empty() && !spec.reload_at) result["json_command_events"] = jsonCommandEvents(*engine);
            if (!spec.reload_at) readStatuses(*engine, spec, result);
        }
    }

    if (loaded && spec.reload_at) {
        // Create a fresh Orchestrator (with empty event queue as in a real dump/reload cycle) and reload the DSLEngine from dump
        result["reloaded_at"] = *spec.reload_at;
        scenario_handler.checkWith(nullptr);
        model_handler.reset();
        model.reset();
        Orchestrator::create(case_dir, config, *spec.reload_at, spec.duration, simulation_name);
        try {
            if (has_network) {
                model = std::make_unique<InformationFlowModel>(*model_logger, *spec.reload_at);
                model_handler = std::make_unique<ScenarioHandler>(*model, *spec.reload_at, true);
                scenario_handler.checkWith(model_handler.get());
            }
            DSLEngine reloaded(scenario_handler, dynawo_interface, logger, *spec.reload_at);
            schedule_measurements(*spec.reload_at, spec.duration);
            Orchestrator::get().run(std::nullopt);
            readStatuses(reloaded, spec, result);
            if (!spec.json_commands.empty()) result["json_command_events"] = jsonCommandEvents(reloaded);
        } catch (const std::exception& e) {
            result["reload_error"] = e.what();
        }
    }
    result["applied"] = scenario_handler.applied();
    // What a staggered change could not give to an element when its turn came, and why
    if (model_handler) {
        for (auto& passed : model_handler->passedOverByStaggeredChanges()) result["passed_over"].push_back(passed.text);
    }
    if (spec.replay) {
        // Every engine of the run has ended by now, and the logger holds the log they wrote one after the other
        result["replayed"] = nlohmann::json::array();
        std::ifstream replay(logger.directory() / "dsl_replay.dsl");
        for (std::string line; std::getline(replay, line);) result["replayed"].push_back(line);
    }
    for (auto& element : spec.read_back) {
        result["read_back"][element] = model_handler ? readBack(*model_handler, element)
                                                     : nlohmann::json{{"error", "the case has no cyber_config.json"}};
    }

    auto expected_path = case_dir / "expected.json";
    if (update) {
        std::ofstream(expected_path) << result.dump(2) << "\n";
        std::cout << "updated " << expected_path.string() << "\n";
        return 0;
    }
    if (!std::filesystem::exists(expected_path)) {
        std::cerr << "no golden file at " << expected_path.string() << "; run this case with --update to create it\n";
        return 1;
    }
    if (readJson(expected_path) == result) return 0;

    logger.keep();  // Keep the logger artefacts on failed runs for debug purposes
    std::cerr << case_dir.filename().string() << ": the engine did not do what the golden file says.\n"
              << "--- expected ---\n" << readJson(expected_path).dump(2)
              << "\n--- actual ---\n" << result.dump(2)
              << "\nartefacts kept in " << logger.directory().string() << "\n";
    return 1;
}
