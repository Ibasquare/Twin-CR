/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the backup path of an element: the real graph and its elements, driven by the event loop of the
// orchestrator, receive the characteristics a command carries (checked, then put in place, as the scenario handler
// does) and carry the messages as the information flow model carries them. No broker, no logger, no grid simulator.

#include "CommunicationElements.h"
#include "CommunicationLinks.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "NetworkGenerator.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <toml++/toml.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <type_traits>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;

namespace {

void nothing() {}

constexpr double kInf = std::numeric_limits<double>::infinity();

json pattern(const std::string& name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

json failure(double duration = kInf, double delay = 0.0) {
    json p = pattern("failure");
    if (std::isfinite(duration)) p["duration"] = duration;
    if (delay > 0) p["delay"] = delay;
    return p;
}

json fixedDelay(double delay) { return {{"type", "fixed"}, {"delay", delay}}; }

const json kClear = {{"type", "pattern"}, {"pattern", "clear"}};

// The delays of the two paths of the link ROUTER -> SCADA: a message tells by its delay the path it took
constexpr double kPrimaryDelay = 0.1;
constexpr double kBackupDelay = 0.5;

json backup(double switchover, json extra = json::object()) {
    json b = {{"switchover", switchover}, {"delay_function", fixedDelay(kBackupDelay)}};
    b.update(extra);
    return b;
}

// An outage process with constant durations: down from 'first' for 'down' seconds, then up for 'up' seconds, and so on
json outages(double first, double down, double up = 1000.0) {
    return {{"type", "outage_repair"}, {"first_transition_at", first},
            {"up_duration", {{"type", "fixed"}, {"value", up}}}, {"down_duration", {{"type", "fixed"}, {"value", down}}}};
}

// RTU_1 (an RTU) sends to the SCADA through ROUTER. The SCADA watches the path to RTU_1 (both directions of both
// links): when it becomes available again, it sends a general interrogation (CG).
const json kNetwork = {
    {"links",
     {{{"from", "RTU_1"}, {"fromtype", "RTU"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "ROUTER"}, {"fromtype", "ROUTER"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
};

struct Delivery {
    std::string id;
    double time_received;
    bool operator==(const Delivery&) const = default;
};

std::ostream& operator<<(std::ostream& os, const Delivery& d) { return os << d.id << " at " << d.time_received; }

// The first difference between two lists of deliveries, or "" if they are the same
std::string firstDifference(const std::vector<Delivery>& got, const std::vector<Delivery>& expected) {
    for (size_t i = 0; i < std::max(got.size(), expected.size()); i++) {
        std::ostringstream os;
        if (i >= got.size()) os << "missing from " << i << ": " << expected[i];
        else if (i >= expected.size()) os << "extra from " << i << ": " << got[i];
        else if (!(got[i] == expected[i])) os << "at " << i << ": " << got[i] << " instead of " << expected[i];
        else continue;
        return os.str();
    }
    return "";
}

class BackupPaths : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_backup_" + std::to_string(getpid()) + "_" + test->name());
            std::filesystem::create_directories(dir_);
            spdlog::set_level(spdlog::level::warn);
            fresh(kNetwork);
        }

        void TearDown() override {
            graph_.reset();
            std::filesystem::remove_all(dir_);
        }

        // A fresh run of the network 'network' from t = 0
        void fresh(const json& network) {
            std::ofstream(dir_ / "cyber_config.json") << network.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261217);
            subscribe();
            sent_.clear();
            delivered_.clear();
            judged_.clear();
            interrogations_.clear();
        }

        // A fresh orchestrator at simulation time t: an empty event queue, as at the start of a run or after a restore
        void start(double t) {
            Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_backup_test");
        }

        void subscribe() {
            Orchestrator::get().subscribe<MeasurementSent>([this](const MeasurementSent& sent) { carry<MeasurementReceived>(sent); });
            Orchestrator::get().subscribe<ControlSent>([this](const ControlSent& sent) {
                if (sent.id == "CG") interrogations_.push_back(now());
                carry<ControlReceived>(sent);
            });
            // A message is recorded when its time is known: when it is sent, or when an element that held it lets it
            // go. So a dump, which does not keep the deliveries waiting in the event queue, loses none of them.
            Orchestrator::get().subscribe<MeasurementReceived>([this](const MeasurementReceived& m) {
                if (!judged_.contains(m.id)) delivered_.push_back({m.id, m.time_received});
            });
        }

        template <class Received, class Sent>
        void carry(const Sent& sent) {
            Received received(sent, now());
            if (graph_->propagate<NetworkGraph::From::kStart>(received)) return;  // the code of the information flow model
            if constexpr (std::is_same_v<Received, MeasurementReceived>) {
                judged_.insert(received.id);
                delivered_.push_back({received.id, received.time_received});
            }
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        // Let the simulation run to time t: every event due by then is processed, and the clock shows t
        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        CommunicationLink& link(const std::string& from = "ROUTER", const std::string& to = "SCADA") { return graph_->getLinkOrThrow(from, to); }

        // A command for a link, as the scenario handler passes it on: checked first, then put in place
        void command(const json& characteristics, const std::string& from = "ROUTER", const std::string& to = "SCADA") {
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Execute);
        }

        std::string refusal(const json& characteristics, const std::string& from = "ROUTER", const std::string& to = "SCADA") {
            try {
                graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            } catch (const std::invalid_argument& e) {
                return e.what();
            }
            return "";
        }

        // The link from RTU_1 delays every message by 'upstream'; the link to the SCADA has its primary delay and the
        // backup 'b' (none if null)
        void configure(double upstream, const json& b, json primary = json::object()) {
            upstream_ = upstream;
            if (upstream > 0) command({{"delay_function", fixedDelay(upstream)}}, "RTU_1", "ROUTER");
            primary["delay_function"] = fixedDelay(kPrimaryDelay);
            if (!b.is_null()) primary["backup"] = b;
            command(primary);
        }

        // RTU_1 sends the measurement 'id' to the SCADA, now
        void send(const std::string& id) {
            sent_[id] = now();
            Orchestrator::get().emit(MeasurementSent(id, Value(1.0), now(), "SCADA", graph_->getPath("RTU_1", "SCADA"), "topic", std::nullopt));
        }

        /**
         * One message every 'step' seconds of clock from 'from' to 'to' (excluded); each action runs at its time, before
         * the message of that instant. Then everything is let arrive. Returns the path of each message, in the order
         * they were sent: P primary, B backup, L lost, ? another delay.
         */
        std::string paths(double from, double to, double step, std::multimap<double, std::function<void()>> actions = {}) {
            std::vector<std::string> ids;
            auto next = actions.begin();
            const auto runActionsUpTo = [&](double t) {
                while (next != actions.end() && next->first <= t) {
                    at(next->first);
                    next->second();
                    ++next;
                }
            };
            for (int k = 0;; k++) {
                const double t = from + k * step;
                if (t >= to - 1e-12) break;
                runActionsUpTo(t);
                at(t);
                const std::string id = "M" + std::to_string(ids.size() + offset_);
                send(id);
                ids.push_back(id);
            }
            runActionsUpTo(kInf);
            at(std::max(now(), to) + 20.0);
            offset_ += ids.size();
            std::string result;
            for (const auto& id : ids) result += pathOf(id);
            return result;
        }

        char pathOf(const std::string& id) const {
            const auto it = std::find_if(delivered_.begin(), delivered_.end(), [&id](const Delivery& d) { return d.id == id; });
            if (it == delivered_.end()) return 'L';
            const double delay = it->time_received - sent_.at(id) - upstream_;
            if (std::abs(delay - kPrimaryDelay) < 1e-9) return 'P';
            if (std::abs(delay - kBackupDelay) < 1e-9) return 'B';
            return '?';
        }

        static std::string repeat(char c, size_t n) { return std::string(n, c); }

        json backupState() { return link().getElementState().value("backup", json()); }

        std::string dump() {
            std::ostringstream os(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(os);
                ar(*graph_);
            }
            return os.str();
        }

        // The network as a dump taken now gives it back, under a fresh orchestrator at the same time
        void restoreNow() {
            const std::string data = dump();
            const double t = now();
            start(t);
            graph_ = std::make_unique<NetworkGraph>();
            std::istringstream is(data, std::ios::binary);
            ser20::BinaryInputArchive ar(is);
            ar(*graph_);
            subscribe();
        }

        std::filesystem::path dir_;
        std::unique_ptr<NetworkGraph> graph_;
        double upstream_ = 0.0;
        size_t offset_ = 0;
        std::map<std::string, double> sent_;
        std::vector<Delivery> delivered_;
        std::set<std::string> judged_;      // messages recorded when sent
        std::vector<double> interrogations_;  // clock times of the general interrogations sent by the SCADA
};

}  // namespace

// --- Failover and return ------------------------------------------------------------------------------------------------

TEST_F(BackupPaths, ACommandedFailureIsLostForTheSwitchoverThenCarriedByTheBackupUntilTheRepair) {
    configure(0.0, backup(5));
    at(1.0);
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 15) + repeat('P', 10));
}

TEST_F(BackupPaths, AFailureWithoutDurationIsCarriedUntilItIsCleared) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure()}}); }}, {30, [&] { command({{"drop_function", kClear}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 15) + repeat('P', 10));
}

TEST_F(BackupPaths, AFailureThatStartsLaterFailsOverFromItsStart) {
    // Sent at t = 5, starting 5 s later ("delay"), as a command with a t_start in the future would
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 40, 1, {{5, [&] { command({{"drop_function", failure(20, 5)}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 15) + repeat('P', 10));
    EXPECT_EQ(paths(40, 80, 1), repeat('P', 40));
}

TEST_F(BackupPaths, ARandomOutageProcessFailsOverAndComesBackByItself) {
    // Down from 10 to 30, then up for 1000 s
    configure(0.0, backup(5), {{"drop_function", outages(10, 20)}});
    EXPECT_EQ(paths(0, 40, 1), repeat('P', 10) + repeat('L', 5) + repeat('B', 15) + repeat('P', 10));
}

TEST_F(BackupPaths, ARepeatedOutageFailsOverEachTime) {
    // Down 10-20, 30-40, 50-60, ...
    configure(0.0, backup(4), {{"drop_function", outages(10, 10, 10)}});
    const std::string cycle = repeat('L', 4) + repeat('B', 6) + repeat('P', 10);
    EXPECT_EQ(paths(0, 70, 1), repeat('P', 10) + cycle + cycle + cycle);
}

TEST_F(BackupPaths, AnOutageShorterThanTheSwitchoverNeverReachesTheBackup) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 20, 1, {{10, [&] { command({{"drop_function", failure(3)}}); }}}), repeat('P', 10) + repeat('L', 3) + repeat('P', 7));
    fresh(kNetwork);
    configure(0.0, backup(5), {{"drop_function", outages(10, 3)}});
    EXPECT_EQ(paths(0, 20, 1), repeat('P', 10) + repeat('L', 3) + repeat('P', 7));
}

TEST_F(BackupPaths, AnOutageAsLongAsTheSwitchoverNeverReachesTheBackup) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 20, 1, {{10, [&] { command({{"drop_function", failure(5)}}); }}}), repeat('P', 10) + repeat('L', 5) + repeat('P', 5));
}

