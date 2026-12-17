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

double quantile(std::vector<double> values, double p) {
    const auto at = values.begin() + static_cast<std::ptrdiff_t>(p * static_cast<double>(values.size() - 1));
    std::nth_element(values.begin(), at, values.end());
    return *at;
}

double meanOf(const std::vector<double>& values) {
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

/** A queue serving 'per_step' messages per step of one second at the utilisation 'rho'. */
json queueAt(bool exponential, int per_step, double rho) {
    const double service = rho / per_step;
    if (exponential) return {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", service}}}};
    return {{"type", "queue"}, {"link_rate_bps", 480.0 / service}, {"message_size_bytes", 60}};
}

/** Delays of the queue fed a Poisson stream in order, with no spread: the exact queue that the closed form describes. */
std::vector<double> exactDelays(const json& description, double rate, size_t messages, uint64_t seed) {
    auto q = makeQueue(description, seed);
    std::vector<double> delays;
    const auto arrivals = poissonArrivals(rate, messages, seed + 1);
    for (size_t i = 0; i < arrivals.size(); i++) {
        TestInfo info(arrivals[i]);
        q->applyWithLoss(info);
        if (i >= messages / 20) delays.push_back(info.time_received - arrivals[i]);
    }
    return delays;
}

/** Delays of the queue with spread arrivals, fed 'counts(step)' messages at each step of one second; a warm-up is skipped. */
template <class Counts>
std::vector<double> spreadDelays(const json& description, int steps, Counts counts, uint64_t seed, int warmup = 50) {
    json spread = description;
    spread["coupling_step"] = 1.0;
    auto q = makeQueue(spread, seed);
    std::vector<double> delays;
    for (int step = 0; step < steps; step++) {
        const int count = counts(step);
        for (int i = 0; i < count; i++) {
            TestInfo info(static_cast<double>(step));
            if (!q->applyWithLoss(info) && step >= warmup) delays.push_back(info.time_received - step);
        }
    }
    return delays;
}

struct SpreadPoint {
    bool exponential;
    int per_step;
    double rho;
    double mean_tolerance, p99_tolerance;  // relative
};

class SpreadArrivalsAt : public ::testing::TestWithParam<SpreadPoint> {};

}  // namespace

TEST_P(SpreadArrivalsAt, MeanAndUpperQuantileAreThoseOfTheSteadyState) {
    // With no contingency a queue simulated with spread arrivals has to show the delays of its closed form: the mean,
    // and the upper quantiles, which the order of service decides
    const SpreadPoint point = GetParam();
    const json description = queueAt(point.exponential, point.per_step, point.rho);
    const size_t messages = point.rho > 0.8 ? 1200000 : 400000;
    const auto delays = spreadDelays(description, static_cast<int>(messages / static_cast<size_t>(point.per_step)), [&point](int) { return point.per_step; }, 5);
    const double service = point.rho / point.per_step;
    const double closed_form = service + steady::waitOf(service, point.exponential ? 1.0 : 0.0, 1, point.per_step)->mean;
    EXPECT_NEAR(meanOf(delays), closed_form, point.mean_tolerance * closed_form);
    // The sojourn of the M/M/1 queue is exponential; that of the M/D/1 queue is taken from the exact queue
    const double p99 = point.exponential ? -std::log(0.01) * closed_form : quantile(exactDelays(description, point.per_step, messages, 9), 0.99);
    EXPECT_NEAR(quantile(delays, 0.99), p99, point.p99_tolerance * p99);
}

INSTANTIATE_TEST_SUITE_P(OperatingPoints, SpreadArrivalsAt, ::testing::Values(
    SpreadPoint{true, 700, 0.7, 0.03, 0.05}, SpreadPoint{true, 70, 0.5, 0.03, 0.05}, SpreadPoint{true, 70, 0.7, 0.03, 0.05},
    SpreadPoint{true, 70, 0.9, 0.08, 0.12}, SpreadPoint{true, 7, 0.7, 0.10, 0.15},
    SpreadPoint{false, 70, 0.5, 0.03, 0.05}, SpreadPoint{false, 70, 0.7, 0.03, 0.05}, SpreadPoint{false, 700, 0.7, 0.03, 0.05},
    SpreadPoint{false, 5000, 0.7, 0.03, 0.05}, SpreadPoint{false, 70, 0.9, 0.08, 0.12}, SpreadPoint{false, 7, 0.7, 0.10, 0.15}));

TEST(SpreadArrivals, BatchesThatVaryKeepTheSteadyStateOfTheirMeanRate) {
    // 50 and 90 messages in turn, or a Poisson number: the element is simulated at the rate it observes
    for (bool exponential : {true, false}) {
        const json description = queueAt(exponential, 70, 0.7);
        const double closed_form = 0.01 + steady::waitOf(0.01, exponential ? 1.0 : 0.0, 1, 70.0)->mean;
        const auto alternating = spreadDelays(description, 6000, [](int step) { return step % 2 ? 50 : 90; }, 6);
        EXPECT_NEAR(meanOf(alternating), closed_form, 0.05 * closed_form) << exponential;
        Rng rng(8);
        std::poisson_distribution<int> poisson(70.0);
        const auto random = spreadDelays(description, 6000, [&](int) { return poisson(rng); }, 7);
        EXPECT_NEAR(meanOf(random), closed_form, 0.05 * closed_form) << exponential;
    }
}

TEST(SpreadArrivals, ABurstStaysInItsStep) {
    // Ten times the messages in one step: 7 s of work in a second. The queue shows it at once, and serves it afterwards
    // at 0.3 s of work per second.
    const json description = queueAt(false, 70, 0.7);
    std::vector<double> at_burst, after, later, much_later;
    for (uint64_t seed = 1; seed <= 20; seed++) {
        json spread = description;
        spread["coupling_step"] = 1.0;
        auto q = makeQueue(spread, seed);
        feedBatches(*q, 70, 0, 100);
        at_burst.push_back(feedBatches(*q, 700, 100, 101).mean());
        after.push_back(feedBatches(*q, 70, 101, 102).mean());
        feedBatches(*q, 70, 102, 110);
        later.push_back(feedBatches(*q, 70, 110, 111).mean());
        feedBatches(*q, 70, 111, 140);
        much_later.push_back(feedBatches(*q, 70, 140, 160).mean());
    }
    EXPECT_NEAR(meanOf(at_burst), 3.0, 0.3);     // half of the 6.3 s of work in excess, on average over the step
    EXPECT_NEAR(meanOf(after), 5.9, 1.0);        // 6.3 s behind, less what a second serves
    EXPECT_NEAR(meanOf(later), 3.2, 0.4);        // nine seconds later: 2.7 s served
    EXPECT_NEAR(meanOf(much_later), kLinkSojourn, 0.1 * kLinkSojourn);
}

TEST(SpreadArrivals, FollowsAChangeOfTraffic) {
    // Half the messages from step 100 on: the delays are those of half the load a few steps later
    const json description = queueAt(true, 70, 0.7);
    std::vector<double> before, soon, settled;
    for (uint64_t seed = 1; seed <= 40; seed++) {
        json spread = description;
        spread["coupling_step"] = 1.0;
        auto q = makeQueue(spread, seed);
        feedBatches(*q, 70, 0, 80);
        before.push_back(feedBatches(*q, 70, 80, 100).mean());
        feedBatches(*q, 35, 100, 110);
        soon.push_back(feedBatches(*q, 35, 110, 120).mean());
        feedBatches(*q, 35, 120, 140);
        settled.push_back(feedBatches(*q, 35, 140, 200).mean());
    }
    EXPECT_NEAR(meanOf(before), 0.01 / 0.3, 0.05 * 0.01 / 0.3);
    EXPECT_NEAR(meanOf(soon), 0.01 / 0.65, 0.10 * 0.01 / 0.65);
    EXPECT_NEAR(meanOf(settled), 0.01 / 0.65, 0.05 * 0.01 / 0.65);
}

TEST(SpreadArrivals, FewMessagesAndSilences) {
    // One message every third step, then a silence, then a stream again: each message is served, never in less than
    // its own service, and it finds the element empty but for the rare neighbour that the stream puts next to it
    json description = kSpreadLink;
    auto q = makeQueue(description);
    double sum = 0.0;
    for (int step = 0; step < 3000; step += 3) {
        TestInfo info(static_cast<double>(step));
        ASSERT_FALSE(q->applyWithLoss(info));
        ASSERT_GE(info.time_received - step, 0.01 - 1e-12) << step;
        ASSERT_LE(info.time_received - step, 0.02 + 1e-12) << step;
        sum += info.time_received - step;
    }
    EXPECT_NEAR(sum / 1000, 0.01 + steady::waitOf(0.01, 0.0, 1, 1.0 / 3.0)->mean, 0.0001);
    auto stream = feedBatches(*q, 70, 4000, 4400);
    for (double delay : stream.delays) ASSERT_GE(delay, 0.01 - 1e-12);
    EXPECT_NEAR(feedBatches(*q, 70, 4400, 6400).mean(), kLinkSojourn, 0.04 * kLinkSojourn);
}

TEST(SpreadArrivals, SourcesBehindDifferentDelaysShareTheElement) {
    // Three sources reach a shared element behind 0, 30 and 400 ms: each sees the delay of the whole stream
    json description = queueAt(false, 210, 0.7);
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description, 4);
    const double upstream[3] = {0.0, 0.03, 0.4};
    double sum[3] = {0, 0, 0};
    const int steps = 3000;
    for (int step = 0; step < steps; step++) {
        for (int source = 0; source < 3; source++) {
            for (int i = 0; i < 70; i++) {
                TestInfo info(step + upstream[source], static_cast<double>(step));
                ASSERT_FALSE(q->applyWithLoss(info));
                if (step >= 50) sum[source] += info.time_received - (step + upstream[source]);
            }
        }
    }
    const double service = 0.7 / 210, closed_form = service + steady::waitOf(service, 0.0, 1, 210.0)->mean;
    for (int source = 0; source < 3; source++) EXPECT_NEAR(sum[source] / ((steps - 50) * 70), closed_form, 0.05 * closed_form) << source;
}

TEST(SpreadArrivals, AContingencyKeepsItsInstants) {
    // A flood of 150 % of the capacity from t = 100 to t = 130 fills the buffer of 2 s at t = 104. The messages sent at
    // t stand for the step that ends at t: none is lost up to t = 100, every one is from t = 105 to t = 130, whatever
    // the place of the message in the stream of the element.
    for (uint64_t seed = 1; seed <= 20; seed++) {
        json description = kSpreadLink;
        description["max_backlog_seconds"] = 2.0;
        auto q = makeQueue(description, seed);
        EXPECT_EQ(feedBatches(*q, 70, 0, 100).lost, 0u);
        sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0}, {"duration", 30}}, 100.0);
        EXPECT_EQ(feedBatches(*q, 70, 100, 101).lost, 0u) << seed;
        auto rising = feedBatches(*q, 70, 101, 104);
        EXPECT_EQ(rising.lost, 0u) << seed;
        EXPECT_NEAR(rising.mean(), 0.75 + kLinkSojourn, 0.05) << seed;  // the backlog grows by 0.5 s per second
        feedBatches(*q, 70, 104, 105);
        auto full = feedBatches(*q, 70, 105, 131);
        EXPECT_EQ(full.lost, full.sent) << seed;
        feedBatches(*q, 70, 131, 134);                                  // the backlog drains
        EXPECT_EQ(feedBatches(*q, 70, 134, 200).lost, 0u) << seed;
    }
}

TEST(SpreadArrivals, ALateMessageSeesTheElementWhenItArrives) {
    // Half the capacity from t = 100 to t = 150. One message per step reaches the element 10.3 s after it was sent,
    // behind a slow element: it is served at the capacity of the instant it arrives, not of the instant it was sent.
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"coupling_step", 1.0}};
    auto q = makeQueue(description, 3);
    feedBatches(*q, 20, 0, 80);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"duration", 50}}, 100.0);
    int reduced = 0, nominal = 0, late_in_reduced = 0, late_in_nominal = 0;
    for (int step = 80; step < 200; step++) {
        feedBatches(*q, 20, step, step + 1);
        TestInfo late(step + 10.3, static_cast<double>(step));
        ASSERT_FALSE(q->applyWithLoss(late));
        const double delay = late.time_received - (step + 10.3);
        if (step >= 91 && step < 139) {           // arrives between 101.3 and 149.3: 20 ms of service
            late_in_reduced++;
            if (delay >= 0.02 - 1e-12) reduced++;
        } else if (step >= 141) {                 // sent while the capacity is reduced, arrives after: 10 ms
            late_in_nominal++;
            if (delay < 0.02) nominal++;
        }
    }
    EXPECT_EQ(reduced, late_in_reduced);
    EXPECT_GT(nominal, late_in_nominal / 2);      // most find the element idle
}

TEST(SpreadArrivals, ASteadyElementStartsItsSimulationFromTheSteadyState) {
    // An element in steady state that a pattern makes simulated does not start empty: the messages of its first step
    // find the work of its steady state ahead of them
    for (const json& steady_description : {kSteadyExponential, kSteadyLink, json(queueAt(true, 70, 0.9))}) {
        json description = steady_description;
        description["offered_messages_per_second"] = 70;
        description["coupling_step"] = 1.0;
        const auto service = steady::serviceOf(description);
        ASSERT_TRUE(service);
        const double closed_form = service->mean + steady::waitOf(service->mean, service->scv, 1, 70.0)->mean;
        double first = 0.0, second = 0.0;
        const int runs = 3000;
        for (int run = 0; run < runs; run++) {
            json current = description;
            auto q = makeQueue(current, 100 + run);
            EXPECT_EQ(q->state(0.0).at("mode"), "steady_state");
            sendCommand(*q, current, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 100}}, 10.0);
            first += feedBatches(*q, 70, 10, 11).mean();
            second += feedBatches(*q, 70, 11, 12).mean();
        }
        EXPECT_NEAR(first / runs, closed_form, 0.06 * closed_form) << steady_description;
        EXPECT_NEAR(second / runs, closed_form, 0.06 * closed_form) << steady_description;
    }
}

TEST(SpreadArrivals, ExponentialServiceStartsFromTheSteadyState) {
    auto q = makeQueue(kSpreadExponential);
    EXPECT_EQ(q->state(0.0).at("mode"), "simulated");
    auto stats = feedBatches(*q, 70, 0, 2000);
    EXPECT_EQ(stats.lost, 0u);
    EXPECT_NEAR(stats.mean(), 0.01 / 0.3, 0.04 * 0.01 / 0.3);  // the M/M/1 sojourn at this load
    // the same queue fed the same batches at one instant shows the delay of the batch instead
    auto batch = makeQueue(without(kSpreadExponential, "coupling_step"));
    EXPECT_GT(feedBatches(*batch, 70, 0, 2000).mean(), 0.2);
}

TEST(SpreadArrivals, LinkRateStartsFromTheSteadyState) {
    auto q = makeQueue(kSpreadLink);
    auto stats = feedBatches(*q, 70, 0, 2000);
    EXPECT_NEAR(stats.mean(), kLinkSojourn, 0.03 * kLinkSojourn);  // the M/D/1 sojourn at this load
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
    EXPECT_NEAR(after.mean(), kLinkSojourn, 0.08 * kLinkSojourn);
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

TEST(SpreadArrivals, MessagesSentBeforeTheLatestOne) {
    // The element has seen a message sent at t = 25 when a pattern makes it simulated. Its next messages were sent
    // at t = 21 to 24 and reach it 4.3 s later, behind a slow element: sent before the history that is kept, they
    // are scheduled as single arrivals. The stream of the element starts with the first step sent after t = 25.
    double late = 0.0, later = 0.0;
    const int runs = 300;
    for (int run = 0; run < runs; run++) {
        json description = kSteadyLink;
        description["coupling_step"] = 1.0;
        auto q = makeQueue(description, 1 + run);
        feedBatches(*q, 70, 0, 20);
        TestInfo latest(25.0);
        ASSERT_FALSE(q->applyWithLoss(latest));
        sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 100}}, 25.0);
        for (int step = 21; step < 25; step++) {
            for (int i = 0; i < 70; i++) {
                TestInfo info(step + 4.3, static_cast<double>(step));
                ASSERT_FALSE(q->applyWithLoss(info));
                late += info.time_received - (step + 4.3);
            }
        }
        feedBatches(*q, 70, 32, 33);              // once the late messages have left
        later += feedBatches(*q, 70, 33, 37).mean();
    }
    EXPECT_NEAR(late / (runs * 4 * 70), kLinkSojourn, 0.12 * kLinkSojourn);  // 8 % above, as single arrivals are
    EXPECT_NEAR(later / runs, kLinkSojourn, 0.04 * kLinkSojourn);
}

TEST(SpreadArrivals, SendTimesThatCarryNoInformation) {
    // A caller that gives every message the send time 0 and its real arrival: no step ever starts. Each message is
    // then scheduled on its own in the step that ends at its arrival, and the history stays bounded by its window.
    for (bool declared : {false, true}) {
        json description = kSpreadLink;
        description["max_queue_messages"] = 500;
        description["history_window"] = 5.0;
        if (declared) description["offered_messages_per_second"] = 70;
        auto q = makeQueue(description);
        if (declared) sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 1e6}}, 0.0);
        EXPECT_EQ(q->state(0.0).at("mode"), "simulated");
        const auto arrivals = poissonArrivals(70.0, 200000, 17);
        double sum = 0.0;
        size_t largest = 0;
        for (size_t i = 0; i < arrivals.size(); i++) {
            TestInfo info(arrivals[i], 0.0);
            ASSERT_FALSE(q->applyWithLoss(info));
            sum += info.time_received - arrivals[i];
            if (i % 1000 == 0) largest = std::max(largest, q->historySize());
        }
        EXPECT_LE(largest, 3000u) << declared;
        EXPECT_NEAR(sum / static_cast<double>(arrivals.size()), kLinkSojourn, 0.20 * kLinkSojourn) << declared;
    }
}

TEST(SpreadArrivals, MessagesThatComeEveryThirdStep) {
    // 21 messages every third step, 7 per second: the stream of the element runs at that rate and spreads them over
    // the three steps, and the history stays bounded
    json description = queueAt(false, 7, 0.7);
    description["coupling_step"] = 1.0;
    description["max_queue_messages"] = 500;
    auto q = makeQueue(description);
    size_t largest = 0;
    double sum = 0.0;
    int count = 0;
    for (int step = 0; step < 30000; step += 3) {
        auto stats = feedBatches(*q, 21, step, step + 1);
        ASSERT_EQ(stats.lost, 0u);
        if (step >= 300) {
            sum += stats.sum;
            count += 21;
        }
        largest = std::max(largest, q->historySize());
    }
    EXPECT_LE(largest, 100u);
    const double closed_form = 0.1 + steady::waitOf(0.1, 0.0, 1, 7.0)->mean;  // against 1.1 s for a batch of 21 at one instant
    EXPECT_NEAR(sum / count, closed_form, 0.10 * closed_form);
}

