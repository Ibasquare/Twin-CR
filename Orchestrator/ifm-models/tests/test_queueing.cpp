/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the queue delay function against queueing theory, composition along IFM paths and
// deterministic flood scenarios. Fixed seeds, sample sizes and tolerances chosen so that the tests never flake.

#include "QueueDelayFunction.h"
#include "QueueSteadyState.h"
#include "RelativeTimes.h"

#include <gtest/gtest.h>
#include <ser20/archives/binary.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

struct TestInfo : public InformationReceived {
    TestInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    /** A message sent at 'sent' reaching the element under test at 'arrival' (delayed by upstream elements). */
    TestInfo(double arrival, double sent) : InformationReceived("TM_1", Value(1.0), sent, "SCADA", {}, "topic", std::nullopt, arrival) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

std::shared_ptr<QueueDelay> makeQueue(const json& config, uint64_t seed = 1, double now = 0.0) {
    return QueueDelay::fromJson(resolveRelativeTimes(config, now), seed, now);
}

/** Poisson arrival times of rate 'rate' over 'n' messages. */
std::vector<double> poissonArrivals(double rate, size_t n, uint64_t seed) {
    Rng rng(seed);
    std::exponential_distribution<double> gap(rate);
    std::vector<double> times(n);
    double t = 0;
    for (auto& x : times) {
        t += gap(rng);
        x = t;
    }
    return times;
}

/** Mean sojourn (time_received - arrival) of messages pushed in order through 'q'; skips a warm-up. */
double meanSojourn(QueueDelay& q, const std::vector<double>& arrivals, size_t warmup = 5000) {
    double sum = 0;
    size_t count = 0;
    for (size_t i = 0; i < arrivals.size(); i++) {
        TestInfo info(arrivals[i]);
        bool lost = q.applyWithLoss(info);
        if (!lost && i >= warmup) {
            sum += info.time_received - arrivals[i];
            count++;
        }
    }
    return sum / static_cast<double>(count);
}

template <class T>
std::string saveToString(const T& object) {
    std::ostringstream os(std::ios::binary);
    {
        ser20::BinaryOutputArchive ar(os);
        ar(object);
    }
    return os.str();
}

template <class T>
T loadFromString(const std::string& data) {
    std::istringstream is(data, std::ios::binary);
    ser20::BinaryInputArchive ar(is);
    T object;
    ar(object);
    return object;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Server schedule
// ---------------------------------------------------------------------------------------------------------------------

TEST(ServerSchedule, InOrderIsLindleyAndIdleFragmentsAreUsed) {
    ServerSchedule s;
    ServerSchedule::Fragments f;
    // In order: plain FIFO
    EXPECT_DOUBLE_EQ(s.plan(0.0, 1.0, f), 1.0);
    s.commit(f);
    EXPECT_DOUBLE_EQ(s.plan(0.5, 1.0, f), 2.0);
    s.commit(f);
    EXPECT_EQ(s.periods(), 1u);  // contiguous periods merged: [0, 2)
    // A message committed in the future leaves a gap [2, 5)
    s.reserve(5.0, 6.0);
    EXPECT_EQ(s.periods(), 2u);
    // Out of order: a short message is served in the gap; a long one uses the gap then resumes after [5, 6)
    EXPECT_DOUBLE_EQ(s.plan(2.5, 1.0, f), 3.5);
    EXPECT_DOUBLE_EQ(s.plan(2.5, 3.0, f), 6.5);
    ASSERT_EQ(f.size(), 2u);
    EXPECT_DOUBLE_EQ(f[0].first, 2.5);
    EXPECT_DOUBLE_EQ(f[0].second, 5.0);
    EXPECT_DOUBLE_EQ(f[1].first, 6.0);
    EXPECT_DOUBLE_EQ(f[1].second, 6.5);
    s.commit(f);  // [0, 2) [2.5, 6.5)
    EXPECT_EQ(s.periods(), 2u);
    EXPECT_DOUBLE_EQ(s.busyUntil(), 6.5);
    s.forgetBefore(2.2);  // one stale period out of two: erased (batched pruning erases when half or more are stale)
    EXPECT_EQ(s.periods(), 1u);
}

TEST(ServerSchedule, PruningStaysCheapAtHighMessageRates) {
    // 2 million messages, each its own busy period (service 1 us, one message every 100 us), 60 s of history:
    // pruning must not be quadratic (this took minutes before batching)
    ServerSchedule s;
    ServerSchedule::Fragments f;
    for (int i = 0; i < 2000000; i++) {
        double t = i * 1e-4;
        s.plan(t, 1e-6, f);
        s.commit(f);
        s.forgetBefore(t - 60.0);
    }
    EXPECT_LE(s.periods(), 600000u + ServerSchedule::kChunkMax);
}

namespace {

/** Reference schedule: one sorted vector, straightforward code (the first implementation). Slow for shared elements. */
class ReferenceSchedule {
    public:
        double plan(double ready, double service, ServerSchedule::Fragments& fragments) const {
            fragments.clear();
            auto it = std::upper_bound(busy_.begin(), busy_.end(), ready, [](double value, const P& p) { return value < p.end; });
            double t = ready, remaining = service;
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
        void commit(const ServerSchedule::Fragments& fragments) {
            for (const auto& [start, end] : fragments) {
                if (end <= start) continue;
                auto it = std::lower_bound(busy_.begin(), busy_.end(), start, [](const P& p, double value) { return p.start < value; });
                it = busy_.insert(it, P{start, end});
                if (it != busy_.begin() && std::prev(it)->end >= it->start) {
                    std::prev(it)->end = std::max(std::prev(it)->end, it->end);
                    it = std::prev(busy_.erase(it));
                }
                auto next = std::next(it);
                while (next != busy_.end() && next->start <= it->end) {
                    it->end = std::max(it->end, next->end);
                    next = busy_.erase(next);
                    it = std::prev(next);
                }
            }
        }
        size_t periodsEndingAfter(double t) const {
            return static_cast<size_t>(busy_.end() - std::upper_bound(busy_.begin(), busy_.end(), t, [](double value, const P& p) { return value < p.end; }));
        }
        double busyUntil() const { return busy_.empty() ? -std::numeric_limits<double>::infinity() : busy_.back().end; }

    private:
        struct P { double start, end; };
        std::vector<P> busy_;
};

struct ScheduleWorkload {
    const char* name;
    double rate;        // messages per second
    double disorder;    // arrivals are spread over [t, t + disorder) around the processing order
    double service;     // mean service time (exponential), 0.3 to 0.9 load
    bool prune;         // forget history one disorder behind the processing time, as the queue does
};

class ChunkedSchedule : public ::testing::TestWithParam<ScheduleWorkload> {};

TEST_P(ChunkedSchedule, MatchesTheReferenceImplementationExactly) {
    const auto w = GetParam();
    ServerSchedule chunked;
    ReferenceSchedule reference;
    ServerSchedule::Fragments f1, f2;
    Rng rng(4242);
    std::exponential_distribution<double> gap(w.rate), service(1.0 / w.service);
    std::uniform_real_distribution<double> jitter(0.0, 1.0);
    double t = 0;
    const int n = 60000;
    for (int i = 0; i < n; i++) {
        t += gap(rng);
        double arrival = t + w.disorder * jitter(rng);
        double s = service(rng);
        double d1 = chunked.plan(arrival, s, f1);
        double d2 = reference.plan(arrival, s, f2);
        ASSERT_EQ(d1, d2) << w.name << " message " << i;   // bit for bit
        ASSERT_EQ(f1, f2) << w.name << " message " << i;
        chunked.commit(f1);
        reference.commit(f2);
        if (w.prune) chunked.forgetBefore(t);  // no later arrival is before t
        if (i % 997 == 0) {
            ASSERT_EQ(chunked.busyUntil(), reference.busyUntil());
            if (!w.prune) {
                ASSERT_EQ(chunked.periods(), reference.periodsEndingAfter(-1.0));
            } else {  // pruned: the chunked schedule keeps at least every period that can still matter
                ASSERT_GE(chunked.periods(), reference.periodsEndingAfter(t));
            }
        }
    }
    if (w.prune) {
        EXPECT_LE(chunked.periods(), reference.periodsEndingAfter(t) + ServerSchedule::kChunkMax);
    }
}

INSTANTIATE_TEST_SUITE_P(Workloads, ChunkedSchedule, ::testing::Values(
    ScheduleWorkload{"in order", 1000.0, 0.0, 0.0007, false},
    ScheduleWorkload{"mild disorder", 1000.0, 0.02, 0.0007, false},
    ScheduleWorkload{"heavy disorder, many chunks", 20000.0, 1.0, 0.00003, false},
    ScheduleWorkload{"heavy disorder, near saturation", 20000.0, 1.0, 0.000045, false},
    ScheduleWorkload{"heavy disorder with pruning", 20000.0, 1.0, 0.00003, true},
    ScheduleWorkload{"sparse with pruning", 50.0, 0.5, 0.004, true}
));

TEST_P(ChunkedSchedule, PositionalCommitMatchesTheReferenceExactly) {
    // The queue hands commit() the position plan() found, so that nothing is searched twice
    const auto w = GetParam();
    ServerSchedule chunked;
    ReferenceSchedule reference;
    ServerSchedule::Fragments f1, f2;
    ServerSchedule::Position where;
    Rng rng(4343);
    std::exponential_distribution<double> gap(w.rate), service(1.0 / w.service);
    std::uniform_real_distribution<double> jitter(0.0, 1.0);
    double t = 0;
    for (int i = 0; i < 60000; i++) {
        t += gap(rng);
        const double arrival = t + w.disorder * jitter(rng);
        const double s = i % 50 == 0 ? 40 * service(rng) : service(rng);   // a long service now and then fills many gaps
        const double d1 = chunked.plan(arrival, s, f1, &where, true);   // searched as instants in no order
        const double d2 = reference.plan(arrival, s, f2);
        ASSERT_EQ(d1, d2) << w.name << " message " << i;
        ASSERT_EQ(f1, f2) << w.name << " message " << i;
        ServerSchedule::Position other;
        ASSERT_EQ(chunked.plan(arrival, s, f2, &other, false), d1) << w.name << " message " << i;  // and as batches in order
        ASSERT_EQ(f1, f2) << w.name << " message " << i;
        ASSERT_EQ(where.chunk, other.chunk) << w.name << " message " << i;
        if (where.chunk != ServerSchedule::Position::kNone) {  // nothing was searched otherwise
            ASSERT_EQ(where.index, other.index) << w.name << " message " << i;
        }
        chunked.commit(f1, &where);
        reference.commit(f2);
        if (w.prune) chunked.forgetBefore(t);
        if (i % 997 == 0) {
            ASSERT_EQ(chunked.busyUntil(), reference.busyUntil());
            if (!w.prune) {
                ASSERT_EQ(chunked.periods(), reference.periodsEndingAfter(-1.0));
            }
        }
    }
}

namespace {

/** One coupling step after the other on a shared element, as the orchestrator feeds it: one source after the other,
 *  each with increasing arrivals ('spread' false), or every message at an instant drawn in the step ('spread'). */
void compareOnBatches(bool spread, bool positional, double load) {
    ServerSchedule chunked;
    ReferenceSchedule reference;
    ServerSchedule::Fragments f1, f2;
    ServerSchedule::Position where;
    Rng rng(99);
    const int sources = 60, per_source = 80, steps = 6;
    double forgotten = -1e300;
    std::exponential_distribution<double> gap(per_source / 0.5), service(sources * per_source / load);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    for (int step = 0; step < steps; step++) {
        for (int source = 0; source < sources; source++) {
            double arrival = step;
            for (int i = 0; i < per_source; i++) {
                arrival += gap(rng);
                const double ready = spread ? step - uniform(rng) : arrival;
                const double s = service(rng);
                const double d1 = positional ? chunked.plan(ready, s, f1, &where, spread) : chunked.plan(ready, s, f1, nullptr, spread);
                const double d2 = reference.plan(ready, s, f2);
                ASSERT_EQ(d1, d2) << "step " << step << " source " << source << " message " << i;
                ASSERT_EQ(f1, f2) << "step " << step << " source " << source << " message " << i;
                if (positional) chunked.commit(f1, &where);
                else chunked.commit(f1);
                reference.commit(f2);
            }
        }
        ASSERT_EQ(chunked.busyUntil(), reference.busyUntil());
        // The reference forgets nothing: the chunked schedule keeps at least what can still matter, at most everything
        ASSERT_GE(chunked.periods(), reference.periodsEndingAfter(forgotten));
        ASSERT_LE(chunked.periods(), reference.periodsEndingAfter(-1e300));
        forgotten = step - 1.0;
        chunked.forgetBefore(forgotten);
    }
}

}  // namespace

TEST(ServerSchedule, BatchesOfACouplingStepMatchTheReference) {
    for (double load : {0.3, 0.7, 0.95}) {
        compareOnBatches(false, false, load);
        compareOnBatches(false, true, load);
    }
}

TEST(ServerSchedule, SpreadArrivalsMatchTheReference) {
    for (double load : {0.3, 0.7, 0.95}) {
        compareOnBatches(true, false, load);
        compareOnBatches(true, true, load);
    }
}

TEST(ServerSchedule, EveryChunkIsFoundOnceThereAreMany) {
    // With many chunks the search over them goes through an index: it must follow every change of the chunks
    ServerSchedule chunked;
    ReferenceSchedule reference;
    ServerSchedule::Fragments f1, f2;
    auto samePlan = [&](double ready, double service) {
        for (bool scattered : {true, false}) {  // both ways of searching
            ASSERT_EQ(chunked.plan(ready, service, f1, nullptr, scattered), reference.plan(ready, service, f2)) << "ready " << ready;
            ASSERT_EQ(f1, f2) << "ready " << ready;
        }
    };
    const int periods = 70 * static_cast<int>(ServerSchedule::kChunkMax);  // [k, k + 0.5) for every k
    for (int k = 0; k < periods; k++) {
        chunked.reserve(k, k + 0.5);
        reference.commit({{static_cast<double>(k), k + 0.5}});
        if (k % 97 == 0) {  // while the chunks are added
            for (double part : {0.0, 0.3, 0.6, 0.9}) samePlan(part * k + 0.25, 0.7);
        }
    }
    for (int k = 0; k < periods; k += 5) samePlan(k + 0.25, 1.2);

    chunked.forgetBefore(periods / 3.0);  // chunks removed at the front
    for (int k = periods / 3 + 1; k < periods; k += 5) samePlan(k + 0.25, 1.2);

    // Gaps filled in the middle: periods merge, chunks empty and disappear
    for (int k = periods / 3 + 1; k < periods - 1; k++) {
        if (k % 4 == 0) continue;
        samePlan(k + 0.25, 0.5);
        chunked.commit(f1);
        reference.commit(f2);
        if (k % 53 == 0) {
            for (double part : {0.4, 0.6, 0.8, 0.99}) samePlan(part * periods + 0.25, 0.7);
        }
    }
    for (int k = periods / 3 + 1; k < periods; k += 3) samePlan(k + 0.25, 1.2);

    // New periods in the middle: chunks split
    for (int k = periods / 3 + 4; k < periods - 1; k += 4) {
        for (double offset : {0.55, 0.65, 0.75, 0.85}) {
            chunked.reserve(k + offset, k + offset + 0.05);
            reference.commit({{k + offset, k + offset + 0.05}});
        }
        if (k % 51 == 0) {
            for (double part : {0.4, 0.6, 0.8, 0.99}) samePlan(part * periods + 0.25, 0.7);
        }
    }
    for (int k = periods / 3 + 1; k < periods; k += 3) samePlan(k + 0.25, 1.2);
}

TEST(ServerSchedule, ALargeScheduleSurvivesTheArchive) {
    ServerSchedule original;
    ReferenceSchedule reference;
    for (int k = 0; k < 70 * static_cast<int>(ServerSchedule::kChunkMax); k++) {
        original.reserve(k, k + 0.5);
        reference.commit({{static_cast<double>(k), k + 0.5}});
    }
    std::stringstream stream;
    {
        ser20::BinaryOutputArchive out(stream);
        out(original);
    }
    ServerSchedule restored;
    {
        ser20::BinaryInputArchive in(stream);
        in(restored);
    }
    ServerSchedule::Fragments f1, f2;
    EXPECT_EQ(restored.periods(), original.periods());
    for (int k = 0; k < 70 * static_cast<int>(ServerSchedule::kChunkMax); k += 5) {
        ASSERT_EQ(restored.plan(k + 0.25, 1.2, f1, nullptr, true), reference.plan(k + 0.25, 1.2, f2)) << k;
        ASSERT_EQ(f1, f2) << k;
    }
}

TEST(ServerSchedule, APositionFromAnEarlierPlanIsNotNeeded) {
    // commit() without a position, and with the position of a plan on the fast paths, reserve the same periods
    ServerSchedule a, b;
    ServerSchedule::Fragments f;
    ServerSchedule::Position where;
    for (double ready : {0.0, 0.5, 3.0, 1.2, 1.1, 2.0, 0.2}) {
        const double da = a.plan(ready, 0.4, f, &where);
        a.commit(f, &where);
        const double db = b.plan(ready, 0.4, f);
        b.commit(f);
        EXPECT_EQ(da, db) << ready;
        EXPECT_EQ(a.periods(), b.periods()) << ready;
        EXPECT_EQ(a.busyUntil(), b.busyUntil()) << ready;
    }
}

struct RankWorkload {
    const char* name;
    double rate;        // instants per second
    double disorder;    // instants are spread over [t, t + disorder) around the processing order
    double grid;        // instants rounded to this grid (many equal instants), 0 for none
    bool forget;        // forget what is behind the processing time, as the queue does
};

class RankedInstants : public ::testing::TestWithParam<RankWorkload> {};

TEST_P(RankedInstants, CountsMatchAPlainSortedVectorExactly) {
    const auto w = GetParam();
    RankedTimes ranked;
    std::vector<double> reference;  // every instant ever recorded, sorted
    auto countUpTo = [&reference](double t) {
        return static_cast<uint64_t>(std::upper_bound(reference.begin(), reference.end(), t) - reference.begin());
    };
    Rng rng(777);
    std::exponential_distribution<double> gap(w.rate);
    std::uniform_real_distribution<double> jitter(0.0, 1.0);
    double t = 0;
    const int n = 60000;
    for (int i = 0; i < n; i++) {
        t += gap(rng);
        double x = t + w.disorder * jitter(rng);
        if (w.grid > 0) x = t + std::ceil((x - t) / w.grid) * w.grid;  // at or after t, on a grid relative to t
        ranked.insert(x);
        reference.insert(std::upper_bound(reference.begin(), reference.end(), x), x);
        const double question = t + 1.2 * w.disorder * jitter(rng);  // anywhere a later message may arrive, and beyond
        ASSERT_EQ(ranked.countUpTo(question), countUpTo(question)) << w.name << " instant " << i;
        ASSERT_EQ(ranked.countUpTo(x), countUpTo(x)) << w.name << " instant " << i;  // ties are counted
        ASSERT_EQ(ranked.countUpTo(t), countUpTo(t)) << w.name << " instant " << i;
        if (w.forget) ranked.forgetUpTo(t);  // no later question is before t
        if (i == n / 2) ranked = loadFromString<RankedTimes>(saveToString(ranked));  // dump and restore, then carry on
    }
    const size_t still_needed = reference.size() - static_cast<size_t>(countUpTo(t));
    if (w.forget) {
        EXPECT_GE(ranked.size(), still_needed);
        EXPECT_LE(ranked.size(), still_needed + RankedTimes::kChunkMax);
    } else {
        EXPECT_EQ(ranked.size(), reference.size());
    }
}

TEST_P(RankedInstants, AnInstantGoesWhereItsCountFoundIt) {
    // The queue counts the arrivals up to an instant, then records that instant: the place is searched once
    const auto w = GetParam();
    RankedTimes ranked;
    std::vector<double> reference;
    auto countUpTo = [&reference](double t) {
        return static_cast<uint64_t>(std::upper_bound(reference.begin(), reference.end(), t) - reference.begin());
    };
    Rng rng(778);
    std::exponential_distribution<double> gap(w.rate);
    std::uniform_real_distribution<double> jitter(0.0, 1.0);
    RankedTimes::Place where;
    double t = 0;
    const int n = 60000;
    for (int i = 0; i < n; i++) {
        t += gap(rng);
        double x = t + w.disorder * jitter(rng);
        if (w.grid > 0) x = t + std::ceil((x - t) / w.grid) * w.grid;
        ASSERT_EQ(ranked.countUpTo(x, &where), countUpTo(x)) << w.name << " instant " << i;
        ranked.insert(x, &where);
        reference.insert(std::upper_bound(reference.begin(), reference.end(), x), x);
        ASSERT_EQ(ranked.countUpTo(x), countUpTo(x)) << w.name << " instant " << i;
        const double question = t + 1.2 * w.disorder * jitter(rng);
        ASSERT_EQ(ranked.countUpTo(question), countUpTo(question)) << w.name << " instant " << i;
        if (w.forget) ranked.forgetUpTo(t);
        if (i == n / 2) ranked = loadFromString<RankedTimes>(saveToString(ranked));
    }
    if (!w.forget) {
        EXPECT_EQ(ranked.size(), reference.size());
    }
}

INSTANTIATE_TEST_SUITE_P(Workloads, RankedInstants, ::testing::Values(
    RankWorkload{"in order", 1000.0, 0.0, 0.0, false},
    RankWorkload{"in order, forgetting", 1000.0, 0.0, 0.0, true},
    RankWorkload{"mild disorder", 1000.0, 0.02, 0.0, false},
    RankWorkload{"heavy disorder, many chunks", 20000.0, 1.0, 0.0, false},
    RankWorkload{"heavy disorder, forgetting", 20000.0, 1.0, 0.0, true},
    RankWorkload{"equal instants, forgetting", 20000.0, 0.5, 0.01, true},
    RankWorkload{"sparse, forgetting", 50.0, 0.5, 0.0, true}
));

TEST(RankedInstants, SmallAndLargeCollectionsFollowEachOther) {
    // Bursts of 3000 instants out of order (chunks), each forgotten entirely before a handful of instants (one vector),
    // then the next burst: the counts must stay those of a plain sorted vector through every change of representation
    RankedTimes ranked;
    std::vector<double> reference;
    auto countUpTo = [&reference](double t) {
        return static_cast<uint64_t>(std::upper_bound(reference.begin(), reference.end(), t) - reference.begin());
    };
    Rng rng(31);
    std::uniform_real_distribution<double> jitter(0.0, 1.0);
    for (int round = 0; round < 6; round++) {
        const double start = 10.0 * round;
        for (int i = 0; i < 3010; i++) {
            const double x = i < 3000 ? start + jitter(rng) : start + 5.0 + jitter(rng);  // a burst, then 10 instants later
            if (i == 3000) {
                ranked.forgetUpTo(start + 2.0);  // the whole burst
                ASSERT_EQ(ranked.size(), 0u);
            }
            ranked.insert(x);
            reference.insert(std::upper_bound(reference.begin(), reference.end(), x), x);
            const double question = (i < 3000 ? start : start + 5.0) + jitter(rng);
            ASSERT_EQ(ranked.countUpTo(question), countUpTo(question)) << "round " << round << " instant " << i;
        }
        EXPECT_EQ(ranked.size(), 10u);
        ranked = loadFromString<RankedTimes>(saveToString(ranked));
    }
    EXPECT_EQ(ranked.countUpTo(1e9), reference.size());
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Closed-form wait
// ---------------------------------------------------------------------------------------------------------------------

TEST(SteadyStateWait, OneServer) {
    auto mm1 = steady::waitOf(0.01, 1.0, 1, 70.0);
    ASSERT_TRUE(mm1);
    EXPECT_NEAR(mm1->probability, 0.7, 1e-12);
    EXPECT_NEAR(mm1->mean, 0.7 * 0.01 / 0.3, 1e-12);
    auto md1 = steady::waitOf(0.01, 0.0, 1, 70.0);
    ASSERT_TRUE(md1);
    EXPECT_NEAR(md1->probability, 0.7, 1e-12);
    EXPECT_NEAR(md1->mean, 0.7 * 0.01 / 0.6, 1e-12);
    EXPECT_FALSE(steady::waitOf(0.01, 1.0, 1, 100.0));  // utilisation 1: no steady state
    EXPECT_FALSE(steady::waitOf(0.01, 1.0, 1, 0.0));
}

TEST(SteadyStateWait, SeveralServersIsErlangC) {
    auto w = steady::waitOf(0.01, 1.0, 3, 210.0);
    ASSERT_TRUE(w);
    EXPECT_NEAR(w->probability, 0.492344, 1e-6);
    EXPECT_NEAR(w->mean, w->probability * 0.01 / (3 * 0.3), 1e-12);
    EXPECT_FALSE(steady::waitOf(0.01, 1.0, 3, 300.0));
}

// ---------------------------------------------------------------------------------------------------------------------
// Queueing theory
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueTheory, MM1MeanSojourn) {
    // lambda = 70/s, exponential service of mean 10 ms (mu = 100/s): T = 1 / (mu - lambda) = 33.3 ms
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    double t = meanSojourn(*q, poissonArrivals(70.0, 600000, 2));
    EXPECT_NEAR(t, 1.0 / 30.0, 0.04 / 30.0);
    EXPECT_NEAR(q->state(0.0)["utilisation"].get<double>(), 0.7, 0.01);
}

TEST(QueueTheory, MD1MeanSojournFromLinkRate) {
    // 100-byte messages on 80 kbit/s: deterministic service s = 10 ms; lambda = 70/s, rho = 0.7
    // Pollaczek-Khinchine: Wq = rho s / (2 (1 - rho)) = 11.67 ms, T = 21.67 ms
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 80000}, {"message_size_bytes", 100}});
    double t = meanSojourn(*q, poissonArrivals(70.0, 600000, 3));
    double expected = 0.01 + 0.7 * 0.01 / (2 * 0.3);
    EXPECT_NEAR(t, expected, 0.03 * expected);
}

TEST(QueueTheory, MMcErlangC) {
    // Two servers of mu = 100/s, lambda = 150/s (rho = 0.75)
    const double lambda = 150, mu = 100;
    const int c = 2;
    double a = lambda / mu, rho = a / c;
    double sum = 0, term = 1;
    for (int k = 0; k < c; k++) {
        if (k > 0) term *= a / k;
        sum += term;
    }
    double last = term * a / c / (1 - rho);  // a^c / (c! (1 - rho))
    double erlang_c = last / (sum + last);
    double expected = erlang_c / (c * mu - lambda) + 1 / mu;

    auto q = makeQueue(json{{"type", "queue"}, {"servers", 2}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    double t = meanSojourn(*q, poissonArrivals(lambda, 600000, 4));
    EXPECT_NEAR(t, expected, 0.04 * expected);
}

TEST(QueueTheory, MM1KBlockingProbability) {
    // K = 5 messages in the element, rho = 0.9: P_block = (1 - rho) rho^K / (1 - rho^(K+1))
    const double rho = 0.9;
    const int K = 5;
    double expected = (1 - rho) * std::pow(rho, K) / (1 - std::pow(rho, K + 1));
    auto q = makeQueue(json{{"type", "queue"}, {"max_queue_messages", K}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}});
    auto arrivals = poissonArrivals(90.0, 400000, 5);
    size_t lost = 0;
    for (double a : arrivals) {
        TestInfo info(a);
        lost += q->applyWithLoss(info);
    }
    double p = static_cast<double>(lost) / static_cast<double>(arrivals.size());
    EXPECT_NEAR(p, expected, 0.05 * expected);
    EXPECT_EQ(q->dropped(), lost);
    EXPECT_EQ(q->served() + q->dropped(), arrivals.size());
}

// ---------------------------------------------------------------------------------------------------------------------
// Composition along paths
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueComposition, TandemDelaysAdd) {
    // Jackson / Burke: two exponential servers in series fed by Poisson traffic behave as independent M/M/1 queues
    auto q1 = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"propagation_delay", 0.002}}, 10);
    auto q2 = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.008}}}, {"propagation_delay", 0.003}}, 11);
    const double lambda = 60;
    auto arrivals = poissonArrivals(lambda, 600000, 12);
    double sum = 0;
    size_t count = 0;
    for (size_t i = 0; i < arrivals.size(); i++) {
        TestInfo info(arrivals[i]);
        q1->applyWithLoss(info);
        q2->applyWithLoss(info);
        if (i >= 5000) {
            sum += info.time_received - arrivals[i];
            count++;
        }
    }
    double expected = 1 / (100 - lambda) + 0.002 + 1 / (125 - lambda) + 0.003;
    EXPECT_NEAR(sum / count, expected, 0.04 * expected);
}

