/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_CONTINGENCY_PATTERNS_H
#define IFM_CONTINGENCY_PATTERNS_H

#include "DropFunctions.h"
#include "SelectiveDrop.h"
#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/types/memory.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

/**
 * Cyber-contingency patterns of the ifm-models library.
 *
 * A pattern is a named contingency with a few parameters that a trainer sends in an ordinary
 * change_network_characteristics command (Game Master or scenario file), instead of a full function description:
 *
 *   "drop_function":  {"type": "pattern", "pattern": "failure", "duration": 120}
 *   "delay_function": {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "ramp": 5, "duration": 60}
 *
 * A pattern is laid over what the element already has and ends by itself: after its duration the element is back to
 * its normal behaviour, with the state it had (queue contents, loss and outage processes). Times are always relative
 * to the moment the command takes effect: 'delay' seconds later, for 'duration' seconds (no duration: until
 * {"type": "pattern", "pattern": "clear"}).
 *
 * Drop patterns (any element):
 *   failure        the element is out of service: everything is lost and it is reported unavailable, so the paths
 *                  through it see the loss and the recovery (general interrogation). Aliases: router_failure,
 *                  major_router_failure, node_failure, link_failure, outage.
 *   flapping       unstable equipment: alternates out of service and in service, exponential durations of means
 *                  'mean_down' (default 5 s) and 'mean_up' (default 20 s), starting out of service.
 *   periodic_outage  an outage that returns on a schedule: out of service for 'down' seconds at the start of every
 *                  'period', for a number of 'cycles' or a 'duration' (a fault that comes back, a periodic jammer).
 *   packet_loss    a share 'rate' of the messages is lost; with 'mean_burst' (seconds) the losses come in bursts of
 *                  that mean length (Gilbert-Elliott) with the same average rate.
 *   selective_loss the messages selected by 'topics', 'destinations', 'signals', 'kinds', 'share' (with 'per' and 'selection_seed')
 *                  are lost, with probability 'rate' (default 1): the drop function "selective" (SelectiveDrop.h).
 *                  The element stays in service.
 *   clear          ends every drop pattern on the element.
 *
 * Delay patterns (elements with a "queue" delay function):
 *   ddos           flood: a background load rising to 'intensity' times the capacity (default 1.5) over 'ramp'
 *                  seconds (default 5), from the load of the queue itself if it has one, and back to it after; a
 *                  load of its own that varies in time must have stopped changing at the command (its final value). The queue fills, delays grow and messages are lost when the buffer is full. Single server
 *                  only. Alias: flood.
 *   pulsed_flood   flood in bursts: every 'period' seconds the background load is at 'intensity' times the capacity
 *                  (default 3) for a share 'duty' of the period (default 0.5), each burst rising over 'ramp' seconds
 *                  (default 0), from the load of the queue itself if it has one (as for ddos), and back to it in
 *                  a gap and after. The queue fills in a burst and drains in a gap. Single server only. Alias: pulsed_ddos.
 *   stall          the element forwards nothing for 'duration' seconds and keeps what it receives: its servers pause
 *                  (the "pause" of the queue), the messages come out from the end of the stall on, in their order, and
 *                  those that its buffer cannot hold are lost (a link under a reliable transport during a short
 *                  interruption). A stall sent during a stall takes its place. A pause of the queue itself is given
 *                  back by "clear"; it must be over at the command of the first stall, which replaces it then.
 *   degraded_capacity  the link rate, or the service rate of a queue described by its service time, is multiplied by
 *                  'factor' (a backup path, a failing modem), with an optional 'extra_delay' added to the
 *                  propagation delay.
 *   latency        'extra_delay' seconds added to the propagation delay (rerouting).
 *   ddos, degraded_capacity and latency take a 'recovery' in seconds: after the end of the pattern the load, the rate
 *                  and the added delay go back to normal linearly over that time instead of at once (a router that
 *                  reconverges, a link that renegotiates).
 *   clear          ends every delay pattern on the element: the queue gets back the parameters they changed and
 *                  keeps its messages. A stall ends at that instant: the servers work again, and the messages held
 *                  for the stall leave from then on, at the times the queue gives them when it schedules again, with
 *                  the stall ended there, what it saw since the stall was brought (QueueDelay::setHolding(),
 *                  CommunicationElement).
 *
 * Patterns that act on different parameters of the queue combine: a flood (ddos or pulsed_flood, on the background
 * load), a stall (on the pause of the servers), a degraded capacity (on the rate) and a latency (on the propagation
 * delay) can be in force together, each with its own window. A pattern takes the place of an earlier one that acts on
 * the same parameter. The description of the queue lists the patterns in force under "_patterns", and its state names
 * them: "patterns": [{"pattern": "stall", "from": 100, "to": 110}].
 */
