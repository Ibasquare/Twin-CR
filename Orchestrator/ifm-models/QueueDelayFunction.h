/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_QUEUE_DELAY_FUNCTION_H
#define IFM_QUEUE_DELAY_FUNCTION_H

#include "ContingencyPatterns.h"
#include "DelayFunctions.h"
#include "QueueingProcesses.h"
#include "QueueSteadyState.h"
#include "RelativeTimes.h"
#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <ser20/types/array.hpp>
#include <ser20/types/optional.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

/**
 * Queue delay function of the ifm-models library.
 *
 * The element is a FIFO queue in front of 'servers' identical non-preemptive servers. A message crossing it waits for
 * the work ahead of it (the IFM messages already scheduled on the servers and, optionally, the backlog of a fluid
 * background load), is served, then travels for the propagation delay. Because the state is shared by every message
 * crossing the element, a congested element slows down every path through it, and a burst emitted at one instant
 * is serialised instead of being delivered at once.
 *
 *   {"type": "queue",
 *    "link_rate_bps": 64000, "message_size_bytes": 60,      // service = size * 8 / rate (rate may vary in time)
 *    "message_sizes_bytes": {"TM": 28, "TS": 20, "control": 40},  // optional sizes per class of message, see below
 *    "service_time": {"type": "exponential", "mean": 0.002}, // or a service time distribution instead of the above
 *    "service_rate_factor": 1.0,                            // optional, with 'service_time': the service time is divided
 *                                                           // by it (may vary in time; a reduced capacity is below 1)
 *    "servers": 1,
 *    "propagation_delay": 0.01,                             // after service, not queued (seconds, may vary in time)
 *    "max_queue_messages": 50,                              // optional: messages in the element, waiting or in service
 *    "max_backlog_seconds": 2.0,                            // optional: buffer as seconds of work, background included
 *    "max_queue_bytes": 16000,                              // optional: the same buffer in bytes (constant link rate)
 *    "background_load": {"type": "ramp", "start": 40, "end": 50, "from": 0, "to": 1.5},  // optional, single server
 *    "pause": {"start": 40, "end": 50},                     // optional: the servers serve nothing in between, see below
 *    "fluid_step": 0.01, "history_window": 60,
 *    "offered_messages_per_second": 84,                     // optional: declared load, see "Steady state" below
 *    "coupling_step": 1.0}                                  // optional: see "Spread arrivals" below
 *
 * A message is lost (applyWithLoss returns true) when it finds 'max_queue_messages' messages in the element or when
 * the work ahead of it plus its own service exceeds the buffer ('max_backlog_seconds', 'max_queue_bytes').
 *
 * Steady state. With 'offered_messages_per_second', an element whose wait has a closed form under that load (an
 * exponential service with a constant mean and no shift, or a constant link rate with one message size on one
 * server, at a utilisation below 1) does not schedule its messages: each one waits with the probability of the
 * closed form, for an exponential time, then takes its own service and the propagation (QueueSteadyState.h). This is
 * the sojourn of an M/M/1 or M/M/c queue (for one exponential server it is itself exponential and drawn at once), and
 * for a constant service it has the exact mean and probability of waiting. No message is lost by the buffer in this mode. An element without a closed form is simulated as if the
 * key were absent.
 * While a flood ('background_load') or a capacity changed by a pattern acts on the element, it is simulated message
 * by message as described above; it goes back to the steady state when the pattern has ended, by a "clear" or by its
 * own duration, and what it left in the queue has drained. A change of the propagation delay alone ("latency") keeps
 * the element in its steady state.
 *
 * Spread arrivals. The orchestrator emits the messages of a coupling step at one instant, so a simulated queue first
 * shows the delay of that batch: at 70 % of its capacity an element receives 0.7 s of work at once. With
 * 'coupling_step' (the length of the step, in seconds) the element schedules its messages one after the other at the
 * instants of a random stream that runs at the rate it observes and stays on the step that ends when the messages are
 * sent (see spreadInstant()), and the time a message spends in the element there is added to its real arrival. The
 * queue then shows the delays of its steady state, to which a contingency adds its effect. The buffers and the loss
 * rule apply in that time. 'coupling_step' can be given with or without 'offered_messages_per_second'.
 *
 * Pause. During a 'pause' no server works. What arrives waits in the buffer, a message in service when the pause
 * starts is finished after its end, and from the end on the queue is served at its capacity, in the order of the
 * arrivals. The buffers hold what is in the element, not the wait for the end of the pause: the work left to do
 * ('max_backlog_seconds', 'max_queue_bytes') or the messages present ('max_queue_messages'); a background load keeps
 * arriving and fills the buffer. The queue follows the clock of its servers, which stops during a pause
 * (ServerPauses): a queue without a pause does nothing of this. A delivery time that the queue has given cannot move:
 * a message that it processed before it knew of the pause keeps its time, its work staying ahead of what arrives
 * during the pause. A message whose work waits for a pause that is not over is held instead, when the owner of the
 * queue can keep it (setHolding(), on for the elements of a network): its time is given when the pause is over, by
 * release(), so a pause ended early, shortened or lengthened moves it as it moves the messages that arrive later. At
 * the natural end it is the time that a queue that does not hold gives. An element in steady state is simulated from
 * the command that brings the pause until what was held has left.
 *
 * Message sizes. 'message_sizes_bytes' gives a size per class of message; a class is a TASE.2 signalisation type
 * ("TS", "TC", "TVC", "TM", "CG") or a kind ("measurement", "control"). A message takes the size of its signalisation
 * type if it has one that is listed, else of its kind if listed, else 'message_size_bytes'. The size of a message is
 * read from a 12-entry table, so sizes cost nothing measurable per message; sizes per signal identifier are not
 * offered because they would need a string lookup for every message on every element.
 *
 * Live changes. When a queue is given a new "queue" description (Game Master command), it keeps its state: the
 * messages already scheduled, the backlog of the background load and its counters. The parameters are replaced by
 * the new description, or only the listed ones with "update": true (a null value removes a parameter), so a trainer can
 * start a flood with {"type": "queue", "update": true, "relative_times": true, "background_load": {...}} without
 * restating the link. "reset": true starts from an empty queue instead. A named contingency does the same with a few
 * parameters: {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "duration": 60} (ContingencyPatterns.h). While
 * a pattern acts, the description holds the values to come back to under "_nominal", the parameters the pattern
 * had to add under "_added" and the patterns in force under "_patterns", which the state names with their windows
 * ("patterns"); a "clear" leaves the description exactly as it was before the first pattern.
 */
namespace ifm {

class QueueDelay: public DelayFunction {
    public:
        QueueDelay() = default;  // Default constructor needed for deserialization

        /** 'j' with absolute times (see resolveRelativeTimes). */
        static std::shared_ptr<QueueDelay> fromJson(const nlohmann::json& j, uint64_t seed, double now) {
            if (j.value("update", false))
                throw std::invalid_argument("Delay function 'queue': \"update\": true needs an existing queue on the element; give the full description");
            auto q = std::make_shared<QueueDelay>();
            q->p_ = Parameters::parse(j);
            q->schedules_.resize(static_cast<size_t>(q->p_.servers));
            if (q->p_.background) q->background_ = FluidBacklog(*q->p_.background, now, q->p_.fluid_step, q->p_.max_backlog_seconds);
            q->patterns_ = patternsOf(j);
            q->described_pause_ = pauseOf(j);
            if (q->described_pause_ && q->described_pause_->end > now) q->pause(q->described_pause_->start, q->described_pause_->end, now);
            q->rng_ = Rng(seed);
            q->activation_time_ = now;
            q->draining_ = now < q->p_.simulate_until;  // a flood or a change of capacity written in the description
            return q;
        }

        bool applyWithLoss(InformationReceived& info) override {
            if (p_.steady) {
                const double sent = std::min(info.time_sent, info.time_received);
                if (sent > now_) now_ = sent;
                if (steadyAt(info.time_received, sent)) return applySteadyState(info);
            }
            const double arrival = info.time_received;
            first_arrival_ = std::min(first_arrival_, arrival);
            if (arrival > latest_arrival_) latest_arrival_ = arrival;
            // History that no future message can see is dropped. A message is sent at or before the current simulation
            // time and never arrives before it, so nothing will arrive before the latest send time seen: this bound is
            // exact and keeps about one coupling step of history. 'history_window' is the fallback for callers whose
            // send times carry no information.
            const double sent = std::min(info.time_sent, arrival);
            if (sent > now_) now_ = sent;
            double horizon = std::max(now_, latest_arrival_ - p_.history_window) - p_.coupling_step;
            if (p_.coupling_step > 0) {
                // The orchestrator emits the messages of a coupling step at one instant. With 'coupling_step' the queue
                // is simulated in a time where they are spread: the message is scheduled at an instant of the stream
                // of the element, and the time it spends in the element there is added to its real arrival. A message
                // is scheduled up to one coupling step before its arrival, and the stream places the next ones after
                // its last instant, a few steps behind at most. 'history_window' has the last word: a stream that it
                // leaves behind places nothing (see spreadInstant()).
                if (stream_ < horizon) horizon = std::max(stream_, latest_arrival_ - p_.history_window - p_.coupling_step);
                dropHistoryBefore(horizon);
                const Spread spread = spreadInstant(arrival, sent);
                return schedule<true>(info, arrival, spread.instant, spread.seen, spread.in_order);
            }
            dropHistoryBefore(horizon);
            return schedule<false>(info, arrival, arrival, arrival, true);
        }

        /** Without loss reporting (unit tests, benchmarks); a lost message keeps its arrival time. */
        void apply(InformationReceived& info) override {
            applyWithLoss(info);
        }