TEST_F(BackupPaths, WithASwitchoverOfZeroNothingIsLost) {
    configure(0.0, backup(0));
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}}), repeat('P', 10) + repeat('B', 20) + repeat('P', 10));
    fresh(kNetwork);
    configure(0.0, backup(0), {{"drop_function", outages(10, 20)}});
    EXPECT_EQ(paths(0, 40, 1), repeat('P', 10) + repeat('B', 20) + repeat('P', 10));
    EXPECT_TRUE(interrogations_.empty());  // never unavailable
}

TEST_F(BackupPaths, WithoutABackupTheOutageLosesEverything) {
    configure(0.0, json());
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}}), repeat('P', 10) + repeat('L', 20) + repeat('P', 10));
}

// --- Message times ahead of the clock ---------------------------------------------------------------------------------

namespace {

// The path of a message that reaches the link at 'te', on a link down on [down, up) with a switchover 's'
char expectedPath(double te, double down, double up, double s) {
    if (te < down || te >= up) return 'P';
    return te >= down + s ? 'B' : 'L';
}

}  // namespace

TEST_F(BackupPaths, BehindAnUpstreamDelayShorterOrLongerThanTheSwitchoverTheProcessIsFollowedExactly) {
    // An outage process is known in advance: the carrying interval is set one transition ahead, so a message that
    // reaches the link ahead of the clock takes the path of its own time, around the outage, the end of the switchover
    // and the repair
    for (double upstream : {0.25, 2.25, 7.75, 12.25}) {
        fresh(kNetwork);
        configure(upstream, backup(5), {{"drop_function", outages(20, 20)}});
        const std::string got = paths(0, 60, 0.5);
        std::string expected;
        for (int k = 0; k < 120; k++) expected += expectedPath(0.5 * k + upstream, 20, 40, 5);
        EXPECT_EQ(got, expected) << "upstream delay " << upstream;
    }
}

TEST_F(BackupPaths, BehindAnUpstreamDelayACommandedFailureActsOnTheMessagesSentFromIt) {
    // A message is judged when it is sent: one sent before the command crosses the link as it was then
    for (double upstream : {2.25, 7.75}) {
        fresh(kNetwork);
        configure(upstream, backup(5));
        const std::string got = paths(0, 60, 0.5, {{10, [&] { command({{"drop_function", failure(20)}}); }}});
        std::string expected;
        for (int k = 0; k < 120; k++) {
            const double sent = 0.5 * k;
            expected += sent < 10 ? 'P' : expectedPath(sent + upstream, 10, 30, 5);
        }
        EXPECT_EQ(got, expected) << "upstream delay " << upstream;
    }
}

TEST_F(BackupPaths, AnOutageShorterThanTheUpstreamDelayIsTheKnownLimit) {
    // Down from 20 to 24, switchover 1. The interval is set one transition ahead: until the clock reaches the outage,
    // its end is not known. Behind an upstream delay of 1.5 s every message is judged after the outage started; behind
    // 8 s, those that reach the link in [24, 28) were judged before it and take the backup.
    fresh(kNetwork);
    configure(1.5, backup(1), {{"drop_function", outages(20, 4)}});
    std::string expected;
    for (int k = 0; k < 80; k++) expected += expectedPath(0.5 * k + 1.5, 20, 24, 1);
    EXPECT_EQ(paths(0, 40, 0.5), expected);

    fresh(kNetwork);
    configure(8.0, backup(1), {{"drop_function", outages(20, 4)}});
    expected.clear();
    for (int k = 0; k < 80; k++) {
        const double te = 0.5 * k + 8.0;
        expected += te >= 24 && te < 28 ? 'B' : expectedPath(te, 20, 24, 1);
    }
    EXPECT_EQ(paths(0, 40, 0.5), expected);
}

TEST_F(BackupPaths, ARepairFollowedSoonByAnotherOutageIsTheKnownLimitToo) {
    // Down 20-30, up 30-32, down 32-42 (switchover 1). Until the clock reaches the repair at 30, the next outage is
    // not known: behind an upstream delay of 4 s the messages that reach the link in [33, 34) take the primary and are
    // lost; behind 0.5 s they take the backup.
    for (double upstream : {0.5, 4.0}) {
        fresh(kNetwork);
        configure(upstream, backup(1), {{"drop_function", outages(20, 10, 2)}});
        std::string expected;
        for (int k = 0; k < 80; k++) {
            const double te = 0.5 * k + upstream;
            char c = te < 32 ? expectedPath(te, 20, 30, 1) : expectedPath(te, 32, 42, 1);
            if (upstream > 3 && te >= 33 && te < 34) c = 'L';
            expected += c;
        }
        EXPECT_EQ(paths(0, 40, 0.5), expected) << "upstream delay " << upstream;
    }
}

TEST_F(BackupPaths, DuringTheSwitchoverEachDropFunctionDecidesByTheTimeOfTheMessage) {
    // Messages ahead of the clock by 3 s reach the link during the switchover, around the outage and the repair: the
    // primary's function decides by their time, whatever the moment it is called (an outage process, a failure
    // pattern, a periodic outage, flapping drawn from its stream)
    for (const json& drop : {outages(20, 10), json(pattern("periodic_outage", {{"delay", 20}, {"down", 10}, {"period", 30}, {"cycles", 1}}))}) {
        fresh(kNetwork);
        configure(3.0, backup(6), {{"drop_function", drop}});
        std::string expected;
        for (int k = 0; k < 80; k++) expected += expectedPath(0.5 * k + 3.0, 20, 30, 6);
        EXPECT_EQ(paths(0, 40, 0.5), expected) << drop.dump();
    }
}

// --- Availability and general interrogation ---------------------------------------------------------------------------

TEST_F(BackupPaths, ThePathIsUnavailableForTheSwitchoverOnlyAndInterrogatedOnceAfterIt) {
    configure(0.0, backup(5));
    at(10.0);
    command({{"drop_function", failure(20)}});
    EXPECT_FALSE(link().isAvailable());
    at(14.9);
    EXPECT_FALSE(link().isAvailable());
    EXPECT_TRUE(interrogations_.empty());
    at(15.0);
    EXPECT_TRUE(link().isAvailable());
    EXPECT_EQ(interrogations_, std::vector<double>{15.0});
    at(29.0);
    EXPECT_TRUE(link().isAvailable());
    at(60.0);  // the repair at 30 is not an interruption
    EXPECT_TRUE(link().isAvailable());
    EXPECT_EQ(interrogations_, std::vector<double>{15.0});
}

TEST_F(BackupPaths, WithARandomOutageTheInterrogationFollowsTheSwitchover) {
    configure(0.0, backup(4), {{"drop_function", outages(10, 10, 10)}});
    at(75.0);
    EXPECT_EQ(interrogations_, (std::vector<double>{14.0, 34.0, 54.0, 74.0}));
}

TEST_F(BackupPaths, WithoutABackupTheInterrogationFollowsTheRepair) {
    configure(0.0, json(), {{"drop_function", outages(10, 10, 10)}});
    at(75.0);
    EXPECT_EQ(interrogations_, (std::vector<double>{20.0, 40.0, 60.0}));
}

TEST_F(BackupPaths, ABackupThatGoesDownWhileItCarriesMakesTheElementUnavailableUntilItIsBack) {
    configure(0.0, backup(5));
    const std::string got = paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }},
                                             {20, [&] { command({{"backup", {{"drop_function", failure(4)}}}}); }}});
    EXPECT_EQ(got, repeat('P', 10) + repeat('L', 5) + repeat('B', 5) + repeat('L', 4) + repeat('B', 6) + repeat('P', 10));
    EXPECT_EQ(interrogations_, (std::vector<double>{15.0, 24.0}));
}

TEST_F(BackupPaths, ABackupDownWhenTheSwitchoverEndsLeavesTheElementUnavailable) {
    configure(0.0, backup(5, {{"drop_function", outages(12, 10)}}));  // the backup is down from 12 to 22
    at(10.0);
    command({{"drop_function", failure(20)}});
    at(16.0);
    EXPECT_FALSE(link().isAvailable());
    at(21.9);
    EXPECT_FALSE(link().isAvailable());
    at(22.0);
    EXPECT_TRUE(link().isAvailable());
    EXPECT_EQ(interrogations_, std::vector<double>{22.0});
    const json state = backupState();
    EXPECT_EQ(state.at("carrying"), true);
    EXPECT_EQ(state.at("available"), true);
}

TEST_F(BackupPaths, ABackupInOneDirectionOnlyLeavesThePathUnavailableWhenBothFail) {
    configure(0.0, backup(5));
    at(10.0);
    command({{"drop_function", failure(20)}});
    command({{"drop_function", failure(20)}}, "SCADA", "ROUTER");
    at(20.0);
    EXPECT_TRUE(link().isAvailable());  // the link to the SCADA is carried by its backup
    EXPECT_FALSE(link("SCADA", "ROUTER").isAvailable());
    EXPECT_TRUE(interrogations_.empty());
    at(31.0);
    EXPECT_EQ(interrogations_, std::vector<double>{30.0});
}

