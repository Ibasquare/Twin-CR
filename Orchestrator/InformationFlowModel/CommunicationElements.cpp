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
#include <sstream>
#include <type_traits>
#include <memory>

using ifm::describeDropFunction;
using ifm::isPattern;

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
        // No function: the element loses the one it has, when the description is put in place
        if (mode == Mode::Execute) {
            letGo();
            delay_function_.reset();
            delay_function_config_ = {};
            afterDelayChange();
        }
        return;
    }

    try {
        const double now = Orchestrator::get().getCurrentTime();
        if (delay_function_) {
            // A stateful function may take the new description in place and keep its state (see DelayFunction::reconfigure)
            nlohmann::json effective = config;
            if ((*delay_function_)->reconfigure(effective, delay_function_config_, now, mode == Mode::Execute)) {
                if (mode == Mode::Execute) {
                    delay_function_config_ = std::move(effective);
                    afterDelayChange();  // what it holds may wait for another end now
                }
                return;
            }
        }
        // The registry (core legacy functions, bundled models or plugins) builds the function from its JSON "type"
        ifm::FunctionContext context{streamSeed(1), now};
        auto delay_function = ifm::DelayFunctionRegistry::get().create(config, context);
        if (mode == Mode::Execute) {
            letGo();
            if (graph_) delay_function->setHolding(true);
            delay_function_ = delay_function;
            delay_function_config_ = config;
            afterDelayChange();
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

bool CommunicationElement::clearContingencies() {
    static const nlohmann::json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    // The integrity contingencies first: the end of a failure, below, makes the element available again, and the
    // states that are sent again at that moment must cross none of the contingencies that this clear ends
    bool changed = endCorruptionContingencies();
    // A delay function that takes patterns in place gives up those it carries; the others carry none
    if (delay_function_ && *delay_function_) {
        nlohmann::json effective = clear;
        if ((*delay_function_)->reconfigure(effective, delay_function_config_, Orchestrator::get().getCurrentTime(), true)) {
            if (effective != delay_function_config_) {
                delay_function_config_ = std::move(effective);
                changed = true;
            }
            afterDelayChange();  // a stall ends here
        }
    }
    if (isPattern(drop_function_config_)) {
        setDropFunction(clear, Mode::Execute);
        changed = true;
    }
    // The patterns carried by the backup
    if (backup_ && backup_->clearContingencies(backupSeed(2), Orchestrator::get().getCurrentTime())) {
        changed = true;
        updateBackup();
    }
    return changed;
}

void CommunicationElement::setDropFunction(const nlohmann::json::basic_json::value_type& config, Mode mode) {
    if (config.empty()) {
        // No function: the element loses the one it has, when the description is put in place
        if (mode == Mode::Execute) {
            drop_function_.reset();
            drop_function_config_ = {};
            availability_generation_++;
            setPrimaryAvailable(true);
        }
        return;
    }

    try {
        ifm::FunctionContext context{streamSeed(2), Orchestrator::get().getCurrentTime(), drop_function_ ? *drop_function_ : nullptr};
        auto drop_function = ifm::DropFunctionRegistry::get().create(config, context);
        if (mode == Mode::Execute) {
            nlohmann::json description = describeDropFunction(config, drop_function_config_);
            if (description.empty()) {
                // The "clear" pattern on an element with no drop function under its patterns: it has none again,
                // rather than a function that loses nothing and draws for every message
                setDropFunction(nlohmann::json(), mode);
                return;
            }
            drop_function_ = drop_function;
            drop_function_config_ = std::move(description);
            availability_generation_++;
            // The availability at the clock: makesUnavailable() may give a state that messages ahead of the clock have
            // drawn already. A function whose availability will not change (no transition to come) is read as it is;
            // the others on a copy. With a backup, this availability also decides the carrying interval.
            const double now = Orchestrator::get().getCurrentTime();
            const bool read_on_a_copy = backup_ || std::isfinite(drop_function->nextAvailabilityTransition(now));
            setPrimaryAvailable(read_on_a_copy ? ifm::availableAtOnACopy(drop_function, now) : !drop_function->makesUnavailable());
            armAvailabilityCheck();
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

void CommunicationElement::rescheduleAvailabilityProcess() {
    armAvailabilityCheck();
    armBackupCheck();
    armContingencyEnd();
    injectionsChanged();
    if (holding_) holding_->release_at = std::numeric_limits<double>::infinity();
    afterDelayChange();
}

bool CommunicationElement::keepIfHeld(const MeasurementReceived& info) {
    if (!(*delay_function_)->wasHeld()) return 1;  // lost
    Holding& h = holding();
    h.held.emplace_back(info, false, message_mark::current()).hop = positionIn(info.path);  // with the mark of the message
    if ((*delay_function_)->nextRelease() < h.release_at) armRelease((*delay_function_)->nextRelease());
    if (message_mark::current() & message_mark::kForged) {
        // An injected message: not lost, its path goes on later; it keeps the identity of its contingency
        h.held.back().injection = graph_->injectionInProgress();
        message_mark::current() |= message_mark::kHeld;
    }
    return 1;
}

bool CommunicationElement::keepIfHeld(const ControlReceived& info) {
    if (!(*delay_function_)->wasHeld()) return 1;  // lost
    Holding& h = holding();
    h.held.emplace_back(info, true, message_mark::current()).hop = positionIn(info.path);  // with the mark of the message
    if ((*delay_function_)->nextRelease() < h.release_at) armRelease((*delay_function_)->nextRelease());
    if (message_mark::current() & message_mark::kForged) {
        // An injected message: not lost, its path goes on later; it keeps the identity of its contingency
        h.held.back().injection = graph_->injectionInProgress();
        message_mark::current() |= message_mark::kHeld;
    }
    return 1;
}

template <class T>
static inline bool corruptWith(const std::vector<std::shared_ptr<CorruptionFunction>>& functions, T& info) {
    for (auto& corruption_function : functions) {
        corruption_function->apply(info);
        if (message_mark::current() & message_mark::kLost) [[unlikely]] return 1;
    }
    return 0;
}

bool CommunicationElement::corrupt(MeasurementReceived& info) {
    if (corruptWith(corruption_functions_, info)) [[unlikely]] return lostHere(info);
    return 0;
}

bool CommunicationElement::corrupt(ControlReceived& info) {
    if (corruptWith(corruption_functions_, info)) [[unlikely]] return lostHere(info);
    return 0;
}

bool CommunicationElement::lostHere(const InformationReceived& info) {
    // A non-credible message, or one lost in a reset, goes to the integrity record of the graph
    const uint8_t mark = message_mark::current();
    if (graph_ && (mark & (message_mark::kNonCredible | message_mark::kForged | message_mark::kLostInReset))) graph_->recordLost(info, mark, vertex_from_, vertex_to_, link_);
    return 1;
}

uint32_t CommunicationElement::positionIn(const std::vector<graaf::vertex_id_t>& path) const {
    for (size_t i = 0; i < path.size(); i++) {
        if (path[i] != vertex_from_) continue;
        // A vertex repeated in a row is one element of the walk (NetworkGraph::propagate()), which goes on after the
        // last of them: a node is at the last, a link starts from it
        while (i + 1 < path.size() && path[i + 1] == vertex_from_) i++;
        if (!link_ || (i + 1 < path.size() && path[i + 1] == vertex_to_)) return static_cast<uint32_t>(i);
    }
    return static_cast<uint32_t>(path.size());  // not on the path: NetworkGraph::carryOn says so
}

void CommunicationElement::afterDelayChange() {
    may_hold_ = delay_function_ && (*delay_function_)->mayHold();
    // The release runs on the simulation thread, from the event loop, whatever the thread of the command
    if (holding_ && (!holding_->held.empty() || !holding_->leaving.empty())) armRelease(Orchestrator::get().getCurrentTime());
}

void CommunicationElement::letGo() {
    // A message held may not have reached the element yet (time_received is then its arrival): it leaves then
    if (!holding_) return;
    const double now = Orchestrator::get().getCurrentTime();
    for (auto& message : holding_->held) {
        message.time_received = std::max(now, message.time_received);
        holding_->leaving.push_back(std::move(message));
    }
    std::vector<HeldMessage>().swap(holding_->held);
}

void CommunicationElement::armRelease(double at) {
    Holding& h = holding();
    h.release_generation++;
    h.release_at = at;
    const double now = Orchestrator::get().getCurrentTime();
    Orchestrator::get().scheduleEvent(std::max(at, now), makeCallback<&CommunicationElement::onRelease>(this, h.release_generation));
}

namespace {

// Working vectors of the releases, which run one at a time on the simulation thread: kept from one release to the
// next while they are small, given back after a large one
struct ReleaseScratch {
    std::vector<DelayFunction::Released> released;
    std::vector<HeldMessage> leaving;
    std::vector<std::pair<double, uint32_t>> order;  // time, index in 'leaving'
    std::vector<char> gone;

    void giveBackIfLarge() {
        constexpr size_t kKept = 4096;
        if (released.capacity() > kKept) std::vector<DelayFunction::Released>().swap(released);
        if (leaving.capacity() > kKept) std::vector<HeldMessage>().swap(leaving);
        if (order.capacity() > kKept) std::vector<std::pair<double, uint32_t>>().swap(order);
        if (gone.capacity() > kKept) std::vector<char>().swap(gone);
    }
};

ReleaseScratch& releaseScratch() {
    static thread_local ReleaseScratch scratch;
    return scratch;
}

}  // namespace

void CommunicationElement::onRelease(uint64_t generation) {
    // Orchestrator callback (main simulation thread). The generation counter discards a callback armed before a
    // change of the delay function or an earlier release.
    std::lock_guard<std::recursive_mutex> lock(stateMutex());
    if (!holding_ || generation != holding_->release_generation) return;
    Holding& h = *holding_;  // kept while the element lives
    h.release_at = std::numeric_limits<double>::infinity();
    const double now = Orchestrator::get().getCurrentTime();
    ReleaseScratch& scratch = releaseScratch();
    // What leaves is moved out of the element first: on its way it may reach this element again and be held there
    std::vector<HeldMessage>& leaving = scratch.leaving;
    leaving.clear();
    for (auto& message : h.leaving) leaving.push_back(std::move(message));
    std::vector<HeldMessage>().swap(h.leaving);
    if (delay_function_ && !h.held.empty()) {
        scratch.released.clear();
        (*delay_function_)->release(now, scratch.released);
        scratch.gone.assign(h.held.size(), 0);
        for (const auto& r : scratch.released) {
            scratch.gone[r.index] = 1;
            if (r.lost) {  // lost by the delay function, which counts it
                if (h.held[r.index].mark & message_mark::kForged) graph_->injectedHeldLost(h.held[r.index]);
                continue;
            }
            h.held[r.index].time_received = r.time_received;
            leaving.push_back(std::move(h.held[r.index]));
        }
        size_t kept = 0;
        for (size_t i = 0; i < h.held.size(); i++) {
            if (scratch.gone[i]) continue;
            if (kept != i) h.held[kept] = std::move(h.held[i]);
            kept++;
        }
        if (kept == 0) std::vector<HeldMessage>().swap(h.held);  // nothing is held any more: the memory goes back
        else h.held.resize(kept);
    }
    may_hold_ = delay_function_ && (*delay_function_)->mayHold();
    if (!h.held.empty()) armRelease((*delay_function_)->nextRelease());
    // In order of time, the messages themselves staying where they are
    auto& order = scratch.order;
    order.clear();
    for (size_t i = 0; i < leaving.size(); i++) order.emplace_back(leaving[i].time_received, static_cast<uint32_t>(i));
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [time, i] : order) carryOn(leaving[i]);
    leaving.clear();
    scratch.giveBackIfLarge();
}

void CommunicationElement::carryOn(HeldMessage& m) {
    // As genericApply() and the node would have done if the delay function had given the time at once, the corruption
    // functions read at the time the message leaves the element; then the rest of its path (NetworkGraph::carryOn).
    // The strings and the path are moved, not copied. The message is the message in progress again, with its mark, until
    // its path ends; the mark in progress before is given back then, whatever happens on the way.
    const message_mark::PathScope path(m.mark);
    const auto fill = [&m](InformationReceived& info) {
        info.id = std::move(m.id);
        info.destination = std::move(m.destination);
        info.path = std::move(m.path);
        info.topic = std::move(m.topic);
        info.tase2_data = std::move(m.tase2_data);
    };
    static const std::string none;
    // A message injected at a node goes on its own walk (NetworkGraph::carryOnInjected)
    if (m.mark & message_mark::kForged) [[unlikely]] return m.control ? carryOnInjected<ControlReceived>(m) : carryOnInjected<MeasurementReceived>(m);
    if (m.control) {
        ControlReceived info(ControlSent(none, m.value, m.time_sent, none, {}, none, std::nullopt), m.time_received);
        fill(info);
        if (applyCorruptionFunctions(info)) return;  // lost at the element: it goes no further
        afterRelease(info);
        graph_->carryOn(info, m.hop, link_);
    } else {
        MeasurementReceived info(MeasurementSent(none, m.value, m.time_sent, none, {}, none, std::nullopt), m.time_received);
        fill(info);
        if (applyCorruptionFunctions(info)) return;  // lost at the element: it goes no further
        afterRelease(info);
        graph_->carryOn(info, m.hop, link_);
    }
}

template <class T>
void CommunicationElement::carryOnInjected(HeldMessage& m) {
    // As carryOn(), inside the scope of its path; a filler message is never published
    static const std::string none;
    using Sent = std::conditional_t<std::is_same_v<T, ControlReceived>, ControlSent, MeasurementSent>;
    T info(Sent(none, m.value, m.time_sent, none, {}, none, std::nullopt), m.time_received);
    info.id = std::move(m.id);
    info.destination = std::move(m.destination);
    info.path = std::move(m.path);
    info.topic = std::move(m.topic);
    info.tase2_data = std::move(m.tase2_data);
    if (applyCorruptionFunctions(info)) return graph_->injectedHeldEnded(info, m.injection);  // lost at the element
    if (!(message_mark::current() & message_mark::kFiller)) afterRelease(info);
    graph_->carryOnInjected(info, m.hop, link_, m.injection);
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
    setPrimaryAvailable((*drop_function_)->availableAt(now));
    armAvailabilityCheck();
}

void CommunicationElement::setBackup(const nlohmann::json& block, Mode mode) {
    if (block.is_null()) {
        // Removed: traffic is on the primary from now on
        if (mode == Mode::Execute && backup_) {
            const bool primary_up = backup_->primaryUp();
            backup_.reset();
            backup_generation_++;
            setAvailable(primary_up);
        }
        return;
    }
    BackupPath::checkBlock(block, !backup_);
    const double now = Orchestrator::get().getCurrentTime();
    if (mode != Mode::Execute) {
        // The functions are checked against those the backup has (a queue pattern needs its queue)
        BackupPath none;
        BackupPath& target = backup_ ? *backup_ : none;
        if (block.contains("delay_function")) target.setDelayFunction(block.at("delay_function"), backupSeed(1), now, mode);
        if (block.contains("drop_function")) target.setDropFunction(block.at("drop_function"), backupSeed(2), now, mode);
        return;
    }
    if (!backup_) {
        // An outage in progress counts from now
        backup_ = std::make_unique<BackupPath>();
        backup_->primaryIs(drop_function_ ? ifm::availableAtOnACopy(*drop_function_, now) : true, now);
    }
    if (block.contains("switchover")) backup_->setSwitchover(block.at("switchover").get<double>());
    if (block.contains("delay_function")) backup_->setDelayFunction(block.at("delay_function"), backupSeed(1), now, mode);
    if (block.contains("drop_function")) backup_->setDropFunction(block.at("drop_function"), backupSeed(2), now, mode);
    updateBackup();
}

void CommunicationElement::setPrimaryAvailable(bool up) {
    if (!backup_) {
        setAvailable(up);
        return;
    }
    backup_->primaryIs(up, Orchestrator::get().getCurrentTime());
    updateBackup();
}

void CommunicationElement::updateBackup() {
    const double now = Orchestrator::get().getCurrentTime();
    // The interval first: the availability may send a general interrogation, which crosses the element at once
    backup_->plan(drop_function_ ? *drop_function_ : nullptr, now);
    // The availability of the backup is read again: a change of it due at this instant may be behind this call in the
    // event queue, and its callback is armed again below for the next one
    backup_->checkBackup(now);
    armBackupCheck();
    setAvailable(backup_->elementAvailable(now));
}

void CommunicationElement::armBackupCheck() {
    backup_generation_++;
    if (!backup_) return;
    const double now = Orchestrator::get().getCurrentTime();
    double next = backup_->nextCheck(now);
    if (!std::isfinite(next)) return;
    if (next < now) next = now;  // Never schedule in the past: the event loop would move the clock back
    Orchestrator::get().scheduleEvent(next, makeCallback<&CommunicationElement::onBackupCheck>(this, backup_generation_));
}

void CommunicationElement::onBackupCheck(uint64_t generation) {
    // Orchestrator callback (main simulation thread): the end of a switchover, or a change of the backup's drop function
    std::lock_guard<std::recursive_mutex> lock(stateMutex());
    if (generation != backup_generation_ || !backup_) return;
    const double now = Orchestrator::get().getCurrentTime();
    backup_->checkBackup(now);
    armBackupCheck();
    setAvailable(backup_->elementAvailable(now));
}

bool CommunicationElement::applyThroughBackup(MeasurementReceived& info) {
    if (backup_->apply(info, false)) return 1;
    return applyCorruptionFunctions(info);
}

bool CommunicationElement::applyThroughBackup(ControlReceived& info) {
    if (backup_->apply(info, true)) return 1;
    return applyCorruptionFunctions(info);
}

nlohmann::json CommunicationElement::getElementState() const {
    double now = Orchestrator::get().getCurrentTime();
    nlohmann::json state = {{"available", available_}};
    if (delay_function_) state["delay_function"] = (*delay_function_)->state(now);
    if (drop_function_) state["drop_function"] = (*drop_function_)->state(now);
    if (heldMessages() > 0) state["held_messages"] = heldMessages();
    if (backup_) state["backup"] = backup_->state(now);
    // Corruption functions the element is configured with: listed when one of them has a state to show (the
    // functions of the core have none)
    nlohmann::json corruption_states = nlohmann::json::array();
    bool any_state = false;
    for (size_t i = 0; i < configured_corruption_functions_; i++) {
        corruption_states.push_back(corruption_functions_[i]->state(now));
        any_state = any_state || !corruption_states.back().empty();
    }
    if (any_state) {
        // A function that names an element by its vertex ("neighbour" of the resets of an integrity check): its name
        for (auto& function_state : corruption_states) {
            if (!graph_ || !function_state.is_object() || !function_state.contains("resets")) continue;
            for (auto& reset : function_state["resets"]) {
                if (!reset.is_object() || !reset.contains("neighbour") || !reset["neighbour"].is_number_unsigned()) continue;
                const auto vertex = reset["neighbour"].get<uint64_t>();
                if (vertex < graph_->nodeCount()) reset["neighbour"] = graph_->getNode(static_cast<graaf::vertex_id_t>(vertex)).getName();
            }
        }
        state["corruption_functions"] = std::move(corruption_states);
    }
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

bool CommunicationElement::endCorruptionContingencies() {
    if (corruption_functions_.size() == configured_corruption_functions_) return false;
    corruption_functions_.resize(configured_corruption_functions_);
    corruption_function_configs_.resize(configured_corruption_functions_);
    injectionsChanged();
    return true;
}

void CommunicationElement::setCorruptionFunctions(const nlohmann::json& list, Mode mode) {
    const double now = Orchestrator::get().getCurrentTime();
    // What the list holds, built before anything changes: a list with a refused entry leaves the element as it is
    std::vector<std::shared_ptr<CorruptionFunction>> functions, contingencies;
    std::vector<nlohmann::json> function_configs, contingency_configs;
    uint64_t contingencies_applied = contingencies_applied_;
    bool has_pattern = false, clears = false;
    int64_t injected_units = 0;  // of the contingencies of the list that inject messages, after its last "clear" (MessageInjection::unitsOf)
    for (const auto& config : list) {
        if (config.empty()) continue;
        try {
            const bool contingency = isPattern(config);
            // The registry (core legacy functions, bundled models or plugins) builds the function from its JSON "type".
            // Each function of the list has its own random stream, by its place among the functions of the list; each
            // contingency has its own too, by its rank among those the element has been given.
            ifm::FunctionContext context{contingency ? ifm::splitmix64(ifm::splitmix64(seed_ ^ ifm::fnv1a64("contingency")) + contingencies_applied)
                                                     : streamSeed(3 + functions.size()),
                                         now};
            context.validate_only = mode == Mode::Validate;
            if (graph_) {
                context.vertex = vertex_from_;
                context.link = link_;
            }
            auto corruption_function = ifm::CorruptionFunctionRegistry::get().create(config, context);
            if (const auto* injection = dynamic_cast<const ifm::MessageInjection*>(corruption_function.get())) {
                // Messages injected at the node: refused unless they have a path (NetworkGraph::injectionPath)
                if (!contingency || link_) throw std::invalid_argument("messages are injected at a node, as a contingency pattern: send it to a node");
                if (graph_) {
                    graph_->injectionPath(vertex_from_, injection->destination());
                    // The bound of the model: those of the other nodes, those of this one unless the list clears them,
                    // those of the list before it, and its own. The sum the graph keeps counts the contingencies that
                    // their end has not removed yet; beyond the bound, those whose window is over at the time of the
                    // command are taken out (NetworkGraph::boundTime)
                    injected_units += injection->rateUnits();
                    const CommunicationElement* except = clears ? this : nullptr;
                    if (graph_->injectedUnits(except) + injected_units > ifm::MessageInjection::kMaxTotalUnits) {
                        const int64_t total = graph_->injectedUnitsAfter(graph_->boundTime(mode, now), except) + injected_units;
                        if (total > ifm::MessageInjection::kMaxTotalUnits) throw ifm::MessageInjection::BeyondTheBound(ifm::MessageInjection::totalRefusal(total));
                    }
                }
            }
            if (!contingency) {
                functions.push_back(std::move(corruption_function));
                function_configs.emplace_back(config);
                continue;
            }
            has_pattern = true;
            if (config.value("pattern", std::string()) == "clear") {
                // The contingencies in force and those written before it in the list
                clears = true;
                contingencies.clear();
                contingency_configs.clear();
                injected_units = 0;
                continue;
            }
            contingencies.push_back(std::move(corruption_function));
            contingency_configs.emplace_back(config);
            contingencies_applied++;
        } catch (const nlohmann::detail::exception& e) {
            throw std::invalid_argument("Invalid config: " + std::string(e.what()) + " in:\n" + config.dump());
        }
    }
    if (mode != Mode::Execute) return;

    if (clears) endCorruptionContingencies();
    if (!has_pattern || !functions.empty()) {
        // The functions of the list replace the configured ones, under the contingencies that stay
        corruption_functions_.erase(corruption_functions_.begin(), corruption_functions_.begin() + configured_corruption_functions_);
        corruption_function_configs_.erase(corruption_function_configs_.begin(), corruption_function_configs_.begin() + configured_corruption_functions_);
        configured_corruption_functions_ = functions.size();
        corruption_functions_.insert(corruption_functions_.begin(), std::make_move_iterator(functions.begin()), std::make_move_iterator(functions.end()));
        corruption_function_configs_.insert(corruption_function_configs_.begin(), std::make_move_iterator(function_configs.begin()),
                                            std::make_move_iterator(function_configs.end()));
    }
    corruption_functions_.insert(corruption_functions_.end(), std::make_move_iterator(contingencies.begin()), std::make_move_iterator(contingencies.end()));
    corruption_function_configs_.insert(corruption_function_configs_.end(), std::make_move_iterator(contingency_configs.begin()),
                                        std::make_move_iterator(contingency_configs.end()));
    contingencies_applied_ = contingencies_applied;
    if (has_pattern) {
        armContingencyEnd();
        injectionsChanged();
    }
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
    injectionsChanged();
}

// --- Messages injected at the node (MessageInjection.h) ------------------------------------------------------------

void CommunicationElement::injectionsChanged() {
    if (!graph_ || link_) return;
    std::vector<Injections::Flow> flows;
    for (size_t i = configured_corruption_functions_; i < corruption_functions_.size(); i++) {
        auto* injection = dynamic_cast<ifm::MessageInjection*>(corruption_functions_[i].get());
        if (injection) flows.push_back({corruption_functions_[i], injection, graph_->injectionPath(vertex_from_, injection->destination())});
    }
    if (flows.empty() && !injections_) return;
    if (!injections_) injections_ = std::make_unique<Injections>();
    injections_->flows = std::move(flows);
    // The rate the graph sums for the bound of the model, without a walk over the nodes at each command
    const int64_t units = injectedUnits();
    if (units != injected_units_) {
        graph_->injectedUnitsChanged(units - injected_units_);
        injected_units_ = units;
    }
    armInjection();
}

void CommunicationElement::armInjection() {
    Injections& in = *injections_;
    in.generation++;
    double next = std::numeric_limits<double>::infinity();
    for (const auto& flow : in.flows) next = std::min(next, flow.injection->nextEmission());
    if (!std::isfinite(next)) return;
    const double now = Orchestrator::get().getCurrentTime();
    if (next < now) next = now;  // Never schedule in the past: the event loop would move the clock back
    Orchestrator::get().scheduleEvent(next, makeCallback<&CommunicationElement::onInjection>(this, in.generation));
}

void CommunicationElement::onInjection(uint64_t generation) {
    // Orchestrator callback (main simulation thread), under the lock of the model: the counters of the contingencies
    // change here and at the end of the paths of their messages, and the state commands read them under the same lock
    std::lock_guard<std::recursive_mutex> lock(stateMutex());
    if (!injections_ || generation != injections_->generation) return;
    const double now = Orchestrator::get().getCurrentTime();
    ifm::MessageInjection::Message message;
    for (;;) {
        // The message due first; at the same time, in the order of the list
        Injections::Flow* due = nullptr;
        double first = std::numeric_limits<double>::infinity();
        for (auto& flow : injections_->flows) {
            const double t = flow.injection->nextEmission();
            if (t < first) {
                first = t;
                due = &flow;
            }
        }
        if (!due || !(first <= now)) break;
        due->injection->take(message);
        graph_->inject(*due->injection, message, due->path, now);
    }
    armInjection();
}

int64_t CommunicationElement::injectedUnits(double after) const {
    if (!injections_) return 0;
    int64_t units = 0;
    for (const auto& flow : injections_->flows)
        if (flow.injection->endsAt() > after) units += flow.injection->rateUnits();
    return units;
}

CommunicationElement::InjectedArrival CommunicationElement::injectedMessageArrives(double until, double now) {
    InjectedArrival told;
    if (delay_function_) told.own = (*delay_function_)->simulateUntil(until, now);
    if (backup_) told.backup = backup_->simulateUntil(until, now);
    return told;
}

void CommunicationElement::injectedMessageApplied(const InjectedArrival& told) {
    if (told.own.changed && delay_function_) (*delay_function_)->undoUnlessEntered(told.own);
    if (told.backup.changed && backup_) backup_->undoUnlessEntered(told.backup);
}

void CommunicationElement::injectedMessageEnded(uint64_t injection, ifm::MessageInjection::Outcome outcome) {
    if (!injections_) return;  // no contingency of the node sends messages any more
    for (auto& flow : injections_->flows) {
        if (flow.injection->identity() != injection) continue;
        flow.injection->ended(outcome);
        return;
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
