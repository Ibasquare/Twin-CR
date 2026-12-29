/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "DSLEvent.h"
#include "../utils/Mode.h"
#include "DSLEngine.h"
#include "NetworkFunctionText.h"
#include "Orchestrator.h"

#include <fmt/core.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

DSLStatus aggregateChildStatus(const std::vector<DSLStatus>& children) {
    bool any_progress = false;
    bool all_completed = true;
    bool all_interrupted = true;

    for (auto s : children) {
        switch (s) {
            case DSLStatus::Completed:   any_progress = true; all_interrupted = false; break;
            case DSLStatus::Ongoing:     any_progress = true; all_completed = false; all_interrupted = false; break;
            case DSLStatus::Interrupted: any_progress = true; all_completed = false; break;
            case DSLStatus::Ready:       all_completed = false; all_interrupted = false; break;
        }
    }
    if (all_completed) return DSLStatus::Completed;  // Including a call with no children at all
    if (all_interrupted) return DSLStatus::Interrupted;
    if (any_progress) return DSLStatus::Ongoing;
    return DSLStatus::Ready;
}

void assertUntimedPayload(const nlohmann::json& payload) {
    if (payload.contains("t_start") || payload.contains("t_start_from_now")) {
        throw std::logic_error("DSL payloads must not carry a scheduling time: " + payload.dump());
    }
}

namespace {

bool isNetworkCommand(const nlohmann::json& payload) {
    const std::string command = payload.value("command", std::string());
    return command == "change_network_characteristics" || command == "clear_network_contingencies";
}

/**
 * A statement on the communication network was checked when it was loaded, against the network of that moment. What
 * it acts on can have changed since (a link that has lost its queue refuses a delay pattern), so the model checks it
 * again when it comes due, the whole of it before any of it is applied: a statement on several elements is applied
 * to all of them or to none. Returns what the model answers when it refuses.
 * The corruption functions are left out of this check, as they are when the orchestrator applies a command sent for
 * a later time: their check asks more than their application. A window that is over is refused when a statement is
 * loaded, and put in place, inactive, when the statement comes due.
 */
std::optional<std::string> refusalOfNetworkCommands(ScenarioHandlerInterface& scenario_handler, const std::vector<nlohmann::json>& payloads) {
    for (auto& payload : payloads) {
        if (!isNetworkCommand(payload)) continue;
        try {
            nlohmann::json checked = payload;
            checked.erase("corruption_functions");
            const nlohmann::json reply = scenario_handler.applyScenario(checked, Mode::Validate);
            const std::string status = reply.is_object() ? reply.value("status", std::string("OK")) : std::string("OK");
            if (status != "OK") return status;
        } catch (const std::exception& e) {
            return e.what();
        }
    }
    return std::nullopt;
}

/**
 * Applies the commands of an event that has come due. Returns why they could not be applied, or nothing when they
 * all are. Nothing that a statement asks for ends the simulation: what cannot be done in the state the simulation is
 * in is told to the user, who reads it on the event.
 */
std::optional<std::string> applyOrExplain(ScenarioHandlerInterface& scenario_handler, const std::vector<nlohmann::json>& payloads) {
    if (auto refusal = refusalOfNetworkCommands(scenario_handler, payloads)) return refusal;
    size_t applied = 0;
    try {
        for (auto& payload : payloads) {
            scenario_handler.applyScenario(payload, Mode::Execute);
            applied++;
        }
    } catch (const std::exception& e) {
        // A failure that no check could tell beforehand. The commands before it are applied and stay so.
        if (applied == 0) return std::string(e.what());
        return fmt::format("{} (applied before it: {} of the {} commands of the statement)", e.what(), applied, payloads.size());
    }
    return std::nullopt;
}

bool holdStaggeredChange(const std::vector<nlohmann::json>& payloads) {
    for (auto& payload : payloads) {
        if (payload.value("command", std::string()) == "change_network_characteristics" && payload.contains("stagger")) return true;
    }
    return false;
}

/** Whether the command gives its elements these functions, and no other. */
bool givesFunctions(const nlohmann::json& payload, const nlohmann::json& functions) {
    for (const char* key : {"delay_function", "drop_function", "corruption_functions", "backup"}) {
        if (payload.contains(key) != functions.contains(key)) return false;
        if (payload.contains(key) && payload.at(key) != functions.at(key)) return false;
    }
    return true;
}

/**
 * Whether one of the commands is the change of the network that passed the element over: it has the stagger and the
 * functions of that change, and names the element.
 */
bool holdStaggeredChangeOf(const std::vector<nlohmann::json>& payloads, const PassedOverElement& passed) {
    for (auto& payload : payloads) {
        if (payload.value("command", std::string()) != "change_network_characteristics" || !payload.contains("stagger")) continue;
        if (!payload.at("stagger").is_number() || payload.at("stagger").get<double>() != passed.stagger) continue;
        if (!givesFunctions(payload, passed.functions)) continue;
        if (passed.is_link) {
            if (!payload.contains("links")) continue;
            for (auto& link : payload.at("links")) {
                if (link.value("from", std::string()) == passed.name && link.value("to", std::string()) == passed.destination) return true;
            }
        } else if (payload.contains("nodes")) {
            for (auto& node : payload.at("nodes")) {
                if (node.is_string() && node.get<std::string>() == passed.name) return true;
            }
        }
    }
    return false;
}

}  // namespace

