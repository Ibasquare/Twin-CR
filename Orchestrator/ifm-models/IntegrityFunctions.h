/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_INTEGRITY_FUNCTIONS_H
#define IFM_INTEGRITY_FUNCTIONS_H

#include "CorruptionFunctions.h"
#include "MessageMark.h"
#include "Plausibility.h"
#include "Seeding.h"

#include <nlohmann/json.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iomanip>
#include <limits>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

/**
 * Integrity functions of the ifm-models library: corruption functions that falsify given signals for a while.
 *
 * A corruption function of the core draws for each message whether it acts, so a corrupted signal flickers between
 * true and false values. An integrity function acts on every message of the signals it selects, during a time window:
 *
 *   {"type": "bias", "value": 0.02, "signals": ["SUB1_*"], "share": 0.5, "start": 30, "duration": 120,
 *    "credibility": "credible", "plausibility": {"abs_tolerance": 0.05, "max_rate": 0.01}}
 *
 * Selection of the signals (all optional; a signal must pass each one that is given):
 *   "kinds"     kinds of signal: "analogue" (a measurement tagged TM), "status" (a measurement tagged TS), "control" (any
 *               control). A measurement with another tag or none is analogue when its value is a real number, status
 *               when it is a boolean or an integer: where the measurements carry no TASE.2 data and every value is a
 *               real number, every measurement is analogue, the states included. Default: see the effects. The general
 *               interrogation (CG) is never selected.
 *   "signals"   identifiers; '*' stands for any text.
 *   "topics"    topics; '*' stands for any text.
 *   "share"     a share of the signals that pass the rest, in ]0, 1]. The choice is made per signal, from its identifier
 *               and a seed, not per message: a signal is in or out for the whole run. The seed is that of the function on
 *               its element, or "selection_seed" when given (two functions with the same one choose the same signals).
 *
 * Time window: "start" (a simulation time; default: the moment the function takes effect) and "duration" (seconds;
 * default: until the function is replaced). With "relative_times": true the start is counted from the moment the
 * function takes effect. The time of a message is the time at which it leaves the element. endAt() closes the window.
 *
 * Effects (the "type"), with their default kinds:
 *   bias          value + 'value', or + 'value' * |value| with "relative": true                    analogue
 *   gain          value * 'factor'                                                                 analogue
 *   drift         a bias that grows by 'rate' per second from the start of the window, up to 'cap'  analogue
 *                 in magnitude ("relative": true: both are fractions of |value|)
 *   noise         value + a Gaussian draw of deviation 'stddev' ("relative": true: of |value|)      analogue
 *   spikes        with 'probability' per message, value +/- 'magnitude' ("relative" as above)       analogue
 *   constant      'value'                                                                           analogue, status
 *   out_of_range  a value beyond the declared range: above its "max" ("side": "high", the default)  analogue
 *                 or below its "min" ("low"), by 'margin' times its width (default 0.1; a range
 *                 with one bound: times the magnitude of the bound, at least 1)
 *   frozen        the first value seen in the window, for as long as the window lasts               analogue, status
 *   replay        the values of the first 'record' seconds of the window, played again in a loop    analogue, status
 *                 for the rest of it (at most 'max_samples' values per signal, default 32). When
 *                 the window opened before the function takes effect, the recording starts then.
 *   wrong_state   another valid state: the opposite boolean; for a position, the next one of the     status
 *                 valid positions (both bounds, or neither: the positions are then 0 and 1)
 *   invalid_state a position out of the valid positions: 'value' (a whole number), by default the     status
 *                 first one after their "max"
 * The valid positions of wrong_state and invalid_state are the range of "plausibility", or "positions": {"min": ...,
 * "max": ...}, which declares them without a plausibility check (not both). With "credibility": "non_credible", a
 * wrong_state with "positions" delivers another valid state whose protection fails.
 *   quality       the quality information of the message: "validity": "questionable" or "invalid";   analogue, status
 *                 the value is not touched
 * The arithmetic effects (bias, gain, drift, noise, spikes, out_of_range) accept the kinds analogue and control, the
 * others all three. A state effect (wrong_state, invalid_state) acts on analogue signals only when "analogue" is
 * written in "kinds", for the states that travel as real numbers: it then needs "signals" (their identifiers) and
 * both bounds of the valid positions, takes the real number as a position, and delivers a real number. A message the
 * effect cannot act on (a boolean for an arithmetic effect, a real set-point or a real number that is not a whole
 * number for a state effect, a message without quality information for "quality", a message already invalid for
 * quality "questionable") is left as it is and counted. So
 * is a message of the window that passes "signals" and "topics" but is of another kind. An integer value stays an
 * integer: the result is rounded. An integer control is an order, a state, for the state effects; for every other
 * effect it is a set-point, a number to which the effect and the credibility rules apply as to a real one.
 *
 * Credibility. "plausibility" declares the check of Plausibility.h, and "credibility" says how the function stands to it:
 *   "credible"      every value the function delivers passes the check: the value of the effect is brought back to the
 *                   nearest plausible one. A message whose true value does not pass (out of the range, flagged
 *                   invalid) is left as it is. For the rate, the last value delivered is the one this function
 *                   delivered just before for the signal, whatever the times of the two messages; at the first message
 *                   of a signal in the window it is the true value, so a credible falsification starts from the true
 *                   value and moves away no faster than the rate. The guarantee is therefore for the order in which
 *                   the messages leave the function, the order a receiver gets them from this element. It is not
 *                   promised for the messages sorted by their times, when some of them arrive late.
 *   "non_credible"  every message the function changes is non-credible: it carries the mark message_mark::kNonCredible
 *                   (MessageMark.h), which an integrity check (IntegrityCheck.h) verifies. With "plausibility", every
 *                   value it changes also fails the check, by its deviation or its range: a value of the effect that
 *                   would pass is pushed to twice the tolerance, on the side the effect went, or else out of the
 *                   declared range. Needs a tolerance or a range. A message for which no failing value exists (a
 *                   boolean) is left as it is and counted. Without "plausibility", the value is the one of the effect,
 *                   as without credibility, for every effect.
 *   absent          the effect as configured; "plausibility" then only declares the range used by out_of_range,
 *                   wrong_state and invalid_state.
 * "credible" needs a "plausibility". An effect non-credible by nature without "plausibility" needs its range only
 * (out_of_range in "plausibility", invalid_state in "plausibility" or "positions").
 * With a "plausibility", frozen, replay, wrong_state and quality "questionable" can be credible only; out_of_range and
 * invalid_state are non-credible by nature, as is quality "invalid" (quality "questionable" passes the check). A
 * message the function leaves as it is is never marked. A frozen value without "credibility" stays plausible
 * until the true value has moved away from it by more than the tolerance; with "credible" it then follows the true
 * value at the edge of the tolerance.
 *
 * State. The functions that need it keep, per selected signal, the frozen value, the recorded window and the last
 * value delivered (for the rate test), in at most 'max_signals' entries (default 65536); signals beyond that are left
 * as they are and counted. Everything is part of the dump. A signal is known by a 64-bit hash of its identifier.
 *
 * Cost. A message outside the window costs the comparison of its time with the window. Identifiers are compared as
 * text (up to eight listed identifiers, and patterns), also for a message of another kind, which is counted, and
 * hashed only when the function needs the hash: for a share, for a per-signal state, or for a long list of identifiers
 * whose lengths include that of the message.
 */