TEST(QueueComposition, SharedElementSlowsEveryPathThroughIt) {
    // Two sources (e.g. two RTUs) merging on one element (e.g. the ARP to SCADA link), mu = 100/s
    const double l1 = 30, l2 = 40;
    auto a1 = poissonArrivals(l1, 300000, 20), a2 = poissonArrivals(l2, 400000, 21);
    double horizon = std::min(a1.back(), a2.back());
    struct Msg { double t; int source; };
    std::vector<Msg> merged;
    for (double t : a1) if (t < horizon) merged.push_back({t, 1});
    for (double t : a2) if (t < horizon) merged.push_back({t, 2});
    std::sort(merged.begin(), merged.end(), [](const Msg& x, const Msg& y) { return x.t < y.t; });

    auto shared = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}}, 22);
    double sum[3] = {0, 0, 0};
    size_t n[3] = {0, 0, 0};
    for (size_t i = 0; i < merged.size(); i++) {
        TestInfo info(merged[i].t);
        shared->applyWithLoss(info);
        if (i >= 5000) {
            sum[merged[i].source] += info.time_received - merged[i].t;
            n[merged[i].source]++;
        }
    }
    double expected = 1 / (100 - l1 - l2);  // both sources see the total load (PASTA)
    EXPECT_NEAR(sum[1] / n[1], expected, 0.05 * expected);
    EXPECT_NEAR(sum[2] / n[2], expected, 0.05 * expected);

    // The same source alone would see much less delay: the shared state couples the paths
    auto alone = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}}, 23);
    double t_alone = meanSojourn(*alone, a1);
    EXPECT_NEAR(t_alone, 1 / (100 - l1), 0.05 / (100 - l1));
    EXPECT_GT(sum[1] / n[1], 2.0 * t_alone);
}

