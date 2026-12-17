/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef STOCHASTIC_PROCESSES_H
#define STOCHASTIC_PROCESSES_H

/**
 * Stochastic building blocks of the ifm-models library.
 *
 * Everything in this header depends only on the standard library, nlohmann::json, ser20 and the core's Seeding.h,
 * so it can be unit-tested without the orchestrator. StochasticDelayFunctions.h and StochasticDropFunctions.h wrap
 * these classes into IFM functions.
 *
 * Design rules (see docs/orchestrator/ifm_stochastic_processes.md):
 *  - every random stream is seeded from (global seed, element name, stream id) with a stable hash, so a run
 *    is reproducible with the same standard library (the std:: distributions differ between implementations);
 *  - every scalar parameter may be a function of simulation time (TimeFunction), so a contingency is a
 *    trajectory (onset, plateau, recovery) rather than a step pushed by the Game Master;
 *  - processes with memory (Gilbert-Elliott loss, outage/repair) are advanced lazily to the time of the
 *    message that crosses them, which keeps the per-message cost O(1) and the result independent of
 *    wall-clock pacing;
 *  - all state, including RNG state, is serialisable so that a dump can be replayed bit for bit.
 */

#include "InMemoryCopy.h"
#include "Seeding.h"

#include <nlohmann/json.hpp>
#include <ser20/ser20.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ifm {

// Seeding (fnv1a64, splitmix64, deriveSeed) is part of the core interface: Seeding.h

using Rng = std::mt19937_64;

/** Serialise a standard RNG through its stream operators (exact state, implementation-defined text). */
template <class Archive, class Engine>
void saveEngine(Archive& ar, const Engine& rng) {
    if (ifm::copyEngineInMemory(ar, const_cast<Engine&>(rng))) return;  // a copy in memory: the raw bytes
    std::ostringstream oss;
    oss << rng;
    std::string state = oss.str();
    ar(state);
}

template <class Archive, class Engine>
void loadEngine(Archive& ar, Engine& rng) {
    if (ifm::copyEngineInMemory(ar, rng)) return;
    std::string state;
    ar(state);
    std::istringstream iss(state);
    iss >> rng;
}