namespace ifm {

namespace integrity {

/** Little-endian load of up to eight bytes, whatever the platform. */
inline uint64_t loadBytes(const char* p, size_t n) {
    uint64_t w = 0;
    for (size_t i = 0; i < n; i++) w |= static_cast<uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    return w;
}

/** 64-bit hash of an identifier, eight bytes at a time (MurmurHash64A scheme): stable across platforms. */
inline uint64_t hashIdentifier(std::string_view s) {
    constexpr uint64_t m = 0xc6a4a7935bd1e995ULL;
    constexpr int r = 47;
    uint64_t h = 0x8445d61a4e774912ULL ^ (static_cast<uint64_t>(s.size()) * m);
    const char* p = s.data();
    size_t n = s.size();
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t k = loadBytes(p, 8);
        k *= m;
        k ^= k >> r;
        k *= m;
        h ^= k;
        h *= m;
    }
    if (n > 0) {
        h ^= loadBytes(p, n);
        h *= m;
    }
    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
}

/** An identifier or a topic to match: plain text, or text with '*' standing for any text. */
struct Pattern {
    bool exact = true;
    std::string prefix;               // the whole text when exact, else what comes before the first '*'
    std::string suffix;               // what comes after the last '*'
    std::vector<std::string> middle;  // the texts between two '*', in order

    static Pattern parse(const std::string& text) {
        Pattern p;
        size_t star = text.find('*');
        if (star == std::string::npos) {
            p.prefix = text;
            return p;
        }
        p.exact = false;
        p.prefix = text.substr(0, star);
        size_t last = text.rfind('*');
        p.suffix = text.substr(last + 1);
        size_t begin = star + 1;
        while (begin <= last) {
            size_t end = text.find('*', begin);
            if (end > begin) p.middle.push_back(text.substr(begin, end - begin));
            begin = end + 1;
        }
        return p;
    }