namespace ifm {

namespace patterns {

inline constexpr double kForever = std::numeric_limits<double>::infinity();

inline void checkKeys(const nlohmann::json& pattern, const std::string& name, std::initializer_list<const char*> allowed) {
    for (const auto& [key, value] : pattern.items()) {
        (void) value;
        if (key == "type" || key == "pattern" || key == "delay" || key == "duration" || key == "relative_times") continue;
        if (std::find_if(allowed.begin(), allowed.end(), [&key](const char* a) { return key == a; }) != allowed.end()) continue;
        std::string list = "delay, duration";
        for (const char* a : allowed) list += std::string(", ") + a;
        throw std::invalid_argument("Pattern '" + name + "': unknown parameter '" + key + "' (" + list + ")");
    }
}

inline std::string nameOf(const nlohmann::json& pattern) {
    if (!pattern.is_object() || !pattern.contains("pattern") || !pattern.at("pattern").is_string())
        throw std::invalid_argument("A pattern needs a \"pattern\" name, e.g. {\"type\": \"pattern\", \"pattern\": \"failure\", \"duration\": 60}");
    return pattern.at("pattern").get<std::string>();
}

/** [from, to) of a pattern applied at 'now': 'delay' seconds later, for 'duration' seconds (forever if absent). */
inline std::pair<double, double> windowOf(const nlohmann::json& pattern, const std::string& name, double now) {
    const double delay = pattern.value("delay", 0.0);
    const double duration = pattern.value("duration", kForever);
    if (!(delay >= 0)) throw std::invalid_argument("Pattern '" + name + "': 'delay' must be non-negative");
    if (!(duration > 0)) throw std::invalid_argument("Pattern '" + name + "': 'duration' must be positive");
    return {now + delay, now + delay + duration};
}

inline bool isDropPattern(const std::string& name) {
    return name == "failure" || name == "router_failure" || name == "major_router_failure" || name == "node_failure" || name == "link_failure" || name == "outage" ||
           name == "flapping" || name == "periodic_outage" || name == "packet_loss" || name == "selective_loss";
}

inline bool isQueuePattern(const std::string& name) {
    return name == "ddos" || name == "flood" || name == "pulsed_flood" || name == "pulsed_ddos" || name == "stall" || name == "degraded_capacity" || name == "latency";
}

}  // namespace patterns

// ---------------------------------------------------------------------------------------------------------------------
// Drop patterns
// ---------------------------------------------------------------------------------------------------------------------

struct DropPattern {
    std::string name;
    bool clear = false;
    nlohmann::json function;  // ordinary drop function description of the contingency (absolute times)
    double from = 0.0;
    double to = patterns::kForever;
};

/** Translate a drop pattern applied at 'now' into an ordinary drop function active on [from, to). */
inline DropPattern expandDropPattern(const nlohmann::json& pattern, double now) {
    DropPattern p;
    p.name = patterns::nameOf(pattern);
    if (p.name == "clear") {
        patterns::checkKeys(pattern, p.name, {});
        p.clear = true;
        return p;
    }
    std::tie(p.from, p.to) = patterns::windowOf(pattern, p.name, now);
    if (p.name == "failure" || p.name == "router_failure" || p.name == "major_router_failure" || p.name == "node_failure" ||
        p.name == "link_failure" || p.name == "outage") {
        patterns::checkKeys(pattern, p.name, {});
        p.function = {{"type", "fixed"}, {"value", true}};
    } else if (p.name == "flapping") {
        patterns::checkKeys(pattern, p.name, {"mean_up", "mean_down"});
        const double up = pattern.value("mean_up", 20.0), down = pattern.value("mean_down", 5.0);
        if (!(up > 0) || !(down > 0)) throw std::invalid_argument("Pattern 'flapping': 'mean_up' and 'mean_down' must be positive");
        p.function = {{"type", "outage_repair"}, {"first_transition_at", p.from},
                      {"up_duration", {{"type", "exponential"}, {"mean", up}}}, {"down_duration", {{"type", "exponential"}, {"mean", down}}}};
    } else if (p.name == "periodic_outage") {
        patterns::checkKeys(pattern, p.name, {"down", "period", "cycles"});
        if (!pattern.contains("down") || !pattern.contains("period"))
            throw std::invalid_argument("Pattern 'periodic_outage': give 'down' (seconds out of service in each period) and 'period' (seconds between the starts of two outages)");
        const double down = pattern.at("down").get<double>(), period = pattern.at("period").get<double>();
        if (!(down < period)) throw std::invalid_argument("Pattern 'periodic_outage': 'down' must be shorter than 'period'");
        const double shortest = TwoStateTrajectory::kMinSojourn;  // of a time in or out of service
        if (!(down >= shortest) || !(period - down >= shortest))
            throw std::invalid_argument("Pattern 'periodic_outage': 'down' and the time in service ('period' - 'down') must be at least " + std::to_string(shortest) + " s");
        if (pattern.contains("cycles")) {
            if (pattern.contains("duration")) throw std::invalid_argument("Pattern 'periodic_outage': give 'cycles' or 'duration', not both");
            const double cycles = pattern.at("cycles").get<double>();
            if (!(cycles >= 1) || cycles != std::floor(cycles)) throw std::invalid_argument("Pattern 'periodic_outage': 'cycles' (number of outages) must be a whole number, at least 1");
            p.to = p.from + (cycles - 1) * period + down;  // the end of the last outage
        }
        // The outage process of the model with constant durations: no random draw, the element is reported unavailable
        p.function = {{"type", "outage_repair"}, {"first_transition_at", p.from},
                      {"up_duration", {{"type", "fixed"}, {"value", period - down}}}, {"down_duration", {{"type", "fixed"}, {"value", down}}}};
    } else if (p.name == "packet_loss") {
        patterns::checkKeys(pattern, p.name, {"rate", "mean_burst"});
        if (!pattern.contains("rate")) throw std::invalid_argument("Pattern 'packet_loss': give the 'rate' of lost messages, between 0 and 1");
        const double rate = pattern.at("rate").get<double>();
        if (!(rate > 0) || rate > 1) throw std::invalid_argument("Pattern 'packet_loss': 'rate' must be in ]0, 1]");
        if (pattern.contains("mean_burst") && rate < 1) {
            const double burst = pattern.at("mean_burst").get<double>();
            if (!(burst > 0)) throw std::invalid_argument("Pattern 'packet_loss': 'mean_burst' must be positive");
            // Bursts of mean length 'burst' in which everything is lost; the gaps give the requested average rate
            p.function = {{"type", "gilbert_elliott"}, {"mean_bad_duration", burst}, {"mean_good_duration", burst * (1.0 - rate) / rate},
                          {"p_loss_good", 0.0}, {"p_loss_bad", 1.0}};
        } else {
            p.function = {{"type", "random"}, {"value", rate}};
        }
    } else if (p.name == "selective_loss") {
        patterns::checkKeys(pattern, p.name, {"topics", "destinations", "signals", "kinds", "share", "per", "rate", "selection_seed"});
        p.function = {{"type", "selective"}};
        for (const char* key : SelectiveDrop::kKeys)
            if (pattern.contains(key)) p.function[key] = pattern.at(key);
        SelectiveDrop::fromJson(p.function, 0, "Pattern 'selective_loss'");  // refuses a wrong selection in the words of the pattern
    } else if (patterns::isQueuePattern(p.name)) {
        throw std::invalid_argument("Pattern '" + p.name + "' acts on the queue of an element: send it as \"delay_function\", not \"drop_function\"");
    } else {
        throw std::invalid_argument("Unknown drop pattern '" + p.name + "' (failure, flapping, periodic_outage, packet_loss, selective_loss, clear)");
    }
    return p;
}

/**
 * A contingency laid over the drop function of an element for a time window: on [from, to) a message is lost if the
 * contingency or the base function loses it, and the element is available if both say so; outside the window the base
 * function alone decides. The base function is the live one the element had, so its processes carry on.
 */
class WindowedDrop: public DropFunction {
    public:
        WindowedDrop(std::shared_ptr<DropFunction> base, std::shared_ptr<DropFunction> overlay, double from, double to, std::string name, double now):
            base_(std::move(base)), overlay_(std::move(overlay)), from_(from), to_(to), name_(std::move(name)) {
            available_ = !(base_ && base_->makesUnavailable()) && !(inWindow(now) && overlay_->makesUnavailable());
            decides_from_message_ = wrapsAFunctionThatDecidesFromTheMessage();
        }
        WindowedDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            bool drop = base_ ? base_->apply(time_received) : false;
            if (inWindow(time_received)) drop = overlay_->apply(time_received) || drop;
            return drop;
        }

