/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_SELECTIVE_DROP_H
#define IFM_SELECTIVE_DROP_H

#include "DropFunctions.h"
#include "IntegrityFunctions.h"
#include "Seeding.h"
#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * Selective loss: an element that loses only part of its traffic, chosen by the message and not by chance alone (a
 * compromised router that drops the commands, a faulty gateway that loses the messages of some sources):
 *
 *   {"type": "selective", "topics": ["substation_1", "PL*"], "signals": ["*_U_value"], "kinds": ["analogue"],
 *    "share": 0.5, "per": "topic", "rate": 1.0, "selection_seed": 7}
 *   {"type": "selective", "kinds": ["control"], "destinations": ["substation_1"]}
 *
 * Selection (a message is selected if it passes each selector given; at least one must be given):
 *   "kinds"        kinds of message: "analogue", "status", "control", as for the integrity functions
 *                  (IntegrityFunctions.h). Default: all three. The general interrogation (CG) is never selected.
 *   "topics"       topics; '*' stands for any text. The topic of a measurement is its source. The topic of a command is
 *                  its sender (every command of the HMI or of a scenario has the topic "HMI"): the commands sent to
 *                  some substations are selected by "destinations".
 *   "destinations" the elements the messages are sent to; '*' stands for any text.
 *   "signals"      identifiers; '*' stands for any text.
 *   "share"        a share of what passes the rest, in ]0, 1], chosen from a hash of a name and a seed, never by a draw
 *                  per message: with "per": "topic" (the default) a topic is in or out as a whole for the whole run,
 *                  with "per": "destination" a destination is, with "per": "signal" a signal is. The seed is
 *                  "selection_seed" (default 0) and nothing else: the same share chooses the same names on every
 *                  element and at every moment, a larger share keeps the names of a smaller one, so the two elements
 *                  of a path or the two directions of a link lose the same sources. Another "selection_seed" chooses
 *                  others. With "per": "signal" an integrity function with the same "selection_seed" and "share"
 *                  chooses the same signals.
 * Loss:
 *   "rate"      probability that a selected message is lost, in ]0, 1], default 1. Below 1 it is a draw per selected
 *               message from the function's own random stream; a message that is not selected takes no draw.
 *
 * The element stays in service (makesUnavailable() is false): the paths through it are not reported down. The state
 * shows the selectors as given and two counters, the messages selected and those of them the function lost (a message
 * that another drop function of the element loses as well is counted); both are in the dump.
 *
 * Cost of a message: its kind, then the destinations, the topics, the identifiers, then a hash only when a share needs one.
 */
namespace ifm {

class SelectiveDrop: public DropFunction {
    public:
        static constexpr const char* kKeys[] = {"topics", "destinations", "signals", "kinds", "share", "per", "rate", "selection_seed"};

        SelectiveDrop() { decides_from_message_ = true; }  // also the constructor used to load a dump

        /**
         * From a description; 'seed' is the seed of the function's random stream (the draws of a "rate" below 1).
         * 'owner' names what the description was written as in the messages of a refusal (a pattern).
         */
        static std::shared_ptr<SelectiveDrop> fromJson(const nlohmann::json& config, uint64_t seed, const std::string& owner = "Drop function 'selective'") {
            auto f = std::make_shared<SelectiveDrop>();
            f->configure(config, seed, owner);
            return f;
        }

        /** Without the message nothing is selected. */
        bool apply(double time_received) override {
            (void) time_received;
            return false;
        }

        bool applyTo(const InformationReceived& info, bool is_control) override {
            if (!(integrity::kindOf(info, is_control) & kinds_)) return false;  // the general interrogation is of no kind
            if (!destination_patterns_.empty()) {
                bool sent_there = false;
                for (const auto& p : destination_patterns_) sent_there = sent_there || p.matches(info.destination);
                if (!sent_there) return false;
            }
            uint64_t hash = 0;
            bool hashed = false;
            if (selects_by_text_ && !integrity::selectedByText(info, topic_patterns_, signal_patterns_, listed_hashes_, listed_lengths_, hash, hashed)) return false;
            if (share_threshold_ != kAll) {
                if (per_ == kPerSignal) {
                    if (!hashed) hash = integrity::hashIdentifier(info.id);
                } else {
                    hash = integrity::hashIdentifier(per_ == kPerDestination ? info.destination : info.topic);
                }
                if (splitmix64(hash ^ selection_seed_) > share_threshold_) return false;  // not in the share: decided by the name
            }
            selected_++;
            if (rate_ < 1.0 && !(uniform_(rng_) < rate_)) return false;
            lost_++;
            return true;
        }

        bool makesUnavailable() override {
            return false;
        }

        nlohmann::json state(double now) const override {
            (void) now;
            nlohmann::json s = selectors_;
            s["selected"] = selected_;
            s["lost"] = lost_;
            return s;
        }