    bool matches(std::string_view text) const {
        if (exact) return text == prefix;
        if (text.size() < prefix.size() + suffix.size()) return false;
        if (text.compare(0, prefix.size(), prefix) != 0) return false;
        if (text.compare(text.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
        if (middle.empty()) return true;
        std::string_view rest = text.substr(prefix.size(), text.size() - prefix.size() - suffix.size());
        for (const auto& part : middle) {
            size_t at = rest.find(part);
            if (at == std::string_view::npos) return false;
            rest.remove_prefix(at + part.size());
        }
        return true;
    }

    template<class Archive>
    void serialize(Archive& ar) {
        ar(exact, prefix, suffix, middle);
    }
};

/** Kinds of signal, as bits: a function selects a set of them. */
inline constexpr uint32_t kAnalogue = 1, kStatus = 2, kControl = 4;

/** Up to that many listed identifiers are compared as text; a longer list is looked up by hash. */
inline constexpr size_t kComparedIdentifiers = 8;

/** The kind of a message: analogue, status or control; 0 for the general interrogation, which is not a signal. */
inline uint32_t kindOf(const InformationReceived& info, bool is_control) {
    if (info.tase2_data) {
        const auto type = info.tase2_data->signalisation_type;
        if (type == tase2::SignalisationType::CG) return 0;  // the general interrogation is not a signal
        if (!is_control && type == tase2::SignalisationType::TM) return kAnalogue;
        if (!is_control && type == tase2::SignalisationType::TS) return kStatus;
    }
    if (is_control) return kControl;
    return std::holds_alternative<double>(info.value.value) ? kAnalogue : kStatus;
}

/** The list 'key' of a description ("signals", "topics"): absent gives an empty list; 'owner' names the description in a refusal. */
inline std::vector<Pattern> patternsOf(const nlohmann::json& config, const char* key, const char* what, const std::string& owner) {
    const auto fail = [&owner](const std::string& text) { throw std::invalid_argument(owner + ": " + text); };
    std::vector<Pattern> patterns;
    if (!config.contains(key)) return patterns;
    const nlohmann::json& list = config.at(key);
    if (!list.is_array()) fail(std::string("'") + key + "' must be a list of " + what + " ('*' stands for any text)");
    if (list.empty()) fail(std::string("'") + key + "' must not be empty: leave it out to select every signal");
    for (const auto& entry : list) {
        if (!entry.is_string()) fail(std::string("'") + key + "' must be a list of " + what + " ('*' stands for any text)");
        const std::string text = entry.get<std::string>();
        if (text.empty()) fail(std::string("an entry of '") + key + "' is empty");
        patterns.push_back(Pattern::parse(text));
    }
    return patterns;
}

/**
 * A long list of plain identifiers (more than kComparedIdentifiers) is looked up by hash instead of being compared one
 * by one: its identifiers leave 'patterns' for the sorted 'hashes', and 'lengths' gets bit n for an identifier of n
 * characters (63: or more).
 */
inline void hashLongList(std::vector<Pattern>& patterns, std::vector<uint64_t>& hashes, uint64_t& lengths) {
    const size_t listed = static_cast<size_t>(std::count_if(patterns.begin(), patterns.end(), [](const Pattern& p) { return p.exact; }));
    if (listed <= kComparedIdentifiers) return;
    for (const auto& p : patterns) {
        if (!p.exact) continue;
        hashes.push_back(hashIdentifier(p.prefix));
        lengths |= uint64_t{1} << std::min<size_t>(p.prefix.size(), 63);
    }
    std::sort(hashes.begin(), hashes.end());
    patterns.erase(std::remove_if(patterns.begin(), patterns.end(), [](const Pattern& p) { return p.exact; }), patterns.end());
}

/**
 * Whether a message passes "topics" and "signals" (each one when given). The topics are compared first; 'hash' is set
 * (and 'hashed') when the identifier had to be hashed for the long list.
 */
inline bool selectedByText(const InformationReceived& info, const std::vector<Pattern>& topic_patterns, const std::vector<Pattern>& signal_patterns,
                           const std::vector<uint64_t>& listed_hashes, uint64_t listed_lengths, uint64_t& hash, bool& hashed) {
    if (!topic_patterns.empty()) {
        bool topic = false;
        for (const auto& p : topic_patterns) topic = topic || p.matches(info.topic);
        if (!topic) return false;
    }
    if (signal_patterns.empty() && listed_hashes.empty()) return true;
    for (const auto& p : signal_patterns)
        if (p.matches(info.id)) return true;
    if (listed_hashes.empty() || !((listed_lengths >> std::min<size_t>(info.id.size(), 63)) & 1)) return false;
    hash = hashIdentifier(info.id);
    hashed = true;
    return std::binary_search(listed_hashes.begin(), listed_hashes.end(), hash);
}

inline const char* kindName(uint32_t kind) {
    return kind == kAnalogue ? "analogue" : kind == kStatus ? "status" : "control";
}

/**
 * The kinds of signal of "kinds" (absent: 'default_kinds'), each one among 'allowed_kinds'; 'when_absent' says in a
 * refusal what leaving the key out gives.
 */
inline uint32_t kindsOf(const nlohmann::json& config, uint32_t default_kinds, uint32_t allowed_kinds, const std::string& owner,
                        const char* when_absent = "the default kinds of the effect") {
    const auto fail = [&owner](const std::string& text) { throw std::invalid_argument(owner + ": " + text); };
    if (!config.contains("kinds")) return default_kinds;
    const nlohmann::json& kinds = config.at("kinds");
    if (!kinds.is_array()) fail("'kinds' must be a list of analogue, status, control");
    if (kinds.empty()) fail(std::string("'kinds' must not be empty: leave it out for ") + when_absent);
    uint32_t selected = 0;
    for (const auto& entry : kinds) {
        const std::string name = entry.is_string() ? entry.get<std::string>() : entry.dump();
        const uint32_t kind = name == "analogue" ? kAnalogue : name == "status" ? kStatus : name == "control" ? kControl : 0;
        if (!kind) fail("unknown kind '" + name + "' (analogue, status, control)");
        if (!(kind & allowed_kinds)) {
            std::string list;
            for (uint32_t k : {kAnalogue, kStatus, kControl})
                if (k & allowed_kinds) list += std::string(list.empty() ? "" : ", ") + kindName(k);
            fail("does not act on kind '" + name + "' (" + list + ")");
        }
        selected |= kind;
    }
    return selected;
}

/** The threshold of "share" on a 64-bit hash (the largest value: every signal); 'what' says what the share is of. */
inline uint64_t shareThresholdOf(const nlohmann::json& config, const std::string& owner, const char* what = "the share of the signals acted on") {
    double share = 1.0;
    if (config.contains("share")) {
        share = config.at("share").is_number() ? config.at("share").get<double>() : -1.0;
        if (!(share > 0) || share > 1) throw std::invalid_argument(owner + ": 'share' must be in ]0, 1] (" + what + ")");
    }
    return share >= 1.0 ? std::numeric_limits<uint64_t>::max() : static_cast<uint64_t>(std::ldexp(share, 64));
}

/** The seed of the choice made by "share": "selection_seed" when given, else 'seed' (that of the function). */
inline uint64_t selectionSeedOf(const nlohmann::json& config, uint64_t seed, const std::string& owner) {
    if (!config.contains("selection_seed")) return seed;
    const nlohmann::json& s = config.at("selection_seed");
    if (!s.is_number_unsigned() && !(s.is_number_integer() && s.get<int64_t>() >= 0)) throw std::invalid_argument(owner + ": 'selection_seed' must be a non-negative integer");
    return splitmix64(s.get<uint64_t>());
}

/** Whether the signal of hash 'hash' is in the share. */
inline bool inShare(uint64_t hash, uint64_t selection_seed, uint64_t share_threshold) {
    return splitmix64(hash ^ selection_seed) <= share_threshold;
}

/** "max_signals" (absent: 'fallback'). */
inline uint32_t maxSignalsOf(const nlohmann::json& config, uint32_t fallback, const std::string& owner) {
    if (!config.contains("max_signals")) return fallback;
    const nlohmann::json& n = config.at("max_signals");
    if (!n.is_number_integer() || n.get<int64_t>() < 1 || n.get<int64_t>() > (int64_t{1} << 30))
        throw std::invalid_argument(owner + ": 'max_signals' must be a positive integer (signals the function keeps a state for)");
    return static_cast<uint32_t>(n.get<int64_t>());
}

/** What a function keeps for one selected signal. */
struct SignalState {
    uint64_t key = 0;          // hash of the identifier
    double reference = 0.0;    // frozen value
    double last_value = 0.0;   // last value delivered (in the order of delivery), and the time of its message
    double last_time = 0.0;
    uint32_t recorded = 0;     // number of values of the recorded window
    uint8_t has_reference = 0;
    uint8_t has_last = 0;

    template<class Archive>
    void serialize(Archive& ar) {
        ar(key, reference, last_value, last_time, recorded, has_reference, has_last);
    }
};

struct ReplaySample {
    double offset = 0.0;  // seconds since the start of the recording
    double value = 0.0;

    template<class Archive>
    void serialize(Archive& ar) {
        ar(offset, value);
    }
};

/**
 * The per-signal states of a function, found by the hash of the identifier through an open-addressing index. The
 * index is not part of a dump: it is rebuilt from the states at the next message.
 */
inline constexpr uint32_t kEmptySlot = std::numeric_limits<uint32_t>::max();

inline void rebuildIndex(const std::vector<SignalState>& signals, std::vector<uint32_t>& index) {
    size_t size = 16;
    while (size < signals.size() * 4) size *= 2;
    index.assign(size, kEmptySlot);
    const size_t mask = size - 1;
    for (size_t i = 0; i < signals.size(); i++) {
        size_t slot = static_cast<size_t>(splitmix64(signals[i].key)) & mask;
        while (index[slot] != kEmptySlot) slot = (slot + 1) & mask;
        index[slot] = static_cast<uint32_t>(i);
    }
}

/** The state of the signal of hash 'key', created at its first message; null when 'max_signals' are already kept. */
inline SignalState* stateOf(std::vector<SignalState>& signals, std::vector<uint32_t>& index, uint32_t max_signals, uint64_t key) {
    if (index.empty()) rebuildIndex(signals, index);
    const size_t mask = index.size() - 1;
    size_t slot = static_cast<size_t>(splitmix64(key)) & mask;
    while (index[slot] != kEmptySlot) {
        if (signals[index[slot]].key == key) return &signals[index[slot]];
        slot = (slot + 1) & mask;
    }
    if (signals.size() >= max_signals) return nullptr;
    SignalState created;
    created.key = key;
    signals.push_back(created);
    if (signals.size() * 2 > index.size()) {
        rebuildIndex(signals, index);
    } else {
        index[slot] = static_cast<uint32_t>(signals.size() - 1);
    }
    return &signals.back();
}

}  // namespace integrity

class IntegrityFunction: public CorruptionFunction {
    public:
        enum class Effect : int32_t {
            Bias = 0, Gain = 1, Drift = 2, Noise = 3, Spikes = 4, Constant = 5, OutOfRange = 6, Frozen = 7, Replay = 8,
            WrongState = 9, InvalidState = 10, Quality = 11
        };
        // NonCredibleMark: "non_credible" without "plausibility", the values of the effect as configured and the mark
        enum class Credibility : int32_t { AsConfigured = 0, Credible = 1, NonCredible = 2, NonCredibleMark = 3 };

        static constexpr uint32_t kAnalogue = integrity::kAnalogue, kStatus = integrity::kStatus, kControl = integrity::kControl;
        static constexpr double kForever = std::numeric_limits<double>::infinity();
        static constexpr size_t kComparedIdentifiers = integrity::kComparedIdentifiers;
        static constexpr double kNonCredibleFactor = 2.0;  // a non-credible value is pushed to that many tolerances