        /** Called instead of apply() when the base or the overlay decides from the message: each gets the call it takes. */
        bool applyTo(const InformationReceived& info, bool is_control) override {
            bool drop = base_ ? base_->drops(info, is_control) : false;
            if (inWindow(info.time_received)) drop = overlay_->drops(info, is_control) || drop;
            return drop;
        }

        bool makesUnavailable() override {
            return !available_;
        }

        double nextAvailabilityTransition(double now) const override {
            double next = base_ ? base_->nextAvailabilityTransition(now) : patterns::kForever;
            if (now < from_) {
                next = std::min(next, from_);
            } else if (now < to_) {
                next = std::min(next, to_);
                next = std::min(next, overlay_->nextAvailabilityTransition(now));
            }
            return next;
        }

        bool availableAt(double t) override {
            bool available = base_ ? base_->availableAt(t) : true;
            if (inWindow(t)) available = overlay_->availableAt(t) && available;
            available_ = available;
            return available;
        }

        nlohmann::json state(double now) const override {
            nlohmann::json s = {{"pattern", name_}, {"from", from_}};
            if (std::isfinite(to_)) s["to"] = to_;
            if (base_) s["base"] = base_->state(now);
            if (overlay_->decidesFromMessage()) s["overlay"] = overlay_->state(now);  // what it selected and lost
            return s;
        }