TEST(SpreadArrivals, AStepThatIsNotThePeriod) {
    // The batches come every second whatever 'coupling_step' says: the element spreads them at the rate it observes
    for (double step : {0.5, 2.0}) {
        json description = kSpreadLink;
        description["coupling_step"] = step;
        description["max_backlog_seconds"] = 0.71;
        auto q = makeQueue(description);
        feedBatches(*q, 70, 0, 50);
        auto stats = feedBatches(*q, 70, 50, 3000);
        EXPECT_EQ(stats.lost, 0u) << step;
        for (double delay : stats.delays) ASSERT_GE(delay, 0.01 - 1e-12);
        EXPECT_NEAR(stats.mean(), kLinkSojourn, 0.04 * kLinkSojourn) << step;
    }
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
    EXPECT_NEAR(promoted.mean(), before.mean(), 0.06 * kLinkSojourn);
    EXPECT_NEAR(promoted.mean(), kLinkSojourn, 0.06 * kLinkSojourn);
    EXPECT_LT(promoted.largest, 0.3);             // the tail of a queue at this load, not the 0.7 s of a batch at one instant
}

TEST(SpreadArrivals, ASimulatedElementShowsTheDelayOfTheTrafficThatIsLeft) {
    // Half of the declared traffic reaches the element (an outage upstream). In steady state it keeps the delay of
    // its declared load; made simulated by a pattern that leaves its capacity as it is, it shows the delay of the
    // traffic that is left.
    json description = kSteadyLink;
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description);
    EXPECT_NEAR(feedBatches(*q, 35, 0, 1000).mean(), kLinkSojourn, 0.03 * kLinkSojourn);
    sendCommand(*q, description, json{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 5000}}, 1000.0);
    feedBatches(*q, 35, 1000, 1020);
    const double left = 0.01 + steady::waitOf(0.01, 0.0, 1, 35.0)->mean;
    EXPECT_NEAR(feedBatches(*q, 35, 1020, 4000).mean(), left, 0.03 * left);
    EXPECT_EQ(q->state(3999.0).at("mode"), "simulated");
}

TEST(SpreadArrivals, TheStreamStartsAgainAfterAReturnToTheSteadyState) {
    // A flood, the return to the steady state, a second flood much later: the element is simulated twice, each time
    // from its steady state, and keeps nothing in between
    json description = kSteadyLink;
    description["coupling_step"] = 1.0;
    description["max_backlog_seconds"] = 2.0;
    auto q = makeQueue(description);
    feedBatches(*q, 70, 0, 100);
    const json flood = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.05}, {"ramp", 0}, {"duration", 20}};
    sendCommand(*q, description, flood, 100.0);
    auto first = feedBatches(*q, 70, 100, 120);
    feedBatches(*q, 70, 120, 200);
    EXPECT_EQ(q->state(199.0).at("mode"), "steady_state");
    EXPECT_EQ(q->historySize(), 0u);
    sendCommand(*q, description, flood, 5000.0);  // the stream of the first flood is 4900 s behind
    auto second = feedBatches(*q, 70, 5000, 5020);
    EXPECT_EQ(q->state(5019.0).at("mode"), "simulated");
    EXPECT_EQ(first.lost, 0u);
    EXPECT_EQ(second.lost, 0u);
    // The backlog of the flood grows by 0.05 s per second. The messages sent at t stand for the step that ends at t:
    // those of the 20 steps meet the backlog of the 19 s that follow the start, 0.05 * 19 * 19 / 2 / 20 s on average.
    EXPECT_NEAR(first.mean(), 0.05 * 19 * 19 / 2 / 20 + kLinkSojourn, 0.02);
    EXPECT_NEAR(second.mean(), first.mean(), 0.02);
    feedBatches(*q, 70, 5020, 5100);
    EXPECT_EQ(q->state(5099.0).at("mode"), "steady_state");

    // The second simulation starts as the first one does: at the declared load and from the work of the steady state
    json loaded = queueAt(true, 70, 0.9);
    loaded["offered_messages_per_second"] = 70;
    loaded["coupling_step"] = 1.0;
    const json same_capacity = {{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 1.0}, {"duration", 5}};
    double first_step = 0.0;
    const int runs = 600;
    for (int run = 0; run < runs; run++) {
        json current = loaded;
        auto element = makeQueue(current, 500 + run);
        sendCommand(*element, current, same_capacity, 10.0);
        feedBatches(*element, 30, 10, 15);        // fewer messages than declared while it is simulated
        feedBatches(*element, 70, 15, 40);
        ASSERT_EQ(element->state(39.0).at("mode"), "steady_state") << run;
        sendCommand(*element, current, same_capacity, 1000.0);
        first_step += feedBatches(*element, 70, 1000, 1001).mean();
    }
    const double closed_form = (0.9 / 70) / 0.1;
    EXPECT_NEAR(first_step / runs, closed_form, 0.12 * closed_form);
}

TEST(SpreadArrivals, DumpAndRestore) {
    // Dumped in the middle of a step, during a flood on an element that came from its steady state: the restored
    // queue carries the stream, the rate it observed and the backlog, and gives the same delays and losses
    json description = kSteadyExponential;
    description["coupling_step"] = 1.0;
    description["max_backlog_seconds"] = 0.5;
    auto q = makeQueue(description, 41);
    feedBatches(*q, 70, 0, 50);
    sendCommand(*q, description, kFlood20, 50.0);
    feedBatches(*q, 70, 50, 55);
    feedBatches(*q, 30, 55, 56);                  // the first messages of the step at t = 55
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    auto rest_x = feedBatches(*q, 40, 55, 56), rest_y = feedBatches(*restored, 40, 55, 56);
    auto x = feedBatches(*q, 70, 56, 120), y = feedBatches(*restored, 70, 56, 120);
    EXPECT_GT(x.lost, 0u);
    EXPECT_EQ(rest_x.lost, rest_y.lost);
    EXPECT_EQ(x.lost, y.lost);
    ASSERT_EQ(rest_x.delays.size(), rest_y.delays.size());
    for (size_t i = 0; i < rest_x.delays.size(); i++) ASSERT_DOUBLE_EQ(rest_x.delays[i], rest_y.delays[i]) << i;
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

// ---------------------------------------------------------------------------------------------------------------------
// Pause of the servers
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/**
 * Plain reference of a queue whose servers pause: FIFO in front of identical servers, messages given in order of
 * arrival, followed in simulation time. During a pause nothing is served; a message in service when it starts is
 * finished after its end. The buffers hold what is in the element: the service left to do of every message present
 * plus that of the newcomer (seconds of work), or the number of messages present.
 */
struct PausedQueueReference {
    std::vector<std::pair<double, double>> pauses;  // [start, end), sorted
    size_t servers = 1;
    double max_work = std::numeric_limits<double>::infinity();
    size_t max_messages = 0;  // 0: no limit

    struct Accepted {
        double start, service, departure;
    };
    std::vector<Accepted> accepted = {};
    std::vector<double> free_at = {};

    /** Instant at which a server working from t on, outside the pauses, has worked for 'work' seconds. */
    double after(double t, double work) const {
        for (;;) {
            double next_start = std::numeric_limits<double>::infinity();
            bool in_pause = false;
            for (const auto& [start, end] : pauses) {
                if (t >= start && t < end) {
                    t = end;
                    in_pause = true;
                    break;
                }
                if (start > t) next_start = std::min(next_start, start);
            }
            if (in_pause) continue;
            if (!(work > 0)) return t;
            if (t + work <= next_start) return t + work;
            work -= next_start - t;
            t = next_start;
        }
    }

    /** Seconds worked by a server between a and b. */
    double worked(double a, double b) const {
        double seconds = b - a;
        for (const auto& [start, end] : pauses) seconds -= std::max(0.0, std::min(b, end) - std::max(a, start));
        return seconds;
    }

    /** Departure of a message arriving at 'arrival' with 'service' seconds of work, negative when it is lost. */
    double departure(double arrival, double service) {
        if (free_at.empty()) free_at.assign(servers, -std::numeric_limits<double>::infinity());
        size_t present = 0;
        double work = service;
        for (const auto& m : accepted) {
            if (m.departure <= arrival) continue;
            present++;
            work += m.service - (arrival > m.start ? worked(m.start, arrival) : 0.0);
        }
        if (max_messages > 0 && present >= max_messages) return -1.0;
        if (work > max_work * (1.0 + 1e-12)) return -1.0;
        const size_t k = static_cast<size_t>(std::min_element(free_at.begin(), free_at.end()) - free_at.begin());
        const double start = after(std::max(arrival, free_at[k]), 0.0);
        const double leaves = service > 0 ? after(start, service) : arrival;
        free_at[k] = leaves;
        accepted.push_back({start, service, leaves});
        return leaves;
    }
};

json withPause(json description, double start, double end) {
    description["pause"] = {{"start", start}, {"end", end}};
    return description;
}

/** Sends the message to the queue and to the reference and compares what they do with it. Returns the departure, negative when lost. */
double sameAsReference(QueueDelay& q, PausedQueueReference& reference, double arrival, double service, double propagation = 0.0) {
    TestInfo info(arrival);
    const bool lost = q.applyWithLoss(info);
    const double expected = reference.departure(arrival, service);
    EXPECT_EQ(lost, expected < 0) << "arrival " << arrival;
    if (lost || expected < 0) return -1.0;
    EXPECT_NEAR(info.time_received, expected + propagation, 1e-9) << "arrival " << arrival;
    return info.time_received - propagation;
}

// The link of the generated 4-bus network: 300-byte messages on 570 kbit/s, 54 of them per second, a buffer of 0.71 s
const double kBusService = 300 * 8.0 / 570000.0;
const json kBusLink = {{"type", "queue"}, {"link_rate_bps", 570000}, {"message_size_bytes", 300}};

}  // namespace

TEST(ServerPauses, TheClockOfTheServersStopsDuringAPause) {
    ServerPauses pauses;
    EXPECT_TRUE(pauses.empty());
    EXPECT_DOUBLE_EQ(pauses.before(50.0), 0.0);
    EXPECT_DOUBLE_EQ(pauses.after(50.0, 2.0), 52.0);
    pauses.add(25.0, 30.0);
    pauses.add(10.0, 20.0);   // kept sorted
    ASSERT_EQ(pauses.windows().size(), 2u);
    EXPECT_DOUBLE_EQ(pauses.windows().front().start, 10.0);
    // Time lost by the clock of the servers
    EXPECT_DOUBLE_EQ(pauses.before(9.0), 0.0);
    EXPECT_DOUBLE_EQ(pauses.before(10.0), 0.0);
    EXPECT_DOUBLE_EQ(pauses.before(14.0), 4.0);
    EXPECT_DOUBLE_EQ(pauses.before(20.0), 10.0);
    EXPECT_DOUBLE_EQ(pauses.before(27.0), 12.0);
    EXPECT_DOUBLE_EQ(pauses.before(40.0), 15.0);
    // Instant at which work is done: the pauses met on the way are added
    EXPECT_DOUBLE_EQ(pauses.after(8.0, 1.0), 9.0);
    EXPECT_DOUBLE_EQ(pauses.after(8.0, 2.0), 10.0);    // done as the pause starts
    EXPECT_DOUBLE_EQ(pauses.after(8.0, 3.0), 21.0);
    EXPECT_DOUBLE_EQ(pauses.after(14.0, 1.0), 21.0);   // from inside a pause
    EXPECT_DOUBLE_EQ(pauses.after(8.0, 8.0), 31.0);    // across both
    EXPECT_DOUBLE_EQ(pauses.after(20.0, 5.0), 25.0);
    EXPECT_DOUBLE_EQ(pauses.after(14.0, 0.0), 14.0);   // no work takes no time
    EXPECT_DOUBLE_EQ(pauses.after(35.0, 1.0), 36.0);
    // Back from the clock of the servers: the instant it stopped at is the start of the pause
    for (const double t : {5.0, 9.99, 20.5, 24.0, 31.0}) EXPECT_NEAR(pauses.simulationTime(t - pauses.before(t)), t, 1e-12) << t;
    EXPECT_DOUBLE_EQ(pauses.simulationTime(10.0), 10.0);
    EXPECT_DOUBLE_EQ(pauses.simulationTime(15.0), 25.0);
    EXPECT_EQ(pauses.at(9.0), nullptr);
    ASSERT_NE(pauses.at(10.0), nullptr);
    EXPECT_DOUBLE_EQ(pauses.at(26.0)->end, 30.0);
    EXPECT_EQ(pauses.at(20.0), nullptr);
    // A pause that is over for every message is taken out once a message has come after it; one ended early gives
    // up what it had left
    double lost = 0.0;
    EXPECT_FALSE(pauses.takeOutBefore(20.0, lost));
    EXPECT_DOUBLE_EQ(pauses.serverTime(21.0, 21.0), 11.0);
    EXPECT_FALSE(pauses.takeOutBefore(19.0, lost));
    EXPECT_TRUE(pauses.takeOutBefore(20.0, lost));
    EXPECT_DOUBLE_EQ(lost, 10.0);
    EXPECT_DOUBLE_EQ(pauses.before(40.0), 5.0);
    pauses.endAt(27.0);
    EXPECT_DOUBLE_EQ(pauses.before(40.0), 2.0);
    pauses.add(27.0, 28.0);   // touches the one that is there: one window
    EXPECT_EQ(pauses.windows().size(), 1u);
    EXPECT_DOUBLE_EQ(pauses.before(40.0), 3.0);
    pauses.endAt(20.0);       // before it started: nothing left
    EXPECT_TRUE(pauses.empty());
    // Where a message stands in the clock of the servers: at its own instant less the pauses, where the clock stopped
    // for one that meets a pause, and never before that for one that comes after
    pauses.add(10.0, 20.0);
    pauses.add(25.0, 30.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(8.0, 8.0), 8.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(13.0, 13.0), 10.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(10.0, 10.0), 10.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(22.0, 22.0), 12.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(9.0, 9.0), 9.0);      // out of order: before the pause
    EXPECT_DOUBLE_EQ(pauses.serverTime(27.0, 27.0), 15.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(31.0, 31.0), 16.0);
    EXPECT_DOUBLE_EQ(pauses.serverTimeFrom(8.0), 8.0);       // the history of the servers needed from there on
    EXPECT_DOUBLE_EQ(pauses.serverTimeFrom(18.0), 10.0);
    EXPECT_DOUBLE_EQ(pauses.serverTimeFrom(40.0), 25.0);
    pauses.endAt(0.0);
    // With arrivals spread over the step the schedule runs ahead of or behind the instants at which the messages
    // meet the pause: the pause starts in it where it stood for the first message that met the pause (0.3 s ahead),
    // and ends where it stood for the first one that came after (0.1 s ahead)
    pauses.add(10.0, 20.0);
    EXPECT_DOUBLE_EQ(pauses.serverTime(9.9, 9.7), 9.9);
    EXPECT_DOUBLE_EQ(pauses.serverTime(10.4, 10.1), 10.3);
    EXPECT_DOUBLE_EQ(pauses.serverTime(15.0, 15.5), 10.3);   // every message that meets the pause, whatever its own instant
    EXPECT_DOUBLE_EQ(pauses.serverTimeFrom(19.0), 10.3);
    EXPECT_DOUBLE_EQ(pauses.serverTimeFrom(50.0), 10.3);     // until a message has come after the pause
    double length = 0.0;
    EXPECT_FALSE(pauses.takeOutBefore(25.0, length));
    EXPECT_DOUBLE_EQ(pauses.serverTime(20.6, 20.5), 10.3 + 0.5);
    EXPECT_NEAR(pauses.serverTime(20.4, 20.7), 10.6, 1e-12);
    EXPECT_DOUBLE_EQ(pauses.serverTime(20.0, 20.7), 10.3);   // not ahead of what was held
    EXPECT_NEAR(pauses.serverTimeFrom(50.0), 50.0 - 9.8, 1e-12);
    EXPECT_FALSE(pauses.takeOutBefore(19.0, length));
    EXPECT_TRUE(pauses.takeOutBefore(20.0, length));
    EXPECT_NEAR(length, 9.8, 1e-12);                         // what the clock of the servers lost
    EXPECT_TRUE(pauses.empty());
    // Survives the archive
    pauses.add(3.0, 4.5);
    const auto restored = loadFromString<ServerPauses>(saveToString(pauses));
    EXPECT_DOUBLE_EQ(restored.before(10.0), 1.5);
}

TEST(ServerPauses, ScheduleAndRankedInstantsMoveWithTheClock) {
    // 70 chunks of busy periods and of instants, moved by 12.5 s: the same answers 12.5 s later
    ServerSchedule schedule, moved;
    RankedTimes ranked, moved_ranked;
    ServerSchedule::Fragments f;
    Rng rng(3);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::vector<double> instants;
    for (int i = 0; i < 70 * 256; i++) {
        const double t = i * 0.01 + 5.0 * uniform(rng);
        instants.push_back(t);
        for (auto* s : {&schedule, &moved}) {
            s->plan(t, 0.004, f);
            s->commit(f);
        }
        ranked.insert(t);
        moved_ranked.insert(t);
    }
    ranked.forgetUpTo(40.0);
    moved_ranked.forgetUpTo(40.0);
    moved.shift(12.5);
    moved_ranked.shift(12.5);
    EXPECT_EQ(moved.periods(), schedule.periods());
    EXPECT_DOUBLE_EQ(moved.busyUntil(), schedule.busyUntil() + 12.5);
    ServerSchedule::Fragments g;
    for (int i = 0; i < 3000; i++) {
        const double t = 40.0 + 150.0 * uniform(rng), service = 0.02 * uniform(rng);
        ASSERT_NEAR(moved.plan(t + 12.5, service, g, nullptr, i % 2), schedule.plan(t, service, f, nullptr, i % 2) + 12.5, 1e-9) << i;
        ASSERT_EQ(g.size(), f.size()) << i;
        ASSERT_EQ(moved_ranked.countUpTo(t + 12.5), ranked.countUpTo(t)) << i;
        if (i % 3 == 0) {
            schedule.commit(f);
            moved.commit(g);
            ranked.insert(t);
            moved_ranked.insert(t + 12.5);
        }
    }
}