struct DisorderCase {
    double extra_delay;     // upstream delay of the second source (seconds)
    double mean_tolerance;  // relative tolerance on the mean sojourn against the exact queue
};

class OutOfOrder : public ::testing::TestWithParam<DisorderCase> {};

TEST_P(OutOfOrder, ArrivalsStayCloseToTheExactQueue) {
    // Half of the messages come from a source with 'extra' more upstream delay, so at the shared element they arrive
    // later than the order in which the IFM processes them (emission order). Service 10 ms, load 0.7.
    const double lambda_total = 70, service = 0.01, extra = GetParam().extra_delay;
    auto emissions = poissonArrivals(lambda_total, 400000, 30);
    Rng pick(31);
    std::bernoulli_distribution second(0.5);
    struct Msg { double emitted; double arrival; };
    std::vector<Msg> messages;
    for (double e : emissions) messages.push_back({e, second(pick) ? e + extra : e});

    // Exact FIFO queue: served in arrival order (event-driven reference)
    std::vector<size_t> order(messages.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t i, size_t j) { return messages[i].arrival < messages[j].arrival; });
    std::vector<double> exact(messages.size());
    double free_at = 0;
    for (size_t i : order) {
        double start = std::max(messages[i].arrival, free_at);
        free_at = start + service;
        exact[i] = free_at - messages[i].arrival;
    }

    // Naive Lindley in processing (emission) order
    std::vector<double> naive(messages.size());
    free_at = 0;
    for (size_t i = 0; i < messages.size(); i++) {
        double start = std::max(messages[i].arrival, free_at);
        free_at = start + service;
        naive[i] = free_at - messages[i].arrival;
    }

    // Queue delay function, fed in processing order
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", service}}}});
    std::vector<double> model(messages.size());
    for (size_t i = 0; i < messages.size(); i++) {
        TestInfo info(messages[i].arrival, messages[i].emitted);
        q->applyWithLoss(info);
        model[i] = info.time_received - messages[i].arrival;
    }

    auto mean_abs_error = [&](const std::vector<double>& x) {
        double s = 0;
        for (size_t i = 0; i < x.size(); i++) s += std::abs(x[i] - exact[i]);
        return s / static_cast<double>(x.size());
    };
    double exact_mean = std::accumulate(exact.begin(), exact.end(), 0.0) / exact.size();
    double model_mean = std::accumulate(model.begin(), model.end(), 0.0) / model.size();
    double naive_mean = std::accumulate(naive.begin(), naive.end(), 0.0) / naive.size();

    // The mean stays within a few percent of the exact queue (committed reservations keep priority, which biases the
    // mean upwards by about 4 to 6 %), at least 5 times closer than processing-order FIFO; per message the service
    // order differs from the exact queue, the error is still well below the naive one.
    EXPECT_NEAR(model_mean, exact_mean, GetParam().mean_tolerance * exact_mean);
    EXPECT_GT(std::abs(naive_mean - exact_mean), 5.0 * std::abs(model_mean - exact_mean));
    EXPECT_LT(mean_abs_error(model), 0.6 * mean_abs_error(naive));
    RecordProperty("exact_mean_ms", std::to_string(exact_mean * 1e3));
    RecordProperty("model_mean_ms", std::to_string(model_mean * 1e3));
    RecordProperty("naive_mean_ms", std::to_string(naive_mean * 1e3));
    RecordProperty("model_mae_ms", std::to_string(mean_abs_error(model) * 1e3));
    RecordProperty("naive_mae_ms", std::to_string(mean_abs_error(naive) * 1e3));
}

// Measured on 400 000 messages, exact / model / processing-order FIFO mean sojourn:
//   30 ms of disorder (3 service times):    21.6 / 22.4 / 31.3 ms, per-message mean absolute error 6.8 vs 13.7 ms
//   200 ms of disorder (20 service times):  21.6 / 22.9 / 115.2 ms, per-message mean absolute error 10.2 vs 99.2 ms
INSTANTIATE_TEST_SUITE_P(Disorder, OutOfOrder, ::testing::Values(DisorderCase{0.03, 0.08}, DisorderCase{0.2, 0.08}));

TEST(QueueComposition, BurstIsSerialisedAtTheLinkRate) {
    // 35 measurements emitted at one instant on 64 kbit/s with 60-byte messages: 7.5 ms each, last one after 262.5 ms
    // (network calculus: a burst b on a rate-latency server R, T has delay at most b / R + T, reached here)
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"propagation_delay", 0.01}});
    double last = 0;
    for (int i = 0; i < 35; i++) {
        TestInfo info(100.0);
        q->applyWithLoss(info);
        EXPECT_NEAR(info.time_received - 100.0, (i + 1) * 0.0075 + 0.01, 1e-12);
        last = info.time_received;
    }
    EXPECT_NEAR(last - 100.0, 35 * 60 * 8 / 64000.0 + 0.01, 1e-12);
}

