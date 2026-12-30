/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * The plausibility check of a receiver (PlausibilityCheck.h): its description and its message path.
 *
 * A translation unit of its own, linked wherever Register.cpp is: compiled with the integrity functions, the message
 * path of the check would be a second caller of the functions they inline (Value::update, the table of signals), and
 * the compiler would no longer inline them into the integrity functions, which would then be slower.
 */

#include "PlausibilityCheck.h"

namespace ifm {

void PlausibilityCheckFunction::configure(const json& config, uint64_t seed) {
    if (!config.is_object()) fail("the description must be an object");
    static const char* const keys[] = {"type", "action", "kinds", "max_signals", "plausibility", "selection_seed", "share", "signals", "topics"};
    for (const auto& [key, value] : config.items()) {
        (void) value;
        bool known = false;
        for (const char* k : keys) known = known || key == k;
        if (!known) fail("unknown parameter '" + key + "' (action, kinds, max_signals, plausibility, selection_seed, share, signals, topics)");
    }
    description_ = config.dump();

    // What is judged
    if (!config.contains("plausibility")) fail("give 'plausibility' with a range (min, max) or a rate (max_rate): the criteria of the receiver");
    check_ = Plausibility::fromJson(config.at("plausibility"), kOwner);
    if (check_.tests_deviation)
        fail("'abs_tolerance' and 'rel_tolerance' need the true value, which a receiver does not know: give a range (min, max) or a rate (max_rate)");
    if (!check_.testsRange() && !check_.testsRate())
        fail("give a range (min, max) or a rate (max_rate) in 'plausibility': finite and quality alone are always tested");

    // What is done with a rejected value
    action_ = Action::Flag;
    if (config.contains("action")) {
        const json& a = config.at("action");
        const std::string name = a.is_string() ? a.get<std::string>() : "";
        if (name == "count") action_ = Action::Count;
        else if (name == "flag") action_ = Action::Flag;
        else if (name == "hold_last") action_ = Action::HoldLast;
        else if (name == "drop") action_ = Action::Drop;
        else fail("'action' must be \"count\", \"flag\", \"hold_last\" or \"drop\" (what is done with a rejected value)");
    }

    // Selection
    kinds_ = integrity::kindsOf(config, integrity::kAnalogue | integrity::kStatus, integrity::kAnalogue | integrity::kStatus | integrity::kControl, kOwner,
                                "the measurements (analogue, status)");
    if (action_ == Action::HoldLast && (kinds_ & integrity::kControl))
        fail("a command has no last value to repeat: with kind 'control' use \"count\" or \"flag\"");
    signal_patterns_ = integrity::patternsOf(config, "signals", "identifiers", kOwner);
    topic_patterns_ = integrity::patternsOf(config, "topics", "topics", kOwner);
    integrity::hashLongList(signal_patterns_, listed_hashes_, listed_lengths_);
    selects_by_text_ = !signal_patterns_.empty() || !listed_hashes_.empty() || !topic_patterns_.empty();
    share_threshold_ = integrity::shareThresholdOf(config, kOwner, "the share of the signals judged");
    selection_seed_ = integrity::selectionSeedOf(config, seed, kOwner);
    max_signals_ = integrity::maxSignalsOf(config, max_signals_, kOwner);
    keeps_signals_ = check_.testsRate() || action_ == Action::HoldLast;
}

void PlausibilityCheckFunction::judge(InformationReceived& info, bool is_control) {
    const uint32_t kind = integrity::kindOf(info, is_control);
    if (!(kind & kinds_)) return;  // of another kind, or the general interrogation
    uint64_t hash = 0;
    bool hashed = false;
    if (selects_by_text_ && !integrity::selectedByText(info, topic_patterns_, signal_patterns_, listed_hashes_, listed_lengths_, hash, hashed)) return;
    const bool is_state = kind == integrity::kStatus || std::holds_alternative<bool>(info.value.value);
    // An entry of the table only where the check uses one: the rate (not tested on a state) or "hold_last"
    const bool needs_entry = action_ == Action::HoldLast || (check_.testsRate() && !is_state);
    integrity::SignalState* signal = nullptr;
    if (needs_entry || share_threshold_ != std::numeric_limits<uint64_t>::max()) {
        if (!hashed) hash = integrity::hashIdentifier(info.id);
        if (!integrity::inShare(hash, selection_seed_, share_threshold_)) return;
        if (needs_entry) {
            // A command and a measurement with the same identifier have their own reference
            signal = integrity::stateOf(signals_, index_, max_signals_, is_control ? hash ^ kCommandMix : hash);
            if (!signal) over_capacity_++;  // beyond the table: judged without a reference
        }
    }
    judged_++;

    const double t = info.time_received;
    Observation o;
    o.value = info.value.to_double();
    o.is_state = is_state;
    o.invalid_quality = info.tase2_data && info.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
    if (signal && signal->has_last) {
        o.has_last = true;
        o.last_value = signal->last_value;
        o.elapsed = t - signal->last_time;
    }
    // A message that leaves the element before the reference is judged against it but never replaces it
    const bool older = o.has_last && t < signal->last_time;
    const PlausibilityVerdict verdict = checkPlausibility(check_, o);
    if (verdict.plausible()) {
        if (signal && !older) {
            signal->has_last = 1;
            signal->last_value = o.value;
            signal->last_time = t;
        }
        return;
    }
    rejected_by_[!verdict.finite ? kFinite : !verdict.quality ? kQuality : !verdict.range ? kRange : kRate]++;
    if (action_ == Action::Count) return;
    if (action_ == Action::Drop) {
        message_mark::current() |= message_mark::kLost;  // lost at the element (CommunicationElement): no later function, no later element
        return;
    }
    // The last accepted value, unless it leaves the element after this message
    if (action_ == Action::HoldLast && o.has_last && !older) info.value.update(signal->last_value);
    if (!info.tase2_data) {
        not_flagged_++;
        return;
    }
    info.tase2_data->validity = tase2::QUALITY_VALIDITY_INVALID;
}

}  // namespace ifm
