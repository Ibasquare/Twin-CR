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
#include "RelativeTimes.h"
#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/types/array.hpp>
#include <ser20/types/optional.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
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
 *    "servers": 1,
 *    "propagation_delay": 0.01,                             // after service, not queued (seconds, may vary in time)
 *    "max_queue_messages": 50,                              // optional: messages in the element, waiting or in service
 *    "max_backlog_seconds": 2.0,                            // optional: buffer as seconds of work, background included
 *    "max_queue_bytes": 16000,                              // optional: the same buffer in bytes (constant link rate)
 *    "background_load": {"type": "ramp", "start": 40, "end": 50, "from": 0, "to": 1.5},  // optional, single server
 *    "fluid_step": 0.01, "history_window": 60}
 *
 * A message is lost (applyWithLoss returns true) when it finds 'max_queue_messages' messages in the element or when
 * the work ahead of it plus its own service exceeds the buffer ('max_backlog_seconds', 'max_queue_bytes').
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
 * parameters: {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "duration": 60} (ContingencyPatterns.h).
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
            q->rng_ = Rng(seed);
            q->activation_time_ = now;
            return q;
        }

        bool applyWithLoss(InformationReceived& info) override {
            const double arrival = info.time_received;
            first_arrival_ = std::min(first_arrival_, arrival);
            if (arrival > latest_arrival_) latest_arrival_ = arrival;
            // History that no future message can see is dropped. A message is sent at or before the current simulation
            // time and never arrives before it, so nothing will arrive before the latest send time seen: this bound is
            // exact and keeps about one coupling step of history. 'history_window' is the fallback for callers whose
            // send times carry no information.
            const double sent = std::min(info.time_sent, arrival);
            if (sent > now_) now_ = sent;
            const double horizon = std::max(now_, latest_arrival_ - p_.history_window);
            if (horizon > pruned_until_) {
                pruned_until_ = horizon;
                forgetBefore(horizon);
            }

            const double backlog = background_ ? background_->at(arrival) : 0.0;
            const double ready = arrival + backlog;
            const double service = serviceTime(info, arrival);

            size_t best = 0;
            double departure = std::numeric_limits<double>::infinity();
            for (size_t k = 0; k < schedules_.size(); k++) {
                double d = schedules_[k].plan(ready, service, candidate_);
                if (d < departure) {
                    departure = d;
                    best = k;
                    best_fragments_.swap(candidate_);
                }
            }

            if (p_.max_queue_messages > 0 && inSystem(arrival) >= static_cast<uint64_t>(p_.max_queue_messages)) {
                dropped_++;
                return true;
            }
            if (departure - arrival > p_.max_backlog_seconds) {  // work ahead plus own service exceeds the buffer
                dropped_++;
                return true;
            }

            schedules_[best].commit(best_fragments_);
            if (p_.max_queue_messages > 0) {
                arrivals_.insert(arrival);
                departures_.insert(departure);
            }
            served_++;
            busy_time_ += service;
            last_backlog_ = backlog;
            info.time_received = departure + p_.propagation(departure);
            return false;
        }

        /** Without loss reporting (unit tests, benchmarks); a lost message keeps its arrival time. */
        void apply(InformationReceived& info) override {
            applyWithLoss(info);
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
                if (patterns::nameOf(config) == "clear" && !current_config.contains("_nominal") && !current_config.contains("background_load")) {
                    patterns::checkKeys(config, "clear", {});
                    config = current_config;  // no pattern acts on this queue: it stays as it is
                    return true;
                }
                // A named contingency (ContingencyPatterns.h): the few parameters of the queue that it changes
                effective = expandQueuePattern(config, resolveRelativeTimes(current_config, activation_time_), now);
                effective["update"] = true;
            } else if (type == "queue" && !config.value("reset", false)) {
                effective = resolveRelativeTimes(config, now);
            } else {
                return false;
            }
            if (effective.value("update", false)) {
                // Only the listed parameters change: start from the current description, with its times made absolute
                nlohmann::json merged = resolveRelativeTimes(current_config, activation_time_);
                for (auto& [key, value] : effective.items()) {
                    if (value.is_null()) merged.erase(key);
                    else merged[key] = value;
                }
                effective = std::move(merged);
            }
            effective.erase("update");
            effective.erase("reset");
            Parameters parameters = Parameters::parse(effective);  // throws on an invalid description
            const size_t requested_servers = static_cast<size_t>(parameters.servers);
            if (requested_servers < schedules_.size()) {
                const size_t busy_servers = static_cast<size_t>(std::count_if(
                    schedules_.begin(), schedules_.end(), [now](const ServerSchedule& schedule) { return schedule.busyUntil() > now; }));
                if (busy_servers > requested_servers)
                    throw std::invalid_argument("Delay function 'queue': cannot reduce 'servers' below the number with scheduled messages");
            }
            if (!apply) return true;

            const double backlog = background_ ? background_->at(now) : 0.0;
            p_ = std::move(parameters);
            if (requested_servers < schedules_.size()) {
                // Server identity has no semantics. Keep every busy schedule and remove only idle ones.
                std::stable_partition(schedules_.begin(), schedules_.end(),
                                      [now](const ServerSchedule& schedule) { return schedule.busyUntil() > now; });
            }
            schedules_.resize(requested_servers);
            if (p_.background || backlog > 0) {
                // The backlog built so far stays ahead of the next messages and drains at the server rate
                background_ = FluidBacklog(p_.background ? *p_.background : TimeFunction(0.0), now, p_.fluid_step, p_.max_backlog_seconds,
                                           std::min(backlog, p_.max_backlog_seconds));
            } else {
                background_.reset();
            }
            if (p_.max_queue_messages <= 0) {
                arrivals_.clear();
                departures_.clear();
            }
            activation_time_ = now;
            reconfigurations_++;
            config = std::move(effective);
            return true;
        }

        nlohmann::json state(double /*now*/) const override {
            double busy_until = -std::numeric_limits<double>::infinity();
            for (const auto& schedule : schedules_) busy_until = std::max(busy_until, schedule.busyUntil());
            double elapsed = latest_arrival_ - first_arrival_;
            nlohmann::json s = {
                {"servers", schedules_.size()},
                {"served", served_},
                {"dropped", dropped_},
                {"busy_until", std::isfinite(busy_until) ? nlohmann::json(busy_until) : nlohmann::json(nullptr)},
                {"utilisation", elapsed > 0 ? busy_time_ / (elapsed * static_cast<double>(schedules_.size())) : 0.0},
            };
            if (background_) s["background_backlog_seconds"] = last_backlog_;
            if (reconfigurations_ > 0) s["live_changes"] = reconfigurations_;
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
            ar(ser20::base_class<DelayFunction>(this), p_, schedules_, background_, arrivals_, departures_, first_arrival_, latest_arrival_,
               now_, pruned_until_, activation_time_, served_, dropped_, reconfigurations_, busy_time_, last_backlog_);
            serializeEngine(ar, rng_);
        }

    private:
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
                return p;
            }

            template<class Archive>
            void serialize(Archive& ar) {
                ar(link_rate_bps, size_bytes, service_seconds, uniform_size, constant_rate, service_time, servers, propagation,
                   max_queue_messages, max_backlog_seconds, history_window, background, fluid_step);
            }
        };

        /** Class of a message: O(1), no string involved. */
        static size_t classOf(const InformationReceived& info) {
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

        double serviceTime(const InformationReceived& info, double t) {
            if (p_.link_rate_bps) {
                const size_t c = p_.uniform_size ? 0 : classOf(info);
                if (p_.constant_rate) return p_.service_seconds[c];
                return p_.size_bytes[c] * 8.0 / (*p_.link_rate_bps)(t);
            }
            return p_.service_time->sample(rng_, t);
        }

        /**
         * Messages in the element at time t: arrived at or before t and not yet departed, that is the arrivals up to t
         * minus the departures up to t. Exact whatever the order in which the messages were processed.
         */
        uint64_t inSystem(double t) const {
            const uint64_t arrived = arrivals_.countUpTo(t);
            const uint64_t departed = departures_.countUpTo(t);
            return arrived > departed ? arrived - departed : 0;
        }

        void forgetBefore(double t) {
            for (auto& schedule : schedules_) schedule.forgetBefore(t);
            if (background_) background_->forgetBefore(t);
            arrivals_.forgetUpTo(t);    // no message will arrive before t: these instants are in every future count
            departures_.forgetUpTo(t);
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
        Rng rng_;
        ServerSchedule::Fragments candidate_;       // scratch buffers (not state)
        ServerSchedule::Fragments best_fragments_;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::QueueDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::QueueDelay);

#endif // IFM_QUEUE_DELAY_FUNCTION_H