TEST(ServerPauses, AFloodKeepsArrivingWhileTheServerIsPaused) {
    // 80 % of the capacity: no backlog while the server works. Paused from t = 10 to t = 15 it serves nothing and
    // the backlog grows by 0.8 s per second, up to the buffer of 3 s; then it drains by 0.2 s per second. A pause
    // that starts and ends inside a step of the integration is followed within that step
    for (const double start : {10.0, 10.004}) {
        const double tolerance = start == 10.0 ? 1e-9 : 0.8 * 0.01;
        ServerPauses pauses;
        pauses.add(start, start + 5.0);
        FluidBacklog backlog(TimeFunction(0.8), 0.0, 0.01, 3.0);
        EXPECT_DOUBLE_EQ(backlog.at(10.0, pauses), 0.0);
        EXPECT_NEAR(backlog.at(start + 1.0, pauses), 0.8, tolerance);
        EXPECT_NEAR(backlog.at(start + 3.0, pauses), 2.4, tolerance);
        EXPECT_NEAR(backlog.at(start + 4.5, pauses), 3.0, tolerance);
        EXPECT_NEAR(backlog.at(start + 5.0, pauses), 3.0, tolerance);
        EXPECT_NEAR(backlog.at(start + 5.5, pauses), 2.9, tolerance);
        // Once it is integrated past the pause it can be asked without it
        EXPECT_NEAR(backlog.at(start + 10.0), 2.0, tolerance);
        EXPECT_NEAR(backlog.at(31.0), 0.0, tolerance);
    }
    // Without a pause the integration is the same, to the last bit
    FluidBacklog plain(TimeFunction::hold({5.0, 9.0}, {0.3, 1.7, 0.3}), 0.0, 0.01, 2.0), none(TimeFunction::hold({5.0, 9.0}, {0.3, 1.7, 0.3}), 0.0, 0.01, 2.0);
    const ServerPauses no_pause;
    for (int i = 0; i < 2000; i++) ASSERT_EQ(plain.at(i * 0.0073), none.at(i * 0.0073, no_pause));
    EXPECT_NEAR(plain.at(9.0), 2.0, 1e-9);
}

TEST(QueuePause, HoldsWhatFitsInTheBufferAndDeliversItFromTheEnd) {
    // A pause of 10 s on the 4-bus link. 0.71 s of work is 168 messages: the buffer fills in about three seconds, the
    // rest of the pause is lost, and what was held leaves within 0.71 s of the end, in order
    for (const char* buffer : {"max_backlog_seconds", "max_queue_bytes", "max_queue_messages"}) {
        json description = withPause(kBusLink, 100.0, 110.0);
        PausedQueueReference reference{{{100.0, 110.0}}};
        if (std::string(buffer) == "max_backlog_seconds") {
            description[buffer] = 0.71;
            reference.max_work = 0.71;
        } else if (std::string(buffer) == "max_queue_bytes") {
            description[buffer] = 0.71 * 570000 / 8;
            reference.max_work = 0.71;
        } else {
            description[buffer] = 168;
            reference.max_messages = 168;
        }
        auto q = makeQueue(description);
        int held = 0, lost_in_pause = 0;   // lost from the start of the pause on
        double first_loss = 0.0, previous = 0.0, last_held = 0.0;
        for (int i = 0; i < 54 * 30; i++) {
            const double t = 90.0 + i / 54.0;
            const double departure = sameAsReference(*q, reference, t, kBusService);
            if (t < 100.0) {
                ASSERT_NEAR(departure, t + kBusService, 1e-9) << buffer;
                continue;
            }
            if (departure < 0) {
                if (lost_in_pause++ == 0) first_loss = t;
                continue;
            }
            ASSERT_GE(departure, 110.0) << buffer << " " << t;   // nothing leaves during the pause
            ASSERT_GT(departure, previous) << buffer << " " << t;
            previous = departure;
            if (t < 110.0) {
                held++;
                last_held = departure;
            }
        }
        EXPECT_EQ(held, 168) << buffer;
        EXPECT_EQ(lost_in_pause, 540 - 168 + 1) << buffer;   // and the one that arrives at the end, when the buffer is still full
        EXPECT_NEAR(first_loss, 100.0 + 168 / 54.0, 1e-9) << buffer;       // after 3.1 s
        EXPECT_NEAR(last_held, 110.0 + 168 * kBusService, 1e-9) << buffer;  // 0.707 s after the end
        EXPECT_NEAR(delayAt(*q, 121.0), kBusService, 1e-9) << buffer;
    }
}

TEST(QueuePause, TheWaitForTheEndIsNotWork) {
    // A buffer of 0.71 s and a pause of 10 s: a lone message that arrives at its first instant is kept, and so are the
    // 167 that follow it; the buffer is then full until the first of them has left
    json description = withPause(kBusLink, 100.0, 110.0);
    description["max_backlog_seconds"] = 0.71;
    auto q = makeQueue(description);
    bool lost = true;
    EXPECT_NEAR(100.0 + delayAt(*q, 100.0, &lost), 110.0 + kBusService, 1e-9);
    EXPECT_FALSE(lost);
    for (int i = 1; i < 168; i++) {
        EXPECT_NEAR(100.5 + delayAt(*q, 100.5, &lost), 110.0 + (i + 1) * kBusService, 1e-9) << i;
        EXPECT_FALSE(lost) << i;
    }
    delayAt(*q, 109.0, &lost);
    EXPECT_TRUE(lost);
    delayAt(*q, 110.0, &lost);   // the pause is over, the buffer is still full
    EXPECT_TRUE(lost);
    EXPECT_NEAR(110.01 + delayAt(*q, 110.01, &lost), 110.0 + 169 * kBusService, 1e-9);   // two have left: one fits
    EXPECT_FALSE(lost);
}

TEST(QueuePause, AMessageInServiceIsFinishedAfterTheEnd) {
    // 10 ms per message. A batch of 50 arrives 0.195 s before the pause: 19 leave before it, the 20th has 5 ms of its
    // service left when the pause starts and takes them at the end, the others follow
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}};
    auto q = makeQueue(withPause(link, 10.0, 15.0));
    PausedQueueReference reference{{{10.0, 15.0}}};
    for (int i = 0; i < 50; i++) {
        const double departure = sameAsReference(*q, reference, 9.805, 0.01, 0.005);
        if (i < 19) EXPECT_NEAR(departure, 9.805 + 0.01 * (i + 1), 1e-9) << i;
        else EXPECT_NEAR(departure, 15.0 + 0.005 + 0.01 * (i - 19), 1e-9) << i;
    }
    // A message whose service ends at the very instant the pause starts has left
    auto exact = makeQueue(withPause(link, 10.0, 15.0));
    EXPECT_NEAR(9.99 + delayAt(*exact, 9.99), 10.0 + 0.005, 1e-9);
    EXPECT_NEAR(10.0 + delayAt(*exact, 10.0), 15.01 + 0.005, 1e-9);   // one that arrives at that instant is held
    EXPECT_NEAR(15.0 + delayAt(*exact, 15.0), 15.02 + 0.005, 1e-9);   // one that arrives at the end is served behind it
}

TEST(QueuePause, APauseShorterThanAService) {
    // One second of service, 0.3 s of pause in the middle of it
    const json slow = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 1.0}}}};
    auto q = makeQueue(withPause(slow, 10.2, 10.5));
    PausedQueueReference reference{{{10.2, 10.5}}};
    EXPECT_NEAR(sameAsReference(*q, reference, 10.0, 1.0), 11.3, 1e-9);
    EXPECT_NEAR(sameAsReference(*q, reference, 10.3, 1.0), 12.3, 1e-9);   // arrived during the pause, behind the first
    EXPECT_NEAR(sameAsReference(*q, reference, 12.5, 1.0), 13.5, 1e-9);
}

TEST(QueuePause, SeveralServersPauseTogether) {
    // Three servers of 30 ms, 80 messages per second (utilisation 0.8), a pause of 2 s and a buffer of 60 messages
    json description = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.03}}}, {"servers", 3}, {"max_queue_messages", 60}};
    auto q = makeQueue(withPause(description, 20.0, 22.0));
    PausedQueueReference reference{{{20.0, 22.0}}, 3};
    reference.max_messages = 60;
    const auto arrivals = poissonArrivals(80.0, 4000, 11);
    int lost = 0, delivered_in_pause = 0;
    for (double t : arrivals) {
        const double departure = sameAsReference(*q, reference, t, 0.03);
        lost += departure < 0;
        delivered_in_pause += departure >= 20.0 && departure < 22.0;
    }
    EXPECT_EQ(delivered_in_pause, 0);
    EXPECT_GT(lost, 50);   // about 160 messages arrive during the pause, the buffer keeps 60
    EXPECT_EQ(q->state(60.0).at("servers"), 3);
}

TEST(QueuePause, OutOfOrderArrivalsAreServedInTheIdleTimeOutsideThePause) {
    // Two sources, the second one 0.4 s behind: the element processes their messages in emission order, so half of
    // them arrive out of order, around a pause of 3 s. The reference is the plain schedule of the element with the
    // pause reserved as a busy period: a message is served in the idle time left after its arrival
    Rng rng(5);
    std::exponential_distribution<double> gap(60.0);
    auto q = makeQueue(withPause({{"type", "queue"}, {"service_time", {{"type", "uniform"}, {"min", 0.002}, {"max", 0.02}}}}, 30.0, 33.0), 9);
    Rng same_draws(9);  // the queue draws its service times from the stream seeded this way
    ReferenceSchedule reference;
    ServerSchedule::Fragments fragments;
    reference.plan(30.0, 3.0, fragments);
    reference.commit(fragments);
    double t = 20.0;
    int held = 0;
    for (int i = 0; i < 2000; i++) {
        t += gap(rng);
        const double arrival = i % 2 ? t + 0.4 : t;
        TestInfo info(arrival, t);
        ASSERT_FALSE(q->applyWithLoss(info));
        const double service = ShiftedDistribution::fromJson({{"type", "uniform"}, {"min", 0.002}, {"max", 0.02}}).sample(same_draws, arrival);
        const double expected = reference.plan(arrival, service, fragments);
        reference.commit(fragments);
        ASSERT_NEAR(info.time_received, expected, 1e-9) << i << " arrival " << arrival;
        ASSERT_FALSE(info.time_received > 30.0 && info.time_received < 33.0) << i;
        held += arrival >= 30.0 && arrival < 33.0;
    }
    EXPECT_GT(held, 150);
}

TEST(QueuePause, AMessageProcessedBeforeThePauseWasKnownKeepsItsDeliveryTime) {
    // A batch of 100 messages (1 s of work) at t = 9.5, then a pause from t = 10 sent at t = 9.8: the delivery times
    // already given cannot move. The work that was left at t = 10 is still ahead of what arrives during the pause
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    json description = link;
    auto q = makeQueue(description);
    for (int i = 0; i < 100; i++) EXPECT_NEAR(9.5 + delayAt(*q, 9.5), 9.5 + 0.01 * (i + 1), 1e-9);
    json command = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 10.0}, {"end", 12.0}}}};
    ASSERT_TRUE(q->reconfigure(command, description, 9.8, true));
    EXPECT_NEAR(11.0 + delayAt(*q, 11.0), 12.0 + 0.5 + 0.01, 1e-9);
}

TEST(QueuePause, RelativeTimesCountFromTheCommand) {
    // "in 2 s, for 3 s", sent at t = 40 to a queue that exists, and written in the description of a queue made at t = 40
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    auto q = makeQueue(link);
    json command = {{"type", "queue"}, {"update", true}, {"relative_times", true}, {"pause", {{"start", 2.0}, {"end", 5.0}}}};
    ASSERT_TRUE(q->reconfigure(command, link, 40.0, true));
    EXPECT_EQ(command.at("pause"), json({{"start", 42.0}, {"end", 45.0}}));
    json described = link;
    described["relative_times"] = true;
    described["pause"] = {{"start", 2.0}, {"end", 5.0}};
    auto made = makeQueue(described, 1, 40.0);
    for (auto* queue : {q.get(), made.get()}) {
        EXPECT_NEAR(delayAt(*queue, 41.0), 0.01, 1e-9);
        EXPECT_NEAR(43.0 + delayAt(*queue, 43.0), 45.01, 1e-9);
        EXPECT_EQ(queue->state(43.0).at("paused_until"), 45.0);
        EXPECT_FALSE(queue->state(45.0).contains("paused_until"));
    }
}

TEST(QueuePause, AFloodThatGoesOnFillsTheBufferAndIsServedFirst) {
    // A background load of 80 % of the capacity makes no backlog while the server works. During the pause from
    // t = 20 to t = 25 it keeps arriving: 0.8 s of work per second, up to the buffer of 3 s
    json description = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}, {"background_load", 0.8}};
    auto q = makeQueue(withPause(description, 20.0, 25.0));
    bool lost = true;
    EXPECT_NEAR(delayAt(*q, 19.0, &lost), 0.01, 1e-9);
    // A message of t = 22 waits for the end of the pause, then for the 1.6 s of the flood that were there before it
    EXPECT_NEAR(22.0 + delayAt(*q, 22.0, &lost), 25.0 + 1.6 + 0.01, 1e-9);
    EXPECT_FALSE(lost);
    EXPECT_NEAR(q->state(22.0).at("background_backlog_seconds").get<double>(), 1.6, 1e-9);
    delayAt(*q, 24.0, &lost);   // the flood has filled the buffer at t = 23.75
    EXPECT_TRUE(lost);
    delayAt(*q, 25.0, &lost);   // the pause ends while the flood is still in force: the buffer empties by 0.2 s per second
    EXPECT_TRUE(lost);
    EXPECT_NEAR(30.0 + delayAt(*q, 30.0, &lost), 30.0 + 2.0 + 0.01, 1e-9);
    EXPECT_FALSE(lost);
    EXPECT_NEAR(delayAt(*q, 41.0, &lost), 0.01, 1e-9);
}

TEST(QueuePause, EndedEarlyTheQueueIsServedFromThatInstant) {
    // Paused from t = 20 to t = 30. Three messages are held, then the pause is taken out of the description at t = 24:
    // what arrives from then on is served behind the three, from t = 24. The three keep the delivery time they were
    // given, which cannot move.
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    json description = withPause(link, 20.0, 30.0);
    auto q = makeQueue(description);
    for (int i = 0; i < 3; i++) EXPECT_NEAR(22.0 + delayAt(*q, 22.0), 30.0 + 0.01 * (i + 1), 1e-9);
    EXPECT_EQ(q->state(23.0).at("paused_until"), 30.0);
    json command = {{"type", "queue"}, {"update", true}, {"pause", nullptr}};
    ASSERT_TRUE(q->reconfigure(command, description, 24.0, true));
    EXPECT_EQ(command, link);
    EXPECT_FALSE(q->state(24.0).contains("paused_until"));
    EXPECT_NEAR(q->state(24.0).at("busy_until").get<double>(), 24.03, 1e-9);
    EXPECT_NEAR(24.0 + delayAt(*q, 24.0), 24.04, 1e-9);
    EXPECT_NEAR(24.5 + delayAt(*q, 24.5), 24.51, 1e-9);
    // A pause that has not started is given up altogether; one that is replaced ends where the new one starts
    json later = withPause(link, 50.0, 60.0);
    auto r = makeQueue(later);
    json replace = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 52.0}, {"end", 53.0}}}};
    ASSERT_TRUE(r->reconfigure(replace, later, 40.0, true));
    EXPECT_NEAR(delayAt(*r, 51.0), 0.01, 1e-9);
    EXPECT_NEAR(52.5 + delayAt(*r, 52.5), 53.01, 1e-9);
    EXPECT_NEAR(delayAt(*r, 54.0), 0.01, 1e-9);
    json give_up = {{"type", "queue"}, {"update", true}, {"pause", nullptr}};
    auto g = makeQueue(later);
    ASSERT_TRUE(g->reconfigure(give_up, later, 40.0, true));
    EXPECT_NEAR(delayAt(*g, 55.0), 0.01, 1e-9);
}

TEST(QueuePause, AfterThePauseTheQueueIsThatOfAQueueWithoutOne) {
    // The same messages through a queue with a pause from t = 20 to t = 23 and through one without: once what was
    // held has left, the delays are the same, and the queue with the pause keeps nothing of it
    const json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_queue_messages", 400}};
    auto paused = makeQueue(withPause(description, 20.0, 23.0), 7), plain = makeQueue(description, 7);
    const auto arrivals = poissonArrivals(70.0, 7000, 12);
    size_t same = 0, after = 0;
    for (double t : arrivals) {
        TestInfo x(t), y(t);
        const bool lost_x = paused->applyWithLoss(x), lost_y = plain->applyWithLoss(y);
        if (t < 20.0 - 1.0) {
            ASSERT_EQ(x.time_received, y.time_received) << t;   // not a bit of difference before the pause
        } else if (t > 60.0) {
            after++;
            ASSERT_FALSE(lost_x || lost_y);
            same += std::abs(x.time_received - y.time_received) < 1e-9;
        }
    }
    EXPECT_GT(after, 2000u);
    EXPECT_EQ(same, after);
    EXPECT_FALSE(paused->state(90.0).contains("background_backlog_seconds"));
    EXPECT_EQ(paused->state(90.0).at("served"), plain->state(90.0).at("served"));
    EXPECT_LE(paused->historySize(), plain->historySize() + 8);
}

TEST(QueuePause, HistoryStaysBoundedDuringALongPause) {
    // 1000 messages per second for 100 s, a pause of 60 s in the middle and a buffer of 500 messages: the queue keeps
    // what it holds and about one step of history, not the minute of the pause
    auto q = makeQueue(withPause({{"type", "queue"}, {"link_rate_bps", 1e6}, {"message_size_bytes", 60}, {"max_queue_messages", 500}}, 20.0, 80.0));
    size_t largest = 0;
    for (int i = 0; i < 100000; i++) {
        TestInfo info(i * 0.001);
        q->applyWithLoss(info);
        largest = std::max(largest, q->historySize());
    }
    EXPECT_LE(largest, 2500u);
    EXPECT_EQ(q->dropped(), 60000u - 500u + 1u);   // and the one that arrives at the end, before any has left
}

TEST(QueuePause, ForgettingHistoryNeverChangesAResult) {
    // Out-of-order arrivals around two pauses, with a short and with a long history window
    json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"max_queue_messages", 300}};
    json pruned = withPause(description, 10.0, 12.0), kept = pruned;
    kept["history_window"] = 1e6;
    auto a = makeQueue(pruned), b = makeQueue(kept);
    json second = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 14.0}, {"end", 14.5}}}};
    Rng rng(4);
    std::uniform_real_distribution<double> jitter(0.0, 0.3);
    for (int i = 0; i < 40000; i++) {
        const double sent = i * 0.001, arrival = sent + jitter(rng);
        if (i == 13000) {
            json for_a = second, for_b = second;
            ASSERT_TRUE(a->reconfigure(for_a, pruned, sent, true));
            ASSERT_TRUE(b->reconfigure(for_b, kept, sent, true));
        }
        TestInfo x(arrival, sent), y(arrival, 0.0);   // b never learns that time has moved on: it forgets nothing
        ASSERT_EQ(a->applyWithLoss(x), b->applyWithLoss(y)) << i;
        ASSERT_NEAR(x.time_received, y.time_received, 1e-9) << i;
    }
    EXPECT_GT(a->dropped(), 0u);
    EXPECT_LT(a->historySize(), b->historySize() / 4);
}

