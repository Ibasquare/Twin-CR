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
 * and is refused. The reference of the rate test is the value of the signal that this check accepted with the latest
 * time at which it leaves the element; a rejected value is never a reference. The model applies the whole path when a
 * message is sent, so the check sees the messages in the order they are sent, and one can leave the element before
 * the reference: it is judged against the reference, the time between them taken without its sign, and never replaces
 * it; rejected, it keeps its own value under "hold_last". Two values with the same time: any change is rejected by a
 * rate. A state (a status signal, a boolean) is judged on finite, quality and range. A rejected value is counted under
 * the first criterion it fails, in the order finite, quality, range, rate.
 *
 * Action on a rejected value ("action"):
 *   "count"      judge and count, change nothing;
 *   "flag"       (default) set the validity of the message to invalid, keep its value. A message without quality
 *                information cannot be flagged: it is left as it is and counted under "not_flagged";
 *   "hold_last"  deliver the reference (the last value of the signal that this check accepted), flagged as with
 *                "flag"; without a reference yet, or for a message that leaves before it, as "flag": "reject and keep
 *                the last good value". A command has no last value to repeat: refused with kind "control";
 *   "drop"       the message is lost at the element (message_mark::kLost): no later function of the list, no later
 *                element.
 *
 * State: the description as given; "judged", "accepted", "rejected", "rejected_by" (finite, quality, range, rate),
 * "not_flagged", "over_max_signals" and, when a state can be kept per signal, "signals". A state per signal (the
 * reference: the last accepted value and its time) is kept only where the check uses it: for a value that is not a
 * state when the rate is tested, for every signal judged with "hold_last". A command and a measurement with the same
 * identifier have a state each. At most 'max_signals' states are kept (default 65536); a message of a signal beyond
 * is judged on finite, quality and range, without a reference (no rate, "hold_last" as "flag"), and counted under
 * "over_max_signals". Everything is part of the dump. The function draws no random number.
 */
namespace ifm {

class PlausibilityCheckFunction: public CorruptionFunction {
    public:
        enum class Action : int32_t { Count = 0, Flag = 1, HoldLast = 2, Drop = 3 };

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
        static constexpr uint64_t kCommandMix = 0x9e3779b97f4a7c15ULL;  // mixed into the key of a command in the table

        uint64_t rejected() const { return rejected_by_[0] + rejected_by_[1] + rejected_by_[2] + rejected_by_[3]; }

        static void fail(const std::string& what) { throw std::invalid_argument(std::string(kOwner) + ": " + what); }

        void configure(const json& config, uint64_t seed);  // PlausibilityCheck.cpp

        // --- Message path ------------------------------------------------------------------------------------------------

        // Out of line (PlausibilityCheck.cpp), in a translation unit of its own: the message path of the integrity
        // functions is compiled without it, as when the check did not exist.
        void judge(InformationReceived& info, bool is_control);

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

        bool keeps_signals_ = false;  // the rate is tested or the action is hold_last: a table of signals can be used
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