        /**
         * Holding (DelayFunction::setHolding). A message whose time depends on a pause that is not over at the latest
         * send time seen (a pause that starts before its work is done and ends after that time) is held: its
         * counters, its buffer accounting and its place in the schedules are those of any other message, only the time
         * it leaves is left open. This includes a message that reaches the queue after the end the pause has then,
         * whose time depends on the pause through the work ahead of it.
         *
         * release() gives it its time once every pause that starts before its work is done is over. While the
         * pauses are those it was held for (the natural end, or a command that kept them) it is the time the queue
         * would have given at once, bit for bit. A command that moves the pauses (a "clear", a shorter, a longer or
         * a later stall) schedules again what the queue saw since the command that brought the pause: from then on,
         * while a pause is to come, the queue keeps a copy of itself and a log of the inputs of every message and
         * command; a command that moves the pauses, while a held message waits or a message of the log has not
         * arrived, puts the copy back with the pauses as they are now and schedules the log again, in the same order
         * (replay()). The servers are then those of a queue that had these pauses from the start of the pause: each
         * one serves one message at a time. Only the times of the held messages come from the second pass. A message
         * that the queue did not hold, or has let go, keeps the time it was given, even when a moved pause now covers
         * its arrival: the servers do its work where the second pass places it. One that the queue lost stays lost;
         * a held message that the second pass loses (a longer stall fills the buffer) is lost then, and counted. The
         * log keeps only what a command can still change (fold()); with too many messages on their way the held
         * messages get their times for good.
         * The propagation delay is added with the description in force at the release.
         */
        bool setHolding(bool on) override {
            holding_ = on;
            if (on && paused_) keepACopy(now_);
            return true;
        }

        bool wasHeld() override {
            const bool held = last_held_;
            last_held_ = false;
            return held;
        }

        bool mayHold() const override { return holding_ && (paused_ || hold_); }

        size_t held() const override { return hold_ ? hold_->held.size() : 0; }

        /**
         * A pause on [start, end) that the queue knows from 'now' on, outside its description (tests: a reference queue
         * that had from the start the pauses that commands gave another one).
         */
        void pauseFromStart(double start, double end, double now) { pause(start, end, now); }

        /** Room kept for held messages (tests): none once nothing is held. */
        size_t heldCapacity() const { return hold_ ? hold_->held.capacity() : 0; }

        /** Whether the queue keeps a copy of itself to schedule again (tests). */
        bool keepsACopy() const { return hold_ && !hold_->copy.empty(); }

        /** Entries of the log kept to schedule again, and bytes of the copy (tests). */
        size_t logLength() const { return hold_ ? hold_->log.size() : 0; }
        size_t copyBytes() const { return hold_ ? hold_->copy.size() : 0; }

        /** The state as a dump has it, what the queue holds aside (tests). */
        std::string stateBytes() {
            std::ostringstream out(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(out);
                serializeState(ar);
            }
            return std::move(out).str();
        }

        // The log: a fold is tried once it has kFoldFirst entries (fold()); the queue gives up scheduling again when more
        // than kOnTheirWay entries are behind one that has not arrived (about the messages the queue receives per
        // second times the longest way of those on their way). kFoldFirst bounds the log of a queue whose messages
        // arrive when they are sent; kLogMax bounds it in any case (32 bytes an entry: 4 MB)
        static constexpr size_t kFoldFirst = 256;
        static constexpr size_t kOnTheirWay = 65536;
        static constexpr size_t kLogMax = 2 * kOnTheirWay;
        // Tests only: the length at which the first fold is tried, and a check that a fold leaves the queue as it was
        static inline size_t fold_first_ = kFoldFirst;
        static inline bool check_folds_ = false;
        static inline uint64_t folds_ = 0, fold_mismatches_ = 0;

        double nextRelease() const override { return hold_ ? hold_->next_release : std::numeric_limits<double>::infinity(); }

        /**
         * Injected messages reach the element (DelayFunction::simulateUntil): a queue in its steady state is simulated
         * message by message for the arrivals before 'until', as during a flood, and goes back to its steady state
         * once what they left has drained (steadyAt()). A simulated queue sees them one by one already.
         */
        Simulation simulateUntil(double until, double now) override {
            (void) now;
            if (!p_.steady || !(until > p_.simulate_until)) return {};
            const Simulation before{true, p_.simulate_until, draining_, served_ + dropped_};
            p_.simulate_until = until;
            draining_ = true;
            return before;
        }

        /**
         * A message that enters the queue is served, held (served) or lost (dropped): with neither counter changed it
         * did not enter, and nothing else changed the queue since simulateUntil().
         */
        void undoUnlessEntered(const Simulation& before) override {
            if (!before.changed || served_ + dropped_ != before.seen) return;
            p_.simulate_until = before.until;
            draining_ = before.draining;
        }

        void release(double now, std::vector<Released>& released) override {
            if (!hold_ || hold_->held.empty()) return;
            HoldState& h = *hold_;
            double next = std::numeric_limits<double>::infinity();
            size_t kept = 0;
            for (size_t i = 0; i < h.held.size(); i++) {
                const HeldMessage& m = h.held[i];
                if (m.state == kLostAgain) {
                    released.push_back({i, m.arrival, true});
                    if (m.log < h.log.size()) h.log[m.log].outcome = kLost;
                    continue;
                }
                if (m.state == kGiven) {
                    released.push_back({i, m.decided});
                } else {
                    double leaves = m.decided;
                    if (m.state == kWaiting) {
                        const double depends = unfinishedBefore(m.done, now);
                        if (depends > now) {
                            next = std::min(next, depends);
                            if (kept != i) h.held[kept] = m;
                            kept++;
                            continue;
                        }
                        leaves = leavesAt(m);
                    }
                    released.push_back({i, leaves + p_.propagation(leaves)});
                }
                if (m.log < h.log.size()) h.log[m.log].outcome = kLetGo;
            }
            h.held.resize(kept);
            h.next_release = next;
            if (kept == 0) {
                std::vector<HeldMessage>().swap(h.held);  // nothing is held any more: the memory goes back
                if (h.copy.empty() || !pauseToCome(now)) dropTheCopy();  // else the copy and its log stay (fold())
            }
        }

        /**
         * A new "queue" description is applied in place: the scheduled messages, the background backlog and the
         * counters are kept (see the header comment). Any other type, or "reset": true, replaces the function.
         */
        bool reconfigure(nlohmann::json& config, const nlohmann::json& current_config, double now, bool apply) override {
            if (!config.is_object()) return false;
            const std::string type = config.value("type", std::string());
            nlohmann::json effective;
            if (type == "pattern") {
                if (patterns::nameOf(config) == "clear" && !current_config.contains("_nominal") && !current_config.contains("background_load") &&
                    !current_config.contains("pause") && !current_config.contains("_patterns")) {
                    patterns::checkKeys(config, "clear", {});
                    config = current_config;  // no pattern acts on this queue: it stays as it is
                    return true;
                }
                // A named contingency (ContingencyPatterns.h): the few parameters of the queue that it changes
                const nlohmann::json current = resolveRelativeTimes(current_config, activation_time_);
                effective = expandQueuePattern(config, current, now);
                // A pattern writes a parameter that the description did not have (a propagation delay of 0, a service
                // rate factor of 1) in order to change it. Those are listed under "_added", so that a "clear" removes
                // them and leaves the description exactly as it was before the first pattern.
                nlohmann::json added = current.value("_added", nlohmann::json::array());
                if (patterns::nameOf(config) == "clear") {
                    for (const auto& key : added) effective[key.get<std::string>()] = nullptr;
                    effective["_added"] = nullptr;
                } else if (effective.contains("_nominal") && effective.at("_nominal").is_object()) {
                    for (const auto& [key, value] : effective.at("_nominal").items()) {
                        (void) value;
                        if (!current.contains(key) && std::find(added.begin(), added.end(), key) == added.end()) added.push_back(key);
                    }
                    if (!added.empty()) effective["_added"] = added;
                }
                effective["update"] = true;
            } else if (type == "queue" && !config.value("reset", false)) {
                effective = resolveRelativeTimes(config, now);
            } else {
                return false;
            }
            if (effective.value("update", false)) {
                // Only the listed parameters change: start from the current description, with its times made absolute
                nlohmann::json merged = resolveRelativeTimes(current_config, activation_time_);
                if (type != "pattern" && !effective.contains("_patterns") && !effective.contains("_nominal") && !effective.contains("_added")) {
                    // A parameter rewritten by hand is not the one of the pattern that had set it any more: it is the
                    // queue's own value, which "clear" leaves as it is
                    std::vector<std::string> keys;
                    for (const auto& [key, value] : effective.items()) {
                        (void) value;
                        keys.push_back(key);
                    }
                    nlohmann::json in_force = patterns::inForce(merged, keys, now);
                    if (merged.contains("_patterns")) effective["_patterns"] = in_force.empty() ? nlohmann::json(nullptr) : in_force;
                    nlohmann::json nominal = merged.value("_nominal", nlohmann::json::object());
                    nlohmann::json added = nlohmann::json::array();
                    for (const auto& key : keys) nominal.erase(key);
                    for (const auto& key : merged.value("_added", nlohmann::json::array()))
                        if (std::find(keys.begin(), keys.end(), key.get<std::string>()) == keys.end()) added.push_back(key);
                    // Once no pattern is in force, the parameters the patterns changed are at their final values: they
                    // are given back as "clear" would, and nothing is left recorded
                    if (in_force.empty()) {
                        for (const auto& [key, value] : nominal.items()) effective[key] = value;
                        for (const auto& key : added) effective[key.get<std::string>()] = nullptr;
                        nominal = nlohmann::json::object(), added = nlohmann::json::array();
                    }
                    if (merged.contains("_nominal")) effective["_nominal"] = nominal.empty() ? nlohmann::json(nullptr) : nominal;
                    if (merged.contains("_added")) effective["_added"] = added.empty() ? nlohmann::json(nullptr) : added;
                }
                for (auto& [key, value] : effective.items()) {
                    if (value.is_null()) merged.erase(key);
                    else merged[key] = value;
                }
                effective = std::move(merged);
            }
            effective.erase("update");
            effective.erase("reset");
            Parameters parameters = Parameters::parse(effective);  // throws on an invalid description
            std::vector<PatternInForce> in_force = patternsOf(effective);
            const size_t requested_servers = static_cast<size_t>(parameters.servers);
            const double server_now = paused_ ? pauses_.serverTimeFrom(now) : now;  // 'now' in the clock of the servers
            if (requested_servers < schedules_.size()) {
                const size_t busy_servers = static_cast<size_t>(std::count_if(
                    schedules_.begin(), schedules_.end(), [server_now](const ServerSchedule& schedule) { return schedule.busyUntil() > server_now; }));
                if (busy_servers > requested_servers)
                    throw std::invalid_argument("Delay function 'queue': cannot reduce 'servers' below the number with scheduled messages");
            }
            if (!apply) return true;

            const auto described_pause = pauseOf(effective);
            const bool same_pause = described_pause.has_value() == described_pause_.has_value() &&
                                    (!described_pause || (described_pause->start == described_pause_->start && described_pause->end == described_pause_->end));
            // The steady state may have given up the pauses (steadyAt()): then nothing can move any more
            if (hold_ && !hold_->copy.empty() && !paused_) letTheCopyGo(-std::numeric_limits<double>::infinity());
            if (hold_ && !hold_->copy.empty()) {
                // The pauses move: what is held and waits for a pause not over, and what has not arrived yet, is
                // scheduled again from the copy
                HoldState& h = *hold_;
                if (!same_pause && (waitsForAPause(now) || h.latest > now)) {
                    h.log.push_back({now, now, kCommand, static_cast<int32_t>(h.commands.size()), kDelivered});
                    h.commands.push_back(effective.dump());
                    h.latest = std::max(h.latest, now);
                    h.pauses.endAt(now);
                    if (described_pause && described_pause->end > now) h.pauses.add(std::max(described_pause->start, now), described_pause->end);
                    replay(now);
                    // A message folded into the copy (fold()) is not scheduled again. Its work ends at the instant a
                    // second pass gives it: from where it stands past the pauses the copy no longer has, the pauses
                    // of the copy as the command leaves them (HeldMessage::from)
                    for (auto& m : h.held)
                        if (m.log == kBeforeTheCopy && m.state == kWaiting) m.done = h.pauses.after(m.from, m.decided);
                    h.next_release = nextReleaseOf(now);
                    if (!paused_) forgetPausesAndCopy();
                    else if (!waitsForAPause(now)) letTheCopyGo(now);
                    config = std::move(effective);
                    return true;
                }
                if (same_pause) {
                    h.log.push_back({now, now, kCommand, static_cast<int32_t>(h.commands.size()), kDelivered});
                    h.commands.push_back(effective.dump());
                    h.latest = std::max(h.latest, now);
                } else {
                    // Nothing waits for the pauses: the times are given and the copy is of no use (a new one after)
                    letTheCopyGo(-std::numeric_limits<double>::infinity());
                }
            }
            install(std::move(parameters), std::move(in_force), described_pause, same_pause, now);
            keepACopy(now);
            config = std::move(effective);
            return true;
        }

