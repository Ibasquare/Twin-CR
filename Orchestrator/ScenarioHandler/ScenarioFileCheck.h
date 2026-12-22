/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef SCENARIO_FILE_CHECK_H
#define SCENARIO_FILE_CHECK_H

#include <nlohmann/json.hpp>

#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

class DelayFunction;
class InformationFlowModel;

namespace scenario_file {

/** A node or a link named by a command. */
struct Element {
    bool is_link = false;
    std::string name;         // the node, or the source of the link
    std::string destination;  // of the link

    /** As a message names it: node 'ARP_1', link 'ARP_1' to 'SCADA'. */
    std::string describe() const;
};

/**
 * The elements of a change_network_characteristics command in the order in which they get the change: its nodes, then
 * its links, as written. Throws std::invalid_argument, with the place in the list, for a node that is not a name or a
 * link that is not {"from": <node>, "to": <node>}.
 */
std::vector<Element> elementsOf(const nlohmann::json& command);

/** The keys of the command that change_network_characteristics does not read (they are ignored). */
std::vector<std::string> unreadKeysOf(const nlohmann::json& command);

/** Refusal of a change for one element: what() is the message of the check. */
class ElementRefusal : public std::invalid_argument {
    public:
        ElementRefusal(std::string element, const std::string& message) : std::invalid_argument(message), element_(std::move(element)) {}
        const std::string& element() const { return element_; }

    private:
        std::string element_;
};

/**
 * Check of the changes that a scenario file makes to the nodes and links, before the session starts.
 *
 * The changes are given in the order of their times. Each function is built as it will be when its time comes, with
 * the checks of the model (the function registries, and for a delay function the function it would replace), but on
 * no element: nothing changes in the model, and no random stream of the model is used.
 *
 * A delay function may be taken in place by the one the element has (a pattern or an update on a queue), so the
 * check follows, for each element that the file names, the delay function it will have: at first a copy built from
 * the description of the element, then what the earlier changes of the file and its clear_network_contingencies make
 * of it, each by the code that the element runs for it. What cannot be known before the session is left to the time
 * of the command: the messages in a queue, and what a live command changes meanwhile.
 *
 * The check never refuses what the model would run: where it cannot follow a function (one that cannot be rebuilt
 * from its description), it checks nothing that depends on it and says so to its caller, which warns.
 */
class NetworkChangeCheck {
    public:
        explicit NetworkChangeCheck(InformationFlowModel& model);
        ~NetworkChangeCheck();

        /**
         * One element gets the functions of the command at 'time'. Throws ElementRefusal, whatever the check of a
         * function throws. Returns false when the delay function of the command could not be checked, because the
         * one that the element has then cannot be followed and may take the new one or refuse it.
         */
        bool change(const Element& element, const nlohmann::json& command, double time);

        /**
         * A clear_network_contingencies at 'time': the delay function that each element will have gives up the
         * patterns it carries, as CommunicationElement::clearContingencies makes it do. It holds for the elements
         * that the check meets later too.
         */
        void clear(double time);

    private:
        struct Followed {
            std::shared_ptr<DelayFunction> function;  // null: the element has none
            nlohmann::json description;
            bool known = true;  // false when the function of the element could not be rebuilt: its changes are not checked
        };

        /** The backup path an element will have: whether it exists, and its delay function, followed as above. */
        struct FollowedBackup {
            bool exists = false;
            Followed delay;
        };

        Followed& follow(const Element& element);
        FollowedBackup& followBackup(const Element& element);
        bool changeDelayFunction(Followed& followed, const nlohmann::json& description, double time);
        static void clearDelayFunction(Followed& followed, double time);

        InformationFlowModel& model_;
        std::unordered_map<std::string, Followed> followed_;
        std::unordered_map<std::string, FollowedBackup> backups_;
        std::vector<double> clears_;  // the times of the clears so far, for the elements met after them

        // The contingencies of the file that inject messages (MessageInjection.h), for the bound of the model on their
        // total rate: their node, the end of their window and their rate
        struct Injection {
            std::string node;
            double ends;
            int64_t units;  // its rate (MessageInjection::unitsOf)
        };
        std::vector<Injection> injections_;
        std::vector<std::string> cleared_nodes_;  // the nodes whose contingencies in force a "clear" of the file ends
        bool cleared_ = false;                    // a clear_network_contingencies ends those of every node
};

}  // namespace scenario_file

#endif // SCENARIO_FILE_CHECK_H