TEST_F(BackupPaths, ABackupInOneDirectionOnlyIsReportedOnceAtLoad) {
    std::ostringstream log;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(log);
    auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    spdlog::set_level(spdlog::level::info);
    json network = kNetwork;
    network["links_characteristics"] = {{{"from", "ROUTER"}, {"to", "SCADA"}, {"backup", backup(5)}},
                                        {{"from", "RTU_1"}, {"to", "ROUTER"}, {"backup", backup(5)}},
                                        {{"from", "ROUTER"}, {"to", "RTU_1"}, {"backup", backup(5)}}};
    fresh(network);
    spdlog::set_default_logger(previous);
    spdlog::set_level(spdlog::level::warn);
    const std::string text = log.str();
    size_t count = 0;
    for (size_t at = text.find("one direction"); at != std::string::npos; at = text.find("one direction", at + 1)) count++;
    EXPECT_EQ(count, 1u) << text;
    EXPECT_NE(text.find("ROUTER"), std::string::npos) << text;
    EXPECT_EQ(link().getElementConfig().at("backup").at("switchover"), 5.0);
}

// --- Commands -------------------------------------------------------------------------------------------------------------

TEST_F(BackupPaths, AClearDuringTheSwitchoverBringsTrafficBackToThePrimaryAtOnce) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 30, 1, {{10, [&] { command({{"drop_function", failure()}}); }}, {12, [&] { command({{"drop_function", kClear}}); }}}),
              repeat('P', 10) + repeat('L', 2) + repeat('P', 18));
    EXPECT_EQ(interrogations_, std::vector<double>{12.0});
    EXPECT_FALSE(backupState().contains("carries_from"));
}

TEST_F(BackupPaths, AClearWhileTheBackupCarriesBringsTrafficBackToThePrimaryAtOnce) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 30, 1, {{10, [&] { command({{"drop_function", failure()}}); }}, {20, [&] { command({{"drop_function", kClear}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 5) + repeat('P', 10));
    EXPECT_EQ(interrogations_, std::vector<double>{15.0});
}

TEST_F(BackupPaths, ASecondFailureDuringAnOutageKeepsTheBackupUntilTheLaterRepair) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 50, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}, {20, [&] { command({{"drop_function", failure(20)}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 25) + repeat('P', 10));
    EXPECT_EQ(interrogations_, std::vector<double>{15.0});
}

TEST_F(BackupPaths, PatternsAndClearOnTheBackup) {
    // A failure laid over the backup's function, then its clear; a latency on the backup's queue
    json queue = {{"type", "queue"}, {"link_rate_bps", 1e13}, {"message_size_bytes", 1}, {"propagation_delay", kBackupDelay}};
    configure(0.0, {{"switchover", 5}, {"delay_function", queue}, {"drop_function", {{"type", "random"}, {"value", 0.0}}}});
    const std::string got = paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(30)}}); }},
                                             {20, [&] { command({{"backup", {{"drop_function", failure()}}}}); }},
                                             {24, [&] { command({{"backup", {{"drop_function", kClear}}}}); }}});
    EXPECT_EQ(got.substr(0, 30), repeat('P', 10) + repeat('L', 5) + "BBBB" + "B" + repeat('L', 4) + repeat('B', 6));
    const json config = link().getElementConfig().at("backup");
    EXPECT_EQ(config.at("drop_function"), (json{{"type", "random"}, {"value", 0.0}}));  // the clear gave it back
    // The queue of the backup takes the latency in place
    command({{"drop_function", failure()}});
    at(now() + 6.0);
    command({{"backup", {{"delay_function", pattern("latency", {{"extra_delay", 0.25}})}}}});
    EXPECT_EQ(link().getElementConfig().at("backup").at("delay_function").at("type"), "queue");
    MeasurementSent sent("X", Value(1.0), now(), "SCADA", {}, "topic", std::nullopt);
    MeasurementReceived received(sent, now());
    ASSERT_FALSE(link().apply(received));
    EXPECT_NEAR(received.time_received - now(), kBackupDelay + 0.25, 1e-6);
}

TEST_F(BackupPaths, AnOutageOfBothPathsInOneCommandLeavesTheElementUnavailableForTheWholeOutage) {
    // The form the Argus card sends for an outage without a usable backup path: the same pattern on both
    configure(0.0, backup(5));
    const json p = pattern("router_failure", {{"delay", 2}, {"duration", 20}});
    EXPECT_EQ(paths(0, 40, 1, {{8, [&] { command({{"drop_function", p}, {"backup", {{"drop_function", p}}}}); }}}),
              repeat('P', 10) + repeat('L', 20) + repeat('P', 10));
    EXPECT_EQ(interrogations_, std::vector<double>{30.0});
    EXPECT_EQ(link().getElementConfig().at("backup").at("switchover"), 5.0);  // only what the block names changed
    EXPECT_EQ(link().getElementConfig().at("backup").at("delay_function"), fixedDelay(kBackupDelay));
}

TEST_F(BackupPaths, AFailureOnABackupWithoutDropFunctionIsShownInTheReadBack) {
    configure(0.0, backup(5));
    command({{"backup", {{"drop_function", pattern("router_failure", {{"duration", 10}})}}}});
    const json drop = link().getElementConfig().at("backup").at("drop_function");
    EXPECT_EQ(drop.at("pattern"), "router_failure");
    EXPECT_FALSE(drop.contains("over"));
}

TEST_F(BackupPaths, AClearOfTheBackupIsAcceptedWhateverItHas) {
    configure(0.0, backup(5));
    // Nothing to clear: no change, no error
    command({{"backup", {{"drop_function", kClear}}}});
    EXPECT_FALSE(link().getElementConfig().at("backup").contains("drop_function"));
    // A pattern over nothing: cleared, nothing under it
    command({{"backup", {{"drop_function", failure()}}}});
    command({{"backup", {{"drop_function", kClear}}}});
    EXPECT_FALSE(link().getElementConfig().at("backup").contains("drop_function"));
    EXPECT_EQ(backupState().at("available"), true);
    // A function of its own, with or without a pattern over it: it stays
    const json own = {{"type", "random"}, {"value", 0.01}};
    command({{"backup", {{"drop_function", own}}}});
    command({{"backup", {{"drop_function", kClear}}}});
    EXPECT_EQ(link().getElementConfig().at("backup").at("drop_function"), own);
    command({{"backup", {{"drop_function", failure()}}}});
    command({{"backup", {{"drop_function", kClear}}}});
    EXPECT_EQ(link().getElementConfig().at("backup").at("drop_function"), own);
}

TEST_F(BackupPaths, ADropPatternOnTheBackupIsDescribedOverItsFunction) {
    configure(0.0, backup(5, {{"drop_function", {{"type", "random"}, {"value", 0.01}}}}));
    command({{"backup", {{"drop_function", failure(10)}}}});
    const json drop = link().getElementConfig().at("backup").at("drop_function");
    EXPECT_EQ(drop.at("pattern"), "failure");
    EXPECT_EQ(drop.at("over"), (json{{"type", "random"}, {"value", 0.01}}));
}

TEST_F(BackupPaths, RemovingTheBackupWhileItCarriesLosesTrafficUntilTheRepair) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}, {20, [&] { command({{"backup", nullptr}}); }}}),
              repeat('P', 10) + repeat('L', 5) + repeat('B', 5) + repeat('L', 10) + repeat('P', 10));
    EXPECT_EQ(interrogations_, (std::vector<double>{15.0, 30.0}));
    EXPECT_FALSE(link().getElementConfig().contains("backup"));
    EXPECT_FALSE(link().getElementState().contains("backup"));
}

TEST_F(BackupPaths, ABackupGivenDuringAnOutageCarriesAfterItsSwitchover) {
    configure(0.0, json());
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}, {18, [&] { command({{"backup", backup(2)}}); }}}),
              repeat('P', 10) + repeat('L', 10) + repeat('B', 10) + repeat('P', 10));
}

TEST_F(BackupPaths, ASwitchoverChangedDuringTheSwitchoverCountsFromTheOutage) {
    configure(0.0, backup(5));
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}, {12, [&] { command({{"backup", {{"switchover", 8}}}}); }}}),
              repeat('P', 10) + repeat('L', 8) + repeat('B', 12) + repeat('P', 10));
    EXPECT_EQ(interrogations_, std::vector<double>{18.0});
    fresh(kNetwork);
    configure(0.0, backup(5));
    // Shortened below what has passed: carried at once
    EXPECT_EQ(paths(0, 40, 1, {{10, [&] { command({{"drop_function", failure(20)}}); }}, {12.5, [&] { command({{"backup", {{"switchover", 1}}}}); }}}),
              repeat('P', 10) + repeat('L', 3) + repeat('B', 17) + repeat('P', 10));
    EXPECT_EQ(interrogations_, std::vector<double>{12.5});
}

TEST_F(BackupPaths, ClearingTheNetworkAlsoClearsThePatternsOfTheBackup) {
    configure(0.0, backup(5));
    at(10.0);
    command({{"drop_function", failure()}});
    at(20.0);
    command({{"backup", {{"drop_function", failure()}}}});
    EXPECT_FALSE(link().isAvailable());
    at(21.0);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    EXPECT_TRUE(link().isAvailable());
    EXPECT_FALSE(link().getElementConfig().at("backup").contains("drop_function"));
    EXPECT_EQ(paths(22, 25, 1), "PPP");
    // The element's own clear does it too
    command({{"backup", {{"drop_function", failure()}}}});
    EXPECT_TRUE(link().clearContingencies());
    EXPECT_FALSE(link().getElementConfig().at("backup").contains("drop_function"));
}

TEST_F(BackupPaths, TheCorruptionFunctionsOfTheElementApplyOnBothPaths) {
    configure(0.0, backup(5), {{"corruption_functions", {{{"type", "bias"}, {"value", 1.0}}}}});
    const auto value = [&] {
        MeasurementSent sent("U", Value(400.0), now(), "SCADA", {}, "topic", std::nullopt);
        MeasurementReceived received(sent, now());
        EXPECT_FALSE(link().apply(received));
        return std::make_pair(received.value.to_double(), received.time_received - now());
    };
    EXPECT_EQ(value(), std::make_pair(401.0, kPrimaryDelay));
    command({{"drop_function", failure()}});
    at(now() + 6.0);
    const auto [v, d] = value();
    EXPECT_EQ(v, 401.0);
    EXPECT_NEAR(d, kBackupDelay, 1e-12);
}