TEST(QueuePause, DumpAndRestoreInTheMiddleContinuesIdentically) {
    // Dumped at t = 14, in the middle of a pause, with a flood in force, messages held and a buffer that fills
    json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"servers", 1}, {"max_queue_messages", 150},
                        {"background_load", {{"type", "hold"}, {"times", {12.0, 18.0}}, {"values", {0.0, 0.5, 0.0}}}}};
    auto q = makeQueue(withPause(description, 11.0, 17.0), 5);
    for (int i = 0; i < 700; i++) delayAt(*q, i * 0.02);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    EXPECT_EQ(q->state(14.0), restored->state(14.0));
    for (int i = 700; i < 2500; i++) {
        TestInfo x(i * 0.02), y(i * 0.02);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_GT(q->dropped(), 0u);   // 300 messages arrive during the pause, the buffer keeps 150
    EXPECT_EQ(q->state(60.0), restored->state(60.0));
}

TEST(QueuePause, WithSpreadArrivalsItIsMetWhereTheMessageMeetsAContingency) {
    // The 4-bus link with arrivals spread over the step, paused from t = 100 to t = 110. The messages sent at t stand
    // for the step that ends at t, each at its own instant of that step: those sent at t = 100 pass, those sent from
    // t = 101 on are held until 0.71 s of work is there, which takes 3.1 s, the others are lost, and so is the first
    // one that comes after the end. Whatever the place of a message in the stream of the element.
    for (uint64_t seed = 1; seed <= 20; seed++) {
        json description = kBusLink;
        description["coupling_step"] = 1.0;
        description["max_backlog_seconds"] = 0.71;
        auto q = makeQueue(description, seed);
        EXPECT_EQ(feedBatches(*q, 54, 0, 100).lost, 0u);
        json command = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 100.0}, {"end", 110.0}}}};
        ASSERT_TRUE(q->reconfigure(command, description, 100.0, true));
        const auto passing = feedBatches(*q, 54, 100, 101);
        EXPECT_EQ(passing.lost, 0u) << seed;
        EXPECT_LT(passing.largest, 0.1) << seed;
        const auto held = feedBatches(*q, 54, 101, 104);
        EXPECT_EQ(held.lost, 0u) << seed;
        const auto filling = feedBatches(*q, 54, 104, 105);
        EXPECT_NEAR(static_cast<double>(filling.sent - filling.lost), 6.0, 2.0) << seed;   // 168 with the three steps before
        const auto full = feedBatches(*q, 54, 105, 111);
        EXPECT_EQ(full.lost, full.sent) << seed;
        // A held message waits for the end from the instant at which it met the pause, then for the work ahead of it
        for (size_t i = 0; i < held.delays.size(); i++) {
            const double sent = 101.0 + static_cast<double>(i / 54), met = sent - 1.0 + static_cast<double>(i % 54) / 54.0;
            ASSERT_NEAR(sent + held.delays[i], sent + (110.0 - met) + static_cast<double>(i + 1) * kBusService, 3 * kBusService) << seed << " " << i;
            ASSERT_GE(sent + held.delays[i], 110.0) << seed << " " << i;
        }
        const auto resuming = feedBatches(*q, 54, 111, 112);
        EXPECT_LE(resuming.lost, 2u) << seed;
        EXPECT_LE(resuming.largest, 0.71 + 1e-9) << seed;
        const auto after = feedBatches(*q, 54, 112, 200);
        EXPECT_EQ(after.lost, 0u) << seed;
        EXPECT_LT(after.mean(), 2 * kBusService) << seed;
        EXPECT_FALSE(q->state(199.0).contains("paused_until"));
    }
}

TEST(QueuePause, ASteadyStateElementIsSimulatedUntilWhatWasHeldHasLeft) {
    // 54 messages per second declared on the 4-bus link, in batches and with arrivals spread over the step
    for (const bool spread : {false, true}) {
        json description = kBusLink;
        description["offered_messages_per_second"] = 54;
        description["max_backlog_seconds"] = 0.71;
        if (spread) description["coupling_step"] = 1.0;
        auto q = makeQueue(description, 3);
        const auto before = feedBatches(*q, 54, 0, 100);
        EXPECT_EQ(q->state(99.0).at("mode"), "steady_state");
        // Sent at t = 95 for t = 100: simulated from the command on
        auto r = makeQueue(description, 3);
        json later = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 100.0}, {"end", 110.0}}}};
        ASSERT_TRUE(r->reconfigure(later, description, 95.0, true));
        EXPECT_EQ(r->state(95.0).at("mode"), "simulated");

        json command = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 100.0}, {"end", 110.0}}}};
        ASSERT_TRUE(q->reconfigure(command, description, 100.0, true));
        EXPECT_EQ(q->state(100.0).at("mode"), "simulated");
        const auto during = feedBatches(*q, 54, spread ? 101 : 100, spread ? 111 : 110);
        EXPECT_NEAR(static_cast<double>(during.sent - during.lost), 168.0, 2.0) << spread;
        for (double delay : during.delays) ASSERT_GT(delay, 6.0) << spread;   // held from the first 3.1 s to the end
        EXPECT_EQ(q->state(110.5).at("mode"), "simulated");                   // what was held is leaving
        feedBatches(*q, 54, spread ? 111 : 110, 113);
        const auto after = feedBatches(*q, 54, 113, 213);
        EXPECT_EQ(q->state(212.0).at("mode"), "steady_state") << spread;
        EXPECT_EQ(after.lost, 0u);
        EXPECT_NEAR(after.mean(), before.mean(), 0.05 * before.mean()) << spread;
        EXPECT_EQ(q->historySize(), 0u) << spread;                            // nothing is kept in steady state
        EXPECT_FALSE(q->state(212.0).contains("background_backlog_seconds"));
    }
}

TEST(QueuePause, DumpAndRestoreWithSpreadArrivals) {
    // Dumped in the middle of a step and of a pause, on an element that came from its steady state
    json description = kBusLink;
    description["offered_messages_per_second"] = 54;
    description["max_backlog_seconds"] = 0.71;
    description["coupling_step"] = 1.0;
    auto q = makeQueue(description, 8);
    feedBatches(*q, 54, 0, 50);
    json command = {{"type", "queue"}, {"update", true}, {"pause", {{"start", 50.0}, {"end", 56.0}}}};
    ASSERT_TRUE(q->reconfigure(command, description, 50.0, true));
    feedBatches(*q, 54, 50, 52);
    feedBatches(*q, 20, 52, 53);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    const auto rest_x = feedBatches(*q, 34, 52, 53), rest_y = feedBatches(*restored, 34, 52, 53);
    const auto x = feedBatches(*q, 54, 53, 120), y = feedBatches(*restored, 54, 53, 120);
    EXPECT_GT(x.lost, 0u);
    EXPECT_EQ(rest_x.lost, rest_y.lost);
    EXPECT_EQ(x.lost, y.lost);
    ASSERT_EQ(rest_x.delays, rest_y.delays);
    ASSERT_EQ(x.delays, y.delays);
    EXPECT_EQ(q->state(119.0), restored->state(119.0));
}

TEST(QueuePause, InvalidPausesAreRefusedWithWhatToWrite) {
    const auto refusal = [](json pause) -> std::string {
        try {
            json description = kBusLink;
            description["pause"] = std::move(pause);
            makeQueue(description);
        } catch (const std::invalid_argument& e) {
            return e.what();
        }
        return "";
    };
    for (const json& wrong : {json(5.0), json{{"start", 10.0}}, json{{"start", 10.0}, {"end", 10.0}}, json{{"start", 12.0}, {"end", 10.0}},
                              json{{"start", "now"}, {"end", 10.0}}, json{{"start", 1.0}, {"end", 2.0}, {"duration", 1.0}}}) {
        EXPECT_NE(refusal(wrong).find("'pause' takes {\"start\": t0, \"end\": t1}"), std::string::npos) << wrong.dump() << ": " << refusal(wrong);
    }
    EXPECT_EQ(refusal({{"start", 10.0}, {"end", 10.5}}), "");
}

// ---------------------------------------------------------------------------------------------------------------------
// Messages held while the servers pause (DelayFunction::setHolding)
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/** What became of a message: lost, or delivered at 'time'. */
struct Outcome {
    bool lost = false;
    double time = std::numeric_limits<double>::quiet_NaN();
    bool held = false;
};

/** A message that reaches the queue at 'arrival' and was sent at 'sent'. */
struct Arrival {
    double arrival;
    double sent;
};

/** A command that reaches the queue at 'at'. */
struct TimedCommand {
    double at;
    json command;
};

json stall(double duration, double delay = 0.0) {
    json command = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", duration}};
    if (delay > 0) command["delay"] = delay;
    return command;
}

const json kClearPattern = {{"type", "pattern"}, {"pattern", "clear"}};

/** How the owner of a queue that holds comes back for what it holds. */
enum class Owner {
    None,    // holding off
    OnTime,  // at nextRelease() and after every command, as an element does
    Late,    // only once every message has been sent
};

/**
 * The messages through a queue made from 'description', each command sent before the first message sent at or after
 * its time. A held message gets the time the queue gives it when it lets it go. 'held' counts the messages held.
 */
/** A pause that a reference queue knows from 'at' on (QueueDelay::pauseFromStart()). */
struct KnownPause {
    double at;
    double start;
    double end;
};

std::vector<Outcome> runQueue(const json& description, uint64_t seed, const std::vector<TimedCommand>& commands, const std::vector<Arrival>& arrivals,
                              Owner owner, size_t* held_count = nullptr, const std::vector<KnownPause>& pauses = {}, json* state_at_end = nullptr) {
    auto q = makeQueue(description, seed);
    size_t next_pause = 0;
    json config = description;
    if (owner != Owner::None) { EXPECT_TRUE(q->setHolding(true)); }
    std::vector<Outcome> outcomes(arrivals.size());
    std::vector<size_t> held;  // the messages held, in the order they were held
    std::vector<DelayFunction::Released> released;
    const auto collect = [&](double now) {
        released.clear();
        q->release(now, released);
        std::vector<char> gone(held.size(), 0);
        for (const auto& r : released) {
            EXPECT_LT(r.index, held.size());
            if (r.index >= held.size()) continue;
            EXPECT_FALSE(gone[r.index]) << "released twice";
            gone[r.index] = 1;
            if (r.lost) {
                outcomes[held[r.index]].lost = true;
                continue;
            }
            outcomes[held[r.index]].time = r.time_received;
            EXPECT_GE(r.time_received, arrivals[held[r.index]].arrival);  // never before it reaches the queue
            if (owner == Owner::OnTime) { EXPECT_GE(r.time_received, now); }
        }
        size_t kept = 0;
        for (size_t i = 0; i < held.size(); i++)
            if (!gone[i]) held[kept++] = held[i];
        held.resize(kept);
        EXPECT_EQ(q->held(), held.size());
    };
    size_t next_command = 0;
    for (size_t i = 0; i < arrivals.size(); i++) {
        const double sent = arrivals[i].sent;
        // The releases due and the commands up to the send time, in the order of their times; at one time the command
        // first, as at an element, where the command of a scenario is an event made before anything is held
        for (int guard = 0; guard < 100000; guard++) {
            const double release_at = owner == Owner::OnTime ? q->nextRelease() : std::numeric_limits<double>::infinity();
            const bool command_due = next_command < commands.size() && commands[next_command].at <= sent;
            if (command_due && commands[next_command].at <= release_at) {
                json command = commands[next_command].command;
                const double at = commands[next_command].at;
                EXPECT_TRUE(q->reconfigure(command, config, at, true));
                config = command;
                next_command++;
                if (owner == Owner::OnTime) collect(at);  // what it holds may wait for something else now
            } else if (release_at <= sent) {
                // Nothing leaves before the end of the pause it waits for, not even just before it
                released.clear();
                q->release(std::nextafter(release_at, -std::numeric_limits<double>::infinity()), released);
                EXPECT_TRUE(released.empty()) << "released before the end of its pause";
                collect(release_at);
            } else {
                break;
            }
        }
        for (; next_pause < pauses.size() && pauses[next_pause].at <= sent; next_pause++)
            q->pauseFromStart(pauses[next_pause].start, pauses[next_pause].end, pauses[next_pause].at);  // a reference
        TestInfo info(arrivals[i].arrival, sent);
        const double before = info.time_received;
        const bool lost = q->applyWithLoss(info);
        if (lost && q->wasHeld()) {
            EXPECT_EQ(info.time_received, before);
            held.push_back(i);
            outcomes[i].held = true;
            if (held_count) ++*held_count;
        } else if (lost) {
            outcomes[i].lost = true;
        } else {
            outcomes[i].time = info.time_received;
        }
        EXPECT_FALSE(q->wasHeld());  // read once
    }
    collect(std::numeric_limits<double>::max());
    EXPECT_TRUE(held.empty());
    EXPECT_EQ(q->nextRelease(), std::numeric_limits<double>::infinity());
    if (state_at_end) *state_at_end = q->state(arrivals.empty() ? 0.0 : arrivals.back().sent);
    return outcomes;
}

struct HoldingCase {
    const char* name;
    json description;
    double rate;   // messages per second, Poisson; 0: batches of 54 sent at each whole second
    double jitter = 0.0;  // the messages reach the queue up to this many seconds after they are sent, in any order
};

std::vector<HoldingCase> holdingCases() {
    json link = kBusLink;
    link["max_backlog_seconds"] = 0.71;
    link["propagation_delay"] = 0.002;
    json servers = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.03}}}, {"servers", 3}, {"max_queue_messages", 60},
                    {"propagation_delay", 0.002}};
    json spread = link;
    spread["coupling_step"] = 1.0;
    json steady = link;
    steady["offered_messages_per_second"] = 54;
    json steady_spread = steady;
    steady_spread["coupling_step"] = 1.0;
    json flood = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}, {"background_load", 0.5}};
    json messages = link;
    messages.erase("max_backlog_seconds");
    messages["max_queue_messages"] = 168;
    return {{"link", link, 54.0},        {"three servers", servers, 80.0}, {"spread", spread, 0.0},       {"steady state", steady, 54.0},
            {"steady spread", steady_spread, 0.0}, {"flood", flood, 20.0}, {"message buffer", messages, 54.0}, {"link batches", link, 0.0},
            {"out of order", messages, 54.0, 0.3}};
}

std::vector<Arrival> arrivalsOf(const HoldingCase& c, double until) {
    std::vector<Arrival> arrivals;
    if (c.rate > 0) {
        Rng rng(22);
        std::uniform_real_distribution<double> jitter(0.0, c.jitter);
        for (double t : poissonArrivals(c.rate, static_cast<size_t>(c.rate * until * 1.2), 21))
            if (t < until) arrivals.push_back({t + (c.jitter > 0 ? jitter(rng) : 0.0), t});
    } else {
        for (int s = 1; s < until; s++)
            for (int k = 0; k < 54; k++) arrivals.push_back({double(s), double(s)});
    }
    return arrivals;
}

}  // namespace

TEST(QueueHolding, AtTheNaturalEndAHeldMessageGetsTheTimeOfAQueueThatDoesNotHold) {
    // A stall of 10 s at t = 100: the messages held get, when the stall is over, the very time that a queue that
    // does not hold gives them at once, whether the owner comes back at the end of the stall or much later
    for (const auto& c : holdingCases()) {
        const auto arrivals = arrivalsOf(c, 140.0);
        const std::vector<TimedCommand> commands = {{100.0, stall(10.0)}};
        size_t held = 0;
        const auto expected = runQueue(c.description, 3, commands, arrivals, Owner::None);
        for (Owner owner : {Owner::OnTime, Owner::Late}) {
            const auto got = runQueue(c.description, 3, commands, arrivals, owner, &held);
            ASSERT_EQ(got.size(), expected.size());
            for (size_t i = 0; i < got.size(); i++) {
                ASSERT_EQ(got[i].lost, expected[i].lost) << c.name << " " << i;
                if (!got[i].lost) { ASSERT_EQ(got[i].time, expected[i].time) << c.name << " " << i << " sent " << arrivals[i].sent; }
            }
        }
        EXPECT_GT(held, 100u) << c.name;
    }
}

TEST(QueueHolding, WhatIsHeldLeavesAsFromAQueueWhosePauseEndedThen) {
    // A clear, a shorter or a longer stall sent during a stall, a clear of a stall that started later than its command:
    // the queue that holds gives every message the time that a queue paused from the start until the new end gives
    // it, and loses the messages that a queue that does not hold loses. (A clear also ends the flood of the queue: the
    // reference is cleared too, at the end of its stall.)
    struct Scenario {
        const char* name;
        std::vector<TimedCommand> commands;
        std::vector<TimedCommand> reference;
    };
    const std::vector<Scenario> scenarios = {
        {"clear", {{100.0, stall(10.0)}, {104.0, kClearPattern}}, {{100.0, stall(4.0)}, {104.0, kClearPattern}}},
        {"shorter", {{100.0, stall(10.0)}, {101.5, stall(1.0)}}, {{100.0, stall(2.5)}}},
        {"longer", {{100.0, stall(10.0)}, {101.5, stall(15.0)}}, {{100.0, stall(16.5)}}},
        {"delayed then cleared", {{98.0, stall(10.0, 2.0)}, {104.0, kClearPattern}}, {{98.0, stall(4.0, 2.0)}, {104.0, kClearPattern}}},
    };
    for (const auto& c : holdingCases()) {
        const auto arrivals = arrivalsOf(c, 140.0);
        for (const auto& s : scenarios) {
            size_t held = 0;
            const auto reference = runQueue(c.description, 3, s.reference, arrivals, Owner::None);
            const auto not_holding = runQueue(c.description, 3, s.commands, arrivals, Owner::None);
            for (Owner owner : {Owner::OnTime, Owner::Late}) {
                const auto got = runQueue(c.description, 3, s.commands, arrivals, owner, &held);
                for (size_t i = 0; i < got.size(); i++) {
                    ASSERT_EQ(got[i].lost, not_holding[i].lost) << c.name << ", " << s.name << " " << i;
                    if (!got[i].lost && !got[i].held) {
                        ASSERT_EQ(got[i].time, not_holding[i].time) << c.name << ", " << s.name << " " << i;
                    }
                    // A message processed before the command but reaching the queue after it keeps the place in the
                    // schedule that the pause known then gave it: with arrivals out of order, the reference is not exact
                    if (c.jitter > 0) continue;
                    ASSERT_EQ(got[i].lost, reference[i].lost) << c.name << ", " << s.name << " " << i;
                    if (!got[i].lost) { ASSERT_NEAR(got[i].time, reference[i].time, 1e-9) << c.name << ", " << s.name << " " << i << " sent " << arrivals[i].sent; }
                }
            }
            EXPECT_GT(held, 40u) << c.name << ", " << s.name;
        }
    }
}

