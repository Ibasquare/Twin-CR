/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "ScenarioHandler.h"
#include "ScenarioFileCheck.h"
#include "Broker.h"
#include "EventQueue.h"
#include "Information.h"
#include "InformationFlowModel.h"
#include "Orchestrator.h"
#include "../utils/TomlExtension.h"
#include "SignalHandler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

enum class Command {
    Pause,
    Stop,
    Resume,
    FastForward,
    CommandInjection,
    CommandInjectionReceived,
    CommandInjectionGameMaster,
    IidmCommand,
    DynamicModelCommand,
    DynamicModelScaleMultiplier,
    ScaleMultiplier,
    ManualActuatorScada,
    ChangeNetworkCharacteristics,
    ClearNetworkContingencies,
    GetLinkCharacteristics,
    GetNodeCharacteristics,
    GetPathCharacteristics,
    GetNodeState,
    GetLinkState,
    GetNetworkState,
    GetIntegrityRecord,
    GetSimulationName,
    GetInitialClockTime,
    AddDslSubscription,
    AddDslSubscriptionFromIidm,
    RemoveDslSubscription,
    RemoveDslSubscriptionFromIidm,
};

// Each command must have a schema in schemas/Orchestrator/Requests (listed in command.json): tests/native/tsan.py reads this table,
// generates the commands it sends from the schemas, and fails if one is missing
const std::unordered_map<std::string, Command> COMMANDS = {
    {"pause", Command::Pause},
    {"stop", Command::Stop},
    {"resume", Command::Resume},
    {"fast_forward", Command::FastForward},
    {"command_injection", Command::CommandInjection},
    {"command_injection_received", Command::CommandInjectionReceived},
    {"command_injection_game_master", Command::CommandInjectionGameMaster},
    {"iidm_command", Command::IidmCommand},
    {"dynamic_model_command", Command::DynamicModelCommand},
    {"dynamic_model_scale_multiplier", Command::DynamicModelScaleMultiplier},
    {"scale_multiplier", Command::ScaleMultiplier},
    {"manual_actuator_scada", Command::ManualActuatorScada},
    {"change_network_characteristics", Command::ChangeNetworkCharacteristics},
    {"clear_network_contingencies", Command::ClearNetworkContingencies},
    {"get_link_characteristics", Command::GetLinkCharacteristics},
    {"get_node_characteristics", Command::GetNodeCharacteristics},
    {"get_path_characteristics", Command::GetPathCharacteristics},
    {"get_node_state", Command::GetNodeState},
    {"get_link_state", Command::GetLinkState},
    {"get_network_state", Command::GetNetworkState},
    {"get_integrity_record", Command::GetIntegrityRecord},
    {"get_simulation_name", Command::GetSimulationName},
    {"get_initial_clock_time", Command::GetInitialClockTime},
    {"add_dsl_subscription", Command::AddDslSubscription},
    {"add_dsl_subscription_from_iidm", Command::AddDslSubscriptionFromIidm},
    {"remove_dsl_subscription", Command::RemoveDslSubscription},
    {"remove_dsl_subscription_from_iidm", Command::RemoveDslSubscriptionFromIidm},
};

Command stringToCommand(const std::string& name) {
    if (!COMMANDS.contains(name)) {
        throw std::invalid_argument("Unknown scenario type: " + name);
    }
    return COMMANDS.at(name);
}

const char* const kLinkForm = "{\"from\": <node>, \"to\": <node>}";

/** A state command accepts its own keys only: the refusal lists them, and says what to do for the usual mistakes. */
void checkStateCommandKeys(const nlohmann::json& scenario, const std::string& command, std::initializer_list<const char*> allowed) {
    for (const auto& [key, value] : scenario.items()) {
        (void) value;
        if (key == "command") continue;
        bool known = false;
        for (const char* a : allowed) known = known || key == a;
        if (known) continue;
        std::string message = "Command '" + command + "': unknown key '" + key + "' (command";
        for (const char* a : allowed) message += std::string(", ") + a;
        message += ")";
        if (key == "t_start" || key == "t_start_from_now") message += "; a state is read when the command arrives";
        else if (command != "get_network_state" && (key == "nodes" || key == "links")) message += "; several elements are asked with get_network_state";
        throw std::invalid_argument(message);
    }
}

bool isLink(const nlohmann::json& link) {
    return link.is_object() && link.contains("from") && link["from"].is_string() && link.contains("to") && link["to"].is_string();
}

/** The "stagger" of a change_network_characteristics (seconds between two of its elements); 0 when it has none. */
double staggerOf(const nlohmann::json& scenario) {
    if (!scenario.contains("stagger")) return 0.0;
    const nlohmann::json& stagger = scenario["stagger"];
    if (!stagger.is_number() || !std::isfinite(stagger.get<double>()) || stagger.get<double>() < 0)
        throw std::invalid_argument("'stagger' is the time between two elements of the command, in seconds: a number, 0 or more");
    return stagger.get<double>();
}

/** The simulation time at which a command takes effect: its "t_start", or "t_start_from_now" counted from now, or now. */
double startTimeOf(const nlohmann::json& scenario) {
    if (scenario.contains("t_start")) return scenario["t_start"];
    if (scenario.contains("t_start_from_now")) {
        double t_start = scenario["t_start_from_now"];
        return t_start + Orchestrator::get().getCurrentTime();
    }
    return Orchestrator::get().getCurrentTime();
}

}  // namespace

ScenarioHandler::ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface& dynawo_interface, double start_time, bool from_dump) :
ScenarioHandler(information_flow_model, &dynawo_interface, start_time, from_dump) {}

