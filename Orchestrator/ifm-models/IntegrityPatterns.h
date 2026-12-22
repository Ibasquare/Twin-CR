/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_INTEGRITY_PATTERNS_H
#define IFM_INTEGRITY_PATTERNS_H

#include "ContingencyPatterns.h"
#include "FunctionRegistry.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <tuple>

/**
 * Integrity contingencies of the ifm-models library: the patterns of ContingencyPatterns.h for the values that cross
 * an element.
 *
 * An integrity pattern is a named contingency with a few parameters, sent in the "corruption_functions" list of an
 * ordinary change_network_characteristics command:
 *
 *   "corruption_functions": [{"type": "pattern", "pattern": "frozen_values", "signals": ["SUB1_*"], "duration": 120}]
 *
 * It is laid over the corruption functions the element is configured with, which keep running, and ends by itself:
 * 'delay' seconds after the command takes effect, for 'duration' seconds (no duration: until
 * {"type": "pattern", "pattern": "clear"}). Each pattern is one integrity function (IntegrityFunctions.h) with its
 * window; the element keeps it apart from its own functions.
 *
 *   falsified_values  one of 'bias' (added to the values; with "relative": true, as a fraction of their magnitude),
 *                     'gain' (the values are multiplied by it) or 'value' (replaces them)
 *   frozen_values     each signal keeps the first value it shows in the window
 *   replayed_values   the values of the first 'record' seconds are played again in a loop ('max_samples' values kept
 *                     per signal)
 *   sensor_drift      a bias that grows by 'rate' per second, up to 'cap' in magnitude ("relative": true: fractions
 *                     of the magnitude of the value)
 *   noisy_values      Gaussian noise of deviation 'stddev' ("relative": true: a fraction of the magnitude of the value)
 *   wrong_states      another valid state; with "credibility": "non_credible" and the valid positions in "plausibility",
 *                     a position that does not exist ('value', by default the first one after the valid positions);
 *                     with the valid positions in 'positions' (no check), another valid state, non-credible if asked
 *   bad_quality       the validity carried with the messages: 'validity' "invalid" (the default) or "questionable";
 *                     the values are not changed. Alias: invalid_quality.
 *   clear             ends every integrity contingency of the element, at once: it takes no parameter
 *
 * Every pattern but clear takes 'delay', 'duration' and the selection keys of the integrity functions ('signals',
 * 'topics', 'kinds', 'share', 'selection_seed', 'max_signals'), and all but clear their 'credibility' and, but
 * bad_quality, their 'plausibility'. "credibility": "non_credible" without "plausibility" marks the messages that the
 * contingency changes as non-credible and leaves their values as the effect gives them (IntegrityFunctions.h).
 */
