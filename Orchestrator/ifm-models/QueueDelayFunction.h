/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_QUEUE_DELAY_FUNCTION_H
#define IFM_QUEUE_DELAY_FUNCTION_H

#include "DelayFunctions.h"
#include "QueueingProcesses.h"
#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/types/optional.hpp>
#include <ser20/types/utility.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

/**
 * Queue delay function of the ifm-models library (issue #88, track B).
 *
 * The element is a FIFO queue in front of 'servers' identical non-preemptive servers. A message crossing it waits for
 * the work ahead of it (the IFM messages already scheduled on the servers and, optionally, the backlog of a fluid
 * background load), is served, then travels for the propagation delay. Because the state is shared by every message
 * crossing the element, a congested element slows down every path through it, and a burst emitted at one instant
 * is serialised instead of being delivered at once.
 *
 *   {"type": "queue",
 *    "link_rate_bps": 64000, "message_size_bytes": 60,      // service = size * 8 / rate (rate may vary in time)
 *    "service_time": {"type": "exponential", "mean": 0.002}, // or a service time distribution instead of the two above
 *    "servers": 1,
 *    "propagation_delay": 0.01,                             // after service, not queued (seconds, may vary in time)
 *    "max_queue_messages": 50,                              // optional: messages in the element, waiting or in service
 *    "max_backlog_seconds": 2.0,                            // optional: buffer as seconds of work, background included
 *    "background_load": {"type": "ramp", "start": 40, "end": 50, "from": 0, "to": 1.5},  // optional, single server
 *    "fluid_step": 0.01, "history_window": 60}
 *
 * A message is lost (applyWithLoss returns true) when it finds 'max_queue_messages' messages in the element or when
 * the work ahead of it plus its own service exceeds 'max_backlog_seconds'.
 */
namespace ifm {

class QueueDelay: public DelayFunction {
    public:
        QueueDelay() = default;  // Default constructor needed for deserialization

        static std::shared_ptr<QueueDelay> fromJson(const nlohmann::json& j, uint64_t seed, double now) {
            auto q = std::make_shared<QueueDelay>();
            bool has_rate = j.contains("link_rate_bps");
            bool has_service = j.contains("service_time");
            if (has_rate == has_service)
                throw std::invalid_argument("Delay function 'queue': give either 'link_rate_bps' (with 'message_size_bytes') or 'service_time'");
            if (has_rate) {
                q->link_rate_bps_ = TimeFunction::fromJson(j.at("link_rate_bps"));
                if (q->link_rate_bps_->minValue() <= 0) throw std::invalid_argument("Delay function 'queue': 'link_rate_bps' must be positive");
                q->message_size_bytes_ = j.value("message_size_bytes", 64.0);
                if (q->message_size_bytes_ <= 0) throw std::invalid_argument("Delay function 'queue': 'message_size_bytes' must be positive");
            } else {
                q->service_time_ = ShiftedDistribution::fromJson(j.at("service_time"));
            }
            int servers = j.value("servers", 1);
            if (servers < 1) throw std::invalid_argument("Delay function 'queue': 'servers' must be at least 1");
            q->schedules_.resize(static_cast<size_t>(servers));
            if (j.contains("propagation_delay")) {
                q->propagation_ = TimeFunction::fromJson(j.at("propagation_delay"));
                if (q->propagation_.minValue() < 0) throw std::invalid_argument("Delay function 'queue': 'propagation_delay' must be non-negative");
            }
            q->max_queue_messages_ = j.value("max_queue_messages", 0);
            if (q->max_queue_messages_ < 0) throw std::invalid_argument("Delay function 'queue': 'max_queue_messages' must be non-negative");
            q->max_backlog_seconds_ = j.value("max_backlog_seconds", std::numeric_limits<double>::infinity());
            if (q->max_backlog_seconds_ <= 0) throw std::invalid_argument("Delay function 'queue': 'max_backlog_seconds' must be positive");
            q->history_window_ = j.value("history_window", 60.0);
            if (j.contains("background_load")) {
                if (servers != 1) throw std::invalid_argument("Delay function 'queue': 'background_load' needs a single server");
                q->background_ = FluidBacklog(TimeFunction::fromJson(j.at("background_load")), now, j.value("fluid_step", 0.01), q->max_backlog_seconds_);
            }
            q->rng_ = Rng(seed);
            q->first_arrival_ = std::numeric_limits<double>::infinity();
            q->latest_arrival_ = -std::numeric_limits<double>::infinity();
            return q;
        }