ScenarioHandler::ScenarioHandler(InformationFlowModel& information_flow_model, double start_time, bool from_dump) :
ScenarioHandler(information_flow_model, nullptr, start_time, from_dump) {}

DynawoInterface& ScenarioHandler::dynawoInterface() const {
    if (!dynawo_interface_) throw std::invalid_argument("This command addresses the power system simulator, and the session has none");
    return *dynawo_interface_;
}

ScenarioHandler::ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface* dynawo_interface, double start_time, bool from_dump) :
information_flow_model_(information_flow_model),
dynawo_interface_(dynawo_interface),
start_time_(start_time),
from_dump_(from_dump) {
    auto& working_dir = Orchestrator::get().getWorkingDir();
    auto& config = Orchestrator::get().getConfig();

    auto scenario_name = get_or_continue<std::string>(config, {"input_files", "scenario_file"});
    if (!scenario_name) {
        spdlog::info("No input_files.scenario_file in config.toml, starting with no scheduled scenario");
        return;
    }

    std::filesystem::path scenario_file = working_dir / *scenario_name;
    if (!std::filesystem::exists(scenario_file)) {
        throw std::invalid_argument(fmt::format("Scenario file {} given in config.toml does not exist", scenario_file.string()));
    }

    auto scenarios = nlohmann::json::parse(std::ifstream(scenario_file));

    // Every command is checked before the first one is applied: a wrong file starts no session
    checkScenarioFile(scenarios, scenario_file.string());

    size_t index = 0;
    for (const auto& scenario : scenarios) {
        if (stoppedBeforeTheSession(scenarios, index++, scenario)) {
            spdlog::info("Scenario command {} of {}: its staggered change was stopped by a clear_network_contingencies before the start time {}",
                         index, scenarios.size(), start_time_);
            continue;
        }
        applyCommand(scenario, Mode::Execute, Origin::File);
    }
}

bool ScenarioHandler::staggersIntoTheSession(const std::string& command, const nlohmann::json& scenario, double t_start) const {
    if (command != "change_network_characteristics") return false;
    const double stagger = staggerOf(scenario);
    if (!(stagger > 0)) return false;
    const size_t elements = scenario_file::elementsOf(scenario).size();
    return elements > 0 && !appliedBeforeTheSession(t_start + static_cast<double>(elements - 1) * stagger, Origin::File);
}

bool ScenarioHandler::stoppedBeforeTheSession(const nlohmann::json& scenarios, size_t index, const nlohmann::json& scenario) const {
    const double t_start = startTimeOf(scenario);
    if (!appliedBeforeTheSession(t_start, Origin::File) || !staggersIntoTheSession(scenario["command"], scenario, t_start)) return false;
    // A clear stops a change in progress: one that started before it, or at the same time and written before it. A
    // clear at the start time acts before the elements that the session has to change, whether a previous session
    // applied it or this one does.
    size_t other_index = 0;
    for (const auto& other : scenarios) {
        const size_t place = other_index++;
        if (other["command"] != "clear_network_contingencies") continue;
        const double cleared = startTimeOf(other);
        if (cleared <= start_time_ && (cleared > t_start || (cleared == t_start && place > index))) return true;
    }
    return false;
}