// ---------------------------------------------------------------------------------------------------------------------
// Fluid background load (flood, DoS)
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueFlood, BacklogGrowsDuringOverloadAndDrains) {
    // Flood at 120 % of capacity on [10, 20): backlog grows by 0.2 s per s, then drains at 1 s per s
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}},
                            {"background_load", {{"type", "hold"}, {"times", {10, 20}}, {"values", {0.0, 1.2, 0.0}}}}});
    auto delay_at = [&](double t) {
        TestInfo info(t);
        EXPECT_FALSE(q->applyWithLoss(info));
        return info.time_received - t;
    };
    EXPECT_NEAR(delay_at(5.0), 0.001, 1e-9);
    EXPECT_NEAR(delay_at(15.0), 1.0 + 0.001, 1e-9);
    EXPECT_NEAR(delay_at(20.0), 2.0 + 0.001, 1e-9);
    // FIFO: the message of t = 21 also waits for the one of t = 20, still queued behind the flood until 22
    EXPECT_NEAR(delay_at(21.0), 1.0 + 0.001 + 0.001, 1e-9);
    EXPECT_NEAR(delay_at(23.0), 0.001, 1e-9);
    EXPECT_NEAR(q->state(0.0)["background_backlog_seconds"].get<double>(), 0.0, 1e-12);

    // Below capacity a fluid creates no backlog (documented limit)
    auto calm = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}, {"background_load", 0.5}});
    TestInfo info(30.0);
    calm->applyWithLoss(info);
    EXPECT_NEAR(info.time_received - 30.0, 0.001, 1e-12);
}

TEST(QueueFlood, FullBufferLosesMessages) {
    // Buffer of 1.5 s of work: the flood fills it at t = 17.5; messages are lost until it drains below its capacity
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}, {"max_backlog_seconds", 1.5},
                            {"background_load", {{"type", "hold"}, {"times", {10, 20}}, {"values", {0.0, 1.2, 0.0}}}}});
    auto lost_at = [&](double t, double* delay = nullptr) {
        TestInfo info(t);
        bool lost = q->applyWithLoss(info);
        if (delay) *delay = info.time_received - t;
        return lost;
    };
    double d = 0;
    EXPECT_FALSE(lost_at(16.0, &d));
    EXPECT_NEAR(d, 1.2 + 0.001, 1e-9);
    EXPECT_TRUE(lost_at(18.0));   // backlog capped at 1.5: no room for the message
    EXPECT_TRUE(lost_at(19.9));
    EXPECT_FALSE(lost_at(20.5, &d));  // drained to 1.0
    EXPECT_NEAR(d, 1.0 + 0.001, 1e-9);
    EXPECT_EQ(q->dropped(), 2u);
}

TEST(QueueFlood, RelativeTimesShiftTheFloodToActivation) {
    // A trainer's live command at t = 300: flood at 150 % for 4 s starting 1 s after activation
    json config = {{"type", "queue"}, {"relative_times", true}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}},
                   {"background_load", {{"type", "hold"}, {"times", {1, 5}}, {"values", {0.0, 1.5, 0.0}}}}};
    auto q = makeQueue(config, 1, 300.0);
    TestInfo before(300.9), after(305.0);
    q->applyWithLoss(before);
    q->applyWithLoss(after);
    EXPECT_NEAR(before.time_received - 300.9, 0.001, 1e-9);
    EXPECT_NEAR(after.time_received - 305.0, 2.0 + 0.001, 1e-9);  // 4 s at +0.5 s per s
}

// ---------------------------------------------------------------------------------------------------------------------
// Configuration, reproducibility, serialisation
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueConfig, RejectsInvalidConfigurations) {
    EXPECT_THROW(makeQueue(json{{"type", "queue"}}), std::invalid_argument);  // no service
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"service_time", 0.01}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 0}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"servers", 0}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"servers", 2}, {"background_load", 1.2}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"max_backlog_seconds", 0}}), std::invalid_argument);
}

TEST(QueueFlood, TheBacklogIsInSecondsOfWorkWhateverTheCapacity) {
    // The flood is a fraction of the capacity the element has, and a second of its backlog is served in one second:
    // a link at half its rate shows the same backlog, and only the service of its own messages is longer
    const json flood = {{"type", "hold"}, {"times", {10.0, 30.0}}, {"values", {0.0, 1.5, 0.0}}};
    const json full = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 2.0}, {"background_load", flood}};
    json half = full;
    half["link_rate_bps"] = 24000;
    json falling = full;  // the rate falls to a half when the flood ends, with 2 s of backlog in the buffer
    falling["link_rate_bps"] = {{"type", "step"}, {"time", 30.0}, {"before", 48000}, {"after", 24000}};
    auto a = makeQueue(full), b = makeQueue(half), c = makeQueue(falling);
    auto delayOf = [](QueueDelay& q, double t) {
        TestInfo info(t);
        return q.applyWithLoss(info) ? -1.0 : info.time_received - t;
    };
    for (double t : {5.0, 12.0, 13.5, 25.0, 31.0, 33.0}) {  // one message at a time: it waits for the flood alone
        if (t == 25.0) {  // the buffer is full, at any capacity
            for (auto* q : {a.get(), b.get(), c.get()}) EXPECT_EQ(delayOf(*q, t), -1.0);
            continue;
        }
        const double backlog = t < 10 ? 0.0 : t < 30 ? std::min(2.0, 0.5 * (t - 10)) : std::max(0.0, 2.0 - (t - 30));
        EXPECT_NEAR(delayOf(*a, t), backlog + 0.01, 1e-9) << t;
        EXPECT_NEAR(delayOf(*b, t), backlog + 0.02, 1e-9) << t;
        EXPECT_NEAR(delayOf(*c, t), backlog + (t < 30 ? 0.01 : 0.02), 1e-9) << t;
    }
}

TEST(QueueConfig, SameSeedSameTrajectoryAndDumpRestoreContinues) {
    json config = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 20},
                   {"background_load", {{"type", "hold"}, {"times", {100, 110}}, {"values", {0.0, 1.3, 0.0}}}}};
    auto a = makeQueue(config, 77), b = makeQueue(config, 77);
    auto arrivals = poissonArrivals(80.0, 40000, 78);
    for (size_t i = 0; i < 20000; i++) {
        TestInfo x(arrivals[i]), y(arrivals[i]);
        ASSERT_EQ(a->applyWithLoss(x), b->applyWithLoss(y));
        ASSERT_DOUBLE_EQ(x.time_received, y.time_received);
    }
    std::shared_ptr<DelayFunction> base = a;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (size_t i = 20000; i < arrivals.size(); i++) {
        TestInfo x(arrivals[i]), y(arrivals[i]);
        ASSERT_EQ(a->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_DOUBLE_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_EQ(a->state(0.0), restored->state(0.0));
}

// ---------------------------------------------------------------------------------------------------------------------
// Message sizes per class
// ---------------------------------------------------------------------------------------------------------------------

namespace {

struct TypedInfo : public InformationReceived {
    TypedInfo(double t, std::optional<tase2::SignalisationType> type, bool control)
        : InformationReceived("ID", Value(1.0), t, "SCADA", {}, "topic",
                              type ? std::optional<tase2::Tase2Extension>(tase2::Tase2Extension("id", *type, tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false)) : std::nullopt,
                              t),
          control_(control) {}
    operator std::string() const override { return "TypedInfo"; }
    int constexpr getType() const override {
        return static_cast<int>(control_ ? SerializableInfo::ControlReceived : SerializableInfo::MeasurementReceived);
    }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
    bool control_;
};

/** Service time of one message of the given class on an idle queue. */
double serviceOf(const json& config, std::optional<tase2::SignalisationType> type, bool control) {
    auto q = makeQueue(config);
    TypedInfo info(1.0, type, control);
    EXPECT_FALSE(q->applyWithLoss(info));
    return info.time_received - 1.0;
}

}  // namespace

TEST(QueueSizes, SizeFollowsSignalisationTypeThenKindThenDefault) {
    using T = tase2::SignalisationType;
    json config = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60},
                   {"message_sizes_bytes", {{"TM", 28}, {"TS", 20}, {"control", 40}}}};
    const double per_byte = 8.0 / 64000;
    EXPECT_NEAR(serviceOf(config, T::TM, false), 28 * per_byte, 1e-12);
    EXPECT_NEAR(serviceOf(config, T::TS, false), 20 * per_byte, 1e-12);
    EXPECT_NEAR(serviceOf(config, T::CG, false), 60 * per_byte, 1e-12);          // type not listed, kind not listed: default
    EXPECT_NEAR(serviceOf(config, std::nullopt, false), 60 * per_byte, 1e-12);   // no signalisation type: default
    EXPECT_NEAR(serviceOf(config, std::nullopt, true), 40 * per_byte, 1e-12);    // a control
    EXPECT_NEAR(serviceOf(config, T::TC, true), 40 * per_byte, 1e-12);           // type not listed: its kind
    EXPECT_NEAR(serviceOf(config, T::TS, true), 20 * per_byte, 1e-12);           // a listed type wins over the kind

    // A mixed burst is serialised with each message's own size: 28 + 20 + 40 + 60 bytes
    auto q = makeQueue(config);
    TypedInfo a(2.0, T::TM, false), b(2.0, T::TS, false), c(2.0, std::nullopt, true), d(2.0, std::nullopt, false);
    q->applyWithLoss(a); q->applyWithLoss(b); q->applyWithLoss(c); q->applyWithLoss(d);
    EXPECT_NEAR(a.time_received, 2.0 + 28 * per_byte, 1e-12);
    EXPECT_NEAR(d.time_received, 2.0 + 148 * per_byte, 1e-12);

    // With a link rate that varies in time the size table is used the same way
    json varying = config;
    varying["link_rate_bps"] = {{"type", "step"}, {"time", 100}, {"before", 64000}, {"after", 32000}};
    EXPECT_NEAR(serviceOf(varying, T::TM, false), 28 * per_byte, 1e-12);
}

TEST(QueueSizes, EqualSizesGiveExactlyTheResultsOfASingleSize) {
    using T = tase2::SignalisationType;
    json plain = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.05}};
    json sized = plain;
    sized["message_sizes_bytes"] = {{"TM", 60}, {"control", 60}};
    auto a = makeQueue(plain), b = makeQueue(sized);
    auto arrivals = poissonArrivals(120.0, 50000, 91);
    for (size_t i = 0; i < arrivals.size(); i++) {
        TypedInfo x(arrivals[i], i % 3 ? std::optional<T>(T::TM) : std::nullopt, i % 7 == 0);
        TypedInfo y(arrivals[i], i % 3 ? std::optional<T>(T::TM) : std::nullopt, i % 7 == 0);
        ASSERT_EQ(a->applyWithLoss(x), b->applyWithLoss(y));
        ASSERT_EQ(x.time_received, y.time_received);
    }
    EXPECT_GT(a->dropped(), 0u);
}

TEST(QueueSizes, BufferInBytes) {
    // 600 bytes of buffer on 64 kbit/s is 75 ms of work: ten 60-byte messages of a burst fit, the rest is lost
    json bytes = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"max_queue_bytes", 600}};
    auto q = makeQueue(bytes);
    int served = 0;
    for (int i = 0; i < 15; i++) {
        TestInfo info(3.0);
        served += !q->applyWithLoss(info);
    }
    EXPECT_EQ(served, 10);
    // The smaller of the two buffers applies
    json both = bytes;
    both["max_backlog_seconds"] = 0.03;
    auto q2 = makeQueue(both);
    served = 0;
    for (int i = 0; i < 15; i++) {
        TestInfo info(3.0);
        served += !q2->applyWithLoss(info);
    }
    EXPECT_EQ(served, 4);
}

TEST(QueueSizes, RejectsInvalidSizes) {
    json base = {{"type", "queue"}, {"link_rate_bps", 64000}};
    json unknown = base; unknown["message_sizes_bytes"] = {{"TX", 10}};
    json negative = base; negative["message_sizes_bytes"] = {{"TM", -1}};
    json not_object = base; not_object["message_sizes_bytes"] = 12;
    EXPECT_THROW(makeQueue(unknown), std::invalid_argument);
    EXPECT_THROW(makeQueue(negative), std::invalid_argument);
    EXPECT_THROW(makeQueue(not_object), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"service_time", 0.01}, {"message_sizes_bytes", {{"TM", 28}}}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"service_time", 0.01}, {"max_queue_bytes", 100}}), std::invalid_argument);
    json varying = base;
    varying["link_rate_bps"] = {{"type", "step"}, {"time", 10}, {"before", 64000}, {"after", 32000}};
    varying["max_queue_bytes"] = 600;
    EXPECT_THROW(makeQueue(varying), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------------------------------
// Live changes: a queue reconfigured in place keeps its state
// ---------------------------------------------------------------------------------------------------------------------

namespace {

double delayAt(QueueDelay& q, double t, bool* lost = nullptr) {
    TestInfo info(t);
    bool l = q.applyWithLoss(info);
    if (lost) *lost = l;
    return info.time_received - t;
}

const json kLink = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"propagation_delay", 0.02}};  // 10 ms per message

}  // namespace

