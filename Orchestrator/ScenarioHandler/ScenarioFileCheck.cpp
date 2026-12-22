/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "ScenarioFileCheck.h"

#include "BackupPath.h"
#include "FunctionRegistry.h"
#include "InformationFlowModel.h"

#include <algorithm>
#include <array>

namespace scenario_file {

namespace {

const std::array<const char*, 10> kChangeKeys = {"command", "t_start", "t_start_from_now", "nodes", "links", "stagger",
                                                 "delay_function", "drop_function", "corruption_functions", "backup"};

std::string keyOf(const Element& element) {
    return element.is_link ? element.name + '\n' + element.destination : element.name;
}

bool isLink(const nlohmann::json& link) {
    return link.is_object() && link.contains("from") && link["from"].is_string() && link.contains("to") && link["to"].is_string();
}

/** The model reports a description it cannot read (a missing key, a wrong type) with this text. */
std::string invalidDescription(const nlohmann::detail::exception& e, const nlohmann::json& description) {
    return "Invalid config: " + std::string(e.what()) + " in:\n" + description.dump();
}

}  // namespace

std::string Element::describe() const {
    if (is_link) return "link '" + name + "' to '" + destination + "'";
    return "node '" + name + "'";
}

std::vector<Element> elementsOf(const nlohmann::json& command) {
    std::vector<Element> elements;
    const nlohmann::json nodes = command.value("nodes", nlohmann::json::array());
    const nlohmann::json links = command.value("links", nlohmann::json::array());
    size_t index = 0;
    for (const auto& node : nodes) {
        if (!node.is_string()) throw std::invalid_argument("nodes[" + std::to_string(index) + "]: a node is given by its name");
        elements.push_back({false, node.get<std::string>(), ""});
        index++;
    }
    index = 0;
    for (const auto& link : links) {
        if (!isLink(link))
            throw std::invalid_argument("links[" + std::to_string(index) + "]: a link is given as {\"from\": <node>, \"to\": <node>}");
        elements.push_back({true, link["from"].get<std::string>(), link["to"].get<std::string>()});
        index++;
    }
    return elements;
}

std::vector<std::string> unreadKeysOf(const nlohmann::json& command) {
    std::vector<std::string> unread;
    for (const auto& [key, value] : command.items()) {
        (void) value;
        if (std::none_of(kChangeKeys.begin(), kChangeKeys.end(), [&key](const char* known) { return key == known; })) unread.push_back(key);
    }
    return unread;
}

NetworkChangeCheck::NetworkChangeCheck(InformationFlowModel& model) : model_(model) {}

NetworkChangeCheck::~NetworkChangeCheck() = default;

NetworkChangeCheck::Followed& NetworkChangeCheck::follow(const Element& element) {
    const std::string key = keyOf(element);
    auto it = followed_.find(key);
    if (it != followed_.end()) return it->second;

    // The description of the element also tells whether it exists
    nlohmann::json config;
    try {
        config = element.is_link ? model_.getLinkConfig(element.name, element.destination) : model_.getNodeConfig(element.name);
    } catch (const std::invalid_argument& e) {
        throw ElementRefusal(element.describe(), e.what());
    }
    Followed followed;
    if (config.contains("delay_function") && !config["delay_function"].empty()) {
        followed.description = config["delay_function"];
        try {
            followed.function = ifm::DelayFunctionRegistry::get().create(followed.description, ifm::FunctionContext{0, Orchestrator::get().getCurrentTime()});
        } catch (const std::exception&) {
            followed.known = false;
        }
    }
    // The element went through the clears of before this change like the others
    for (const double time : clears_) clearDelayFunction(followed, time);
    return followed_.emplace(key, std::move(followed)).first->second;
}

NetworkChangeCheck::FollowedBackup& NetworkChangeCheck::followBackup(const Element& element) {
    const std::string key = keyOf(element);
    auto it = backups_.find(key);
    if (it != backups_.end()) return it->second;
    nlohmann::json config;
    try {
        config = element.is_link ? model_.getLinkConfig(element.name, element.destination) : model_.getNodeConfig(element.name);
    } catch (const std::invalid_argument& e) {
        throw ElementRefusal(element.describe(), e.what());
    }
    FollowedBackup followed;
    if (config.contains("backup")) {
        followed.exists = true;
        const nlohmann::json& backup = config["backup"];
        if (backup.contains("delay_function") && !backup["delay_function"].empty()) {
            followed.delay.description = backup["delay_function"];
            try {
                followed.delay.function = ifm::DelayFunctionRegistry::get().create(followed.delay.description, ifm::FunctionContext{0, Orchestrator::get().getCurrentTime()});
            } catch (const std::exception&) {
                followed.delay.known = false;
            }
        }
    }
    for (const double time : clears_) clearDelayFunction(followed.delay, time);
    return backups_.emplace(key, std::move(followed)).first->second;
}

void NetworkChangeCheck::clearDelayFunction(Followed& followed, double time) {
    // What CommunicationElement::clearContingencies asks of the delay function, on the copy
    static const nlohmann::json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    if (!followed.known || !followed.function) return;
    try {
        nlohmann::json effective = clear;
        if (followed.function->reconfigure(effective, followed.description, time, true)) followed.description = std::move(effective);
    } catch (const std::exception&) {
        followed.known = false;  // the copy cannot be followed any further
    }
}

void NetworkChangeCheck::clear(double time) {
    injections_.clear();
    cleared_ = true;
    clears_.push_back(time);
    for (auto& [key, followed] : followed_) {
        (void) key;
        clearDelayFunction(followed, time);
    }
    for (auto& [key, backup] : backups_) {
        (void) key;
        clearDelayFunction(backup.delay, time);
    }
}

bool NetworkChangeCheck::changeDelayFunction(Followed& followed, const nlohmann::json& description, double time) {
    // What CommunicationElement::setDelayFunction does, on the copy
    if (description.empty()) {
        followed = Followed{};
        return true;
    }
    if (!followed.known) {
        // The function in place is not known: a description that needs none is checked, the others cannot be
        try {
            followed.function = ifm::DelayFunctionRegistry::get().create(description, ifm::FunctionContext{0, time});
            followed.description = description;
            followed.known = true;
        } catch (const std::exception&) {
            return false;  // the function in place may take it, or not
        }
        return true;
    }
    if (followed.function) {
        nlohmann::json effective = description;
        if (followed.function->reconfigure(effective, followed.description, time, true)) {
            followed.description = std::move(effective);
            return true;
        }
    }
    followed.function = ifm::DelayFunctionRegistry::get().create(description, ifm::FunctionContext{0, time});
    followed.description = description;
    return true;
}

bool NetworkChangeCheck::change(const Element& element, const nlohmann::json& command, double time) {
    Followed& followed = follow(element);
    const nlohmann::json* description = nullptr;
    bool checked = true;
    try {
        // The backup first, as the element takes it
        if (command.contains("backup")) {
            const nlohmann::json& block = command["backup"];
            description = &block;
            FollowedBackup& backup = followBackup(element);
            if (block.is_null()) {
                backup = FollowedBackup{};
            } else {
                BackupPath::checkBlock(block, !backup.exists);
                if (block.contains("delay_function")) {
                    description = &block["delay_function"];
                    checked = changeDelayFunction(backup.delay, *description, time) && checked;
                }
                if (block.contains("drop_function") && !block["drop_function"].empty()) {
                    description = &block["drop_function"];
                    ifm::DropFunctionRegistry::get().create(*description, ifm::FunctionContext{0, time});
                }
                backup.exists = true;
            }
        }
        if (command.contains("delay_function")) {
            description = &command["delay_function"];
            checked = changeDelayFunction(followed, *description, time) && checked;
        }
        if (command.contains("drop_function") && !command["drop_function"].empty()) {
            description = &command["drop_function"];
            ifm::DropFunctionRegistry::get().create(*description, ifm::FunctionContext{0, time});
        }
        if (command.contains("corruption_functions")) {
            for (const auto& corruption : command["corruption_functions"]) {
                if (corruption.empty()) continue;
                description = &corruption;
                if (!element.is_link && corruption.is_object() && corruption.value("pattern", std::string()) == "clear") {
                    // The contingencies of the node end here, those of the file and those in force
                    std::erase_if(injections_, [&element](const Injection& i) { return i.node == element.name; });
                    cleared_nodes_.push_back(element.name);
                }
                // Built as at the time of the command, where a window that is already over is accepted and stays inactive
                ifm::FunctionContext context{0, time};
                context.link = element.is_link;
                const auto function = ifm::CorruptionFunctionRegistry::get().create(corruption, context);
                // Messages injected at a node need a path from it (MessageInjection.h)
                if (const auto* injection = dynamic_cast<const ifm::MessageInjection*>(function.get())) {
                    if (element.is_link) throw std::invalid_argument("messages are injected at a node, as a contingency pattern: send it to a node");
                    model_.checkInjection(element.name, injection->destination());
                    // The bound of the model on the total rate, at the time of the command: the contingencies in force
                    // that have not ended by then (none after a clear of the network), those of the file before it, its own
                    int64_t total = cleared_ ? 0 : model_.injectedUnitsAfter(time, cleared_nodes_);
                    for (const Injection& i : injections_)
                        if (i.ends > time) total += i.units;
                    total += injection->rateUnits();
                    if (total > ifm::MessageInjection::kMaxTotalUnits) throw std::invalid_argument(ifm::MessageInjection::totalRefusal(total));
                    injections_.push_back({element.name, injection->endsAt(), injection->rateUnits()});
                }
            }
        }
    } catch (const nlohmann::detail::exception& e) {
        throw ElementRefusal(element.describe(), invalidDescription(e, *description));
    } catch (const std::exception& e) {
        // Whatever the factory of a function throws: the refusal keeps the element, and the caller adds the command
        throw ElementRefusal(element.describe(), e.what());
    }
    return checked;
}

}  // namespace scenario_file