TEST(QueueHolding, AClearLetsWhatIsHeldLeaveInItsOrderBeforeWhatComesAfter) {
    // 10 ms per message, a buffer of 0.505 s (50 messages), 20 messages per second, a stall of 10 s from t = 20 cleared
    // at t = 24: 80 messages arrive during the stall, 50 are held and 30 lost. The 50 leave from t = 24 on, one every
    // 10 ms, then the messages that arrive from t = 24 on: what is held still fills the buffer at that instant
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}, {"max_backlog_seconds", 0.505}};
    std::vector<Arrival> arrivals;
    for (int i = 0; i < 400; i++) arrivals.push_back({18.0 + i * 0.05, 18.0 + i * 0.05});
    size_t held = 0;
    const auto got = runQueue(link, 1, {{20.0, stall(10.0)}, {24.0, kClearPattern}}, arrivals, Owner::OnTime, &held);
    EXPECT_EQ(held, 50u);
    int k = 0, lost = 0;
    double last_held = 0.0;
    for (size_t i = 0; i < got.size(); i++) {
        const double t = arrivals[i].sent;
        if (t < 20.0 - 1e-9) {
            EXPECT_NEAR(got[i].time, t + 0.015, 1e-9) << t;
        } else if (t < 24.0 - 1e-9) {
            if (got[i].lost) {
                lost++;
                continue;
            }
            EXPECT_NEAR(got[i].time, 24.0 + 0.01 * ++k + 0.005, 1e-9) << t;
            last_held = got[i].time;
        } else if (i == 120) {
            EXPECT_TRUE(got[i].lost);   // t = 24: the buffer is full of what the element holds
        } else {
            EXPECT_FALSE(got[i].lost) << t;
            EXPECT_GT(got[i].time, last_held) << t;
        }
    }
    EXPECT_EQ(k, 50);
    EXPECT_EQ(lost, 30);
    // The message of t = 24.05 leaves right after the 50, and the one of t = 25 finds an empty queue
    EXPECT_NEAR(got[121].time, 24.0 + 0.51 + 0.005, 1e-9);
    EXPECT_NEAR(got[140].time, 25.0 + 0.015, 1e-9);
}

TEST(QueueHolding, WhatItHoldsIsPartOfItsDump) {
    // Dumped at t = 23 with messages held, then left to the natural end of the stall, or cleared at t = 25
    for (const bool clear : {false, true}) {
        const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_queue_messages", 80}};
        auto q = makeQueue(link);
        ASSERT_TRUE(q->setHolding(true));
        json command = stall(10.0), config = link;
        ASSERT_TRUE(q->reconfigure(command, config, 20.0, true));
        config = command;
        for (int i = 0; i < 60; i++) {
            TestInfo info(20.0 + i * 0.05);
            ASSERT_TRUE(q->applyWithLoss(info));
            ASSERT_TRUE(q->wasHeld());
        }
        std::shared_ptr<DelayFunction> base = q;
        auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
        EXPECT_EQ(restored->held(), 60u);
        EXPECT_TRUE(restored->mayHold());
        EXPECT_EQ(restored->nextRelease(), 30.0);
        for (auto* f : {static_cast<DelayFunction*>(q.get()), restored.get()}) {
            if (!clear) continue;
            json c = kClearPattern;
            ASSERT_TRUE(f->reconfigure(c, config, 25.0, true));
        }
        std::vector<DelayFunction::Released> a, b;
        const double at = clear ? 25.0 : 30.0;
        q->release(at, a);
        restored->release(at, b);
        ASSERT_EQ(a.size(), 60u);
        ASSERT_EQ(b.size(), 60u);
        for (size_t i = 0; i < a.size(); i++) {
            EXPECT_EQ(a[i].index, b[i].index);
            EXPECT_EQ(a[i].time_received, b[i].time_received);
            EXPECT_NEAR(a[i].time_received, at + 0.01 * static_cast<double>(a[i].index + 1), 1e-9);
        }
        for (int i = 0; i < 20; i++) {
            TestInfo x(at + i * 0.05), y(at + i * 0.05);
            ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y));
            ASSERT_EQ(x.time_received, y.time_received);
        }
        EXPECT_EQ(q->state(40.0), restored->state(40.0));
    }
}

TEST(QueueHolding, NothingIsHeldWithoutAPauseOrWithHoldingOff) {
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_queue_messages", 5}};
    // Holding on, no pause: a message lost by the buffer is lost, not held
    auto q = makeQueue(link);
    ASSERT_TRUE(q->setHolding(true));
    EXPECT_FALSE(q->mayHold());
    for (int i = 0; i < 8; i++) {
        TestInfo info(10.0);
        if (q->applyWithLoss(info)) { EXPECT_FALSE(q->wasHeld()); }
    }
    EXPECT_EQ(q->dropped(), 3u);
    EXPECT_EQ(q->held(), 0u);
    EXPECT_EQ(q->nextRelease(), std::numeric_limits<double>::infinity());
    std::vector<DelayFunction::Released> released;
    q->release(100.0, released);
    EXPECT_TRUE(released.empty());
    // A stall makes it able to hold; its end and the departure of what it held leave it unable again
    json command = stall(5.0), config = link;
    ASSERT_TRUE(q->reconfigure(command, config, 20.0, true));
    EXPECT_TRUE(q->mayHold());
    TestInfo during(21.0);
    EXPECT_TRUE(q->applyWithLoss(during));
    EXPECT_TRUE(q->wasHeld());
    EXPECT_EQ(q->nextRelease(), 25.0);
    q->release(25.0, released);
    ASSERT_EQ(released.size(), 1u);
    EXPECT_NEAR(released[0].time_received, 25.01, 1e-9);
    for (double t : {40.0, 41.0}) {
        TestInfo after(t);
        EXPECT_FALSE(q->applyWithLoss(after));
    }
    EXPECT_FALSE(q->mayHold());   // the pause is behind every message now: it is taken out
    // Holding off, with a pause: the time is given at once, as it always was
    auto plain = makeQueue(withPause(link, 20.0, 30.0));
    EXPECT_FALSE(plain->mayHold());
    TestInfo held(22.0);
    EXPECT_FALSE(plain->applyWithLoss(held));
    EXPECT_NEAR(held.time_received, 30.01, 1e-9);
    EXPECT_FALSE(plain->wasHeld());
    EXPECT_EQ(plain->held(), 0u);
    // A function of the core cannot hold
    FixedDelay fixed(0.1);
    EXPECT_FALSE(fixed.setHolding(true));
    EXPECT_FALSE(fixed.mayHold());
}

TEST(QueueHolding, AMessageWhoseWorkEndsBeforeALaterPauseIsNotHeld) {
    // A batch of 100 messages (1 s of work) at t = 9.5, a stall from t = 10 sent at t = 9: the first 50 leave before
    // it and are given their time, the others are held. Cleared at t = 11 they leave from then on
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    auto q = makeQueue(link);
    ASSERT_TRUE(q->setHolding(true));
    json command = stall(2.0, 1.0), config = link;
    ASSERT_TRUE(q->reconfigure(command, config, 9.0, true));
    config = command;
    int given = 0, held = 0;
    for (int i = 0; i < 100; i++) {
        TestInfo info(9.5);
        if (q->applyWithLoss(info)) {
            ASSERT_TRUE(q->wasHeld());
            held++;
        } else {
            given++;
            EXPECT_LE(info.time_received, 10.0 + 1e-12);
        }
    }
    EXPECT_NEAR(given, 50, 1);
    EXPECT_EQ(given + held, 100);
    json clear = kClearPattern;
    ASSERT_TRUE(q->reconfigure(clear, config, 11.0, true));
    std::vector<DelayFunction::Released> released;
    q->release(11.0, released);
    ASSERT_EQ(released.size(), static_cast<size_t>(held));
    for (const auto& r : released) EXPECT_NEAR(r.time_received, 11.0 + 0.01 * static_cast<double>(given + static_cast<int>(r.index) + 1) - 0.5, 1e-9);
}

namespace {

/**
 * The link of 10 ms per message, stalled from t = 10 to t = 20: 200 messages reach it at t = 12 (2 s of work), and N,
 * sent at 12, reaches it at 21, after the end of the stall, behind the work held. Returns N's index (200).
 */
size_t heldAndAfter(QueueDelay& q, json& config) {
    json command = stall(10.0);
    EXPECT_TRUE(q.reconfigure(command, config, 10.0, true));
    config = command;
    for (int i = 0; i < 200; i++) {
        TestInfo info(12.0);
        EXPECT_TRUE(q.applyWithLoss(info));
        EXPECT_TRUE(q.wasHeld());
    }
    TestInfo n(21.0, 12.0);
    EXPECT_TRUE(q.applyWithLoss(n));  // its time depends on the stall, through the work ahead of it
    EXPECT_TRUE(q.wasHeld());
    return 200;
}

const json kTenMilliseconds = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};

}  // namespace

TEST(QueueHolding, AMessageAfterThePauseBehindHeldWorkMovesWithTheClear) {
    auto q = makeQueue(kTenMilliseconds);
    ASSERT_TRUE(q->setHolding(true));
    json config = kTenMilliseconds;
    const size_t n = heldAndAfter(*q, config);
    json clear = kClearPattern;
    ASSERT_TRUE(q->reconfigure(clear, config, 15.0, true));
    std::vector<DelayFunction::Released> released;
    q->release(15.0, released);
    ASSERT_EQ(released.size(), n + 1);
    for (const auto& r : released) {
        if (r.index == n) {
            EXPECT_NEAR(r.time_received, 21.01, 1e-9);  // as from a queue idle at 21
        } else {
            EXPECT_NEAR(r.time_received, 15.0 + 0.01 * static_cast<double>(r.index + 1), 1e-9);
        }
    }
    EXPECT_EQ(q->held(), 0u);
}

TEST(QueueHolding, AMessageAfterThePauseBehindHeldWorkMovesWithALongerPause) {
    auto q = makeQueue(kTenMilliseconds);
    ASSERT_TRUE(q->setHolding(true));
    json config = kTenMilliseconds;
    const size_t n = heldAndAfter(*q, config);
    json longer = stall(10.0);  // from 15 to 25: the stall ends at 25 instead of 20
    ASSERT_TRUE(q->reconfigure(longer, config, 15.0, true));
    std::vector<DelayFunction::Released> released;
    q->release(24.9, released);
    EXPECT_TRUE(released.empty());
    EXPECT_EQ(q->nextRelease(), 25.0);
    q->release(25.0, released);
    ASSERT_EQ(released.size(), n + 1);
    for (const auto& r : released) {
        if (r.index == n) {
            EXPECT_NEAR(r.time_received, 27.01, 1e-9);  // reaches the queue during the stall, behind it all
        } else {
            EXPECT_NEAR(r.time_received, 25.0 + 0.01 * static_cast<double>(r.index + 1), 1e-9);
        }
    }
}

TEST(QueueHolding, AMessageAfterThePauseKeepsItsTimeAtItsEnd) {
    auto q = makeQueue(kTenMilliseconds);
    ASSERT_TRUE(q->setHolding(true));
    json config = kTenMilliseconds;
    const size_t n = heldAndAfter(*q, config);
    EXPECT_EQ(q->nextRelease(), 20.0);
    std::vector<DelayFunction::Released> released;
    q->release(20.0, released);
    ASSERT_EQ(released.size(), n + 1);
    for (const auto& r : released) {
        if (r.index == n) {
            EXPECT_NEAR(r.time_received, 22.01, 1e-9);
        }
    }
}

TEST(QueueHolding, NothingIsKeptInMemoryOnceNothingIsHeld) {
    auto q = makeQueue(kTenMilliseconds);
    ASSERT_TRUE(q->setHolding(true));
    json config = kTenMilliseconds;
    heldAndAfter(*q, config);
    EXPECT_GT(q->heldCapacity(), 0u);
    std::vector<DelayFunction::Released> released;
    q->release(20.0, released);
    EXPECT_EQ(q->held(), 0u);
    EXPECT_EQ(q->heldCapacity(), 0u);
}

TEST(QueueHolding, ItsSizeIsThatOfAQueueThatCannotHold) {
    // The state of holding is behind one pointer: a queue keeps the size it had before (36 000 queues at national
    // scale), under the 4096-byte class of the allocator
    EXPECT_LE(sizeof(QueueDelay), 4072u);
}


TEST(QueueHolding, APauseTakenOutWhileMessagesAreHeldDoesNotMoveThemTwice) {
    // 10 ms per message. A stall from t = 10, 250 messages at 10.5 (2.5 s of work). At 11 a stall of 2 s with a delay
    // of 2.005 s ends the first one at 11 and comes at [13.005, 15.005]; at 14 a clear ends it at 14. The servers work
    // from 11: message k (from 1) is done at 11 + 0.01 k when that is before 13.005, and otherwise 0.995 s later (the
    // pause [13.005, 14]): 11.995 + 0.01 k. P (sent at 11.5) and Q (12.5) come behind the 250: k = 251 and 252. R,
    // at 14.5 once nothing waits, is done at 14.525. The messages that P and Q bring take the first pause out of the
    // clock of the servers while messages are still held: the seconds of pause before their instants that the held
    // messages counted must go with it, or the clear moves them a second time.
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};
    std::vector<Arrival> arrivals(250, Arrival{10.5, 10.5});
    arrivals.push_back({11.5, 11.5});
    arrivals.push_back({12.5, 12.5});
    arrivals.push_back({14.5, 14.5});
    const std::vector<TimedCommand> commands = {{10.0, stall(10.0)}, {11.0, stall(2.0, 2.005)}, {14.0, kClearPattern}};
    for (Owner owner : {Owner::OnTime, Owner::Late}) {
        size_t held = 0;
        const auto got = runQueue(link, 1, commands, arrivals, owner, &held);
        EXPECT_EQ(held, 252u);
        for (size_t i = 0; i < got.size(); i++) {
            ASSERT_FALSE(got[i].lost) << i;
            const double k = static_cast<double>(i + 1);
            const double expected = i == 252 ? 14.525 : 11.0 + 0.01 * k < 13.005 ? 11.0 + 0.01 * k : 11.995 + 0.01 * k;
            EXPECT_NEAR(got[i].time, expected, 1e-9) << i;
        }
    }
}

namespace {

/**
 * A flood of 'intensity' times the capacity of the link (10 ms per message) from t = 5, a stall from t = 10: 'count'
 * messages at 12 and N, sent at 12, that reaches the link at 21. Then a command at 15, and a message every 'every'
 * seconds from 15 on, for 15 s.
 */
std::vector<Arrival> floodAndAfter(int count, double every) {
    std::vector<Arrival> arrivals(static_cast<size_t>(count), Arrival{12.0, 12.0});
    arrivals.push_back({21.0, 12.0});
    for (double t = 15.0; t < 30.0 - 1e-9; t += every) arrivals.push_back({t, t});
    return arrivals;
}

/** A flood of 'intensity' times the capacity of the link from the command on, without a ramp. */
json flood(double intensity) {
    return {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", intensity}, {"ramp", 0.0}};
}

/**
 * The queue that holds under 'commands' against the same queue, not holding, whose stall has from the start the end
 * that 'commands' give it ('reference'): the same losses as a queue that does not hold under 'commands', and the time
 * of the reference for every message, held or not.
 */
void compareWithReference(const std::vector<Arrival>& arrivals, const std::vector<TimedCommand>& commands, const std::vector<TimedCommand>& reference_commands,
                          size_t n) {
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};
    const auto reference = runQueue(link, 1, reference_commands, arrivals, Owner::None);
    const auto not_holding = runQueue(link, 1, commands, arrivals, Owner::None);
    for (Owner owner : {Owner::OnTime, Owner::Late}) {
        size_t held = 0;
        const auto got = runQueue(link, 1, commands, arrivals, owner, &held);
        EXPECT_TRUE(got[n].held);
        for (size_t i = 0; i < got.size(); i++) {
            ASSERT_EQ(got[i].lost, not_holding[i].lost) << i;
            ASSERT_EQ(got[i].lost, reference[i].lost) << i;
            if (got[i].lost) continue;
            EXPECT_NEAR(got[i].time, reference[i].time, 1e-9) << i << (got[i].held ? " held" : "");
        }
    }
}

}  // namespace

TEST(QueueHolding, AMessageBehindAFloodMovesWithTheClearAsFromAQueueWhosePauseEndedThen) {
    // A flood of half the capacity, 100 messages at 12 and N, which reaches the link at 21 with nothing but the flood
    // ahead of it (2.5 s of it, as scheduled with the stall until 20). The clear at 15 ends the stall and the flood: at
    // 21 the flood has drained, and N leaves at 21.01, as from the same queue, not holding, whose stall ends at 15 (and
    // that is cleared at 15 as well)
    const auto arrivals = floodAndAfter(100, 0.25);
    compareWithReference(arrivals, {{5.0, flood(0.5)}, {10.0, stall(10.0)}, {15.0, kClearPattern}},
                         {{5.0, flood(0.5)}, {10.0, stall(5.0)}, {15.0, kClearPattern}}, 100);
}

TEST(QueueHolding, AMessageBehindAFloodMovesWithAShorterStallAsFromAQueuePausedThatLong) {
    // The stall of 10 s from 10 is replaced at 15 by one of 1 s: it ends at 16 and the flood goes on. N reaches the
    // link at 21 behind the work held, 4 s later in the clock of the servers than as scheduled: that work is done by
    // then, and N waits for what is left of the flood at 21. The reference is the same queue, not holding, stalled
    // from 10 to 16
    const auto arrivals = floodAndAfter(100, 0.25);
    compareWithReference(arrivals, {{5.0, flood(0.5)}, {10.0, stall(10.0)}, {15.0, stall(1.0)}}, {{5.0, flood(0.5)}, {10.0, stall(6.0)}}, 100);
}

TEST(QueueHolding, AMessageBehindAFloodMovesWithALongerStallAsFromAQueuePausedThatLong) {
    // The stall of 10 s from 10 is replaced at 15 by one of 10 s: it ends at 25 instead of 20. A flood of a fifth of
    // the capacity and 50 messages, so that the buffer does not fill: N, which reaches the link at 21, waits behind the
    // flood built until then. The reference is the same queue, not holding, stalled for 15 s from the start
    const auto arrivals = floodAndAfter(50, 1.0);
    compareWithReference(arrivals, {{5.0, flood(0.2)}, {10.0, stall(10.0)}, {15.0, stall(10.0)}}, {{5.0, flood(0.2)}, {10.0, stall(15.0)}}, 50);
}