        IntegrityFunction() = default;  // Default constructor needed for deserialization

        static const std::vector<std::string>& types() {
            static const std::vector<std::string> names = {"bias", "gain", "drift", "noise", "spikes", "constant", "out_of_range", "frozen", "replay",
                                                           "wrong_state", "invalid_state", "quality"};
            return names;
        }

        /**
         * From a function description; 'seed' is the seed of the function's random stream, 'now' the time it takes effect.
         * With 'validate_only' (the description of a command is checked when it is received), a function that could do
         * nothing because of the moment is refused too: a window that is already over, a replay with no time left to
         * replay. Without it such a function is built and stays inactive, which its state shows.
         * 'owner' names what the description was written as in the messages of a refusal (a pattern); by default the
         * function itself.
         */
        static std::shared_ptr<IntegrityFunction> fromJson(const nlohmann::json& config, uint64_t seed, double now, bool validate_only = false,
                                                           const std::string& owner = "") {
            auto f = std::make_shared<IntegrityFunction>(seed);
            f->configure(config, seed, now, validate_only, owner);
            return f;
        }

        explicit IntegrityFunction(uint64_t seed): CorruptionFunction(seed, 1.0) {}

        void apply(MeasurementReceived& info) override { applyTo(info, false); }
        void apply(ControlReceived& info) override { applyTo(info, true); }

        /** Start and end of the time window (the end is not part of it; infinite: no end). */
        double from() const { return from_; }
        double to() const { return to_; }
        double endsAt() const override { return to_; }

        /** Close the window at time t, if it is still open then (a live "clear"). Never extends it. */
        void endAt(double t) {
            if (t < to_) to_ = std::max(t, from_);
        }

        Effect effect() const { return effect_; }
        Credibility credibility() const { return credibility_; }
        const Plausibility& plausibility() const { return check_; }

        nlohmann::json state(double now) const override {
            nlohmann::json s = {{"effect", types()[static_cast<size_t>(effect_)]}, {"from", from_}, {"active", now >= from_ && now < to_}, {"corrupted", corrupted_}};
            s["kinds"] = nlohmann::json::array();
            for (uint32_t k : {kAnalogue, kStatus, kControl})
                if (k & kinds_) s["kinds"].push_back(kindName(k));
            if (std::isfinite(to_)) s["to"] = to_;
            if (needs_state_) s["signals"] = signals_.size();
            nlohmann::json unchanged = nlohmann::json::object();
            if (other_kind_) unchanged["other_kind"] = other_kind_;
            if (not_applicable_) unchanged["not_applicable"] = not_applicable_;
            if (over_capacity_) unchanged["over_max_signals"] = over_capacity_;
            if (implausible_input_) unchanged["true_value_not_plausible"] = implausible_input_;
            if (not_falsifiable_) unchanged["no_non_credible_value"] = not_falsifiable_;
            if (nothing_recorded_) unchanged["nothing_recorded"] = nothing_recorded_;
            if (!unchanged.empty()) s["left_unchanged"] = std::move(unchanged);
            return s;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<CorruptionFunction>(this), effect_, a_, b_, relative_, low_side_, validity_, max_samples_,
               kinds_, signal_patterns_, topic_patterns_, listed_hashes_, listed_lengths_, selects_by_text_, share_threshold_, selection_seed_,
               from_, to_, credibility_, check_, needs_hash_, needs_state_, max_signals_, signals_, replay_,
               corrupted_, not_applicable_, over_capacity_, implausible_input_, not_falsifiable_, nothing_recorded_, other_kind_);
            if constexpr (Archive::is_loading::value) {
                index_.clear();  // rebuilt from signals_ at the next message
                deriveFromCredibility();
            }
        }

    private:
        using json = nlohmann::json;

        /** What the credibility asks of the message path: whether the check judges the values, and the mark to set. */
        void deriveFromCredibility() {
            judges_ = credibility_ == Credibility::Credible || credibility_ == Credibility::NonCredible;
            mark_ = credibility_ == Credibility::NonCredible || credibility_ == Credibility::NonCredibleMark ? message_mark::kNonCredible : 0;
        }

        // --- Description -------------------------------------------------------------------------------------------------

        static void fail(const std::string& owner, const std::string& what) {
            throw std::invalid_argument(owner + ": " + what);
        }

        static double numberOf(const json& config, const char* key, const std::string& owner) {
            if (!config.contains(key)) fail(owner, std::string("give '") + key + "'");
            if (!config.at(key).is_number()) fail(owner, std::string("'") + key + "' must be a number");
            const double value = config.at(key).get<double>();
            if (!std::isfinite(value)) fail(owner, std::string("'") + key + "' must be a finite number");
            return value;
        }

        static bool flagOf(const json& config, const char* key, bool fallback, const std::string& owner) {
            if (!config.contains(key)) return fallback;
            if (!config.at(key).is_boolean()) fail(owner, std::string("'") + key + "' must be true or false");
            return config.at(key).get<bool>();
        }

        static void checkKeys(const json& config, const std::string& owner, std::initializer_list<const char*> own) {
            static const char* const common[] = {"type", "signals", "topics", "kinds", "share", "selection_seed", "start", "duration", "relative_times",
                                                 "credibility", "plausibility", "max_signals"};
            for (const auto& [key, value] : config.items()) {
                (void) value;
                bool known = false;
                for (const char* k : common) known = known || key == k;
                for (const char* k : own) known = known || key == k;
                if (known) continue;
                std::string list;
                for (const char* k : own) list += std::string(k) + ", ";
                for (const char* k : common) {
                    if (std::strcmp(k, "type") == 0) continue;
                    list += std::string(k) + ", ";
                }
                list.resize(list.size() - 2);
                fail(owner, "unknown parameter '" + key + "' (" + list + ")");
            }
        }

        static const char* kindName(uint32_t kind) {
            return integrity::kindName(kind);
        }

        static std::string numberText(double v) {
            std::ostringstream text;
            text << std::setprecision(10) << v;
            return text.str();
        }