TEST(QueueLive, TrainerStartsAFloodWithoutRestatingTheLink) {
    auto q = makeQueue(kLink);
    EXPECT_NEAR(delayAt(*q, 5.0), 0.03, 1e-12);

    // At t = 10: "flood at 150 % for 10 s from now", only the background load is given
    json command = {{"type", "queue"}, {"update", true}, {"relative_times", true},
                    {"background_load", {{"type", "hold"}, {"times", {0, 10}}, {"values", {0.0, 1.5, 0.0}}}}};
    ASSERT_TRUE(q->reconfigure(command, kLink, 10.0, true));
    // The description in effect: the link as it was, plus the flood with absolute times
    EXPECT_EQ(command["link_rate_bps"], 64000);
    EXPECT_EQ(command["propagation_delay"], 0.02);
    EXPECT_EQ(command["background_load"]["times"], json({10.0, 20.0}));
    EXPECT_FALSE(command.contains("update"));
    EXPECT_FALSE(command.contains("relative_times"));

    EXPECT_NEAR(delayAt(*q, 10.0), 0.03, 1e-9);
    EXPECT_NEAR(delayAt(*q, 14.0), 2.0 + 0.03, 1e-9);        // backlog grows by 0.5 s per second
    EXPECT_NEAR(delayAt(*q, 20.0), 5.0 + 0.03, 1e-9);
    EXPECT_NEAR(delayAt(*q, 23.0), 2.0 + 0.03 + 0.01, 1e-9);  // drains at 1 s per second (behind the message of t = 20)
    EXPECT_NEAR(delayAt(*q, 26.0), 0.03, 1e-9);
    EXPECT_EQ(q->state(0.0)["live_changes"], 1);
}

TEST(QueueLive, StoppingAFloodKeepsTheBacklogWhichThenDrains) {
    json flooded = kLink;
    flooded["background_load"] = 1.5;  // flood from t = 0, no end
    auto q = makeQueue(flooded);
    EXPECT_NEAR(delayAt(*q, 6.0), 3.0 + 0.03, 1e-9);

    json stop = {{"type", "queue"}, {"update", true}, {"background_load", nullptr}};  // null removes the parameter
    ASSERT_TRUE(q->reconfigure(stop, flooded, 8.0, true));                           // backlog is 4 s at t = 8
    EXPECT_FALSE(stop.contains("background_load"));
    EXPECT_NEAR(delayAt(*q, 8.0), 4.0 + 0.03, 1e-9);
    EXPECT_NEAR(delayAt(*q, 10.0), 2.0 + 0.03 + 0.01, 1e-9);
    EXPECT_NEAR(delayAt(*q, 13.0), 0.03, 1e-9);

    // "reset": true is not handled in place: the caller replaces the function by an empty queue
    json reset = flooded;
    reset["reset"] = true;
    EXPECT_FALSE(q->reconfigure(reset, stop, 14.0, true));
}

TEST(QueueLive, ScheduledMessagesAndCountersSurviveAChangeOfParameters) {
    auto q = makeQueue(kLink);
    for (int i = 0; i < 20; i++) delayAt(*q, 5.0);  // a burst: the server is busy until 5.2
    ASSERT_EQ(q->served(), 20u);

    // Full new description (no "update"): the link is upgraded to 128 kbit/s at t = 5
    json faster = {{"type", "queue"}, {"link_rate_bps", 128000}, {"message_size_bytes", 80}};
    ASSERT_TRUE(q->reconfigure(faster, kLink, 5.0, true));
    EXPECT_NEAR(delayAt(*q, 5.0), 0.2 + 0.005, 1e-12);  // behind the burst already scheduled, served at the new rate, no propagation any more
    EXPECT_EQ(q->served(), 21u);

    // A full description must be complete
    json incomplete = {{"type", "queue"}, {"propagation_delay", 0.1}};
    EXPECT_THROW(q->reconfigure(incomplete, faster, 6.0, true), std::invalid_argument);
    json invalid = {{"type", "queue"}, {"update", true}, {"link_rate_bps", -5}};
    EXPECT_THROW(q->reconfigure(invalid, faster, 6.0, true), std::invalid_argument);
    EXPECT_NEAR(delayAt(*q, 7.0), 0.005, 1e-12);  // a refused change leaves the queue as it was

    // Another type of function is not handled in place
    json fixed = {{"type", "fixed"}, {"delay", 0.1}};
    EXPECT_FALSE(q->reconfigure(fixed, faster, 8.0, true));
}

TEST(QueueLive, ReducingServersNeverDiscardsScheduledMessages) {
    json two_servers = {{"type", "queue"}, {"link_rate_bps", 800}, {"message_size_bytes", 100}, {"servers", 2}};
    auto q = makeQueue(two_servers);
    EXPECT_NEAR(delayAt(*q, 5.0), 1.0, 1e-12);
    EXPECT_NEAR(delayAt(*q, 5.0), 1.0, 1e-12);  // both servers are busy until t = 6

    json one_server = {{"type", "queue"}, {"link_rate_bps", 800}, {"message_size_bytes", 100}, {"servers", 1}};
    EXPECT_THROW(q->reconfigure(one_server, two_servers, 5.5, true), std::invalid_argument);
    EXPECT_NEAR(delayAt(*q, 5.5), 1.5, 1e-12);  // rejected change kept both reservations

    ASSERT_TRUE(q->reconfigure(one_server, two_servers, 7.0, true));
    EXPECT_NEAR(delayAt(*q, 7.0), 1.0, 1e-12);
}

TEST(QueueLive, ValidationOnlyChangesNothing) {
    auto a = makeQueue(kLink, 5), b = makeQueue(kLink, 5);
    json command = {{"type", "queue"}, {"update", true}, {"background_load", 1.5}};
    json checked = command;
    EXPECT_TRUE(a->reconfigure(checked, kLink, 2.0, /*apply=*/false));
    EXPECT_EQ(checked, command);
    for (int i = 0; i < 2000; i++) ASSERT_EQ(delayAt(*a, 2.0 + i * 0.007), delayAt(*b, 2.0 + i * 0.007));
    EXPECT_EQ(a->state(0.0), b->state(0.0));
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 64000}, {"history_window", 0}}), std::invalid_argument);
}

TEST(QueueLive, UpdateNeedsAnExistingQueueAndRelativeTimesOfTheOldDescriptionStayPut) {
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"update", true}, {"background_load", 1.5}}), std::invalid_argument);

    // A queue created at t = 100 with a relative flood [5, 15) -> absolute [105, 115); an unrelated update at t = 108
    // must not move that flood
    json relative = kLink;
    relative["relative_times"] = true;
    relative["background_load"] = {{"type", "hold"}, {"times", {5, 15}}, {"values", {0.0, 1.5, 0.0}}};
    auto q = makeQueue(relative, 1, 100.0);
    json update = {{"type", "queue"}, {"update", true}, {"propagation_delay", 0.0}};
    ASSERT_TRUE(q->reconfigure(update, relative, 108.0, true));  // backlog 1.5 s at t = 108
    EXPECT_EQ(update["background_load"]["times"], json({105.0, 115.0}));
    EXPECT_NEAR(delayAt(*q, 115.0), 5.0 + 0.01, 1e-9);
}

TEST(QueueLive, DumpAndRestoreAfterALiveChangeContinuesIdentically) {
    json config = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 30}};
    auto q = makeQueue(config, 77);
    auto arrivals = poissonArrivals(80.0, 30000, 78);
    for (size_t i = 0; i < 10000; i++) delayAt(*q, arrivals[i]);
    json command = {{"type", "queue"}, {"update", true}, {"relative_times", true},
                    {"background_load", {{"type", "hold"}, {"times", {0, 20}}, {"values", {0.0, 1.2, 0.0}}}}, {"max_backlog_seconds", 2.0}};
    ASSERT_TRUE(q->reconfigure(command, config, arrivals[10000], true));
    for (size_t i = 10000; i < 12000; i++) delayAt(*q, arrivals[i]);

    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (size_t i = 12000; i < arrivals.size(); i++) {
        TestInfo x(arrivals[i]), y(arrivals[i]);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_EQ(q->state(0.0), restored->state(0.0));
    EXPECT_GT(q->dropped(), 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Buffer counted in messages on a shared element
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueBuffer, MessageCountIsExactWhateverTheProcessingOrder) {
    // 40 sources reach one element with a 300-message buffer. Each coupling step, one source after the other pushes
    // its whole batch (as the IFM does), so the element sees arrivals far out of order. The reference keeps every
    // accepted message and counts those in the element at the arrival (arrived, not yet departed): a message must be
    // lost exactly when that count has reached the buffer, although the queue forgets its history every step. The
    // element is slightly overloaded, so that messages are still in it when the history before a step is forgotten.
    const int K = 300, sources = 40, batch = 25, steps = 20;
    auto q = makeQueue(json{{"type", "queue"}, {"max_queue_messages", K}, {"service_time", {{"type", "exponential"}, {"mean", 0.00105}}}}, 11);
    std::vector<std::pair<double, double>> accepted;  // (arrival, departure)
    Rng rng(12);
    std::uniform_real_distribution<double> offset(0.0, 0.9), spacing(0.0005, 0.003);
    uint64_t lost_count = 0, carried_over = 0;
    for (int step = 0; step < steps; step++) {
        for (const auto& [a, d] : accepted) carried_over += (a < step && step < d);  // in the element across the step
        for (int source = 0; source < sources; source++) {
            const double first = step + offset(rng), gap = spacing(rng);
            for (int i = 0; i < batch; i++) {
                const double arrival = first + gap * i;
                size_t in_element = 0;
                for (const auto& [a, d] : accepted) in_element += (a <= arrival && arrival < d);
                TestInfo info(arrival, static_cast<double>(step));
                const bool lost = q->applyWithLoss(info);
                ASSERT_EQ(lost, in_element >= static_cast<size_t>(K)) << "step " << step << " source " << source << " message " << i;
                if (lost) lost_count++;
                else accepted.emplace_back(arrival, info.time_received);
            }
        }
    }
    EXPECT_GT(lost_count, 500u);         // the buffer is reached...
    EXPECT_GT(accepted.size(), 15000u);  // ...and most messages still pass
    EXPECT_GT(carried_over, 1000u);      // messages cross the instants at which history is forgotten
    EXPECT_EQ(q->dropped(), lost_count);
    EXPECT_LT(q->historySize(), 6000u);  // about one step of arrivals and departures, not the 20 steps
}

// ---------------------------------------------------------------------------------------------------------------------
// History kept in memory
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueueHistory, ForgettingHistoryNeverChangesAResult) {
    // The same flooded queue fed twice: once with send times that let it prune every step, once with send times that
    // carry no information (history kept for the whole run). Every delivery time must be equal bit for bit.
    json config = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 2.0}, {"max_queue_messages", 400},
                   {"history_window", 1e9}, {"background_load", {{"type", "linear"}, {"times", {40, 50, 60, 60.001}}, {"values", {0.0, 1.5, 1.5, 0.0}}}}};
    auto pruning = makeQueue(config, 3), keeping = makeQueue(config, 3);
    for (int step = 0; step < 100; step++) {
        for (int i = 0; i < 54; i++) {
            const double arrival = step + 0.0175 + 0.001875 * i;
            TestInfo x(arrival, static_cast<double>(step)), y(arrival, -1.0);
            ASSERT_EQ(pruning->applyWithLoss(x), keeping->applyWithLoss(y)) << step;
            ASSERT_EQ(x.time_received, y.time_received) << step;
        }
    }
    EXPECT_GT(pruning->dropped(), 0u);
    EXPECT_LT(pruning->historySize(), keeping->historySize() / 10);
}

