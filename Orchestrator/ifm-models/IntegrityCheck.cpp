/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * The integrity check (IntegrityCheck.h): its description and its message path.
 *
 * A translation unit of its own, linked wherever Register.cpp is: compiled with the integrity functions, the message
 * path of the check would be a second caller of the functions they inline, and the compiler would no longer inline
 * them into the integrity functions, which would then be slower.
 */

#include "IntegrityCheck.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace ifm {

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::invalid_argument(std::string("Corruption function 'integrity_check': ") + what);
}

const char* actionName(IntegrityCheckFunction::Action action) {
    switch (action) {
        case IntegrityCheckFunction::Action::Drop: return "drop";
        case IntegrityCheckFunction::Action::Flag: return "flag";
        case IntegrityCheckFunction::Action::Count: return "count";
        case IntegrityCheckFunction::Action::Trust: return "trust";
    }
    return "drop";
}

}  // namespace

std::shared_ptr<IntegrityCheckFunction> IntegrityCheckFunction::fromJson(const nlohmann::json& config, const FunctionContext& context) {
    auto f = std::make_shared<IntegrityCheckFunction>(context.seed);
    f->configure(config, context);
    return f;
}

void IntegrityCheckFunction::configure(const json& config, const FunctionContext& context) {
    if (!config.is_object()) fail("the description must be an object");
    static const char* const keys[] = {"type", "action", "kinds", "selection_seed", "session_reset", "share", "signals", "topics"};
    for (const auto& [key, value] : config.items()) {
        (void) value;
        bool known = false;
        for (const char* k : keys) known = known || key == k;
        if (known) continue;
        if (key == "start" || key == "duration" || key == "relative_times")
            fail("'" + key + "' is not taken: the check has no time window, it acts until it is replaced (action, kinds, selection_seed, session_reset, share, signals, topics)");
        fail("unknown parameter '" + key + "' (action, kinds, selection_seed, session_reset, share, signals, topics)");
    }
    description_ = config.dump();

    action_ = Action::Drop;
    if (config.contains("action")) {
        const json& a = config.at("action");
        const std::string name = a.is_string() ? a.get<std::string>() : "";
        if (name == "drop") action_ = Action::Drop;
        else if (name == "flag") action_ = Action::Flag;
        else if (name == "count") action_ = Action::Count;
        else if (name == "trust") action_ = Action::Trust;
        else fail("'action' must be \"drop\", \"flag\", \"count\" or \"trust\" (what is done with a non-credible message)");
    }

    session_reset_ = 0.0;
    if (config.contains("session_reset")) {
        if (action_ != Action::Drop)
            fail("'session_reset' goes with \"action\": \"drop\": a session ends when a message is rejected; leave it out with \"" +
                 std::string(actionName(action_)) + "\"");
        const json& s = config.at("session_reset");
        if (!s.is_number() || !std::isfinite(s.get<double>()) || s.get<double>() < 0)
            fail("'session_reset' must be a number of seconds, 0 or more (0: only the rejected message is lost)");
        session_reset_ = s.get<double>();
    }

    const uint32_t every_kind = integrity::kAnalogue | integrity::kStatus | integrity::kControl;
    kinds_ = integrity::kindsOf(config, every_kind, every_kind, kOwner, "every message (analogue, status, control)");
    signal_patterns_ = integrity::patternsOf(config, "signals", "identifiers", kOwner);
    topic_patterns_ = integrity::patternsOf(config, "topics", "topics", kOwner);
    integrity::hashLongList(signal_patterns_, listed_hashes_, listed_lengths_);
    selects_by_text_ = !signal_patterns_.empty() || !listed_hashes_.empty() || !topic_patterns_.empty();
    share_threshold_ = integrity::shareThresholdOf(config, kOwner, "the share of the signals covered");
    selection_seed_ = integrity::selectionSeedOf(config, context.seed, kOwner);

    vertex_ = context.vertex;
    on_link_ = context.link;
}

// --- Message path ----------------------------------------------------------------------------------------------------

void IntegrityCheckFunction::applyTo(InformationReceived& info, bool is_control) {
    verified_++;
    if (!(message_mark::current() & message_mark::kNonCredible) && resets_.empty()) return;  // a credible message, no reset in progress
    verifyMarked(info, is_control);
}

void IntegrityCheckFunction::apply(MeasurementReceived& info) {
    applyTo(info, false);
}

void IntegrityCheckFunction::apply(ControlReceived& info) {
    applyTo(info, true);
}