TEST_F(BackupPaths, WhileTheBackupCarriesThePrimaryQueueSeesNoArrivals) {
    json queue = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"propagation_delay", 0.0}};
    command({{"delay_function", queue}, {"backup", backup(0)}});
    at(10.0);
    command({{"drop_function", failure()}});
    const json before = link().getElementState().at("delay_function");
    for (int i = 0; i < 20; i++) send("Q" + std::to_string(i));
    at(11.0);
    EXPECT_EQ(link().getElementState().at("delay_function"), before);
}

TEST_F(BackupPaths, WhatThePrimaryHoldsWhenTheFailoverStartsLeavesAsItDoesToday) {
    json queue = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.505}};
    command({{"delay_function", queue}, {"backup", backup(0)}});
    at(10.0);
    command({{"delay_function", pattern("stall", {{"duration", 10}})}});
    at(12.0);
    for (int i = 0; i < 3; i++) send("H" + std::to_string(i));
    EXPECT_EQ(link().getElementState().value("held_messages", 0), 3);
    command({{"drop_function", failure(4)}});
    send("C");
    at(19.0);
    EXPECT_EQ(link().getElementState().value("held_messages", 0), 3);
    at(21.0);
    ASSERT_EQ(delivered_.size(), 4u);
    EXPECT_EQ(delivered_[0].id, "C");
    EXPECT_NEAR(delivered_[0].time_received, 12.0 + kBackupDelay, 1e-12);
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(delivered_[i + 1].id, "H" + std::to_string(i));
        EXPECT_NEAR(delivered_[i + 1].time_received, 20.0 + 0.01 * (i + 1), 1e-9);
    }
}

TEST_F(BackupPaths, AStallOnTheBackupGivesEachMessageTheEndItHasWhenItArrives) {
    json queue = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"propagation_delay", 0.0}};
    command({{"backup", {{"switchover", 0}, {"delay_function", queue}}}});
    at(10.0);
    command({{"drop_function", failure()}});
    command({{"backup", {{"delay_function", pattern("stall", {{"duration", 10}})}}}});
    at(12.0);
    send("S");
    EXPECT_FALSE(link().getElementState().contains("held_messages"));
    at(13.0);
    command({{"backup", {{"delay_function", kClear}}}});  // too late for the message already given its time
    at(30.0);
    ASSERT_EQ(delivered_.size(), 1u);
    EXPECT_NEAR(delivered_[0].time_received, 20.01, 1e-9);
}

// --- Read back and state ---------------------------------------------------------------------------------------------------

TEST_F(BackupPaths, TheCharacteristicsShowTheBackupOnlyOnAnElementThatHasOne) {
    configure(0.0, backup(5));
    const json config = link().getElementConfig();
    ASSERT_TRUE(config.contains("backup"));
    EXPECT_EQ(config.at("backup"), (json{{"switchover", 5.0}, {"delay_function", fixedDelay(kBackupDelay)}}));
    EXPECT_FALSE(link("RTU_1", "ROUTER").getElementConfig().contains("backup"));
    EXPECT_FALSE(link("RTU_1", "ROUTER").getElementState().contains("backup"));
    // The path read gives it too
    const json path = graph_->getPathConfig("ROUTER", "SCADA");
    EXPECT_TRUE(path.at("link_configs").at(0).contains("backup"));
}

TEST_F(BackupPaths, TheStateOfTheBackupFollowsItsPhases) {
    configure(0.0, backup(5));
    json state = backupState();
    EXPECT_EQ(state.at("carrying"), false);
    EXPECT_EQ(state.at("available"), true);
    EXPECT_EQ(state.at("switchover"), 5.0);
    EXPECT_FALSE(state.contains("carries_from"));
    EXPECT_FALSE(state.contains("carries_until"));
    EXPECT_TRUE(state.contains("delay_function"));
    EXPECT_FALSE(state.contains("drop_function"));

    at(10.0);
    command({{"drop_function", failure(20, 2)}});  // from 12 to 32
    state = backupState();
    EXPECT_EQ(state.at("carries_from"), 17.0);
    EXPECT_FALSE(state.contains("carries_until"));  // not known while the primary is up
    at(13.0);
    state = backupState();
    EXPECT_EQ(state.at("carrying"), false);
    EXPECT_EQ(state.at("carries_from"), 17.0);
    EXPECT_EQ(state.at("carries_until"), 32.0);
    at(17.0);
    EXPECT_EQ(backupState().at("carrying"), true);
    at(32.0);
    state = backupState();
    EXPECT_EQ(state.at("carrying"), false);
    EXPECT_FALSE(state.contains("carries_from"));
    command({{"backup", {{"drop_function", failure()}}}});
    state = backupState();
    EXPECT_EQ(state.at("available"), false);
    EXPECT_TRUE(state.contains("drop_function"));
}

// --- Refusals -------------------------------------------------------------------------------------------------------------

TEST_F(BackupPaths, WrongBlocksAreRefusedWithWhatToWrite) {
    EXPECT_NE(refusal({{"backup", {{"switchover", 5}, {"backup", backup(1)}}}}).find("backup"), std::string::npos);
    EXPECT_NE(refusal({{"backup", {{"switchover", -1}}}}).find("switchover"), std::string::npos);
    EXPECT_NE(refusal({{"backup", {{"switchover", "5"}}}}).find("switchover"), std::string::npos);
    EXPECT_NE(refusal({{"backup", {{"switchover", 5}, {"delay", 1}}}}).find("delay"), std::string::npos);
    EXPECT_NE(refusal({{"backup", {{"delay_function", fixedDelay(1)}}}}).find("switchover"), std::string::npos);
    EXPECT_NE(refusal({{"backup", 5}}).find("backup"), std::string::npos);
    EXPECT_NE(refusal({{"backup", {{"switchover", 5}, {"delay_function", {{"type", "nope"}}}}}}), "");
    EXPECT_NE(refusal({{"backup", {{"switchover", 5}, {"drop_function", {{"type", "nope"}}}}}}), "");
    // A refused command changes nothing
    EXPECT_FALSE(link().getElementConfig().contains("backup"));
    // With a backup, a block without switchover is accepted; the checks still apply
    command({{"backup", backup(5)}});
    EXPECT_EQ(refusal({{"backup", {{"delay_function", fixedDelay(1)}}}}), "");
    EXPECT_NE(refusal({{"backup", {{"switchover", 5}, {"backup", backup(1)}}}}), "");
    EXPECT_NE(refusal({{"backup", {{"switchover", std::nan("")}}}}), "");
    EXPECT_EQ(refusal({{"backup", nullptr}}), "");
}

TEST_F(BackupPaths, AWrongBlockInTheCyberConfigurationIsRefusedAtLoad) {
    json network = kNetwork;
    network["links_characteristics"] = {{{"from", "ROUTER"}, {"to", "SCADA"}, {"backup", {{"switchover", -1}}}}};
    std::ofstream(dir_ / "cyber_config.json") << network.dump();
    EXPECT_THROW(NetworkGraph(dir_ / "cyber_config.json", "SCADA", std::nullopt, 1), std::invalid_argument);
}

TEST_F(BackupPaths, ANodeTakesABackupToo) {
    json network = kNetwork;
    network["nodes_characteristics"] = {{{"node", "ROUTER"}, {"delay_function", fixedDelay(0.0)}, {"backup", {{"switchover", 2}, {"delay_function", fixedDelay(0.4)}}}}};
    fresh(network);
    upstream_ = 0.0;
    command({{"delay_function", fixedDelay(kPrimaryDelay)}});
    at(10.0);
    graph_->addCharacteristicsToNode("ROUTER", {{"drop_function", failure(10)}});
    at(13.0);
    send("N");
    at(14.0);
    ASSERT_EQ(delivered_.size(), 1u);
    EXPECT_NEAR(delivered_[0].time_received, 13.0 + 0.4 + kPrimaryDelay, 1e-12);
    EXPECT_TRUE(graph_->getNode(graph_->getPath("ROUTER", "SCADA").front()).getElementConfig().contains("backup"));
}

// --- Dumps and seeds --------------------------------------------------------------------------------------------------------

namespace {

// A link with random processes on both paths: outages of the primary, bursts on the backup, queues on both
const json kRandomPrimary = {
    {"delay_function", {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 100}, {"propagation_delay", 0.02}}},
    {"drop_function", {{"type", "outage_repair"}, {"up_duration", {{"type", "exponential"}, {"mean", 12}}}, {"down_duration", {{"type", "exponential"}, {"mean", 8}}}}},
};
const json kRandomBackup = {
    {"switchover", 1.5},
    {"delay_function", {{"type", "queue"}, {"link_rate_bps", 16000}, {"message_size_bytes", 100}, {"propagation_delay", 0.3}}},
    {"drop_function", {{"type", "gilbert_elliott"}, {"mean_good_duration", 3}, {"mean_bad_duration", 0.5}}},
};

}  // namespace

TEST_F(BackupPaths, ADumpRestoredInEachPhaseGivesTheSameMessages) {
    const auto drive = [this](double dump_at) {
        fresh(kNetwork);
        upstream_ = 0.0;
        command({{"delay_function", fixedDelay(0.05)}}, "RTU_1", "ROUTER");
        command({{"delay_function", fixedDelay(kPrimaryDelay)}, {"backup", backup(5)}});
        bool dumped = false;
        for (int k = 0; k < 400; k++) {
            const double t = 0.1 * k;
            if (!dumped && t >= dump_at) {
                at(dump_at);
                restoreNow();
                dumped = true;
            }
            at(t);
            if (k == 100) command({{"drop_function", failure(20)}});  // at 10: switchover to 15, carried to 30
            if (k == 200) command({{"backup", {{"drop_function", failure(2)}}}});  // at 20, down for 2 s
            send("M" + std::to_string(k));
        }
        at(60.0);
        std::vector<Delivery> d = delivered_;
        d.push_back({"interrogations", static_cast<double>(interrogations_.size())});
        return d;
    };
    const auto straight = drive(kInf);
    ASSERT_GT(straight.size(), 300u);
    for (double dump_at : {5.05, 12.05, 20.95, 21.05, 35.05}) EXPECT_EQ(firstDifference(drive(dump_at), straight), "") << "dump at " << dump_at;
}