void ScenarioHandler::checkScenarioFile(const nlohmann::json& scenarios, const std::string& file) {
    // What the file does to the nodes and links, one step per element changed and per clear
    struct Step {
        double time;
        size_t command;  // place in the file, from 0
        bool clear;
        scenario_file::Element element;  // of a change
    };
    // A staggered change, as the handler will count it (StaggeredChange)
    struct Staggered {
        size_t elements;
        size_t applied;
        bool stopped = false;
    };
    std::vector<Step> steps;
    std::unordered_map<size_t, Staggered> staggered;  // by place in the file
    std::vector<std::string> places;                  // how a message names each command
    std::vector<const nlohmann::json*> commands;
    std::vector<double> times;

    // The form that the rest of the check relies on: a name and a time for each command
    for (const auto& scenario : scenarios) {
        const size_t index = commands.size();
        commands.push_back(&scenario);
        places.push_back(fmt::format("Scenario file {}: command {} of {}", file, index + 1, scenarios.size()));
        std::string& place = places.back();
        try {
            if (!scenario.is_object() || !scenario.contains("command") || !scenario["command"].is_string())
                throw std::invalid_argument("a command is an object with the name of the command under \"command\", "
                                            "e.g. {\"t_start\": 30, \"command\": \"clear_network_contingencies\"}");
            const std::string named = place + " (\"" + scenario["command"].get<std::string>() + "\"";
            place = named + ")";
            const double t_start = startTimeOf(scenario);
            times.push_back(t_start);
            if (scenario.contains("t_start")) place = fmt::format("{}, t_start {})", named, t_start);
            else if (scenario.contains("t_start_from_now")) place = fmt::format("{}, t_start_from_now {})", named, t_start - Orchestrator::get().getCurrentTime());
        } catch (const std::exception& e) {
            throw std::invalid_argument(place + " is refused: " + e.what());
        }
    }

    for (size_t index = 0; index < commands.size(); index++) {
        const nlohmann::json& scenario = *commands[index];
        const std::string& place = places[index];
        try {
            const std::string name = scenario["command"];
            const double t_start = times[index];
            if (appliedBeforeTheSession(t_start, Origin::File) && !staggersIntoTheSession(name, scenario, t_start)) continue;  // not applied: applyCommand says so

            if (name == "change_network_characteristics") {
                // Each element at the time it gets the change; a previous session changed those of before this one
                const double stagger = staggerOf(scenario);
                const std::vector<scenario_file::Element> elements = scenario_file::elementsOf(scenario);
                for (const auto& key : scenario_file::unreadKeysOf(scenario)) {
                    spdlog::warn("{}: the key '{}' is not one of the command (t_start, t_start_from_now, nodes, links, stagger, "
                                 "delay_function, drop_function, corruption_functions, backup) and is ignored", place, key);
                }
                if (stoppedBeforeTheSession(scenarios, index, scenario)) continue;  // nothing of it is left to apply
                size_t before = 0;
                for (size_t rank = 0; rank < elements.size(); rank++) {
                    const double time = t_start + static_cast<double>(rank) * stagger;
                    if (appliedBeforeTheSession(time, Origin::File)) before++;
                    else steps.push_back({time, index, false, elements[rank]});
                }
                if (stagger > 0) staggered.emplace(index, Staggered{elements.size(), before});
            } else {
                // The other commands check themselves without acting
                const nlohmann::json reply = applyCommand(scenario, Mode::Validate, Origin::File);
                if (reply.contains("status") && reply["status"] != "OK") spdlog::warn("{} will do nothing: {}", place, reply["status"].dump());
                if (name == "clear_network_contingencies") steps.push_back({t_start, index, true, {}});
            }
        } catch (const std::exception& e) {
            throw std::invalid_argument(place + " is refused: " + e.what());
        }
    }

    // The steps are followed in the order in which the session will take them: by time, and as written in the file
    // for those of one instant
    std::stable_sort(steps.begin(), steps.end(), [](const Step& a, const Step& b) { return a.time < b.time; });
    scenario_file::NetworkChangeCheck check(information_flow_model_);
    for (const auto& step : steps) {
        if (step.clear) {
            // The staggered changes in progress stop there (stopStaggeredChanges): their other elements get nothing
            for (auto& [index, change] : staggered) {
                (void) index;
                if (change.applied > 0 && change.applied < change.elements) change.stopped = true;
            }
            check.clear(step.time);
            continue;
        }
        auto change = staggered.find(step.command);
        if (change != staggered.end()) {
            if (change->second.stopped) continue;
            change->second.applied++;
        }
        try {
            if (!check.change(step.element, *commands[step.command], step.time)) {
                spdlog::warn("{} is not checked for {}: the delay function that the element has then cannot be followed before the session, "
                             "and it decides whether it takes the new one. A wrong command fails at its time",
                             places[step.command], step.element.describe());
            }
        } catch (const scenario_file::ElementRefusal& e) {
            throw std::invalid_argument(places[step.command] + " is refused for " + e.element() + ": " + e.what());
        } catch (const std::exception& e) {
            throw std::invalid_argument(places[step.command] + " is refused: " + e.what());
        }
    }
}

/**
 * Emit the signal straight away if it is due for now and the caller is the simulation thread (direct emission from other threads if forobidden), else schedule it.
 */
template <typename Information>
static void emitNowOrLater(Information signal, double t_start) {
    if (t_start <= Orchestrator::get().getCurrentTime() && Orchestrator::get().isMainThread()) {
        Orchestrator::get().emit(signal);
    } else {
        Orchestrator::get().emitLater(std::move(signal), t_start);
    }
}

nlohmann::json ScenarioHandler::applyScenario(const nlohmann::json& scenario, Mode mode) {
    return applyCommand(scenario, mode, Origin::Live);
}

