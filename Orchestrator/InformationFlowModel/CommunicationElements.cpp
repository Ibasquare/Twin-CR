/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "CommunicationElements.h"
#include "FunctionRegistry.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "../utils/JsonExtension.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <memory>

namespace {

bool isPattern(const nlohmann::json& description) {
    return description.is_object() && description.value("type", std::string()) == "pattern";
}

/**
 * Description kept for a drop function. A pattern is laid over the function that the element has: its description
 * keeps that of the function under "over", and the "clear" pattern gives it back.
 */
nlohmann::json describeDropFunction(const nlohmann::json& config, const nlohmann::json& previous) {
    if (!isPattern(config)) return config;
    nlohmann::json over = isPattern(previous) ? previous.value("over", nlohmann::json()) : previous;
    if (config.value("pattern", std::string()) == "clear") return over;
    nlohmann::json description = config;
    if (!over.empty()) description["over"] = std::move(over);
    return description;
}

}  // namespace

std::recursive_mutex& CommunicationElement::stateMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

bool CommunicationElement::apply(MeasurementReceived& info) {
    return genericApply(info);
}

bool CommunicationElement::apply(ControlReceived& info) {
    return genericApply(info);
}

void CommunicationElement::setDelayFunction(const nlohmann::json::basic_json::value_type& config, Mode mode) {
    if (config.empty()) {
        delay_function_.reset();
        delay_function_config_ = {};
        return;
    }

    try {
        const double now = Orchestrator::get().getCurrentTime();
        if (delay_function_) {
            // A stateful function may take the new description in place and keep its state (see DelayFunction::reconfigure)
            nlohmann::json effective = config;
            if ((*delay_function_)->reconfigure(effective, delay_function_config_, now, mode == Mode::Execute)) {
                if (mode == Mode::Execute) delay_function_config_ = std::move(effective);
                return;
            }
        }
        // The registry (core legacy functions, bundled models or plugins) builds the function from its JSON "type"
        ifm::FunctionContext context{streamSeed(1), now};
        auto delay_function = ifm::DelayFunctionRegistry::get().create(config, context);
        if (mode == Mode::Execute) {
            delay_function_ = delay_function;
            delay_function_config_ = config;
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

bool CommunicationElement::clearContingencies() {
    static const nlohmann::json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    bool changed = false;
    // A delay function that takes patterns in place gives up those it carries; the others carry none
    if (delay_function_ && *delay_function_) {
        nlohmann::json effective = clear;
        if ((*delay_function_)->reconfigure(effective, delay_function_config_, Orchestrator::get().getCurrentTime(), true) &&
            effective != delay_function_config_) {
            delay_function_config_ = std::move(effective);
            changed = true;
        }
    }
    if (isPattern(drop_function_config_)) {
        setDropFunction(clear, Mode::Execute);
        changed = true;
    }
    if (endCorruptionContingencies()) changed = true;
    return changed;
}

void CommunicationElement::setDropFunction(const nlohmann::json::basic_json::value_type& config, Mode mode) {
    if (config.empty()) {
        drop_function_.reset();
        drop_function_config_ = {};
        availability_generation_++;
        setAvailable(true);
        return;
    }

    try {
        ifm::FunctionContext context{streamSeed(2), Orchestrator::get().getCurrentTime(), drop_function_ ? *drop_function_ : nullptr};
        auto drop_function = ifm::DropFunctionRegistry::get().create(config, context);
        if (mode == Mode::Execute) {
            drop_function_ = drop_function;
            drop_function_config_ = describeDropFunction(config, drop_function_config_);
            availability_generation_++;
            setAvailable(!drop_function->makesUnavailable());
            armAvailabilityCheck();
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

void CommunicationElement::rescheduleAvailabilityProcess() {
    armAvailabilityCheck();
    armContingencyEnd();
}

void CommunicationElement::armAvailabilityCheck() {
    if (!drop_function_) return;
    double now = Orchestrator::get().getCurrentTime();
    double next = (*drop_function_)->nextAvailabilityTransition(now);
    if (!std::isfinite(next)) return;
    if (next < now) next = now;  // Never schedule in the past: the event loop would move the clock back
    Orchestrator::get().scheduleEvent(next, makeCallback<&CommunicationElement::onAvailabilityCheck>(this, availability_generation_));
}

void CommunicationElement::onAvailabilityCheck(uint64_t generation) {
    // Orchestrator callback (main simulation thread). The generation counter discards the callbacks armed for a
    // drop function that has been replaced since.
    std::lock_guard<std::recursive_mutex> lock(stateMutex());
    if (generation != availability_generation_ || !drop_function_) return;
    double now = Orchestrator::get().getCurrentTime();
    setAvailable((*drop_function_)->availableAt(now));
    armAvailabilityCheck();
}

nlohmann::json CommunicationElement::getElementState() const {
    double now = Orchestrator::get().getCurrentTime();
    nlohmann::json state = {{"available", available_}};
    if (delay_function_) state["delay_function"] = (*delay_function_)->state(now);
    if (drop_function_) state["drop_function"] = (*drop_function_)->state(now);
    // Corruption functions the element is configured with: listed when one of them has a state to show (the
    // functions of the core have none)
    nlohmann::json corruption_states = nlohmann::json::array();
    bool any_state = false;
    for (size_t i = 0; i < configured_corruption_functions_; i++) {
        corruption_states.push_back(corruption_functions_[i]->state(now));
        any_state = any_state || !corruption_states.back().empty();
    }
    if (any_state) state["corruption_functions"] = std::move(corruption_states);
    // Contingencies laid over them (one that is over has been removed): the pattern, then the state of its function
    nlohmann::json contingencies = nlohmann::json::array();
    for (size_t i = configured_corruption_functions_; i < corruption_functions_.size(); i++) {
        nlohmann::json contingency = {{"pattern", corruption_function_configs_[i].value("pattern", std::string())}};
        contingency.update(corruption_functions_[i]->state(now));
        contingencies.push_back(std::move(contingency));
    }
    if (!contingencies.empty()) state["integrity_contingencies"] = std::move(contingencies);
    return state;
}

bool CommunicationElement::corruptionListOpen(double now) {
    // A list is given within one command, at one simulation time: what an earlier one set aside is no longer of use
    if (corruption_list_open_ && now != corruption_list_time_) {
        corruption_list_open_ = false;
        set_aside_corruption_functions_.clear();
        set_aside_corruption_function_configs_.clear();
    }
    return corruption_list_open_;
}

void CommunicationElement::keepConfiguredCorruptionFunctions(double now) {
    if (!corruptionListOpen(now) || set_aside_corruption_functions_.empty()) return;
    configured_corruption_functions_ += set_aside_corruption_functions_.size();
    corruption_functions_.insert(corruption_functions_.begin(), std::make_move_iterator(set_aside_corruption_functions_.begin()),
                                 std::make_move_iterator(set_aside_corruption_functions_.end()));
    corruption_function_configs_.insert(corruption_function_configs_.begin(), std::make_move_iterator(set_aside_corruption_function_configs_.begin()),
                                        std::make_move_iterator(set_aside_corruption_function_configs_.end()));
    set_aside_corruption_functions_.clear();
    set_aside_corruption_function_configs_.clear();
}

bool CommunicationElement::endCorruptionContingencies() {
    if (corruption_functions_.size() == configured_corruption_functions_) return false;
    corruption_functions_.resize(configured_corruption_functions_);
    corruption_function_configs_.resize(configured_corruption_functions_);
    return true;
}

void CommunicationElement::addCorruptionFunction(const nlohmann::json::basic_json::value_type& config, Mode mode) {
    if (config.empty())
        return;
    try {
        const double now = Orchestrator::get().getCurrentTime();
        const bool contingency = isPattern(config);
        // The functions of a list replace the configured ones: the first one of the list takes the first place
        const bool replaces = corruption_list_open_ && now == corruption_list_time_ && !corruption_list_replaces_;
        // The registry (core legacy functions, bundled models or plugins) builds the function from its JSON "type".
        // Each function of the list has its own random stream, by its place among the configured functions; each
        // contingency has its own too, by its rank among those the element has been given.
        ifm::FunctionContext context{contingency ? ifm::splitmix64(ifm::splitmix64(seed_ ^ ifm::fnv1a64("contingency")) + contingencies_applied_)
                                                 : streamSeed(3 + (replaces ? 0 : configured_corruption_functions_)),
                                     now};
        context.validate_only = mode == Mode::Validate;
        auto corruption_function = ifm::CorruptionFunctionRegistry::get().create(config, context);
        if (mode != Mode::Execute) return;
        if (!contingency) {
            if (replaces) {
                // Those of before the list: set aside, or kept so far because the list started with contingencies
                corruption_functions_.erase(corruption_functions_.begin(), corruption_functions_.begin() + configured_corruption_functions_);
                corruption_function_configs_.erase(corruption_function_configs_.begin(), corruption_function_configs_.begin() + configured_corruption_functions_);
                configured_corruption_functions_ = 0;
                set_aside_corruption_functions_.clear();
                set_aside_corruption_function_configs_.clear();
                corruption_list_replaces_ = true;
            }
            corruption_functions_.insert(corruption_functions_.begin() + configured_corruption_functions_, std::move(corruption_function));
            corruption_function_configs_.insert(corruption_function_configs_.begin() + configured_corruption_functions_, config);
            configured_corruption_functions_++;
            return;
        }
        keepConfiguredCorruptionFunctions(now);
        if (config.value("pattern", std::string()) == "clear") {
            endCorruptionContingencies();
            return;
        }
        corruption_functions_.push_back(std::move(corruption_function));
        corruption_function_configs_.emplace_back(config);
        contingencies_applied_++;
        armContingencyEnd();
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

void CommunicationElement::clearCorruptionFunctions(Mode mode) {
    if (mode != Mode::Execute) return;
    // The configured functions are set aside until the entries of the list say what becomes of them; the
    // contingencies stay where they are
    const auto functions_end = corruption_functions_.begin() + configured_corruption_functions_;
    const auto configs_end = corruption_function_configs_.begin() + configured_corruption_functions_;
    set_aside_corruption_functions_.assign(std::make_move_iterator(corruption_functions_.begin()), std::make_move_iterator(functions_end));
    set_aside_corruption_function_configs_.assign(std::make_move_iterator(corruption_function_configs_.begin()), std::make_move_iterator(configs_end));
    corruption_functions_.erase(corruption_functions_.begin(), functions_end);
    corruption_function_configs_.erase(corruption_function_configs_.begin(), configs_end);
    configured_corruption_functions_ = 0;
    corruption_list_open_ = true;
    corruption_list_replaces_ = false;
    corruption_list_time_ = Orchestrator::get().getCurrentTime();
}

void CommunicationElement::armContingencyEnd() {
    contingency_generation_++;
    double next = std::numeric_limits<double>::infinity();
    for (size_t i = configured_corruption_functions_; i < corruption_functions_.size(); i++) next = std::min(next, corruption_functions_[i]->endsAt());
    if (!std::isfinite(next)) return;
    const double now = Orchestrator::get().getCurrentTime();
    if (next < now) next = now;  // Never schedule in the past: the event loop would move the clock back
    Orchestrator::get().scheduleEvent(next, makeCallback<&CommunicationElement::onContingencyEnd>(this, contingency_generation_));
}

void CommunicationElement::onContingencyEnd(uint64_t generation) {
    // Orchestrator callback (main simulation thread). A message handled from now on leaves the element at the current
    // time or later, so a contingency whose window is over would never act again: removing it changes no result.
    std::lock_guard<std::recursive_mutex> lock(stateMutex());
    if (generation != contingency_generation_) return;
    const double now = Orchestrator::get().getCurrentTime();
    size_t kept = configured_corruption_functions_;
    for (size_t i = configured_corruption_functions_; i < corruption_functions_.size(); i++) {
        if (!(corruption_functions_[i]->endsAt() > now)) continue;
        if (kept != i) {
            corruption_functions_[kept] = std::move(corruption_functions_[i]);
            corruption_function_configs_[kept] = std::move(corruption_function_configs_[i]);
        }
        kept++;
    }
    corruption_functions_.resize(kept);
    corruption_function_configs_.resize(kept);
    armContingencyEnd();
}

void CommunicationElement::setAvailable(bool available) {
    if (available_ != available) {
        available_ = available;
        notifyObservers();
    }
}

void CommunicationElement::notifyObservers() {
    for (auto& observer : observers_) {
        observer->onElementAvailabilityChanged();
    }
}

MonitoredPath::MonitoredPath(const std::string& source, const std::string& destination, NetworkGraph& network_graph) :
destination_(destination),
path_(network_graph.getPath(source, destination)),
available_(true) {
    //
}

void MonitoredPath::init(NetworkGraph& network_graph) {
    graaf::vertex_id_t sender;
    graaf::vertex_id_t receiver;

    if (path_.size() < 2) {
        throw std::runtime_error("The source and destination of a MonitoredPath should be different");
    }
    auto it = path_.begin();
    sender = *it;
    it++;
    do {
        receiver = *it;

        auto node = network_graph.getNodePtr(sender);
        elements_.emplace_back(node);
        node->addObserver(shared_from_this());

        auto link = network_graph.getLinkPtr(sender, receiver);
        elements_.emplace_back(link);
        link->addObserver(shared_from_this());

        // Also monitors the reverse path (like a ping test)
        auto reverse_link = network_graph.getLinkPtr(receiver, sender);
        elements_.emplace_back(reverse_link);
        reverse_link->addObserver(shared_from_this());

        sender = *it;
        it++;
    } while (it != path_.end());

    auto node = network_graph.getNodePtr(receiver);
    elements_.emplace_back(node);
    node->addObserver(shared_from_this());

    updateAvailability();
}

void MonitoredPath::updateAvailability() {
    bool all_available = true;
    for (auto element : elements_) {
        if (!element->isAvailable()) {
            all_available = false;
            break;
        }
    }

    if (!available_ && all_available) {  // Send CG when path becomes available (and was unavailable before)
        double now = Orchestrator::get().getCurrentTime();
        ControlSent cg("CG", 0, now, destination_, path_, "CG",
            tase2::Tase2Extension(
                "CG",
                tase2::SignalisationType::CG,
                tase2::CAUSE_SPONTANEOUS,
                tase2::QUALITY_VALIDITY_GOOD,
                false
            ));
        if (Orchestrator::get().isMainThread()) {
            Orchestrator::get().emit(cg);
        } else {
            // emit() is reserved to the main thread. Else, go through the thread-safe event queue.
            Orchestrator::get().emitLater(std::move(cg), now);
        }
    }
    available_ = all_available;
}