TEST_F(BackupPaths, ADumpOfRandomPathsGivesTheSameMessages) {
    const auto drive = [this](double dump_at) {
        fresh(kNetwork);
        command(kRandomPrimary);
        command({{"backup", kRandomBackup}});
        bool dumped = false;
        for (int k = 0; k < 1200; k++) {
            const double t = 0.05 * k;
            if (!dumped && t >= dump_at) {
                at(dump_at);
                restoreNow();
                dumped = true;
            }
            at(t);
            send("M" + std::to_string(k));
        }
        at(80.0);
        std::vector<Delivery> d = delivered_;
        d.push_back({"interrogations", static_cast<double>(interrogations_.size())});
        return d;
    };
    const auto straight = drive(kInf);
    size_t backup_delivered = 0;
    for (const auto& d : straight)
        if (d.id != "interrogations" && d.time_received - sent_.at(d.id) > 0.3) backup_delivered++;
    EXPECT_GT(backup_delivered, 50u);  // the backup carried for a while
    for (double dump_at : {7.025, 23.025, 41.025}) EXPECT_EQ(firstDifference(drive(dump_at), straight), "") << "dump at " << dump_at;
}

TEST_F(BackupPaths, TwoRunsWithTheSameSeedGiveTheSameMessages) {
    const auto run = [this] {
        fresh(kNetwork);
        command(kRandomPrimary);
        command({{"backup", kRandomBackup}});
        for (int k = 0; k < 1200; k++) {
            at(0.05 * k);
            send("M" + std::to_string(k));
        }
        at(80.0);
        return delivered_;
    };
    const auto first = run();
    EXPECT_EQ(firstDifference(run(), first), "");
}

namespace {

constexpr size_t kRecordedDeliveries = 554;
constexpr uint64_t kRecordedHash = 15593065863706871749ULL;

uint64_t hashOf(const std::vector<Delivery>& deliveries) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const auto& d : deliveries) {
        for (unsigned char c : d.id) h = (h ^ c) * 0x100000001b3ULL;
        uint64_t bits;
        std::memcpy(&bits, &d.time_received, sizeof bits);
        h = (h ^ bits) * 0x100000001b3ULL;
    }
    return h;
}

}  // namespace

TEST_F(BackupPaths, AConfigurationWithoutABackupGivesTheMessagesItGaveBefore) {
    // Recorded on the code before the backup existed
    command(kRandomPrimary);
    command({{"delay_function", {{"type", "gauss"}, {"mean", 0.05}, {"stddev", 0.01}}}, {"drop_function", {{"type", "random"}, {"value", 0.05}}}}, "RTU_1", "ROUTER");
    for (int k = 0; k < 1200; k++) {
        at(0.05 * k);
        send("M" + std::to_string(k));
    }
    at(80.0);
    EXPECT_EQ(delivered_.size(), kRecordedDeliveries);
    EXPECT_EQ(hashOf(delivered_), kRecordedHash);
}

TEST_F(BackupPaths, AnIdleBackupLeavesThePrimaryAsItWas) {
    // Random functions on the primary, no outage: a backup that never carries changes no message
    const json primary = {{"delay_function", kRandomPrimary.at("delay_function")}, {"drop_function", {{"type", "random"}, {"value", 0.1}}}};
    const auto run = [&](bool with_backup) {
        fresh(kNetwork);
        command(primary);
        if (with_backup) command({{"backup", kRandomBackup}});
        for (int k = 0; k < 600; k++) {
            at(0.05 * k);
            send("M" + std::to_string(k));
        }
        at(40.0);
        return delivered_;
    };
    EXPECT_EQ(firstDifference(run(true), run(false)), "");
}

// --- The sweep: random commands checked against a plain reference --------------------------------------------------

namespace {

/**
 * What the documented rule gives, written from the commands alone. The primary of the link ROUTER -> SCADA has no
 * drop function but the failures commanded; the backup has a fixed delay and the failures commanded on it.
 * A message is judged at the clock it is sent ('c') by its time at the link ('te').
 */
struct Reference {
    struct Window {
        double from, to;
        double given = -kInf;  // clock of the command; before everything for a process configured at the start
    };
    struct Command {
        double at;
        int kind;  // 0 failure, 1 clear, 2 switchover, 3 backup failure, 4 backup clear, 5 backup removed, 6 backup created, 7 network clear
        double a = 0, b = kInf;
    };
    std::vector<Command> commands;  // in the order they were applied
    // Outages of the processes configured at the start (constant durations, known in advance): of the primary, and of
    // the backup given at the start (a backup given again by a command has none)
    std::vector<Window> primary_base, backup_base;

    // The state as known at clock c (commands applied at or before c)
    struct Known {
        std::vector<Window> primary;  // failure windows
        std::vector<Window> backup;   // failure windows of the backup
        bool has_backup = true;
        double created = 0.0;
        double switchover = 0.0;
        bool original = true;  // the backup given at the start
    };

    Known knownAt(double c, double initial_switchover) const {
        Known k;
        k.switchover = initial_switchover;
        const auto clear = [](std::vector<Window>& windows, double t) {
            std::vector<Window> kept;
            for (auto w : windows) {
                if (w.from >= t) continue;
                kept.push_back({w.from, std::min(w.to, t), w.given});
            }
            windows = kept;
        };
        for (const auto& cmd : commands) {
            if (cmd.at > c) break;
            switch (cmd.kind) {
                case 0: k.primary.push_back({cmd.a, cmd.b, cmd.at}); break;
                case 1: clear(k.primary, cmd.at); break;
                case 2: if (k.has_backup) k.switchover = cmd.a; break;
                case 3: if (k.has_backup) k.backup.push_back({cmd.a, cmd.b, cmd.at}); break;
                case 4: clear(k.backup, cmd.at); break;
                case 5: k.has_backup = false; k.backup.clear(); k.original = false; break;
                case 6: k.has_backup = true; k.backup.clear(); k.created = cmd.at; k.switchover = cmd.a; k.original = false; break;
                case 7: clear(k.primary, cmd.at); clear(k.backup, cmd.at); break;
            }
        }
        // A clear ends the patterns, not the processes under them
        k.primary.insert(k.primary.end(), primary_base.begin(), primary_base.end());
        if (k.has_backup && k.original) k.backup.insert(k.backup.end(), backup_base.begin(), backup_base.end());
        return k;
    }

    static bool in(const std::vector<Window>& windows, double t) {
        for (const auto& w : windows)
            if (t >= w.from && t < w.to) return true;
        return false;
    }

    // The outage of the primary that contains t: [start, end). Windows that overlap are one outage; a window that
    // starts where another ends continues it if it was known before that instant (no change of availability then),
    // and is a new outage if it is commanded at that very instant (the primary was back for the events of that instant).
    static std::pair<double, double> episode(std::vector<Window> windows, double t) {
        std::sort(windows.begin(), windows.end(), [](const Window& a, const Window& b) { return a.from < b.from; });
        double start = kInf, end = -kInf;
        for (const auto& w : windows) {
            if (!(w.to > w.from)) continue;
            if (w.from < end || (w.from == end && w.given < w.from)) {
                end = std::max(end, w.to);
            } else {
                if (t >= start && t < end) return {start, end};
                start = w.from;
                end = w.to;
            }
        }
        return {start, end};
    }

    // [from, until) of the carrying interval at clock c
    static std::pair<double, double> carrying(const Known& k, double c) {
        if (!k.has_backup) return {kInf, kInf};
        if (in(k.primary, c)) {
            auto [start, end] = episode(k.primary, c);
            return {std::max(start, k.created) + k.switchover, end};
        }
        double next = kInf;
        for (const auto& w : k.primary)
            if (w.from > c && w.to > w.from) next = std::min(next, w.from);
        return {next + k.switchover, kInf};
    }

    // P, B or L for a message judged at clock c that reaches the link at te
    char path(double c, double te, double s0) const {
        const Known k = knownAt(c, s0);
        auto [from, until] = carrying(k, c);
        if (te >= from && te < until) return in(k.backup, te) ? 'L' : 'B';
        return in(k.primary, te) ? 'L' : 'P';
    }

    bool available(double c, double s0) const {
        const Known k = knownAt(c, s0);
        if (!in(k.primary, c)) return true;
        auto [from, until] = carrying(k, c);
        return c >= from && c < until && !in(k.backup, c);
    }
};

}  // namespace