bool ActionEvent::sentStaggeredChangeOf(const PassedOverElement& passed) const {
    return std::ranges::find(staggered_sent_at_, passed.started_at) != staggered_sent_at_.end() && holdStaggeredChangeOf(payloads_, passed);
}

bool ConditionalEvent::sentStaggeredChangeOf(const PassedOverElement& passed) const {
    return std::ranges::find(staggered_sent_at_, passed.started_at) != staggered_sent_at_.end() && holdStaggeredChangeOf(action_payloads_, passed);
}

void ConditionalEvent::callNotExpanded(const std::string& reason) {
    refusal_ = reason;
    if (kind_ != TriggerKind::WhenRearming) status_ = DSLStatus::Interrupted;
}

void ActionEvent::execute(ScenarioHandlerInterface& scenario_handler) {
    if (status_ == DSLStatus::Interrupted) return;
    if (auto refusal = applyOrExplain(scenario_handler, payloads_)) {
        // The event ends as interrupted, so that what waits for its tag does not start, and the simulation goes on
        spdlog::error("DSL event {} is not applied when it comes due: {} (statement: {})", id_, *refusal, dsl_text_);
        refusal_ = std::move(*refusal);
        status_ = DSLStatus::Interrupted;
        return;
    }
    // A staggered change starts at this instant: the handler names it by that instant if it passes an element over
    if (holdStaggeredChange(payloads_)) staggered_sent_at_.push_back(Orchestrator::get().getCurrentTime());
    status_ = DSLStatus::Completed;
}

std::string ActionEvent::describe() const {
    std::string line = fmt::format("at {} seconds, {}", execution_time_, dsl_text_);
    if (tag_) line += fmt::format(" tagged \"{}\"", *tag_);
    line += ";";
    return line;
}

std::unordered_set<std::string> RampEvent::startOutputIds() const {
    std::unordered_set<std::string> ids;
    for (auto& target : targets_) {
        if (!target.start_output_id.empty()) {
            ids.insert(target.start_output_id);
        }
    }
    return ids;
}

bool RampEvent::isTargeting(const std::string& iidm_id, const std::string& attribute) const {
    for (auto& t : targets_) {
        if (t.target.id == iidm_id && t.attribute == attribute) {
            return true;
        }
    }
    return false;
}

void RampEvent::applyTick(ScenarioHandlerInterface& scenario_handler, DSLEngine& engine, double now) {
    if (status_ == DSLStatus::Interrupted || status_ == DSLStatus::Completed) return;
    if (now < parameters_.interval_start) return;

    status_ = DSLStatus::Ongoing;

    double t = std::min(now, parameters_.interval_end);
    double duration = parameters_.interval_end - parameters_.interval_start;
    double fraction = duration > 0 ? (t - parameters_.interval_start) / duration : 1.0;

    size_t stepped = 0;  // elements that got the step of this tick
    std::vector<RampTarget*> started;  // elements that read their starting value at this tick
    try {
    switch (parameters_.kind) {
        case RampKind::Multiplier:
            // Dynawo's multiplier is scaled multiplicatively (UpdatableDiscrete/Continuous::scaleMultiplierBy),
            // so per-tick factors must compose multiplicatively too
            for (auto& target : targets_) {
                double target_ratio = 1.0 + (target.total_percent * fraction) / 100.0;
                double tick_factor = target_ratio / target.applied_ratio;
                if (tick_factor != 1.0) {
                    nlohmann::json payload = engine.iidmMapping().buildScaleMultiplierCommand(
                        target.target, target.attribute, tick_factor - 1.0);
                    scenario_handler.applyScenario(payload, Mode::Execute);
                    target.applied_ratio = target_ratio;
                    stepped++;
                }
            }
            break;
        case RampKind::Value:
            for (auto& target : targets_) {
                if (!target.start_resolved) {
                    // The subscription was only set up when the statement was committed, so the first measurement can land a period later.
                    // Skip the tick rather than ramp from nothing; the fraction keeps running off the interval, so the ramp catches up once a value arrives.
                    auto current = engine.currentValue(target.start_output_id);
                    if (current) {
                        target.from_value = *current;
                        target.start_resolved = true;
                        started.push_back(&target);
                    } else if (t < parameters_.interval_end) {
                        continue;
                    } else {
                        // The interval is over and nothing ever arrived
                        // This should never occur except for very short ramps, so only apply the final value
                        spdlog::warn("Ramp {} never read {}, so {} goes straight to its final value {}", id_, target.start_output_id, target.target.id, target.to_value);
                        target.from_value = target.to_value;
                        target.start_resolved = true;
                        started.push_back(&target);
                    }
                }
                double value = target.from_value + fraction * (target.to_value - target.from_value);
                nlohmann::json payload = engine.iidmMapping().buildSetCommand(target.target, target.attribute, value);
                scenario_handler.applyScenario(payload, Mode::Execute);
                stepped++;
            }
            break;
    }
    } catch (const std::exception& e) {
        // As for an action that comes due: a step that cannot be applied stops the ramp where it is, with the reason,
        // and the simulation goes on. An element that started at this very step has no whole step behind it.
        for (auto* target : started) target->start_resolved = false;
        refusal_ = stepped == 0 ? fmt::format("{} (the ramp stops at {} s)", e.what(), now)
                                : fmt::format("{} (the ramp stops at {} s; that last step reached {} of its {} elements)", e.what(), now, stepped, targets_.size());
        spdlog::error("DSL ramp {} cannot go on: {} (statement: {})", id_, refusal_, dsl_text_);
        status_ = DSLStatus::Interrupted;
        return;
    }

    if (t >= parameters_.interval_end) {
        status_ = DSLStatus::Completed;
    }
}

