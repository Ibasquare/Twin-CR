/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_QUEUEING_PROCESSES_H
#define IFM_QUEUEING_PROCESSES_H

/**
 * Queueing building blocks of the ifm-models library (issue #88, track B). Standard library, nlohmann::json and ser20
 * only, so they can be unit-tested without the orchestrator.
 *
 * The IFM pushes a message through its whole path when it is emitted (look-ahead): an element therefore sees the
 * messages in emission order, and their arrival times at a shared element are not monotonic when the upstream paths
 * have different delays. A plain Lindley recursion (FIFO in processing order) would make a message wait behind one
 * that arrives later. ServerSchedule instead keeps the committed busy periods of the server; a new message is served
 * in the idle time left after its arrival, using every idle fragment until its service is complete (committed
 * reservations keep priority: they are already scheduled on the orchestrator queue and cannot move). The server is
 * thus never idle while a message waits. For in-order arrivals there are no future reservations and this is exactly
 * the FIFO single-server queue (Lindley recursion).
 */

#include "StochasticProcesses.h"

#include <nlohmann/json.hpp>
#include <ser20/ser20.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ifm {

// ---------------------------------------------------------------------------------------------------------------------
// ServerSchedule: committed busy periods of one non-preemptive server
// ---------------------------------------------------------------------------------------------------------------------

class ServerSchedule {
    public:
        using Fragments = std::vector<std::pair<double, double>>;

        /**
         * Departure of a message ready at 'ready' needing 'service' seconds, served in the idle time after 'ready'.
         * 'fragments' receives the intervals it would occupy. Reserves nothing (see commit()).
         */
        double plan(double ready, double service, Fragments& fragments) const {
            fragments.clear();
            auto it = std::upper_bound(busy_.begin(), busy_.end(), ready,
                                       [](double value, const Period& p) { return value < p.end; });  // first period ending after ready
            double t = ready;
            double remaining = service;
            for (; it != busy_.end() && remaining > 0; ++it) {
                if (it->start > t) {
                    double use = std::min(it->start - t, remaining);
                    fragments.emplace_back(t, t + use);
                    remaining -= use;
                    if (remaining <= 0) return t + use;
                }
                t = std::max(t, it->end);
            }
            if (remaining > 0) fragments.emplace_back(t, t + remaining);
            return t + std::max(remaining, 0.0);
        }

        /** Commit the intervals returned by plan(). */
        void commit(const Fragments& fragments) {
            for (const auto& [start, end] : fragments) reserve(start, end);
        }

        /** Commit [start, end); contiguous periods are merged so that the list holds busy periods, not messages. */
        void reserve(double start, double end) {
            if (end <= start) return;
            auto it = std::lower_bound(busy_.begin(), busy_.end(), start,
                                       [](const Period& p, double value) { return p.start < value; });
            it = busy_.insert(it, Period{start, end});
            if (it != busy_.begin()) {
                auto previous = std::prev(it);
                if (previous->end >= it->start) {
                    previous->end = std::max(previous->end, it->end);
                    it = std::prev(busy_.erase(it));
                }
            }
            auto next = std::next(it);
            while (next != busy_.end() && next->start <= it->end) {
                it->end = std::max(it->end, next->end);
                next = busy_.erase(next);
                it = std::prev(next);
            }
        }

        /**
         * Forget busy periods that ended before t (no message can arrive that early any more). Periods are sorted by end
         * as well as by start (they do not overlap); the erase is batched so that pruning stays O(log n) amortised.
         */
        void forgetBefore(double t) {
            auto it = std::upper_bound(busy_.begin(), busy_.end(), t, [](double value, const Period& p) { return value < p.end; });
            size_t stale = static_cast<size_t>(it - busy_.begin());
            if (stale >= kPruneBatch || (stale > 0 && 2 * stale >= busy_.size())) busy_.erase(busy_.begin(), it);
        }

