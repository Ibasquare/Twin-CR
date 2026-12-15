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
#include <cmath>
#include <cstdlib>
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
            rescheduleAvailabilityProcess();
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

void CommunicationElement::rescheduleAvailabilityProcess() {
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
    rescheduleAvailabilityProcess();
}

nlohmann::json CommunicationElement::getElementState() const {
    double now = Orchestrator::get().getCurrentTime();
    nlohmann::json state = {{"available", available_}};
    if (delay_function_) state["delay_function"] = (*delay_function_)->state(now);
    if (drop_function_) state["drop_function"] = (*drop_function_)->state(now);
    return state;
}

void CommunicationElement::addCorruptionFunction(const nlohmann::json::basic_json::value_type& config, Mode mode) {
    if (config.empty())
        return;
    try {
        std::string corruption_type = config["type"];
        double corruption_likelihood = get_or_default(config, {"likelihood"}, 1.0);
        size_t seed = streamSeed(3 + corruption_functions_.size());

        switch (stringToCorruptionFunction(corruption_type)) {
            case CorruptionFunctions::NoCorruption:
                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<NoCorruption>(seed, corruption_likelihood));
                break;

            case CorruptionFunctions::RandomNoiseMeasurementCorruption: {
                double noise_min = get_or_throw<double>(config, {"noise_min"});
                double noise_max = get_or_throw<double>(config, {"noise_max"});
                std::pair<double, double> noise_range = {noise_min, noise_max};

                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<RandomNoiseMeasurementCorruption>(seed, corruption_likelihood, noise_range));
                break;
            }
            case CorruptionFunctions::RandomNoiseControlCorruption: {
                double noise_min = get_or_throw<double>(config, {"noise_min"});
                double noise_max = get_or_throw<double>(config, {"noise_max"});
                std::pair<double, double> noise_range = {noise_min, noise_max};

                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<RandomNoiseControlCorruption>(seed, corruption_likelihood, noise_range));
                break;
            }
            case CorruptionFunctions::ZeroOutMeasurementCorruption: {
                double zero_value = get_or_default(config, {"zero_value"}, 0);

                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<ZeroOutMeasurementCorruption>(seed, corruption_likelihood, zero_value));
                break;
            }
            case CorruptionFunctions::ShiftMeasurementCorruption: {
                double shift_value = get_or_default(config, {"shift_value"}, 0);

                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<ShiftMeasurementCorruption>(seed, corruption_likelihood, shift_value));
                break;
            }
            case CorruptionFunctions::InvertControlCorruption: {
                double invert_factor = get_or_default(config, {"invert_factor"}, -1);

                if (mode == Mode::Execute)
                    corruption_functions_.push_back(std::make_shared<InvertControlCorruption>(seed, corruption_likelihood, invert_factor));
                break;
            }
            default:
                throw;
        }
    } catch (const nlohmann::detail::type_error& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }

    if (mode == Mode::Execute) {
        corruption_function_configs_.emplace_back(config);
    }
}

void CommunicationElement::clearCorruptionFunctions(Mode mode) {
    if (mode == Mode::Execute) {
        corruption_functions_.clear();
        corruption_function_configs_.clear();
    }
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