TEST(QueueHistory, OnlyWhatAFutureMessageCanSeeIsKept) {
    // 100 s of traffic at 1000 messages/s with a message buffer: the history stays at about one second of messages,
    // because nothing can arrive before the latest send time
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 1e6}, {"message_size_bytes", 60}, {"max_queue_messages", 500}});
    size_t largest = 0;
    for (int step = 0; step < 100; step++) {
        for (int i = 0; i < 1000; i++) {
            TestInfo info(static_cast<double>(step) + 0.0005 * (i % 7), static_cast<double>(step));  // sent at the coupling step
            q->applyWithLoss(info);
        }
        largest = std::max(largest, q->historySize());
    }
    EXPECT_LE(largest, 2500u);
    EXPECT_EQ(q->served() + q->dropped(), 100000u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Steady state: a queue with a declared load draws its delay from the closed form
// ---------------------------------------------------------------------------------------------------------------------

namespace {

struct BatchStats {
    size_t sent = 0, lost = 0;
    double sum = 0, largest = 0;
    std::vector<double> delays;  // of the delivered messages, in processing order
    double mean() const { return sum / static_cast<double>(sent - lost); }
};

/** 'per_step' messages at each integer instant of [from, to), as the orchestrator emits a coupling step. */
BatchStats feedBatches(DelayFunction& q, int per_step, int from, int to) {
    BatchStats stats;
    for (int t = from; t < to; t++) {
        for (int i = 0; i < per_step; i++) {
            TestInfo info(static_cast<double>(t));
            stats.sent++;
            if (q.applyWithLoss(info)) {
                stats.lost++;
                continue;
            }
            const double delay = info.time_received - t;
            stats.sum += delay;
            stats.largest = std::max(stats.largest, delay);
            stats.delays.push_back(delay);
        }
    }
    return stats;
}

// 60-byte messages on 48 kbit/s: 10 ms each; 70 per second is a utilisation of 0.7
const json kSteadyLink = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"offered_messages_per_second", 70}};
const json kSteadyExponential = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"offered_messages_per_second", 70}};
const double kLinkSojourn = 0.01 + 0.7 * 0.01 / 0.6;  // Pollaczek-Khinchine, constant service

}  // namespace

TEST(SteadyStateQueue, LinkRateWaitsWithTheUtilisation) {
    auto q = makeQueue(kSteadyLink);
    auto stats = feedBatches(*q, 70, 0, 2858);  // 200 000 messages, each second's batch at one instant
    EXPECT_EQ(stats.lost, 0u);
    const auto unhindered = std::count_if(stats.delays.begin(), stats.delays.end(), [](double d) { return std::abs(d - 0.01) < 1e-9; });
    EXPECT_NEAR(static_cast<double>(unhindered) / static_cast<double>(stats.sent), 0.30, 0.01);
    EXPECT_NEAR(stats.mean(), kLinkSojourn, 0.02 * kLinkSojourn);
    EXPECT_EQ(q->state(100.0).at("mode"), "steady_state");
}

TEST(SteadyStateQueue, ExponentialServiceIsTheMM1Sojourn) {
    auto q = makeQueue(kSteadyExponential);
    auto stats = feedBatches(*q, 70, 0, 2858);
    EXPECT_NEAR(stats.mean(), 0.01 / 0.3, 0.02 * 0.01 / 0.3);
}

TEST(SteadyStateQueue, MM1SojournIsExponential) {
    // The time in an M/M/1 queue is exponential of mean 1 / (mu - lambda): checked at three points of its distribution
    auto q = makeQueue(kSteadyExponential, 17);
    auto stats = feedBatches(*q, 70, 0, 2858);
    const double mean = 0.01 / 0.3;
    for (double multiple : {0.5, 1.0, 3.0}) {
        const auto longer = std::count_if(stats.delays.begin(), stats.delays.end(), [&](double d) { return d > multiple * mean; });
        EXPECT_NEAR(static_cast<double>(longer) / static_cast<double>(stats.sent), std::exp(-multiple), 0.005) << multiple;
    }
    EXPECT_NEAR(q->state(2858.0).at("utilisation").get<double>(), 0.7, 0.01);
}

TEST(SteadyStateQueue, SeveralServers) {
    json config = kSteadyExponential;
    config["servers"] = 3;
    config["offered_messages_per_second"] = 210;
    auto q = makeQueue(config);
    auto stats = feedBatches(*q, 210, 0, 1000);
    const double expected = 0.01 + steady::waitOf(0.01, 1.0, 3, 210.0)->mean;
    EXPECT_NEAR(stats.mean(), expected, 0.02 * expected);
}

TEST(SteadyStateQueue, NeverLosesOnTheBuffer) {
    json config = kSteadyLink;
    config["max_backlog_seconds"] = 0.02;  // far below the batch of one step
    auto q = makeQueue(config);
    EXPECT_EQ(feedBatches(*q, 70, 0, 200).lost, 0u);
}

TEST(SteadyStateQueue, PropagationIsAdded) {
    json with = kSteadyLink;
    with["propagation_delay"] = 0.005;
    auto a = makeQueue(kSteadyLink, 5), b = makeQueue(with, 5);
    auto plain = feedBatches(*a, 70, 0, 50), delayed = feedBatches(*b, 70, 0, 50);
    ASSERT_EQ(plain.delays.size(), delayed.delays.size());
    for (size_t i = 0; i < plain.delays.size(); i++) ASSERT_NEAR(delayed.delays[i], plain.delays[i] + 0.005, 1e-12) << i;
}

TEST(SteadyStateQueue, NoClosedFormStaysSimulated) {
    json plain = {{"type", "queue"}, {"service_time", {{"type", "gamma"}, {"mean", 0.01}, {"stddev", 0.005}}}};
    json declared = plain;
    declared["offered_messages_per_second"] = 70;
    auto a = makeQueue(plain, 9), b = makeQueue(declared, 9);
    EXPECT_EQ(b->state(0.0).at("mode"), "simulated");
    auto x = feedBatches(*a, 70, 0, 100), y = feedBatches(*b, 70, 0, 100);
    ASSERT_EQ(x.delays.size(), y.delays.size());
    for (size_t i = 0; i < x.delays.size(); i++) ASSERT_DOUBLE_EQ(x.delays[i], y.delays[i]) << i;
    // an overloaded element has no steady state either
    json overloaded = kSteadyLink;
    overloaded["offered_messages_per_second"] = 100;
    EXPECT_EQ(makeQueue(overloaded)->state(0.0).at("mode"), "simulated");
    // nor a link with sizes per class of message, whose mix the queue does not know
    json classes = kSteadyLink;
    classes["message_sizes_bytes"] = {{"TS", 30}};
    EXPECT_EQ(makeQueue(classes)->state(0.0).at("mode"), "simulated");
}

TEST(SteadyStateQueue, TheQueueAndTheClosedFormAgreeOnWhichDescriptionsHaveOne) {
    // steady::waitOfQueue is what the network generator asks before it writes the load of an element
    const json exponential = {{"type", "exponential"}, {"mean", 0.01}};
    auto service = [&](json law, json more = json::object()) {
        json d = {{"type", "queue"}, {"service_time", std::move(law)}};
        d.update(more);
        return d;
    };
    auto link = [](json more = json::object()) {
        json d = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
        d.update(more);
        return d;
    };
    const json ramp = {{"type", "ramp"}, {"start", 10}, {"end", 20}, {"from", 0.0}, {"to", 0.001}};
    const json hold = {{"type", "hold"}, {"times", {10.0, 30.0}}, {"values", {1.0, 0.5, 1.0}}};
    const std::vector<std::pair<json, bool>> cases = {
        {service(exponential), true},
        {service(exponential, {{"servers", 3}}), true},
        {service({{"type", "exponential"}, {"mean", {{"type", "constant"}, {"value", 0.01}}}}), true},
        {service({{"type", "exponential"}, {"mean", 0.01}, {"shift", 0.0}}), true},
        {service({{"type", "exponential"}, {"mean", 0.01}, {"shift", {{"type", "constant"}, {"value", 0.0}}}}), true},
        {service({{"type", "exponential"}, {"mean", 0.01}, {"shift", 0.001}}), false},
        {service({{"type", "exponential"}, {"mean", 0.01}, {"shift", ramp}}), false},
        {service({{"type", "exponential"}, {"mean", ramp}}), false},
        {service(exponential, {{"service_rate_factor", 1.25}}), true},
        {service(exponential, {{"service_rate_factor", 0.5}}), false},   // a utilisation of 1.4
        {service(exponential, {{"service_rate_factor", hold}}), false},  // written by hand: varies in time
        {service({{"type", "gamma"}, {"mean", 0.01}, {"stddev", 0.005}}), false},
        {service({{"type", "fixed"}, {"value", 0.01}}), false},
        {service(0.01), false},
        {link(), true},
        {link({{"message_sizes_bytes", {{"TS", 60}, {"measurement", 60}}}}), true},
        {link({{"message_sizes_bytes", {{"TS", 30}}}}), false},
        {link({{"servers", 2}}), false},
        {link({{"link_rate_bps", {{"type", "constant"}, {"value", 48000}}}}), false},
        {link({{"link_rate_bps", 24000}}), false},  // a utilisation of 1.4
        {json{{"type", "queue"}, {"link_rate_bps", 51200}}, true},  // 64 bytes when no size is given: 10 ms
    };
    for (const auto& [description, expected] : cases) {
        EXPECT_EQ(steady::waitOfQueue(description, 70.0).has_value(), expected) << description.dump();
        json declared = description;
        declared["offered_messages_per_second"] = 70;
        EXPECT_EQ(makeQueue(declared)->state(0.0).at("mode") == "steady_state", expected) << description.dump();
    }
    // A capacity changed by a pattern: the closed form is that of the nominal value, and the element comes back to it
    json degraded = service(exponential, {{"service_rate_factor", hold}, {"_nominal", {{"service_rate_factor", 1.0}}}});
    EXPECT_TRUE(steady::waitOfQueue(degraded, 70.0).has_value());
    degraded["offered_messages_per_second"] = 70;
    auto q = makeQueue(degraded);
    EXPECT_EQ(q->state(0.0).at("mode"), "simulated");
    feedBatches(*q, 70, 30, 50);
    EXPECT_EQ(q->state(49.0).at("mode"), "steady_state");
    EXPECT_NEAR(steady::serviceOf(json{{"type", "queue"}, {"link_rate_bps", 51200}})->mean, 0.01, 1e-15);
    EXPECT_NEAR(steady::serviceOf(service(exponential, {{"service_rate_factor", 1.25}}))->mean, 0.008, 1e-15);
}

TEST(SteadyStateQueue, ObservedUtilisationIsReported) {
    auto q = makeQueue(kSteadyLink);  // 70 per second declared
    feedBatches(*q, 140, 0, 100);     // twice as many arrive
    EXPECT_GT(q->state(100.0).at("utilisation").get<double>(), 1.2);
}

TEST(SteadyStateQueue, WithoutTheKeyThereIsNoMode) {
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}});
    EXPECT_FALSE(q->state(0.0).contains("mode"));
}

TEST(SteadyStateQueue, FullDescriptionWithoutTheKeyLeavesTheMode) {
    json description = kSteadyLink;
    auto q = makeQueue(description);
    json update = {{"type", "queue"}, {"update", true}, {"propagation_delay", 0.01}};
    ASSERT_TRUE(q->reconfigure(update, description, 5.0, true));
    description = update;
    EXPECT_EQ(description.at("offered_messages_per_second"), 70);
    EXPECT_EQ(q->state(5.0).at("mode"), "steady_state");
    json full = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    ASSERT_TRUE(q->reconfigure(full, description, 6.0, true));
    EXPECT_FALSE(q->state(6.0).contains("mode"));
}

TEST(SteadyStateQueue, DumpAndRestore) {
    auto q = makeQueue(kSteadyExponential, 21);
    feedBatches(*q, 70, 0, 72);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    auto x = feedBatches(*q, 70, 72, 144), y = feedBatches(*restored, 70, 72, 144);
    ASSERT_EQ(x.delays.size(), y.delays.size());
    for (size_t i = 0; i < x.delays.size(); i++) ASSERT_DOUBLE_EQ(x.delays[i], y.delays[i]) << i;
    EXPECT_EQ(q->state(144.0), restored->state(144.0));
}

