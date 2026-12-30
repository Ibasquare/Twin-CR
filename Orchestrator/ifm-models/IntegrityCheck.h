/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_INTEGRITY_CHECK_H
#define IFM_INTEGRITY_CHECK_H

#include "CorruptionFunctions.h"
#include "FunctionRegistry.h"
#include "IntegrityFunctions.h"

#include <nlohmann/json.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

/**
 * Integrity check: a corruption function that verifies the protection of the messages that reach its element, where
 * that protection is verified (the end node, or a node where one protocol ends and the next one starts).
 *
 *   {"type": "integrity_check", "action": "drop", "kinds": ["control"], "session_reset": 5}
 *
 * A message is non-credible when an integrity function with "credibility": "non_credible" changed it
 * (message_mark::kNonCredible, MessageMark.h): its protection fails where it is verified. A credible message passes
 * every check. The check has no time window: it acts from the moment it takes effect until it is replaced.
 *
 * What is done with a non-credible message that the check covers ("action"):
 *   "drop"   (default) it is lost at this element: no later function of the list, no later element (message_mark::kLost);
 *   "flag"   it is delivered with the validity invalid; a message without quality information is left as it is and
 *            counted under "not_flagged";
 *   "count"  it is delivered as it came;
 *   "trust"  the element does not verify: the mark is removed and the message goes on as a credible one.
 * What the check covers: "kinds" (default: analogue, status and control), "signals", "topics", "share",
 * "selection_seed", as for the integrity functions (IntegrityFunctions.h). The general interrogation is not covered.
 *
 * "session_reset" (seconds, with "drop" only; default 0): after a rejection, every message that the check covers and
 * that comes from the same neighbour (the element before this one on the path of the message: for a link, the node it
 * starts from; for a node, the node the message comes from) and leaves the element within that time from the rejected
 * one is lost too, credible or not (message_mark::kLostInReset). The rule is the time a message leaves the element: one
 * that leaves before the rejected one is not lost, even if it was sent after it; one sent before it but held on its way
 * (a stalled queue on another branch) that leaves within the reset is lost. The model applies the whole path of a
 * message when it is sent, and a held message the rest of its path when it is let go: the check sees the messages in
 * that order, not always in the order they leave the element. A non-credible message that is
 * lost by a reset does not start another one. A rejection that leaves the element within or next to a reset of the
 * same neighbour extends it (the two times join).
 *
 * A node that forwards its messages to a network simulator (CycosimNode) does not carry the mark: a message that comes
 * back from the simulator starts a new path, credible.
 *
 * Cost. Every message is counted under "verified"; a credible message costs that and the test of its mark, and while a
 * reset is in progress its selection and its neighbour. The selection of a non-credible message is matched.
 *
 * State: the description as given, "verified", "rejected", "flagged", "not_flagged", "counted", "trusted",
 * "lost_in_reset", "not_covered" (non-credible messages the check does not cover, which pass as they came) and "resets"
 * (the resets in progress: the neighbour, the end, the time left). Everything is part of the dump. The function draws
 * no random number.
 */
namespace ifm {

class IntegrityCheckFunction: public CorruptionFunction {
    public:
        enum class Action : int32_t { Drop = 0, Flag = 1, Count = 2, Trust = 3 };

        /** A neighbour or an element outside a network (FunctionContext::kNoVertex). */
        static constexpr uint64_t kNowhere = FunctionContext::kNoVertex;

        struct Reset {
            uint64_t neighbour = 0;  // the vertex the messages come from
            double from = 0.0;       // the time at which the rejected message left the element
            double to = 0.0;         // end of the reset (not part of it)

            template<class Archive>
            void serialize(Archive& ar) {
                ar(neighbour, from, to);
            }
        };

        IntegrityCheckFunction() = default;  // Default constructor needed for deserialization

        explicit IntegrityCheckFunction(uint64_t seed): CorruptionFunction(seed, 1.0) {}

        /** From a function description; 'context' gives the seed of the function and where it is (IntegrityCheck.cpp). */
        static std::shared_ptr<IntegrityCheckFunction> fromJson(const nlohmann::json& config, const FunctionContext& context);

        // Out of line (IntegrityCheck.cpp), in a translation unit of their own: the message path of the integrity
        // functions is compiled without them
        void apply(MeasurementReceived& info) override;
        void apply(ControlReceived& info) override;

        /** What apply() does, for a message of any type (a benchmark gives the check messages of its own type). */
        void applyTo(InformationReceived& info, bool is_control);

        nlohmann::json state(double now) const override;

        Action action() const { return action_; }
        double sessionReset() const { return session_reset_; }
        const std::vector<Reset>& resets() const { return resets_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<CorruptionFunction>(this), description_, action_, kinds_, signal_patterns_, topic_patterns_, listed_hashes_, listed_lengths_,
               selects_by_text_, share_threshold_, selection_seed_, session_reset_, vertex_, on_link_, verified_, rejected_, flagged_, not_flagged_,
               counted_, trusted_, lost_in_reset_, not_covered_, resets_, clock_);
        }

    private:
        using json = nlohmann::json;

        static constexpr const char* kOwner = "Corruption function 'integrity_check'";

        void configure(const json& config, const FunctionContext& context);

        /** A message that is non-credible, or any message while a reset is in progress. */
        void verifyMarked(InformationReceived& info, bool is_control);

        /** Whether the check covers the message (kinds, topics, signals, share). */
        bool covers(const InformationReceived& info, bool is_control) const;

        /** The element before this one on the path of the message, as the vertex it starts from. */
        uint64_t neighbourOf(const InformationReceived& info) const;

        /** A reset of the messages of 'neighbour' from t on, joined to one that it meets. */
        void startReset(uint64_t neighbour, double t);

        // --- Data --------------------------------------------------------------------------------------------------------

        std::string description_ = "{}";  // the description as given
        Action action_ = Action::Drop;

        uint32_t kinds_ = integrity::kAnalogue | integrity::kStatus | integrity::kControl;
        std::vector<integrity::Pattern> signal_patterns_;
        std::vector<integrity::Pattern> topic_patterns_;
        std::vector<uint64_t> listed_hashes_;  // sorted hashes of a long list of identifiers
        uint64_t listed_lengths_ = 0;          // bit n: an identifier of the long list has n characters (63: or more)
        bool selects_by_text_ = false;
        uint64_t share_threshold_ = std::numeric_limits<uint64_t>::max();
        uint64_t selection_seed_ = 0;

        double session_reset_ = 0.0;
        uint64_t vertex_ = kNowhere;  // the vertex of the node of the element, or the one its link starts from
        bool on_link_ = false;

        uint64_t verified_ = 0;
        uint64_t rejected_ = 0;
        uint64_t flagged_ = 0;
        uint64_t not_flagged_ = 0;
        uint64_t counted_ = 0;
        uint64_t trusted_ = 0;
        uint64_t lost_in_reset_ = 0;
        uint64_t not_covered_ = 0;

        std::vector<Reset> resets_;  // in progress, at most one per neighbour unless rejections came out of order
        double clock_ = -std::numeric_limits<double>::infinity();  // latest time of emission seen: no message leaves before it
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::IntegrityCheckFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::IntegrityCheckFunction);

#endif // IFM_INTEGRITY_CHECK_H