TEST(QueueHolding, AMessageBehindHeldWorkKeepsTheFloodItWasScheduledWithWhenTheStallIsShortened) {
    // 10 ms per message, a buffer of 3 s. A flood of half the capacity from 5, a stall from 10: at 12, 160 messages
    // arrive (1.6 s of work) and are held. N, sent at 12, reaches the link at 15, behind them. At 13 the flood rises to
    // twice the capacity; at 14 a stall of 0.5 s ends the pause at 14.5. Scheduled again with that pause, in the order
    // the queue saw them, the 160 leave from 15.5, one every 10 ms, and N, scheduled at 12 before the flood rose,
    // right behind them at 17.11: the times of a queue that knew the pause from 10 to 14.5 from the start and was
    // given the same flood at the same times
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}};
    auto q = makeQueue(link);
    auto reference = makeQueue(link);
    ASSERT_TRUE(q->setHolding(true));
    json config = link, reference_config = link;
    const auto send = [&](json command, double at) {
        json same = command.value("pattern", "") == "stall" ? json{{"type", "queue"}, {"update", true}} : command;
        ASSERT_TRUE(q->reconfigure(command, config, at, true));
        config = command;
        ASSERT_TRUE(reference->reconfigure(same, reference_config, at, true));
        reference_config = same;
    };
    send(flood(0.5), 5.0);
    send(stall(10.0), 10.0);
    reference->pauseFromStart(10.0, 14.5, 10.0);
    std::vector<double> expected;
    for (int i = 0; i < 160; i++) {
        TestInfo info(12.0);
        ASSERT_TRUE(q->applyWithLoss(info));
        ASSERT_TRUE(q->wasHeld());
        TestInfo same(12.0);
        ASSERT_FALSE(reference->applyWithLoss(same));
        expected.push_back(same.time_received);
    }
    TestInfo n(15.0, 12.0);
    ASSERT_TRUE(q->applyWithLoss(n));
    ASSERT_TRUE(q->wasHeld());
    TestInfo same_n(15.0, 12.0);
    ASSERT_FALSE(reference->applyWithLoss(same_n));
    expected.push_back(same_n.time_received);
    send(flood(2.0), 13.0);
    send(stall(0.5), 14.0);
    std::vector<DelayFunction::Released> released;
    q->release(14.5, released);
    ASSERT_EQ(released.size(), 161u);
    for (const auto& r : released) {
        EXPECT_DOUBLE_EQ(r.time_received, expected[r.index]) << r.index;  // the same operations
        const double hand = r.index == 160 ? 17.11 : 15.5 + 0.01 * static_cast<double>(r.index + 1);
        EXPECT_NEAR(r.time_received, hand, 1e-9) << r.index;
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// After a command that moves the pauses, the servers are those of a queue that had these pauses from the start
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/** Departures of a single server of constant service closer to the previous one than that service. */
size_t closeDepartures(const std::vector<Outcome>& got, double service) {
    std::vector<double> t;
    for (const auto& o : got)
        if (!o.lost) t.push_back(o.time);
    std::sort(t.begin(), t.end());
    size_t close = 0;
    for (size_t i = 1; i < t.size(); i++)
        if (t[i] - t[i - 1] < service - 1e-9) close++;
    return close;
}

void oneAtATime(const std::vector<Outcome>& got, double service, const std::string& name) {
    EXPECT_EQ(closeDepartures(got, service), 0u) << name << ": departures closer than one service";
}

double lastOf(const std::vector<Outcome>& got) {
    double last = -std::numeric_limits<double>::infinity();
    for (const auto& o : got)
        if (!o.lost) last = std::max(last, o.time);
    return last;
}

}  // namespace

TEST(QueueHolding, AClearWithMessagesStillOnTheirWayLeavesOneServerServingOneMessageAtATime) {
    // One server, 10 ms per message. A stall from 10 to 20, cleared at 12. 100 messages sent from 11.00 to 11.99 reach
    // the queue 5 s later (16.00 to 16.99) and are held; 100 sent from 13.00 to 13.99 reach it 3 s later, between them
    // (16.005 to 16.995). As in a queue whose stall ended at 12 from the start, the server serves the first hundred
    // back to back from 16.00 (message k at 16.01 + 0.01 k), then the second, which it took after them (at
    // 17.01 + 0.01 k): the last at 18.00. A last message, sent at 30, lets the owner see the time pass
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    std::vector<Arrival> arrivals;
    for (int i = 0; i < 100; i++) arrivals.push_back({16.0 + 0.01 * i, 11.0 + 0.01 * i});
    for (int i = 0; i < 100; i++) arrivals.push_back({16.005 + 0.01 * i, 13.0 + 0.01 * i});
    arrivals.push_back({30.0, 30.0});
    const std::vector<TimedCommand> commands = {{10.0, stall(10.0)}, {12.0, kClearPattern}};
    for (Owner owner : {Owner::OnTime, Owner::Late}) {
        size_t held = 0;
        const auto got = runQueue(link, 1, commands, arrivals, owner, &held);
        EXPECT_EQ(held, 100u);
        for (int k = 0; k < 100; k++) {
            EXPECT_NEAR(got[k].time, 16.01 + 0.01 * k, 1e-9) << k;
            EXPECT_NEAR(got[100 + k].time, 17.01 + 0.01 * k, 1e-9) << 100 + k;
        }
        oneAtATime(got, 0.01, "clear");
        EXPECT_NEAR(got[199].time, 18.0, 1e-9);
    }
}

TEST(QueueHolding, AStallReplacedByALaterOneLeavesOneServerServingOneMessageAtATime) {
    // One server, 10 ms per message. A stall from 10 to 20, replaced at 12 by a stall of 5 s that starts 2 s later
    // (14 to 19). 100 messages sent from 11.00 reach the queue 3 s later (14.00 to 14.99), 50 sent from 12.00 reach it
    // at 15.00 to 15.49: all wait for the end of the stall at 19, and leave back to back, message k at 19.01 + 0.01 k,
    // the last at 20.50. A last message, sent at 30, lets the owner see the time pass
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    std::vector<Arrival> arrivals;
    for (int i = 0; i < 100; i++) arrivals.push_back({14.0 + 0.01 * i, 11.0 + 0.01 * i});
    for (int i = 0; i < 50; i++) arrivals.push_back({15.0 + 0.01 * i, 12.0 + 0.01 * i});
    arrivals.push_back({30.0, 30.0});
    const std::vector<TimedCommand> commands = {{10.0, stall(10.0)}, {12.0, stall(5.0, 2.0)}};
    for (Owner owner : {Owner::OnTime, Owner::Late}) {
        size_t held = 0;
        const auto got = runQueue(link, 1, commands, arrivals, owner, &held);
        EXPECT_EQ(held, 150u);
        for (size_t k = 0; k < 150; k++) { EXPECT_NEAR(got[k].time, 19.01 + 0.01 * static_cast<double>(k), 1e-9) << k; }
        oneAtATime(got, 0.01, "later stall");
        EXPECT_NEAR(got[149].time, 20.5, 1e-9);
    }
}

namespace {

/** The folds of the queues tried from 'fold_first' entries on, each checked (QueueDelay::fold()). */
struct Folds {
    explicit Folds(size_t fold_first) {
        QueueDelay::fold_first_ = fold_first;
        QueueDelay::check_folds_ = true;
        QueueDelay::folds_ = 0;
        QueueDelay::fold_mismatches_ = 0;
    }
    ~Folds() {
        QueueDelay::fold_first_ = QueueDelay::kFoldFirst;
        QueueDelay::check_folds_ = false;
    }
};

void sweepOfCommandsThatMoveThePauses(size_t fold_first) {
    // Eleven queues (a link with a buffer and without, three servers with random services, spread arrivals, a flood with
    // a small and a large buffer, a buffer in messages), messages delayed upstream so that many are on their way when
    // the commands come, and nine sequences of commands. The reference is the same queue, not holding, that receives
    // at the same times a command that changes nothing (a "clear" leaves the queue its own load) and knows the pauses as the
    // last command leaves them from the command that brought them. For every case: on a single server of constant service, no two departures closer
    // than that service (with a flood, none more than in the reference: the flood is integrated by steps, and a
    // message that comes after another in the schedule may leave a few milliseconds behind it, in the reference as
    // well); nothing before its arrival plus its service; nothing let go before the instant of the release
    // (runQueue()); and where the losses are those of the reference, every message at the time the reference gives
    // it (a loss is decided once: the cases where they differ are listed)
    const json update = {{"type", "queue"}, {"update", true}};
    struct Scenario {
        const char* name;
        std::vector<TimedCommand> commands;
        std::vector<KnownPause> pauses;  // of the reference
    };
    const std::vector<Scenario> scenarios = {
        {"clear", {{100.0, stall(10.0)}, {104.0, kClearPattern}}, {{100.0, 100.0, 104.0}}},
        {"shorter", {{100.0, stall(10.0)}, {101.5, stall(1.0)}}, {{100.0, 100.0, 102.5}}},
        {"longer", {{100.0, stall(10.0)}, {101.5, stall(15.0)}}, {{100.0, 100.0, 116.5}}},
        {"longer then clear", {{100.0, stall(10.0)}, {102.0, stall(20.0)}, {105.0, kClearPattern}}, {{100.0, 100.0, 105.0}}},
        {"longer then shorter", {{100.0, stall(10.0)}, {103.0, stall(10.0)}, {106.0, stall(1.0)}}, {{100.0, 100.0, 107.0}}},
        {"replaced by a later one", {{100.0, stall(10.0)}, {102.0, stall(5.0, 2.0)}}, {{100.0, 100.0, 102.0}, {100.0, 104.0, 109.0}}},
        {"later one cleared", {{100.0, stall(10.0)}, {102.0, stall(5.0, 2.0)}, {106.0, kClearPattern}}, {{100.0, 100.0, 102.0}, {100.0, 104.0, 106.0}}},
        {"cleared then stalled again", {{100.0, stall(10.0)}, {103.0, kClearPattern}, {104.0, stall(3.0)}}, {{100.0, 100.0, 103.0}, {104.0, 104.0, 107.0}}},
        {"the same end again", {{100.0, stall(10.0)}, {104.0, stall(6.0)}}, {{100.0, 100.0, 110.0}}},
    };
    json link = kBusLink;
    link["max_backlog_seconds"] = 0.71;
    link["propagation_delay"] = 0.002;
    json no_buffer = kBusLink;
    no_buffer["propagation_delay"] = 0.002;
    const json servers = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.03}}}, {"servers", 3}, {"max_queue_messages", 60},
                          {"propagation_delay", 0.002}};
    json spread = link;
    spread["coupling_step"] = 1.0;
    const json flood = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}, {"background_load", 0.5}};
    json large_flood = flood;
    large_flood["max_backlog_seconds"] = 30.0;
    json messages = no_buffer;
    messages["max_queue_messages"] = 168;
    struct Case {
        const char* name;
        json description;
        double rate;
        double upstream;  // seconds between the sending of a message and its arrival at the queue
        double service;   // constant service of a single server, 0 otherwise
        bool flood = false;
    };
    const double bus = 300 * 8.0 / 570000;
    const std::vector<Case> cases = {
        {"link", link, 54, 0.0, bus},
        {"link, 3 s upstream", link, 54, 3.0, bus},
        {"no buffer, 3 s upstream", no_buffer, 54, 3.0, bus},
        {"no buffer, 0.7 s upstream", no_buffer, 54, 0.7, bus},
        {"three servers, 3 s upstream", servers, 80, 3.0, 0.0},
        {"spread, 3 s upstream", spread, 54, 3.0, 0.0},
        {"flood, 3 s upstream", flood, 20, 3.0, 0.01, true},
        {"large flood buffer, 3 s upstream", large_flood, 20, 3.0, 0.01, true},
        {"large flood buffer", large_flood, 20, 0.0, 0.01, true},
        {"message buffer, 3 s upstream", messages, 54, 3.0, bus},
        {"link, sparse arrivals, 3 s upstream", link, 4, 3.0, bus},
    };
    Folds folds(fold_first);
    std::vector<std::string> losses_apart;
    for (const auto& c : cases) {
        std::vector<Arrival> arrivals;
        for (double t : poissonArrivals(c.rate, static_cast<size_t>(c.rate * 140 * 1.2), 21))
            if (t < 140) arrivals.push_back({t + c.upstream, t});
        for (const auto& s : scenarios) {
            const std::string name = std::string(c.name) + ", " + s.name;
            std::vector<TimedCommand> same_times;
            for (const auto& command : s.commands) same_times.push_back({command.at, update});
            const auto reference = runQueue(c.description, 3, same_times, arrivals, Owner::None, nullptr, s.pauses);
            for (Owner owner : {Owner::OnTime, Owner::Late}) {
                size_t held = 0;
                const auto got = runQueue(c.description, 3, s.commands, arrivals, owner, &held);
                if (fold_first < QueueDelay::kFoldFirst) {
                    // Against the same queue that never folds: the same outcomes, to the bit
                    std::vector<Outcome> never;
                    {
                        const size_t kept = QueueDelay::fold_first_;
                        QueueDelay::fold_first_ = 1u << 30;
                        never = runQueue(c.description, 3, s.commands, arrivals, owner);
                        QueueDelay::fold_first_ = kept;
                    }
                    size_t apart = 0;
                    for (size_t i = 0; i < got.size(); i++)
                        if (got[i].lost != never[i].lost || (!got[i].lost && got[i].time != never[i].time)) apart++;
                    EXPECT_EQ(apart, 0u) << name << ": against the queue that never folds";
                }
                size_t lost_apart = 0, time_apart = 0, early = 0;
                for (size_t i = 0; i < got.size(); i++) {
                    if (got[i].lost != reference[i].lost) lost_apart++;
                    if (got[i].lost) continue;
                    if (!reference[i].lost && std::fabs(got[i].time - reference[i].time) > 1e-9) time_apart++;
                    if (got[i].time < arrivals[i].arrival + c.service - 1e-9) early++;
                }
                EXPECT_EQ(early, 0u) << name;
                if (c.service > 0 && !c.flood) oneAtATime(got, c.service, name);
                if (c.flood) { EXPECT_LE(closeDepartures(got, c.service), closeDepartures(reference, c.service)) << name; }
                EXPECT_GT(held, 2u) << name;
                if (lost_apart == 0) {
                    EXPECT_EQ(time_apart, 0u) << name;
                    EXPECT_NEAR(lastOf(got), lastOf(reference), 1e-9) << name;
                } else if (owner == Owner::OnTime) {
                    losses_apart.push_back(name);
                }
            }
        }
    }
    for (const auto& name : losses_apart) std::printf("losses not those of the reference: %s\n", name.c_str());
    // Every fold left the queue as it was, byte for byte
    EXPECT_EQ(QueueDelay::fold_mismatches_, 0u);
    std::printf("folds: %llu\n", static_cast<unsigned long long>(QueueDelay::folds_));
    if (fold_first < 64) { EXPECT_GT(QueueDelay::folds_, 1000u); }
}

}  // namespace

TEST(QueueHolding, AfterAnyCommandThatMovesThePausesTheQueueIsOneThatHadThemFromTheStart) {
    sweepOfCommandsThatMoveThePauses(QueueDelay::kFoldFirst);
}

TEST(QueueHolding, WithAFoldEveryFewMessagesTheQueueIsStillOneThatHadThePausesFromTheStart) {
    // The same, the log folded into the copy from 8 entries on (QueueDelay::fold()): held messages folded into the copy
    // are moved by the commands too, and each fold leaves the queue as it was, byte for byte
    sweepOfCommandsThatMoveThePauses(8);
}

namespace {

/** The times a holding queue gives, folded from 'fold_first' entries on and never, to the bit: each fold checked byte for byte. */
std::vector<Outcome> foldsChangeNothing(const json& description, const std::vector<Arrival>& arrivals, const std::vector<TimedCommand>& commands,
                                        const std::string& name, bool folds_expected = true, Owner owner = Owner::OnTime, size_t fold_first = 2) {
    std::vector<Outcome> once, folded;
    {
        Folds never(1u << 30);
        once = runQueue(description, 3, commands, arrivals, owner);
    }
    uint64_t folds = 0;
    {
        Folds often(fold_first);
        folded = runQueue(description, 3, commands, arrivals, owner);
        folds = QueueDelay::folds_;
        EXPECT_EQ(QueueDelay::fold_mismatches_, 0u) << name;
    }
    if (folds_expected) { EXPECT_GE(folds, 1u) << name; }
    EXPECT_EQ(once.size(), folded.size());
    if (once.size() != folded.size()) return folded;
    size_t apart = 0;
    for (size_t i = 0; i < once.size(); i++)
        if (once[i].lost != folded[i].lost || (!once[i].lost && once[i].time != folded[i].time)) apart++;
    EXPECT_EQ(apart, 0u) << name;
    return folded;
}

}  // namespace

TEST(QueueHolding, AFoldKeepsTheBackgroundOfTheStepThatACommandMayStillChange) {
    // A flood integrated by steps of 1 s, a stall from 100 to 110, cleared or shortened just after a message. The
    // backlog is integrated up to one step past the instant asked: a message that arrived less than a step before a
    // command has its step integrated with the pause the command then ends, and a fold that took it into the copy
    // would keep that step paused. Folded from 2 entries on or never, the queue gives every message the same time
    json flood = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 30.0},
                  {"background_load", 0.5}, {"fluid_step", 1.0}};
    for (double upstream : {0.0, 0.35}) {
        std::vector<Arrival> arrivals;
        for (int i = 0; i < 300; i++) arrivals.push_back({99.0 + 0.1 * i + upstream, 99.0 + 0.1 * i});
        for (double at : {104.55, 106.05, 107.95}) {
            const std::string name = "upstream " + std::to_string(upstream) + ", command at " + std::to_string(at);
            foldsChangeNothing(flood, arrivals, {{100.0, stall(20.0)}, {at, kClearPattern}}, name + ", clear");
            foldsChangeNothing(flood, arrivals, {{100.0, stall(20.0)}, {at, stall(0.2)}}, name + ", shorter");
        }
    }
}

TEST(QueueHolding, WithoutPropagationDelayAFoldKeepsTheHeldMessagesMovable) {
    // Without propagation delay, a message that arrives when it is sent has arrived one fluid step later: the copy
    // takes nearly the whole log, held messages included, which later commands still move. Folded from 2 entries on
    // or never, the queue gives every message the same time
    json link = kBusLink;
    link["max_backlog_seconds"] = 0.71;
    link["propagation_delay"] = 0.0;
    std::vector<Arrival> arrivals;
    for (double t : poissonArrivals(54, static_cast<size_t>(54 * 140 * 1.2), 21))
        if (t < 140) arrivals.push_back({t, t});
    foldsChangeNothing(link, arrivals, {{100.0, stall(10.0)}, {104.0, kClearPattern}}, "clear");
    foldsChangeNothing(link, arrivals, {{100.0, stall(10.0)}, {101.5, stall(15.0)}}, "longer");
    foldsChangeNothing(link, arrivals, {{100.0, stall(10.0)}, {102.0, stall(20.0)}, {105.0, kClearPattern}}, "longer then clear");
    foldsChangeNothing(link, arrivals, {{100.0, stall(10.0)}, {102.0, stall(5.0, 2.0)}}, "replaced by a later one");
}