TEST_F(BackupPaths, SweepOfRandomCommandsAgainstTheReference) {
    // Another seed can be given in IFM_BACKUP_SWEEP_SEED to explore further
    const char* seed = std::getenv("IFM_BACKUP_SWEEP_SEED");
    std::mt19937_64 rng(seed ? std::strtoull(seed, nullptr, 10) : 20261217);
    const auto uniformInt = [&rng](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    int checked_messages = 0, checked_backup = 0;
    for (int run = 0; run < 150; run++) {
        // The scenario: 3 to 5 commands at times on a grid of 0.5 s, an upstream delay off that grid
        const double upstreams[] = {0.05, 0.2, 0.3, 0.7, 1.3};
        const double upstream = upstreams[uniformInt(0, 4)];
        const double s0 = 0.5 * uniformInt(0, 8);
        Reference ref;
        // In some runs, outage processes with constant durations under the commands, on the primary and on the backup
        json primary_process, backup_process;
        const auto process = [&](std::vector<Reference::Window>& windows) {
            const double first = 0.5 * uniformInt(2, 40), down = 0.5 * uniformInt(2, 12), up = 0.5 * uniformInt(4, 30);
            for (double t = first; t < 100; t += down + up) windows.push_back({t, t + down});
            return outages(first, down, up);
        };
        if (uniformInt(0, 2) == 0) primary_process = process(ref.primary_base);
        if (uniformInt(0, 3) == 0) backup_process = process(ref.backup_base);
        std::vector<std::pair<double, json>> plan;  // clock, command (json null: network clear)
        const int n = uniformInt(3, 5);
        bool has_backup = true;
        for (int i = 0; i < n; i++) {
            const double t = 0.5 * uniformInt(2, 60);
            plan.push_back({t, json()});
        }
        std::stable_sort(plan.begin(), plan.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& [t, cmd] : plan) {
            const int kind = uniformInt(0, 9);
            Reference::Command rc{t, 0};
            if (kind <= 2) {
                const double delay = 0.5 * uniformInt(0, 6);
                const double duration = uniformInt(0, 3) == 0 ? kInf : 0.5 * uniformInt(4, 30);
                cmd = {{"drop_function", failure(duration, delay)}};
                rc = {t, 0, t + delay, t + delay + duration};
            } else if (kind == 3) {
                cmd = {{"drop_function", kClear}};
                rc = {t, 1};
            } else if (kind == 4 && has_backup) {
                const double s = 0.5 * uniformInt(0, 8);
                cmd = {{"backup", {{"switchover", s}}}};
                rc = {t, 2, s};
            } else if (kind == 5 && has_backup) {
                const double duration = uniformInt(0, 2) == 0 ? kInf : 0.5 * uniformInt(2, 12);
                cmd = {{"backup", {{"drop_function", failure(duration)}}}};
                rc = {t, 3, t, t + duration};
            } else if (kind == 6 && has_backup) {
                cmd = {{"backup", {{"drop_function", kClear}}}};
                rc = {t, 4};
            } else if (kind == 7) {
                if (has_backup) {
                    cmd = {{"backup", nullptr}};
                    rc = {t, 5};
                } else {
                    const double s = 0.5 * uniformInt(0, 8);
                    cmd = {{"backup", backup(s)}};
                    rc = {t, 6, s};
                }
                has_backup = !has_backup;
            } else if (kind == 8) {
                cmd = json();  // clear_network_contingencies
                rc = {t, 7};
            } else {
                const double duration = 0.5 * uniformInt(2, 30);
                cmd = {{"drop_function", failure(duration)}};
                rc = {t, 0, t, t + duration};
            }
            ref.commands.push_back(rc);
        }
        const double dump_at = uniformInt(0, 1) ? 0.5 * uniformInt(4, 80) + 0.125 : kInf;

        const auto drive = [&](double dump_time, std::vector<std::pair<double, bool>>* availability) {
            fresh(kNetwork);
            json first_backup = backup(s0);
            if (!backup_process.is_null()) first_backup["drop_function"] = backup_process;
            json primary = json::object();
            if (!primary_process.is_null()) primary["drop_function"] = primary_process;
            configure(upstream, first_backup, primary);
            offset_ = 0;
            size_t next = 0;
            bool dumped = false;
            for (int k = 0; k < 200; k++) {
                const double c = 0.25 * k;
                while (next < plan.size() && plan[next].first <= c) {
                    at(plan[next].first);
                    if (plan[next].second.is_null()) graph_->clearContingencies();
                    else command(plan[next].second);
                    next++;
                }
                if (!dumped && dump_time <= c) {
                    at(dump_time);
                    restoreNow();
                    dumped = true;
                }
                at(c);
                send("M" + std::to_string(k));
                if (availability) {
                    at(c + 0.125);
                    availability->push_back({c + 0.125, link().isAvailable()});
                }
            }
            at(80.0);
            return delivered_;
        };
        std::vector<std::pair<double, bool>> availability;
        const auto straight = drive(kInf, &availability);
        std::string expected, got;
        for (int k = 0; k < 200; k++) {
            const double c = 0.25 * k;
            expected += ref.path(c, c + upstream, s0);
            got += pathOf("M" + std::to_string(k));
        }
        std::string scenario = "upstream " + std::to_string(upstream) + ", switchover " + std::to_string(s0) + ", primary process " +
                               primary_process.dump() + ", backup process " + backup_process.dump() + ", commands:";
        for (const auto& [t, cmd] : plan) scenario += " t=" + std::to_string(t) + " " + (cmd.is_null() ? std::string("clear_network_contingencies") : cmd.dump());
        ASSERT_EQ(got, expected) << scenario;
        for (const auto& d : straight) {
            // One path each, never earlier than the delay of the path it took
            const char p = pathOf(d.id);
            ASSERT_TRUE(p == 'P' || p == 'B') << d << " " << scenario;
            ASSERT_GE(d.time_received - sent_.at(d.id) - upstream, (p == 'B' ? kBackupDelay : kPrimaryDelay) - 1e-9) << d;
            checked_messages++;
            checked_backup += p == 'B';
        }
        for (const auto& [s, available] : availability) {
            // Only while the element has a backup: without one, a pattern laid over an outage process takes the
            // availability that messages ahead of the clock have drawn (makesUnavailable()), as it did before
            if (!ref.knownAt(s, s0).has_backup) continue;
            ASSERT_EQ(available, ref.available(s, s0)) << "at " << s << " " << scenario;
        }
        if (std::isfinite(dump_at)) {
            ASSERT_EQ(firstDifference(drive(dump_at, nullptr), straight), "") << "dump at " << dump_at << " " << scenario;
        }
    }
    EXPECT_GT(checked_backup, 1000);
    EXPECT_GT(checked_messages, 10000);
}

// The next change of availability is found on a copy of the drop function, random engines included: it must be the
// change the function itself makes, with the draws the function itself makes. Two random outage processes combined:
// a transition of one while the other is down changes nothing, so the copy draws past it.
TEST(BackupPathCopies, TheNextChangeFoundOnACopyIsTheChangeOfTheFunction) {
    const nlohmann::json process = {{"type", "outage_repair"},
                                    {"up_duration", {{"type", "exponential"}, {"mean", 3.0}}},
                                    {"down_duration", {{"type", "exponential"}, {"mean", 2.0}}}};
    const nlohmann::json config = {{"type", "combined"}, {"functions", {process, process}}};
    int changes = 0;
    for (uint64_t seed = 1; seed <= 20; seed++) {
        auto original = ifm::DropFunctionRegistry::get().create(config, {seed, 0.0});
        bool up = original->availableAt(0.0);
        double now = 0.0;
        for (int step = 0; step < 30; step++) {
            const double expected = ifm::nextAvailabilityChange(original, now, up);
            ASSERT_FALSE(ifm::copying_in_memory);
            ASSERT_TRUE(std::isfinite(expected));
            // The function itself, walked from transition to transition up to its change
            double t = original->nextAvailabilityTransition(now);
            while (original->availableAt(t) == up) t = original->nextAvailabilityTransition(t);
            ASSERT_EQ(t, expected) << "seed " << seed << " step " << step;
            up = !up;
            now = t;
            changes++;
        }
    }
    EXPECT_EQ(changes, 600);
}

// A network generated with a backup rule loads, and its links fail over to the backup the generator wrote
TEST_F(BackupPaths, AGeneratedBackupLoadsAndCarries) {
    json input = kNetwork;
    input["generator"] = {{"seed", 7},
                          {"link_profiles", {{{"fromtype", "ROUTER"}, {"totype", "SCADA"}, {"profile", "wan_iccp"},
                                              {"backup_type", "satellite_vsat"}, {"backup_switchover", 1.5}}}},
                          {"traffic", {{"sink", "SCADA"}, {"messages_per_second", {{"RTU", 10}}}, {"coupling_step", 1.0}}}};
    const json config = ifm::generateNetwork(input).config;
    fresh(config);
    for (const auto& [a, b] : {std::pair{"ROUTER", "SCADA"}, std::pair{"SCADA", "ROUTER"}}) {
        const json read_back = graph_->getLinkConfig(a, b);
        ASSERT_TRUE(read_back.contains("backup")) << a << " -> " << b;
        EXPECT_EQ(read_back.at("backup").at("switchover"), 1.5);
        EXPECT_EQ(read_back.at("backup").at("delay_function").at("type"), "queue");
    }
    at(1.0);
    command({{"drop_function", failure(10.0)}});
    at(3.0);
    EXPECT_TRUE(backupState().at("carrying"));
    EXPECT_EQ(backupState().at("carries_from"), 2.5);
    EXPECT_TRUE(link().isAvailable());
}

// The backup draws from streams of its own: the same random loss on both paths, with the same messages, loses other
// messages on the backup than on the primary
TEST_F(BackupPaths, TheBackupDrawsFromStreamsOfItsOwn) {
    const json loss = {{"type", "random"}, {"value", 0.5}};
    const auto lost = [&](bool failed) {
        fresh(kNetwork);
        configure(0.0, backup(0, {{"drop_function", loss}}), {{"drop_function", loss}});
        if (failed) command({{"drop_function", failure()}});
        std::string got = paths(1, 33, 0.5);
        for (char& c : got) c = c == 'L' ? 'L' : 'D';
        return got;
    };
    const std::string on_primary = lost(false), on_backup = lost(true);
    EXPECT_NE(on_primary.find('L'), std::string::npos);
    EXPECT_NE(on_backup.find('L'), std::string::npos);
    EXPECT_NE(on_primary, on_backup);
}

// --- Cases found by an independent review --------------------------------------------------------------------------------

namespace {

// A command from the SCADA to RTU_1, as the element ROUTER -> SCADA would receive it (the element does not look at the
// direction of what it is given)
ControlReceived controlAt(double t, double value = 10.0) {
    return ControlReceived(ControlSent("BREAKER", Value(value), t, "RTU_1", {}, "topic", std::nullopt), t);
}

}  // namespace

TEST_F(BackupPaths, TheBackupsDropFunctionKnowsACommandFromAMeasurement) {
    // A selective loss of the commands on the backup: it loses the commands it carries, not the measurements
    configure(0.0, backup(0, {{"drop_function", {{"type", "selective"}, {"kinds", {"control"}}}}}));
    command({{"drop_function", failure()}});
    at(1.0);
    ASSERT_TRUE(backupState().at("carrying"));
    ControlReceived control = controlAt(now());
    EXPECT_TRUE(link().apply(control));
    MeasurementReceived measurement(MeasurementSent("U", Value(400.0), now(), "SCADA", {}, "topic", std::nullopt), now());
    EXPECT_FALSE(link().apply(measurement));
}

TEST_F(BackupPaths, TheCorruptionFunctionsOfTheElementApplyToTheCommandsTheBackupCarries) {
    configure(0.0, backup(0), {{"corruption_functions", {{{"type", "bias"}, {"value", 1.0}, {"kinds", {"control"}}}}}});
    ControlReceived on_primary = controlAt(now());
    ASSERT_FALSE(link().apply(on_primary));
    EXPECT_EQ(on_primary.value.to_double(), 11.0);
    command({{"drop_function", failure()}});
    at(1.0);
    ControlReceived on_backup = controlAt(now());
    ASSERT_FALSE(link().apply(on_backup));
    EXPECT_NEAR(on_backup.time_received - now(), kBackupDelay, 1e-12);
    EXPECT_EQ(on_backup.value.to_double(), 11.0);
}

TEST_F(BackupPaths, AMessageThatTheBackupsBufferCannotHoldIsLost) {
    // A slow queue with room for one message: of three messages at the same instant, the last ones are lost
    const json queue = {{"type", "queue"}, {"link_rate_bps", 480}, {"message_size_bytes", 60}, {"max_queue_messages", 1}};
    configure(0.0, {{"switchover", 0}, {"delay_function", queue}});
    command({{"drop_function", failure()}});
    at(1.0);
    std::vector<bool> lost;
    for (int k = 0; k < 3; k++) {
        MeasurementReceived m(MeasurementSent("M" + std::to_string(k), Value(1.0), now(), "SCADA", {}, "topic", std::nullopt), now());
        lost.push_back(link().apply(m));
    }
    EXPECT_EQ(lost, (std::vector<bool>{false, true, true}));
    EXPECT_EQ(backupState().at("delay_function").at("dropped"), 2);
}

TEST_F(BackupPaths, ADumpKeepsTheAvailabilityOfTheBackup) {
    // The backup is down while it carries: after a restore, before any event, the element and its state still say so
    configure(0.0, backup(0));
    command({{"drop_function", failure()}});
    at(1.0);
    command({{"backup", {{"drop_function", failure()}}}});
    ASSERT_FALSE(link().isAvailable());
    restoreNow();
    EXPECT_EQ(backupState().at("available"), false);
    EXPECT_FALSE(link().isAvailable());
}

TEST_F(BackupPaths, ClearingTheNetworkGivesBackTheBackupAtOnceWhenOnlyTheBackupHadAPattern) {
    // The primary is down by its own outage process (not a pattern: the clear leaves it down), the backup carries,
    // then fails by a pattern. The clear of the network gives the backup back: the element is available at once and
    // the path is interrogated then.
    configure(0.0, backup(2), {{"drop_function", outages(10, 100)}});
    at(20.0);
    ASSERT_TRUE(link().isAvailable());
    command({{"backup", {{"drop_function", failure()}}}});
    ASSERT_FALSE(link().isAvailable());
    interrogations_.clear();
    at(30.0);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    EXPECT_TRUE(link().isAvailable());
    at(30.5);
    EXPECT_EQ(interrogations_, std::vector<double>{30.0});
}

TEST_F(BackupPaths, ClearingTheNetworkCountsAQueuePatternOfTheBackup) {
    const json queue = {{"type", "queue"}, {"link_rate_bps", 1e9}, {"message_size_bytes", 60}};
    configure(0.0, {{"switchover", 0}, {"delay_function", queue}});
    command({{"backup", {{"delay_function", pattern("latency", {{"extra_delay", 0.25}})}}}});
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    EXPECT_EQ(graph_->clearContingencies(), 0u);
}

// --- A second reference, written from the design text by an independent review ---------------------------------------
//
// Deterministic failure windows on both paths (and, in one mode, an outage process with constant durations under the
// commands), random command sequences, optionally a dump restored at a random time. The path of every message and the
// times of the general interrogations are compared with what the reference expects, as known at the clock of sending.

namespace {

struct OWin { double from, to; };

struct OKnowledge {
    std::vector<OWin> base;     // windows of the primary's own outage process (never cleared)
    std::vector<OWin> primary;  // failure windows of the primary, as known
    std::vector<OWin> backup;   // failure windows of the backup's drop function
    bool has_backup = false;
    double S = 0;
    double created = -kInf;    // time the backup was (re)created
};

bool oracleIn(const std::vector<OWin>& w, double t) {
    for (auto& x : w) if (t >= x.from && t < x.to) return true;
    return false;
}

// maximal down intervals of the union
std::vector<OWin> oracleUnion(std::vector<OWin> w) {
    std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.from < b.from; });
    std::vector<OWin> u;
    for (auto& x : w) {
        if (!(x.to > x.from)) continue;
        if (!u.empty() && x.from <= u.back().to) u.back().to = std::max(u.back().to, x.to);
        else u.push_back(x);
    }
    return u;
}

