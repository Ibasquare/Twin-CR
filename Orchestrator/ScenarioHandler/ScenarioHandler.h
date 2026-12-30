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
#include "ScenarioFileCheck.h"
#include "../utils/ScenarioHandlerInterface.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>


/**
 * Class responsible for reading the scenario file and implementing the scenarios in the simulation
 */
class ScenarioHandler : public ScenarioHandlerInterface {
    public:
        /**
         * 'from_dump' tells that the session starts from the dump taken at 'start_time' by a previous one. A dump holds
         * what the commands of its own instant did, so the commands of the scenario file at 'start_time' are then not
         * applied again; in a session that starts from no dump they are applied.
         */
        ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface& dynawo_interface, double start_time = 0, bool from_dump = false);

        /**
         * Handler of a session without a power system simulator: a command that addresses the simulator is refused.
         * The tests of the commands of the information flow model use it.
         */
        explicit ScenarioHandler(InformationFlowModel& information_flow_model, double start_time = 0, bool from_dump = false);

        /**
         * Apply a scenario based on a JSON scenario
         * If mode is set to Validate, the JSON is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         * Returns string
         */
        nlohmann::json applyScenario(const nlohmann::json& scenario, Mode mode=Mode::Execute) override;

        /**
         * Most elements (nodes and links together) whose state one get_network_state command returns: it bounds the
         * time the reply takes to build and its size. It bounds the same way the sources asked and the pairs returned
         * by one get_integrity_record command.
         */
        static constexpr size_t kMaxStateElements = 500;

        /**
         * The elements that a staggered change passed over, each with the refusal of the model: an element after the
         * first one gets the change at its own time, when nobody waits for an answer, so a refusal then cannot be
         * returned. The simulation goes on; this list and the log hold what was not done, and why.
         */
        std::vector<PassedOverElement> passedOverByStaggeredChanges(size_t from = 0) override;

        /**
         * The changes of the network that were accepted when they arrived and that the model refused when they were
         * applied, each with the command and the refusal: a command sent for a later time, or one that arrives while
         * the simulation runs, is applied by the simulation thread, when nobody waits for an answer. Such a change
         * is not applied, on any of its elements, and the simulation goes on; this list and the log hold it.
         */
        std::vector<ChangeNotApplied> changesNotApplied(size_t from = 0) override;

        std::vector<std::string> listNodes() override {
            return information_flow_model_.listNodes();
        }
        std::vector<std::string> listDestinations(const std::string& source) override {
            return information_flow_model_.listDestinations(source);
        }

    private:
        ScenarioHandler(InformationFlowModel& information_flow_model, DynawoInterface* dynawo_interface, double start_time, bool from_dump);

        /** Where a command comes from: the scenario file read when the session starts, or an interface during the session. */
        enum class Origin { File, Live };

        /** applyScenario for a command of the given origin. */
        nlohmann::json applyCommand(const nlohmann::json& scenario, Mode mode, Origin origin);

        /**
         * True for a time at which a previous session already applied the commands of the scenario file: a time before
         * the start of the session, and in a session that starts from a dump the start time itself (the dump of an
         * instant is taken after the commands of that instant). It is never true of a live command, which is new to
         * the session whatever its time.
         */
        bool appliedBeforeTheSession(double time, Origin origin) const {
            return origin == Origin::File && (time < start_time_ || (from_dump_ && time == start_time_));
        }

        /**
         * Check of the commands of the scenario file, before any of them is applied. Throws std::invalid_argument for
         * the first wrong command, with its place in the file and the message of the check that refuses it. The
         * changes of the network are checked on copies of the functions (see ScenarioFileCheck.h): nothing changes in
         * the model. A command that a previous session applied (appliedBeforeTheSession) is not applied, and not
         * checked.
         */
        void checkScenarioFile(const nlohmann::json& scenarios, const std::string& file);

        /**
         * Reply of get_node_state, get_link_state and get_network_state: the time and the state of each element asked
         * (InformationFlowModel::getNodeState, getLinkState). With Mode::Validate the request is checked and no state is
         * read (null is returned). Throws std::invalid_argument for a wrong request or an element that does not exist.
         */
        nlohmann::json stateReply(const std::string& command, const nlohmann::json& scenario, Mode mode);

        /**
         * Reply of get_integrity_record: the record of the sources asked (every pair when none, at most
         * kMaxStateElements pairs), from 'from' to 'to' (InformationFlowModel::getIntegrityRecord). With Mode::Validate
         * the request is checked and nothing is read (null is returned). Throws std::invalid_argument for a wrong request.
         */
        nlohmann::json integrityRecordReply(const nlohmann::json& scenario, Mode mode);

        /** The power system simulator; throws std::invalid_argument in a session without one. */
        DynawoInterface& dynawoInterface() const;

        /**
         * A change_network_characteristics with a "stagger" that still has elements to change. Its element of rank k
         * gets the functions at t_start + k * stagger, by an event scheduled when the command is executed.
         */
        struct StaggeredChange {
            std::vector<scenario_file::Element> elements;
            std::shared_ptr<const nlohmann::json> functions;
            std::shared_ptr<const nlohmann::json> command;  // as received, for the report of an element passed over
            double t_start = 0;
            double stagger = 0;
            size_t applied = 0;  // elements that got the change, those of before the start of the session included

            /** A product, not a sum: no drift along the list. */
            double timeOf(size_t rank) const { return t_start + static_cast<double>(rank) * stagger; }
        };

        /** The functions of a command go to one element, or with Mode::Validate are checked for it. */
        void changeElement(const scenario_file::Element& element, const nlohmann::json& functions, Mode mode);

        /**
         * A change without a stagger that the simulation thread applies after the command was answered: at the time
         * of the command, or at once for a command that arrived while the simulation runs. The model checks the
         * functions again on every element, then applies them. If it refuses, no element is changed and the refusal
         * is kept with 'command', the command as it was received (changesNotApplied).
         */
        void applyAnsweredChange(const std::vector<scenario_file::Element>& elements, const nlohmann::json& functions,
                                 const std::shared_ptr<const nlohmann::json>& command, double received_at);

        /**
         * One element of a staggered change gets the functions when nobody waits for an answer. An element that the
         * model refuses them for gets none of them and is passed over (passedOverByStaggeredChanges).
         */
        void changeOrPassOver(const scenario_file::Element& element, const nlohmann::json& functions,
                              const std::shared_ptr<const nlohmann::json>& command, double started_at);

        /**
         * True when the calling thread must leave a change to the simulation thread, as an event at the current time:
         * the rule of the information flow model (InformationFlowModel::mustHandOverToMainThread). A paused
         * simulation processes no event, so the caller acts then.
         */
        static bool handsOverToTheSimulationThread();

        /**
         * Execution of a change with a stagger. The elements of a command of the scenario file that a previous session
         * changed (appliedBeforeTheSession) are left as the dump has them; the change is registered for the others
         * and scheduleStaggeredChange gives them the functions or schedules them, on the simulation thread: at once
         * when the caller is that thread or the simulation is paused, else by an event at the current time.
         */
        void startStaggeredChange(const std::vector<scenario_file::Element>& elements, const nlohmann::json& functions,
                                  std::shared_ptr<const nlohmann::json> command, double t_start, double stagger, Origin origin);

        /**
         * The elements of a registered staggered change whose time has come get the functions now, each of the others
         * gets an event at its time. Runs where the clock does not move meanwhile (see startStaggeredChange), so no
         * event is scheduled before the clock. 'answered' says that the command was answered before this runs, as an
         * event: an element that the model refuses the functions for is then passed over, where the caller that
         * still waits gets the refusal.
         */
        void scheduleStaggeredChange(uint64_t id, bool answered);

        /**
         * The element of rank 'rank' of a staggered change gets its functions, unless the change was stopped. An
         * element that the model refuses the change for is passed over (passedOverByStaggeredChanges).
         */
        void applyStaggeredElement(uint64_t id, size_t rank);

        /**
         * Stops the staggered changes in progress (those with an element that got the change): their other elements
         * will not get it. A change whose first element has not come is left to start.
         */
        void stopStaggeredChanges();

        /**
         * stopStaggeredChanges at the time of a clear_network_contingencies: scheduled, or now. "Now" from another
         * thread than the simulation's is an event at the current time, so that the commands act in the order received.
         */
        void stopStaggeredChangesAt(double time);

        /**
         * True for a staggered change of the scenario file that started before the session and still has elements to
         * change in it: a session restarted from a dump reads the file again, and the command must not be skipped.
         */
        bool staggersIntoTheSession(const std::string& command, const nlohmann::json& scenario, double t_start) const;

        /**
         * True for a staggered change of the scenario file that started before the session and that a
         * clear_network_contingencies of the file stopped before the session too: nothing of it is left to apply.
         */
        bool stoppedBeforeTheSession(const nlohmann::json& scenarios, size_t index, const nlohmann::json& scenario) const;

        InformationFlowModel& information_flow_model_;
        DynawoInterface* dynawo_interface_;
        double start_time_;
        bool from_dump_;

        std::mutex staggered_mutex_;  // commands arrive on another thread than the one that applies the changes
        std::unordered_map<uint64_t, StaggeredChange> staggered_;
        uint64_t next_staggered_id_ = 0;
        std::vector<PassedOverElement> passed_over_;  // see passedOverByStaggeredChanges
        std::vector<ChangeNotApplied> not_applied_;  // see changesNotApplied
};

#endif // SCENARIO_HANDLER_H