        static constexpr size_t kPruneBatch = 4096;

        double busyUntil() const { return busy_.empty() ? -std::numeric_limits<double>::infinity() : busy_.back().end; }
        size_t periods() const { return busy_.size(); }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(busy_);
        }

    private:
        struct Period {
            double start;
            double end;

            template<class Archive>
            void serialize(Archive& ar) {
                ar(start, end);
            }
        };
        std::vector<Period> busy_;  // sorted, non-overlapping, merged
};

// ---------------------------------------------------------------------------------------------------------------------
// FluidBacklog: unfinished work of a fluid background load (cross traffic, flood) on a unit-capacity server
// ---------------------------------------------------------------------------------------------------------------------

/**
 * The background load rho(t) is the offered work per second as a fraction of the server capacity: 0.5 uses half of it,
 * 1.5 is a flood at 150 % of it. The backlog B(t) (seconds of work ahead) follows dB/dt = rho(t) - 1, reflected at 0
 * and capped at 'max_backlog' (a full buffer loses the excess of the flood). It is integrated on a fixed grid of
 * 'step' seconds from the activation time, with rho sampled at the middle of each step, and kept over 'history'
 * seconds so that out-of-order queries are consistent.
 *
 * A fluid below capacity creates no backlog: this models a deterministic flood or bulk transfer, not the randomness of
 * cross traffic (for that, send the traffic through the IFM or use a stochastic service time).
 */
class FluidBacklog {
    public:
        FluidBacklog() = default;
        FluidBacklog(TimeFunction load, double start_time, double step = 0.01, double max_backlog = std::numeric_limits<double>::infinity())
            : load_(std::move(load)), origin_(start_time), step_(step), max_backlog_(max_backlog), values_{0.0} {
            if (step_ <= 0) throw std::invalid_argument("Background load: 'fluid_step' must be positive");
            if (load_.minValue() < 0) throw std::invalid_argument("Background load must be non-negative");
        }

        /** Backlog (seconds of work) at time t. */
        double at(double t) {
            if (t <= timeOf(0)) return values_.front();
            size_t needed = static_cast<size_t>(std::ceil((t - timeOf(0)) / step_)) + 1;
            while (values_.size() < needed) advanceOneStep();
            double position = (t - timeOf(0)) / step_;
            size_t i = std::min(static_cast<size_t>(position), values_.size() - 2);
            double fraction = position - static_cast<double>(i);
            return values_[i] + (values_[i + 1] - values_[i]) * fraction;
        }

        /** Forget the trajectory before t (keeping the value at the last grid point before t). */
        void forgetBefore(double t) {
            if (t <= timeOf(0)) return;
            size_t drop = static_cast<size_t>((t - timeOf(0)) / step_);
            drop = std::min(drop, values_.size() - 1);
            if (drop < 1024) return;  // amortise the erase
            values_.erase(values_.begin(), values_.begin() + static_cast<std::ptrdiff_t>(drop));
            first_index_ += drop;
        }

        double maxBacklog() const { return max_backlog_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(load_, origin_, step_, max_backlog_, values_, first_index_);
        }

    private:
        double timeOf(size_t i) const { return origin_ + static_cast<double>(first_index_ + i) * step_; }

        void advanceOneStep() {
            double t0 = timeOf(values_.size() - 1);
            double rho = load_(t0 + 0.5 * step_);
            double b = values_.back() + (rho - 1.0) * step_;
            values_.push_back(std::clamp(b, 0.0, max_backlog_));
        }

        TimeFunction load_{0.0};
        double origin_ = 0.0;
        double step_ = 0.01;
        double max_backlog_ = std::numeric_limits<double>::infinity();
        std::vector<double> values_{0.0};  // B at grid points origin_ + (first_index_ + i) * step_
        size_t first_index_ = 0;
};

}  // namespace ifm

#endif // IFM_QUEUEING_PROCESSES_H