namespace ifm {

struct IntegrityPattern {
    std::string name;
    bool clear = false;
    nlohmann::json function;  // the integrity function that the contingency is, its window in simulation times
    double from = 0.0;
    double to = patterns::kForever;
};

namespace integrity_patterns {

inline constexpr const char* kNames = "falsified_values, frozen_values, replayed_values, sensor_drift, noisy_values, wrong_states, bad_quality, forged_messages, clear";
inline constexpr std::initializer_list<const char*> kSelectionKeys = {"signals", "topics", "kinds", "share", "selection_seed", "max_signals"};
inline constexpr std::initializer_list<const char*> kCredibilityKeys = {"credibility", "plausibility"};

[[noreturn]] inline void fail(const std::string& name, const std::string& what) {
    throw std::invalid_argument("Pattern '" + name + "': " + what);
}

/** Refuses a key that the pattern does not take, with the list of those it takes: 'own', then the keys it shares with the functions. */
inline void checkKeys(const nlohmann::json& pattern, const std::string& name, std::initializer_list<const char*> own, bool takes_credibility = true) {
    const auto among = [](const std::string& key, std::initializer_list<const char*> keys) {
        for (const char* k : keys)
            if (key == k) return true;
        return false;
    };
    for (const auto& [key, value] : pattern.items()) {
        (void) value;
        if (among(key, {"type", "pattern", "delay", "duration"}) || among(key, own) || among(key, kSelectionKeys)) continue;
        if (takes_credibility && among(key, kCredibilityKeys)) continue;
        std::string list = "delay, duration";
        for (const char* k : own) list += std::string(", ") + k;
        for (const char* k : kSelectionKeys) list += std::string(", ") + k;
        if (takes_credibility)
            for (const char* k : kCredibilityKeys) list += std::string(", ") + k;
        fail(name, "unknown parameter '" + key + "' (" + list + ")");
    }
}

/** The clear takes no key: it ends every contingency of the element, at the moment the command takes effect. */
inline void checkClear(const nlohmann::json& pattern) {
    for (const auto& [key, value] : pattern.items()) {
        (void) value;
        if (key == "type" || key == "pattern") continue;
        if (key == "delay" || key == "duration") {
            fail("clear", "'" + key + "' is not taken: the clear acts at once, when the command takes effect. A contingency that ends by itself "
                          "is sent with a \"duration\"; a clear for later is a command of that time (\"t_start\")");
        }
        fail("clear", "unknown parameter '" + key + "': the clear takes no parameter");
    }
}

inline double numberOf(const nlohmann::json& pattern, const char* key, const std::string& name) {
    if (!pattern.at(key).is_number()) fail(name, std::string("'") + key + "' must be a number");
    return pattern.at(key).get<double>();
}

inline void copyKeys(const nlohmann::json& pattern, nlohmann::json& function, std::initializer_list<const char*> keys) {
    for (const char* key : keys)
        if (pattern.contains(key)) function[key] = pattern.at(key);
}

}  // namespace integrity_patterns

/**
 * Translate an integrity pattern applied at 'now' into the description of an integrity function active on [from, to).
 * The keys the pattern shares with the function are checked by the function, which is built with the name of the
 * pattern as its owner (IntegrityFunction::fromJson).
 */
inline IntegrityPattern expandIntegrityPattern(const nlohmann::json& pattern, double now) {
    using namespace integrity_patterns;
    IntegrityPattern p;
    p.name = patterns::nameOf(pattern);
    if (p.name == "clear") {
        checkClear(pattern);
        p.clear = true;
        return p;
    }
    const std::string credibility = pattern.contains("credibility") && pattern.at("credibility").is_string() ? pattern.at("credibility").get<std::string>() : "";
    nlohmann::json& f = p.function;
    if (p.name == "falsified_values") {
        checkKeys(pattern, p.name, {"bias", "gain", "value", "relative"});
        const int given = int(pattern.contains("bias")) + int(pattern.contains("gain")) + int(pattern.contains("value"));
        if (given == 0) fail(p.name, "give one of 'bias', 'gain' or 'value' (what is added to the values, what they are multiplied by, what replaces them)");
        if (given > 1) fail(p.name, "give one of 'bias', 'gain' or 'value', not several");
        if (pattern.contains("relative") && !pattern.contains("bias")) fail(p.name, "'relative' goes with 'bias' (the bias is then a fraction of the magnitude of the value)");
        if (pattern.contains("bias")) {
            f = {{"type", "bias"}, {"value", numberOf(pattern, "bias", p.name)}};
            copyKeys(pattern, f, {"relative"});
        } else if (pattern.contains("gain")) {
            f = {{"type", "gain"}, {"factor", numberOf(pattern, "gain", p.name)}};
        } else {
            f = {{"type", "constant"}, {"value", numberOf(pattern, "value", p.name)}};
        }
    } else if (p.name == "frozen_values" || p.name == "replayed_values") {
        if (credibility == "non_credible" && pattern.contains("plausibility"))
            throw std::invalid_argument("Pattern '" + p.name + "' cannot be \"non_credible\" with a 'plausibility': it delivers values that were true and pass the "
                                        "check; use falsified_values, wrong_states or bad_quality, or leave 'plausibility' out for messages that only fail the "
                                        "verification of their protection");
        if (p.name == "frozen_values") {
            checkKeys(pattern, p.name, {});
            f = {{"type", "frozen"}};
        } else {
            checkKeys(pattern, p.name, {"record", "max_samples"});
            if (!pattern.contains("record")) fail(p.name, "give 'record' (the seconds recorded at the start, then played again in a loop)");
            if (!(numberOf(pattern, "record", p.name) > 0)) fail(p.name, "'record' must be positive (the seconds recorded at the start, then played again in a loop)");
            f = {{"type", "replay"}};
            copyKeys(pattern, f, {"record", "max_samples"});
        }
    } else if (p.name == "sensor_drift") {
        checkKeys(pattern, p.name, {"rate", "cap", "relative"});
        if (!pattern.contains("rate")) fail(p.name, "give 'rate' (what the bias grows by per second)");
        f = {{"type", "drift"}, {"rate", numberOf(pattern, "rate", p.name)}};
        copyKeys(pattern, f, {"cap", "relative"});
    } else if (p.name == "noisy_values") {
        checkKeys(pattern, p.name, {"stddev", "relative"});
        if (!pattern.contains("stddev")) fail(p.name, "give 'stddev' (the deviation of the noise)");
        f = {{"type", "noise"}, {"stddev", numberOf(pattern, "stddev", p.name)}};
        copyKeys(pattern, f, {"relative"});
    } else if (p.name == "wrong_states") {
        checkKeys(pattern, p.name, {"value", "positions"});
        if (credibility == "non_credible" && pattern.contains("plausibility")) {
            // A state that fails the check of a receiver is a position that does not exist
            f = {{"type", "invalid_state"}};
            copyKeys(pattern, f, {"value"});
        } else {
            if (pattern.contains("value"))
                fail(p.name, "'value' is the position delivered with \"credibility\": \"non_credible\" and the valid positions in 'plausibility' (a position that does not exist)");
            f = {{"type", "wrong_state"}};
        }
        copyKeys(pattern, f, {"positions"});
    } else if (p.name == "bad_quality" || p.name == "invalid_quality") {
        checkKeys(pattern, p.name, {"validity", "credibility"}, false);  // no plausibility: the validity says it
        const nlohmann::json validity = pattern.value("validity", nlohmann::json("invalid"));
        if (validity != "invalid" && validity != "questionable") fail(p.name, "'validity' must be \"invalid\" or \"questionable\"");
        f = {{"type", "quality"}, {"validity", validity}};
    } else if (patterns::isDropPattern(p.name)) {
        throw std::invalid_argument("Pattern '" + p.name + "' loses messages: send it as \"drop_function\", not in \"corruption_functions\"");
    } else if (patterns::isQueuePattern(p.name)) {
        throw std::invalid_argument("Pattern '" + p.name + "' acts on the queue of an element: send it as \"delay_function\", not in \"corruption_functions\"");
    } else if (CorruptionFunctionRegistry::get().has(p.name)) {
        throw std::invalid_argument("'" + p.name + "' is a corruption function, not a pattern: write it as {\"type\": \"" + p.name + "\", ...} in \"corruption_functions\"");
    } else {
        throw std::invalid_argument("Unknown integrity pattern '" + p.name + "' (" + kNames + ")");
    }
    copyKeys(pattern, f, kSelectionKeys);
    copyKeys(pattern, f, {"plausibility"});
    copyKeys(pattern, f, {"credibility"});  // a non-credible invalid_state fails the check by nature: its values are those without it
    // The window, counted from the moment the command takes effect
    std::tie(p.from, p.to) = patterns::windowOf(pattern, p.name, now);
    f["start"] = p.from;
    if (std::isfinite(p.to)) f["duration"] = pattern.at("duration");
    return p;
}

}  // namespace ifm

#endif // IFM_INTEGRITY_PATTERNS_H