// carrying interval as the design says, at clock c
std::vector<OWin> allPrimary(const OKnowledge& k) { auto w = k.primary; w.insert(w.end(), k.base.begin(), k.base.end()); return w; }

std::pair<double, double> interval(const OKnowledge& k, double c) {
    if (!k.has_backup) return {kInf, kInf};
    auto u = oracleUnion(allPrimary(k));
    for (auto& x : u) {
        if (c >= x.from && c < x.to) return {std::max(x.from, k.created) + k.S, x.to};
    }
    for (auto& x : u) if (x.from > c) return {x.from + k.S, kInf};
    return {kInf, kInf};
}

void oracleTruncate(std::vector<OWin>& w, double c) {
    std::vector<OWin> out;
    for (auto x : w) {
        if (x.from >= c) continue;
        x.to = std::min(x.to, c);
        out.push_back(x);
    }
    w = out;
}

struct OCmd {
    double t;
    int kind;  // 0 fail primary, 1 clear primary, 2 switchover / create, 3 backup null, 4 fail backup, 5 clear backup, 6 clear network
    double a = 0, b = 0;  // duration (inf) and delay, or switchover
};

std::string describe(const OCmd& c) {
    std::ostringstream os;
    static const char* names[] = {"fail-primary", "clear-primary", "switchover", "backup-null", "fail-backup", "clear-backup", "clear-network"};
    os << "t=" << c.t << " " << names[c.kind];
    if (c.kind == 0 || c.kind == 4) os << " dur=" << c.a << " delay=" << c.b;
    if (c.kind == 2) os << " S=" << c.a;
    return os.str();
}

struct OCase {
    double d = 0;          // upstream delay
    bool initial_backup = true;
    double S0 = 5;
    std::vector<OCmd> cmds;
    double dump_at = -1;   // restore a dump at this time (<0: none)
    double base_first = -1, base_down = 0, base_up = 0;  // outage process of the primary (<0: none)
};

std::string describe(const OCase& c) {
    std::ostringstream os;
    os << "base=" << c.base_first << "/" << c.base_down << "/" << c.base_up << " upstream=" << c.d << " backup=" << c.initial_backup << " S0=" << c.S0 << " dump_at=" << c.dump_at << "\n";
    for (auto& x : c.cmds) os << "   " << describe(x) << "\n";
    return os.str();
}

json oracleFailure(double dur, double delay) {
    json p = {{"type", "pattern"}, {"pattern", "failure"}};
    if (std::isfinite(dur)) p["duration"] = dur;
    if (delay > 0) p["delay"] = delay;
    return p;
}

}  // namespace

class OracleRun : public BackupPaths {
    protected:
        void TestBody() override {}
    public:
        void setUp() { SetUp(); }
        void tearDown() { TearDown(); }
        struct Result { std::string got, expected; std::vector<double> gi_got, gi_exp; std::string error; };

        Result run(const OCase& c) {
            fresh(kNetwork);
            sent_.clear();
            offset_ = 0;
            json prim = json::object();
            if (c.base_first >= 0) prim["drop_function"] = outages(c.base_first, c.base_down, c.base_up);
            configure(c.d, c.initial_backup ? backup(c.S0) : json(), prim);
            OKnowledge k;
            if (c.base_first >= 0) for (double t = c.base_first; t < 300; t += c.base_down + c.base_up) k.base.push_back({t, t + c.base_down});
            k.has_backup = c.initial_backup;
            k.S = c.S0;
            k.created = 0;
            std::vector<std::pair<double, OKnowledge>> snaps{{0.0, k}};
            std::multimap<double, std::function<void()>> actions;
            Result r;
            // apply commands to the reference (in order) and schedule them on the element
            for (const auto& cmd : c.cmds) {
                const double t = cmd.t;
                switch (cmd.kind) {
                    case 0:
                        k.primary.push_back({t + cmd.b, t + cmd.b + cmd.a});
                        actions.emplace(t, [this, cmd] { command({{"drop_function", oracleFailure(cmd.a, cmd.b)}}); });
                        break;
                    case 1:
                        oracleTruncate(k.primary, t);
                        actions.emplace(t, [this] { command({{"drop_function", kClear}}); });
                        break;
                    case 2:
                        if (!k.has_backup) {
                            k.has_backup = true;
                            k.created = t;
                            k.backup.clear();
                            actions.emplace(t, [this, cmd] { command({{"backup", backup(cmd.a)}}); });
                        } else {
                            actions.emplace(t, [this, cmd] { command({{"backup", {{"switchover", cmd.a}}}}); });
                        }
                        k.S = cmd.a;
                        break;
                    case 3:
                        k.has_backup = false;
                        k.backup.clear();
                        actions.emplace(t, [this] { command({{"backup", nullptr}}); });
                        break;
                    case 4:
                        if (!k.has_backup) continue;
                        k.backup.push_back({t + cmd.b, t + cmd.b + cmd.a});
                        actions.emplace(t, [this, cmd] { command({{"backup", {{"drop_function", oracleFailure(cmd.a, cmd.b)}}}}); });
                        break;
                    case 5:
                        if (!k.has_backup) continue;
                        oracleTruncate(k.backup, t);
                        actions.emplace(t, [this] { command({{"backup", {{"drop_function", kClear}}}}); });
                        break;
                    case 6:
                        oracleTruncate(k.primary, t);
                        oracleTruncate(k.backup, t);
                        actions.emplace(t, [this] { graph_->clearContingencies(); });
                        break;
                }
                snaps.push_back({t, k});
            }
            if (c.dump_at >= 0) actions.emplace(c.dump_at, [this] { restoreNow(); });
            try {
                r.got = paths(0, 80, 0.5, actions);
            } catch (const std::exception& e) {
                r.error = e.what();
                return r;
            }
            r.gi_got = interrogations_;
            const auto knowledgeAt = [&](double t) -> const OKnowledge& {
                size_t i = 0;
                for (size_t j = 0; j < snaps.size(); j++) if (snaps[j].first <= t) i = j;
                return snaps[i].second;
            };
            for (int i = 0; i < 160; i++) {
                const double sent = 0.5 * i, te = sent + c.d;
                const OKnowledge& kk = knowledgeAt(sent);
                auto [from, until] = interval(kk, sent);
                char p;
                if (te >= from && te < until) p = oracleIn(kk.backup, te) ? 'L' : 'B';
                else p = oracleIn(allPrimary(kk), te) ? 'L' : 'P';
                r.expected += p;
            }
            // availability at the clock and its rising edges
            std::set<double> cand;
            for (auto& [t, kk] : snaps) {
                cand.insert(t);
                for (auto& w : oracleUnion(allPrimary(kk))) { cand.insert(w.from); cand.insert(w.to); cand.insert(w.from + kk.S); cand.insert(std::max(w.from, kk.created) + kk.S); }
                for (auto& w : kk.backup) { cand.insert(w.from); cand.insert(w.to); }
                cand.insert(kk.created + kk.S);
            }
            bool avail = true;
            for (double t : cand) {
                if (!(t >= 0) || !std::isfinite(t) || t > 100.0) continue;
                const OKnowledge& kk = knowledgeAt(t);
                auto [from, until] = interval(kk, t);
                bool up = !oracleIn(allPrimary(kk), t);
                bool a = up || (kk.has_backup && t >= from && t < until && !oracleIn(kk.backup, t));
                if (a && !avail) r.gi_exp.push_back(t);
                avail = a;
            }
            return r;
        }
};