TEST(SteadyStateQueue, RejectsANonPositiveLoad) {
    json config = kSteadyLink;
    config["offered_messages_per_second"] = 0;
    EXPECT_THROW(makeQueue(config), std::invalid_argument);
    config["offered_messages_per_second"] = -3;
    EXPECT_THROW(makeQueue(config), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------------------------------
// A steady-state element is simulated while a flood or a reduced capacity acts on it
// ---------------------------------------------------------------------------------------------------------------------

namespace {

json steadyLinkWithBuffer() {
    json description = kSteadyLink;
    description["max_backlog_seconds"] = 0.71;
    return description;
}

/** Send 'command' to the queue at 'now', as the element does, and keep the description it leaves. */
void sendCommand(QueueDelay& q, json& description, json command, double now) {
    ASSERT_TRUE(q.reconfigure(command, description, now, true));
    description = std::move(command);
}

const json kFlood20 = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0}, {"duration", 20}};

}  // namespace

TEST(SteadyStateQueue, FloodIsSimulatedThenBackWithoutAClear) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description);
    auto before = feedBatches(*q, 70, 0, 10);
    EXPECT_EQ(before.lost, 0u);
    EXPECT_EQ(q->state(9.0).at("mode"), "steady_state");

    sendCommand(*q, description, kFlood20, 10.0);  // 150 % of the capacity from t = 10 to t = 30
    auto start = feedBatches(*q, 70, 10, 12);
    EXPECT_GT(start.largest, 0.6);                // the batch of a step is now queued
    EXPECT_EQ(q->state(11.0).at("mode"), "simulated");
    auto during = feedBatches(*q, 70, 12, 30);
    EXPECT_GT(during.lost, 0u);                   // the buffer is full
    EXPECT_EQ(q->state(29.0).at("mode"), "simulated");

    feedBatches(*q, 70, 30, 40);                  // the flood has ended by itself; what it left drains
    auto after = feedBatches(*q, 70, 40, 140);
    EXPECT_EQ(q->state(139.0).at("mode"), "steady_state");
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.05 * kLinkSojourn);
    EXPECT_LT(after.largest, 0.3);                // no batch delay
}

TEST(SteadyStateQueue, ClearReturnsAfterTheDrain) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0}}, 10.0);
    feedBatches(*q, 70, 10, 20);
    EXPECT_EQ(q->state(19.0).at("mode"), "simulated");
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "clear"}}, 20.0);
    EXPECT_FALSE(description.contains("background_load"));
    auto at_clear = feedBatches(*q, 70, 20, 21);  // the backlog of the flood is still ahead of these messages
    EXPECT_EQ(q->state(20.0).at("mode"), "simulated");
    EXPECT_GT(at_clear.lost, 0u);
    feedBatches(*q, 70, 21, 30);
    EXPECT_EQ(q->state(29.0).at("mode"), "steady_state");
    auto after = feedBatches(*q, 70, 30, 130);
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.05 * kLinkSojourn);
}

TEST(SteadyStateQueue, LatencyDoesNotPromote) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description);
    auto before = feedBatches(*q, 70, 0, 100);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}, {"duration", 100}}, 100.0);
    EXPECT_EQ(q->state(100.0).at("mode"), "steady_state");
    auto during = feedBatches(*q, 70, 100, 200);
    EXPECT_EQ(q->state(150.0).at("mode"), "steady_state");
    EXPECT_NEAR(during.mean() - before.mean(), 0.2, 0.004);
    auto after = feedBatches(*q, 70, 200, 300);
    EXPECT_NEAR(after.mean(), before.mean(), 0.05 * kLinkSojourn);
}

TEST(SteadyStateQueue, StackedPatternsEndOnce) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, kFlood20, 10.0);
    feedBatches(*q, 70, 10, 20);
    sendCommand(*q, description, kFlood20, 20.0);  // sent again before the first one ends: now until t = 40
    feedBatches(*q, 70, 20, 36);
    EXPECT_EQ(q->state(35.0).at("mode"), "simulated");
    EXPECT_GT(feedBatches(*q, 70, 36, 40).lost, 0u);
    feedBatches(*q, 70, 40, 50);
    EXPECT_EQ(q->state(49.0).at("mode"), "steady_state");
    EXPECT_EQ(feedBatches(*q, 70, 50, 60).lost, 0u);
}

TEST(SteadyStateQueue, OutOfOrderAroundTheEndOfAPattern) {
    // A message behind an upstream delay carries an arrival later than the clock: messages sent at t = 28 that
    // arrive at t = 31 are processed before the batch of t = 29. A message that arrives before the end of the pattern
    // is simulated whatever the order of processing.
    json description = steadyLinkWithBuffer(), same = description;
    auto q = makeQueue(description, 3), in_order = makeQueue(same, 3);
    for (auto* x : {q.get(), in_order.get()}) feedBatches(*x, 70, 0, 10);
    sendCommand(*q, description, kFlood20, 10.0);
    sendCommand(*in_order, same, kFlood20, 10.0);
    for (auto* x : {q.get(), in_order.get()}) feedBatches(*x, 70, 10, 29);

    auto reference_29 = feedBatches(*in_order, 70, 29, 30);
    EXPECT_EQ(reference_29.lost, 70u);            // the buffer is full at t = 29
    feedBatches(*in_order, 70, 30, 31);
    auto reference_31 = feedBatches(*in_order, 70, 31, 32);

    BatchStats first_31;
    for (int i = 0; i < 70; i++) {
        TestInfo info(31.0, 28.0);
        first_31.sent++;
        if (q->applyWithLoss(info)) first_31.lost++;
        else first_31.delays.push_back(info.time_received - 31.0);
    }
    auto then_29 = feedBatches(*q, 70, 29, 30);
    EXPECT_EQ(then_29.lost, 70u);
    EXPECT_EQ(first_31.lost, reference_31.lost);
    for (double delay : first_31.delays) EXPECT_GE(delay, 0.01 - 1e-12);
}

TEST(SteadyStateQueue, OverloadDuringAReducedCapacityDrainsFirst) {
    // Half the capacity for 20 s: a utilisation of 1.4, so 8 s of work wait when the pattern ends by itself. The element
    // serves them before it goes back to its steady state.
    json description = kSteadyLink;
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"duration", 20}}, 10.0);
    feedBatches(*q, 70, 10, 30);
    auto just_after = feedBatches(*q, 70, 30, 32);
    EXPECT_GT(just_after.mean(), 5.0);
    EXPECT_EQ(q->state(32.0).at("mode"), "simulated");
    auto draining = feedBatches(*q, 70, 32, 50);
    EXPECT_GT(draining.delays.back(), 1.0);
    feedBatches(*q, 70, 50, 62);                  // 8 s of work drain at 0.3 s per second
    auto after = feedBatches(*q, 70, 62, 162);
    EXPECT_EQ(q->state(161.0).at("mode"), "steady_state");
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.05 * kLinkSojourn);
}

TEST(SteadyStateQueue, FloodOfTheInitialDescriptionDrainsFirst) {
    json description = steadyLinkWithBuffer();
    description["background_load"] = {{"type", "hold"}, {"times", {5.0, 25.0}}, {"values", {0.0, 1.5, 0.0}}};
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 25);
    EXPECT_GT(feedBatches(*q, 70, 25, 26).lost, 0u);   // the flood has just ended and the buffer is still full
    feedBatches(*q, 70, 26, 30);
    auto after = feedBatches(*q, 70, 30, 130);
    EXPECT_EQ(after.lost, 0u);
    EXPECT_EQ(q->state(129.0).at("mode"), "steady_state");
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.05 * kLinkSojourn);
}

TEST(SteadyStateQueue, ALateMessageDoesNotEndTheDrain) {
    // A message sent at t = 29 behind 3 s of upstream delay arrives after the drain. It is processed before the batch
    // of t = 30, which still finds the buffer full.
    json description = steadyLinkWithBuffer(), same = description;
    auto q = makeQueue(description, 3), in_order = makeQueue(same, 3);
    for (auto* x : {q.get(), in_order.get()}) feedBatches(*x, 70, 0, 10);
    sendCommand(*q, description, kFlood20, 10.0);
    sendCommand(*in_order, same, kFlood20, 10.0);
    for (auto* x : {q.get(), in_order.get()}) feedBatches(*x, 70, 10, 30);
    TestInfo late(32.0, 29.0);
    EXPECT_FALSE(q->applyWithLoss(late));
    EXPECT_NEAR(late.time_received - 32.0, kLinkSojourn, 0.2);   // drained at its arrival: steady state
    auto reference = feedBatches(*in_order, 70, 30, 31), batch = feedBatches(*q, 70, 30, 31);
    EXPECT_GT(reference.lost, 0u);
    EXPECT_EQ(batch.lost, reference.lost);
}

TEST(SteadyStateQueue, ReleasesWhatAFloodLeftOnceDrained) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, kFlood20, 10.0);
    feedBatches(*q, 70, 10, 30);
    EXPECT_TRUE(q->state(29.5).contains("background_backlog_seconds"));
    feedBatches(*q, 70, 30, 40);
    EXPECT_EQ(q->state(39.5).at("mode"), "steady_state");
    EXPECT_EQ(q->historySize(), 0u);                                   // nothing kept in steady state
    EXPECT_FALSE(q->state(39.5).contains("background_backlog_seconds"));  // no backlog to integrate at a later command
    sendCommand(*q, description, kFlood20, 4000.0);                    // the same flood again, an hour later
    feedBatches(*q, 70, 4000, 4002);
    EXPECT_GT(feedBatches(*q, 70, 4002, 4020).lost, 0u);
    feedBatches(*q, 70, 4020, 4030);
    auto after = feedBatches(*q, 70, 4030, 4130);
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.05 * kLinkSojourn);
}

TEST(SteadyStateQueue, DumpAcrossAChangeOfMode) {
    json description = steadyLinkWithBuffer();
    auto q = makeQueue(description, 31);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, kFlood20, 10.0);
    feedBatches(*q, 70, 10, 15);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    auto x = feedBatches(*q, 70, 15, 60), y = feedBatches(*restored, 70, 15, 60);
    EXPECT_EQ(x.lost, y.lost);
    ASSERT_EQ(x.delays.size(), y.delays.size());
    for (size_t i = 0; i < x.delays.size(); i++) ASSERT_DOUBLE_EQ(x.delays[i], y.delays[i]) << i;
    EXPECT_EQ(q->state(59.0), restored->state(59.0));
    EXPECT_EQ(q->state(59.0).at("mode"), "steady_state");
}

// ---------------------------------------------------------------------------------------------------------------------
// Arrivals spread over the coupling step: the simulated queue starts from the steady state, not from the batch delay
// ---------------------------------------------------------------------------------------------------------------------

namespace {

const json kSpreadLink = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"coupling_step", 1.0}};
const json kSpreadExponential = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"coupling_step", 1.0}};

json without(json description, const char* key) {
    description.erase(key);
    return description;
}

}  // namespace

TEST(SpreadArrivals, ExponentialServiceStartsFromTheSteadyState) {
    auto q = makeQueue(kSpreadExponential);
    EXPECT_EQ(q->state(0.0).at("mode"), "simulated");
    auto stats = feedBatches(*q, 70, 0, 2000);
    EXPECT_EQ(stats.lost, 0u);
    // About 8 % below the M/M/1 sojourn at this load: a step brings a fixed number of messages, so the spread arrivals
    // are more regular than a Poisson stream
    EXPECT_NEAR(stats.mean(), 0.01 / 0.3, 0.12 * 0.01 / 0.3);
    EXPECT_LT(stats.mean(), 0.01 / 0.3);
    // the same queue fed the same batches at one instant shows the delay of the batch instead
    auto batch = makeQueue(without(kSpreadExponential, "coupling_step"));
    EXPECT_GT(feedBatches(*batch, 70, 0, 2000).mean(), 0.2);
}