        void configure(const json& config, uint64_t seed, double now, bool validate_only, const std::string& owner_name) {
            if (!config.is_object() || !config.contains("type") || !config.at("type").is_string())
                throw std::invalid_argument("Corruption function: the description must be an object with a string 'type':\n" + config.dump());
            const std::string type = config.at("type").get<std::string>();
            const auto it = std::find(types().begin(), types().end(), type);
            if (it == types().end()) throw std::invalid_argument("Corruption function '" + type + "' is not an integrity function");
            effect_ = static_cast<Effect>(it - types().begin());
            const std::string owner = owner_name.empty() ? "Corruption function '" + type + "'" : owner_name;

            // Effect
            uint32_t default_kinds = kAnalogue, allowed_kinds = kAnalogue | kControl;
            bool needs_range = false, needs_both_bounds = false;
            switch (effect_) {
                case Effect::Bias:
                    checkKeys(config, owner, {"value", "relative"});
                    a_ = numberOf(config, "value", owner);
                    relative_ = flagOf(config, "relative", false, owner);
                    break;
                case Effect::Gain:
                    checkKeys(config, owner, {"factor"});
                    a_ = numberOf(config, "factor", owner);
                    break;
                case Effect::Drift:
                    checkKeys(config, owner, {"rate", "cap", "relative"});
                    a_ = numberOf(config, "rate", owner);
                    b_ = config.contains("cap") ? numberOf(config, "cap", owner) : kForever;
                    if (!(b_ > 0)) fail(owner, "'cap' must be positive (the largest magnitude of the drift)");
                    relative_ = flagOf(config, "relative", false, owner);
                    break;
                case Effect::Noise:
                    checkKeys(config, owner, {"stddev", "relative"});
                    a_ = numberOf(config, "stddev", owner);
                    if (a_ < 0) fail(owner, "'stddev' must be non-negative");
                    relative_ = flagOf(config, "relative", false, owner);
                    break;
                case Effect::Spikes:
                    checkKeys(config, owner, {"probability", "magnitude", "relative"});
                    b_ = numberOf(config, "probability", owner);
                    if (!(b_ > 0) || b_ > 1) fail(owner, "'probability' must be in ]0, 1] (per message)");
                    a_ = numberOf(config, "magnitude", owner);
                    if (!(a_ > 0)) fail(owner, "'magnitude' must be positive");
                    relative_ = flagOf(config, "relative", false, owner);
                    break;
                case Effect::Constant:
                    checkKeys(config, owner, {"value"});
                    a_ = numberOf(config, "value", owner);
                    default_kinds = kAnalogue | kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;
                    break;
                case Effect::OutOfRange: {
                    checkKeys(config, owner, {"side", "margin"});
                    const std::string side = config.contains("side") && config.at("side").is_string() ? config.at("side").get<std::string>() : "";
                    if (config.contains("side") && side != "high" && side != "low") fail(owner, "'side' must be \"high\" or \"low\"");
                    low_side_ = side == "low";
                    a_ = config.contains("margin") ? numberOf(config, "margin", owner) : 0.1;
                    if (!(a_ > 0)) fail(owner, "'margin' must be positive (a fraction of the width of the range)");
                    needs_range = true;
                    break;
                }
                case Effect::Frozen:
                    checkKeys(config, owner, {});
                    default_kinds = kAnalogue | kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;
                    break;
                case Effect::Replay: {
                    checkKeys(config, owner, {"record", "max_samples"});
                    a_ = numberOf(config, "record", owner);
                    if (!(a_ > 0)) fail(owner, "'record' must be positive (seconds recorded at the start of the window)");
                    if (config.contains("max_samples")) {
                        const json& n = config.at("max_samples");
                        if (!n.is_number_integer() || n.get<int64_t>() < 1 || n.get<int64_t>() > 4096) fail(owner, "'max_samples' must be an integer from 1 to 4096 (values recorded per signal)");
                        max_samples_ = static_cast<uint32_t>(n.get<int64_t>());
                    }
                    default_kinds = kAnalogue | kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;
                    break;
                }
                case Effect::WrongState:
                    checkKeys(config, owner, {"positions"});
                    default_kinds = kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;  // analogue: only when written, see below
                    break;
                case Effect::InvalidState:
                    checkKeys(config, owner, {"value", "positions"});
                    default_kinds = kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;
                    needs_range = needs_both_bounds = true;
                    break;
                case Effect::Quality: {
                    checkKeys(config, owner, {"validity"});
                    const std::string validity = config.contains("validity") && config.at("validity").is_string() ? config.at("validity").get<std::string>() : "";
                    if (validity != "questionable" && validity != "invalid") fail(owner, "give 'validity': \"questionable\" or \"invalid\"");
                    validity_ = validity == "invalid" ? tase2::QUALITY_VALIDITY_INVALID : tase2::QUALITY_VALIDITY_QUESTIONABLE;
                    default_kinds = kAnalogue | kStatus;
                    allowed_kinds = kAnalogue | kStatus | kControl;
                    break;
                }
            }

            // Selection
            kinds_ = integrity::kindsOf(config, default_kinds, allowed_kinds, owner);
            signal_patterns_ = integrity::patternsOf(config, "signals", "identifiers", owner);
            topic_patterns_ = integrity::patternsOf(config, "topics", "topics", owner);
            if (isStateEffect() && (kinds_ & kAnalogue)) {
                // A state that travels as a real number is told from a measurement by its identifier only, and its valid
                // positions by the declared range
                if (signal_patterns_.empty()) fail(owner, "with kind 'analogue' give 'signals': the identifiers of the states that travel as real numbers");
                needs_range = needs_both_bounds = true;
            }
            integrity::hashLongList(signal_patterns_, listed_hashes_, listed_lengths_);
            selects_by_text_ = !signal_patterns_.empty() || !listed_hashes_.empty() || !topic_patterns_.empty();
            share_threshold_ = integrity::shareThresholdOf(config, owner);
            selection_seed_ = integrity::selectionSeedOf(config, seed, owner);
            max_signals_ = integrity::maxSignalsOf(config, max_signals_, owner);

            // Time window
            const bool relative_times = flagOf(config, "relative_times", false, owner);
            from_ = now;
            if (config.contains("start")) {
                const double start = numberOf(config, "start", owner);
                if (relative_times && start < 0) fail(owner, "'start' must be non-negative with \"relative_times\": true (seconds after the function takes effect)");
                from_ = relative_times ? now + start : start;
            }
            to_ = kForever;
            if (config.contains("duration")) {
                const double duration = numberOf(config, "duration", owner);
                if (!(duration > 0)) fail(owner, "'duration' must be positive (seconds); leave it out for no end");
                to_ = from_ + duration;
            }
            if (validate_only && to_ <= now)
                fail(owner, "the window is over when the function takes effect: it ends at t = " + numberText(to_) + " and the time is " + numberText(now) +
                            ". 'start' is a simulation time; with \"relative_times\": true it is counted from the moment the function takes effect");
            if (effect_ == Effect::Replay) {
                // The recording starts with the window, or when the function takes effect if the window opened before
                b_ = std::max(from_, now);
                if (config.contains("duration") && !(a_ < to_ - from_)) fail(owner, "'record' must be shorter than 'duration': nothing would be replayed");
                if (validate_only && !(b_ + a_ < to_))
                    fail(owner, "the recording would end at t = " + numberText(b_ + a_) + ", after the window (t = " + numberText(to_) + "): nothing would be replayed");
            }

            // Credibility
            if (config.contains("plausibility")) check_ = Plausibility::fromJson(config.at("plausibility"), owner);
            if (config.contains("positions")) {
                // The valid positions of a state effect, without a check for the credibility: the declared range only
                if (config.contains("plausibility"))
                    fail(owner, "give the valid positions once: in 'positions', or as the range of 'plausibility' when the values are also checked");
                const json& positions = config.at("positions");
                const bool numbers = positions.is_object() && positions.size() == 2 && positions.contains("min") && positions.contains("max") &&
                                     positions.at("min").is_number() && positions.at("max").is_number();
                if (!numbers) fail(owner, "'positions' must be {\"min\": ..., \"max\": ...}: the first and the last valid position");
                check_.min = positions.at("min").get<double>();
                check_.max = positions.at("max").get<double>();
                if (!(std::isfinite(check_.min) && std::isfinite(check_.max) && check_.min <= check_.max))
                    fail(owner, "'positions' must be {\"min\": ..., \"max\": ...} with 'min' not above 'max'");
            }
            if (config.contains("credibility")) {
                const std::string credibility = config.at("credibility").is_string() ? config.at("credibility").get<std::string>() : "";
                if (credibility != "credible" && credibility != "non_credible") fail(owner, "'credibility' must be \"credible\" or \"non_credible\"; leave it out for the effect as configured");
                credibility_ = credibility == "credible" ? Credibility::Credible : Credibility::NonCredible;
                const bool by_nature_non_credible = effect_ == Effect::OutOfRange || effect_ == Effect::InvalidState || (effect_ == Effect::Quality && validity_ == tase2::QUALITY_VALIDITY_INVALID);
                if (credibility_ == Credibility::NonCredible && !config.contains("plausibility") && !by_nature_non_credible) {
                    // Without a check to fail: the values of the effect, and the mark of a message whose protection
                    // fails. An effect that is non-credible by nature keeps NonCredible: its dump is the one of before
                    credibility_ = Credibility::NonCredibleMark;
                }
                const bool credible_only = effect_ == Effect::Frozen || effect_ == Effect::Replay || effect_ == Effect::WrongState ||
                                           (effect_ == Effect::Quality && validity_ == tase2::QUALITY_VALIDITY_QUESTIONABLE);
                if (credibility_ == Credibility::Credible && by_nature_non_credible) fail(owner, "is non-credible by nature: it cannot be \"credible\"");
                if (credibility_ == Credibility::NonCredible && credible_only)
                    fail(owner, "cannot be \"non_credible\" with a 'plausibility': it delivers values that were or could be true and pass the check; use constant, "
                                "out_of_range, invalid_state or quality \"invalid\", or leave 'plausibility' out for a message that only fails the verification of "
                                "its protection");
                // An effect non-credible by nature without "plausibility" needs its range only (below), not a check
                const bool range_only = by_nature_non_credible && !config.contains("plausibility");
                if (effect_ != Effect::Quality && credibility_ != Credibility::NonCredibleMark && !range_only) {
                    if (!config.contains("plausibility") || !check_.testsAnything())
                        fail(owner, "'credibility' needs a 'plausibility' check (abs_tolerance, rel_tolerance, max_rate, min, max)");
                    if (credibility_ == Credibility::NonCredible && !check_.tests_deviation && !check_.testsRange())
                        fail(owner, "\"non_credible\" needs a tolerance (abs_tolerance, rel_tolerance) or a range (min, max) in 'plausibility': a rate alone cannot always be broken");
                }
            }
            if (needs_range) {
                if (needs_both_bounds && !(std::isfinite(check_.min) && std::isfinite(check_.max)))
                    fail(owner, "give the valid positions as \"positions\": {\"min\": ..., \"max\": ...} (or as the range of \"plausibility\" when the values are also checked)");
                if (effect_ == Effect::OutOfRange && !std::isfinite(low_side_ ? check_.min : check_.max))
                    fail(owner, std::string("give the range to leave as \"plausibility\": {\"") + (low_side_ ? "min" : "max") + "\": ...}");
            }
            if (effect_ == Effect::OutOfRange) {
                // The value delivered: beyond the bound by 'margin' times the width of the range (of the bound itself for a
                // range with one bound or no width)
                const double width = std::isfinite(check_.max - check_.min) && check_.max > check_.min ? check_.max - check_.min
                                                                                                       : std::max(1.0, std::fabs(low_side_ ? check_.min : check_.max));
                b_ = a_ * width;
                const double delivered = low_side_ ? check_.min - b_ : check_.max + b_;
                if (!std::isfinite(delivered)) fail(owner, "'margin' is too large: the value delivered would not be a finite number");
                if (low_side_ ? !(delivered < check_.min) : !(delivered > check_.max))
                    fail(owner, "'margin' is too small: the value delivered would not be out of the range (the margin is a fraction of the width of the range)");
            }
            if (effect_ == Effect::InvalidState) {
                a_ = config.contains("value") ? numberOf(config, "value", owner) : std::floor(check_.max) + 1.0;
                if (a_ != std::round(a_)) fail(owner, "'value' must be a whole number (a position)");
                if (a_ >= check_.min && a_ <= check_.max) fail(owner, "'value' must be out of the valid positions");
            }
            if (effect_ == Effect::WrongState && std::isfinite(check_.min) != std::isfinite(check_.max))
                fail(owner, "give both bounds of the valid positions ('min' and 'max' of 'positions' or of 'plausibility'), or neither (the positions are then 0 and 1)");

            deriveFromCredibility();
            const bool tracks_last = credibility_ == Credibility::Credible && check_.testsRate() && effect_ != Effect::Quality;
            needs_state_ = effect_ == Effect::Frozen || effect_ == Effect::Replay || tracks_last;
            needs_hash_ = needs_state_ || share_threshold_ != std::numeric_limits<uint64_t>::max();
        }