namespace {

OCase randomCase(std::mt19937_64& rng, bool with_dump, bool with_process, bool always_backup) {
    std::uniform_real_distribution<double> u(0, 1);
    OCase c;
    const double ds[] = {0, 0, 0.3, 2.7, 6.1, 11.3};
    c.d = ds[rng() % 6];
    c.initial_backup = always_backup ? true : u(rng) < 0.8;
    c.S0 = u(rng) < 0.25 ? 0.0 : 8 * u(rng);
    int n = 3 + rng() % 4;
    for (int i = 0; i < n; i++) {
        OCmd cmd;
        cmd.t = 0.123 + 60 * u(rng);
        const double r = u(rng);
        cmd.kind = r < 0.35 ? 0 : r < 0.5 ? 1 : r < 0.6 ? 2 : r < 0.67 ? 3 : r < 0.8 ? 4 : r < 0.9 ? 5 : 6;
        if (cmd.kind == 3 && always_backup) cmd.kind = 6;
        if (cmd.kind == 0 || cmd.kind == 4) {
            cmd.a = u(rng) < 0.25 ? kInf : 0.5 + 25 * u(rng);
            cmd.b = u(rng) < 0.5 ? 0.0 : 10 * u(rng);
        }
        if (cmd.kind == 2) cmd.a = u(rng) < 0.25 ? 0.0 : 8 * u(rng);
        c.cmds.push_back(cmd);
    }
    std::sort(c.cmds.begin(), c.cmds.end(), [](auto& a, auto& b) { return a.t < b.t; });
    if (with_dump) c.dump_at = 0.077 + 70 * u(rng);
    if (with_process && u(rng) < 0.7) { c.base_first = 0.31 + 30 * u(rng); c.base_down = 0.4 + 12 * u(rng); c.base_up = 0.4 + 15 * u(rng); }
    return c;
}

bool bad(const OracleRun::Result& r) {
    return !r.error.empty() || r.got != r.expected || r.gi_got.size() != r.gi_exp.size() ||
           !std::equal(r.gi_got.begin(), r.gi_got.end(), r.gi_exp.begin(), [](double a, double b) { return std::abs(a - b) < 1e-9; });
}

std::string show(const OracleRun::Result& r) {
    std::ostringstream os;
    if (!r.error.empty()) os << "error: " << r.error << "\n";
    os << "got      " << r.got << "\nexpected " << r.expected << "\n";
    size_t i = 0;
    while (i < r.got.size() && i < r.expected.size() && r.got[i] == r.expected[i]) i++;
    if (i < r.got.size()) os << "first difference: message " << i << " sent at " << 0.5 * i << "\n";
    os << "GI got:"; for (double t : r.gi_got) os << " " << t;
    os << "\nGI exp:"; for (double t : r.gi_exp) os << " " << t;
    os << "\n";
    return os.str();
}

}  // namespace

namespace {

/** Runs 'cases' random cases from 'seed' (or IFM_BACKUP_ORACLE_SEED when set); returns the number that disagree. */
int oracleSweep(uint64_t seed, int cases, bool with_dump, bool with_process, bool always_backup) {
    if (const char* env = std::getenv("IFM_BACKUP_ORACLE_SEED")) seed = std::strtoull(env, nullptr, 10);
    std::mt19937_64 rng(seed);
    OracleRun o;
    o.setUp();
    int failures = 0;
    for (int i = 0; i < cases; i++) {
        OCase c = randomCase(rng, with_dump, with_process, always_backup);
        if (!bad(o.run(c))) continue;
        if (failures++ > 0) continue;
        // The first disagreement, made as small as it fails: commands dropped one at a time
        bool shrunk = true;
        while (shrunk) {
            shrunk = false;
            for (size_t j = 0; j < c.cmds.size(); j++) {
                OCase smaller = c;
                smaller.cmds.erase(smaller.cmds.begin() + static_cast<std::ptrdiff_t>(j));
                if (bad(o.run(smaller))) { c = smaller; shrunk = true; break; }
            }
        }
        ADD_FAILURE() << "case " << i << " of seed " << seed << ":\n" << describe(c) << show(o.run(c));
    }
    o.tearDown();
    return failures;
}

}  // namespace

TEST(BackupPathOracle, DeterministicWindows) { EXPECT_EQ(oracleSweep(1, 300, false, false, false), 0); }

TEST(BackupPathOracle, DeterministicWindowsWithADump) { EXPECT_EQ(oracleSweep(11, 200, true, false, false), 0); }

TEST(BackupPathOracle, AnOutageProcessUnderTheCommands) { EXPECT_EQ(oracleSweep(31, 200, false, true, true), 0); }

TEST(BackupPathOracle, AnOutageProcessUnderTheCommandsWithADump) { EXPECT_EQ(oracleSweep(41, 200, true, true, true), 0); }

// The backup removed and given again: an element without a backup reads its availability at the clock as well
TEST(BackupPathOracle, AnOutageProcessUnderTheCommandsWithTheBackupRemovedAtTimes) { EXPECT_EQ(oracleSweep(21, 300, false, true, false), 0); }

// A copy made while another is being made (the flag already set) leaves the flag as it found it
TEST(BackupPathCopies, ACopyInsideACopyLeavesTheFlagAsItFoundIt) {
    auto function = ifm::DropFunctionRegistry::get().create(outages(10, 5), {7, 0.0});
    ifm::copying_in_memory = true;
    EXPECT_TRUE(ifm::availableAtOnACopy(function, 1.0));
    EXPECT_TRUE(ifm::copying_in_memory);
    ifm::copying_in_memory = false;
    EXPECT_EQ(ifm::nextAvailabilityChange(function, 1.0, true), 10.0);
    EXPECT_FALSE(ifm::copying_in_memory);
    {
        ifm::CopyingInMemory outer;
        {
            ifm::CopyingInMemory inner;
            EXPECT_TRUE(ifm::copying_in_memory);
        }
        EXPECT_TRUE(ifm::copying_in_memory);
    }
    EXPECT_FALSE(ifm::copying_in_memory);
}

// A dump this version cannot read (cut short, or of something else) stops with a plain message, then the archive's own
TEST_F(BackupPaths, ADumpThatCannotBeReadStopsWithAPlainMessage) {
    configure(0.0, backup(5));
    const std::string whole = dump();
    std::ostringstream foreign_data(std::ios::binary);
    {
        ser20::BinaryOutputArchive ar(foreign_data);
        ar(std::string("not a network"), 3.0);
    }
    for (const std::string& data : {whole.substr(0, whole.size() / 2), foreign_data.str()}) {
        NetworkGraph graph;
        std::istringstream in(data, std::ios::binary);
        try {
            ifm::readDump(in, graph);
            ADD_FAILURE() << "a dump of " << data.size() << " bytes was read";
        } catch (const std::runtime_error& e) {
            const std::string message = e.what();
            EXPECT_EQ(message.find("the dump could not be read by this version of the model; dumps are read only by the version that wrote them ("), 0u) << message;
            EXPECT_GT(message.size(), 140u) << message;  // the archive's own text follows
        }
    }
    // A whole dump is read as before
    NetworkGraph graph;
    std::istringstream in(whole, std::ios::binary);
    ifm::readDump(in, graph);
}

// --- An element without a backup: its availability at the clock --------------------------------------------------------
//
// Messages are applied ahead of the clock by the delay upstream of the element, so its outage process has already
// drawn its state for times to come. A command must read the availability at the clock: down by the process from 5 to
// 11 and from 20 to 26, the element is not interrogated before its repair because a command came while it was down.

TEST_F(BackupPaths, WithoutABackupAClearDuringAnOutageOfTheProcessDoesNotEndIt) {
    configure(3.0, nullptr, {{"drop_function", outages(5, 6, 9)}});
    paths(0, 20, 0.5, {{10.25, [&] { command({{"drop_function", kClear}}); }}});
    EXPECT_EQ(interrogations_, (std::vector<double>{11.0, 26.0}));
}

TEST_F(BackupPaths, WithoutABackupAFailureLaidDuringAnOutageOfTheProcessDoesNotEndIt) {
    // The failure starts 4 s after the command and lasts: the element is back at the repair, at 11, then down from 14.25
    configure(3.0, nullptr, {{"drop_function", outages(5, 6, 9)}});
    paths(0, 20, 0.5, {{10.25, [&] { command({{"drop_function", failure(kInf, 4)}}); }}});
    EXPECT_EQ(interrogations_, std::vector<double>{11.0});
}