std::string RampEvent::describe() const {
    std::string line = fmt::format("at [{} seconds, {} seconds] with law {}, {}",
                                    parameters_.interval_start, parameters_.interval_end, rampLawToString(parameters_.law), dsl_text_);
    if (tag_) line += fmt::format(" tagged \"{}\"", *tag_);
    line += ";";
    return line;
}

std::string RampEvent::partialActionText(const RampTarget& target, double fraction) const {
    // The text of the action ends with its target value ('... to 240') or its percentage ('... by 20%')
    if (parameters_.kind == RampKind::Multiplier) {
        return fmt::format("{} by {}%", dsl_text_.substr(0, dsl_text_.rfind(" by ")),
                           network_function_text::number(std::fabs(target.total_percent) * fraction));
    }
    const double reached = target.from_value + fraction * (target.to_value - target.from_value);
    return fmt::format("{} to {}", dsl_text_.substr(0, dsl_text_.rfind(" to ")), network_function_text::number(reached));
}

std::string RampEvent::describeInterval(double end_time) const {
    double actual_end = std::min(end_time, parameters_.interval_end);
    double duration = parameters_.interval_end - parameters_.interval_start;
    double fraction = duration > 0 ? (actual_end - parameters_.interval_start) / duration : 1.0;

    const std::string interval = fmt::format("at [{} seconds, {} seconds] with law {}, ",
                                             parameters_.interval_start, actual_end, rampLawToString(parameters_.law));
    std::string line;
    if (targets_.empty() && actual_end < parameters_.interval_end) {
        return "// nothing applied: " + describe();  // a cluster that matches no element
    }
    if (actual_end >= parameters_.interval_end) {
        line = interval + dsl_text_;
        if (tag_) line += fmt::format(" tagged \"{}\"", *tag_);
        line += ";";
    } else {
        // A ramp that did not reach its end: its target is what it had reached. It has no tag, since what waits for
        // the tag of a ramp that was not completed does not start.
        const bool each_from_its_own_value = parameters_.kind == RampKind::Value
            && std::ranges::any_of(targets_, [](const RampTarget& target) { return !target.start_output_id.empty(); });
        if (!each_from_its_own_value) {
            line = interval + partialActionText(targets_.front(), fraction) + ";";
        } else {
            // Without a 'from', each element has reached a value of its own: one statement for each
            // What stands before the elements: 'set load ', or 'set "<lib>" ' for dynamic models
            size_t elements_at = dsl_text_.find("\"" + targets_.front().target.id + "\"");
            if (elements_at > 0 && dsl_text_[elements_at - 1] == '[') elements_at--;
            const std::string kind = dsl_text_.substr(0, elements_at);
            const std::string attribute = dsl_text_.substr(dsl_text_.rfind(" input "));
            for (auto& target : targets_) {
                if (!target.start_resolved) continue;  // it has applied nothing
                const double reached = target.from_value + fraction * (target.to_value - target.from_value);
                if (!line.empty()) line += "\n";
                line += fmt::format("{}{}\"{}\"{} to {};", interval, kind, target.target.id,
                                    attribute.substr(0, attribute.rfind(" to ")), network_function_text::number(reached));
            }
            if (line.empty()) return "// nothing applied: " + describe();  // no element has read its starting value
        }
    }

    line += fmt::format(" // reached at t={}:", actual_end);
    switch (parameters_.kind) {
        case RampKind::Multiplier:
            for (auto& target : targets_) {
                line += fmt::format(" {}={:+.2f}%", target.target.id, target.total_percent * fraction);
            }
            break;
        case RampKind::Value:
            for (auto& target : targets_) {
                if (!target.start_resolved) continue;  // it has applied nothing
                double reached = target.from_value + fraction * (target.to_value - target.from_value);
                double percent = target.from_value != 0.0 ? (reached - target.from_value) / target.from_value * 100.0 : 0.0;
                line += fmt::format(" {}={:.6g} ({:+.2f}%)", target.target.id, reached, percent);
            }
            break;
    }
    return line;
}

