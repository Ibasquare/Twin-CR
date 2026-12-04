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
#include <ser20/types/deque.hpp>
#include <ser20/types/vector.hpp>

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ifm {

// ---------------------------------------------------------------------------------------------------------------------
// ServerSchedule: committed busy periods of one non-preemptive server
// ---------------------------------------------------------------------------------------------------------------------

/**
 * The busy periods are kept sorted, non-overlapping and merged, in chunks of at most kChunkMax periods. A shared
 * element of a national-size graph receives hundreds of thousands of messages per second far out of order (one
 * substation's batch after the other): each insertion then costs a binary search over the chunks plus a move inside
 * one chunk, instead of a move of every later period. In-order arrivals take O(1) paths at the back.
 */
class ServerSchedule {
    public:
        using Fragments = std::vector<std::pair<double, double>>;

        /**
         * Departure of a message ready at 'ready' needing 'service' seconds, served in the idle time after 'ready'.
         * 'fragments' receives the intervals it would occupy. Reserves nothing (see commit()).
         */
        double plan(double ready, double service, Fragments& fragments) const {
            fragments.clear();
            if (!(service > 0)) return ready;
            if (chunks_.empty() || ready >= ends_.back()) {  // after everything committed: the server is free
                fragments.emplace_back(ready, ready + service);
                return ready + service;
            }
            const Period& last = chunks_.back().back();
            if (ready >= last.start) {  // during the last busy period: served right behind it (in-order arrivals, bursts)
                fragments.emplace_back(last.end, last.end + service);
                return last.end + service;
            }

            // First period ending after 'ready', then every idle fragment until the service is complete
            size_t c = static_cast<size_t>(std::upper_bound(ends_.begin(), ends_.end(), ready) - ends_.begin());
            const Chunk* chunk = &chunks_[c];
            size_t i = static_cast<size_t>(std::upper_bound(chunk->begin(), chunk->end(), ready,
                                                            [](double value, const Period& p) { return value < p.end; }) - chunk->begin());
            double t = ready;
            double remaining = service;
            for (;;) {
                const Period& p = (*chunk)[i];
                if (p.start > t) {
                    double use = std::min(p.start - t, remaining);
                    fragments.emplace_back(t, t + use);
                    remaining -= use;
                    if (remaining <= 0) return t + use;
                }
                t = std::max(t, p.end);
                if (++i == chunk->size()) {
                    if (++c == chunks_.size()) break;
                    chunk = &chunks_[c];
                    i = 0;
                }
            }
            fragments.emplace_back(t, t + remaining);
            return t + remaining;
        }

        /** Commit the intervals returned by plan(). */
        void commit(const Fragments& fragments) {
            for (const auto& [start, end] : fragments) reserve(start, end);
        }

        /** Commit [start, end), which must not overlap a committed period; contiguous periods are merged. */
        void reserve(double start, double end) {
            if (end <= start) return;
            if (chunks_.empty() || start > ends_.back()) {  // after everything: new period at the back
                if (chunks_.empty() || chunks_.back().size() >= kChunkMax) {
                    chunks_.emplace_back();
                    ends_.push_back(end);
                }
                chunks_.back().push_back(Period{start, end});
                ends_.back() = end;
                count_++;
                return;
            }
            if (start == ends_.back()) {  // right behind the last period: extend it
                chunks_.back().back().end = end;
                ends_.back() = end;
                return;
            }

            // First period q ending at or after 'start' (it exists: start < ends_.back()).
            // chunks_ is indexed at every use: erasing or inserting a chunk invalidates references into the deque.
            const size_t c = static_cast<size_t>(std::lower_bound(ends_.begin(), ends_.end(), start) - ends_.begin());
            const size_t i = static_cast<size_t>(std::lower_bound(chunks_[c].begin(), chunks_[c].end(), start,
                                                                  [](const Period& p, double value) { return p.end < value; }) - chunks_[c].begin());
            if (chunks_[c][i].start <= start) {
                chunks_[c][i].end = std::max(chunks_[c][i].end, end);  // contiguous to q: extend it
            } else {
                chunks_[c].insert(chunks_[c].begin() + static_cast<std::ptrdiff_t>(i), Period{start, end});
                count_++;
            }
            // Absorb the following periods that the new end touches
            for (;;) {
                if (i + 1 < chunks_[c].size()) {  // next period in the same chunk
                    if (chunks_[c][i + 1].start > chunks_[c][i].end) break;
                    chunks_[c][i].end = std::max(chunks_[c][i].end, chunks_[c][i + 1].end);
                    chunks_[c].erase(chunks_[c].begin() + static_cast<std::ptrdiff_t>(i + 1));
                    count_--;
                } else {                          // next period is the first of the next chunk
                    if (c + 1 == chunks_.size() || chunks_[c + 1].front().start > chunks_[c][i].end) break;
                    chunks_[c][i].end = std::max(chunks_[c][i].end, chunks_[c + 1].front().end);
                    chunks_[c + 1].erase(chunks_[c + 1].begin());
                    count_--;
                    if (chunks_[c + 1].empty()) {
                        chunks_.erase(chunks_.begin() + static_cast<std::ptrdiff_t>(c + 1));
                        ends_.erase(ends_.begin() + static_cast<std::ptrdiff_t>(c + 1));
                    }
                }
            }
            ends_[c] = chunks_[c].back().end;
            if (chunks_[c].size() > kChunkMax) {  // split in two halves
                const size_t half = chunks_[c].size() / 2;
                Chunk second(chunks_[c].begin() + static_cast<std::ptrdiff_t>(half), chunks_[c].end());
                chunks_[c].resize(half);
                const double second_end = ends_[c];
                ends_[c] = chunks_[c].back().end;
                chunks_.insert(chunks_.begin() + static_cast<std::ptrdiff_t>(c + 1), std::move(second));
                ends_.insert(ends_.begin() + static_cast<std::ptrdiff_t>(c + 1), second_end);
            }
        }

        /** Forget busy periods that ended at or before t (no message can arrive that early any more). O(1) when none did. */
        void forgetBefore(double t) {
            if (chunks_.empty() || chunks_.front().front().end > t) return;
            while (!chunks_.empty() && ends_.front() <= t) {  // whole chunks
                count_ -= chunks_.front().size();
                chunks_.pop_front();
                ends_.pop_front();
            }
            if (chunks_.empty()) return;
            Chunk& first = chunks_.front();  // then the stale head of the first chunk, when it is worth a move
            size_t stale = static_cast<size_t>(std::upper_bound(first.begin(), first.end(), t,
                                                                [](double value, const Period& p) { return value < p.end; }) - first.begin());
            if (stale >= kChunkMax / 8 || (stale > 0 && 2 * stale >= first.size())) {
                first.erase(first.begin(), first.begin() + static_cast<std::ptrdiff_t>(stale));
                count_ -= stale;
            }
        }

        double busyUntil() const { return ends_.empty() ? -std::numeric_limits<double>::infinity() : ends_.back(); }
        size_t periods() const { return count_; }

        static constexpr size_t kChunkMax = 256;   // periods per chunk: 4 kB, moved in a few tens of nanoseconds
        static constexpr size_t kPruneBatch = 4096;

        template<class Archive>
        void serialize(Archive& ar) {
            ar(chunks_, ends_, count_);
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
        using Chunk = std::vector<Period>;

        std::deque<Chunk> chunks_;  // non-empty chunks; periods sorted, non-overlapping and merged across chunks
        std::deque<double> ends_;   // ends_[c] == chunks_[c].back().end: contiguous search keys
        size_t count_ = 0;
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
        /** 'initial' is the backlog at 'start_time' (a queue reconfigured during a flood keeps what was ahead). */
        FluidBacklog(TimeFunction load, double start_time, double step = 0.01, double max_backlog = std::numeric_limits<double>::infinity(),
                     double initial = 0.0)
            : load_(std::move(load)), origin_(start_time), step_(step), max_backlog_(max_backlog), values_{std::clamp(initial, 0.0, max_backlog)} {
            if (step_ <= 0) throw std::invalid_argument("Background load: 'fluid_step' must be positive");
            if (load_.minValue() < 0) throw std::invalid_argument("Background load must be non-negative");
        }

        /** Backlog (seconds of work) at time t. */
        double at(double t) {
            // Positions are counted on the grid from the origin, not from the first value kept, so that forgetting
            // history never changes a result, not even in the last bit
            const double position = (t - origin_) / step_;
            if (position <= static_cast<double>(first_index_)) return values_.front();
            const size_t needed = static_cast<size_t>(std::ceil(position)) + 1 - first_index_;
            while (values_.size() < needed) advanceOneStep();
            const size_t grid = std::min(static_cast<size_t>(position), first_index_ + values_.size() - 2);
            const double fraction = position - static_cast<double>(grid);
            const size_t i = grid - first_index_;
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