        const std::shared_ptr<DropFunction>& base() const { return base_; }
        double to() const { return to_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), base_, overlay_, from_, to_, name_, available_);
            if constexpr (Archive::is_loading::value) decides_from_message_ = wrapsAFunctionThatDecidesFromTheMessage();
        }

    private:
        bool inWindow(double t) const { return t >= from_ && t < to_; }

        bool wrapsAFunctionThatDecidesFromTheMessage() const {
            return (base_ && base_->decidesFromMessage()) || (overlay_ && overlay_->decidesFromMessage());
        }

        std::shared_ptr<DropFunction> base_;     // may be null: the element had no drop function
        std::shared_ptr<DropFunction> overlay_;
        double from_ = 0.0;
        double to_ = patterns::kForever;
        std::string name_;
        bool available_ = true;
};

/**
 * Several drop functions on one element, e.g. a bursty loss and an outage process:
 *   {"type": "combined", "functions": [{"type": "gilbert_elliott", ...}, {"type": "outage_repair", ...}]}
 * A message is lost if any function loses it (every function is evaluated, so the random stream of one does not
 * depend on the others); the element is available if every function says so.
 */
class CombinedDrop: public DropFunction {
    public:
        explicit CombinedDrop(std::vector<std::shared_ptr<DropFunction>> functions): functions_(std::move(functions)) {
            if (functions_.empty()) throw std::invalid_argument("Drop function 'combined': 'functions' must not be empty");
            decides_from_message_ = wrapsAFunctionThatDecidesFromTheMessage();
        }
        CombinedDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            bool drop = false;
            for (auto& f : functions_) drop = f->apply(time_received) || drop;
            return drop;
        }

        /** Called instead of apply() when one of the functions decides from the message: each gets the call it takes. */
        bool applyTo(const InformationReceived& info, bool is_control) override {
            bool drop = false;
            for (auto& f : functions_) drop = f->drops(info, is_control) || drop;
            return drop;
        }

        bool makesUnavailable() override {
            bool unavailable = false;
            for (auto& f : functions_) unavailable = f->makesUnavailable() || unavailable;
            return unavailable;
        }

        double nextAvailabilityTransition(double now) const override {
            double next = patterns::kForever;
            for (const auto& f : functions_) next = std::min(next, f->nextAvailabilityTransition(now));
            return next;
        }

        bool availableAt(double t) override {
            bool available = true;
            for (auto& f : functions_) available = f->availableAt(t) && available;
            return available;
        }

        nlohmann::json state(double now) const override {
            nlohmann::json states = nlohmann::json::array();
            for (const auto& f : functions_) states.push_back(f->state(now));
            return {{"functions", states}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), functions_);
            if constexpr (Archive::is_loading::value) decides_from_message_ = wrapsAFunctionThatDecidesFromTheMessage();
        }

    private:
        bool wrapsAFunctionThatDecidesFromTheMessage() const {
            for (const auto& f : functions_)
                if (f->decidesFromMessage()) return true;
            return false;
        }

        std::vector<std::shared_ptr<DropFunction>> functions_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Delay patterns on a queue
