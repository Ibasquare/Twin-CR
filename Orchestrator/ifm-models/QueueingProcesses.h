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
 * Queueing building blocks of the ifm-models library. Standard library, nlohmann::json and ser20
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
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ifm {

// ---------------------------------------------------------------------------------------------------------------------
// Searches in sorted arrays
// ---------------------------------------------------------------------------------------------------------------------

/**
 * Binary searches without a data-dependent branch: the instants searched for are far out of order on a shared element,
 * so a branch per step would be mispredicted half of the time.
 */
namespace sorted {

/** Index of the first value greater than x in the sorted array, n when there is none. */
inline size_t firstAfter(const double* values, size_t n, double x) {
    const double* base = values;
    while (n > 1) {
        const size_t half = n / 2;
        base += half & (0 - static_cast<size_t>(base[half - 1] <= x));
        n -= half;
    }
    return static_cast<size_t>(base - values) + static_cast<size_t>(n == 1 && *base <= x);
}

/** Index of the first value at or after x. */
inline size_t firstAtOrAfter(const double* values, size_t n, double x) {
    const double* base = values;
    while (n > 1) {
        const size_t half = n / 2;
        base += half & (0 - static_cast<size_t>(base[half - 1] < x));
        n -= half;
    }
    return static_cast<size_t>(base - values) + static_cast<size_t>(n == 1 && *base < x);
}

/**
 * firstAfter(), looked for around the place x has between 'low' and 'high' (about the first and the last value) when
 * the values are evenly spread, as the instants of a loaded element are: the values read are next to each other and
 * do not depend on each other, where the steps of a binary search over values that are not in the cache each wait for
 * the one before. Falls back on the binary search.
 */
inline size_t firstAfterNear(const double* values, size_t n, double x, double low, double high) {
    constexpr size_t kNear = 8;  // values read on each side of the expected place
    if (n >= 4 * kNear && x > low && x < high) {
        const size_t guess = static_cast<size_t>((x - low) / (high - low) * static_cast<double>(n - 1));
        const size_t from = guess > kNear ? guess - kNear : 0;
        const size_t to = std::min(n, guess + kNear);
        if ((from == 0 || values[from - 1] <= x) && values[to - 1] > x) {
            size_t before = 0;
            for (size_t k = from; k < to; k++) before += static_cast<size_t>(values[k] <= x);
            return from + before;
        }
    }
    return firstAfter(values, n, x);
}

}  // namespace sorted

// ---------------------------------------------------------------------------------------------------------------------
// ServerSchedule: committed busy periods of one non-preemptive server
// ---------------------------------------------------------------------------------------------------------------------

/**
 * The busy periods are kept sorted, non-overlapping and merged, in chunks of at most kChunkMax periods. A shared
 * element of a national-size graph receives hundreds of thousands of messages per second far out of order (one
 * substation's batch after the other): each insertion then costs one search over the chunks and one inside a chunk,
 * both without a data-dependent branch, plus a move inside one chunk, instead of a move of every later period.
 * In-order arrivals take O(1) paths at the back.
 */
class ServerSchedule {
    public:
        using Fragments = std::vector<std::pair<double, double>>;

        /**
         * Where plan() found the first busy period ending after 'ready'. Given back to commit(), it lets the fragments
         * be reserved without a second search. Valid until the schedule changes.
         */
        struct Position {
            static constexpr size_t kNone = std::numeric_limits<size_t>::max();
            size_t chunk = kNone;  // kNone: the message is served after everything committed, nothing to find
            size_t index = 0;
        };

        /**
         * Departure of a message ready at 'ready' needing 'service' seconds, served in the idle time after 'ready'.
         * 'fragments' receives the intervals it would occupy. Reserves nothing (see commit()).
         *
         * 'scattered' only chooses how the busy periods are searched, never what is found. The batches of one source
         * after the other reach a shared element as increasing runs: the first steps of a binary search repeat from
         * one message to the next, and a search with branches is the fastest. Instants in no order at all (arrivals
         * spread over the step) are searched without a data-dependent branch, around their expected place.
         */
        double plan(double ready, double service, Fragments& fragments, Position* where = nullptr, bool scattered = false) const {
            fragments.clear();
            if (where) where->chunk = Position::kNone;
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
            size_t c, i;
            const Chunk* chunk;
            if (scattered) {
                c = chunkEndingAfter(ready);
                chunk = &chunks_[c];
                i = firstEndingAfterNear(chunk->data(), chunk->size(), ready, c > 0 ? ends_[c - 1] : chunk->front().end, ends_[c]);
            } else {
                c = static_cast<size_t>(std::upper_bound(ends_.begin(), ends_.end(), ready) - ends_.begin());
                chunk = &chunks_[c];
                i = static_cast<size_t>(std::upper_bound(chunk->begin(), chunk->end(), ready, [](double value, const Period& p) { return value < p.end; }) -
                                        chunk->begin());
            }
            if (where) {
                where->chunk = c;
                where->index = i;
            }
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

        /**
         * Commit the intervals returned by plan(). With the position that plan() gave for them, and no change of the
         * schedule in between, the periods are reached directly: a fragment starts where a busy period ends, so the
         * period that takes it is the one before, or the one reached by the fragment before it.
         */
        void commit(const Fragments& fragments, const Position* where = nullptr) {
            if (!where || where->chunk == Position::kNone) {
                for (const auto& [start, end] : fragments) reserve(start, end);
                return;
            }
            size_t c = where->chunk, i = where->index;
            bool first = true;
            for (const auto& [start, end] : fragments) {
                if (first) {
                    // Every period before the one plan() found ends at or before 'ready': only the one right before
                    // it can end exactly where the first fragment starts, and it then takes the fragment
                    first = false;
                    if (i > 0) {
                        if (chunks_[c][i - 1].end == start) i--;
                    } else if (c > 0 && ends_[c - 1] == start) {
                        c--;
                        i = chunks_[c].size() - 1;
                    }
                } else if (chunks_[c][i].end < start) {  // the period after the gap was not absorbed: it takes this fragment
                    if (++i == chunks_[c].size()) {
                        c++;
                        i = 0;
                    }
                }
                if (end <= start) continue;
                reserveAt(c, i, start, end);
            }
        }

        /** Commit [start, end), which must not overlap a committed period; contiguous periods are merged. */
        void reserve(double start, double end) {
            if (end <= start) return;
            if (chunks_.empty() || start > ends_.back()) {  // after everything: new period at the back
                if (chunks_.empty() || chunks_.back().size() >= kChunkMax) {
                    chunks_.emplace_back();
                    ends_.push_back(end);
                    indexFrom(ends_.size() - 1);
                }
                chunks_.back().push_back(Period{start, end});
                ends_.back() = end;
                indexed(ends_.size() - 1);
                count_++;
                return;
            }
            if (start == ends_.back()) {  // right behind the last period: extend it
                chunks_.back().back().end = end;
                ends_.back() = end;
                indexed(ends_.size() - 1);
                return;
            }
            // First period ending at or after 'start' (it exists: start < ends_.back())
            size_t c = sorted::firstAtOrAfter(ends_.data(), ends_.size(), start);
            size_t i = firstEndingAtOrAfter(chunks_[c].data(), chunks_[c].size(), start);
            reserveAt(c, i, start, end);
        }

        /** Forget busy periods that ended at or before t (no message can arrive that early any more). O(1) when none did. */
        void forgetBefore(double t) {
            if (chunks_.empty() || chunks_.front().front().end > t) return;
            const size_t whole = chunkEndingAfter(t);  // chunks that ended at or before t
            if (whole > 0) {
                for (size_t c = 0; c < whole; c++) count_ -= chunks_[c].size();
                chunks_.erase(chunks_.begin(), chunks_.begin() + static_cast<std::ptrdiff_t>(whole));
                ends_.erase(ends_.begin(), ends_.begin() + static_cast<std::ptrdiff_t>(whole));
                indexFrom(0);
            }
            if (chunks_.empty()) return;
            Chunk& first = chunks_.front();  // then the stale head of the first chunk, when it is worth a move
            const size_t stale = firstEndingAfter(first.data(), first.size(), t);
            if (stale >= kChunkMax / 8 || (stale > 0 && 2 * stale >= first.size())) {
                first.erase(first.begin(), first.begin() + static_cast<std::ptrdiff_t>(stale));
                count_ -= stale;
            }
        }

        /** Move every busy period by 'seconds' (the clock of the server is set forward, see ServerPauses). */
        void shift(double seconds) {
            for (size_t c = 0; c < chunks_.size(); c++) {
                for (auto& period : chunks_[c]) {
                    period.start += seconds;
                    period.end += seconds;
                }
                ends_[c] = chunks_[c].back().end;
            }
            for (double& top : tops_) top += seconds;  // each one is an end: the same sum
        }

        double busyUntil() const { return ends_.empty() ? -std::numeric_limits<double>::infinity() : ends_.back(); }
        size_t periods() const { return count_; }

        static constexpr size_t kChunkMax = 256;   // periods per chunk: 4 kB, moved in a few tens of nanoseconds
        static constexpr size_t kPruneBatch = 4096;
        static constexpr size_t kGroup = 16;       // chunk ends per entry of the index over them
        static constexpr size_t kIndexMin = 64;    // chunks from which the index is kept
        static constexpr size_t kNear = 8;       // periods read on each side of the expected place of an instant

        template<class Archive>
        void save(Archive& ar) const {
            ar(chunks_, ends_, count_);
        }
        template<class Archive>
        void load(Archive& ar) {
            ar(chunks_, ends_, count_);
            indexFrom(0);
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

        // The same searches (see 'sorted') on the ends of the periods
        /** Index of the first period ending after x. */
        static size_t firstEndingAfter(const Period* periods, size_t n, double x) {
            const Period* base = periods;
            while (n > 1) {
                const size_t half = n / 2;
                base += half & (0 - static_cast<size_t>(base[half - 1].end <= x));
                n -= half;
            }
            return static_cast<size_t>(base - periods) + static_cast<size_t>(n == 1 && base->end <= x);
        }
        /**
         * The same index, looked for around the place 'x' has between 'low' and 'high' (about the first and the last
         * end of the chunk) when the periods are evenly spread, as the arrivals of a loaded element are: the periods
         * read are next to each other and do not depend on each other, where the steps of a binary search over a
         * chunk that is not in the cache each wait for the one before. Falls back on the binary search.
         */
        static size_t firstEndingAfterNear(const Period* periods, size_t n, double x, double low, double high) {
            if (n >= 4 * kNear && x > low && x < high) {
                const size_t guess = static_cast<size_t>((x - low) / (high - low) * static_cast<double>(n - 1));
                const size_t from = guess > kNear ? guess - kNear : 0;
                const size_t to = std::min(n, guess + kNear);
                if ((from == 0 || periods[from - 1].end <= x) && periods[to - 1].end > x) {
                    size_t before = 0;
                    for (size_t k = from; k < to; k++) before += static_cast<size_t>(periods[k].end <= x);
                    return from + before;
                }
            }
            return firstEndingAfter(periods, n, x);
        }
        /** Index of the first period ending at or after x. */
        static size_t firstEndingAtOrAfter(const Period* periods, size_t n, double x) {
            const Period* base = periods;
            while (n > 1) {
                const size_t half = n / 2;
                base += half & (0 - static_cast<size_t>(base[half - 1].end < x));
                n -= half;
            }
            return static_cast<size_t>(base - periods) + static_cast<size_t>(n == 1 && base->end < x);
        }

        /**
         * Commit [start, end) on the period at (c, i), the first one ending at or after 'start': extend it when the
         * interval is contiguous to it, else insert a period before it; then absorb the following periods that the
         * new end touches. (c, i) is left on the period that holds the interval.
         */
        void reserveAt(size_t& c, size_t& i, double start, double end) {
            const size_t first_chunk = c;
            bool chunks_changed = false;
            Chunk* chunk = &chunks_[c];
            if ((*chunk)[i].start <= start) {
                (*chunk)[i].end = std::max((*chunk)[i].end, end);  // contiguous: extend it
            } else {
                chunk->insert(chunk->begin() + static_cast<std::ptrdiff_t>(i), Period{start, end});
                count_++;
            }
            for (;;) {
                Period& current = (*chunk)[i];
                if (i + 1 < chunk->size()) {  // next period in the same chunk
                    const Period& following = (*chunk)[i + 1];
                    if (following.start > current.end) break;
                    current.end = std::max(current.end, following.end);
                    chunk->erase(chunk->begin() + static_cast<std::ptrdiff_t>(i + 1));
                    count_--;
                } else {                      // next period is the first of the next chunk
                    if (c + 1 == chunks_.size()) break;
                    Chunk& next = chunks_[c + 1];
                    if (next.front().start > current.end) break;
                    current.end = std::max(current.end, next.front().end);
                    next.erase(next.begin());
                    count_--;
                    if (next.empty()) {
                        chunks_.erase(chunks_.begin() + static_cast<std::ptrdiff_t>(c + 1));
                        ends_.erase(ends_.begin() + static_cast<std::ptrdiff_t>(c + 1));
                        chunk = &chunks_[c];
                        chunks_changed = true;
                    }
                }
            }
            ends_[c] = chunk->back().end;
            if (chunk->size() > kChunkMax) {  // split in two halves
                const size_t half = chunk->size() / 2;
                Chunk second(chunk->begin() + static_cast<std::ptrdiff_t>(half), chunk->end());
                chunk->resize(half);
                const double second_end = ends_[c];
                ends_[c] = chunk->back().end;
                chunks_.insert(chunks_.begin() + static_cast<std::ptrdiff_t>(c + 1), std::move(second));
                ends_.insert(ends_.begin() + static_cast<std::ptrdiff_t>(c + 1), second_end);
                chunks_changed = true;
                if (i >= half) {
                    c++;
                    i -= half;
                }
            }
            if (chunks_changed) indexFrom(first_chunk);
            else indexed(first_chunk);
        }

        /** First chunk ending after x (the number of chunks when there is none). */
        size_t chunkEndingAfter(double x) const {
            if (tops_.empty()) return sorted::firstAfter(ends_.data(), ends_.size(), x);
            // The groups before this one end at or before x; the answer is in it, or right after it
            const size_t from = sorted::firstAfter(tops_.data(), tops_.size(), x) * kGroup;
            const size_t to = std::min(ends_.size(), from + kGroup);
            size_t before = 0;
            for (size_t k = from; k < to; k++) before += static_cast<size_t>(ends_[k] <= x);
            return from + before;
        }
        /** The end of chunk c changed: keep the index over the chunk ends. */
        void indexed(size_t c) {
            if (c % kGroup == kGroup - 1 && c / kGroup < tops_.size()) tops_[c / kGroup] = ends_[c];
        }
        /** Chunks were added or removed from chunk c on: rebuild the index from there. */
        void indexFrom(size_t c) {
            const size_t groups = ends_.size() >= kIndexMin ? ends_.size() / kGroup : 0;
            const size_t valid = std::min({c / kGroup, tops_.size(), groups});  // the entries before are unchanged
            tops_.resize(groups);
            for (size_t g = valid; g < groups; g++) tops_[g] = ends_[g * kGroup + kGroup - 1];
        }

        std::vector<Chunk> chunks_;  // non-empty chunks; periods sorted, non-overlapping and merged across chunks
        std::vector<double> ends_;   // ends_[c] == chunks_[c].back().end: contiguous search keys
        std::vector<double> tops_;   // tops_[g] == ends_[g * kGroup + kGroup - 1] when there are many chunks: the
                                     // search over the chunk ends then stays in a few cache lines (not serialised)
        size_t count_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------------
// RankedTimes: how many of the recorded instants are at or before t
// ---------------------------------------------------------------------------------------------------------------------

/**
 * A sorted collection of instants (duplicates allowed) answering countUpTo(t). A message-count buffer needs the number
 * of messages in the element at an arbitrary instant: the arrivals up to t minus the departures up to t, each given by
 * one RankedTimes.
 *
 * Up to kChunkMax instants are kept in one sorted vector: this is the case of a link used by one source, and it costs
 * what a plain vector costs. Beyond that (a shared element of a national-size graph, fed far out of order), the
 * instants are kept like the busy periods of ServerSchedule, in sorted chunks of at most kChunkMax values, with the
 * largest value of each chunk in a contiguous array (search) and a Fenwick tree over the chunk sizes (rank). An
 * insertion or a count then costs two binary searches, a move inside one chunk and a walk of the tree, instead of a
 * move or a scan of every later instant.
 *
 * forgetUpTo(t) drops instants that every future question includes (questions at or after t): they stay counted.
 */
class RankedTimes {
    public:
        /**
         * Where countUpTo(t) stopped. Given to insert(t), with no change in between, the instant is recorded there
         * without a second search.
         */
        struct Place {
            static constexpr size_t kNone = std::numeric_limits<size_t>::max();  // at the back, or nothing to find
            static constexpr size_t kSingle = kNone - 1;                         // in the single vector
            size_t chunk = kNone;
            size_t index = 0;
        };

        void insert(double x, const Place* where = nullptr) {
            kept_++;
            if (chunks_.empty()) {  // few instants: one sorted vector
                if (single_.empty() || x >= single_.back()) {
                    single_.push_back(x);
                } else if (where && where->chunk == Place::kSingle) {
                    single_.insert(single_.begin() + static_cast<std::ptrdiff_t>(where->index), x);
                } else {
                    single_.insert(std::upper_bound(single_.begin(), single_.end(), x), x);
                }
                if (single_.size() > kChunkMax) splitSingle();
                return;
            }
            if (x >= maxima_.back()) {  // at or after everything recorded: at the back
                if (chunks_.back().size() >= kChunkMax) {
                    chunks_.emplace_back();
                    maxima_.push_back(x);
                    appendToTree();
                }
                chunks_.back().push_back(x);
                maxima_.back() = x;
                addToTree(chunks_.size() - 1);
                return;
            }
            // First chunk whose largest value exceeds x: x goes inside it and the largest value does not change
            if (where && where->chunk < Place::kSingle) {
                insertAt(where->chunk, where->index, x);
                return;
            }
            const size_t c = sorted::firstAfter(maxima_.data(), maxima_.size(), x);
            insertAt(c, placeIn(c, x), x);
        }

        /**
         * Number of instants at or before t, forgotten ones included (exact for t at or after the last forgetUpTo).
         * 'where' receives the place of t, for insert().
         */
        uint64_t countUpTo(double t, Place* where = nullptr) const {
            if (where) where->chunk = Place::kNone;
            if (chunks_.empty()) {
                if (single_.empty() || t >= single_.back()) return forgotten_ + kept_;
                // Before the first one (a burst at one instant: nothing has left yet), or inside. One source in order:
                // the branches of this search are predicted, which is faster than the search without branches.
                const size_t i = t < single_.front() ? 0 : static_cast<size_t>(std::upper_bound(single_.begin(), single_.end(), t) - single_.begin());
                if (where) {
                    where->chunk = Place::kSingle;
                    where->index = i;
                }
                return forgotten_ + i;
            }
            if (t >= maxima_.back()) return forgotten_ + kept_;
            const size_t c = sorted::firstAfter(maxima_.data(), maxima_.size(), t);
            const Chunk& chunk = chunks_[c];
            const size_t i = placeIn(c, t);
            if (where) {
                where->chunk = c;
                where->index = i;
            }
            if (c + 1 == chunks_.size()) return forgotten_ + kept_ - (chunk.size() - i);  // in the last chunk: from the back
            uint64_t before = 0;  // values in the chunks before c
            for (size_t k = c; k > 0; k -= k & (~k + 1)) before += tree_[k];
            return forgotten_ + before + i;
        }

        /**
         * Forget instants at or before t; they stay counted. Whole chunks go at once, the head of the first chunk
         * when it is worth a move, so a few instants at or before t may be kept: the counts do not depend on it.
         */
        void forgetUpTo(double t) {
            if (chunks_.empty()) {
                if (single_.empty() || single_.front() > t) return;
                forgetHeadOf(single_, t);
                return;
            }
            if (chunks_.front().front() > t) return;
            size_t whole = 0;
            uint64_t removed = 0;
            while (whole < chunks_.size() && maxima_[whole] <= t) removed += chunks_[whole++].size();
            if (whole > 0) {
                chunks_.erase(chunks_.begin(), chunks_.begin() + static_cast<std::ptrdiff_t>(whole));
                maxima_.erase(maxima_.begin(), maxima_.begin() + static_cast<std::ptrdiff_t>(whole));
                kept_ -= removed;
                forgotten_ += removed;
            }
            if (!chunks_.empty()) removed += forgetHeadOf(chunks_.front(), t);
            if (removed > 0) rebuildTree();  // when no chunk is left, the next instants go to the single vector again
        }

        void clear() { *this = RankedTimes(); }

        /** Move every instant kept by 'seconds'; the forgotten ones stay counted. */
        void shift(double seconds) {
            for (auto& x : single_) x += seconds;
            for (size_t c = 0; c < chunks_.size(); c++) {
                for (auto& x : chunks_[c]) x += seconds;
                maxima_[c] = chunks_[c].back();
            }
        }

        /** Instants kept in memory. */
        size_t size() const { return static_cast<size_t>(kept_); }

        static constexpr size_t kChunkMax = 256;  // instants per chunk: 4 kB, as a chunk of ServerSchedule

        template<class Archive>
        void serialize(Archive& ar) {
            ar(single_, chunks_, maxima_, tree_, kept_, forgotten_);
        }

    private:
        using Chunk = std::vector<double>;

        /** Index of the first value after t in chunk c, the first chunk whose largest value is after t. */
        size_t placeIn(size_t c, double t) const {
            const Chunk& chunk = chunks_[c];
            return sorted::firstAfterNear(chunk.data(), chunk.size(), t, c > 0 ? maxima_[c - 1] : chunk.front(), maxima_[c]);
        }

        /** The single vector became too long: two chunks from now on. */
        void splitSingle() {
            const auto half = single_.begin() + static_cast<std::ptrdiff_t>(single_.size() / 2);
            chunks_.emplace_back(single_.begin(), half);
            chunks_.emplace_back(half, single_.end());
            maxima_ = {chunks_[0].back(), chunks_[1].back()};
            Chunk().swap(single_);
            rebuildTree();
        }

        /** x goes at index i of chunk c, before a larger value: the largest value of the chunk does not change. */
        void insertAt(size_t c, size_t i, double x) {
            Chunk& chunk = chunks_[c];
            chunk.insert(chunk.begin() + static_cast<std::ptrdiff_t>(i), x);
            if (chunk.size() <= kChunkMax) {
                addToTree(c);
                return;
            }
            const size_t half = chunk.size() / 2;  // split in two halves
            Chunk second(chunk.begin() + static_cast<std::ptrdiff_t>(half), chunk.end());
            chunk.resize(half);
            const double first_max = chunk.back();
            chunks_.insert(chunks_.begin() + static_cast<std::ptrdiff_t>(c + 1), std::move(second));  // invalidates 'chunk'
            maxima_.insert(maxima_.begin() + static_cast<std::ptrdiff_t>(c), first_max);
            rebuildTree();
        }

        /** Drop the values at or before t at the head of a sorted vector, when there are enough of them to be worth a move. */
        size_t forgetHeadOf(Chunk& values, double t) {
            const size_t stale = sorted::firstAfter(values.data(), values.size(), t);
            if (stale < kChunkMax / 8 && 2 * stale < values.size()) return 0;
            values.erase(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(stale));
            kept_ -= stale;
            forgotten_ += stale;
            return stale;
        }

        // Fenwick tree over the chunk sizes, 1-based: tree_[k] is the number of values in chunks (k - lowbit(k), k]
        void addToTree(size_t c) {
            for (size_t k = c + 1; k < tree_.size(); k += k & (~k + 1)) tree_[k]++;
        }

        void appendToTree() {  // for a new, empty last chunk
            const size_t k = tree_.size();
            uint32_t value = 0;
            for (size_t j = k - 1; j > k - (k & (~k + 1)); j -= j & (~j + 1)) value += tree_[j];
            tree_.push_back(value);
        }

        void rebuildTree() {
            const size_t n = chunks_.size();
            tree_.assign(n + 1, 0);
            for (size_t k = 1; k <= n; k++) {
                tree_[k] += static_cast<uint32_t>(chunks_[k - 1].size());
                const size_t parent = k + (k & (~k + 1));
                if (parent <= n) tree_[parent] += tree_[k];
            }
        }

        Chunk single_;                 // every instant, sorted, while chunks_ is empty
        std::vector<Chunk> chunks_;    // non-empty sorted chunks; every value of a chunk is at most any value of the next
        std::vector<double> maxima_;   // maxima_[c] == chunks_[c].back(): contiguous search keys
        std::vector<uint32_t> tree_;   // chunks_.size() + 1 entries while chunks_ is not empty
        uint64_t kept_ = 0;
        uint64_t forgotten_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------------
// ServerPauses: the windows during which the servers of an element serve nothing
// ---------------------------------------------------------------------------------------------------------------------

/**
 * A pause is a window [start, end) of simulation time during which no server works. The element then follows the
 * clock of its servers, which stops during a pause: before(t) is the time that clock has lost at t. The busy periods
 * of the servers are kept in that clock, so a message that arrives during a pause stands, with every other one that
 * does, at the instant the pause started (serverTime()), behind the work that was left there; the work ahead of a
 * message is what its departure minus its arrival gives in that clock, without the wait for the end of the pause;
 * and after(t, work) gives back the simulation time at which the servers have done 'work' seconds from t on.
 *
 * A few windows at most are kept, sorted and apart: one that no message can meet any more is taken out by its owner,
 * which sets the schedule of its servers forward by the time their clock lost in it (ServerSchedule::shift).
 */
class ServerPauses {
    public:
        struct Window {
            double start;
            double end;
            // Where the schedule of the servers stood, counted from the instant at which a message meets the pause,
            // for the first message that met it and for the first one that came after it (serverTime()). Zero unless
            // the arrivals are spread over the coupling step; not a number until that message has come.
            double met = std::numeric_limits<double>::quiet_NaN();
            double left = std::numeric_limits<double>::quiet_NaN();

            template<class Archive>
            void serialize(Archive& ar) {
                ar(start, end, met, left);
            }
        };

        bool empty() const { return windows_.empty(); }
        const std::vector<Window>& windows() const { return windows_; }

        /** Seconds of pause before t. */
        double before(double t) const {
            double paused = 0.0;
            for (const auto& w : windows_) paused += std::clamp(t - w.start, 0.0, w.end - w.start);
            return paused;
        }

        /**
         * Instant, in the clock of the servers, of a message scheduled at 'instant' that meets the pauses at 'seen'.
         * The two are one instant unless the arrivals are spread over the coupling step: the schedule then follows a
         * stream of instants that runs a fraction of a step ahead of or behind the instants at which the messages
         * meet a contingency, further behind for messages delayed upstream. A pause therefore starts, in the schedule,
         * where the schedule stood for the first message that met it, and ends where it stood for the first message
         * that came after it. A message that meets a pause stands where the clock stopped, whatever its own instant:
         * what the element holds is then counted from one instant, behind the work that was left there. After a pause
         * a message stands no earlier than that, so it never goes ahead of what was held.
         */
        double serverTime(double instant, double seen) {
            double lost = 0.0, stopped_at = -std::numeric_limits<double>::infinity();
            for (auto& w : windows_) {
                if (seen < w.start) break;
                if (std::isnan(w.met)) w.met = instant - seen;
                stopped_at = std::max(stopped_at, w.start + w.met - lost);
                if (seen < w.end) return stopped_at;
                if (std::isnan(w.left)) w.left = std::max(instant - seen, w.met - (w.end - w.start));
                lost += (w.end + w.left) - (w.start + w.met);
            }
            return std::max(instant - lost, stopped_at);
        }

        /**
         * Instant of the clock of the servers before which no message scheduled at 'instant' or later stands: their
         * history before it is not needed any more. It stays where the clock stopped until a message has come after
         * the pause.
         */
        double serverTimeFrom(double instant) const {
            double lost = 0.0;
            for (const auto& w : windows_) {
                const double from = w.start + (std::isnan(w.met) ? 0.0 : w.met);
                if (instant <= from) break;
                lost += std::isnan(w.left) ? instant - from : std::min(instant, w.end + w.left) - from;
            }
            return instant - lost;
        }

        /**
         * Instant at which the servers have worked 'work' seconds from t on: the pauses met on the way are added. Work
         * that ends at the instant a pause starts is done; no work at all takes no time, even during a pause.
         */
        double after(double t, double work) const {
            if (!(work > 0)) return t;
            for (const auto& w : windows_) {
                if (w.end <= t) continue;
                if (t < w.start) {
                    if (t + work <= w.start) break;
                    work -= w.start - t;
                }
                t = w.end;
            }
            return t + work;
        }

        /**
         * after(t, work) taken window by window, for a message whose time is not given yet: the pauses it waits for
         * may still end earlier or later. A Walk is where its work stands; walkFrom() starts it, pass() takes it across
         * one window, and finish() across the windows kept, giving what after() gives, bit for bit, with the same
         * windows. A walk taken across a window can do without it: its owner does so before the window is taken out.
         */
        struct Walk {
            double t = 0.0;
            double work = 0.0;
            bool done = false;  // the work ends before the next window: it is over at t + work

            template<class Archive>
            void serialize(Archive& ar) {
                ar(t, work, done);
            }
        };

        static Walk walkFrom(double t, double work) {
            return work > 0 ? Walk{t, work, false} : Walk{t, 0.0, true};  // no work takes no time (after())
        }

        /** Takes the walk across w, the next window on its way; 'waited' becomes the end of w if the work waits for it. */
        static void pass(Walk& walk, const Window& w, double& waited) {
            if (walk.done || w.end <= walk.t) return;
            if (walk.t < w.start) {
                if (walk.t + walk.work <= w.start) {
                    walk.done = true;
                    return;
                }
                walk.work -= w.start - walk.t;
            }
            walk.t = w.end;
            waited = w.end;
        }

        /** Instant at which the work of the walk is done; 'until' is the end of the last pause it waits for (-inf: none). */
        double finish(Walk walk, double& until) const {
            until = -std::numeric_limits<double>::infinity();
            for (const auto& w : windows_) {
                if (walk.done) break;
                pass(walk, w, until);
            }
            return walk.t + walk.work;
        }

        /** Simulation time of an instant of the clock of the servers; the start of a pause for the instant it stopped at. */
        double simulationTime(double server_time) const {
            double t = server_time;
            for (const auto& w : windows_) {
                if (t <= w.start) break;
                t += w.end - w.start;
            }
            return t;
        }

        /** The window, if any, in which t is. */
        const Window* at(double t) const {
            for (const auto& w : windows_)
                if (t >= w.start && t < w.end) return &w;
            return nullptr;
        }

        /** A pause on [start, end). It joins the windows it touches. */
        void add(double start, double end) {
            if (!(end > start)) return;
            Window joined{start, end};
            auto it = windows_.begin();
            while (it != windows_.end() && it->end < start) ++it;
            while (it != windows_.end() && it->start <= end) {
                if (it->start <= joined.start) {
                    joined.start = it->start;
                    joined.met = it->met;
                }
                joined.end = std::max(joined.end, it->end);
                it = windows_.erase(it);
            }
            windows_.insert(it, joined);
        }

        /** The pauses end at t: what they had left after it is given up. */
        void endAt(double t) {
            for (auto& w : windows_) {
                if (w.end <= t) continue;
                w.end = t;
                w.left = std::numeric_limits<double>::quiet_NaN();
            }
            windows_.erase(std::remove_if(windows_.begin(), windows_.end(), [](const Window& w) { return !(w.end > w.start); }), windows_.end());
        }

        /**
         * Takes out the first window when no message can meet it any more (it ended at or before t, the earliest
         * instant at which a message will meet anything) and a message has come after it. 'length' is then the time
         * the clock of the servers lost in it: their schedule is to be set forward by as much (ServerSchedule::shift).
         */
        bool takeOutBefore(double t, double& length) {
            if (!takesOutBefore(t)) return false;
            const Window& w = windows_.front();
            length = (w.end + w.left) - (w.start + w.met);
            windows_.erase(windows_.begin());
            return true;
        }

        /** Whether takeOutBefore(t) takes out the first window. */
        bool takesOutBefore(double t) const {
            return !windows_.empty() && !(windows_.front().end > t) && !std::isnan(windows_.front().left);
        }

        void clear() { windows_.clear(); }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(windows_);
        }

    private:
        std::vector<Window> windows_;  // sorted, apart from each other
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
 *
 * While the server is paused it serves nothing: the load keeps arriving and the backlog grows by rho(t), up to
 * 'max_backlog'. The owner that has pauses asks with them (at(t, pauses)); the backlog itself keeps none.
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

        /**
         * Backlog at time t of a server that pauses: the steps not integrated yet, up to t, are integrated with the
         * pauses. Every query is to be made this way for as long as a pause is not behind what is integrated.
         */
        double at(double t, const ServerPauses& pauses) {
            const double position = (t - origin_) / step_;
            if (position > static_cast<double>(first_index_)) {
                const size_t needed = static_cast<size_t>(std::ceil(position)) + 1 - first_index_;
                while (values_.size() < needed) advanceOneStep(pauses);
            }
            return at(t);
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

        /** The same with the share of the step during which the server works: all of it, but for a pause. */
        void advanceOneStep(const ServerPauses& pauses) {
            const double t0 = timeOf(values_.size() - 1);
            const double rho = load_(t0 + 0.5 * step_);
            const double served = 1.0 - std::min(1.0, (pauses.before(t0 + step_) - pauses.before(t0)) / step_);
            const double b = values_.back() + (rho - served) * step_;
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