        nlohmann::json state(double now) const override {
            double busy_until = -std::numeric_limits<double>::infinity();
            for (const auto& schedule : schedules_) busy_until = std::max(busy_until, schedule.busyUntil());
            if (paused_) busy_until = pauses_.simulationTime(busy_until);  // kept in the clock of the servers
            double elapsed = latest_arrival_ - first_arrival_;
            nlohmann::json s = {
                {"servers", schedules_.size()},
                {"served", served_},
                {"dropped", dropped_},
                {"busy_until", std::isfinite(busy_until) ? nlohmann::json(busy_until) : nlohmann::json(nullptr)},
                {"utilisation", elapsed > 0 ? busy_time_ / (elapsed * static_cast<double>(schedules_.size())) : 0.0},
            };
            if (background_ && (!paused_ || p_.background || last_backlog_ > 0)) s["background_backlog_seconds"] = last_backlog_;
            if (const auto* window = paused_ ? pauses_.at(now) : nullptr) s["paused_until"] = window->end;
            for (const auto& pattern : patterns_) {
                if (now >= pattern.to + pattern.recovery) continue;  // over
                nlohmann::json entry = {{"pattern", pattern.name}, {"from", pattern.from}};
                if (std::isfinite(pattern.to)) entry["to"] = pattern.to;
                if (pattern.recovery > 0) entry["recovery"] = pattern.recovery;
                s["patterns"].push_back(std::move(entry));
            }
            if (reconfigurations_ > 0) s["live_changes"] = reconfigurations_;
            if (given_up_ > 0) s["held_given_for_good"] = given_up_;
            if (p_.offered_rate > 0 || p_.coupling_step > 0) s["mode"] = p_.steady && now >= p_.simulate_until && !draining_ ? "steady_state" : "simulated";
            return s;
        }

        uint64_t served() const { return served_; }
        uint64_t dropped() const { return dropped_; }

        /** Scheduled busy periods and recorded arrival and departure instants kept in memory (tests, benchmarks). */
        size_t historySize() const {
            size_t n = arrivals_.size() + departures_.size();
            for (const auto& schedule : schedules_) n += schedule.periods();
            return n;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            serializeState(ar);
            ar(holding_, hold_, given_up_);
        }

