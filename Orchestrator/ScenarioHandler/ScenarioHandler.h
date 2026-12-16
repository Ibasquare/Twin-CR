/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef SCENARIO_HANDLER_H
#define SCENARIO_HANDLER_H

#include "Broker.h"
#include "InformationFlowModel.h"
#include "DynawoInterface.h"
#include "../utils/ScenarioHandlerInterface.h"

#include <nlohmann/json.hpp>


/**
 * Class responsible for reading the scenario file and implementing the scenarios in the simulation
 */
class ScenarioHandler : public ScenarioHandlerInterface {
    public:
        ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface& dynawo_interface, double start_time = 0);

        /**
         * Handler of a session without a power system simulator: a command that addresses the simulator is refused.
         * The tests of the commands of the information flow model use it.
         */
        explicit ScenarioHandler(InformationFlowModel& information_flow_model, double start_time = 0);

        /**
         * Apply a scenario based on a JSON scenario
         * If mode is set to Validate, the JSON is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         * Returns string
         */
        nlohmann::json applyScenario(const nlohmann::json& scenario, Mode mode=Mode::Execute) override;

        /**
         * Most elements (nodes and links together) whose state one get_network_state command returns: it bounds the
         * time the reply takes to build and its size.
         */
        static constexpr size_t kMaxStateElements = 500;

        std::vector<std::string> listNodes() override {
            return information_flow_model_.listNodes();
        }
        std::vector<std::string> listDestinations(const std::string& source) override {
            return information_flow_model_.listDestinations(source);
        }

    private:
        ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface* dynawo_interface, double start_time);

        /**
         * Check of the commands of the scenario file, before any of them is applied. Throws std::invalid_argument for
         * the first wrong command, with its place in the file and the message of the check that refuses it. The
         * changes of the network are checked on copies of the functions (see ScenarioFileCheck.h): nothing changes in
         * the model. A command whose time is before the start of the session is not applied, and not checked.
         */
        void checkScenarioFile(const nlohmann::json& scenarios, const std::string& file);

        /**
         * Reply of get_node_state, get_link_state and get_network_state: the time and the state of each element asked
         * (InformationFlowModel::getNodeState, getLinkState). With Mode::Validate the request is checked and no state is
         * read (null is returned). Throws std::invalid_argument for a wrong request or an element that does not exist.
         */
        nlohmann::json stateReply(const std::string& command, const nlohmann::json& scenario, Mode mode);

        /** The power system simulator; throws std::invalid_argument in a session without one. */
        DynawoInterface& dynawoInterface() const;

        InformationFlowModel& information_flow_model_;
        DynawoInterface* dynawo_interface_;
        double start_time_;
};

#endif // SCENARIO_HANDLER_H
