/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_PLAUSIBILITY_CHECK_H
#define IFM_PLAUSIBILITY_CHECK_H

#include "CorruptionFunctions.h"
#include "IntegrityFunctions.h"
#include "Plausibility.h"

#include <nlohmann/json.hpp>
#include <ser20/types/array.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * Plausibility check of a receiver: a corruption function that judges each value of the signals it selects the way a
 * receiver that knows nothing of the grid would, counts, and acts on what it rejects.
 *
 *   {"type": "plausibility_check", "plausibility": {"min": 0, "max": 420, "max_rate": 2.0},
 *    "signals": ["*_U_value"], "topics": ["substation_*"], "kinds": ["analogue"], "action": "flag"}
 *
 * Placed on the node of a destination (the node of the SCADA, which every measurement path ends with), it is the
 * bad-data check of that receiver; placed on a gateway, that of the gateway.
 *
 * Selection: "kinds" (default: analogue and status, the measurements), "signals", "topics", "share", "selection_seed",
 * as for the integrity functions (IntegrityFunctions.h). The general interrogation is never judged. A message that is
 * not selected costs the test of its kind, then of its topic and identifier.
 *
 * Verdict: checkPlausibility (Plausibility.h) without the true value, which a receiver does not know: finite and
 * quality always, the range and the rate when given. A tolerance (abs_tolerance, rel_tolerance) needs the true value
 * and is refused. The last value of the rate test is the last value of the signal that this check accepted, with the
 * time at which it left the element; a rejected value is never a reference. The time between two values is taken
 * without its sign, and the values are judged in the order they leave the element. A state (a status signal, a
 * boolean) is judged on finite, quality and range. A rejected value is counted under the first criterion it fails, in
 * the order finite, quality, range, rate.
 *
 * Action on a rejected value ("action"):
 *   "count"      judge and count, change nothing;
 *   "flag"       (default) set the validity of the message to invalid, keep its value. A message without quality
 *                information cannot be flagged: it is left as it is and counted under "not_flagged";
 *   "hold_last"  deliver the last value of the signal that this check accepted, flagged as with "flag"; without an
 *                accepted value yet, as "flag". A corruption function cannot drop a message: "reject and keep the last
 *                good value" is what this models. A command has no last value to repeat: refused with kind "control".
 *
 * State: the description as given; "judged", "accepted", "rejected", "rejected_by" (finite, quality, range, rate),
 * "not_flagged", "over_max_signals" and, when a state is kept per signal, "signals". A state per signal (the last
 * accepted value and its time) is kept only when the rate is tested or the action is "hold_last", for at most
 * 'max_signals' signals (default 65536); the messages of the signals beyond are not judged and are counted under
 * "over_max_signals". Everything is part of the dump. The function draws no random number.
 */
namespace ifm {

class PlausibilityCheckFunction: public CorruptionFunction {
    public:
        enum class Action : int32_t { Count = 0, Flag = 1, HoldLast = 2 };

        PlausibilityCheckFunction() = default;  // Default constructor needed for deserialization

        explicit PlausibilityCheckFunction(uint64_t seed): CorruptionFunction(seed, 1.0) {}

        /** From a function description; 'seed' is the seed of the function on its element (used by "share" only). */
        static std::shared_ptr<PlausibilityCheckFunction> fromJson(const nlohmann::json& config, uint64_t seed) {
            auto f = std::make_shared<PlausibilityCheckFunction>(seed);
            f->configure(config, seed);
            return f;
        }

        void apply(MeasurementReceived& info) override { judge(info, false); }
        void apply(ControlReceived& info) override { judge(info, true); }

        Action action() const { return action_; }
        const Plausibility& plausibility() const { return check_; }

        nlohmann::json state(double now) const override {
            (void) now;
            nlohmann::json s = {{"type", "plausibility_check"}, {"description", nlohmann::json::parse(description_)}, {"judged", judged_},
                                {"accepted", judged_ - rejected()}, {"rejected", rejected()}};
            s["rejected_by"] = {{"finite", rejected_by_[0]}, {"quality", rejected_by_[1]}, {"range", rejected_by_[2]}, {"rate", rejected_by_[3]}};
            s["not_flagged"] = not_flagged_;
            s["over_max_signals"] = over_capacity_;
            if (keeps_signals_) s["signals"] = signals_.size();
            return s;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<CorruptionFunction>(this), description_, action_, check_, kinds_, signal_patterns_, topic_patterns_, listed_hashes_,
               listed_lengths_, selects_by_text_, share_threshold_, selection_seed_, keeps_signals_, max_signals_, signals_, judged_, rejected_by_,
               not_flagged_, over_capacity_);
            if constexpr (Archive::is_loading::value) index_.clear();  // rebuilt from signals_ at the next message
        }

