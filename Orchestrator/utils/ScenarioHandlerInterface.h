/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef SCENARIO_HANDLER_INTERFACE_H
#define SCENARIO_HANDLER_INTERFACE_H

#include "Mode.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>

/**
 * An element that a staggered change passed over: the element got its turn after the command was answered, the model
 * refused the change for it then, and the simulation went on without it.
 */
struct PassedOverElement {
    double started_at = 0;     // when the first element of the change got it
    double time = 0;           // when this element's turn came
    bool is_link = false;
    std::string name;          // the node, or the origin of the link
    std::string destination;   // of the link
    std::string refusal;       // what the model answered
    std::string text;          // the whole of it, as a sentence
    std::shared_ptr<const nlohmann::json> command;  // as it was received
};

/**
 * A change of the network that was accepted when it arrived and that the model refused when it was applied, when nobody
 * waited for an answer: none of its elements was changed, unless the refusal says otherwise.
 */
struct ChangeNotApplied {
    double time = 0;           // when it was to be applied
    std::string refusal;       // the element that refuses it, and what the model answered
    std::string text;          // the whole of it, as a sentence
    std::shared_ptr<const nlohmann::json> command;  // as it was received
};

/**
 * Interface of the ScenarioHandler. Currently implemented by the ScenarioHandler itself and by a mock (testing/RecordingScenarioHandler.h)
 */
class ScenarioHandlerInterface {
    public:
        virtual ~ScenarioHandlerInterface() = default;
        virtual nlohmann::json applyScenario(const nlohmann::json& scenario, Mode mode) = 0;

        /**
         * The elements that staggered changes passed over since the start of the session, in order, from the one of
         * rank 'from': whoever sent the change reads here what could not be answered when the command was.
         */
        virtual std::vector<PassedOverElement> passedOverByStaggeredChanges(size_t from = 0) {
            (void)from;
            return {};
        }

        /**
         * The changes without a stagger that were not applied after their command was answered, since the start of the
         * session, in order, from the one of rank 'from'.
         */
        virtual std::vector<ChangeNotApplied> changesNotApplied(size_t from = 0) {
            (void)from;
            return {};
        }

        virtual std::vector<std::string> listNodes() = 0;
        virtual std::vector<std::string> listDestinations(const std::string& source) = 0;
};

#endif // SCENARIO_HANDLER_INTERFACE_H
