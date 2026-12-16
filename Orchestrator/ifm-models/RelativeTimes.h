/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_RELATIVE_TIMES_H
#define IFM_RELATIVE_TIMES_H

#include <nlohmann/json.hpp>

#include <string>

/**
 * Times relative to the activation of a function.
 *
 * By default every time in a function description is a simulation time: the step of a TimeFunction, the start and end
 * of a ramp, the breakpoints of a linear or hold function, the phase of a periodic function, the
 * "first_transition_at" of an outage and the start and end of the "pause" of a queue. A trainer sending a live change_network_characteristics command rather thinks
 * "in 5 s, for 10 s". With "relative_times": true at the top of a delay or drop function, all those times are offsets
 * from the moment the function takes effect: the simulation time at which the command is applied (its t_start, or the
 * current time for an immediate command), or 0 for the cyber configuration file.
 *
 *   {"type": "outage_repair", "relative_times": true, "first_transition_at": 5,
 *    "up_duration": {"type": "exponential", "mean": 1e6}, "down_duration": {"type": "fixed", "value": 10}}
 *   {"type": "random", "relative_times": true, "value": {"type": "ramp", "start": 0, "end": 20, "from": 0, "to": 0.9}}
 *
 * Durations (means, sojourn times, delays) are never shifted, only instants.
 */
namespace ifm {

namespace detail {

inline void shiftNumber(nlohmann::json& j, const char* key, double origin) {
    if (j.contains(key) && j[key].is_number()) j[key] = j[key].get<double>() + origin;
}

inline void shiftInstants(nlohmann::json& j, double origin) {
    if (j.is_array()) {
        for (auto& element : j) shiftInstants(element, origin);
        return;
    }
    if (!j.is_object()) return;

    std::string type = j.contains("type") && j["type"].is_string() ? j["type"].get<std::string>() : "";
    if (type == "step") {
        shiftNumber(j, "time", origin);
        return;
    }
    if (type == "ramp") {
        shiftNumber(j, "start", origin);
        shiftNumber(j, "end", origin);
        return;
    }
    if (type == "linear" || type == "hold") {
        if (j.contains("times") && j["times"].is_array())
            for (auto& t : j["times"]) if (t.is_number()) t = t.get<double>() + origin;
        return;
    }
    if (type == "periodic") {
        j["phase"] = j.value("phase", 0.0) + origin;  // the pattern times are positions within the period
        return;
    }
    // Any other object (a function, a distribution): shift its own instants and recurse into its members
    shiftNumber(j, "first_transition_at", origin);
    for (auto& [key, value] : j.items()) {
        if (key == "first_transition_at") continue;
        if (key == "pause" && value.is_object()) {  // of a queue: {"start": t0, "end": t1}
            shiftNumber(value, "start", origin);
            shiftNumber(value, "end", origin);
            continue;
        }
        if (value.is_object() || value.is_array()) shiftInstants(value, origin);
    }
}

}  // namespace detail

/** The function description with its instants made absolute, if it asks for "relative_times"; unchanged otherwise. */
inline nlohmann::json resolveRelativeTimes(const nlohmann::json& config, double activation_time) {
    if (!config.is_object() || !config.value("relative_times", false)) return config;
    nlohmann::json resolved = config;
    resolved.erase("relative_times");
    detail::shiftInstants(resolved, activation_time);
    return resolved;
}

}  // namespace ifm

#endif // IFM_RELATIVE_TIMES_H