        // --- Message path ------------------------------------------------------------------------------------------------

        bool selectedByText(const InformationReceived& info, uint64_t& hash, bool& hashed) const {
            return integrity::selectedByText(info, topic_patterns_, signal_patterns_, listed_hashes_, listed_lengths_, hash, hashed);
        }

        void applyTo(InformationReceived& info, bool is_control) {
            const double t = info.time_received;
            if (!(t >= from_ && t < to_)) return;
            const uint32_t kind = integrity::kindOf(info, is_control);
            uint64_t hash = 0;
            bool hashed = false;
            if (!(kind & kinds_)) {
                // Counted when the identifier and the topic are selected, so that the state says why nothing happens
                if (kind && (!selects_by_text_ || selectedByText(info, hash, hashed))) other_kind_++;
                return;
            }
            if (selects_by_text_ && !selectedByText(info, hash, hashed)) return;
            integrity::SignalState* signal = nullptr;
            if (needs_hash_) {
                if (!hashed) hash = integrity::hashIdentifier(info.id);
                if (!integrity::inShare(hash, selection_seed_, share_threshold_)) return;  // not in the share: decided by the identifier
                if (needs_state_) {
                    signal = stateOf(hash);
                    if (!signal) {
                        over_capacity_++;
                        return;
                    }
                }
            }
            corrupt(info, kind, t, signal);
        }

        // --- Per-signal state ----------------------------------------------------------------------------------------------