/** Same, usable from a single serialize() function (classes deriving from a type with serialize() cannot split save/load). */
template <class Archive, class Engine>
void serializeEngine(Archive& ar, Engine& rng) {
    if constexpr (Archive::is_saving::value) {
        saveEngine(ar, rng);
    } else {
        loadEngine(ar, rng);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// TimeFunction: a scalar parameter that may depend on simulation time
// ---------------------------------------------------------------------------------------------------------------------

/**
 * JSON forms accepted by TimeFunction::fromJson:
 *   3.0                                                        constant
 *   {"type": "step", "time": 10, "before": 0.0, "after": 0.5}  step at t=10
 *   {"type": "ramp", "start": 10, "end": 20, "from": 0, "to": 1} linear ramp, clamped outside [start, end]
 *   {"type": "linear", "times": [...], "values": [...]}        piecewise linear through the points, clamped outside
 *   {"type": "hold", "times": [t1..tn], "values": [v0..vn]}    piecewise constant, value v_i on [t_i, t_{i+1})
 *   {"type": "periodic", "period": P, "phase": 0, "interpolation": "linear"|"hold", "times": [...], "values": [...]}
 *                                                              the linear/hold pattern repeated with period P
 */
class TimeFunction {
    public:
        enum class Kind : int32_t { Constant = 0, Linear = 1, Hold = 2 };

        TimeFunction() = default;
        explicit TimeFunction(double constant) : kind_(Kind::Constant), values_{constant} {}

        static TimeFunction constant(double value) { return TimeFunction(value); }

        static TimeFunction linear(std::vector<double> times, std::vector<double> values) {
            TimeFunction f;
            f.kind_ = Kind::Linear;
            f.setPoints(std::move(times), std::move(values), 0);
            return f;
        }

        static TimeFunction hold(std::vector<double> times, std::vector<double> values) {
            TimeFunction f;
            f.kind_ = Kind::Hold;
            f.setPoints(std::move(times), std::move(values), 1);
            return f;
        }

        static TimeFunction step(double time, double before, double after) {
            return hold({time}, {before, after});
        }

        static TimeFunction ramp(double start, double end, double from, double to) {
            if (end <= start) throw std::invalid_argument("TimeFunction ramp: 'end' must be greater than 'start'");
            return linear({start, end}, {from, to});
        }

        TimeFunction& makePeriodic(double period, double phase = 0.0) {
            if (period <= 0) throw std::invalid_argument("TimeFunction: 'period' must be positive");
            period_ = period;
            phase_ = phase;
            return *this;
        }

        static TimeFunction fromJson(const nlohmann::json& j) {
            if (j.is_number()) return TimeFunction(j.get<double>());
            if (!j.is_object()) throw std::invalid_argument("TimeFunction: expected a number or an object, got " + j.dump());

            std::string type = j.at("type").get<std::string>();
            TimeFunction f;
            if (type == "constant") {
                f = TimeFunction(j.at("value").get<double>());
            } else if (type == "step") {
                f = step(j.at("time").get<double>(), j.at("before").get<double>(), j.at("after").get<double>());
            } else if (type == "ramp") {
                f = ramp(j.at("start").get<double>(), j.at("end").get<double>(), j.at("from").get<double>(), j.at("to").get<double>());
            } else if (type == "linear") {
                f = linear(j.at("times").get<std::vector<double>>(), j.at("values").get<std::vector<double>>());
            } else if (type == "hold") {
                f = hold(j.at("times").get<std::vector<double>>(), j.at("values").get<std::vector<double>>());
            } else if (type == "periodic") {
                std::string interpolation = j.value("interpolation", std::string("linear"));
                auto times = j.at("times").get<std::vector<double>>();
                auto values = j.at("values").get<std::vector<double>>();
                f = interpolation == "hold" ? hold(times, values) : linear(times, values);
                f.makePeriodic(j.at("period").get<double>(), j.value("phase", 0.0));
            } else {
                throw std::invalid_argument("TimeFunction: unknown type '" + type + "'");
            }
            return f;
        }

        nlohmann::json toJson() const {
            if (kind_ == Kind::Constant) return values_[0];
            nlohmann::json j = {{"times", times_}, {"values", values_}};
            if (period_ > 0) {
                j["type"] = "periodic";
                j["period"] = period_;
                j["phase"] = phase_;
                j["interpolation"] = kind_ == Kind::Hold ? "hold" : "linear";
            } else {
                j["type"] = kind_ == Kind::Hold ? "hold" : "linear";
            }
            return j;
        }

        bool isConstant() const { return kind_ == Kind::Constant; }

        double operator()(double t) const {
            if (kind_ == Kind::Constant) return values_[0];
            if (period_ > 0) {
                t = std::fmod(t - phase_, period_);
                if (t < 0) t += period_;
            }
            // Index of the first breakpoint strictly greater than t
            auto it = std::upper_bound(times_.begin(), times_.end(), t);
            size_t idx = static_cast<size_t>(it - times_.begin());
            if (kind_ == Kind::Hold) {
                return values_[idx];  // values_.size() == times_.size() + 1
            }
            if (idx == 0) return values_.front();
            if (idx == times_.size()) return values_.back();
            double t0 = times_[idx - 1], t1 = times_[idx];
            double v0 = values_[idx - 1], v1 = values_[idx];
            return v0 + (v1 - v0) * (t - t0) / (t1 - t0);
        }

        /** Largest value the function can take (used for sanity checks such as 'drop rate <= 1'). */
        double maxValue() const { return *std::max_element(values_.begin(), values_.end()); }
        double minValue() const { return *std::min_element(values_.begin(), values_.end()); }

        /** Instant after which the function no longer changes (never, for a periodic one). */
        double settledAfter() const {
            if (kind_ == Kind::Constant || times_.empty()) return -std::numeric_limits<double>::infinity();
            if (period_ > 0) return std::numeric_limits<double>::infinity();
            return times_.back();
        }
        /** Its value from settledAfter() on. */
        double finalValue() const { return values_.back(); }

        template<class Archive>
        void serialize(Archive& ar) {
            int32_t kind = static_cast<int32_t>(kind_);
            ar(kind, times_, values_, period_, phase_);
            kind_ = static_cast<Kind>(kind);
        }

    private:
        void setPoints(std::vector<double> times, std::vector<double> values, size_t extra_values) {
            if (times.empty()) throw std::invalid_argument("TimeFunction: 'times' must not be empty");
            if (values.size() != times.size() + extra_values)
                throw std::invalid_argument("TimeFunction: expected " + std::to_string(times.size() + extra_values) + " values for " + std::to_string(times.size()) + " times");
            if (!std::is_sorted(times.begin(), times.end())) throw std::invalid_argument("TimeFunction: 'times' must be sorted");
            times_ = std::move(times);
            values_ = std::move(values);
        }

        Kind kind_ = Kind::Constant;
        std::vector<double> times_;
        std::vector<double> values_{0.0};
        double period_ = 0.0;
        double phase_ = 0.0;
};

// ---------------------------------------------------------------------------------------------------------------------
// ShiftedDistribution: a non-negative random duration with physically meaningful, time-varying parameters
// ---------------------------------------------------------------------------------------------------------------------

/**
 * JSON forms (every numeric field accepts a TimeFunction):
 *   {"type": "fixed",       "value": 0.1}
 *   {"type": "gauss",       "mean": 0.1, "stddev": 0.02, "min": 0.0}            truncated (clamped) at 'min'
 *   {"type": "lognormal",   "mean": 0.1, "stddev": 0.05, "shift": 0.0}          mean/stddev of the duration itself
 *   {"type": "gamma",       "mean": 0.1, "stddev": 0.05, "shift": 0.0}
 *   {"type": "exponential", "mean": 0.1, "shift": 0.0}
 *   {"type": "uniform",     "min": 0.05, "max": 0.15}
 *   {"type": "pareto",      "scale": 0.05, "alpha": 2.5, "shift": 0.0}          heavy tail, mean finite for alpha > 1
 *   {"type": "weibull",     "scale": 100, "shape": 1.5, "shift": 0.0}           (durations of outages / repairs)
 */
class ShiftedDistribution {
    public:
        enum class Kind : int32_t { Fixed = 0, Gaussian = 1, Lognormal = 2, Gamma = 3, Exponential = 4, Uniform = 5, Pareto = 6, Weibull = 7 };

        ShiftedDistribution() = default;

        static ShiftedDistribution fixed(double value) {
            ShiftedDistribution d;
            d.kind_ = Kind::Fixed;
            d.a_ = TimeFunction(value);
            return d;
        }

        static ShiftedDistribution exponential(double mean, double shift = 0.0) {
            ShiftedDistribution d;
            d.kind_ = Kind::Exponential;
            d.a_ = TimeFunction(mean);
            d.shift_ = TimeFunction(shift);
            return d;
        }

        static ShiftedDistribution lognormal(double mean, double stddev, double shift = 0.0) {
            ShiftedDistribution d;
            d.kind_ = Kind::Lognormal;
            d.a_ = TimeFunction(mean);
            d.b_ = TimeFunction(stddev);
            d.shift_ = TimeFunction(shift);
            return d;
        }

        static ShiftedDistribution gaussian(double mean, double stddev, double min = 0.0) {
            ShiftedDistribution d;
            d.kind_ = Kind::Gaussian;
            d.a_ = TimeFunction(mean);
            d.b_ = TimeFunction(stddev);
            d.shift_ = TimeFunction(min);
            return d;
        }

        static ShiftedDistribution fromJson(const nlohmann::json& j) {
            if (j.is_number()) return fixed(j.get<double>());
            if (!j.is_object()) throw std::invalid_argument("Distribution: expected a number or an object, got " + j.dump());
            std::string type = j.at("type").get<std::string>();
            ShiftedDistribution d;
            auto tf = [&j](const char* key) { return TimeFunction::fromJson(j.at(key)); };
            auto tf_or = [&j](const char* key, double def) { return j.contains(key) ? TimeFunction::fromJson(j.at(key)) : TimeFunction(def); };

            if (type == "fixed") {
                d.kind_ = Kind::Fixed;
                d.a_ = tf("value");
            } else if (type == "gauss" || type == "normal") {
                d.kind_ = Kind::Gaussian;
                d.a_ = tf("mean");
                d.b_ = tf("stddev");
                d.shift_ = tf_or("min", 0.0);
            } else if (type == "lognormal") {
                d.kind_ = Kind::Lognormal;
                d.a_ = tf("mean");
                d.b_ = tf("stddev");
                d.shift_ = tf_or("shift", 0.0);
            } else if (type == "gamma") {
                d.kind_ = Kind::Gamma;
                d.a_ = tf("mean");
                d.b_ = tf("stddev");
                d.shift_ = tf_or("shift", 0.0);
            } else if (type == "exponential") {
                d.kind_ = Kind::Exponential;
                d.a_ = tf("mean");
                d.shift_ = tf_or("shift", 0.0);
            } else if (type == "uniform") {
                d.kind_ = Kind::Uniform;
                d.a_ = tf("min");
                d.b_ = tf("max");
            } else if (type == "pareto") {
                d.kind_ = Kind::Pareto;
                d.a_ = tf("scale");
                d.b_ = tf("alpha");
                d.shift_ = tf_or("shift", 0.0);
            } else if (type == "weibull") {
                d.kind_ = Kind::Weibull;
                d.a_ = tf("scale");
                d.b_ = tf("shape");
                d.shift_ = tf_or("shift", 0.0);
            } else {
                throw std::invalid_argument("Distribution: unknown type '" + type + "'");
            }
            d.validate();
            return d;
        }

        nlohmann::json toJson() const {
            switch (kind_) {
                case Kind::Fixed: return {{"type", "fixed"}, {"value", a_.toJson()}};
                case Kind::Gaussian: return {{"type", "gauss"}, {"mean", a_.toJson()}, {"stddev", b_.toJson()}, {"min", shift_.toJson()}};
                case Kind::Lognormal: return {{"type", "lognormal"}, {"mean", a_.toJson()}, {"stddev", b_.toJson()}, {"shift", shift_.toJson()}};
                case Kind::Gamma: return {{"type", "gamma"}, {"mean", a_.toJson()}, {"stddev", b_.toJson()}, {"shift", shift_.toJson()}};
                case Kind::Exponential: return {{"type", "exponential"}, {"mean", a_.toJson()}, {"shift", shift_.toJson()}};
                case Kind::Uniform: return {{"type", "uniform"}, {"min", a_.toJson()}, {"max", b_.toJson()}};
                case Kind::Pareto: return {{"type", "pareto"}, {"scale", a_.toJson()}, {"alpha", b_.toJson()}, {"shift", shift_.toJson()}};
                case Kind::Weibull: return {{"type", "weibull"}, {"scale", a_.toJson()}, {"shape", b_.toJson()}, {"shift", shift_.toJson()}};
            }
            return {};
        }

        Kind kind() const { return kind_; }
        bool isDeterministic() const { return kind_ == Kind::Fixed; }
        /** The mean, when this is an exponential distribution with a constant mean and no shift. */
        std::optional<double> plainExponentialMean() const {
            if (kind_ != Kind::Exponential || !a_.isConstant() || !shift_.isConstant() || shift_(0.0) != 0.0) return std::nullopt;
            return a_(0.0);
        }

        /** Draw a duration at simulation time t. Never returns a value below shift/min (or below 0 for uniform). */
        template <class Engine>
        double sample(Engine& rng, double t) const {
            double a = a_(t);
            double b = b_(t);
            double shift = shift_(t);
            switch (kind_) {
                case Kind::Fixed:
                    return a;
                case Kind::Gaussian: {
                    if (b <= 0) return std::max(shift, a);  // std::normal_distribution requires stddev > 0
                    std::normal_distribution<double> dist(a, b);
                    return std::max(shift, dist(rng));
                }
                case Kind::Lognormal: {
                    if (a <= 0) return shift;
                    if (b <= 0) return shift + a;  // std::lognormal_distribution requires s > 0
                    double sigma2 = std::log(1.0 + (b * b) / (a * a));
                    double mu = std::log(a) - 0.5 * sigma2;
                    std::lognormal_distribution<double> dist(mu, std::sqrt(sigma2));
                    return shift + dist(rng);
                }
                case Kind::Gamma: {
                    if (a <= 0) return shift;
                    if (b <= 0) return shift + a;
                    double k = (a * a) / (b * b);
                    double theta = (b * b) / a;
                    std::gamma_distribution<double> dist(k, theta);
                    return shift + dist(rng);
                }
                case Kind::Exponential: {
                    if (a <= 0) return shift;
                    std::exponential_distribution<double> dist(1.0 / a);
                    return shift + dist(rng);
                }
                case Kind::Uniform: {
                    if (b <= a) return a;  // empty interval (a time-varying max may cross min): the constant
                    std::uniform_real_distribution<double> dist(a, b);
                    return dist(rng);
                }
                case Kind::Pareto: {
                    std::uniform_real_distribution<double> u(0.0, 1.0);
                    double x = 1.0 - u(rng);  // in (0, 1]
                    return shift + a * std::pow(x, -1.0 / b);
                }
                case Kind::Weibull: {
                    std::weibull_distribution<double> dist(b, a);
                    return shift + dist(rng);
                }
            }
            return shift;
        }

        /** Expected value at time t (infinite for a Pareto with alpha <= 1). Gaussian ignores the truncation. */
        double mean(double t) const {
            double a = a_(t), b = b_(t), shift = shift_(t);
            switch (kind_) {
                case Kind::Fixed: return a;
                case Kind::Gaussian: return a;
                case Kind::Lognormal: return shift + a;
                case Kind::Gamma: return shift + a;
                case Kind::Exponential: return shift + a;
                case Kind::Uniform: return 0.5 * (a + b);
                case Kind::Pareto: return b > 1 ? shift + a * b / (b - 1) : std::numeric_limits<double>::infinity();
                case Kind::Weibull: return shift + a * std::tgamma(1.0 + 1.0 / b);
            }
            return shift;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            int32_t kind = static_cast<int32_t>(kind_);
            ar(kind, a_, b_, shift_);
            kind_ = static_cast<Kind>(kind);
        }

    private:
        void validate() const {
            switch (kind_) {
                case Kind::Fixed:
                    if (a_.minValue() < 0) throw std::invalid_argument("Distribution 'fixed': value must be non-negative");
                    break;
                case Kind::Gaussian:
                    if (b_.minValue() < 0) throw std::invalid_argument("Distribution 'gauss': stddev must be non-negative");
                    break;
                case Kind::Lognormal:
                case Kind::Gamma:
                    if (a_.minValue() < 0 || b_.minValue() < 0) throw std::invalid_argument("Distribution: mean and stddev must be non-negative");
                    break;
                case Kind::Exponential:
                    if (a_.minValue() < 0) throw std::invalid_argument("Distribution 'exponential': mean must be non-negative");
                    break;
                case Kind::Uniform:
                    if (a_.minValue() < 0) throw std::invalid_argument("Distribution 'uniform': min must be non-negative");
                    if (a_.isConstant() && b_.isConstant() && b_(0.0) < a_(0.0))
                        throw std::invalid_argument("Distribution 'uniform': max must not be below min");
                    break;
                case Kind::Pareto:
                    if (a_.minValue() <= 0 || b_.minValue() <= 0) throw std::invalid_argument("Distribution 'pareto': scale and alpha must be positive");
                    break;
                case Kind::Weibull:
                    if (a_.minValue() <= 0 || b_.minValue() <= 0) throw std::invalid_argument("Distribution 'weibull': scale and shape must be positive");
                    break;
            }
            if (shift_.minValue() < 0) throw std::invalid_argument("Distribution: shift/min must be non-negative");
        }

        Kind kind_ = Kind::Fixed;
        TimeFunction a_{0.0};
        TimeFunction b_{0.0};
        TimeFunction shift_{0.0};
};

// ---------------------------------------------------------------------------------------------------------------------
// FifoGuard: a channel that preserves message order
// ---------------------------------------------------------------------------------------------------------------------

/**
 * Keeps the departure time of the last message that crossed an element. A FIFO channel cannot deliver a message
 * before the one that entered it earlier, so a jittered delay is raised to the previous departure time when needed.
 * This is the composition rule "a FIFO path never reorders": enforcing it on every element enforces it on the path.
 */
class FifoGuard {
    public:
        double enforce(double time_received) {
            if (time_received < last_departure_) time_received = last_departure_;
            last_departure_ = time_received;
            return time_received;
        }

        double lastDeparture() const { return last_departure_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(last_departure_);
        }

    private:
        double last_departure_ = -std::numeric_limits<double>::infinity();
};

// ---------------------------------------------------------------------------------------------------------------------
// TwoStateTrajectory: lazily drawn trajectory of a two-state process, queryable at non-monotonic times
// ---------------------------------------------------------------------------------------------------------------------

/**
 * Messages reach an element at their own arrival time, which is not monotonic across messages (two paths with
 * different delays, look-ahead of a message delayed by upstream elements). The trajectory therefore keeps the
 * transitions it has drawn so far, so that the state at any time after the committed time can be answered
 * consistently, and only forgets transitions older than 'history_window' seconds before the latest query.
 */
class TwoStateTrajectory {
    public:
        TwoStateTrajectory() = default;
        TwoStateTrajectory(bool initial_state, double start_time, double first_transition)
            : committed_state_(initial_state), committed_time_(start_time), next_transition_(first_transition), latest_query_(start_time) {}

        /**
         * State at time t. 'draw_sojourn(state)' returns the duration of a sojourn in 'state'; it is called for every
         * transition that has to be drawn to reach t.
         */
        template <class DrawSojourn>
        bool stateAt(double t, DrawSojourn&& draw_sojourn) {
            size_t drawn = 0;
            while (next_transition_ <= t) {
                transitions_.push_back(next_transition_);
                // A sojourn shorter than kMinSojourn has no meaning for the IFM and could stall the loop (adding a
                // tiny duration to a large time is a no-op in floating point), so it is floored.
                double sojourn = std::max(draw_sojourn(lastDrawnState()), kMinSojourn);
                next_transition_ = std::max(next_transition_ + sojourn, std::nextafter(next_transition_, std::numeric_limits<double>::infinity()));
                if (++drawn > kMaxTransitionsPerQuery)
                    throw std::runtime_error("TwoStateTrajectory: more than " + std::to_string(kMaxTransitionsPerQuery) + " transitions needed to reach t=" + std::to_string(t) + "; sojourn durations are too short");
            }
            if (t > latest_query_) {
                latest_query_ = t;
                forgetBefore(t - history_window_);
            }
            size_t n = static_cast<size_t>(std::upper_bound(transitions_.begin(), transitions_.end(), t) - transitions_.begin());
            return committed_state_ ^ static_cast<bool>(n & 1);
        }

        /** State after the last transition drawn so far (the state the process is in at next_transition_ - epsilon). */
        bool lastDrawnState() const { return committed_state_ ^ static_cast<bool>(transitions_.size() & 1); }

        /** First transition strictly after t among the ones drawn, or the next undrawn one. */
        double nextTransitionAfter(double t) const {
            auto it = std::upper_bound(transitions_.begin(), transitions_.end(), t);
            return it != transitions_.end() ? *it : next_transition_;
        }

        double nextUndrawnTransition() const { return next_transition_; }
        double committedTime() const { return committed_time_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(committed_state_, committed_time_, transitions_, next_transition_, latest_query_, history_window_);
        }

    private:
        void forgetBefore(double t) {
            auto it = std::upper_bound(transitions_.begin(), transitions_.end(), t);
            size_t n = static_cast<size_t>(it - transitions_.begin());
            if (n == 0) return;
            committed_state_ ^= static_cast<bool>(n & 1);
            committed_time_ = transitions_[n - 1];
            transitions_.erase(transitions_.begin(), it);
        }

        bool committed_state_ = false;
        double committed_time_ = 0.0;
        std::vector<double> transitions_;  // sorted, all > committed_time_
        double next_transition_ = std::numeric_limits<double>::infinity();
        double latest_query_ = 0.0;
        double history_window_ = 60.0;

    public:
        static constexpr double kMinSojourn = 1e-4;              // seconds; bounds the history to 60 s / 1e-4 = 600 000 entries
        static constexpr size_t kMaxTransitionsPerQuery = 10'000'000;
};

// ---------------------------------------------------------------------------------------------------------------------
// GilbertElliottProcess: bursty loss as a two-state continuous-time Markov chain
// ---------------------------------------------------------------------------------------------------------------------

/**
 * Two states, GOOD and BAD, with exponential sojourn times of means 'mean_good_duration' and 'mean_bad_duration'
 * (seconds). Each message is lost with probability p_good(t) in GOOD and p_bad(t) in BAD. The classical
 * Gilbert model is p_good = 0, p_bad = 1 (the channel drops everything during a burst).
 *
 * Stationary loss probability: (Tg * pg + Tb * pb) / (Tg + Tb). Mean number of consecutive messages lost in a
 * burst, for a message rate r and p_bad = 1: about r * Tb.
 *
 * The state trajectory is drawn with its own RNG, independently of the traffic (the sojourn draws are consumed
 * in order; only the Bernoulli draws depend on traffic, and they use a second RNG).
 */
class GilbertElliottProcess {
    public:
        GilbertElliottProcess() = default;

        GilbertElliottProcess(double mean_good_duration, double mean_bad_duration, TimeFunction p_loss_good, TimeFunction p_loss_bad,
                              uint64_t seed, double start_time = 0.0, bool start_bad = false)
            : mean_good_(mean_good_duration), mean_bad_(mean_bad_duration), p_good_(std::move(p_loss_good)), p_bad_(std::move(p_loss_bad)),
              sojourn_rng_(seed), loss_rng_(splitmix64(seed)) {
            if (mean_good_ <= 0 || mean_bad_ <= 0) throw std::invalid_argument("GilbertElliott: mean durations must be positive");
            if (p_good_.minValue() < 0 || p_good_.maxValue() > 1 || p_bad_.minValue() < 0 || p_bad_.maxValue() > 1)
                throw std::invalid_argument("GilbertElliott: loss probabilities must be in [0, 1]");
            trajectory_ = TwoStateTrajectory(start_bad, start_time, start_time + drawSojourn(start_bad));
        }

        static GilbertElliottProcess fromJson(const nlohmann::json& j, uint64_t seed, double start_time = 0.0) {
            double tg = j.at("mean_good_duration").get<double>();
            double tb = j.at("mean_bad_duration").get<double>();
            TimeFunction pg = j.contains("p_loss_good") ? TimeFunction::fromJson(j.at("p_loss_good")) : TimeFunction(0.0);
            TimeFunction pb = j.contains("p_loss_bad") ? TimeFunction::fromJson(j.at("p_loss_bad")) : TimeFunction(1.0);
            bool start_bad = j.value("start_bad", false);
            return GilbertElliottProcess(tg, tb, pg, pb, seed, start_time, start_bad);
        }

        /** True if a message crossing the element at time t is lost. */
        bool sampleLoss(double t) {
            double p = isBad(t) ? p_bad_(t) : p_good_(t);
            if (p <= 0) return false;
            if (p >= 1) return true;
            return uniform_(loss_rng_) < p;
        }

        bool isBad(double t) {
            return trajectory_.stateAt(t, [this](bool bad) { return drawSojourn(bad); });
        }

        double nextTransitionAfter(double t) const { return trajectory_.nextTransitionAfter(t); }

        double stationaryLossProbability(double t) const {
            return (mean_good_ * p_good_(t) + mean_bad_ * p_bad_(t)) / (mean_good_ + mean_bad_);
        }

        nlohmann::json state() const {
            return {{"state", trajectory_.lastDrawnState() ? "bad" : "good"}, {"next_transition", trajectory_.nextUndrawnTransition()}};
        }

        template<class Archive>
        void save(Archive& ar) const {
            ar(mean_good_, mean_bad_, p_good_, p_bad_, trajectory_);
            saveEngine(ar, sojourn_rng_);
            saveEngine(ar, loss_rng_);
        }

        template<class Archive>
        void load(Archive& ar) {
            ar(mean_good_, mean_bad_, p_good_, p_bad_, trajectory_);
            loadEngine(ar, sojourn_rng_);
            loadEngine(ar, loss_rng_);
        }

    private:
        double drawSojourn(bool bad) {
            std::exponential_distribution<double> dist(1.0 / (bad ? mean_bad_ : mean_good_));
            return dist(sojourn_rng_);
        }

        double mean_good_ = 1.0;
        double mean_bad_ = 1.0;
        TimeFunction p_good_{0.0};
        TimeFunction p_bad_{1.0};
        TwoStateTrajectory trajectory_;
        Rng sojourn_rng_;
        Rng loss_rng_;
        std::uniform_real_distribution<double> uniform_{0.0, 1.0};
};

// ---------------------------------------------------------------------------------------------------------------------
// OutageRepairProcess: availability of an element as an alternating renewal process
// ---------------------------------------------------------------------------------------------------------------------

/**
 * The element alternates between UP periods (durations drawn from 'up_duration', e.g. exponential with mean MTTF)
 * and DOWN periods (durations drawn from 'down_duration', e.g. lognormal repair time with mean MTTR). While DOWN,
 * every message is dropped and the element reports itself unavailable, which triggers the MonitoredPath logic
 * (CG resend when the path comes back).
 *
 * 'first_transition_at' forces the time of the first change of state (a scheduled outage); otherwise it is drawn.
 * With exponential durations the long-run availability is MTTF / (MTTF + MTTR).
 */
class OutageRepairProcess {
    public:
        OutageRepairProcess() = default;

        OutageRepairProcess(ShiftedDistribution up_duration, ShiftedDistribution down_duration, uint64_t seed, double start_time = 0.0,
                            bool start_up = true, std::optional<double> first_transition_at = std::nullopt)
            : up_duration_(std::move(up_duration)), down_duration_(std::move(down_duration)), rng_(seed) {
            if (up_duration_.mean(start_time) <= 0 || down_duration_.mean(start_time) <= 0)
                throw std::invalid_argument("OutageRepair: up and down durations must have a positive mean");
            // A transition before the start of the process would be scheduled in the past by the owning element
            if (first_transition_at.has_value() && *first_transition_at < start_time)
                throw std::invalid_argument("OutageRepair: first_transition_at (" + std::to_string(*first_transition_at) +
                    ") is before the time the function takes effect (" + std::to_string(start_time) +
                    "); with \"relative_times\": true it is counted from that time");
            double first = first_transition_at.has_value() ? *first_transition_at : start_time + drawDuration(start_up, start_time);
            // The trajectory stores "down" as the true state so that the default-constructed state (false) is "up"
            trajectory_ = TwoStateTrajectory(!start_up, start_time, first);
        }

        static OutageRepairProcess fromJson(const nlohmann::json& j, uint64_t seed, double start_time = 0.0) {
            auto up = ShiftedDistribution::fromJson(j.at("up_duration"));
            auto down = ShiftedDistribution::fromJson(j.at("down_duration"));
            bool start_up = j.value("start_up", true);
            std::optional<double> first;
            if (j.contains("first_transition_at")) first = j.at("first_transition_at").get<double>();
            return OutageRepairProcess(up, down, seed, start_time, start_up, first);
        }

        /** True if the element is up at time t. */
        bool isUp(double t) {
            // The sojourn to draw after a transition into state 'down' is a repair; after 'up', a time to failure.
            // The draw uses the parameters at the time of the transition, approximated by the committed time.
            bool down = trajectory_.stateAt(t, [this](bool down_state) { return drawDuration(!down_state, trajectory_.nextUndrawnTransition()); });
            return !down;
        }

        /** Up or down after the last drawn transition (no advance). */
        bool isUp() const { return !trajectory_.lastDrawnState(); }

        double nextTransitionAfter(double t) const { return trajectory_.nextTransitionAfter(t); }

        /** Long-run availability from the mean durations at time t. */
        double availability(double t) const {
            double mttf = up_duration_.mean(t);
            double mttr = down_duration_.mean(t);
            return mttf / (mttf + mttr);
        }

        nlohmann::json state() const {
            return {{"state", isUp() ? "up" : "down"}, {"next_transition", trajectory_.nextUndrawnTransition()}};
        }

        template<class Archive>
        void save(Archive& ar) const {
            ar(up_duration_, down_duration_, trajectory_);
            saveEngine(ar, rng_);
        }

        template<class Archive>
        void load(Archive& ar) {
            ar(up_duration_, down_duration_, trajectory_);
            loadEngine(ar, rng_);
        }

    private:
        double drawDuration(bool up, double t) {
            const auto& dist = up ? up_duration_ : down_duration_;
            return dist.sample(rng_, t);
        }

        ShiftedDistribution up_duration_;
        ShiftedDistribution down_duration_;
        TwoStateTrajectory trajectory_;
        Rng rng_;
};

}  // namespace ifm

#endif // STOCHASTIC_PROCESSES_H