nlohmann::json ScenarioHandler::applyCommand(const nlohmann::json& scenario, Mode mode, Origin origin) {
    nlohmann::json reply;
    reply["status"] = "OK";

    // Note: scenarios can be added during the simulation via the GameMasterInterface, so all functions calls defined here should be thread-safe
    if (spdlog::should_log(spdlog::level::trace)) {
        spdlog::trace("ScenarioHandler received command {}\nto {}", scenario.dump(4), to_string(mode));
    }

    try {
        std::string scenario_type = scenario["command"];

        const double t_start = startTimeOf(scenario);

        // What the session does not apply. A command of the scenario file that a previous session applied, unless it
        // is a staggered change with elements left. A live command whose time is before the start time, unless it
        // changes the network: that one acts at once, as any whose time is past.
        const bool changes_the_network = scenario_type == "change_network_characteristics" || scenario_type == "clear_network_contingencies";
        const bool skipped = origin == Origin::File ? appliedBeforeTheSession(t_start, origin) && !staggersIntoTheSession(scenario_type, scenario, t_start)
                                                    : t_start < start_time_ && !changes_the_network;
        if (skipped) {
            std::string err = t_start < start_time_
                ? fmt::format("Skipping scenario command scheduled for time {}, which is before start time {}", t_start, start_time_)
                : fmt::format("Skipping scenario command scheduled for time {}: the dump that the session starts from, taken at that time, holds what it did", t_start);
            spdlog::warn(err);
            reply["status"] = err;
            return reply;
        }

        switch (stringToCommand(scenario_type)) {
            case Command::Pause: {
                if (mode == Mode::Execute) {
                    Orchestrator::get().scheduleEventOrNow(
                        t_start,
                        makeCallback<&Orchestrator::pause>(&Orchestrator::get())
                    );
                }
                break;
            }
            case Command::Stop: {
                if (mode == Mode::Execute) {
                    Orchestrator::get().scheduleEventOrNow(
                        t_start,
                        makeCallback<&SignalHandler::interrupt>()
                    );
                }
                break;
            }
            case Command::Resume: {
                if (t_start > Orchestrator::get().getCurrentTime()) {
                    reply["status"] = "Error: cannot schedule unpausing the simulation at a future time, since time does not advance when paused";
                    return reply;
                }
                if (mode == Mode::Execute) {
                    Orchestrator::get().resume();
                }
                break;
            }
            case Command::FastForward: {
                if (mode == Mode::Execute) {
                    Orchestrator::get().scheduleEventOrNow(
                        t_start,
                        makeCallback<&Orchestrator::fastForward>(&Orchestrator::get())
                    );
                }
                break;
            }
            case Command::CommandInjection: {
                // Control signal sent through the information flow model
                std::string command_id = scenario["command_id"];
                double value = scenario["value"];
                std::string source = scenario["source"];
                std::string destination = scenario["destination"];
                auto path = information_flow_model_.getPath(source, destination);
                std::string topic = "HMI";
                auto control_signal = ControlSent(command_id, value, t_start, destination, path, topic, std::nullopt);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::CommandInjectionReceived: {
                // Control signal directly sent to its destination
                std::string command_id = scenario["command_id"];
                double value = scenario["value"];
                std::string destination = scenario["destination"];
                std::string topic = scenario["topic"];
                auto control_signal = ControlReceived(command_id, value, t_start, destination, topic, std::nullopt);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::CommandInjectionGameMaster: {
                // Control signal as sent by the game master
                std::string command_id = scenario["command_id"];
                double value = scenario["value"];
                std::string topic = "GameMaster";
                auto control_signal = ActualControl(command_id, value, t_start, topic);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::IidmCommand: {
                // Send a command based on an iidm_id, an attribute (P, Q, state), and the type of the IIDM element
                std::string iidm_id = scenario["iidm_id"];
                double value = scenario["value"];
                std::string attribute = scenario["attribute"];
                std::string topic = "GameMaster";
                std::string command_id = dynawoInterface().getInputFromIidm(iidm_id, attribute);

                auto control_signal = ActualControl(command_id, value, t_start, topic);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::DynamicModelCommand: {
                // Send a command to a purely dynamic model
                std::string dynamic_model = scenario["dynamic_model"];
                double value = scenario["value"];
                std::string attribute = scenario["attribute"];
                std::string topic = "GameMaster";
                std::string command_id = dynawoInterface().getInputFromDynamicModel(dynamic_model, attribute);

                auto control_signal = ActualControl(command_id, value, t_start, topic);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::DynamicModelScaleMultiplier: {
                // scale_multiplier for a purely dynamic model
                std::string dynamic_model = scenario["dynamic_model"];
                std::string attribute = scenario["attribute"];
                double multiplier_increase = scenario["multiplier_increase"];
                std::string command_id = dynawoInterface().getInputFromDynamicModel(dynamic_model, attribute);

                if (mode == Mode::Execute) {
                    if (t_start <= Orchestrator::get().getCurrentTime() && Orchestrator::get().isMainThread()) {
                        dynawoInterface().scaleMultiplierBy(command_id, multiplier_increase);
                    } else {
                        Orchestrator::get().scheduleEvent(
                            t_start,
                            makeCallback<&DynawoInterface::scaleMultiplierBy>(&dynawoInterface(), command_id, multiplier_increase)
                        );
                    }
                }
                break;
            }
            case Command::ScaleMultiplier: {
                // Increase the multiplier of a Dynawo Updatable (UpdatableDiscrete/UpdatableContinuous)
                // Logs a warning if the Dynawo variable is not connected via UpdatableDiscrete/UpdatableContinuous
                // (in the future, all Dynawo connections will have this functionality)
                std::string iidm_id = scenario["iidm_id"];
                std::string attribute = scenario["attribute"];
                double multiplier_increase = scenario["multiplier_increase"];
                std::string command_id = dynawoInterface().getInputFromIidm(iidm_id, attribute);

                if (mode == Mode::Execute) {
                    if (t_start <= Orchestrator::get().getCurrentTime() && Orchestrator::get().isMainThread()) {
                        dynawoInterface().scaleMultiplierBy(command_id, multiplier_increase);
                    } else {
                        Orchestrator::get().scheduleEvent(
                            t_start,
                            makeCallback<&DynawoInterface::scaleMultiplierBy>(&dynawoInterface(), command_id, multiplier_increase)
                        );
                    }
                }
                break;
            }
            case Command::ManualActuatorScada: {
                // Sends a TS from the SCADA to itself
                std::string command_id = scenario["command_id"];
                double value = scenario["value"];
                std::string topic = scenario["topic"];
                auto& config = Orchestrator::get().getConfig();
                auto scada_location = get_or_throw<std::string>(config, {"hmi", "location"});
                auto control_signal = MeasurementSent(command_id, value, t_start,
                    scada_location, information_flow_model_.getPath(scada_location, scada_location), topic, std::nullopt);

                if (mode == Mode::Execute) emitNowOrLater(std::move(control_signal), t_start);
                break;
            }
            case Command::ChangeNetworkCharacteristics: {
                // Modification of the information flow model (delay, drop, and/or corruption function)
                // The nodes, then the links, as written (none if a list is not given). The lists are read in one way
                // whatever the path of the command, before anything changes: a malformed element refuses the command.
                const std::vector<scenario_file::Element> elements = scenario_file::elementsOf(scenario);

                // What the model reads of the command: its functions. Each element whose change is scheduled holds a
                // copy until its time, so the copy must not hold the lists of the command.
                nlohmann::json functions = nlohmann::json::object();
                for (const char* function : {"delay_function", "drop_function", "corruption_functions", "backup"}) {
                    if (scenario.contains(function)) functions[function] = scenario[function];
                }
                // What the model checks when the command is received: the same without the functions that the command
                // removes ({}). There is nothing to check in a removal, and the model removes a function it is handed
                // empty whatever the mode, which would take the function away before the time of the command.
                nlohmann::json checked;
                // Checked when it is received: the bound of the forged messages counts what is not over by its time
                std::optional<NetworkGraph::BoundCheckTime> bound_time;
                if (mode == Mode::Validate) {
                    bound_time.emplace(information_flow_model_.boundCheckedAt(t_start));
                    checked = functions;
                    for (const char* function : {"delay_function", "drop_function"}) {
                        if (checked.contains(function) && checked[function].empty()) checked.erase(function);
                    }
                }
                // Once each element is checked: the forged messages of the model are bounded together, and the nodes
                // of the command count together
                const auto checkTotal = [&] {
                    if (!checked.contains("corruption_functions")) return;
                    std::vector<std::string> nodes;
                    for (const auto& element : elements)
                        if (!element.is_link) nodes.push_back(element.name);
                    information_flow_model_.checkInjectedTotal(nodes, checked["corruption_functions"]);
                };

                // With a stagger, the elements get the functions one after the other (nodes, then links, as written)
                const double stagger = staggerOf(scenario);
                if (stagger > 0) {
                    if (mode == Mode::Execute) {
                        startStaggeredChange(elements, functions, std::make_shared<const nlohmann::json>(scenario), t_start, stagger, origin);
                    } else {
                        for (const auto& element : elements) changeElement(element, checked, mode);
                        checkTotal();
                    }
                    return reply;
                }

                if (mode == Mode::Validate) {  // Validate now
                    for (const auto& element : elements) changeElement(element, checked, mode);
                    break;
                }
                const double now = Orchestrator::get().getCurrentTime();
                if (t_start > now) {
                    // Applied at its time by the simulation thread, long after the command is answered
                    Orchestrator::get().scheduleEvent(t_start, makeCallback<&ScenarioHandler::applyAnsweredChange>(
                        this, elements, functions, std::make_shared<const nlohmann::json>(scenario), now));
                } else if (handsOverToTheSimulationThread()) {
                    // Applied by the simulation thread as an event at the current time. The model would hand each
                    // element over the same way; handed over here, a refusal of the model at that point is caught.
                    Orchestrator::get().scheduleEvent(now, makeCallback<&ScenarioHandler::applyAnsweredChange>(
                        this, elements, functions, std::make_shared<const nlohmann::json>(scenario), now));
                } else {
                    // The caller is the simulation thread, or the simulation is paused and processes no event: the
                    // characteristics change now, and a refusal goes to the caller
                    for (const auto& element : elements) changeElement(element, functions, mode);
                }
                if (mode == Mode::Validate) checkTotal();
                break;
            }
            case Command::ClearNetworkContingencies: {
                // End of the contingency patterns on every node and link of the information flow model
                if (mode == Mode::Execute) {
                    stopStaggeredChangesAt(t_start);  // the elements that a staggered change has not reached will not get it
                    if (t_start <= Orchestrator::get().getCurrentTime()) {
                        information_flow_model_.clearContingencies();
                    } else {
                        Orchestrator::get().scheduleEvent(t_start, makeCallback<&InformationFlowModel::clearContingencies>(&information_flow_model_));
                    }
                }
                break;
            }
            case Command::GetLinkCharacteristics: {
                std::string from = scenario["link"]["from"];
                std::string to = scenario["link"]["to"];
                reply["reply"] = information_flow_model_.getLinkConfig(from, to);
                break;
            }
            case Command::GetNodeCharacteristics: {
                std::string node_name = scenario["node"];
                reply["reply"] = information_flow_model_.getNodeConfig(node_name);
                break;
            }
            case Command::GetPathCharacteristics: {
                std::string source = scenario["source"];
                std::string destination = scenario["destination"];
                reply["reply"] = information_flow_model_.getPathConfig(source, destination);
                break;
            }
            case Command::GetNodeState:
            case Command::GetLinkState:
            case Command::GetNetworkState: {
                // State of nodes and links of the information flow model (what the elements are doing, not their configuration)
                nlohmann::json state = stateReply(scenario_type, scenario, mode);
                if (mode == Mode::Execute) reply["reply"] = std::move(state);
                break;
            }
            case Command::GetIntegrityRecord: {
                // What became of the non-credible messages, per source and destination and per second (IntegrityRecord.h)
                nlohmann::json record = integrityRecordReply(scenario, mode);
                if (mode == Mode::Execute) reply["reply"] = std::move(record);
                break;
            }
            case Command::GetSimulationName: {
                reply["reply"] = Orchestrator::get().getSimulationName();
                break;
            }
            case Command::GetInitialClockTime: {
                auto duration_since_epoch = Orchestrator::get().getInitialClockTime().time_since_epoch();
                double seconds = std::chrono::duration_cast<std::chrono::duration<double>>(duration_since_epoch).count();
                reply["reply"] = seconds;
                break;
            }
            case Command::AddDslSubscription: {
                std::string id = scenario["id"];
                if (mode == Mode::Execute) {
                    Broker::get().add_dsl_subscription(id);
                }
                break;
            }
            case Command::AddDslSubscriptionFromIidm: {
                std::string iidm_id = scenario["iidm_id"];
                std::string attribute = scenario["attribute"];
                std::string output_id = dynawoInterface().getOutputFromIidm(iidm_id, attribute);
                if (mode == Mode::Execute) {
                    Broker::get().add_dsl_subscription(output_id);
                }
                reply["reply"] = output_id;
                break;
            }
            case Command::RemoveDslSubscription: {
                std::string id = scenario["id"];
                if (mode == Mode::Execute) {
                    Broker::get().remove_dsl_subscription(id);
                }
                break;
            }
            case Command::RemoveDslSubscriptionFromIidm: {
                std::string iidm_id = scenario["iidm_id"];
                std::string attribute = scenario["attribute"];
                std::string output_id = dynawoInterface().getOutputFromIidm(iidm_id, attribute);
                if (mode == Mode::Execute) {
                    Broker::get().remove_dsl_subscription(output_id);
                }
                reply["reply"] = output_id;
                break;
            }
        }

    } catch (const nlohmann::detail::type_error& e) {
        throw std::invalid_argument("Invalid scenario: " + std::string(e.what()) + " in:\n" + scenario.dump());
    }
    return reply;
}

void ScenarioHandler::changeElement(const scenario_file::Element& element, const nlohmann::json& functions, Mode mode) {
    if (element.is_link) information_flow_model_.addCharacteristicsToLink(element.name, element.destination, functions, mode);
    else information_flow_model_.addCharacteristicsToNode(element.name, functions, mode);
}

namespace {

/**
 * What the model checks of the functions of a command just before they are applied, when nobody waits for an answer:
 * the functions that an element can refuse because of what it has become since the command arrived (a delay pattern
 * on a link that has lost its queue), without those that the command removes ({}).
 * The corruption functions are left out. Their check asks more than their application: a window that is over is
 * refused when a command arrives and put in place, inactive, when the command is applied. They also go to an element
 * before the other functions, so one that the model refuses at that point leaves the element as it was.
 */
nlohmann::json functionsToCheckAgain(const nlohmann::json& functions) {
    nlohmann::json checked = functions;
    checked.erase("corruption_functions");
    for (const char* function : {"delay_function", "drop_function"}) {
        if (checked.contains(function) && checked[function].empty()) checked.erase(function);
    }
    return checked;
}

std::string nameOf(const scenario_file::Element& element) {
    return element.is_link ? fmt::format("the link from {} to {}", element.name, element.destination) : fmt::format("the node {}", element.name);
}

}  // namespace

void ScenarioHandler::applyAnsweredChange(const std::vector<scenario_file::Element>& elements, const nlohmann::json& functions,
                                          const std::shared_ptr<const nlohmann::json>& command, double received_at) {
    const scenario_file::Element* current = nullptr;
    size_t changed = 0;
    try {
        // Checked on every element first: one that refuses leaves all of them as they are
        const nlohmann::json checked = functionsToCheckAgain(functions);
        for (const auto& element : elements) {
            current = &element;
            changeElement(element, checked, Mode::Validate);
        }
        for (const auto& element : elements) {
            current = &element;
            changeElement(element, functions, Mode::Execute);
            changed++;
        }
    } catch (const std::exception& e) {
        // The command was accepted when it arrived. An element has changed since (it has lost the queue that a delay
        // pattern needs). Nobody waits for an answer at this point, so the refusal would end the simulation: the
        // change is not applied, and the refusal is kept for whoever asks.
        ChangeNotApplied change;
        change.time = Orchestrator::get().getCurrentTime();
        change.command = command;
        change.refusal = fmt::format("{} refuses it: {}", current ? nameOf(*current) : "an element", e.what());
        if (changed > 0) change.refusal += fmt::format(" ({} of its {} elements were changed before)", changed, elements.size());
        change.text = fmt::format("The change of the network received at {} s was not applied at {} s: {}", received_at, change.time, change.refusal);
        spdlog::error("{}", change.text);
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        not_applied_.push_back(std::move(change));
    }
}

std::vector<ChangeNotApplied> ScenarioHandler::changesNotApplied(size_t from) {
    std::lock_guard<std::mutex> lock(staggered_mutex_);
    if (from >= not_applied_.size()) return {};
    return {not_applied_.begin() + static_cast<long>(from), not_applied_.end()};
}

bool ScenarioHandler::handsOverToTheSimulationThread() {
    return !Orchestrator::get().isMainThread() && !Orchestrator::get().isPaused();
}

void ScenarioHandler::startStaggeredChange(const std::vector<scenario_file::Element>& elements, const nlohmann::json& functions,
                                           std::shared_ptr<const nlohmann::json> command, double t_start, double stagger, Origin origin) {
    StaggeredChange change;
    change.elements = elements;
    change.functions = std::make_shared<const nlohmann::json>(functions);
    change.command = std::move(command);
    change.t_start = t_start;
    change.stagger = stagger;

    // The times grow with the rank: first come the elements that a previous session changed
    const size_t count = change.elements.size();
    while (change.applied < count && appliedBeforeTheSession(change.timeOf(change.applied), origin)) change.applied++;
    if (change.applied > 0) {
        spdlog::info("Staggered change of {} elements started at {}, session started at {}: {} elements got it before, {} are left",
                     count, t_start, start_time_, change.applied, count - change.applied);
    }
    if (change.applied == count) return;

    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        id = next_staggered_id_++;
        staggered_.emplace(id, std::move(change));
    }
    // The times of the elements are compared with the clock and scheduled by the thread that moves the clock: from
    // another one, the clock could pass a time between its comparison and its scheduling, and the event would be
    // inserted behind it
    if (handsOverToTheSimulationThread()) {
        Orchestrator::get().scheduleEvent(Orchestrator::get().getCurrentTime(), makeCallback<&ScenarioHandler::scheduleStaggeredChange>(this, id, true));
    } else {
        scheduleStaggeredChange(id, false);
    }
}

void ScenarioHandler::scheduleStaggeredChange(uint64_t id, bool answered) {
    std::vector<scenario_file::Element> due;
    std::vector<double> later;
    std::shared_ptr<const nlohmann::json> functions;
    std::shared_ptr<const nlohmann::json> command;
    size_t first_later = 0;
    double started_at = 0;
    {
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        auto it = staggered_.find(id);
        if (it == staggered_.end()) return;
        StaggeredChange& change = it->second;
        const double now = Orchestrator::get().getCurrentTime();
        const size_t count = change.elements.size();
        first_later = change.applied;
        while (first_later < count && change.timeOf(first_later) <= now) first_later++;
        due.assign(change.elements.begin() + static_cast<long>(change.applied), change.elements.begin() + static_cast<long>(first_later));
        for (size_t rank = first_later; rank < count; rank++) later.push_back(change.timeOf(rank));
        functions = change.functions;
        command = change.command;
        started_at = change.t_start;
        // The change is in progress before its first event can run
        change.applied = first_later;
        if (first_later == count) staggered_.erase(it);
    }
    for (const auto& element : due) {
        if (answered) changeOrPassOver(element, *functions, command, started_at);
        else changeElement(element, *functions, Mode::Execute);
    }
    for (size_t i = 0; i < later.size(); i++) {
        Orchestrator::get().scheduleEvent(later[i], makeCallback<&ScenarioHandler::applyStaggeredElement>(this, id, first_later + i));
    }
}

void ScenarioHandler::applyStaggeredElement(uint64_t id, size_t rank) {
    scenario_file::Element element;
    std::shared_ptr<const nlohmann::json> functions;
    std::shared_ptr<const nlohmann::json> command;
    double started_at = 0;
    {
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        auto it = staggered_.find(id);
        if (it == staggered_.end()) return;  // stopped by clear_network_contingencies
        element = it->second.elements[rank];
        started_at = it->second.t_start;
        functions = it->second.functions;
        command = it->second.command;
        it->second.applied++;
        if (rank + 1 == it->second.elements.size()) staggered_.erase(it);
    }
    changeOrPassOver(element, *functions, command, started_at);
}

void ScenarioHandler::changeOrPassOver(const scenario_file::Element& element, const nlohmann::json& functions,
                                       const std::shared_ptr<const nlohmann::json>& command, double started_at) {
    try {
        // Checked first: the functions go to the element one after the other, so that without this check an element
        // that refuses one of them would keep those given before it
        changeElement(element, functionsToCheckAgain(functions), Mode::Validate);
        changeElement(element, functions, Mode::Execute);
    } catch (const std::exception& e) {
        // The command was checked on every element when it was received. This element has changed since (it has lost
        // the queue that a delay pattern needs). Nobody waits for an answer at this point, so the refusal would end
        // the simulation: the element is passed over and gets nothing of the command, the elements after it still
        // get the change, and the refusal is kept for whoever asks.
        PassedOverElement passed;
        passed.started_at = started_at;
        passed.command = command;
        passed.time = Orchestrator::get().getCurrentTime();
        passed.is_link = element.is_link;
        passed.name = element.name;
        passed.destination = element.destination;
        passed.refusal = e.what();
        passed.text = fmt::format("{} did not get the staggered change at {} s: {}",
                                  element.is_link ? fmt::format("The link from {} to {}", element.name, element.destination)
                                                  : fmt::format("The node {}", element.name),
                                  passed.time, passed.refusal);
        spdlog::error("{}", passed.text);
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        passed_over_.push_back(std::move(passed));
    }
}

std::vector<PassedOverElement> ScenarioHandler::passedOverByStaggeredChanges(size_t from) {
    std::lock_guard<std::mutex> lock(staggered_mutex_);
    if (from >= passed_over_.size()) return {};
    return {passed_over_.begin() + static_cast<long>(from), passed_over_.end()};
}

void ScenarioHandler::stopStaggeredChanges() {
    size_t changes = 0;
    size_t elements = 0;
    {
        std::lock_guard<std::mutex> lock(staggered_mutex_);
        for (auto it = staggered_.begin(); it != staggered_.end();) {
            if (it->second.applied == 0) {
                ++it;  // not started: not a contingency in progress
                continue;
            }
            changes++;
            elements += it->second.elements.size() - it->second.applied;
            it = staggered_.erase(it);
        }
    }
    if (changes > 0) spdlog::info("{} staggered changes stopped: {} elements will not get them", changes, elements);
}

void ScenarioHandler::stopStaggeredChangesAt(double time) {
    const double now = Orchestrator::get().getCurrentTime();
    if (time > now) {
        Orchestrator::get().scheduleEvent(time, makeCallback<&ScenarioHandler::stopStaggeredChanges>(this));
    } else if (handsOverToTheSimulationThread()) {
        // In the order received: after the staggered changes that wait for the simulation thread to start
        Orchestrator::get().scheduleEvent(now, makeCallback<&ScenarioHandler::stopStaggeredChanges>(this));
    } else {
        stopStaggeredChanges();
    }
}

nlohmann::json ScenarioHandler::integrityRecordReply(const nlohmann::json& scenario, Mode mode) {
    const std::string command = "get_integrity_record";
    const std::string owner = "Command '" + command + "'";
    checkStateCommandKeys(scenario, command, {"sources", "from", "to"});
    const std::string limit = std::to_string(kMaxStateElements);
    std::vector<std::string> sources;
    if (scenario.contains("sources")) {
        const nlohmann::json& list = scenario["sources"];
        if (!list.is_array()) throw std::invalid_argument(owner + ": 'sources' must be a list of sources (the topics of the messages), at most " + limit);
        if (list.size() > kMaxStateElements)
            throw std::invalid_argument(owner + ": " + std::to_string(list.size()) + " sources asked, at most " + limit + " in one command: send several commands");
        for (size_t i = 0; i < list.size(); i++) {
            if (!list[i].is_string()) throw std::invalid_argument(owner + ", sources[" + std::to_string(i) + "]: a source is given by its topic");
            sources.push_back(list[i].get<std::string>());
        }
    }
    const auto second = [&owner, &scenario](const char* key) -> std::optional<int64_t> {
        if (!scenario.contains(key)) return std::nullopt;
        const nlohmann::json& t = scenario[key];
        if (t.is_number_integer()) return t.get<int64_t>();
        // A real number that is a whole number (3.0) is that second
        const double value = t.is_number() ? t.get<double>() : std::nan("");
        if (!(std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 9e15))
            throw std::invalid_argument(owner + ": '" + key + "' must be a whole second (the time of emission of the messages), e.g. 112");
        return static_cast<int64_t>(value);
    };
    const std::optional<int64_t> from = second("from");
    const std::optional<int64_t> to = second("to");
    if (from && to && *from > *to)
        throw std::invalid_argument(owner + ": 'from' (" + std::to_string(*from) + ") is after 'to' (" + std::to_string(*to) + ")");
    if (mode != Mode::Execute) return nullptr;
    return information_flow_model_.getIntegrityRecord(sources, from, to, kMaxStateElements);
}

nlohmann::json ScenarioHandler::stateReply(const std::string& command, const nlohmann::json& scenario, Mode mode) {
    const std::string owner = "Command '" + command + "'";

    if (command == "get_node_state") {
        checkStateCommandKeys(scenario, command, {"node"});
        if (!scenario.contains("node") || !scenario["node"].is_string())
            throw std::invalid_argument(owner + ": give the name of the node, e.g. {\"command\": \"get_node_state\", \"node\": \"ARP_1\"}");
        if (mode != Mode::Execute) return nullptr;
        const double time = Orchestrator::get().getCurrentTime();
        return {{"time", time}, {"state", information_flow_model_.getNodeState(scenario["node"].get<std::string>())}};
    }

    if (command == "get_link_state") {
        checkStateCommandKeys(scenario, command, {"link"});
        if (!scenario.contains("link") || !isLink(scenario["link"]))
            throw std::invalid_argument(owner + ": give the link as " + kLinkForm +
                                        ", e.g. {\"command\": \"get_link_state\", \"link\": {\"from\": \"ARP_1\", \"to\": \"SCADA\"}}");
        if (mode != Mode::Execute) return nullptr;
        const nlohmann::json& link = scenario["link"];
        const double time = Orchestrator::get().getCurrentTime();
        return {{"time", time}, {"state", information_flow_model_.getLinkState(link["from"].get<std::string>(), link["to"].get<std::string>())}};
    }

    // get_network_state: the lists of change_network_characteristics
    checkStateCommandKeys(scenario, command, {"nodes", "links"});
    static const nlohmann::json none = nlohmann::json::array();
    const nlohmann::json& nodes = scenario.contains("nodes") ? scenario["nodes"] : none;
    const nlohmann::json& links = scenario.contains("links") ? scenario["links"] : none;
    if (!nodes.is_array()) throw std::invalid_argument(owner + ": 'nodes' must be a list of node names");
    if (!links.is_array()) throw std::invalid_argument(owner + ": 'links' must be a list of links, each " + kLinkForm);
    const size_t asked = nodes.size() + links.size();
    const std::string limit = std::to_string(kMaxStateElements);
    if (asked == 0)
        throw std::invalid_argument(owner + ": give the elements in 'nodes' (names) and 'links' (" + kLinkForm + "), at most " + limit + " in one command");
    if (asked > kMaxStateElements)
        throw std::invalid_argument(owner + ": " + std::to_string(asked) + " elements asked, at most " + limit +
                                    " in one command: send several commands of at most " + limit + " elements");
    for (size_t i = 0; i < nodes.size(); i++) {
        if (!nodes[i].is_string()) throw std::invalid_argument(owner + ", nodes[" + std::to_string(i) + "]: a node is given by its name");
    }
    for (size_t i = 0; i < links.size(); i++) {
        if (!isLink(links[i])) throw std::invalid_argument(owner + ", links[" + std::to_string(i) + "]: a link is given as " + kLinkForm);
    }
    if (mode != Mode::Execute) return nullptr;

    // Each state is read under the lock of the model, which is released between two elements: the simulation is
    // never held for the whole list
    const double time = Orchestrator::get().getCurrentTime();
    nlohmann::json node_states = nlohmann::json::array();
    nlohmann::json link_states = nlohmann::json::array();
    for (size_t i = 0; i < nodes.size(); i++) {
        const std::string name = nodes[i].get<std::string>();
        try {
            node_states.push_back({{"node", name}, {"state", information_flow_model_.getNodeState(name)}});
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument(owner + ", nodes[" + std::to_string(i) + "]: " + e.what());
        }
    }
    for (size_t i = 0; i < links.size(); i++) {
        const std::string from = links[i]["from"].get<std::string>();
        const std::string to = links[i]["to"].get<std::string>();
        try {
            link_states.push_back({{"link", {{"from", from}, {"to", to}}}, {"state", information_flow_model_.getLinkState(from, to)}});
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument(owner + ", links[" + std::to_string(i) + "]: " + e.what());
        }
    }
    return {{"time", time}, {"nodes", std::move(node_states)}, {"links", std::move(link_states)}};
}