// ---------------------------------------------------------------------------------------------------------------------

namespace patterns {

/** A constant in seconds or bit/s taken by 'key' when no pattern acts on it: recorded in "_nominal" by the first pattern. */
inline double nominalOf(const nlohmann::json& description, const char* key, const std::string& name, double missing) {
    if (description.contains("_nominal") && description.at("_nominal").contains(key)) return description.at("_nominal").at(key).get<double>();
    if (!description.contains(key)) {
        if (std::isnan(missing)) throw std::invalid_argument("Pattern '" + name + "' needs a queue described with '" + key + "'");
        return missing;
    }
    if (!description.at(key).is_number())
        throw std::invalid_argument("Pattern '" + name + "': '" + key + "' of this queue already varies in time; send the full description instead");
    return description.at(key).get<double>();
}

/**
 * The background load of the queue itself, which a flood starts from and comes back to (0 without one). The first
 * pattern that sets the load records it in 'nominal' (none: null), so that "clear" gives it back. A load given as a
 * time function is taken at its final value when it no longer changes after 'now': the flood replaces the load of the
 * queue at the command, whatever its delay, so a load that still changes then would be cut, and is refused.
 */
inline double ownLoad(const nlohmann::json& description, nlohmann::json& nominal, const std::string& name, double now) {
    if (!nominal.contains("background_load")) {
        double load = 0.0;
        if (description.contains("background_load") && !description.at("background_load").is_number()) {
            if (description.value("relative_times", false))
                throw std::invalid_argument("Pattern '" + name + "': the 'background_load' of this queue is in relative times, which cannot be placed here; "
                                            "send the full description instead");
            const TimeFunction own = TimeFunction::fromJson(description.at("background_load"));
            const double settled = own.settledAfter();
            if (!(settled <= now))
                throw std::invalid_argument("Pattern '" + name + "': the 'background_load' of this queue " +
                                            (std::isfinite(settled) ? "changes until t = " + nlohmann::json(settled).dump() + " s"
                                                                    : std::string("never stops changing (it is periodic)")) +
                                            ", and a flood replaces it at the command: send the flood once that load no longer changes, or send the full description instead");
            load = own.finalValue();
        } else {
            load = nominalOf(description, "background_load", name, 0.0);
        }
        nominal["background_load"] = description.contains("background_load") ? nlohmann::json(load) : nlohmann::json();
        return load;
    }
    return nominal.at("background_load").is_null() ? 0.0 : nominal.at("background_load").get<double>();
}

/** Seconds that the element takes to come back to normal after the end of a pattern ('recovery', default 0: at once). */
inline double recoveryOf(const nlohmann::json& pattern, const std::string& name, double to) {
    const double recovery = pattern.value("recovery", 0.0);
    if (!(recovery >= 0)) throw std::invalid_argument("Pattern '" + name + "': 'recovery' must be non-negative");
    if (recovery > 0 && !std::isfinite(to))
        throw std::invalid_argument("Pattern '" + name + "': 'recovery' needs a 'duration': it is the time taken to come back to normal after the end of the pattern");
    return recovery;
}

/**
 * value on [from, to), nominal before and after (after: only when the window ends). With a 'recovery' the value goes
 * back to the nominal one linearly over that time after 'to'.
 */
inline nlohmann::json during(double from, double to, double nominal, double value, double recovery = 0.0) {
    if (recovery > 0)
        return {{"type", "linear"}, {"times", nlohmann::json::array({std::nextafter(from, -std::numeric_limits<double>::infinity()), from, to, to + recovery})},
                {"values", nlohmann::json::array({nominal, value, value, nominal})}};
    if (std::isfinite(to))
        return {{"type", "hold"}, {"times", nlohmann::json::array({from, to})}, {"values", nlohmann::json::array({nominal, value, nominal})}};
    return {{"type", "step"}, {"time", from}, {"before", nominal}, {"after", value}};
}

/** Most bursts that a pulsed flood with an end may list in the description of the queue. */
inline constexpr int kMaxBursts = 1000;

/**
 * Background load of a flood in bursts: 'intensity' for 'burst' seconds at the start of every 'period', from 'from' on,
 * and 'base' (the load of the queue itself) in between. With a 'ramp' each burst rises linearly over that time. Until
 * 'to' the bursts are listed one by one, the last one cut at 'to'; without an end the load is a periodic function.
 */
inline nlohmann::json pulses(double from, double to, double period, double burst, double ramp, double intensity, double base = 0.0) {
    std::vector<double> times, values;
    if (ramp <= 0) values.push_back(base);  // piecewise constant: one more value than instants
    const auto add_burst = [&](double start, double end) {
        if (ramp <= 0) {
            times.insert(times.end(), {start, end});
            values.insert(values.end(), {intensity, base});
            return;
        }
        const double last = std::nextafter(end, -std::numeric_limits<double>::infinity());  // the load falls at once at the end
        if (start + ramp < last) {
            times.insert(times.end(), {start, start + ramp, last, end});
            values.insert(values.end(), {base, intensity, intensity, base});
        } else {
            times.insert(times.end(), {start, last, end});
            values.insert(values.end(), {base, base + (intensity - base) * (last - start) / ramp, base});
        }
    };
    if (!std::isfinite(to)) {
        add_burst(0.0, burst);  // positions within the period, counted from 'from'
        return {{"type", "periodic"}, {"period", period}, {"phase", from}, {"interpolation", ramp <= 0 ? "hold" : "linear"}, {"times", times}, {"values", values}};
    }
    for (int k = 0;; k++) {
        const double start = from + k * period;
        if (!(to - start > 1e-9 * period)) break;  // a duration of a whole number of periods starts no further burst
        add_burst(start, std::min(start + burst, to));
    }
    return {{"type", ramp <= 0 ? "hold" : "linear"}, {"times", times}, {"values", values}};
}

/**
 * The patterns in force on a queue, as its description lists them under "_patterns": one entry per pattern, with the
 * name that was sent, its window ("from", "to" when it has an end, "recovery" when it has one) and the parameters of
 * the queue that it sets ("sets"). Returns the list at 'now' once the parameters 'keys' are set by something else: a
 * pattern that has ended is left out, and so is one that has no parameter left.
 */
inline nlohmann::json inForce(const nlohmann::json& description, const std::vector<std::string>& keys, double now) {
    nlohmann::json kept = nlohmann::json::array();
    if (!description.contains("_patterns") || !description.at("_patterns").is_array()) return kept;
    for (const auto& entry : description.at("_patterns")) {
        if (!entry.is_object() || !entry.contains("sets") || !entry.at("sets").is_array()) continue;
        if (entry.contains("to") && entry.at("to").get<double>() + entry.value("recovery", 0.0) <= now) continue;
        nlohmann::json sets = nlohmann::json::array();
        for (const auto& key : entry.at("sets"))
            if (std::find(keys.begin(), keys.end(), key.get<std::string>()) == keys.end()) sets.push_back(key);
        if (sets.empty()) continue;
        kept.push_back(entry);
        kept.back()["sets"] = std::move(sets);
    }
    return kept;
}

}  // namespace patterns

