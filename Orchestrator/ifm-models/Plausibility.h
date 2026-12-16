/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_PLAUSIBILITY_H
#define IFM_PLAUSIBILITY_H

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

/**
 * Plausibility check of a value: would a receiver that knows nothing of the grid accept it?
 *
 * The check is what "credible" and "non-credible" mean for the integrity functions (IntegrityFunctions.h): a credible
 * corrupted value passes it, a non-credible one fails it. It is a pure function of one value and of what is known
 * around it, so that a test, a tool or a receiver can call it too.
 *
 *   "plausibility": {"abs_tolerance": 0.5, "rel_tolerance": 0.02, "max_rate": 2.0, "min": 0.0, "max": 420.0}
 *
 * Every criterion is optional; one that is not given is not tested. A value is plausible when it passes all of:
 *   finite      the value is a finite number;
 *   quality     the quality information carried with the value does not say invalid;
 *   range       min <= value <= max;
 *   deviation   |value - true value| <= abs_tolerance + rel_tolerance * |true value| (given one tolerance, the other
 *               counts as 0);
 *   rate        |value - last value| <= max_rate * |time since the last value|, the last value being the one delivered
 *               before for the same signal. A step that the true value itself made is not held against the value: the
 *               test also passes when the value lies between the last value and the true value. Without a last value
 *               the test passes.
 * The true value is therefore always plausible unless it is out of the range or flagged invalid.
 *
 * A state (a boolean, a position) is judged on finite, quality and range only: a wrong but valid state is plausible.
 * A caller that does not know the true value (a receiver) gives NaN: the deviation is then not tested and the rate
 * test has no exception.
 */
namespace ifm {

struct Plausibility {
    bool tests_deviation = false;
    double abs_tolerance = 0.0;
    double rel_tolerance = 0.0;
    double max_rate = std::numeric_limits<double>::infinity();  // per second; infinite: not tested
    double min = -std::numeric_limits<double>::infinity();
    double max = std::numeric_limits<double>::infinity();

    bool testsRate() const { return std::isfinite(max_rate); }
    bool testsRange() const { return std::isfinite(min) || std::isfinite(max); }
    bool testsAnything() const { return tests_deviation || testsRate() || testsRange(); }

    /** Largest accepted distance to the true value. */
    double tolerance(double true_value) const { return abs_tolerance + rel_tolerance * std::fabs(true_value); }

    /** From the "plausibility" object of a function description; 'owner' names the function in the error messages. */
    static Plausibility fromJson(const nlohmann::json& j, const std::string& owner) {
        if (!j.is_object()) throw std::invalid_argument(owner + ": 'plausibility' must be an object (abs_tolerance, rel_tolerance, max_rate, min, max)");
        Plausibility p;
        for (const auto& [key, value] : j.items()) {
            if (key != "abs_tolerance" && key != "rel_tolerance" && key != "max_rate" && key != "min" && key != "max")
                throw std::invalid_argument(owner + ": unknown parameter '" + key + "' in 'plausibility' (abs_tolerance, rel_tolerance, max_rate, min, max)");
            if (!value.is_number()) throw std::invalid_argument(owner + ": '" + key + "' of 'plausibility' must be a number");
        }
        if (j.contains("abs_tolerance") || j.contains("rel_tolerance")) {
            p.tests_deviation = true;
            p.abs_tolerance = j.value("abs_tolerance", 0.0);
            p.rel_tolerance = j.value("rel_tolerance", 0.0);
            if (!(p.abs_tolerance >= 0) || !(p.rel_tolerance >= 0) || !std::isfinite(p.abs_tolerance) || !std::isfinite(p.rel_tolerance))
                throw std::invalid_argument(owner + ": 'abs_tolerance' and 'rel_tolerance' of 'plausibility' must be non-negative");
        }
        if (j.contains("max_rate")) {
            p.max_rate = j.at("max_rate").get<double>();
            if (!(p.max_rate >= 0) || !std::isfinite(p.max_rate)) throw std::invalid_argument(owner + ": 'max_rate' of 'plausibility' must be non-negative (per second)");
        }
        if (j.contains("min")) p.min = j.at("min").get<double>();
        if (j.contains("max")) p.max = j.at("max").get<double>();
        if (!(p.min <= p.max)) throw std::invalid_argument(owner + ": 'min' of 'plausibility' must not be above 'max'");
        return p;
    }

    nlohmann::json toJson() const {
        nlohmann::json j = nlohmann::json::object();
        if (tests_deviation) {
            j["abs_tolerance"] = abs_tolerance;
            j["rel_tolerance"] = rel_tolerance;
        }
        if (testsRate()) j["max_rate"] = max_rate;
        if (std::isfinite(min)) j["min"] = min;
        if (std::isfinite(max)) j["max"] = max;
        return j;
    }

    template<class Archive>
    void serialize(Archive& ar) {
        ar(tests_deviation, abs_tolerance, rel_tolerance, max_rate, min, max);
    }
};

/** One value and what is known around it. */
struct Observation {
    double value = 0.0;                                             // the value to judge
    double true_value = std::numeric_limits<double>::quiet_NaN();   // the value the source sent; NaN: not known
    bool is_state = false;         // a boolean or a position: judged on finite, quality and range only
    bool has_last = false;         // a value was delivered before for the same signal
    double last_value = 0.0;       // that value
    double elapsed = 0.0;          // seconds since it was delivered (the sign is ignored)
    bool invalid_quality = false;  // the quality information carried with the value says invalid
};

struct PlausibilityVerdict {
    bool finite = true;
    bool quality = true;
    bool range = true;
    bool deviation = true;
    bool rate = true;

    bool plausible() const { return finite && quality && range && deviation && rate; }
};

inline PlausibilityVerdict checkPlausibility(const Plausibility& check, const Observation& o) {
    PlausibilityVerdict verdict;
    verdict.finite = std::isfinite(o.value);
    verdict.quality = !o.invalid_quality;
    verdict.range = o.value >= check.min && o.value <= check.max;
    if (o.is_state) return verdict;
    const bool knows_truth = !std::isnan(o.true_value);
    if (check.tests_deviation && knows_truth) verdict.deviation = std::fabs(o.value - o.true_value) <= check.tolerance(o.true_value);
    if (check.testsRate() && o.has_last) {
        const double step = std::fabs(o.value - o.last_value);
        const bool towards_truth = knows_truth && o.value >= std::min(o.last_value, o.true_value) && o.value <= std::max(o.last_value, o.true_value);
        verdict.rate = step <= check.max_rate * std::fabs(o.elapsed) || towards_truth;
    }
    return verdict;
}

inline bool isPlausible(const Plausibility& check, const Observation& o) {
    return checkPlausibility(check, o).plausible();
}

}  // namespace ifm

#endif // IFM_PLAUSIBILITY_H