bool ConditionalEvent::evaluate(ScenarioHandlerInterface& scenario_handler, bool condition_is_true) {
    refused_at_last_evaluation_ = false;
    if (status_ == DSLStatus::Interrupted || status_ == DSLStatus::Completed) return false;

    switch (rearm_state_) {
        case RearmState::Armed:
            if (condition_is_true) {
                if (auto refusal = applyOrExplain(scenario_handler, action_payloads_)) {
                    // As for an action that comes due: what the action acts on has changed since the statement was checked
                    spdlog::error("DSL trigger {} fired but its action is not applied: {} (statement: {})", id_, *refusal, dsl_text_);
                    refusal_ = std::move(*refusal);
                    refused_at_last_evaluation_ = true;
                    if (kind_ == TriggerKind::WhenRearming) {
                        // This firing is lost and no other: the trigger arms again when its condition falls back
                        rearm_state_ = RearmState::Disarmed;
                    } else {
                        status_ = DSLStatus::Interrupted;
                    }
                    return false;
                }
                refusal_.clear();
                if (holdStaggeredChange(action_payloads_)) staggered_sent_at_.push_back(Orchestrator::get().getCurrentTime());
                activation_count_++;
                rearm_state_ = RearmState::Disarmed;
                if (kind_ == TriggerKind::WhenRearming) {
                    status_ = DSLStatus::Ongoing;
                } else {
                    status_ = DSLStatus::Completed;
                }
                return true;
            }
            break;
        case RearmState::Disarmed:
            if (kind_ == TriggerKind::WhenRearming && !condition_is_true) {
                rearm_state_ = RearmState::Armed;
            }
            break;
    }
    return false;
}

std::string ConditionalEvent::describe() const {
    std::string line = dsl_text_;
    if (tag_) line += fmt::format(" tagged \"{}\"", *tag_);
    line += ";";
    return line;
}

void FunctionCallEvent::refreshStatus(const std::unordered_map<unsigned long, std::shared_ptr<DSLEvent>>& registry) {
    if (status_ == DSLStatus::Interrupted) return;
    std::vector<DSLStatus> child_statuses;
    child_statuses.reserve(child_event_ids_.size());
    for (auto& id : child_event_ids_) {
        if (registry.contains(id)) {
            child_statuses.push_back(registry.at(id)->getStatus());
        } else {
            // Child deleted from the registry because it has been interrupted
            child_statuses.push_back(DSLStatus::Interrupted);
        }
    }
    status_ = aggregateChildStatus(child_statuses);
}

bool FunctionCallEvent::replaceChildId(unsigned long old_id, unsigned long new_id) {
    auto it = std::find(child_event_ids_.begin(), child_event_ids_.end(), old_id);
    if (it == child_event_ids_.end()) return false;
    *it = new_id;
    return true;
}

void FunctionCallEvent::interrupt() {
    if (status_ == DSLStatus::Ready || status_ == DSLStatus::Ongoing) {
        status_ = DSLStatus::Interrupted;
    }
}

std::vector<unsigned long> FunctionCallEvent::interruptCascading(const std::unordered_map<unsigned long, std::shared_ptr<DSLEvent>>& registry) {
    std::vector<unsigned long> interrupted;
    for (auto& id : child_event_ids_) {
        if (!registry.contains(id)) continue;
        auto& child = registry.at(id);
        if (child->getStatus() == DSLStatus::Ready || child->getStatus() == DSLStatus::Ongoing) {
            if (auto nested = std::dynamic_pointer_cast<FunctionCallEvent>(child)) {
                auto nested_ids = nested->interruptCascading(registry);
                interrupted.insert(interrupted.end(), nested_ids.begin(), nested_ids.end());
            }
            child->interrupt();
            interrupted.push_back(id);
        }
    }
    interrupt();
    interrupted.push_back(getId());
    return interrupted;
}