TEST(SpreadArrivals, LinkRateStartsFromTheSteadyState) {
    auto q = makeQueue(kSpreadLink);
    auto stats = feedBatches(*q, 70, 0, 2000);
    // About 9 % above the M/D/1 sojourn at this load: the messages of a step are scheduled out of order, and a constant
    // service is the case where the order of service matters most
    EXPECT_NEAR(stats.mean(), kLinkSojourn, 0.12 * kLinkSojourn);
}

TEST(SpreadArrivals, IsCausal) {
    auto q = makeQueue(kSpreadLink);
    auto stats = feedBatches(*q, 70, 0, 200);
    for (double delay : stats.delays) ASSERT_GE(delay, 0.01 - 1e-12);  // never less than its own service
}

TEST(SpreadArrivals, LossRuleHoldsInSpreadTime) {
    json description = kSpreadLink;
    description["max_backlog_seconds"] = 0.71;
    auto q = makeQueue(description);
    EXPECT_EQ(feedBatches(*q, 70, 0, 10).lost, 0u);
    sendCommand(*q, description, kFlood20, 10.0);
    auto flooded = feedBatches(*q, 70, 10, 30);
    EXPECT_GT(flooded.lost, 0u);
    EXPECT_LE(flooded.largest, 0.71 + 1e-9);      // an accepted message never waits more than the buffer holds
    auto after = feedBatches(*q, 70, 40, 140);
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.15 * kLinkSojourn);
}

TEST(SpreadArrivals, HistoryStaysBounded) {
    // The queue and the load of QueueHistory.OnlyWhatAFutureMessageCanSeeIsKept: one more step of history is kept
    auto q = makeQueue(json{{"type", "queue"}, {"link_rate_bps", 1e6}, {"message_size_bytes", 60}, {"max_queue_messages", 500}, {"coupling_step", 1.0}});
    size_t largest = 0;
    for (int step = 0; step < 100; step++) {
        for (int i = 0; i < 1000; i++) {
            TestInfo info(static_cast<double>(step) + 0.0005 * (i % 7), static_cast<double>(step));
            q->applyWithLoss(info);
        }
        largest = std::max(largest, q->historySize());
    }
    EXPECT_LE(largest, 5000u);
    EXPECT_EQ(q->served() + q->dropped(), 100000u);
}

TEST(SpreadArrivals, AStepThatIsNotThePeriod) {
    json description = kSpreadLink;
    description["coupling_step"] = 0.5;           // the batches still come every second
    description["max_backlog_seconds"] = 0.71;
    auto q = makeQueue(description);
    auto stats = feedBatches(*q, 70, 0, 2000);
    EXPECT_EQ(stats.lost, 0u);
    for (double delay : stats.delays) ASSERT_GE(delay, 0.01 - 1e-12);
    auto batch = makeQueue(without(description, "coupling_step"));
    EXPECT_GT(stats.mean(), kLinkSojourn);
    EXPECT_LT(stats.mean(), feedBatches(*batch, 70, 0, 2000).mean());
}

TEST(SpreadArrivals, PromotedSteadyStateElementKeepsItsDelay) {
    json description = kSteadyLink;
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description);
    EXPECT_EQ(q->state(0.0).at("mode"), "steady_state");
    auto before = feedBatches(*q, 70, 0, 100);
    // The same capacity, declared through a pattern: the element is simulated and its delays stay where they were
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 200}}, 100.0);
    auto promoted = feedBatches(*q, 70, 100, 300);
    EXPECT_EQ(q->state(299.0).at("mode"), "simulated");
    EXPECT_NEAR(promoted.mean(), before.mean(), 0.15 * kLinkSojourn);
    EXPECT_NEAR(promoted.mean(), kLinkSojourn, 0.15 * kLinkSojourn);
    EXPECT_LT(promoted.largest, 0.6);             // the tail of a queue at this load, not the 0.7 s of a batch at one instant
}

TEST(SpreadArrivals, DumpAndRestore) {
    auto q = makeQueue(kSpreadExponential, 41);
    feedBatches(*q, 70, 0, 50);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    auto x = feedBatches(*q, 70, 50, 100), y = feedBatches(*restored, 70, 50, 100);
    ASSERT_EQ(x.delays.size(), y.delays.size());
    for (size_t i = 0; i < x.delays.size(); i++) ASSERT_DOUBLE_EQ(x.delays[i], y.delays[i]) << i;
}

TEST(SpreadArrivals, RejectsANonPositiveStep) {
    json description = kSpreadLink;
    description["coupling_step"] = 0;
    EXPECT_THROW(makeQueue(description), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------------------------------
// Capacity of a queue described by its service time
// ---------------------------------------------------------------------------------------------------------------------

TEST(ServiceRateFactor, DividesTheServiceTime) {
    auto q = makeQueue(json{{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.01}}}, {"service_rate_factor", 0.5}});
    TestInfo info(1.0);
    ASSERT_FALSE(q->applyWithLoss(info));
    EXPECT_NEAR(info.time_received - 1.0, 0.02, 1e-12);
}

TEST(ServiceRateFactor, NeedsAServiceTimeAndAPositiveValue) {
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"link_rate_bps", 48000}, {"service_rate_factor", 0.5}}), std::invalid_argument);
    const json service = {{"type", "fixed"}, {"value", 0.01}};
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"service_time", service}, {"service_rate_factor", 0}}), std::invalid_argument);
    EXPECT_THROW(makeQueue(json{{"type", "queue"}, {"service_time", service}, {"service_rate_factor", -1}}), std::invalid_argument);
}

TEST(ServiceRateFactor, DegradedCapacityOnAServiceTimeQueue) {
    json description = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.01}}}, {"propagation_delay", 0.005}};
    const json degraded = {{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"extra_delay", 0.05}, {"duration", 20}};
    const json update = expandQueuePattern(degraded, description, 10.0);
    EXPECT_EQ(update.at("service_rate_factor"), (json{{"type", "hold"}, {"times", {10.0, 30.0}}, {"values", {1.0, 0.5, 1.0}}}));
    EXPECT_EQ(update.at("_nominal").at("service_rate_factor"), 1.0);
    EXPECT_FALSE(update.contains("link_rate_bps"));

    auto q = makeQueue(description);
    auto delayAt = [&q](double t) {
        TestInfo info(t);
        q->applyWithLoss(info);
        return info.time_received - t;
    };
    EXPECT_NEAR(delayAt(1.0), 0.015, 1e-12);
    sendCommand(*q, description, degraded, 10.0);
    EXPECT_NEAR(delayAt(20.0), 0.02 + 0.055, 1e-12);  // half the capacity, 50 ms more
    EXPECT_NEAR(delayAt(35.0), 0.015, 1e-12);         // over by itself
    // a second one while the first is recorded starts from the nominal capacity, not from the degraded one
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.25}}, 40.0);
    EXPECT_NEAR(delayAt(50.0), 0.04 + 0.005, 1e-12);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "clear"}}, 60.0);
    EXPECT_NEAR(delayAt(70.0), 0.015, 1e-12);
    EXPECT_FALSE(description.contains("service_rate_factor"));  // the description had none before the pattern
    EXPECT_FALSE(description.contains("_nominal"));
}

TEST(ServiceRateFactor, AClearedQueueDescribesItselfAsBeforeThePattern) {
    const json degraded = {{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"extra_delay", 0.05}};
    const json slow = {{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}, {"duration", 5}};
    const json flood = {{"type", "pattern"}, {"pattern", "ddos"}, {"duration", 5}};
    const json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    const json fixed = {{"type", "fixed"}, {"value", 0.01}};
    const std::vector<json> originals = {
        json{{"type", "queue"}, {"service_time", fixed}},                              // neither a factor nor a propagation delay
        json{{"type", "queue"}, {"service_time", fixed}, {"service_rate_factor", 1}},  // a factor written by the user stays
        json{{"type", "queue"}, {"service_time", fixed}, {"propagation_delay", 0.0}, {"max_backlog_seconds", 2.0}},
        json{{"type", "queue"}, {"service_time", fixed}, {"service_rate_factor", 2.0}, {"propagation_delay", 0.005}},
        json{{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}},
        json{{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"offered_messages_per_second", 70}, {"coupling_step", 1.0}},
    };
    for (const json& original : originals) {
        for (const std::vector<json>& commands : std::vector<std::vector<json>>{{degraded}, {slow}, {degraded, slow, flood}, {slow, degraded, degraded}, {flood}}) {
            json description = original;
            auto q = makeQueue(description);
            double now = 10.0;
            for (const json& command : commands) {
                sendCommand(*q, description, command, now);
                EXPECT_NE(description, original);
                now += 1.0;
            }
            sendCommand(*q, description, clear, now);
            EXPECT_EQ(description, original) << commands.size() << " commands, first " << commands.front().dump();
            // a second clear finds nothing to do, and the queue serves as one that never had a pattern
            sendCommand(*q, description, clear, now + 1.0);
            EXPECT_EQ(description, original);
        }
    }
    // The delays after the clear are those of the description
    json description = originals[0];
    auto q = makeQueue(description);
    sendCommand(*q, description, degraded, 10.0);
    TestInfo during(20.0);
    q->applyWithLoss(during);
    EXPECT_NEAR(during.time_received - 20.0, 0.02 + 0.05, 1e-12);
    sendCommand(*q, description, clear, 30.0);
    TestInfo after(40.0);
    q->applyWithLoss(after);
    EXPECT_NEAR(after.time_received - 40.0, 0.01, 1e-12);
    // A parameter the user sets by hand while a pattern acts is the user's: the clear does not remove it
    description = originals[4];
    q = makeQueue(description);
    sendCommand(*q, description, slow, 10.0);
    sendCommand(*q, description, json{{"type", "queue"}, {"update", true}, {"max_backlog_seconds", 3.0}}, 11.0);
    sendCommand(*q, description, clear, 12.0);
    json expected = originals[4];
    expected["max_backlog_seconds"] = 3.0;
    EXPECT_EQ(description, expected);
}

TEST(SteadyStateQueue, ReducedCapacityOnAJacksonElement) {
    // 30 messages per second on an exponential server of 10 ms: utilisation 0.3, then 0.6 at half the capacity
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}},
                        {"offered_messages_per_second", 30}, {"coupling_step", 1.0}};
    auto q = makeQueue(description);
    auto before = feedBatches(*q, 30, 0, 100);
    EXPECT_EQ(q->state(99.0).at("mode"), "steady_state");
    EXPECT_NEAR(before.mean(), 0.01 / 0.7, 0.05 * 0.01 / 0.7);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"duration", 200}}, 100.0);
    feedBatches(*q, 30, 100, 110);
    auto during = feedBatches(*q, 30, 110, 300);
    EXPECT_EQ(q->state(299.0).at("mode"), "simulated");
    EXPECT_NEAR(during.mean(), 0.02 / 0.4, 0.12 * 0.02 / 0.4);  // the M/M/1 sojourn at half the capacity
    feedBatches(*q, 30, 300, 320);
    auto after = feedBatches(*q, 30, 320, 500);
    EXPECT_EQ(q->state(499.0).at("mode"), "steady_state");
    EXPECT_NEAR(after.mean(), 0.01 / 0.7, 0.05 * 0.01 / 0.7);
}

TEST(SteadyStateQueue, FloodThenReducedCapacityThenClear) {
    json description = kSteadyExponential;
    description["coupling_step"] = 1.0;
    description["max_backlog_seconds"] = 0.71;
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 10);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0}}, 10.0);
    feedBatches(*q, 70, 10, 20);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}}, 20.0);
    auto both = feedBatches(*q, 70, 20, 30);
    EXPECT_EQ(q->state(25.0).at("mode"), "simulated");
    EXPECT_GT(both.lost, 0u);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "clear"}}, 30.0);
    EXPECT_FALSE(description.contains("_nominal"));
    EXPECT_FALSE(description.contains("background_load"));
    EXPECT_FALSE(description.contains("service_rate_factor"));  // the description had none before the pattern
    feedBatches(*q, 70, 30, 45);
    EXPECT_EQ(q->state(44.0).at("mode"), "steady_state");
    auto after = feedBatches(*q, 70, 45, 145);
    EXPECT_EQ(after.lost, 0u);
    EXPECT_NEAR(after.mean(), 0.01 / 0.3, 0.05 * 0.01 / 0.3);
}