/**
 * Translate a delay pattern applied at 'now' into the parameters of the "queue" description to change (a null value
 * removes a parameter). 'description' is the current description of the queue, with absolute times.
 */
inline nlohmann::json expandQueuePattern(const nlohmann::json& pattern, const nlohmann::json& description, double now) {
    const std::string name = patterns::nameOf(pattern);
    nlohmann::json nominal = description.value("_nominal", nlohmann::json::object());
    nlohmann::json update = nlohmann::json::object();
    if (name == "clear") {
        patterns::checkKeys(pattern, name, {});
        // A stall in progress ends here: the queue gets back its own pause, if any, as its own load and rate
        for (const auto& [key, value] : nominal.items()) update[key] = value;  // a null value removes what a pattern added
        update["_nominal"] = nullptr;
        update["_patterns"] = nullptr;
        return update;
    }
    const auto [from, to] = patterns::windowOf(pattern, name, now);
    if (name == "ddos" || name == "flood") {
        patterns::checkKeys(pattern, name, {"intensity", "ramp", "recovery"});
        const double recovery = patterns::recoveryOf(pattern, name, to);
        const double intensity = pattern.value("intensity", 1.5);
        double ramp = pattern.value("ramp", 5.0);
        if (!(intensity > 0)) throw std::invalid_argument("Pattern '" + name + "': 'intensity' (load as a multiple of the capacity) must be positive");
        if (!(ramp >= 0)) throw std::invalid_argument("Pattern '" + name + "': 'ramp' must be non-negative");
        // The load of the queue itself (none: null) is recorded, given back after the window and by "clear"
        const double base = patterns::ownLoad(description, nominal, name, now);
        update["_nominal"] = nominal;
        ramp = std::min(ramp, 0.5 * (to - from));
        if (ramp <= 0) {
            update["background_load"] = patterns::during(from, to, base, intensity, recovery);
        } else if (std::isfinite(to)) {
            // The load falls at once at the end, or linearly over the recovery
            const double plateau_end = recovery > 0 ? to : std::nextafter(to, -std::numeric_limits<double>::infinity());
            update["background_load"] = {{"type", "linear"}, {"times", nlohmann::json::array({from, from + ramp, plateau_end, to + recovery})},
                                             {"values", nlohmann::json::array({base, intensity, intensity, base})}};
        } else {
            update["background_load"] = {{"type", "ramp"}, {"start", from}, {"end", from + ramp}, {"from", base}, {"to", intensity}};
        }
    } else if (name == "pulsed_flood" || name == "pulsed_ddos") {
        patterns::checkKeys(pattern, name, {"period", "duty", "intensity", "ramp"});
        if (!pattern.contains("period")) throw std::invalid_argument("Pattern '" + name + "': give the 'period' between the starts of two bursts, in seconds");
        const double period = pattern.at("period").get<double>();
        const double duty = pattern.value("duty", 0.5);
        const double intensity = pattern.value("intensity", 3.0);
        const double ramp = pattern.value("ramp", 0.0);
        if (!(period > 0)) throw std::invalid_argument("Pattern '" + name + "': 'period' must be positive");
        if (!(duty > 0) || !(duty < 1))
            throw std::invalid_argument("Pattern '" + name + "': 'duty' (share of the period with the flood on) must be in ]0, 1[; a flood without gaps is the pattern 'ddos'");
        if (!(intensity > 0)) throw std::invalid_argument("Pattern '" + name + "': 'intensity' (load of a burst as a multiple of the capacity) must be positive");
        const double burst = duty * period;
        // The background load is integrated with the fluid step of the queue: a shorter burst or gap would be missed
        const double fluid_step = description.value("fluid_step", 0.01);
        if (burst < fluid_step || period - burst < fluid_step)
            throw std::invalid_argument("Pattern '" + name + "': bursts of " + std::to_string(burst) + " s and gaps of " + std::to_string(period - burst) +
                                        " s must last at least the 'fluid_step' of the queue (" + std::to_string(fluid_step) + " s)");
        if (!(ramp >= 0) || ramp > burst)
            throw std::invalid_argument("Pattern '" + name + "': 'ramp' must be between 0 and the length of a burst ('duty' x 'period' = " + std::to_string(burst) + " s)");
        if (std::isfinite(to) && (to - from) / period > patterns::kMaxBursts)
            throw std::invalid_argument("Pattern '" + name + "': at most " + std::to_string(patterns::kMaxBursts) + " bursts fit in a 'duration'; lengthen 'period', shorten " +
                                        "'duration', or leave 'duration' out and send the pattern 'clear' at the end");
        if (!std::isfinite(to) && from > now)
            throw std::invalid_argument("Pattern '" + name + "': a flood in bursts that starts later ('delay') needs a 'duration'");
        // As for ddos, the bursts start from the load of the queue itself and come back to it
        const double base = patterns::ownLoad(description, nominal, name, now);
        update["background_load"] = patterns::pulses(from, to, period, burst, ramp, intensity, base);
        update["_nominal"] = nominal;
    } else if (name == "stall") {
        patterns::checkKeys(pattern, name, {});
        if (!std::isfinite(to)) throw std::invalid_argument("Pattern 'stall': give the 'duration' of the interruption, in seconds");
        // The pause of the queue itself is recorded (none: null) and given back by "clear". The stall replaces the
        // pause of the queue at the command, whenever it starts: a pause of the queue still to come or in progress
        // would be lost, and the stall is refused until that pause is over
        if (!nominal.contains("pause")) {
            const bool own = description.contains("pause");
            if (own) {
                const auto& pause = description.at("pause");
                const double end = pause.is_object() && pause.contains("end") && pause.at("end").is_number() ? pause.at("end").get<double>()
                                                                                                             : std::numeric_limits<double>::infinity();
                if (!(end <= now))
                    throw std::invalid_argument("Pattern 'stall': a pause of this queue is to come or in progress until t = " + nlohmann::json(end).dump() +
                                                " s; a stall replaces the pause of the queue from the command on, so it is accepted once that pause is over: "
                                                "send it from then on, or remove the pause with an update");
            }
            nominal["pause"] = own ? description.at("pause") : nlohmann::json();
        }
        // The servers pause: what arrives waits in the buffer and is served from the end on (QueueDelayFunction.h)
        update["pause"] = {{"start", from}, {"end", to}};
        update["_nominal"] = nominal;
    } else if (name == "degraded_capacity") {
        patterns::checkKeys(pattern, name, {"factor", "extra_delay", "recovery"});
        const double recovery = patterns::recoveryOf(pattern, name, to);
        if (!pattern.contains("factor")) throw std::invalid_argument("Pattern 'degraded_capacity': give the 'factor' applied to the capacity (the link rate, or the service rate of a queue described by 'service_time'), e.g. 0.1");
        const double factor = pattern.at("factor").get<double>();
        if (!(factor > 0)) throw std::invalid_argument("Pattern 'degraded_capacity': 'factor' must be positive");
        if (!description.contains("link_rate_bps") && description.contains("service_time")) {
            // A queue described by its service time has no link rate: its service rate is scaled instead
            const double nominal_factor = patterns::nominalOf(description, "service_rate_factor", name, 1.0);
            nominal["service_rate_factor"] = nominal_factor;
            update["service_rate_factor"] = patterns::during(from, to, nominal_factor, nominal_factor * factor, recovery);
        } else {
            const double rate = patterns::nominalOf(description, "link_rate_bps", name, std::numeric_limits<double>::quiet_NaN());
            nominal["link_rate_bps"] = rate;
            update["link_rate_bps"] = patterns::during(from, to, rate, rate * factor, recovery);
        }
        if (pattern.contains("extra_delay")) {
            const double extra = pattern.at("extra_delay").get<double>();
            if (!(extra >= 0)) throw std::invalid_argument("Pattern 'degraded_capacity': 'extra_delay' must be non-negative");
            const double propagation = patterns::nominalOf(description, "propagation_delay", name, 0.0);
            nominal["propagation_delay"] = propagation;
            update["propagation_delay"] = patterns::during(from, to, propagation, propagation + extra, recovery);
        }
        update["_nominal"] = nominal;
    } else if (name == "latency") {
        patterns::checkKeys(pattern, name, {"extra_delay", "recovery"});
        const double recovery = patterns::recoveryOf(pattern, name, to);
        if (!pattern.contains("extra_delay")) throw std::invalid_argument("Pattern 'latency': give the 'extra_delay' in seconds");
        const double extra = pattern.at("extra_delay").get<double>();
        if (!(extra >= 0)) throw std::invalid_argument("Pattern 'latency': 'extra_delay' must be non-negative");
        const double propagation = patterns::nominalOf(description, "propagation_delay", name, 0.0);
        nominal["propagation_delay"] = propagation;
        update["propagation_delay"] = patterns::during(from, to, propagation, propagation + extra, recovery);
        update["_nominal"] = nominal;
    } else if (patterns::isDropPattern(name)) {
        throw std::invalid_argument("Pattern '" + name + "' makes an element lose messages: send it as \"drop_function\", not \"delay_function\"");
    } else {
        throw std::invalid_argument("Unknown delay pattern '" + name + "' (ddos, pulsed_flood, stall, degraded_capacity, latency, clear)");
    }
    // The pattern joins the list of those in force, in the place of those whose parameters it takes
    std::vector<std::string> sets;
    for (const auto& [key, value] : update.items()) {
        (void) value;
        if (key != "_nominal") sets.push_back(key);
    }
    nlohmann::json in_force = patterns::inForce(description, sets, now);
    nlohmann::json entry = {{"pattern", name}, {"from", from}, {"sets", sets}};
    if (std::isfinite(to)) entry["to"] = to;
    if (pattern.value("recovery", 0.0) > 0) entry["recovery"] = pattern.at("recovery");
    in_force.push_back(std::move(entry));
    update["_patterns"] = std::move(in_force);
    return update;
}

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::WindowedDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::WindowedDrop);
SER20_REGISTER_TYPE(ifm::CombinedDrop);
CHECK_SERIALIZABLE(ifm::CombinedDrop);

#endif // IFM_CONTINGENCY_PATTERNS_H