TEST(QueueHolding, NoFoldWhenTheQueueCouldNotScheduleItsLogAgainTheSameWay) {
    // A fold is a second pass of the head of the log: it is not made after a message reached the queue without going
    // through the log (in its steady state, which a message on its way may reach before the pause is over), nor while
    // the arrivals run more than 'history_window' ahead of the send times (the servers then forget what a second pass
    // would need). Folded from 2 entries on or never, the queue gives every message the same time. (With a history
    // shorter than the way of the messages, the queue forgets the pause before its end and gives the held messages
    // their times for good: they leave at any release, not only at the one it asks for, and are let go here when a
    // command or the end comes)
    json steady = kBusLink;
    steady["propagation_delay"] = 0.002;
    steady["offered_messages_per_second"] = 54;
    for (double upstream : {0.3, 1.0, 3.0}) {
        std::vector<Arrival> arrivals;
        for (double t : poissonArrivals(54, static_cast<size_t>(54 * 140 * 1.2), 21))
            if (t < 140) arrivals.push_back({t + upstream, t});
        for (double at : {104.0, 107.5, 108.5, 109.5, 109.9}) {
            const std::string when = ", " + std::to_string(upstream) + " s upstream, command at " + std::to_string(at);
            for (const auto& command : {kClearPattern, stall(0.3), stall(4.0)}) {
                const std::vector<TimedCommand> commands = {{100.0, stall(10.0)}, {at, command}};
                foldsChangeNothing(steady, arrivals, commands, "steady state" + when, false);
                for (double history : {0.1 * upstream, 0.5 * upstream, 0.9 * upstream}) {
                    json short_history = kBusLink;
                    short_history["max_backlog_seconds"] = 0.71;
                    short_history["history_window"] = history;
                    foldsChangeNothing(short_history, arrivals, commands, "history of " + std::to_string(history) + " s" + when, false, Owner::Late);
                }
            }
        }
    }
}

TEST(QueueHolding, AMessageGivenItsTimeBeforeAPauseMovedEarlierLeavesItsWorkWhereTheSecondPassPutsIt) {
    // 10 ms per message. At 10 a stall of 10 s that starts 5 s later (15 to 25). 50 messages A sent at 11 reach the
    // link at 13 and are given 13.01 to 13.50 at once (before the pause). At 12 the stall is replaced by one of 3 s
    // that starts 0.5 s later (12.5 to 15.5): A keeps its times, but its work is done where a queue with that pause
    // from the start does it, from 15.5 to 16.0. 10 messages B reach the link at 16: they leave from 16.01, whether
    // they were sent before the command (held then) or after it
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}};
    for (double b_sent : {11.5, 12.5}) {
        std::vector<Arrival> arrivals;
        for (int i = 0; i < 50; i++) arrivals.push_back({13.0, 11.0});
        for (int i = 0; i < 10; i++) arrivals.push_back({16.0, b_sent});
        arrivals.push_back({40.0, 40.0});
        const auto got = runQueue(link, 1, {{10.0, stall(10.0, 5.0)}, {12.0, stall(3.0, 0.5)}}, arrivals, Owner::OnTime);
        for (int i = 0; i < 50; i++) EXPECT_NEAR(got[i].time, 13.01 + 0.01 * i, 1e-9) << b_sent << " " << i;
        for (int i = 0; i < 10; i++) EXPECT_NEAR(got[50 + i].time, 16.01 + 0.01 * i, 1e-9) << b_sent << " " << i;
    }
}

TEST(QueueHolding, ALongStallKeepsTheLogAndTheCopyShort) {
    // 0.1 ms per message, 1000 messages per second for 120 s under a stall of 600 s, with a buffer of 50 messages or
    // none, the messages arriving when sent or 3 s later. The log the queue keeps to schedule again stays under
    // 256 entries when they arrive when sent, under four times the messages on their way (12 288 when 3000 are: a
    // fold leaves those on their way, the next try comes at twice that, and a fold needs half the log arrived); the
    // copy stays under 32 kB
    // (7 kB at the start of the stall); and a clear lets every held message go, in order, one every 0.1 ms from the
    // clear
    for (bool small : {false, true}) {
        for (double upstream : {0.0, 3.0}) {
            json link = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}};
            if (small) link["max_queue_messages"] = 50;
            auto q = makeQueue(link, 1);
            ASSERT_TRUE(q->setHolding(true));
            json config = link, command = stall(600.0);
            ASSERT_TRUE(q->reconfigure(command, config, 100.0, true));
            config = command;
            size_t held = 0, longest = 0, largest = 0;
            for (size_t i = 0; i < 120000; i++) {
                const double t = 100.0 + static_cast<double>(i) / 1000.0;
                TestInfo info(t + upstream, t);
                if (q->applyWithLoss(info) && q->wasHeld()) held++;
                longest = std::max(longest, q->logLength());
                largest = std::max(largest, q->copyBytes());
            }
            const std::string name = std::string(small ? "50 messages" : "no buffer") + ", upstream " + std::to_string(upstream);
            EXPECT_EQ(held, small ? 50u : 120000u) << name;
            EXPECT_LE(longest, upstream > 0 ? 12288u : QueueDelay::kFoldFirst) << name;
            EXPECT_LE(largest, 32768u) << name;  // the random engine, and the background on its grid: about 2000 steps
            EXPECT_FALSE(q->state(220.0).contains("held_given_for_good")) << name;
            json clear = kClearPattern;
            ASSERT_TRUE(q->reconfigure(clear, config, 220.0 + upstream, true));
            std::vector<DelayFunction::Released> released;
            q->release(220.0 + upstream, released);
            ASSERT_EQ(released.size(), held) << name;
            for (size_t k = 0; k < released.size(); k++)
                EXPECT_NEAR(released[k].time_received, 220.0 + upstream + 0.0001 * static_cast<double>(k + 1), 1e-6) << name << " " << k;
            EXPECT_EQ(q->held(), 0u);
        }
    }
}

namespace {

/** A flow of 'fast' messages per second that arrive when sent and one per second that arrives 'way' seconds later. */
std::vector<Arrival> twoFlows(double fast, double way, double end) {
    std::vector<Arrival> arrivals;
    for (int i = 0; i < static_cast<int>(fast * end); i++) {
        const double t = 0.5 / fast + i / fast;
        arrivals.push_back({t, t});
    }
    for (int i = 0; i < static_cast<int>(end); i++) arrivals.push_back({i + 0.123 + way, i + 0.123});
    std::stable_sort(arrivals.begin(), arrivals.end(), [](const Arrival& a, const Arrival& b) { return a.sent < b.sent; });
    return arrivals;
}

/** A holding queue that folds its log as it does, against the same queue that never folds: the same outcomes, exactly. */
std::vector<Outcome> sameAsWithoutFolds(const json& link, const std::vector<Arrival>& arrivals, const std::vector<TimedCommand>& commands, Owner owner,
                                        const std::string& name, size_t* held) {
    std::vector<Outcome> got, never;
    {
        Folds f(1u << 30);
        never = runQueue(link, 1, commands, arrivals, owner);
    }
    json state;
    got = runQueue(link, 1, commands, arrivals, owner, held, {}, &state);
    EXPECT_FALSE(state.contains("held_given_for_good")) << name;  // and did not give up
    size_t apart = 0;
    for (size_t i = 0; i < arrivals.size(); i++)
        if (got[i].lost != never[i].lost || (!got[i].lost && got[i].time != never[i].time)) apart++;
    EXPECT_EQ(apart, 0u) << name;
    return got;
}

}  // namespace

TEST(QueueHolding, AFewMessagesOnALongWayDoNotMakeTheQueueGiveUp) {
    // 0.1 ms per message, a flow that arrives when sent and one message a second that arrives 4.2 to 80 s later, a
    // stall of 600 s at 100 cleared at 130, 190, 250 or 290 (with 80 s, a history of 100 s: with one shorter than the
    // way, the queue drops the pause before a message 80 s behind the latest arrival meets it, and that message leaves
    // inside the stall, as in a queue that had the pause from the start). The entries of the log behind a message that
    // has not arrived (the rate times the longest way, 4 000 to 25 000) stay under 65 536: the queue never gives up,
    // and every message gets the time of the queue that never folds, exactly
    struct Row {
        double fast, way, end, clear;
    };
    for (const auto& row : std::vector<Row>{{1000.0, 4.2, 200.0, 190.0}, {1000.0, 4.2, 200.0, 130.0}, {200.0, 25.0, 200.0, 190.0},
                                            {100.0, 45.0, 260.0, 250.0}, {54.0, 80.0, 300.0, 290.0}}) {
        for (Owner owner : {Owner::OnTime, Owner::Late}) {
            const std::string name = std::to_string(row.fast) + "/s, " + std::to_string(row.way) + " s, clear at " + std::to_string(row.clear);
            const json link = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}, {"history_window", std::max(60.0, row.way + 20.0)}};
            size_t held = 0;
            sameAsWithoutFolds(link, twoFlows(row.fast, row.way, row.end), {{100.0, stall(600.0)}, {row.clear, kClearPattern}}, owner, name, &held);
            EXPECT_GT(held, 0u) << name;
        }
    }
}

TEST(QueueHolding, MessagesOnALongWayGetTheTimesOfAQueueThatHadTheFinalStallFromTheStart) {
    // 0.1 ms per message, 1000 messages a second that arrive when sent and one a second that arrives 30 s later: a
    // stall of 20 s at 100 made 25 s at 110, then cleared at 125 or not. And 1000 messages a second, Poisson, served
    // in 0.42 ms, that arrive 3.5 s after they are sent, a stall of 10 s at 100 cleared at 104.3. Every message gets
    // the time of the queue that never folds, exactly, and of a queue that had the final stall from the start; one
    // departures closer than one service only where that queue has them too (with the 30 s way, a message that
    // reaches the backlog late leaves within picoseconds of one of the backlog, in that queue as in this one)
    const json link = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}};
    const auto slow = twoFlows(1000.0, 30.0, 160.0);
    const std::vector<std::pair<std::vector<TimedCommand>, std::vector<KnownPause>>> sequences = {
        {{{100.0, stall(20.0)}, {110.0, stall(25.0)}}, {{100.0, 100.0, 135.0}}},
        {{{100.0, stall(20.0)}, {110.0, stall(25.0)}, {125.0, kClearPattern}}, {{100.0, 100.0, 125.0}}}};
    const json update = {{"type", "queue"}, {"update", true}};
    for (const auto& [commands, pauses] : sequences) {
        for (Owner owner : {Owner::OnTime, Owner::Late}) {
            const auto got = sameAsWithoutFolds(link, slow, commands, owner, "30 s way", nullptr);
            std::vector<TimedCommand> same_times;
            for (const auto& c : commands) same_times.push_back({c.at, update});
            const auto reference = runQueue(link, 1, same_times, slow, Owner::None, nullptr, pauses);
            for (size_t i = 0; i < slow.size(); i++) {
                ASSERT_EQ(got[i].lost, reference[i].lost) << i;
                if (!got[i].lost) { EXPECT_NEAR(got[i].time, reference[i].time, 1e-9) << i; }
            }
            EXPECT_EQ(closeDepartures(got, 0.0001), closeDepartures(reference, 0.0001));
        }
    }
    const json poisson = {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.00042}}}};
    std::vector<Arrival> arrivals;
    for (double t : poissonArrivals(1000, 1000 * 130, 21))
        if (t < 120) arrivals.push_back({t + 3.5, t});
    for (Owner owner : {Owner::OnTime, Owner::Late}) {
        const auto got = sameAsWithoutFolds(poisson, arrivals, {{100.0, stall(10.0)}, {104.3, kClearPattern}}, owner, "Poisson, 3.5 s way", nullptr);
        const auto reference = runQueue(poisson, 1, {{100.0, update}, {104.3, update}}, arrivals, Owner::None, nullptr, {{100.0, 100.0, 104.3}});
        for (size_t i = 0; i < arrivals.size(); i++) {
            ASSERT_EQ(got[i].lost, reference[i].lost) << i;
            if (!got[i].lost) { EXPECT_NEAR(got[i].time, reference[i].time, 1e-9) << i; }
        }
        oneAtATime(got, 0.00042, "Poisson, 3.5 s way");
    }
}

TEST(QueueHolding, BeyondItsLengthTheQueueGivesUpAndTheHeldMessagesKeepTheEndTheStallHadThen) {
    // 0.1 ms per message, 1000 messages a second from 100 that arrive 60 or 75 s after they are sent (a history of
    // 100 s), a stall of 600 s at 100. A fold is tried when the log has 256, 512, ... 131 072 entries. With 60 s, 60 000
    // entries are behind one that has not arrived at the try at 131 072 (at about 231): the queue folds and does not
    // give up, its log reaching 131 071 entries; its copy stays under 8 kB plus 1.1 kB a second of the way. With 75 s, 75 000 are, more than 65 536: the queue gives up. The messages it held then keep the end
    // the stall had (700): a clear at 235 moves none, the first leaves at 700.0001, one every 0.1 ms; those it holds
    // after, in a new copy, leave on their arrival after the clear. None leaves before its arrival plus its service,
    // the state counts the give-up, and a queue dumped and restored after it gives the same times. The log never has
    // more than 131 072 entries
    const json link = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}, {"history_window", 100.0}};
    for (const double way : {60.0, 75.0}) {
        const bool gives_up = way > 65.536;
        auto q = makeQueue(link, 1);
        ASSERT_TRUE(q->setHolding(true));
        json config = link, command = stall(600.0);
        ASSERT_TRUE(q->reconfigure(command, config, 100.0, true));
        config = command;
        std::shared_ptr<QueueDelay> restored;
        size_t longest = 0, held = 0, largest = 0;
        bool cleared = false;
        size_t given_up_at = held + 140000;  // the first message held after the give-up, within 100
        std::vector<double> held_arrivals;
        for (size_t i = 0; i < 140000; i++) {
            const double t = 100.0 + static_cast<double>(i) / 1000.0;
            if (i == 131000) { EXPECT_FALSE(q->state(t).contains("held_given_for_good")) << way; }
            if (i % 100 == 0 && given_up_at > held && q->state(t).contains("held_given_for_good")) given_up_at = held;
            if (i == 133000) {
                EXPECT_EQ(q->state(t).value("held_given_for_good", 0), gives_up ? 1 : 0) << way;
                std::shared_ptr<DelayFunction> base = q;
                restored = std::dynamic_pointer_cast<QueueDelay>(loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base)));
                ASSERT_TRUE(restored);
            }
            if (t >= 235.0 && !cleared) {
                json clear = kClearPattern, clear2 = kClearPattern, config2 = config;
                ASSERT_TRUE(q->reconfigure(clear, config, 235.0, true));
                ASSERT_TRUE(restored->reconfigure(clear2, config2, 235.0, true));
                cleared = true;
            }
            TestInfo x(t + way, t), y(t + way, t);
            const bool lost = q->applyWithLoss(x);
            const bool was_held = q->wasHeld();
            if (lost && was_held) {
                held++;
                held_arrivals.push_back(t + way);
            }
            if (restored) {
                ASSERT_EQ(lost, restored->applyWithLoss(y)) << i;
                ASSERT_EQ(was_held, restored->wasHeld()) << i;
                ASSERT_EQ(x.time_received, y.time_received) << i;
            }
            longest = std::max(longest, q->logLength());
            largest = std::max(largest, q->copyBytes());
        }
        EXPECT_LE(longest, 131072u) << way;
        // The copy keeps the background on its grid of 10 ms up to the latest arrival: about 1 kB a second of the way
        EXPECT_LE(static_cast<double>(largest), 8000.0 + 1100.0 * way) << way;
        if (!gives_up) { EXPECT_GT(longest, 131000u) << way; }
        EXPECT_EQ(q->state(240.0).value("held_given_for_good", 0), gives_up ? 1 : 0) << way;
        ASSERT_EQ(held, 135000u) << way;  // sent from 100 to 235
        std::vector<DelayFunction::Released> a, b;
        q->release(1e9, a);
        restored->release(1e9, b);
        ASSERT_EQ(a.size(), held);
        ASSERT_EQ(b.size(), held);
        std::vector<double> times(held);
        for (size_t k = 0; k < a.size(); k++) {
            EXPECT_EQ(a[k].time_received, b[k].time_received) << k;
            EXPECT_GE(a[k].time_received, held_arrivals[a[k].index] + 0.0001 - 1e-9) << k;
            times[a[k].index] = a[k].time_received;
        }
        // Given up, they leave from the end the stall had; else from their arrival after the clear
        EXPECT_NEAR(times[0], gives_up ? 700.0001 : 235.0 + 0.0001, 1e-9) << way;
        if (gives_up) {
            ASSERT_GT(given_up_at, 131000u);
            ASSERT_LT(given_up_at, 131200u);
            const size_t before = given_up_at - 100;
            for (size_t k = 1; k < before; k++) ASSERT_NEAR(times[k], times[k - 1] + 0.0001, 1e-9) << k;
            EXPECT_GT(times[before - 1], 713.0) << way;
            for (size_t k = given_up_at; k < held; k++) ASSERT_LT(times[k], 320.0) << k;
        }
        std::vector<double> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        for (size_t k = 1; k < held; k++) ASSERT_GE(sorted[k], sorted[k - 1] + 0.0001 - 1e-9) << way << " " << k;
    }
}

TEST(QueueHolding, InItsSteadyStateWithoutMessagesOnTheirWayAClearGivesTheTimesOfTheStallOfThatLength) {
    // A queue that goes back to its steady state (54 messages per second offered), the messages arriving when they
    // are sent: a stall of 10 s at 100 cleared at 104 gives every message the time of a queue given a stall of 4 s
    // at 100, bit for bit. (With messages on their way the times differ: what is scheduled again is simulated to the
    // end of the log, where the other queue goes back to its steady state at 104.)
    json steady = kBusLink;
    steady["propagation_delay"] = 0.002;
    steady["offered_messages_per_second"] = 54;
    std::vector<Arrival> arrivals;
    for (double t : poissonArrivals(54, static_cast<size_t>(54 * 140 * 1.2), 21))
        if (t < 140) arrivals.push_back({t, t});
    size_t held = 0;
    const auto got = runQueue(steady, 3, {{100.0, stall(10.0)}, {104.0, kClearPattern}}, arrivals, Owner::OnTime, &held);
    const auto reference = runQueue(steady, 3, {{100.0, stall(4.0)}, {104.0, kClearPattern}}, arrivals, Owner::None);
    EXPECT_GT(held, 100u);
    for (size_t i = 0; i < got.size(); i++) {
        ASSERT_EQ(got[i].lost, reference[i].lost) << i;
        if (!got[i].lost) { EXPECT_DOUBLE_EQ(got[i].time, reference[i].time) << i; }
    }
}

TEST(QueueHolding, AMessageLostUnderTheLongStallStaysLostAfterAClear) {
    // 10 ms per message, a buffer of 0.5 s. A stall from 10 to 20. 90 messages sent from 10.5 reach the link from 15
    // on, one every 5 ms: the stall keeps the first 50 (0.5 s of work) and loses the other 40. A clear at 11 ends the
    // stall: the 50 held leave from 15.01 one every 10 ms, and the 40 lost stay lost (a loss is decided once, when the
    // message reaches the queue), where a queue whose stall ended at 11 loses none (message k finds 0.01 + 0.005 k
    // of work, its own included)
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.5}};
    std::vector<Arrival> arrivals;
    for (int i = 0; i < 90; i++) arrivals.push_back({15.0 + 0.005 * i, 10.5 + 0.001 * i});
    arrivals.push_back({30.0, 12.0});  // the owner sees the time pass: the clear comes before the end of the stall
    const auto got = runQueue(link, 1, {{10.0, stall(10.0)}, {11.0, kClearPattern}}, arrivals, Owner::OnTime);
    const auto reference = runQueue(link, 1, {{10.0, stall(1.0)}}, arrivals, Owner::None);
    for (int i = 0; i < 90; i++) {
        EXPECT_FALSE(reference[i].lost) << i;
        EXPECT_EQ(got[i].lost, i >= 50) << i;
        if (i < 50) { EXPECT_NEAR(got[i].time, 15.01 + 0.01 * i, 1e-9) << i; }
    }
}