        /** The state of the signal of hash 'key', created at its first message; null when max_signals are already kept. */
        integrity::SignalState* stateOf(uint64_t key) {
            if (index_.empty()) rebuildIndex();
            const size_t mask = index_.size() - 1;
            size_t slot = static_cast<size_t>(splitmix64(key)) & mask;
            while (index_[slot] != kEmptySlot) {
                if (signals_[index_[slot]].key == key) return &signals_[index_[slot]];
                slot = (slot + 1) & mask;
            }
            if (signals_.size() >= max_signals_) return nullptr;
            integrity::SignalState created;
            created.key = key;
            signals_.push_back(created);
            if (effect_ == Effect::Replay) replay_.resize(signals_.size() * max_samples_);
            if (signals_.size() * 2 > index_.size()) {
                rebuildIndex();
            } else {
                index_[slot] = static_cast<uint32_t>(signals_.size() - 1);
            }
            return &signals_.back();
        }

        void rebuildIndex() {
            size_t size = 16;
            while (size < signals_.size() * 4) size *= 2;
            index_.assign(size, kEmptySlot);
            const size_t mask = size - 1;
            for (size_t i = 0; i < signals_.size(); i++) {
                size_t slot = static_cast<size_t>(splitmix64(signals_[i].key)) & mask;
                while (index_[slot] != kEmptySlot) slot = (slot + 1) & mask;
                index_[slot] = static_cast<uint32_t>(i);
            }
        }

        // --- Effects ---------------------------------------------------------------------------------------------------

        double uniform() {
            return std::uniform_real_distribution<double>(0.0, 1.0)(random_generator_);
        }

        /** The value as the message will hold it: a boolean or an integer when the message has one. */
        static double held(double v, bool is_bool, bool is_int) {
            if (is_bool) return v >= 0.5 ? 1.0 : 0.0;
            if (is_int) return std::round(std::clamp(v, static_cast<double>(INT_MIN), static_cast<double>(INT_MAX)));
            return v;
        }

        void corrupt(InformationReceived& info, uint32_t kind, double t, integrity::SignalState* signal) {
            if (effect_ == Effect::Quality) {
                if (!info.tase2_data) {
                    not_applicable_++;
                    return;
                }
                // A message already flagged invalid is not raised to questionable: it would pass a check it fails
                if (validity_ == tase2::QUALITY_VALIDITY_QUESTIONABLE && info.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID) return notApplicable();
                if (info.tase2_data->validity != validity_) {
                    info.tase2_data->validity = validity_;
                    message_mark::current() |= mark_;
                    corrupted_++;
                }
                return;
            }

            const bool is_bool = std::holds_alternative<bool>(info.value.value);
            const bool is_int = std::holds_alternative<int>(info.value.value);
            const double x = info.value.to_double();
            // A status signal and a boolean are states for every effect. A state effect also takes as a position an
            // integer control (an order; for the other effects it is a set-point, a number like a real one) and the
            // real number of an analogue signal it was told to act on.
            const bool is_state = kind == kStatus || is_bool || (isStateEffect() && (kind == kControl ? is_int : kind == kAnalogue));
            // A real number that is not a whole number is not a position (asked by the state effects only)
            const auto isPosition = [&] { return is_int || x == std::round(x); };
            const double scale = relative_ ? std::fabs(x) : 1.0;
            double candidate = x;
            bool acts = true;  // false: this message is not touched by the effect (a spike that does not come, the recording)
            switch (effect_) {
                case Effect::Bias:
                    if (is_bool) return notApplicable();
                    candidate = x + a_ * scale;
                    break;
                case Effect::Gain:
                    if (is_bool) return notApplicable();
                    candidate = x * a_;
                    break;
                case Effect::Drift:
                    if (is_bool) return notApplicable();
                    candidate = x + std::clamp(a_ * (t - from_), -b_, b_) * scale;
                    break;
                case Effect::Noise:
                    if (is_bool) return notApplicable();
                    candidate = a_ > 0 ? x + std::normal_distribution<double>(0.0, 1.0)(random_generator_) * a_ * scale : x;
                    break;
                case Effect::Spikes: {
                    if (is_bool) return notApplicable();
                    const double u = uniform();
                    acts = u < b_;
                    if (acts) candidate = u < 0.5 * b_ ? x + a_ * scale : x - a_ * scale;
                    break;
                }
                case Effect::Constant:
                    candidate = a_;
                    break;
                case Effect::OutOfRange:
                    if (is_bool) return notApplicable();
                    // An integer leaves the range by at least one
                    candidate = low_side_ ? check_.min - (is_int ? std::max(1.0, std::ceil(b_)) : b_) : check_.max + (is_int ? std::max(1.0, std::ceil(b_)) : b_);
                    break;
                case Effect::Frozen:
                    if (!signal->has_reference) {
                        signal->reference = x;
                        signal->has_reference = 1;
                    }
                    candidate = signal->reference;
                    break;
                case Effect::Replay: {
                    const double offset = t - b_;
                    integrity::ReplaySample* samples = &replay_[static_cast<size_t>(signal - signals_.data()) * max_samples_];
                    if (offset < 0) {
                        acts = false;  // a message of before the recording, arriving late
                    } else if (offset < a_) {
                        // Recording: the message passes as it is. Kept in time order, whatever the order of arrival.
                        if (signal->recorded < max_samples_) {
                            uint32_t at = signal->recorded++;
                            for (; at > 0 && samples[at - 1].offset > offset; at--) samples[at] = samples[at - 1];
                            samples[at] = {offset, x};
                        }
                        acts = false;
                    } else if (signal->recorded == 0) {
                        nothing_recorded_++;
                        acts = false;
                    } else {
                        // The value that was in force at the same point of the recorded window; before its first value,
                        // the one in force at its end (the loop)
                        const double position = std::fmod(offset - a_, a_);
                        const integrity::ReplaySample* begin = samples;
                        const integrity::ReplaySample* end = samples + signal->recorded;
                        const integrity::ReplaySample* after = std::upper_bound(begin, end, position, [](double p, const integrity::ReplaySample& s) { return p < s.offset; });
                        candidate = after == begin ? (end - 1)->value : (after - 1)->value;
                    }
                    break;
                }
                case Effect::WrongState: {
                    if (!is_state || !isPosition()) return notApplicable();
                    if (is_bool) {
                        candidate = x >= 0.5 ? 0.0 : 1.0;
                    } else {
                        // The next valid position, the first one after the last (0 and 1 without a declared range)
                        const double low = std::isfinite(check_.min) ? std::ceil(check_.min) : 0.0;
                        const double high = std::isfinite(check_.max) ? std::floor(check_.max) : std::max(low, 1.0);
                        if (high <= low) return notApplicable();  // a single valid position: no other one
                        const double position = std::round(x);
                        candidate = position < low || position >= high ? low : position + 1.0;
                    }
                    break;
                }
                case Effect::InvalidState:
                    if (is_bool || !is_state || !isPosition()) return notApplicable();
                    candidate = a_;
                    break;
                case Effect::Quality:
                    break;  // handled above
            }

            double value = held(candidate, is_bool, is_int);
            if (judges_) {
                Observation o;
                o.true_value = x;
                o.is_state = is_state;
                o.invalid_quality = info.tase2_data && info.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID;
                // The rate is judged against the last value this function delivered for the signal, in the order of
                // delivery (a late message counts like any other); at the first message of the signal in the window,
                // against the true value: a credible falsification starts from it
                const bool tracks_last = credibility_ == Credibility::Credible && check_.testsRate() && signal;
                if (tracks_last) {
                    o.has_last = true;
                    o.last_value = signal->has_last ? signal->last_value : x;
                    o.elapsed = signal->has_last ? t - signal->last_time : 0.0;
                }
                if (credibility_ == Credibility::Credible) {
                    if (!makeCredible(value, candidate, o, is_bool, is_int)) {
                        implausible_input_++;
                        value = x;
                    }
                } else if (credibility_ == Credibility::NonCredible && acts) {
                    if (!makeNonCredible(value, candidate, o, is_bool, is_int)) {
                        not_falsifiable_++;
                        value = x;
                    }
                }
                if (tracks_last && std::isfinite(value)) {  // what is not a number is not a value to move away from
                    signal->has_last = 1;
                    signal->last_value = value;
                    signal->last_time = t;
                }
            }
            if (value != x && !(std::isnan(value) && std::isnan(x))) {
                info.value.update(value);
                message_mark::current() |= mark_;
                corrupted_++;
            }
        }