        bool applyWithLoss(InformationReceived& info) override {
            const double arrival = info.time_received;
            first_arrival_ = std::min(first_arrival_, arrival);
            if (arrival > latest_arrival_) {
                latest_arrival_ = arrival;
                forgetBefore(latest_arrival_ - history_window_);
            }

            const double backlog = background_ ? background_->at(arrival) : 0.0;
            const double ready = arrival + backlog;
            const double service = serviceTime(arrival);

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

            if (max_queue_messages_ > 0 && inSystem(arrival) >= static_cast<size_t>(max_queue_messages_)) {
                dropped_++;
                return true;
            }
            if (departure - arrival > max_backlog_seconds_) {  // work ahead plus own service exceeds the buffer
                dropped_++;
                return true;
            }

            schedules_[best].commit(best_fragments_);
            if (max_queue_messages_ > 0) recordStay(arrival, departure);
            served_++;
            busy_time_ += service;
            last_backlog_ = backlog;
            info.time_received = departure + propagation_(departure);
            return false;
        }

        /** Without loss reporting (unit tests, benchmarks); a lost message keeps its arrival time. */
        void apply(InformationReceived& info) override {
            applyWithLoss(info);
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
            return s;
        }

        uint64_t served() const { return served_; }
        uint64_t dropped() const { return dropped_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), link_rate_bps_, message_size_bytes_, service_time_, schedules_, propagation_,
               max_queue_messages_, max_backlog_seconds_, history_window_, background_, stays_, first_arrival_, latest_arrival_,
               served_, dropped_, busy_time_, last_backlog_);
            serializeEngine(ar, rng_);
        }

    private:
        double serviceTime(double t) {
            if (link_rate_bps_) return message_size_bytes_ * 8.0 / (*link_rate_bps_)(t);
            return service_time_->sample(rng_, t);
        }

        /** Messages in the element at time t (arrived at or before t, not yet departed). */
        size_t inSystem(double t) const {
            auto it = std::upper_bound(stays_.begin(), stays_.end(), t,
                                       [](double value, const std::pair<double, double>& stay) { return value < stay.first; });
            size_t n = 0;
            for (; it != stays_.end(); ++it) n += it->second <= t;
            return n;
        }

        void recordStay(double arrival, double departure) {
            auto it = std::upper_bound(stays_.begin(), stays_.end(), departure,
                                       [](double value, const std::pair<double, double>& stay) { return value < stay.first; });
            stays_.insert(it, {departure, arrival});
        }

        void forgetBefore(double t) {
            for (auto& schedule : schedules_) schedule.forgetBefore(t);
            if (background_) background_->forgetBefore(t);
            auto it = std::upper_bound(stays_.begin(), stays_.end(), t,
                                       [](double value, const std::pair<double, double>& stay) { return value < stay.first; });
            size_t stale = static_cast<size_t>(it - stays_.begin());
            if (stale >= ServerSchedule::kPruneBatch || (stale > 0 && 2 * stale >= stays_.size())) stays_.erase(stays_.begin(), it);  // batched
        }

        std::optional<TimeFunction> link_rate_bps_;
        double message_size_bytes_ = 64.0;
        std::optional<ShiftedDistribution> service_time_;
        std::vector<ServerSchedule> schedules_;
        TimeFunction propagation_{0.0};
        int max_queue_messages_ = 0;
        double max_backlog_seconds_ = std::numeric_limits<double>::infinity();
        double history_window_ = 60.0;
        std::optional<FluidBacklog> background_;
        std::vector<std::pair<double, double>> stays_;  // (departure, arrival), sorted by departure; only with max_queue_messages
        double first_arrival_ = std::numeric_limits<double>::infinity();
        double latest_arrival_ = -std::numeric_limits<double>::infinity();
        uint64_t served_ = 0;
        uint64_t dropped_ = 0;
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