        /** Everything but what the queue holds: also the copy that replay() puts back. */
        template<class Archive>
        void serializeState(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), p_, schedules_, background_, arrivals_, departures_, first_arrival_, latest_arrival_,
               now_, pruned_until_, activation_time_, served_, dropped_, reconfigurations_, busy_time_, last_backlog_, draining_,
               stream_, step_start_, step_messages_, stream_rate_, pauses_, paused_, described_pause_, kept_from_, patterns_);
            serializeEngine(ar, rng_);
        }

    private:
        /** A message held (hold()): what release() needs to give it its time. */
        struct HeldMessage {
            double arrival;
            double seen;
            double done;      // the end of its work, in simulation time, with the pauses as they are
            double decided;   // kWaiting: its work in the clock of the servers left from 'from'; kDecided: the time it
                              // leaves the servers; kGiven: its time_received
            double from;      // kWaiting: 'seen', or, once folded, where its work stands past the pauses fold() took
                              // out of the copy: 'done' is h.pauses.after(from, decided) whatever the pauses after
            uint32_t log;     // its entry in the log of the copy; kBeforeTheCopy for one held before the copy was made
            bool spread;
            uint8_t state;    // kWaiting, kDecided, kGiven, kLostAgain

            template<class Archive>
            void serialize(Archive& ar) {
                ar(arrival, seen, done, decided, from, log, spread, state);
            }
        };
        // kWaiting: its time is read with the pauses at the release; kDecided: it leaves the servers at 'decided', as
        // the pauses were when they could not move any more (letTheCopyGo()); kGiven: scheduled again, the queue gave
        // it a time at once (replay()); kLostAgain: scheduled again, it was lost
        static constexpr uint8_t kWaiting = 0, kDecided = 1, kGiven = 2, kLostAgain = 3;
        static constexpr uint32_t kBeforeTheCopy = std::numeric_limits<uint32_t>::max();

        /** What the queue saw since its copy was made, in order (replay()): a message or a command. */
        struct LogEntry {
            double sent;      // time_sent of the message; the time of a command
            double arrival;   // time_received of the message at the queue
            int32_t kind;     // getType() of the message; kCommand
            int32_t type;     // TASE.2 signalisation type of the message, -1 for none; the index of a command
            uint8_t outcome;  // kDelivered, kLost, kHeld, kLetGo

            template<class Archive>
            void serialize(Archive& ar) {
                ar(sent, arrival, kind, type, outcome);
            }
        };
        static constexpr int32_t kCommand = -1000;
        static constexpr uint8_t kDelivered = 0, kLost = 1, kHeld = 2, kLetGo = 3;

        /**
         * What a queue holds, and while a pause is to come, the copy of the queue and what it saw since (replay()).
         * Behind a pointer, made when needed and given back when neither is left.
         */
        struct HoldState {
            std::vector<HeldMessage> held;  // in the order they were held
            double next_release = std::numeric_limits<double>::infinity();  // end of the first pause one of them waits for
            std::string copy;                  // the queue when the pause began (when the last one let go, since), serialized; empty: none
            ServerPauses pauses;               // its pauses, with the commands since: the pauses of the queue, none taken out
            std::vector<LogEntry> log;
            std::vector<std::string> commands;  // the descriptions applied by the commands of the log
            double latest = -std::numeric_limits<double>::infinity();  // latest arrival (time of a command) in the log
            uint64_t counted = 0;               // served_ + dropped_ of the copy: a message not logged shows (fold())
            size_t fold_at = 0;                 // length of the log at which the next fold is tried
            size_t current = 0;                 // entry of the message being scheduled (not state)

            template<class Archive>
            void serialize(Archive& ar) {
                ar(held, next_release, pauses, log, commands, copy, latest, counted, fold_at);
            }
        };

        /** A message scheduled again from the log (replay()): what the queue reads of a message, and nothing else. */
        struct ReplayedMessage final : public InformationReceived {
            ReplayedMessage(const LogEntry& e)
                : InformationReceived(std::string(), Value(0.0), e.sent, std::string(), {}, std::string(), signalisation(e.type), e.arrival), kind(e.kind) {}
            static std::optional<tase2::Tase2Extension> signalisation(int32_t type) {
                if (type < 0) return std::nullopt;
                tase2::Tase2Extension t{};
                t.signalisation_type = static_cast<tase2::SignalisationType>(type);
                return t;
            }
            operator std::string() const override { return "ReplayedMessage"; }
            constexpr int getType() const override { return kind; }
            double getTime() const override { return time_received; }
            void serialize(ClickHouseBinaryBuffer&) const override {}
            int kind;
        };

        // replay_: how the message being scheduled again comes out
        static constexpr uint8_t kNotReplaying = 0, kAsHeld = 1, kAsLetGo = 2, kAsLost = 3;

        // Classes of messages for sizes: kind (measurement, control) x TASE.2 signalisation type (TS, TC, TVC, TM, CG, none)
        static constexpr size_t kTypes = 6;
        static constexpr size_t kClasses = 2 * kTypes;

        struct Parameters {
            std::optional<TimeFunction> link_rate_bps;
            std::array<double, kClasses> size_bytes{};       // per class of message
            std::array<double, kClasses> service_seconds{};  // size * 8 / rate, when the rate is constant
            bool uniform_size = true;                        // every class has the same size: no classification needed
            bool constant_rate = true;
            std::optional<ShiftedDistribution> service_time;
            int servers = 1;
            TimeFunction propagation{0.0};
            int max_queue_messages = 0;
            double max_backlog_seconds = std::numeric_limits<double>::infinity();  // 'max_queue_bytes' folded in
            double history_window = 60.0;
            std::optional<TimeFunction> background;
            double fluid_step = 0.01;
            double offered_rate = 0.0;      // 'offered_messages_per_second': declared load, 0 when not given
            double coupling_step = 0.0;     // length over which the arrivals are spread when simulated, 0 for none
            TimeFunction service_rate_factor{1.0};  // 'service_rate_factor': the service time is divided by it
            bool scaled_service = false;            // the key is given
            bool steady = false;            // the nominal description has a closed-form wait (see steadyState)
            double wait_probability = 0.0;  // of the closed form: probability that a message waits
            double conditional_wait = 0.0;  // and its mean wait when it does
            double sojourn_mean = 0.0;      // one exponential server: the whole time in the element is exponential
            double mean_service = 0.0;      // of the closed form
            double simulate_until = -std::numeric_limits<double>::infinity();

            static Parameters parse(const nlohmann::json& j) {
                Parameters p;
                bool has_rate = j.contains("link_rate_bps");
                bool has_service = j.contains("service_time");
                if (has_rate == has_service)
                    throw std::invalid_argument("Delay function 'queue': give either 'link_rate_bps' (with 'message_size_bytes') or 'service_time'");
                if (has_rate) {
                    p.link_rate_bps = TimeFunction::fromJson(j.at("link_rate_bps"));
                    if (p.link_rate_bps->minValue() <= 0) throw std::invalid_argument("Delay function 'queue': 'link_rate_bps' must be positive");
                    p.constant_rate = p.link_rate_bps->isConstant();
                    const double default_size = j.value("message_size_bytes", 64.0);
                    if (default_size <= 0) throw std::invalid_argument("Delay function 'queue': 'message_size_bytes' must be positive");
                    p.size_bytes.fill(default_size);
                    if (j.contains("message_sizes_bytes")) {
                        static const char* const kTypeNames[kTypes - 1] = {"TS", "TC", "TVC", "TM", "CG"};  // tase2::SignalisationType order
                        static const char* const kKindNames[2] = {"measurement", "control"};
                        const auto& sizes = j.at("message_sizes_bytes");
                        if (!sizes.is_object()) throw std::invalid_argument("Delay function 'queue': 'message_sizes_bytes' must be an object");
                        for (const auto& [key, value] : sizes.items()) {
                            bool known = key == kKindNames[0] || key == kKindNames[1];
                            for (const char* name : kTypeNames) known = known || key == name;
                            if (!known) throw std::invalid_argument("Delay function 'queue': unknown class '" + key + "' in 'message_sizes_bytes' (TS, TC, TVC, TM, CG, measurement, control)");
                            if (!value.is_number() || value.get<double>() <= 0) throw std::invalid_argument("Delay function 'queue': size of '" + key + "' must be positive");
                        }
                        for (size_t kind = 0; kind < 2; kind++) {
                            for (size_t type = 0; type < kTypes; type++) {
                                double size = sizes.value(kKindNames[kind], default_size);
                                if (type < kTypes - 1 && sizes.contains(kTypeNames[type])) size = sizes.at(kTypeNames[type]).get<double>();
                                p.size_bytes[kind * kTypes + type] = size;
                                if (size != default_size) p.uniform_size = false;
                            }
                        }
                    }
                    if (p.constant_rate) {
                        const double rate = (*p.link_rate_bps)(0.0);
                        for (size_t c = 0; c < kClasses; c++) p.service_seconds[c] = p.size_bytes[c] * 8.0 / rate;
                    }
                } else {
                    if (j.contains("message_sizes_bytes") || j.contains("message_size_bytes"))
                        throw std::invalid_argument("Delay function 'queue': message sizes need 'link_rate_bps', not 'service_time'");
                    p.service_time = ShiftedDistribution::fromJson(j.at("service_time"));
                }
                if (j.contains("service_rate_factor")) {
                    if (!has_service) throw std::invalid_argument("Delay function 'queue': 'service_rate_factor' needs 'service_time'");
                    p.service_rate_factor = TimeFunction::fromJson(j.at("service_rate_factor"));
                    if (p.service_rate_factor.minValue() <= 0) throw std::invalid_argument("Delay function 'queue': 'service_rate_factor' must be positive");
                    p.scaled_service = true;
                }
                p.servers = j.value("servers", 1);
                if (p.servers < 1) throw std::invalid_argument("Delay function 'queue': 'servers' must be at least 1");
                if (j.contains("propagation_delay")) {
                    p.propagation = TimeFunction::fromJson(j.at("propagation_delay"));
                    if (p.propagation.minValue() < 0) throw std::invalid_argument("Delay function 'queue': 'propagation_delay' must be non-negative");
                }
                p.max_queue_messages = j.value("max_queue_messages", 0);
                if (p.max_queue_messages < 0) throw std::invalid_argument("Delay function 'queue': 'max_queue_messages' must be non-negative");
                p.max_backlog_seconds = j.value("max_backlog_seconds", std::numeric_limits<double>::infinity());
                if (p.max_backlog_seconds <= 0) throw std::invalid_argument("Delay function 'queue': 'max_backlog_seconds' must be positive");
                if (j.contains("max_queue_bytes")) {
                    const double bytes = j.at("max_queue_bytes").get<double>();
                    if (bytes <= 0) throw std::invalid_argument("Delay function 'queue': 'max_queue_bytes' must be positive");
                    if (!has_rate || !p.constant_rate) throw std::invalid_argument("Delay function 'queue': 'max_queue_bytes' needs a constant 'link_rate_bps'");
                    p.max_backlog_seconds = std::min(p.max_backlog_seconds, bytes * 8.0 / (*p.link_rate_bps)(0.0));
                }
                p.history_window = j.value("history_window", 60.0);
                if (p.history_window <= 0) throw std::invalid_argument("Delay function 'queue': 'history_window' must be positive");
                p.fluid_step = j.value("fluid_step", 0.01);
                if (j.contains("background_load")) {
                    if (p.servers != 1) throw std::invalid_argument("Delay function 'queue': 'background_load' needs a single server");
                    p.background = TimeFunction::fromJson(j.at("background_load"));
                    if (p.background->minValue() < 0) throw std::invalid_argument("Background load must be non-negative");
                    if (p.fluid_step <= 0) throw std::invalid_argument("Background load: 'fluid_step' must be positive");
                }
                if (j.contains("coupling_step")) {
                    p.coupling_step = j.at("coupling_step").get<double>();
                    if (!(p.coupling_step > 0)) throw std::invalid_argument("Delay function 'queue': 'coupling_step' must be positive");
                }
                // A flood, or a capacity changed by a pattern, ends when its time function has settled back on the
                // nominal value: never, when it settles on another one
                const double never = std::numeric_limits<double>::infinity();
                p.simulate_until = -never;
                if (p.background) p.simulate_until = p.background->finalValue() == 0.0 ? p.background->settledAfter() : never;
                if (p.link_rate_bps && !p.constant_rate) {
                    const auto nominal = nominalNumber(j, "link_rate_bps");
                    p.simulate_until = std::max(p.simulate_until, nominal && p.link_rate_bps->finalValue() == *nominal ? p.link_rate_bps->settledAfter() : never);
                }
                if (p.scaled_service && !p.service_rate_factor.isConstant()) {
                    const auto nominal = nominalNumber(j, "service_rate_factor");
                    p.simulate_until = std::max(p.simulate_until, nominal && p.service_rate_factor.finalValue() == *nominal ? p.service_rate_factor.settledAfter() : never);
                }
                if (const auto pause = pauseOf(j)) {
                    if (p.fluid_step <= 0) throw std::invalid_argument("Delay function 'queue': 'fluid_step' must be positive");
                    p.simulate_until = std::max(p.simulate_until, pause->end);  // an element in steady state is simulated meanwhile
                }
                if (j.contains("offered_messages_per_second")) {
                    p.offered_rate = j.at("offered_messages_per_second").get<double>();
                    if (!(p.offered_rate > 0)) throw std::invalid_argument("Delay function 'queue': 'offered_messages_per_second' must be positive");
                    p.steadyState(j);
                }
                return p;
            }

            /**
             * Closed-form wait of the element under its declared load, when its nominal description has one
             * (steady::serviceOf). Any other element, and one that cannot keep up with its load, is simulated message
             * by message.
             */
            void steadyState(const nlohmann::json& j) {
                const auto service = steady::serviceOf(j);
                if (!service) return;
                const auto wait = steady::waitOf(service->mean, service->scv, servers, offered_rate);
                if (!wait) return;
                steady = true;
                wait_probability = wait->probability;
                conditional_wait = wait->probability > 0 ? wait->mean / wait->probability : 0.0;
                mean_service = service->mean;
                if (service_time && servers == 1) sojourn_mean = service->mean + wait->mean;  // M/M/1: 1 / (mu - lambda)
            }

            static std::optional<double> nominalNumber(const nlohmann::json& j, const char* key) { return steady::nominalNumber(j, key); }

            template<class Archive>
            void serialize(Archive& ar) {
                ar(link_rate_bps, size_bytes, service_seconds, uniform_size, constant_rate, service_time, servers, propagation,
                   max_queue_messages, max_backlog_seconds, history_window, background, fluid_step,
                   offered_rate, steady, wait_probability, conditional_wait, simulate_until, coupling_step, service_rate_factor, scaled_service,
                   sojourn_mean, mean_service);
            }
        };

        /** A contingency pattern in force on the queue, for its state (ContingencyPatterns.h). */
        struct PatternInForce {
            std::string name;
            double from = 0.0;
            double to = std::numeric_limits<double>::infinity();
            double recovery = 0.0;

            template<class Archive>
            void serialize(Archive& ar) {
                ar(name, from, to, recovery);
            }
        };

        /** The patterns that a description lists under "_patterns", where the patterns write them. */
        static std::vector<PatternInForce> patternsOf(const nlohmann::json& j) {
            std::vector<PatternInForce> in_force;
            if (!j.contains("_patterns")) return in_force;
            const auto& list = j.at("_patterns");
            bool valid = list.is_array();
            for (size_t i = 0; valid && i < list.size(); i++) {
                const auto& entry = list[i];
                valid = entry.is_object() && entry.contains("pattern") && entry.at("pattern").is_string() && entry.contains("from") && entry.at("from").is_number() &&
                        (!entry.contains("to") || entry.at("to").is_number()) && (!entry.contains("recovery") || entry.at("recovery").is_number());
                if (valid)
                    in_force.push_back({entry.at("pattern").get<std::string>(), entry.at("from").get<double>(),
                                        entry.value("to", std::numeric_limits<double>::infinity()), entry.value("recovery", 0.0)});
            }
            if (!valid)
                throw std::invalid_argument("Delay function 'queue': '_patterns' is the list of the patterns in force, which the queue keeps itself: "
                                            "leave it out and send the patterns ({\"type\": \"pattern\", \"pattern\": \"stall\", \"duration\": 10})");
            return in_force;
        }

        /** The window of the 'pause' of a description (absolute times); none when it has no pause. */
        static std::optional<ServerPauses::Window> pauseOf(const nlohmann::json& j) {
            if (!j.contains("pause")) return std::nullopt;
            const auto& pause = j.at("pause");
            const bool two_times = pause.is_object() && pause.size() == 2 && pause.contains("start") && pause.contains("end") &&
                                   pause.at("start").is_number() && pause.at("end").is_number();
            const double start = two_times ? pause.at("start").get<double>() : 0.0, end = two_times ? pause.at("end").get<double>() : 0.0;
            if (!two_times || !std::isfinite(start) || !std::isfinite(end) || !(end > start))
                throw std::invalid_argument("Delay function 'queue': 'pause' takes {\"start\": t0, \"end\": t1}, two simulation times in seconds with t1 after t0: "
                                            "the servers serve nothing in between");
            return ServerPauses::Window{start, end};
        }

        /**
         * The servers serve nothing on [start, end). From now on the queue follows their clock (schedule<kSpread, true>).
         * A queue with a pause keeps a background, of no load when it has no flood: the background is integrated with
         * the pause, and the test of the pause sits behind the test of the background, which a queue without either
         * makes already.
         */
        void pause(double start, double end, double now) {
            pauses_.add(start, end);
            paused_ = true;
            followPauses(now);
        }

        /** A queue with a pause has a background: one of no load is made if there is none. */
        void followPauses(double now) {
            if (!background_) background_ = FluidBacklog(TimeFunction(0.0), now, p_.fluid_step, p_.max_backlog_seconds);
        }

        /** Backlog of the background at t, integrated with the pauses while there are some (not for the message path). */
        double backlogAt(double t) {
            return paused_ ? background_->at(t, pauses_) : background_->at(t);
        }

        /** No pause is left: the clock of the servers is the simulation time again. */
        void forgetPauses() {
            pauses_.clear();
            paused_ = false;
            kept_from_ = -std::numeric_limits<double>::infinity();
        }

        /**
         * forgetPauses() where the queue may hold: what is held has its time for good, and the copy goes (no pause can
         * move any more). The queue scheduled again keeps following the clock of the servers to the end (replay()).
         */
        [[gnu::noinline, gnu::cold]] void forgetPausesAndCopy() {
            if (replay_ != kNotReplaying) {
                pauses_.clear();
                return;
            }
            if (hold_) letTheCopyGo(-std::numeric_limits<double>::infinity());
            forgetPauses();
        }

        /**
         * A pause that no message can meet any more (none will be seen before its end) is taken out: the clock of the
         * servers is set forward by its length. With the last one the queue is that of a queue without a pause again,
         * and the background made for the pause is given up.
         */
        void settlePauses() {
            const double clock = std::max(now_, latest_arrival_ - p_.history_window);
            // The background is integrated past the pauses that are taken out: it will be asked without them
            if (background_) background_->at(clock - p_.coupling_step, pauses_);
            for (double length; takeOutPause(clock - p_.coupling_step, length);) {
                for (auto& schedule : schedules_) schedule.shift(length);
                arrivals_.shift(length);
                departures_.shift(length);
                kept_from_ += length;
            }
            if (!pauses_.empty() || replay_ != kNotReplaying) return;
            forgetPausesAndCopy();
            if (background_ && !p_.background && !(background_->at(clock) > 0.0)) background_.reset();
        }

        /** ServerPauses::takeOutBefore() (the held messages keep their times: they are in simulation time). */
        bool takeOutPause(double t, double& length) { return pauses_.takeOutBefore(t, length); }

        /**
         * The part of reconfigure() that applies a description to the queue. When the pause of the description
         * changed ('same_pause' false) the pauses move with it, unless the command is scheduled again: the pauses
         * are then those of the end (replay()).
         */
        void install(Parameters parameters, std::vector<PatternInForce> in_force, const std::optional<ServerPauses::Window>& described_pause,
                     bool same_pause, double now) {
            const size_t requested_servers = static_cast<size_t>(parameters.servers);
            const double server_now = paused_ ? pauses_.serverTimeFrom(now) : now;  // 'now' in the clock of the servers
            const double backlog = background_ ? backlogAt(now) : 0.0;
            p_ = std::move(parameters);
            patterns_ = std::move(in_force);
            if (requested_servers < schedules_.size()) {
                // Server identity has no semantics. Keep every busy schedule and remove only idle ones.
                std::stable_partition(schedules_.begin(), schedules_.end(),
                                      [server_now](const ServerSchedule& schedule) { return schedule.busyUntil() > server_now; });
            }
            schedules_.resize(requested_servers);
            const bool move_pauses = !same_pause && replay_ == kNotReplaying;
            if (move_pauses) {
                // The pause of the description changed: the one in progress ends here, the new one starts no earlier
                pauses_.endAt(now);
                paused_ = !pauses_.empty();
            }
            described_pause_ = described_pause;
            if (p_.background || backlog > 0) {
                // The backlog built so far stays ahead of the next messages and drains at the server rate
                background_ = FluidBacklog(p_.background ? *p_.background : TimeFunction(0.0), now, p_.fluid_step, p_.max_backlog_seconds,
                                           std::min(backlog, p_.max_backlog_seconds));
            } else {
                background_.reset();
            }
            if (move_pauses && described_pause && described_pause->end > now) pause(std::max(described_pause->start, now), described_pause->end, now);
            else if (paused_) followPauses(now);
            else forgetPausesAndCopy();
            if (p_.max_queue_messages <= 0) {
                arrivals_.clear();
                departures_.clear();
            }
            activation_time_ = now;
            reconfigurations_++;
            // What the previous description left in the queue (a flood backlog, scheduled messages) and what a pattern
            // still acting will leave have to drain before the element can go back to its steady state
            draining_ = now < p_.simulate_until || background_.has_value() ||
                        std::any_of(schedules_.begin(), schedules_.end(), [server_now](const ServerSchedule& schedule) { return schedule.busyUntil() > server_now; });
        }

        /** Class of a message: O(1), no string involved. */
        [[gnu::always_inline]] static inline size_t classOf(const InformationReceived& info) {
            const int kind_id = info.getType();
            const size_t kind = (kind_id == static_cast<int>(SerializableInfo::ControlReceived) ||
                                 kind_id == static_cast<int>(SerializableInfo::CycosimControlReceived)) ? 1 : 0;
            size_t type = kTypes - 1;  // no signalisation type
            if (info.tase2_data) {
                const auto value = static_cast<uint32_t>(info.tase2_data->signalisation_type);
                if (value < kTypes - 1) type = value;
            }
            return kind * kTypes + type;
        }

        [[gnu::always_inline]] inline double serviceTime(const InformationReceived& info, double t) {
            if (p_.link_rate_bps) {
                const size_t c = p_.uniform_size ? 0 : classOf(info);
                if (p_.constant_rate) return p_.service_seconds[c];
                return p_.size_bytes[c] * 8.0 / (*p_.link_rate_bps)(t);
            }
            const double service = p_.service_time->sample(rng_, t);
            return p_.scaled_service ? service / p_.service_rate_factor(t) : service;
        }

        /**
         * Whether a message arriving at 'arrival' finds the element in its steady state: no flood and no change of
         * capacity acts on it at that instant, and what an earlier one left has drained.
         */
        bool steadyAt(double arrival, double sent) {
            if (arrival < p_.simulate_until) return false;
            if (!draining_) return true;
            if (!drainedFor(arrival, sent)) return false;
            // A later message may still arrive earlier than this one, but never before the simulation time: the drain
            // is over for good once the element is empty at the latest send time seen ('history_window' behind the
            // latest arrival for callers whose send times carry no information). What the pattern left is then
            // released, so that an element in steady state keeps nothing and a later command has nothing to integrate.
            const double clock = std::max(now_, latest_arrival_ - p_.history_window);
            if (clock >= p_.simulate_until && drainedFor(clock, clock)) {
                draining_ = false;
                background_.reset();
                for (auto& schedule : schedules_) schedule = ServerSchedule();
                arrivals_.clear();
                departures_.clear();
                stream_ = std::numeric_limits<double>::infinity();
                step_start_ = -std::numeric_limits<double>::infinity();
                step_messages_ = 0.0;
                stream_rate_ = 0.0;
                forgetPauses();
            }
            return true;
        }

        void dropHistoryBefore(double horizon) {
            if (horizon > pruned_until_) {
                pruned_until_ = horizon;
                forgetBefore(horizon);
            }
        }

        /**
         * Schedules a message among the others at 'instant'; 'seen' is the instant at which it meets the flood and the
         * capacity of the element. Without spread arrivals both are its arrival. With them (kSpread) the time it
         * spends in the element is added to its real arrival. 'in_order' tells whether the instant follows that of
         * the previous message: only a hint for the search of the schedule. Returns true when the message is lost.
         * A template, so that each of the two callers keeps its own copy in the message path, and inlined there
         * whatever else the compiler finds in the translation unit.
         *
         * With a pause (kPaused) the message is scheduled in the clock of the servers, which stops during a pause: its
         * departure minus its instant there is the work ahead of it plus its own, which is what the buffer in seconds
         * holds, and the pauses that this work meets from 'seen' on are added to the time it spends in the element.
         * A queue with a pause has a background (pause()), so only a queue with a background tests for it.
         */
        template <bool kSpread, bool kPaused = false>
        [[gnu::always_inline]] inline bool schedule(InformationReceived& info, double arrival, double instant, double seen, bool in_order) {
            double backlog = 0.0;
            if (background_) {
                if constexpr (kPaused) {
                    backlog = background_->at(seen, pauses_);
                } else {
                    if (paused_) return scheduleInServerTime(info, arrival, instant, seen, in_order, kSpread);
                    backlog = background_->at(seen);
                }
            }
            const double at = kPaused ? std::max(pauses_.serverTime(instant, seen), kept_from_) : instant;
            const double ready = at + backlog;
            const double service = serviceTime(info, seen);

            size_t best = 0;
            double departure = std::numeric_limits<double>::infinity();
            for (size_t k = 0; k < schedules_.size(); k++) {
                double d = schedules_[k].plan(ready, service, candidate_, &candidate_position_, !in_order);
                if (d < departure) {
                    departure = d;
                    best = k;
                    best_fragments_.swap(candidate_);
                    best_position_ = candidate_position_;
                }
            }

            if constexpr (kPaused) {
                if (replay_ == kAsLost) {  // lost the first time: stays lost
                    dropped_++;
                    return true;
                }
            }
            if (p_.max_queue_messages > 0 && inSystem(at, &arrival_place_) >= static_cast<uint64_t>(p_.max_queue_messages)) {
                dropped_++;
                return true;
            }
            if (departure - at > p_.max_backlog_seconds) {  // work ahead plus own service exceeds the buffer
                dropped_++;
                return true;
            }

            schedules_[best].commit(best_fragments_, &best_position_);
            if (p_.max_queue_messages > 0) {
                arrivals_.insert(at, &arrival_place_);  // nothing was recorded since the count
                departures_.insert(departure);
            }
            served_++;
            busy_time_ += service;
            last_backlog_ = backlog;
            double leaves;
            if constexpr (kPaused) {
                if (holding_ && hold(arrival, seen, departure - at, kSpread)) return true;
                const double done = pauses_.after(seen, departure - at);  // the pauses on the way are waited for
                leaves = kSpread ? arrival + (done - seen) : done;
            } else {
                leaves = kSpread ? arrival + (departure - instant) : departure;
            }
            info.time_received = leaves + p_.propagation(leaves);
            return false;
        }

        /**
         * schedule() of a queue with a pause. Kept out of the message path of the other queues, whose code is then
         * what it is without it.
         */
        [[gnu::noinline, gnu::cold]] bool scheduleInServerTime(InformationReceived& info, double arrival, double instant, double seen, bool in_order, bool spread) {
            if (hold_ && !hold_->copy.empty() && replay_ == kNotReplaying && !pauseToCome(now_))
                letTheCopyGo(-std::numeric_limits<double>::infinity());  // every pause is over: nothing can move any more
            const bool logged = hold_ && !hold_->copy.empty() && replay_ == kNotReplaying;
            if (logged) {
                // Logged, to be scheduled again if a command moves the pauses (replay())
                HoldState& h = *hold_;
                h.current = h.log.size();
                h.log.push_back({info.time_sent, arrival, info.getType(), info.tase2_data ? static_cast<int32_t>(info.tase2_data->signalisation_type) : -1, kDelivered});
            }
            const bool lost = spread ? schedule<true, true>(info, arrival, instant, seen, in_order) : schedule<false, true>(info, arrival, instant, seen, in_order);
            if (logged) {
                HoldState& h = *hold_;
                if (lost && !last_held_) h.log[h.current].outcome = kLost;
                h.latest = std::max(h.latest, arrival);
                if (h.log.size() >= h.fold_at) fold();
            }
            return lost;
        }

        /**
         * With holding on: keeps a message whose time depends on a pause that is not over at the latest send time seen
         * (a lower bound of the simulation time, at which a command may still end or move the pause): one that starts
         * before its work is done. 'work' is its departure minus its instant in the clock of the servers. Only while
         * the queue keeps its copy, which it does from the command that brings a pause to the end of that pause: a
         * pause that started without it is over. Scheduled again (replay()), a message comes out held if it was held
         * and is not let go, whatever its pauses; any other one is not held.
         */
        [[gnu::noinline, gnu::cold]] bool hold(double arrival, double seen, double work, bool spread) {
            if (replay_ == kAsLetGo || !hold_ || hold_->copy.empty()) return false;
            const double done = pauses_.after(seen, work);
            HoldState& h = *hold_;
            if (replay_ == kNotReplaying) {
                const double depends = unfinishedBefore(done, now_);
                if (!(depends > now_)) return false;
                h.next_release = std::min(h.next_release, depends);
                h.log[h.current].outcome = kHeld;
            }
            h.held.push_back({arrival, seen, done, work, seen, static_cast<uint32_t>(h.current), spread, kWaiting});
            last_held_ = true;
            return true;
        }

        /** The latest end of the pauses that start before 'done' and are not over at 'now'; -inf if there is none. */
        double unfinishedBefore(double done, double now) const {
            double until = -std::numeric_limits<double>::infinity();
            for (const auto& w : pauses_.windows()) {
                if (!(w.start < done)) break;
                if (w.end > now) until = std::max(until, w.end);
            }
            return until;
        }

        /** The time a held message leaves the servers, as schedule() gives it. */
        static double leavesAt(const HeldMessage& m) { return m.spread ? m.arrival + (m.done - m.seen) : m.done; }

        /** Whether a held message waits for a pause that is not over at 'now'. */
        bool waitsForAPause(double now) const {
            for (const auto& m : hold_->held)
                if (m.state == kWaiting && unfinishedBefore(m.done, now) > now) return true;
            return false;
        }

        /**
         * With holding on, a pause not over at 'now' and no copy: the queue keeps a copy of itself, from which a
         * command that moves the pauses schedules again what comes next (replay()).
         */
        void keepACopy(double now) {
            if (!holding_ || !paused_ || replay_ != kNotReplaying || (hold_ && !hold_->copy.empty()) || !pauseToCome(now)) return;
            makeTheCopy();
        }

        /** Whether a pause is not over at 'now'. */
        bool pauseToCome(double now) const {
            const auto& windows = pauses_.windows();
            return std::any_of(windows.begin(), windows.end(), [now](const ServerPauses::Window& w) { return w.end > now; });
        }

        [[gnu::noinline, gnu::cold]] void makeTheCopy() {
            if (!hold_) hold_ = std::make_unique<HoldState>();
            HoldState& h = *hold_;
            h.pauses = pauses_;
            // The state as a dump has it, the hold aside: no copy of the queue is made in memory
            std::ostringstream out(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(out);
                serializeState(ar);
            }
            h.copy = std::move(out).str();
            h.latest = -std::numeric_limits<double>::infinity();
            h.counted = served_ + dropped_;
            h.fold_at = fold_first_;
        }

        /** The times of the held messages are given for good and the copy is given up; a new one if a pause is to come. */
        [[gnu::noinline, gnu::cold]] void letTheCopyGo(double now) {
            for (auto& m : hold_->held)
                if (m.state == kWaiting) {
                    m.decided = leavesAt(m);
                    m.state = kDecided;
                }
            dropTheCopy();
            if (std::isfinite(now)) keepACopy(now);
        }

        void dropTheCopy() {
            HoldState& h = *hold_;
            std::string().swap(h.copy);
            std::vector<LogEntry>().swap(h.log);
            std::vector<std::string>().swap(h.commands);
            for (auto& m : h.held) m.log = kBeforeTheCopy;
            if (h.held.empty()) hold_.reset();
        }

        /**
         * A command moved the pauses while messages wait for one (reconfigure()): the copy is put back with the pauses
         * as they are now (the copy's, with every command since) and what the queue saw since is scheduled again, in
         * the same order. What was held before the copy keeps its place in front, with its time given.
         */
        [[gnu::noinline, gnu::cold]] void replay(double now) {
            HoldState& h = *hold_;
            size_t before = 0;
            for (size_t i = 0; i < h.held.size(); i++)
                if (h.held[i].log == kBeforeTheCopy) h.held[before++] = h.held[i];
            h.held.resize(before);
            double simulate_until = putTheCopyBack();
            for (size_t i = 0; i < h.log.size(); i++) scheduleAgain(i, simulate_until);
            endTheReplay(simulate_until);
            h.next_release = nextReleaseOf(now);
        }

        /**
         * The copy is put back, with the pauses of the queue (HoldState::pauses), for its log to be scheduled again. To
         * the end, every message goes through scheduleInServerTime(), as the first time: the queue follows the clock
         * of the servers even when no pause is left, and is simulated, not in its steady state. Returns the
         * 'simulate_until' of the queue, which endTheReplay() gives back.
         */
        double putTheCopyBack() {
            HoldState& h = *hold_;
            {
                std::istringstream in(h.copy, std::ios::binary);
                ser20::BinaryInputArchive ar(in);
                serializeState(ar);  // the HoldState stays
            }
            pauses_ = h.pauses;
            paused_ = true;
            const double simulate_until = p_.simulate_until;
            p_.simulate_until = std::numeric_limits<double>::infinity();
            return simulate_until;
        }

        /** Entry i of the log scheduled again: a command applied (the pauses stay), a message as it came out. */
        void scheduleAgain(size_t i, double& simulate_until) {
            HoldState& h = *hold_;
            const LogEntry e = h.log[i];
            h.current = i;
            if (e.kind == kCommand) {
                replay_ = kAsLetGo;
                const nlohmann::json effective = nlohmann::json::parse(h.commands[static_cast<size_t>(e.type)]);
                install(Parameters::parse(effective), patternsOf(effective), pauseOf(effective), false, e.sent);
                simulate_until = p_.simulate_until;
                p_.simulate_until = std::numeric_limits<double>::infinity();
                return;
            }
            replay_ = e.outcome == kHeld ? kAsHeld : e.outcome == kLost ? kAsLost : kAsLetGo;
            ReplayedMessage info(e);
            const bool lost = applyWithLoss(info);
            if (replay_ == kAsHeld && !last_held_)  // lost this time, or (not expected) given a time at once
                h.held.push_back({e.arrival, e.arrival, e.arrival, info.time_received, e.arrival, static_cast<uint32_t>(i), false, lost ? kLostAgain : kGiven});
            last_held_ = false;
        }

        void endTheReplay(double simulate_until) {
            replay_ = kNotReplaying;
            p_.simulate_until = simulate_until;
            paused_ = !pauses_.empty();
        }

        /** The first instant at which a held message may be released. */
        double nextReleaseOf(double now) const {
            double next = std::numeric_limits<double>::infinity();
            for (const auto& m : hold_->held) {
                if (m.state != kWaiting) return -std::numeric_limits<double>::infinity();
                next = std::min(next, unfinishedBefore(m.done, now));
            }
            return next;
        }

        /** The instant up to which what arrives in the log is folded (fold()). */
        static double keyOf(const LogEntry& e) { return e.arrival; }

        /**
         * The log has reached its length (HoldState::fold_at): what in it can no longer move goes into the copy.
         *
         * A command moves the pauses from its own time on, which is no earlier than the latest send time seen (now_):
         * it ends them there or adds one that starts no earlier. A message that has arrived by then (one fluid step
         * before, for the backlog of the background, integrated on its grid one step past the instant asked) met the
         * servers in a clock that such a command does not change: its place in the schedules, the work ahead of it,
         * its service and the decision to lose it are those of a second pass. Only the simulation time at which its
         * work ends can move, which reconfigure() gives a held one from its work after the command. So the copy is
         * made again after the longest run at the head of the log that has arrived, by putting the copy back and
         * scheduling that run again. The rest is scheduled again too, and leaves the queue as it was (the pauses did
         * not move). The run is never the whole log: a queue with a pause has a background (pause()), and the last
         * entry, the message being scheduled, arrives no earlier than the latest send time. A run is folded only when
         * it is half the log or more, or the log has kLogMax entries; else the next try waits for twice the length,
         * up to kLogMax. So the log never has more than kLogMax entries.
         *
         * It is not folded when a message reached the queue without going through the log (in its steady state, from
         * which a second pass would not come out the same), nor when the arrivals run more than 'history_window'
         * ahead of the send times (the history the queue keeps is then counted from the arrivals). When more than
         * kOnTheirWay entries are behind one that has not arrived, the queue gives up: the held messages get their
         * times for good (letTheCopyGo()), a later command does not move them, and the state counts it
         * ("held_given_for_good").
         */
        [[gnu::noinline, gnu::cold]] void fold() {
            HoldState& h = *hold_;
            const double arrived = now_ - (background_ ? p_.fluid_step : 0.0);
            size_t messages = 0;
            for (const auto& e : h.log) messages += e.kind != kCommand;
            const bool can = served_ + dropped_ - h.counted == messages && !(latest_arrival_ - p_.history_window > now_);
            size_t k = 0;
            if (can)
                while (k < h.log.size() && keyOf(h.log[k]) <= arrived) k++;
            const size_t n = h.log.size();
            if (n - k > kOnTheirWay) {
                if (given_up_ < std::numeric_limits<uint16_t>::max()) given_up_++;
                letTheCopyGo(now_);
                return;
            }
            if (k == 0 || (2 * k < n && n < kLogMax)) {
                h.fold_at = std::min(2 * h.fold_at, kLogMax);
                return;
            }
            folds_++;
            const std::string before = check_folds_ ? stateBytes() : std::string();
            const bool last_held = last_held_;  // of the message being scheduled
            std::vector<HeldMessage> held = std::move(h.held);
            h.held.clear();
            double simulate_until = putTheCopyBack();
            for (size_t i = 0; i < k; i++) scheduleAgain(i, simulate_until);
            {
                const double kept = p_.simulate_until;
                p_.simulate_until = simulate_until;  // the copy keeps the description it has
                std::ostringstream out(std::ios::binary);
                {
                    ser20::BinaryOutputArchive ar(out);
                    serializeState(ar);
                }
                h.copy = std::move(out).str();
                h.counted = served_ + dropped_;
                p_.simulate_until = kept;
            }
            const ServerPauses of_the_copy = std::move(h.pauses);
            h.pauses = pauses_;
            for (size_t i = k; i < n; i++) scheduleAgain(i, simulate_until);
            endTheReplay(simulate_until);
            h.held = std::move(held);
            last_held_ = last_held;
            if (check_folds_ && stateBytes() != before) fold_mismatches_++;
            for (auto& m : h.held)
                if (m.log != kBeforeTheCopy) m.log = m.log < k ? kBeforeTheCopy : static_cast<uint32_t>(m.log - k);
            // The run took out the first pauses of the copy, over before the messages to come (settlePauses()): the
            // new copy does not have them. A folded message that waits needs them, as they were, for the end of its
            // work, which a second pass computes over every pause from the instant it met the servers: it goes past
            // them now, and only the pauses of the copy are left on its way (ServerPauses::goPast())
            const auto& windows = of_the_copy.windows();
            const size_t gone = windows.size() - h.pauses.windows().size();
            for (auto& m : h.held)
                if (m.log == kBeforeTheCopy && m.state == kWaiting && m.decided > 0)
                    for (size_t j = 0; j < gone && ServerPauses::goPast(windows[j], m.from, m.decided); j++) {}
            // The tail of the log, with its commands numbered again
            std::vector<std::string> commands;
            h.latest = -std::numeric_limits<double>::infinity();
            for (size_t i = k; i < n; i++) {
                LogEntry e = h.log[i];
                if (e.kind == kCommand) {
                    commands.push_back(std::move(h.commands[static_cast<size_t>(e.type)]));
                    e.type = static_cast<int32_t>(commands.size() - 1);
                }
                h.latest = std::max(h.latest, keyOf(e));
                h.log[i - k] = e;
            }
            h.log.resize(n - k);
            h.commands = std::move(commands);
            h.fold_at = std::min(std::max(fold_first_, 2 * h.log.size()), kLogMax);
        }

        /** Where a message stands when the arrivals are spread (spreadInstant()). */
        struct Spread {
            double instant;  // at which it is scheduled among the other messages
            double seen;     // at which it meets the flood and the capacity of the element
            bool in_order;   // the instant follows that of the previous message
        };

        // Spread arrivals: how the stream of the element follows its messages
        static constexpr double kRateSmoothing = 4.0;  // steps over which the observed rate is averaged
        static constexpr double kRateGrowth = 2.0;     // a step counts for at most this many times the rate known so far
        static constexpr double kStreamMemory = 20.0;  // steps over which the stream is brought back to the step
        static constexpr double kStreamBehind = 4.0;   // steps the stream may stay behind; further is a silence

        /**
         * Instant at which a message is scheduled when the arrivals are spread ('coupling_step').
         *
         * The messages of a step are sent at one instant, in any number. A queue fed that way does not behave as its
         * closed form says: a fixed number of instants per step is more regular than a Poisson stream (the wait is too
         * short), and instants taken in no order serve a message that came later before one that came earlier (with a
         * constant service the wait is too long). The element therefore runs one stream of instants for all its
         * messages: each is scheduled an exponential time after the previous one, in the order in which they reach
         * the element. The stream runs at the rate observed over the last steps (the declared load at first, if any)
         * and is paced so that the messages of a step keep to the step that ends when they are sent: when it is ahead
         * of that step it slows down, when it is behind it speeds up, by a part 1 / kStreamMemory of the distance per
         * step. The time a message waits behind the others is the one it finds in that stream. A step starts with
         * the first message sent one 'coupling_step' or more after the first message of the previous one.
         *
         * The stream moves around the step by a fraction of a step, so a flood or a change of capacity is not read
         * there: 'seen' is the instant at which the message meets them, which advances evenly over the step that
         * ends at its arrival, from the first message of the step to the last.
         *
         * A message that the stream cannot place is scheduled as an arrival on its own, uniformly in the step that
         * ends at its arrival: the messages of the first step when no rate is known, those of a burst that would
         * take the stream more than one step past the instant they are sent, those sent before the history that is
         * kept (a later send time was seen first), and every message of a caller whose send times carry no
         * information (no step ever starts, and the history is dropped by 'history_window').
         *
         * 'in_order' tells whether the instant follows that of the previous message.
         */
        Spread spreadInstant(double arrival, double sent) {
            const double step = p_.coupling_step;
            if (!(sent < step_start_ + step)) {  // first message of a new step
                if (step_messages_ > 0) {
                    // After a silence the messages of the last step count as those of one step, not of the silence
                    const double elapsed = sent - step_start_ > (1.0 + kStreamBehind) * step ? step : sent - step_start_;
                    const double observed = step_messages_ / elapsed;
                    stream_rate_ = stream_rate_ > 0 ? stream_rate_ + (std::min(observed, kRateGrowth * stream_rate_) - stream_rate_) / kRateSmoothing : observed;
                } else if (!(stream_rate_ > 0)) {
                    stream_rate_ = p_.offered_rate;
                }
                step_start_ = sent;
                step_messages_ = 0.0;
                const double behind = std::max(sent - (1.0 + kStreamBehind) * step, pruned_until_);
                if (stream_rate_ > 0 && !(stream_ >= behind && stream_ <= sent + step) && sent - step >= pruned_until_) {
                    // Not started, or left behind by a silence: the stream starts again at the beginning of the step.
                    // It waits for a later step when this one was sent before the history that is kept.
                    const bool starts = !std::isfinite(stream_);
                    stream_ = sent - step;
                    if (starts) startFromSteadyState(stream_);
                }
            }
            const double index = step_messages_;
            step_messages_ += 1.0;
            if (stream_rate_ > 0) {
                const double position = index / stream_rate_;       // of the message in its step, in seconds
                const double place = step_start_ - step + position;  // where the stream should be
                const double memory = std::min(kStreamMemory, 2.0 * stream_rate_ * step) * step;
                const double pace = std::clamp(1.0 - (stream_ - place) / memory, 0.25, 4.0);
                const double next = stream_ - pace / stream_rate_ * std::log(1.0 - std::uniform_real_distribution<double>(0.0, 1.0)(rng_));
                if (next <= step_start_ + step && next >= pruned_until_) {
                    stream_ = next;
                    return {next, arrival - step + std::min(position, step), true};
                }
            }
            const double instant = arrival - std::uniform_real_distribution<double>(0.0, 1.0)(rng_) * step;
            return {instant, instant, false};
        }

        /**
         * An element with a closed form (see Parameters::steadyState) was in its steady state until its simulation
         * starts at t: the work that a message finds ahead of it there, none with the probability of not waiting and
         * else an exponential time, is put in the queue, so that the first messages do not find an empty element.
         * One server only; the work is not counted as messages by 'max_queue_messages'.
         */
        void startFromSteadyState(double t) {
            if (paused_) t = std::max(pauses_.serverTimeFrom(t), kept_from_);
            if (!p_.steady || schedules_.size() != 1 || schedules_[0].busyUntil() > t) return;
            const double u = 1.0 - std::uniform_real_distribution<double>(0.0, 1.0)(rng_);
            if (u >= p_.wait_probability) return;
            schedules_[0].plan(t, -p_.conditional_wait * std::log(u / p_.wait_probability), candidate_, &candidate_position_);
            schedules_[0].commit(candidate_, &candidate_position_);
        }

        /** No server is busy and no flood backlog is left at t. */
        bool drainedAt(double t) {
            if (background_ && paused_) return drainedAtUnderAPause(t);
            for (const auto& schedule : schedules_)
                if (schedule.busyUntil() > t) return false;
            return !background_ || background_->at(t) <= 0.0;
        }

        /** Whether a message sent at 'sent' that arrives at 'arrival' finds no server busy and no flood backlog. */
        bool drainedFor(double arrival, double sent) {
            return p_.coupling_step > 0 ? drainedWithSpreadArrivals(arrival, sent) : drainedAt(arrival);
        }

        /**
         * drainedFor() when the arrivals are spread. The message does not stand at its arrival in the schedule but at
         * an instant of the stream, which runs up to one coupling step and the delay of the elements upstream behind
         * its arrival, and it meets the flood within the step that ends at its arrival (spreadInstant()). Read at the
         * arrival, a schedule that still holds what a stall left looks empty, and the closed form serves the message
         * ahead of it. The servers are therefore read where the stream would place the message, with the mean of the
         * time it draws and without moving it: after its last instant, or from the start of the step that ends when
         * the message is sent if the stream starts again there. A message that the stream would not place stands
         * on its own within the step that ends at its arrival, in no order with the others: the servers and the
         * backlog are read at its arrival, as without spread arrivals.
         */
        [[gnu::noinline, gnu::cold]] bool drainedWithSpreadArrivals(double arrival, double sent) {
            const double step = p_.coupling_step;
            double rate = stream_rate_, stream = stream_, step_start = step_start_, index = step_messages_;
            if (!(sent < step_start_ + step)) {  // the first message of a new step
                if (!(rate > 0)) rate = p_.offered_rate;
                step_start = sent;
                index = 0.0;
                const double behind = std::max(sent - (1.0 + kStreamBehind) * step, pruned_until_);
                if (rate > 0 && !(stream >= behind && stream <= sent + step) && sent - step >= pruned_until_) stream = sent - step;
            }
            double stands = arrival, met = arrival;
            if (rate > 0) {
                const double next = stream + 1.0 / rate;
                if (next <= step_start + step && next >= pruned_until_) {
                    stands = next;
                    met = arrival - step + std::min(index / rate, step);
                }
            }
            if (background_ && paused_) {
                const double server_time = pauses_.serverTimeFrom(stands);
                for (const auto& schedule : schedules_)
                    if (schedule.busyUntil() > server_time) return false;
                return background_->at(met, pauses_) <= 0.0;
            }
            for (const auto& schedule : schedules_)
                if (schedule.busyUntil() > stands) return false;
            return !background_ || background_->at(met) <= 0.0;
        }

        /** drainedAt() of a queue with a pause: the servers are read in their own clock, the backlog with the pauses. */
        [[gnu::noinline, gnu::cold]] bool drainedAtUnderAPause(double t) {
            const double server_time = pauses_.serverTimeFrom(t);
            for (const auto& schedule : schedules_)
                if (schedule.busyUntil() > server_time) return false;
            return background_->at(t, pauses_) <= 0.0;
        }

        /**
         * Delay of a message drawn from the steady state of the element: it waits with the probability of the closed
         * form, for an exponential time, then takes its own service and the propagation. Nothing is scheduled and no
         * message is lost by the buffer.
         */
        bool applySteadyState(InformationReceived& info) {
            const double arrival = info.time_received;
            first_arrival_ = std::min(first_arrival_, arrival);
            if (arrival > latest_arrival_) latest_arrival_ = arrival;
            double u;
            do {
                u = std::uniform_real_distribution<double>(0.0, 1.0)(rng_);
            } while (u <= 0.0);
            served_++;
            double departure;
            if (p_.sojourn_mean > 0) {
                // One exponential server: waiting and service together are exponential, one draw gives both
                busy_time_ += p_.mean_service;
                departure = arrival - p_.sojourn_mean * std::log(u);
            } else {
                const double wait = u < p_.wait_probability ? -p_.conditional_wait * std::log(u / p_.wait_probability) : 0.0;
                const double service = serviceTime(info, arrival);
                busy_time_ += service;
                departure = arrival + wait + service;
            }
            info.time_received = departure + p_.propagation(departure);
            return false;
        }

        /**
         * Messages in the element at time t: arrived at or before t and not yet departed, that is the arrivals up to t
         * minus the departures up to t. Exact whatever the order in which the messages were processed.
         */
        uint64_t inSystem(double t, RankedTimes::Place* arrival_place = nullptr) const {
            const uint64_t arrived = arrivals_.countUpTo(t, arrival_place);
            const uint64_t departed = departures_.countUpTo(t);
            return arrived > departed ? arrived - departed : 0;
        }

        void forgetBefore(double t) {
            double kept = t;  // of the servers: in their own clock when they pause
            if (background_ && paused_) kept = keptUnderAPause(t);  // a queue with a pause has a background (pause())
            for (auto& schedule : schedules_) schedule.forgetBefore(kept);
            if (background_) background_->forgetBefore(t);
            arrivals_.forgetUpTo(kept);    // no message will arrive before: these instants are in every future count
            departures_.forgetUpTo(kept);
        }

        /**
         * For forgetBefore() of a queue with a pause, kept out of the code of the other queues: a pause that is behind
         * every future message is taken out, then the instant from which the servers keep their history is given in
         * their own clock.
         */
        [[gnu::noinline, gnu::cold]] double keptUnderAPause(double t) {
            settlePauses();
            if (paused_) kept_from_ = std::max(kept_from_, pauses_.serverTimeFrom(t));
            return paused_ ? kept_from_ : t;
        }

        Parameters p_;
        std::vector<ServerSchedule> schedules_;
        std::optional<FluidBacklog> background_;
        RankedTimes arrivals_;      // of the accepted messages; both only with max_queue_messages
        RankedTimes departures_;
        double first_arrival_ = std::numeric_limits<double>::infinity();
        double latest_arrival_ = -std::numeric_limits<double>::infinity();
        double now_ = -std::numeric_limits<double>::infinity();           // latest send time seen: lower bound of the simulation time
        double pruned_until_ = -std::numeric_limits<double>::infinity();
        double activation_time_ = 0.0;                                    // when the current description took effect
        uint64_t served_ = 0;
        uint64_t dropped_ = 0;
        uint64_t reconfigurations_ = 0;
        double busy_time_ = 0.0;
        double last_backlog_ = 0.0;
        bool draining_ = false;  // a live change left a backlog or scheduled messages that have not drained yet
        // In the room after draining_, so that the queue keeps the size it had before holding (36 000 queues at national
        // scale, under the 4096-byte class of the allocator)
        bool paused_ = false;     // pauses_ is not empty: the schedules follow the clock of the servers
        bool holding_ = false;    // setHolding()
        bool last_held_ = false;  // the last message lost was held (wasHeld())
        uint8_t replay_ = kNotReplaying;  // scheduling again (replay()): how the message comes out
        uint16_t given_up_ = 0;           // times the held messages got their times for good (fold()), up to 65535
        // Spread arrivals (spreadInstant): instant of the last message placed by the stream (infinite while it does not
        // run), send time of the first message of the current step, messages of that step so far, observed rate
        double stream_ = std::numeric_limits<double>::infinity();
        double step_start_ = -std::numeric_limits<double>::infinity();
        double step_messages_ = 0.0;
        double stream_rate_ = 0.0;
        Rng rng_;
        ServerSchedule::Fragments candidate_;       // scratch buffers (not state)
        ServerSchedule::Fragments best_fragments_;
        ServerSchedule::Position candidate_position_, best_position_;
        RankedTimes::Place arrival_place_;
        // Pauses of the servers. They come last, so that a queue without one keeps the layout it had
        ServerPauses pauses_;                                   // not yet behind every future message (settlePauses())
        std::unique_ptr<HoldState> hold_;                       // what it holds, its copy (replay()); made when needed
        std::optional<ServerPauses::Window> described_pause_;   // 'pause' of the description in effect
        std::vector<PatternInForce> patterns_;                  // named in the state while they are in force
        double kept_from_ = -std::numeric_limits<double>::infinity();  // history of the servers kept from there, in their clock
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::QueueDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::QueueDelay);

#endif // IFM_QUEUE_DELAY_FUNCTION_H