        void notApplicable() {
            not_applicable_++;
        }

        bool isStateEffect() const {
            return effect_ == Effect::WrongState || effect_ == Effect::InvalidState;
        }

        // --- Credibility -----------------------------------------------------------------------------------------------

        /** One step from v towards 'target', in what the message can hold. */
        static double stepTowards(double v, double target, bool is_int) {
            if (v == target) return v;
            if (is_int) return v < target ? v + 1.0 : v - 1.0;
            return std::nextafter(v, target);
        }

        /**
         * Bring 'value' (the effect's 'candidate' as the message holds it) to the nearest value that passes the check.
         * False when the true value itself does not pass: nothing credible can be delivered.
         */
        bool makeCredible(double& value, double candidate, Observation o, bool is_bool, bool is_int) const {
            const double x = o.true_value;
            o.value = x;
            if (!isPlausible(check_, o)) return false;
            o.value = value;
            if (isPlausible(check_, o)) return true;
            // The plausible values form an interval around the true value: the range, the tolerance, and from the last
            // value delivered what the rate allows or what the true value itself did
            double low = check_.min, high = check_.max;
            if (!o.is_state) {
                if (check_.tests_deviation) {
                    const double tolerance = check_.tolerance(x);
                    low = std::max(low, x - tolerance);
                    high = std::min(high, x + tolerance);
                }
                if (check_.testsRate() && o.has_last) {
                    const double step = check_.max_rate * std::fabs(o.elapsed);
                    low = std::max(low, std::min(o.last_value - step, x));
                    high = std::min(high, std::max(o.last_value + step, x));
                }
            }
            value = held(std::clamp(candidate, low, high), is_bool, is_int);
            // Rounding (of the arithmetic, or to an integer) may leave the value just outside: step back towards the true one
            for (int i = 0; i < 8; i++) {
                o.value = value;
                if (isPlausible(check_, o)) return true;
                value = stepTowards(value, x, is_int || is_bool);
            }
            value = x;
            return true;
        }

        /**
         * Make 'value' fail the check, keeping it when it already does. False when no value the message can hold fails.
         */
        bool makeNonCredible(double& value, double candidate, Observation o, bool is_bool, bool is_int) const {
            const double x = o.true_value;
            o.value = value;
            if (!isPlausible(check_, o)) return true;
            if (is_bool) return false;  // both booleans are valid states
            const bool up = candidate >= x;
            const auto fails = [&](double v) {
                // A few steps further out absorb the rounding
                const double away = up ? kForever : -kForever;
                for (int i = 0; i < 8; i++) {
                    o.value = held(v, is_bool, is_int);
                    if (!isPlausible(check_, o)) {
                        value = o.value;
                        return true;
                    }
                    v = stepTowards(o.value, away, is_int);
                }
                return false;
            };
            if (!o.is_state && check_.tests_deviation) {
                const double tolerance = check_.tolerance(x);
                if (tolerance > 0 && fails(up ? x + kNonCredibleFactor * tolerance : x - kNonCredibleFactor * tolerance)) return true;
            }
            // Out of the declared range, on the side the effect went if that side has a bound
            const double width = std::isfinite(check_.max - check_.min) && check_.max > check_.min ? check_.max - check_.min : 0.0;
            const auto beyond = [&](bool high_side) {
                const double bound = high_side ? check_.max : check_.min;
                if (!std::isfinite(bound)) return false;
                const double margin = o.is_state ? 1.0 : 0.1 * (width > 0 ? width : std::max(1.0, std::fabs(bound)));  // as out_of_range
                return fails(high_side ? bound + margin : bound - margin);
            };
            return beyond(up) || beyond(!up);
        }

        // --- Data --------------------------------------------------------------------------------------------------------

        static constexpr uint32_t kEmptySlot = std::numeric_limits<uint32_t>::max();

        Effect effect_ = Effect::Bias;
        double a_ = 0.0;           // main parameter of the effect (bias, factor, rate, deviation, magnitude, constant, margin, record)
        double b_ = 0.0;           // second one (cap, probability, distance beyond the range, time at which the recording starts)
        bool relative_ = false;
        bool low_side_ = false;
        int validity_ = tase2::QUALITY_VALIDITY_QUESTIONABLE;
        uint32_t max_samples_ = 32;

        uint32_t kinds_ = kAnalogue;
        std::vector<integrity::Pattern> signal_patterns_;
        std::vector<integrity::Pattern> topic_patterns_;
        std::vector<uint64_t> listed_hashes_;  // sorted hashes of a long list of identifiers
        uint64_t listed_lengths_ = 0;          // bit n: an identifier of the long list has n characters (63: or more)
        uint64_t share_threshold_ = std::numeric_limits<uint64_t>::max();
        uint64_t selection_seed_ = 0;

        double from_ = 0.0;
        double to_ = kForever;

        Credibility credibility_ = Credibility::AsConfigured;
        Plausibility check_;
        bool judges_ = false;  // the values are judged against check_: "credible", or "non_credible" with a plausibility (not dumped)
        uint8_t mark_ = 0;     // set on every message the function changes: message_mark::kNonCredible when non-credible (not dumped)

        bool needs_hash_ = false;
        bool needs_state_ = false;
        uint32_t max_signals_ = 65536;
        std::vector<integrity::SignalState> signals_;
        std::vector<integrity::ReplaySample> replay_;  // max_samples_ entries per signal
        std::vector<uint32_t> index_;                  // open-addressing table over signals_ (not part of the dump)
        bool selects_by_text_ = false;

        uint64_t corrupted_ = 0;
        uint64_t not_applicable_ = 0;
        uint64_t over_capacity_ = 0;
        uint64_t implausible_input_ = 0;
        uint64_t not_falsifiable_ = 0;
        uint64_t nothing_recorded_ = 0;
        uint64_t other_kind_ = 0;  // messages of the window that pass the identifiers and topics but are of another kind
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::IntegrityFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::IntegrityFunction);

#endif // IFM_INTEGRITY_FUNCTIONS_H