bool IntegrityCheckFunction::covers(const InformationReceived& info, bool is_control) const {
    const uint32_t kind = integrity::kindOf(info, is_control);
    if (!(kind & kinds_)) return false;  // of another kind, or the general interrogation
    uint64_t hash = 0;
    bool hashed = false;
    if (selects_by_text_ && !integrity::selectedByText(info, topic_patterns_, signal_patterns_, listed_hashes_, listed_lengths_, hash, hashed)) return false;
    if (share_threshold_ == std::numeric_limits<uint64_t>::max()) return true;
    if (!hashed) hash = integrity::hashIdentifier(info.id);
    return integrity::inShare(hash, selection_seed_, share_threshold_);
}

uint64_t IntegrityCheckFunction::neighbourOf(const InformationReceived& info) const {
    if (on_link_ || vertex_ == kNowhere) return vertex_;  // a link: the node it starts from, for every message
    const auto& path = info.path;
    for (size_t i = 0; i < path.size(); i++) {
        if (path[i] != vertex_) continue;
        return i == 0 ? vertex_ : static_cast<uint64_t>(path[i - 1]);  // a message that starts here has no neighbour but the node
    }
    return vertex_;
}

void IntegrityCheckFunction::startReset(uint64_t neighbour, double t) {
    double from = t, to = t + session_reset_;
    for (size_t i = 0; i < resets_.size();) {
        const Reset& r = resets_[i];
        if (r.neighbour == neighbour && r.from <= to && from <= r.to) {
            from = std::min(from, r.from);
            to = std::max(to, r.to);
            resets_.erase(resets_.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        i++;
    }
    resets_.push_back({neighbour, from, to});
}

void IntegrityCheckFunction::verifyMarked(InformationReceived& info, bool is_control) {
    const double t = info.time_received;
    if (!resets_.empty()) {
        // No message is sent before the latest time of emission seen, and none leaves the element before it was
        // sent: a reset that ends by then can no longer lose a message
        clock_ = std::max(clock_, info.time_sent);
        resets_.erase(std::remove_if(resets_.begin(), resets_.end(), [this](const Reset& r) { return r.to <= clock_; }), resets_.end());
    }
    const bool non_credible = message_mark::current() & message_mark::kNonCredible;
    if (!non_credible && resets_.empty()) return;
    if (!covers(info, is_control)) {
        if (non_credible) not_covered_++;
        return;
    }
    if (!resets_.empty()) {
        const uint64_t neighbour = neighbourOf(info);
        for (const Reset& r : resets_) {
            if (r.neighbour == neighbour && t >= r.from && t < r.to) {
                lost_in_reset_++;
                message_mark::current() |= message_mark::kLost | message_mark::kLostInReset;
                return;
            }
        }
    }
    if (!non_credible) return;
    switch (action_) {
        case Action::Drop:
            rejected_++;
            message_mark::current() |= message_mark::kLost;
            if (session_reset_ > 0) {
                clock_ = std::max(clock_, info.time_sent);
                startReset(neighbourOf(info), t);
            }
            return;
        case Action::Flag:
            if (!info.tase2_data) {
                not_flagged_++;
                return;
            }
            flagged_++;
            info.tase2_data->validity = tase2::QUALITY_VALIDITY_INVALID;
            message_mark::current() |= message_mark::kFlagged;
            return;
        case Action::Count:
            counted_++;
            return;
        case Action::Trust:
            trusted_++;
            message_mark::current() &= static_cast<uint8_t>(~(message_mark::kNonCredible | message_mark::kFlagged));
            return;
    }
}

// --- State -----------------------------------------------------------------------------------------------------------

nlohmann::json IntegrityCheckFunction::state(double now) const {
    json s = {{"type", "integrity_check"}, {"description", json::parse(description_)}, {"verified", verified_}, {"rejected", rejected_},
              {"flagged", flagged_}, {"not_flagged", not_flagged_}, {"counted", counted_}, {"trusted", trusted_},
              {"lost_in_reset", lost_in_reset_}, {"not_covered", not_covered_}};
    json resets = json::array();
    for (const Reset& r : resets_) {
        if (!(r.to > now)) continue;  // over: removed at the next message
        json entry = {{"from", r.from}, {"to", r.to}, {"time_left", r.to - now}};
        if (r.neighbour != kNowhere) entry["neighbour"] = r.neighbour;  // the element writes its name (CommunicationElement::getElementState)
        resets.push_back(std::move(entry));
    }
    s["resets"] = std::move(resets);
    return s;
}

}  // namespace ifm