        uint64_t selected() const { return selected_; }
        uint64_t lost() const { return lost_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), selectors_, kinds_, signal_patterns_, topic_patterns_, destination_patterns_, listed_hashes_, listed_lengths_,
               selects_by_text_, share_threshold_, selection_seed_, per_, rate_, selected_, lost_);
            serializeEngine(ar, rng_);
        }

    private:
        using json = nlohmann::json;
        static constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
        static constexpr uint8_t kPerTopic = 0, kPerSignal = 1, kPerDestination = 2;

        void configure(const json& config, uint64_t seed, const std::string& owner) {
            const auto fail = [&owner](const std::string& what) { throw std::invalid_argument(owner + ": " + what); };
            if (!config.is_object()) fail("the description must be an object");
            std::string known;
            for (const char* k : kKeys) known += std::string(known.empty() ? "" : ", ") + k;
            for (const auto& [key, value] : config.items()) {
                (void) value;
                if (key == "type") continue;
                bool listed = false;
                for (const char* k : kKeys) listed = listed || key == k;
                if (!listed) fail("unknown parameter '" + key + "' (" + known + ")");
                selectors_[key] = value;
            }
            // A share of exactly 1 selects everything; a wrong one is refused below, in its own words
            const bool share_selects = config.contains("share") && !(config.at("share").is_number() && config.at("share").get<double>() == 1);
            if (!config.contains("topics") && !config.contains("destinations") && !config.contains("signals") && !config.contains("kinds") && !share_selects)
                fail("give at least one of 'topics', 'destinations', 'signals', 'kinds', or a 'share' below 1: without them every message is selected, which is the drop function 'random' (or the pattern 'packet_loss')");

            kinds_ = integrity::kAnalogue | integrity::kStatus | integrity::kControl;
            if (config.contains("kinds")) {
                const json& kinds = config.at("kinds");
                if (!kinds.is_array()) fail("'kinds' must be a list of analogue, status, control");
                if (kinds.empty()) fail("'kinds' must not be empty: leave it out to select every kind");
                kinds_ = 0;
                for (const auto& entry : kinds) {
                    const std::string name = entry.is_string() ? entry.get<std::string>() : entry.dump();
                    const uint32_t kind = name == "analogue" ? integrity::kAnalogue : name == "status" ? integrity::kStatus : name == "control" ? integrity::kControl : 0;
                    if (!kind) fail("unknown kind '" + name + "' (analogue, status, control)");
                    kinds_ |= kind;
                }
            }
            signal_patterns_ = integrity::patternsOf(config, "signals", "identifiers", owner);
            topic_patterns_ = integrity::patternsOf(config, "topics", "topics", owner);
            destination_patterns_ = integrity::patternsOf(config, "destinations", "names of elements", owner);
            integrity::hashLongList(signal_patterns_, listed_hashes_, listed_lengths_);
            selects_by_text_ = !signal_patterns_.empty() || !listed_hashes_.empty() || !topic_patterns_.empty();

            double share = 1.0;
            if (config.contains("share")) {
                share = config.at("share").is_number() ? config.at("share").get<double>() : -1.0;
                if (!(share > 0) || share > 1) fail("'share' must be in ]0, 1] (the share of the sources, or of the signals with \"per\": \"signal\", whose messages are selected)");
            }
            share_threshold_ = share >= 1.0 ? kAll : static_cast<uint64_t>(std::ldexp(share, 64));
            if (config.contains("per")) {
                const std::string per = config.at("per").is_string() ? config.at("per").get<std::string>() : config.at("per").dump();
                if (per != "topic" && per != "signal" && per != "destination")
                    fail("'per' must be \"topic\" (a source is in or out as a whole), \"destination\" (the element the messages are sent to is) or \"signal\" (a signal is), not " + config.at("per").dump());
                if (!config.contains("share")) fail("'per' says what the 'share' is taken over: give 'share' too, or leave 'per' out");
                per_ = per == "signal" ? kPerSignal : per == "destination" ? kPerDestination : kPerTopic;
            }
            selection_seed_ = splitmix64(0);  // the same choice on every element and at every moment
            if (config.contains("selection_seed")) {
                const json& s = config.at("selection_seed");
                if (!s.is_number_unsigned() && !(s.is_number_integer() && s.get<int64_t>() >= 0)) fail("'selection_seed' must be a non-negative integer");
                if (!config.contains("share")) fail("'selection_seed' says how the 'share' is chosen: give 'share' too, or leave 'selection_seed' out");
                selection_seed_ = splitmix64(s.get<uint64_t>());
            }
            if (config.contains("rate")) {
                rate_ = config.at("rate").is_number() ? config.at("rate").get<double>() : -1.0;
                if (!(rate_ > 0) || rate_ > 1) fail("'rate' must be in ]0, 1] (the probability that a selected message is lost)");
            }
            rng_.seed(seed);
        }

        json selectors_ = json::object();  // the description as given, without its type
        uint32_t kinds_ = integrity::kAnalogue | integrity::kStatus | integrity::kControl;
        std::vector<integrity::Pattern> signal_patterns_;
        std::vector<integrity::Pattern> topic_patterns_;
        std::vector<integrity::Pattern> destination_patterns_;
        std::vector<uint64_t> listed_hashes_;  // sorted hashes of a long list of identifiers
        uint64_t listed_lengths_ = 0;          // bit n: an identifier of the long list has n characters (63: or more)
        bool selects_by_text_ = false;
        uint64_t share_threshold_ = kAll;
        uint64_t selection_seed_ = 0;
        uint8_t per_ = kPerTopic;
        double rate_ = 1.0;
        uint64_t selected_ = 0;
        uint64_t lost_ = 0;
        Rng rng_;
        std::uniform_real_distribution<double> uniform_{0.0, 1.0};
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::SelectiveDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::SelectiveDrop);

#endif // IFM_SELECTIVE_DROP_H