    private:
        using json = nlohmann::json;

        static constexpr const char* kOwner = "Corruption function 'plausibility_check'";
        enum Criterion { kFinite = 0, kQuality = 1, kRange = 2, kRate = 3 };

        uint64_t rejected() const { return rejected_by_[0] + rejected_by_[1] + rejected_by_[2] + rejected_by_[3]; }

        static void fail(const std::string& what) { throw std::invalid_argument(std::string(kOwner) + ": " + what); }

        void configure(const json& config, uint64_t seed) {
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
                else fail("'action' must be \"count\", \"flag\" or \"hold_last\" (what is done with a rejected value)");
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

        // --- Message path ------------------------------------------------------------------------------------------------

        void judge(InformationReceived& info, bool is_control) {
            const uint32_t kind = integrity::kindOf(info, is_control);
            if (!(kind & kinds_)) return;  // of another kind, or the general interrogation
            uint64_t hash = 0;
            bool hashed = false;
            if (selects_by_text_ && !integrity::selectedByText(info, topic_patterns_, signal_patterns_, listed_hashes_, listed_lengths_, hash, hashed)) return;
            integrity::SignalState* signal = nullptr;
            if (keeps_signals_ || share_threshold_ != std::numeric_limits<uint64_t>::max()) {
                if (!hashed) hash = integrity::hashIdentifier(info.id);
                if (!integrity::inShare(hash, selection_seed_, share_threshold_)) return;
                if (keeps_signals_) {
                    signal = integrity::stateOf(signals_, index_, max_signals_, hash);
                    if (!signal) {
                        over_capacity_++;
                        return;
                    }
                }
            }
            judged_++;

            const double t = info.time_received;
            Observation o;
            o.value = info.value.to_double();
            o.is_state = kind == integrity::kStatus || std::holds_alternative<bool>(info.value.value);
            o.invalid_quality = info.tase2_data && info.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
            if (signal && signal->has_last) {
                o.has_last = true;
                o.last_value = signal->last_value;
                o.elapsed = t - signal->last_time;
            }
            const PlausibilityVerdict verdict = checkPlausibility(check_, o);
            if (verdict.plausible()) {
                if (signal) {
                    signal->has_last = 1;
                    signal->last_value = o.value;
                    signal->last_time = t;
                }
                return;
            }
            rejected_by_[!verdict.finite ? kFinite : !verdict.quality ? kQuality : !verdict.range ? kRange : kRate]++;
            if (action_ == Action::Count) return;
            if (action_ == Action::HoldLast && signal->has_last) info.value.update(signal->last_value);
            if (!info.tase2_data) {
                not_flagged_++;
                return;
            }
            info.tase2_data->validity = tase2::QUALITY_VALIDITY_INVALID;
        }

        // --- Data --------------------------------------------------------------------------------------------------------

        std::string description_ = "{}";  // the description as given
        Action action_ = Action::Flag;
        Plausibility check_;

        uint32_t kinds_ = integrity::kAnalogue | integrity::kStatus;
        std::vector<integrity::Pattern> signal_patterns_;
        std::vector<integrity::Pattern> topic_patterns_;
        std::vector<uint64_t> listed_hashes_;  // sorted hashes of a long list of identifiers
        uint64_t listed_lengths_ = 0;          // bit n: an identifier of the long list has n characters (63: or more)
        bool selects_by_text_ = false;
        uint64_t share_threshold_ = std::numeric_limits<uint64_t>::max();
        uint64_t selection_seed_ = 0;

        bool keeps_signals_ = false;  // the rate is tested or the action is hold_last
        uint32_t max_signals_ = 65536;
        std::vector<integrity::SignalState> signals_;  // last accepted value and its time, per signal
        std::vector<uint32_t> index_;                  // open-addressing table over signals_ (not part of the dump)

        uint64_t judged_ = 0;
        std::array<uint64_t, 4> rejected_by_ = {0, 0, 0, 0};  // finite, quality, range, rate
        uint64_t not_flagged_ = 0;
        uint64_t over_capacity_ = 0;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::PlausibilityCheckFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::PlausibilityCheckFunction);

#endif // IFM_PLAUSIBILITY_CHECK_H