TEST(QueueHolding, AHeldMessageThatALongerStallPutsBeyondTheBufferIsLost) {
    // 10 ms per message, a buffer of 0.5 s. A stall from 10 to 20; n messages reach the link at 15 (sent at 10.5) and
    // are held. M, sent at 11, reaches it at 20.3: the stall is over then, but M waits behind the n held, which leave
    // from 20.01; it is held too. At 11.5 the stall is made 15 s long (to 26.5): scheduled again, M meets the n held
    // messages, n x 10 ms of work, plus its own service. With 45 messages that is 0.46 s: M leaves at 26.96, behind
    // them. With 50, 0.51 s: more than the buffer, and M is lost, as in a queue that had the long stall from the start
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.5}};
    for (int n : {45, 50}) {
        std::vector<Arrival> arrivals;
        for (int i = 0; i < n; i++) arrivals.push_back({15.0, 10.5});
        arrivals.push_back({20.3, 11.0});
        arrivals.push_back({40.0, 12.0});  // the owner sees the time pass: the command comes before the end of the stall
        arrivals.push_back({41.0, 41.0});
        size_t held = 0;
        const auto got = runQueue(link, 1, {{10.0, stall(10.0)}, {11.5, stall(15.0)}}, arrivals, Owner::OnTime, &held);
        const auto reference = runQueue(link, 1, {{10.0, stall(16.5)}}, arrivals, Owner::None);
        EXPECT_EQ(held, static_cast<size_t>(n + 2)) << n;  // with the message sent at 12, which ends after a pause starts
        EXPECT_EQ(got[n].lost, n == 50) << n;
        EXPECT_EQ(reference[n].lost, n == 50) << n;
        if (n == 45) {
            EXPECT_NEAR(got[n].time, 26.96, 1e-9);
            EXPECT_NEAR(reference[n].time, 26.96, 1e-9);
        }
    }
}

TEST(QueueHolding, AMessageLostWhenScheduledAgainStaysLostWhenScheduledOnceMore) {
    // As above with 50 messages, then the stall is cleared at 11.8: the queue schedules again what it saw since the
    // stall began. The 50 now reach an idle queue at 15; M, lost under the longer stall, stays lost
    const json link = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.5}};
    std::vector<Arrival> arrivals;
    for (int i = 0; i < 50; i++) arrivals.push_back({15.0, 10.5});
    arrivals.push_back({20.3, 11.0});
    arrivals.push_back({40.0, 12.0});
    arrivals.push_back({41.0, 41.0});
    const auto got = runQueue(link, 1, {{10.0, stall(10.0)}, {11.5, stall(15.0)}, {11.8, kClearPattern}}, arrivals, Owner::OnTime);
    for (int i = 0; i < 50; i++) {
        EXPECT_FALSE(got[i].lost) << i;
        EXPECT_NEAR(got[i].time, 15.0 + 0.01 * (i + 1), 1e-9) << i;
    }
    EXPECT_TRUE(got[50].lost);
}

TEST(QueueHolding, TheTriesToFoldStopAtTheLengthOfTheLog) {
    // 0.1 ms per message, 1000 messages a second from 100 under a stall of 600 s (a history of 100 s): 40 s upstream
    // until 231, 60 s after. The try at 131 072 entries (about 231) folds and leaves 40 000, the next try comes at
    // 80 000 (about 271), where 60 000 are behind a message on its way: more than half the log, no give-up, and the
    // next try is at 131 072, not at twice 80 000. The log never has more than 131 072 entries
    const json link = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}, {"history_window", 100.0}};
    auto q = makeQueue(link, 1);
    ASSERT_TRUE(q->setHolding(true));
    json config = link, command = stall(600.0);
    ASSERT_TRUE(q->reconfigure(command, config, 100.0, true));
    size_t longest = 0;
    const uint64_t folds = QueueDelay::folds_;
    for (size_t i = 0; i < 260000; i++) {
        const double t = 100.0 + static_cast<double>(i) / 1000.0;
        TestInfo info(t + (t < 231.0 ? 40.0 : 60.0), t);
        q->applyWithLoss(info);
        longest = std::max(longest, q->logLength());
    }
    EXPECT_GE(QueueDelay::folds_, folds + 2);
    EXPECT_GT(longest, 131000u);
    EXPECT_LE(longest, 131072u);
    EXPECT_FALSE(q->state(360.0).contains("held_given_for_good"));
}

namespace {

/** The eleven queues of the sweep of commands, with their arrivals: name, description, rate, delay upstream. */
struct FoldCase {
    std::string name;
    json description;
    double rate;
    double upstream;
};

std::vector<FoldCase> foldCases() {
    json link = kBusLink;
    link["max_backlog_seconds"] = 0.71;
    link["propagation_delay"] = 0.002;
    json no_buffer = kBusLink;
    no_buffer["propagation_delay"] = 0.002;
    const json servers = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.03}}}, {"servers", 3}, {"max_queue_messages", 60},
                          {"propagation_delay", 0.002}};
    json spread = link;
    spread["coupling_step"] = 1.0;
    const json flood = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 3.0}, {"background_load", 0.5}};
    json large_flood = flood;
    large_flood["max_backlog_seconds"] = 30.0;
    json messages = no_buffer;
    messages["max_queue_messages"] = 168;
    return {{"link", link, 54, 0.0},
            {"link, 3 s upstream", link, 54, 3.0},
            {"no buffer, 3 s upstream", no_buffer, 54, 3.0},
            {"no buffer, 0.7 s upstream", no_buffer, 54, 0.7},
            {"three servers, 3 s upstream", servers, 80, 3.0},
            {"spread, 3 s upstream", spread, 54, 3.0},
            {"flood, 3 s upstream", flood, 20, 3.0},
            {"large flood buffer, 3 s upstream", large_flood, 20, 3.0},
            {"large flood buffer", large_flood, 20, 0.0},
            {"message buffer, 3 s upstream", messages, 54, 3.0},
            {"link, sparse arrivals, 3 s upstream", link, 4, 3.0}};
}

}  // namespace

TEST(QueueHolding, AFoldedMessageMovesAsInASecondPassWhateverTheNumberOfCommands) {
    // Three to five commands that move the pauses while folded messages wait, built from the nine sequences of the
    // sweep: a later stall, then longer, then a clear; shorter, longer, shorter; a clear, a new stall, a clear; a
    // delayed stall moved earlier twice, then a clear; a stall ended early by a later one, then a longer one, then a
    // clear or not; five commands. On the eleven queues of the sweep (spread arrivals and floods among them), folded
    // from 2, 8 and 256 entries on: every message gets the outcome and the time, to the bit, of the queue that never
    // folds. A pause that is over is taken out of the copy between two commands while folded messages wait for a
    // later one (the 'stall ended early' sequences)
    const std::vector<std::pair<std::string, std::vector<TimedCommand>>> sequences = {
        {"a later stall, longer, clear", {{100.0, stall(10.0)}, {102.0, stall(5.0, 2.0)}, {103.5, stall(10.0)}, {106.0, kClearPattern}}},
        {"shorter, longer, shorter", {{100.0, stall(10.0)}, {101.5, stall(1.0)}, {102.0, stall(8.0)}, {104.0, stall(0.5)}}},
        {"clear, stall, clear", {{100.0, stall(10.0)}, {103.0, kClearPattern}, {104.0, stall(3.0)}, {105.5, kClearPattern}}},
        {"a delayed stall moved earlier twice, clear", {{100.0, stall(10.0, 6.0)}, {101.0, stall(10.0, 4.0)}, {102.0, stall(10.0, 1.0)}, {108.0, kClearPattern}}},
        {"ended early by a later one, longer", {{100.0, stall(10.0)}, {101.1, stall(12.0, 0.5)}, {102.6, stall(30.0)}}},
        {"ended early by a later one, longer, clear", {{100.0, stall(10.0)}, {101.1, stall(12.0, 0.5)}, {102.6, stall(30.0)}, {104.05, kClearPattern}}},
        {"five commands", {{100.0, stall(10.0)}, {101.0, stall(4.0, 0.5)}, {102.0, stall(6.0)}, {103.5, kClearPattern}, {104.0, stall(2.0)}}},
    };
    for (const auto& c : foldCases()) {
        std::vector<Arrival> arrivals;
        for (double t : poissonArrivals(c.rate, static_cast<size_t>(c.rate * 140 * 1.2), 21))
            if (t < 140) arrivals.push_back({t + c.upstream, t});
        for (const auto& [sequence, commands] : sequences)
            for (size_t fold_first : {size_t(2), size_t(8), size_t(256)})
                for (Owner owner : {Owner::OnTime, Owner::Late})
                    foldsChangeNothing(c.description, arrivals, commands, c.name + ", " + sequence + ", folds from " + std::to_string(fold_first), false, owner,
                                       fold_first);
    }
}

TEST(QueueHolding, AStallEndedEarlyThenMovedTwiceMovesNoFoldedMessageIntoAStall) {
    // A stall of 10 s at 100; at 101.1 a stall of 12 s from 101.6 (the first one ends then); at 102.6 a stall of 30 s;
    // and a clear at 104.05 or not. 200 and 1000 messages a second, Poisson, on one server busy half the time and on
    // three, arriving when sent or 0.35 s later, folded as the queue does (from 256 entries on): every message gets the
    // time of the queue that never folds, to the bit, and none sent after 100 leaves while a stall is in force
    const std::vector<std::pair<std::vector<TimedCommand>, std::vector<std::pair<double, double>>>> sequences = {
        {{{100.0, stall(10.0)}, {101.1, stall(12.0, 0.5)}, {102.6, stall(30.0)}}, {{100.0, 101.1}, {101.6, 132.6}}},
        {{{100.0, stall(10.0)}, {101.1, stall(12.0, 0.5)}, {102.6, stall(30.0)}, {104.05, kClearPattern}}, {{100.0, 101.1}, {101.6, 104.05}}},
        {{{100.0, stall(10.0)}, {101.1, stall(5.0, 1.9)}, {104.0, kClearPattern}}, {{100.0, 101.1}, {103.0, 104.0}}},
    };
    for (double rate : {200.0, 1000.0}) {
        for (size_t servers : {size_t(1), size_t(3)}) {
            json link = {{"type", "queue"}, {"link_rate_bps", rate * 300 * 8 / 0.5}, {"message_size_bytes", 300}};
            if (servers > 1) link["servers"] = servers;
            for (double upstream : {0.0, 0.35}) {
                std::vector<Arrival> arrivals;
                for (double t : poissonArrivals(rate, static_cast<size_t>(rate * 140 * 1.3), 21))
                    if (t >= 90 && t < 140) arrivals.push_back({t + upstream, t});
                for (const auto& [commands, stalls] : sequences) {
                    for (Owner owner : {Owner::OnTime, Owner::Late}) {
                        const std::string name = std::to_string(rate) + "/s, " + std::to_string(servers) + " servers, " + std::to_string(upstream) +
                                                 " s upstream, " + std::to_string(commands.size()) + " commands";
                        const auto got = foldsChangeNothing(link, arrivals, commands, name, true, owner, QueueDelay::kFoldFirst);
                        size_t in_a_stall = 0;
                        for (size_t i = 0; i < got.size(); i++) {
                            if (got[i].lost || arrivals[i].sent < 100.0) continue;
                            for (const auto& [start, end] : stalls)
                                if (got[i].time > start && got[i].time <= end) in_a_stall++;
                        }
                        EXPECT_EQ(in_a_stall, 0u) << name;
                    }
                }
            }
        }
    }
}

TEST(QueueHolding, WithSpreadArrivalsAFoldedMessageMovesFromTheInstantItMetTheServers) {
    // With 'coupling_step' a message meets the servers at an instant of its step, before its arrival. A stall of 10 s
    // at 100 is ended at 102 by a stall of 12 s that starts at 102.5 (then made longer, then cleared, or not): a
    // message that met the servers before the first stall and arrived in it is folded, waits, and has its work done
    // between the two stalls. Its work is counted from the instant it met the servers, not from its arrival: every
    // message gets the time of the queue that never folds, to the bit
    const std::vector<std::vector<TimedCommand>> sequences = {
        {{100.0, stall(10.0)}, {102.0, stall(12.0, 0.5)}},
        {{100.0, stall(10.0)}, {102.0, stall(12.0, 0.5)}, {103.0, stall(30.0)}, {104.05, kClearPattern}},
    };
    for (double step : {0.5, 1.0}) {
        for (double rate : {200.0, 500.0}) {
            const json link = {{"type", "queue"}, {"link_rate_bps", rate * 300 * 8 / 0.5}, {"message_size_bytes", 300}, {"coupling_step", step}};
            std::vector<Arrival> arrivals;
            for (double t : poissonArrivals(rate, static_cast<size_t>(rate * 140 * 1.3), 21))
                if (t >= 90 && t < 140) arrivals.push_back({t, t});
            for (const auto& commands : sequences)
                for (size_t fold_first : {size_t(2), QueueDelay::kFoldFirst})
                    for (Owner owner : {Owner::OnTime, Owner::Late})
                        foldsChangeNothing(link, arrivals, commands,
                                           "step " + std::to_string(step) + ", " + std::to_string(rate) + "/s, " + std::to_string(commands.size()) +
                                               " commands, folds from " + std::to_string(fold_first),
                                           true, owner, fold_first);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The steady state after a contingency, with spread arrivals: the element is in its steady state again only once
// the schedule holds no work where its next message will stand, which with spread arrivals is behind its arrival
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// Mean time in the element of the messages that arrive in the second after the end of a contingency. Poisson messages
// (54 per second) reach the queue 'upstream' seconds after they are sent; 'command' is sent at 100 and what it brings
// ends at 'end'.
double meanAfterAContingency(json description, const json& command, double end, double upstream, uint64_t seed) {
    auto q = makeQueue(description, 3);
    double sum = 0.0;
    size_t messages = 0;
    bool commanded = false;
    for (double sent : poissonArrivals(54, 54 * 140, seed)) {
        if (sent >= 130.0) break;
        if (!commanded && sent >= 100.0) {
            sendCommand(*q, description, command, 100.0);
            commanded = true;
        }
        const double arrival = sent + upstream;
        TestInfo info(arrival, sent);
        if (q->applyWithLoss(info) || arrival < end || arrival >= end + 1.0) continue;
        sum += info.time_received - arrival;
        messages++;
    }
    return messages > 0 ? sum / static_cast<double>(messages) : 0.0;
}

json spreadBusLink(bool steady) {
    json description = kBusLink;
    description["propagation_delay"] = 0.002;
    description["coupling_step"] = 1.0;
    description["max_backlog_seconds"] = 2.0;
    if (steady) description["offered_messages_per_second"] = 54;
    return description;
}

// The same contingency on the queue with a steady state and on the same queue without one, over 20 streams of messages
struct WithAndWithoutSteadyState {
    double steady = 0.0;
    double simulated = 0.0;
};

WithAndWithoutSteadyState afterAContingency(const json& command, double end, double upstream) {
    WithAndWithoutSteadyState mean;
    for (uint64_t seed = 30; seed < 50; seed++) {
        mean.steady += meanAfterAContingency(spreadBusLink(true), command, end, upstream, seed) / 20.0;
        mean.simulated += meanAfterAContingency(spreadBusLink(false), command, end, upstream, seed) / 20.0;
    }
    return mean;
}

}  // namespace

TEST(SteadyStateQueue, WithSpreadArrivalsItWaitsForWhatAStallHeldBeforeItsClosedForm) {
    // A stall of 4 s holds up to about 200 messages (4.2 ms each). The messages that arrive in the second after its
    // end wait behind them, as they do in the same queue without a steady state: more than half a second on average.
    // Served by the closed form while the others are queued, they would take 7 ms and leave before them.
    const json stall = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 4.0}};
    for (double upstream : {0.0, 0.3, 3.0}) {
        const auto mean = afterAContingency(stall, 104.0, upstream);
        ASSERT_GT(mean.simulated, 0.5) << "upstream " << upstream;
        EXPECT_GT(mean.steady, 0.7 * mean.simulated) << "upstream " << upstream;
        EXPECT_LT(mean.steady, 1.3 * mean.simulated) << "upstream " << upstream;
    }
}

TEST(SteadyStateQueue, WithSpreadArrivalsItWaitsForWhatAFloodLeftBeforeItsClosedForm) {
    // A flood at 150 % of the capacity for 10 s fills the buffer of 2 s: the messages that arrive in the second after
    // its end wait behind what it left, as they do in the same queue without a steady state.
    const json flood = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 0}, {"duration", 10}};
    for (double upstream : {0.0, 0.3, 3.0}) {
        const auto mean = afterAContingency(flood, 110.0, upstream);
        ASSERT_GT(mean.simulated, 0.5) << "upstream " << upstream;
        EXPECT_GT(mean.steady, 0.7 * mean.simulated) << "upstream " << upstream;
        EXPECT_LT(mean.steady, 1.3 * mean.simulated) << "upstream " << upstream;
    }
}

TEST(SteadyStateQueue, WithSpreadArrivalsAndSendTimesWithoutInformationItGoesBackToItsClosedForm) {
    // A caller whose send times carry no information (all 0 here): the stream of the element places nothing, each
    // message stands on its own within the step that ends at its arrival. After a stall the element is in its steady
    // state again once what the stall held has left, as the same element without spread arrivals is; traffic that
    // goes on does not keep it simulated.
    const json stall = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 4.0}};
    for (bool spread : {false, true}) {
        json description = spreadBusLink(true);
        if (!spread) description.erase("coupling_step");
        auto q = makeQueue(description, 3);
        double sum = 0.0;
        size_t messages = 0;
        bool commanded = false;
        for (double arrival : poissonArrivals(54, 54 * 260, 31)) {
            if (arrival >= 240.0) break;
            if (!commanded && arrival >= 100.0) {
                sendCommand(*q, description, stall, 100.0);
                commanded = true;
            }
            TestInfo info(arrival, 0.0);
            if (q->applyWithLoss(info) || arrival < 180.0) continue;
            sum += info.time_received - arrival;
            messages++;
        }
        EXPECT_EQ(q->state(239.0).at("mode"), "steady_state") << (spread ? "spread arrivals" : "no spread arrivals");
        EXPECT_EQ(q->historySize(), 0u) << (spread ? "spread arrivals" : "no spread arrivals");
        ASSERT_GT(messages, 2000u);
        // One server at a constant 4.2 ms and 54 messages per second: the M/D/1 wait, the service and the propagation
        const double utilisation = 54 * 300 * 8 / 570000.0, service = 300 * 8 / 570000.0;
        EXPECT_NEAR(sum / static_cast<double>(messages), service + utilisation * service / (2 * (1 - utilisation)) + 0.002, 0.0005);
    }
}
