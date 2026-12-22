/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the integrity contingencies on the elements of a network: the real graph and its elements, driven by the
// event loop of the orchestrator, receive the characteristics a command carries (checked, then put in place, as the
// scenario handler does) and the messages. No broker, no logger, no grid simulator.

#include "CommunicationElements.h"
#include "CommunicationLinks.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "QueueDelayFunction.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <toml++/toml.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace {

void nothing() {}

json pattern(const std::string& name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

const json kClear = {{"type", "pattern"}, {"pattern", "clear"}};

// RTU_1 and RTU_2 send to SCADA through ROUTER. The link from RTU_1 to ROUTER is configured with a bias of +1 on every
// measurement, the link from RTU_2 with Gaussian noise, the router with a gain of 3 on the signals named GAIN_*.
const json kNetwork = {
    {"links",
     {{{"from", "RTU_1"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "RTU_2"}, {"fromtype", "FIELD"}, {"to", "ROUTER"}, {"totype", "ROUTER"}},
      {{"from", "ROUTER"}, {"fromtype", "ROUTER"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
    {"links_characteristics",
     {{{"from", "RTU_1"}, {"to", "ROUTER"}, {"corruption_functions", {{{"type", "bias"}, {"value", 1.0}}}}},
      {{"from", "RTU_2"}, {"to", "ROUTER"}, {"corruption_functions", {{{"type", "noise"}, {"stddev", 1.0}}}}}}},
    {"nodes_characteristics", {{{"node", "ROUTER"}, {"corruption_functions", {{{"type", "gain"}, {"factor", 3.0}, {"signals", {"GAIN_*"}}}}}}}},
};

class ElementContingencies : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_element_" + std::to_string(getpid()) + "_" + test->name());
            std::filesystem::create_directories(dir_);
            spdlog::set_level(spdlog::level::warn);
            std::ofstream(dir_ / "cyber_config.json") << kNetwork.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        }

        void TearDown() override {
            graph_.reset();
            std::filesystem::remove_all(dir_);
        }

        // A fresh orchestrator at simulation time t: an empty event queue, as at the start of a run or after a restore
        void start(double t) {
            // One period for the whole run: the time updates of the orchestrator are of no use here
            Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_element_test");
        }

        // Let the simulation run to time t: every event due by then is processed, and the clock shows t
        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        CommunicationLink& link(const std::string& from = "RTU_1", const std::string& to = "ROUTER") { return graph_->getLinkOrThrow(from, to); }

        // A command for a link, as the scenario handler passes it on: checked first, then put in place
        void command(const json& characteristics, const std::string& from = "RTU_1", const std::string& to = "ROUTER") {
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Execute);
        }

        void contingency(const json& entry, const std::string& from = "RTU_1", const std::string& to = "ROUTER") {
            command({{"corruption_functions", json::array({entry})}}, from, to);
        }

        std::string refusal(const json& characteristics) {
            try {
                graph_->addCharacteristicsToLink("RTU_1", "ROUTER", characteristics, Mode::Validate);
            } catch (const std::invalid_argument& e) {
                return e.what();
            }
            return "";
        }

        // The value delivered by an element for a measurement that enters it now
        double through(CommunicationElement& element, const std::string& id, double value) {
            MeasurementSent sent(id, Value(value), now(), "SCADA", {}, "topic", std::nullopt);
            MeasurementReceived received(sent, now());
            EXPECT_FALSE(element.apply(received));
            return received.value.to_double();
        }

        double through(const std::string& id, double value) { return through(link(), id, value); }

        json contingencies(CommunicationElement& element) { return element.getElementState().value("integrity_contingencies", json::array()); }
        json contingencies() { return contingencies(link()); }

        std::string dump() {
            std::ostringstream os(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(os);
                ar(*graph_);
            }
            return os.str();
        }

        // The network as a dump taken at time t gives it back, under a fresh orchestrator
        void restore(const std::string& data, double t) {
            start(t);
            graph_ = std::make_unique<NetworkGraph>();
            std::istringstream is(data, std::ios::binary);
            ser20::BinaryInputArchive ar(is);
            ar(*graph_);
        }

        std::filesystem::path dir_;
        std::unique_ptr<NetworkGraph> graph_;
};

// The SCADA watches the path to RTU_A, a node of type RTU: when the path becomes available again it asks for the
// states (general interrogation), and RTU_A sends again, at once, the last value of each state that went through it.
const json kWatchedNetwork = {
    {"links", {{{"from", "RTU_A"}, {"fromtype", "RTU"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
};

struct Delivery {
    std::string id;
    double value;
    double time_received;
    bool operator==(const Delivery&) const = default;
};

std::ostream& operator<<(std::ostream& os, const Delivery& d) {
    return os << d.id << " = " << d.value << " at " << d.time_received;
}

// The elements between RTU_A and the SCADA with the messages carried through them as the information flow model
// carries them: each message that is sent crosses the elements of its path, then is delivered at the time it shows.
class ResentStates : public ElementContingencies {
    protected:
        void SetUp() override {
            ElementContingencies::SetUp();
            std::ofstream(dir_ / "cyber_config.json") << kWatchedNetwork.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
            Orchestrator::get().subscribe<MeasurementSent>([this](const MeasurementSent& sent) { carry<MeasurementReceived>(sent); });
            Orchestrator::get().subscribe<ControlSent>([this](const ControlSent& sent) { carry<ControlReceived>(sent); });
            Orchestrator::get().subscribe<MeasurementReceived>(
                [this](const MeasurementReceived& m) { delivered_.push_back({m.id, m.value.to_double(), m.time_received}); });
        }

        template <class Received, class Sent>
        void carry(const Sent& sent) {
            Received received(sent, now());
            if (graph_->propagate<NetworkGraph::From::kStart>(received)) return;  // the code of the information flow model
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        CommunicationNode& rtu() { return graph_->getNode(graph_->getPath("RTU_A", "SCADA").front()); }
        CommunicationLink& uplink() { return link("RTU_A", "SCADA"); }

        // RTU_A sends the state 'id' to the SCADA, now
        void sendState(const std::string& id, bool value) {
            const auto type = tase2::SignalisationType::TS;
            Orchestrator::get().emit(MeasurementSent(id, Value(value), now(), "SCADA", graph_->getPath("RTU_A", "SCADA"), "topic",
                                                     tase2::Tase2Extension(id, type, tase2::getDefaultCause(type), tase2::QUALITY_VALIDITY_GOOD, false)));
        }

        // What the SCADA received since the last call, in the order of the identifiers
        std::vector<Delivery> received() {
            std::vector<Delivery> all = std::move(delivered_);
            delivered_.clear();
            std::sort(all.begin(), all.end(), [](const Delivery& a, const Delivery& b) { return a.id < b.id; });
            return all;
        }

        // The states OPEN (false) and CLOSED (true) went through RTU_A, then the element 'failed' fails while the
        // link to the SCADA delivers wrong states
        void failWithWrongStates(const std::function<void(const json&)>& fail) {
            at(1.0);
            sendState("CLOSED", true);
            sendState("OPEN", false);
            at(2.0);
            ASSERT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 1.0, 1.0}, {"OPEN", 0.0, 1.0}}));
            at(10.0);
            contingency(pattern("wrong_states"), "RTU_A", "SCADA");
            sendState("CLOSED", true);
            at(11.0);
            ASSERT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 0.0, 10.0}}));  // the contingency acts on this link
            fail({{"drop_function", pattern("failure")}});
            sendState("CLOSED", true);
            at(12.0);
            ASSERT_TRUE(received().empty());  // nothing goes through any more
        }

        void failTheRtu() {
            failWithWrongStates([this](const json& failure) { graph_->addCharacteristicsToNode("RTU_A", failure); });
            ASSERT_FALSE(rtu().isAvailable());
        }

        void failTheLink() {
            failWithWrongStates([this](const json& failure) { command(failure, "RTU_A", "SCADA"); });
            ASSERT_FALSE(uplink().isAvailable());
        }

        const std::vector<Delivery> kTrueStatesAt20 = {{"CLOSED", 1.0, 20.0}, {"OPEN", 0.0, 20.0}};

        std::vector<Delivery> delivered_;
};

}  // namespace

// --- Laid over, not replacing ---------------------------------------------------------------------------------------

TEST_F(ElementContingencies, AContingencyIsLaidOverTheConfiguredFunctions) {
    ASSERT_EQ(through("U", 400.0), 401.0);  // the configured bias
    const json configured = link().getCorruptionFunctionConfigs();
    ASSERT_EQ(configured.size(), 1u);

    at(100.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}, {"duration", 20}}));
    // The configured function first, then the contingency: (400 + 1) x 2
    EXPECT_EQ(through("U", 400.0), 802.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    // The configuration of the element is what it was: the contingency is not one of its functions
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), configured);

    at(119.5);
    EXPECT_EQ(through("U", 400.0), 802.0);
    at(120.0);  // the end of the window is not part of it
    EXPECT_EQ(through("U", 400.0), 401.0);
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), configured);
}

TEST_F(ElementContingencies, SeveralContingenciesApplyInTheOrderTheyWereSent) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    at(11.0);
    contingency(pattern("falsified_values", {{"bias", 10.0}}));
    EXPECT_EQ(through("U", 400.0), (400.0 + 1.0) * 2.0 + 10.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 3u);
    ASSERT_EQ(contingencies().size(), 2u);

    // In one list: in the order of the list
    at(12.0);
    contingency(kClear);
    command({{"corruption_functions", {pattern("falsified_values", {{"bias", 10.0}}), pattern("falsified_values", {{"gain", 2.0}})}}});
    EXPECT_EQ(through("U", 400.0), (400.0 + 1.0 + 10.0) * 2.0);
}

TEST_F(ElementContingencies, TheConfiguredFunctionsRunAsIfNothingWasOverThem) {
    // The noise configured on the link from RTU_2 draws the same values with and without contingencies over it: its
    // stream and its place in the list are its own. The same messages go through the link in both runs.
    const auto values_of_u = [this](bool with_contingencies) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        std::vector<double> values;
        for (int i = 0; i < 40; i++) {
            at(1.0 + i);
            if (with_contingencies) {
                if (i == 5) contingency(pattern("noisy_values", {{"stddev", 5.0}, {"signals", {"OTHER"}}, {"duration", 10}}), "RTU_2", "ROUTER");
                if (i == 10) contingency(pattern("frozen_values", {{"signals", {"OTHER"}}}), "RTU_2", "ROUTER");
                if (i == 25) contingency(kClear, "RTU_2", "ROUTER");
            }
            through(link("RTU_2", "ROUTER"), "OTHER", 1.0);
            values.push_back(through(link("RTU_2", "ROUTER"), "U", 400.0));
        }
        return values;
    };
    const std::vector<double> alone = values_of_u(false);
    const std::vector<double> under = values_of_u(true);
    ASSERT_EQ(alone.size(), under.size());
    for (size_t i = 0; i < alone.size(); i++) {
        EXPECT_NE(alone[i], 400.0);
        EXPECT_EQ(under[i], alone[i]) << "message " << i;
    }
}

TEST_F(ElementContingencies, AListOfFunctionsReplacesTheConfiguredOnesAndKeepsTheContingencies) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    ASSERT_EQ(through("U", 400.0), 802.0);

    // A list of functions: they replace the configured bias, under the contingency
    command({{"corruption_functions", {{{"type", "bias"}, {"value", 5.0}}, {{"type", "bias"}, {"value", 0.5}}}}});
    EXPECT_EQ(through("U", 400.0), (400.0 + 5.0 + 0.5) * 2.0);
    EXPECT_EQ(link().getCorruptionFunctionConfigs().size(), 2u);
    EXPECT_EQ(contingencies().size(), 1u);

    // An empty list removes the configured functions; the contingency goes on
    command({{"corruption_functions", json::array()}});
    EXPECT_EQ(through("U", 400.0), 800.0);
    EXPECT_EQ(link().getCorruptionFunctionConfigs().size(), 0u);
    EXPECT_EQ(contingencies().size(), 1u);

    // A list with both, in either order: its functions replace the configured ones, its patterns are laid over
    command({{"corruption_functions", {{{"type", "bias"}, {"value", 7.0}}, pattern("falsified_values", {{"bias", 100.0}})}}});
    EXPECT_EQ(through("U", 400.0), (400.0 + 7.0) * 2.0 + 100.0);
    command({{"corruption_functions", {pattern("falsified_values", {{"bias", 1000.0}}), {{"type", "bias"}, {"value", 9.0}}}}});
    EXPECT_EQ(through("U", 400.0), (400.0 + 9.0) * 2.0 + 100.0 + 1000.0);
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), json::array({{{"type", "bias"}, {"value", 9.0}}}));
    EXPECT_EQ(contingencies().size(), 3u);
}

TEST_F(ElementContingencies, ACommandForAnotherFunctionLeavesThemAlone) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    command({{"drop_function", {{"type", "fixed"}, {"value", false}}}});
    command({{"delay_function", {{"type", "fixed"}, {"delay", 0.0}}}});
    EXPECT_EQ(through("U", 400.0), 802.0);
    // The clear of the drop patterns ends the drop patterns only
    command({{"drop_function", kClear}});
    EXPECT_EQ(through("U", 400.0), 802.0);
    EXPECT_EQ(contingencies().size(), 1u);
}

// --- Clear ------------------------------------------------------------------------------------------------------------

TEST_F(ElementContingencies, AClearEndsEveryContingencyOfTheElementAndLeavesItsFunctions) {
    const json configured = link().getCorruptionFunctionConfigs();
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    contingency(pattern("falsified_values", {{"bias", 10.0}, {"duration", 500}}));
    contingency(pattern("frozen_values", {{"delay", 50}}));  // not started yet
    ASSERT_EQ(link().corruptionFunctionsApplied(), 4u);
    contingency(pattern("falsified_values", {{"gain", 2.0}}), "RTU_2", "ROUTER");

    at(20.0);
    contingency(kClear);
    EXPECT_EQ(through("U", 400.0), 401.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), configured);
    EXPECT_FALSE(link().getElementState().contains("integrity_contingencies"));
    // Only the element of the command
    EXPECT_EQ(contingencies(link("RTU_2", "ROUTER")).size(), 1u);

    // A clear with nothing to clear changes nothing, and what was due later does not come
    contingency(kClear);
    at(600.0);
    EXPECT_EQ(through("U", 400.0), 401.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);

    // A clear, then a contingency, in one list: the new one replaces those in force
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    command({{"corruption_functions", {kClear, pattern("falsified_values", {{"bias", 10.0}})}}});
    EXPECT_EQ(through("U", 400.0), 411.0);

    // A function and a clear in one list: the function replaces the configured ones, the contingencies are ended
    command({{"corruption_functions", {{{"type", "bias"}, {"value", 5.0}}, kClear}}});
    EXPECT_EQ(through("U", 400.0), 405.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), json::array({{{"type", "bias"}, {"value", 5.0}}}));
}

TEST_F(ElementContingencies, ClearingTheNetworkEndsThemOnEveryElement) {
    auto& router = graph_->getNode(graph_->getPath("ROUTER", "SCADA").front());
    ASSERT_EQ(through(router, "GAIN_1", 10.0), 30.0);
    EXPECT_EQ(graph_->clearContingencies(), 0u);  // nothing to clear: no element changes

    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    contingency(pattern("frozen_values", {{"duration", 100}}), "RTU_2", "ROUTER");
    graph_->addCharacteristicsToNode("ROUTER", {{"corruption_functions", {pattern("falsified_values", {{"bias", 0.5}})}}}, Mode::Execute);
    ASSERT_EQ(through(router, "GAIN_1", 10.0), 30.5);
    ASSERT_EQ(through(router, "U", 10.0), 10.5);

    EXPECT_EQ(graph_->clearContingencies(), 3u);
    EXPECT_EQ(through("U", 400.0), 401.0);
    EXPECT_EQ(through(router, "GAIN_1", 10.0), 30.0);
    EXPECT_EQ(through(router, "U", 10.0), 10.0);
    EXPECT_EQ(link("RTU_2", "ROUTER").corruptionFunctionsApplied(), 1u);
    EXPECT_FALSE(router.getElementState().contains("integrity_contingencies"));
    EXPECT_EQ(graph_->clearContingencies(), 0u);
}

// --- End of the window ------------------------------------------------------------------------------------------------

TEST_F(ElementContingencies, AContingencyThatIsOverIsRemovedFromTheElement) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}, {"duration", 5}}));
    contingency(pattern("falsified_values", {{"bias", 10.0}, {"delay", 20}, {"duration", 10}}));  // from 30 to 40
    contingency(pattern("frozen_values", {{"signals", {"OTHER"}}}));                               // until cleared
    EXPECT_EQ(link().corruptionFunctionsApplied(), 4u);

    // Nothing is sent meanwhile: the element removes a contingency at the end of its window, not at the next message
    at(14.9);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 4u);
    at(15.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 3u);
    EXPECT_EQ(contingencies().size(), 2u);
    EXPECT_EQ(through("U", 400.0), 401.0);
    at(35.0);
    EXPECT_EQ(through("U", 400.0), 411.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 3u);
    at(40.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    EXPECT_EQ(through("U", 400.0), 401.0);
    // One without a duration stays until it is cleared
    at(1e6);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    ASSERT_EQ(contingencies().size(), 1u);
    EXPECT_EQ(contingencies()[0]["pattern"], "frozen_values");
}

TEST_F(ElementContingencies, AContingencyClearedOrReplacedBeforeItsEndLeavesNothingBehind) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}, {"duration", 5}}));
    at(12.0);
    contingency(kClear);
    contingency(pattern("falsified_values", {{"bias", 10.0}, {"duration", 20}}));  // until 32
    // The end that was due at 15 for the cleared one must not take this one away
    at(15.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    EXPECT_EQ(through("U", 400.0), 411.0);
    at(32.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
}

TEST_F(ElementContingencies, AMessageIsJudgedByTheTimeItLeavesTheElement) {
    // With two seconds through the link, a message that enters before the end of the window and leaves after it is
    // not falsified, and one that enters before the start and leaves in the window is
    command({{"delay_function", {{"type", "fixed"}, {"delay", 2.0}}}});
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}, {"delay", 5}, {"duration", 10}}));  // from 15 to 25
    at(12.9);
    EXPECT_EQ(through("U", 400.0), 401.0);  // leaves at 14.9
    at(13.0);
    EXPECT_EQ(through("U", 400.0), 802.0);  // leaves at 15
    at(22.9);
    EXPECT_EQ(through("U", 400.0), 802.0);  // leaves at 24.9
    at(23.0);
    EXPECT_EQ(through("U", 400.0), 401.0);  // leaves at 25: the contingency is still on the element, and does nothing
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    at(25.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
}

// --- State ------------------------------------------------------------------------------------------------------------

TEST_F(ElementContingencies, TheStateOfTheElementListsTheContingenciesInForce) {
    EXPECT_FALSE(link().getElementState().contains("integrity_contingencies"));
    const json configured_state = link().getElementState().at("corruption_functions");
    ASSERT_EQ(configured_state.size(), 1u);

    at(100.0);
    contingency(pattern("frozen_values", {{"signals", {"U"}}, {"duration", 60}}));
    contingency(pattern("bad_quality", {{"delay", 30}}));
    through("U", 400.0);
    through("U", 405.0);
    through("P", 12.0);

    const json state = link().getElementState();
    // The functions the element is configured with are listed as before, apart from the contingencies
    ASSERT_EQ(state.at("corruption_functions").size(), 1u);
    EXPECT_EQ(state["corruption_functions"][0]["effect"], "bias");
    EXPECT_EQ(state["corruption_functions"][0]["corrupted"], 3);
    const json in_force = state.at("integrity_contingencies");
    ASSERT_EQ(in_force.size(), 2u);
    EXPECT_EQ(in_force[0]["pattern"], "frozen_values");
    EXPECT_EQ(in_force[0]["effect"], "frozen");
    EXPECT_EQ(in_force[0]["from"], 100.0);
    EXPECT_EQ(in_force[0]["to"], 160.0);
    EXPECT_EQ(in_force[0]["active"], true);
    EXPECT_EQ(in_force[0]["corrupted"], 1);  // the second value of U
    EXPECT_EQ(in_force[0]["signals"], 1);
    EXPECT_EQ(in_force[1]["pattern"], "bad_quality");
    EXPECT_EQ(in_force[1]["from"], 130.0);
    EXPECT_EQ(in_force[1]["active"], false);  // not started yet
    EXPECT_FALSE(in_force[1].contains("to"));

    at(160.0);
    ASSERT_EQ(contingencies().size(), 1u);
    EXPECT_EQ(contingencies()[0]["pattern"], "bad_quality");
    EXPECT_EQ(contingencies()[0]["active"], true);
    // The messages carry no quality information here: the state says why nothing happens
    through("U", 400.0);
    EXPECT_EQ(contingencies()[0]["left_unchanged"]["not_applicable"], 1);
}

// --- Checks -----------------------------------------------------------------------------------------------------------

TEST_F(ElementContingencies, ACommandThatIsOnlyCheckedChangesNothing) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    const json state = link().getElementState();
    for (const json& list : {json::array({pattern("frozen_values")}), json::array({kClear}), json::array(), json::array({{{"type", "bias"}, {"value", 3.0}}})}) {
        graph_->addCharacteristicsToLink("RTU_1", "ROUTER", {{"corruption_functions", list}}, Mode::Validate);
        EXPECT_EQ(link().getElementState(), state) << list.dump();
        EXPECT_EQ(link().corruptionFunctionsApplied(), 2u) << list.dump();
    }
    EXPECT_EQ(through("U", 400.0), 802.0);

    // A wrong pattern is refused when the command is checked, with what to write
    EXPECT_NE(refusal({{"corruption_functions", {pattern("frozen_values", {{"bias", 1}})}}}).find("Pattern 'frozen_values': unknown parameter 'bias'"), std::string::npos);
    EXPECT_NE(refusal({{"corruption_functions", {pattern("melted_values")}}}).find("Unknown integrity pattern 'melted_values'"), std::string::npos);
    for (const char* function : {"integrity_check", "plausibility_check", "bias"})
        EXPECT_NE(refusal({{"corruption_functions", {pattern(function)}}}).find(std::string("'") + function + "' is a corruption function, not a pattern: write it as {\"type\": \"" + function + "\""),
                  std::string::npos)
            << function;
    EXPECT_NE(refusal({{"corruption_functions", {pattern("ddos")}}}).find("send it as \"delay_function\""), std::string::npos);
    EXPECT_NE(refusal({{"corruption_functions", {pattern("frozen_values", {{"delay", "soon"}})}}}).find("Invalid"), std::string::npos);
}

TEST_F(ElementContingencies, AnEmptyDelayOrDropFunctionThatIsOnlyCheckedRemovesNothing) {
    at(10.0);
    command({{"delay_function", {{"type", "fixed"}, {"delay", 0.25}}}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}}}});
    const json config = link().getElementConfig(), state = link().getElementState();
    ASSERT_EQ(config.at("delay_function").at("type"), "fixed");
    ASSERT_EQ(config.at("drop_function").at("pattern"), "failure");
    ASSERT_FALSE(link().isAvailable());

    // Checked: the element keeps its functions, and stays unavailable
    link().setDelayFunction(json::object(), Mode::Validate);
    link().setDropFunction(json::object(), Mode::Validate);
    graph_->addCharacteristicsToLink("RTU_1", "ROUTER", {{"delay_function", json::object()}, {"drop_function", json::object()}}, Mode::Validate);
    EXPECT_EQ(link().getElementConfig(), config);
    EXPECT_EQ(link().getElementState(), state);
    EXPECT_FALSE(link().isAvailable());

    // Put in place: they are removed
    graph_->addCharacteristicsToLink("RTU_1", "ROUTER", {{"delay_function", json::object()}, {"drop_function", json::object()}}, Mode::Execute);
    EXPECT_TRUE(link().getDelayFunctionConfig().empty());
    EXPECT_TRUE(link().getDropFunctionConfig().empty());
    EXPECT_FALSE(link().getElementState().contains("delay_function"));
    EXPECT_FALSE(link().getElementState().contains("drop_function"));
    EXPECT_TRUE(link().isAvailable());
}

TEST_F(ElementContingencies, AClearOfTheDropPatternsLeavesNoDropFunctionWhereThereWasNone) {
    at(10.0);
    const json config = link().getElementConfig(), state = link().getElementState();
    ASSERT_TRUE(link().getDropFunctionConfig().empty());
    ASSERT_FALSE(state.contains("drop_function"));

    // A clear on an element that has no drop function: it has none afterwards
    command({{"drop_function", kClear}});
    EXPECT_EQ(link().getElementConfig(), config);
    EXPECT_EQ(link().getElementState(), state);

    // A failure laid over nothing, then its clear: nothing again
    const json failure = {{"drop_function", pattern("failure")}};
    command(failure);
    ASSERT_FALSE(link().isAvailable());
    ASSERT_TRUE(link().getElementState().contains("drop_function"));
    command({{"drop_function", kClear}});
    EXPECT_EQ(link().getElementConfig(), config);
    EXPECT_EQ(link().getElementState(), state);
    // and the same through the clear of the whole network
    command(failure);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    EXPECT_EQ(link().getElementConfig(), config);
    EXPECT_EQ(link().getElementState(), state);
    EXPECT_TRUE(link().isAvailable());

    // An element that has a drop function gets it back
    const json loss = {{"type", "random"}, {"value", 0.0}};
    command({{"drop_function", loss}});
    command(failure);
    command({{"drop_function", kClear}});
    EXPECT_EQ(link().getDropFunctionConfig(), loss);
    EXPECT_TRUE(link().getElementState().contains("drop_function"));

    // What the element delivers is what it delivers without the clear
    const auto delivered = [this](bool cleared) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        at(10.0);
        if (cleared) command({{"drop_function", kClear}}, "RTU_2", "ROUTER");
        std::vector<double> values;
        for (int i = 0; i < 50; i++) {
            at(10.0 + 0.1 * (i + 1));
            values.push_back(through(link("RTU_2", "ROUTER"), "A", 100.0 + i));
        }
        return values;
    };
    EXPECT_EQ(delivered(true), delivered(false));
}

TEST_F(ElementContingencies, EachContingencyHasItsOwnRandomStream) {
    // Two noisy contingencies sent together, on two signals: with one stream they would add the same noise
    at(10.0);
    command({{"corruption_functions", {pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"A"}}}), pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"B"}}})}}});
    const double a = through("A", 0.0), b = through("B", 0.0);
    EXPECT_GT(std::abs(a - 1.0), 1e-6);
    EXPECT_GT(std::abs(a - b), 1e-6);
    // Nor the stream of a function configured afterwards at the first place of the list
    contingency(kClear);
    command({{"corruption_functions", {pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"A"}}})}}});
    const double first = through("A", 0.0) - 1.0;
    contingency(kClear);
    command({{"corruption_functions", {{{"type", "noise"}, {"stddev", 1.0}, {"signals", {"A"}}}}}});
    EXPECT_GT(std::abs(through("A", 0.0) - first), 1e-6);

    // Two on the same signal add two different noises, not twice the same one
    const auto noise_after = [this](const json& list) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        command({{"corruption_functions", list}});
        return through("A", 0.0);
    };
    const json noisy = pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"A"}}});
    const json bias = {{"type", "bias"}, {"value", 1.0}};
    const double once = noise_after(json::array({noisy})) - 1.0;  // over the configured bias of 1
    const double twice = noise_after({noisy, noisy}) - 1.0;
    EXPECT_GT(std::abs(once), 1e-6);
    EXPECT_GT(std::abs(twice - 2.0 * once), 1e-6);
    // Nor is the stream of a contingency that of a function configured at the place after those of the element
    const double configured_second = noise_after({bias, {{"type", "noise"}, {"stddev", 1.0}, {"signals", {"A"}}}}) - 1.0;
    EXPECT_GT(std::abs(configured_second), 1e-6);
    EXPECT_GT(std::abs(configured_second - once), 1e-6);
    // Two sent one after the other have the streams of two sent in one list
    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    contingency(noisy);
    contingency(noisy);
    EXPECT_EQ(through("A", 0.0) - 1.0, twice);

    // A function of a list has the stream of its place in the list, as one written in the cyber configuration file:
    // the noise the other link is configured with, sent again, starts the same draws again
    const json configured_noise = {{"type", "noise"}, {"stddev", 1.0}};
    const auto other_link_after = [this](const json& list, bool sent) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        if (sent) command({{"corruption_functions", list}}, "RTU_2", "ROUTER");
        return through(link("RTU_2", "ROUTER"), "A", 0.0);
    };
    const double from_the_file = other_link_after(json::array(), false);
    EXPECT_GT(std::abs(from_the_file), 1e-6);
    EXPECT_EQ(other_link_after(json::array({configured_noise}), true), from_the_file);
    // and the second function of a list does not draw what the first one draws
    const double two_functions = other_link_after({configured_noise, configured_noise}, true);
    EXPECT_GT(std::abs(two_functions - 2.0 * from_the_file), 1e-6);

    // and a function written after a pattern keeps the stream of its place among the functions of the list
    EXPECT_EQ(noise_after({bias, pattern("frozen_values", {{"signals", {"Z"}}}), {{"type", "noise"}, {"stddev", 1.0}, {"signals", {"A"}}}}) - 1.0, configured_second);

    // A function keeps the stream of its place in the list, wherever the patterns of the list are written
    const auto first_noise = [this](const json& list) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        command({{"corruption_functions", list}});
        return through("C", 0.0);
    };
    const json noise = {{"type", "noise"}, {"stddev", 1.0}, {"signals", {"C"}}};
    const double alone = first_noise(json::array({noise}));
    EXPECT_NE(alone, 0.0);
    EXPECT_EQ(first_noise({noise, pattern("frozen_values", {{"signals", {"A"}}})}), alone);
    EXPECT_EQ(first_noise({pattern("frozen_values", {{"signals", {"A"}}}), noise}), alone);

    // The same run again gives the same noise
    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    at(10.0);
    command({{"corruption_functions", {pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"A"}}}), pattern("noisy_values", {{"stddev", 1.0}, {"signals", {"B"}}})}}});
    EXPECT_EQ(through("A", 0.0), a);
    EXPECT_EQ(through("B", 0.0), b);
}

TEST_F(ElementContingencies, AContingencyWrittenBetweenTwoFunctionsComesAfterBoth) {
    // [function, pattern, function]: the configured functions become the two functions, in their order
    at(10.0);
    const json add = {{"type", "bias"}, {"value", 5.0}}, times = {{"type", "gain"}, {"factor", 3.0}};
    command({{"corruption_functions", {add, pattern("falsified_values", {{"gain", 2.0}}), times}}});
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), json::array({add, times}));
    EXPECT_EQ(link().corruptionFunctionsApplied(), 3u);
    ASSERT_EQ(contingencies().size(), 1u);
    EXPECT_EQ(through("U", 400.0), (400.0 + 5.0) * 3.0 * 2.0);
    // The other order of the two functions is another result
    command({{"corruption_functions", {times, pattern("falsified_values", {{"bias", 1.0}}), add}}});
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), json::array({times, add}));
    EXPECT_EQ(through("U", 400.0), (400.0 * 3.0 + 5.0) * 2.0 + 1.0);

    // [clear, pattern] on an element with contingencies in force: they end, the new one starts
    at(20.0);
    command({{"corruption_functions", {kClear, pattern("falsified_values", {{"bias", 10.0}, {"duration", 30}})}}});
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), json::array({times, add}));
    ASSERT_EQ(contingencies().size(), 1u);
    EXPECT_EQ(contingencies()[0].at("effect"), "bias");
    EXPECT_EQ(contingencies()[0].at("from"), 20.0);
    EXPECT_EQ(through("U", 400.0), 400.0 * 3.0 + 5.0 + 10.0);
    // and it ends by itself, as one sent alone does
    at(50.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    EXPECT_EQ(through("U", 400.0), 400.0 * 3.0 + 5.0);
}

TEST_F(ElementContingencies, TheElementTakesAListInOneCall) {
    at(10.0);
    const json add = {{"type", "bias"}, {"value", 5.0}}, doubled = pattern("falsified_values", {{"gain", 2.0}});
    link().setCorruptionFunctions({add, doubled}, Mode::Execute);
    EXPECT_EQ(through("U", 400.0), 810.0);

    // Checked only: every entry is checked, and the element stays as it is
    const json state = link().getElementState(), configured = link().getCorruptionFunctionConfigs();
    for (const json& list : {json::array(), json::array({kClear}), json::array({pattern("frozen_values"), {{"type", "bias"}, {"value", 1.0}}}), json::array({json::object()})}) {
        link().setCorruptionFunctions(list, Mode::Validate);
        EXPECT_EQ(link().getElementState(), state) << list.dump();
        EXPECT_EQ(link().getCorruptionFunctionConfigs(), configured) << list.dump();
    }
    EXPECT_THROW(link().setCorruptionFunctions({add, doubled, pattern("melted_values")}, Mode::Validate), std::invalid_argument);
    EXPECT_THROW(link().setCorruptionFunctions({add, {{"type", "no_such_function"}}}, Mode::Validate), std::invalid_argument);

    // A list refused at one of its entries leaves the element as it was, also when it is put in place
    EXPECT_THROW(link().setCorruptionFunctions({{{"type", "bias"}, {"value", 100.0}}, kClear, pattern("melted_values")}, Mode::Execute), std::invalid_argument);
    EXPECT_EQ(link().getElementState(), state);
    EXPECT_EQ(link().getCorruptionFunctionConfigs(), configured);
    EXPECT_EQ(through("U", 400.0), 810.0);

    // A contingency written before a clear ends with those in force
    link().setCorruptionFunctions({pattern("falsified_values", {{"bias", 1000.0}}), kClear}, Mode::Execute);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
    EXPECT_EQ(through("U", 400.0), 405.0);

    // An empty entry is no entry: with a pattern the configured functions are kept, alone they are removed
    link().setCorruptionFunctions({json::object(), doubled}, Mode::Execute);
    EXPECT_EQ(through("U", 400.0), 810.0);
    link().setCorruptionFunctions({json::object()}, Mode::Execute);
    EXPECT_EQ(link().getCorruptionFunctionConfigs().size(), 0u);
    EXPECT_EQ(through("U", 400.0), 800.0);
}

TEST_F(ElementContingencies, ThePatternsOfTheCyberConfigurationFileStartWithTheSimulation) {
    json network = kNetwork;
    network["links_characteristics"][0]["corruption_functions"].push_back(pattern("falsified_values", {{"gain", 2.0}, {"delay", 10}, {"duration", 20}}));
    std::ofstream(dir_ / "cyber_config.json") << network.dump();
    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    EXPECT_EQ(link().getCorruptionFunctionConfigs().size(), 1u);
    EXPECT_EQ(through("U", 400.0), 401.0);
    at(10.0);
    EXPECT_EQ(through("U", 400.0), 802.0);
    at(30.0);
    EXPECT_EQ(through("U", 400.0), 401.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
}

// --- Dump and restore -------------------------------------------------------------------------------------------------

// The example scenario of the documentation, on the network of the 4-bus example: its integrity contingency is laid
// over the noise the link is configured with, and its clear gives the link back as it was
TEST_F(ElementContingencies, TheContingencyOfTheExampleScenarioIsLaidOverTheNoiseOfItsLink) {
    std::ifstream file(std::string(IFM_EXAMPLES_DIR) + "/scenarios_integrity.json");
    ASSERT_TRUE(file.good());
    const json scenario = json::parse(file);
    start(0.0);
    graph_ = std::make_unique<NetworkGraph>(std::filesystem::path(IFM_EXAMPLES_DIR) / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    CommunicationLink& rtu_link = link("substation_3", "ARP_2");
    const json configured = rtu_link.getCorruptionFunctionConfigs();
    ASSERT_EQ(configured.size(), 1u);
    ASSERT_EQ(configured[0].at("type"), "RandomNoiseMeasurementCorruption");

    size_t contingencies_sent = 0, clears = 0;
    double frozen_voltage = 0.0;
    for (const auto& command : scenario) {
        const json& list = command.at("corruption_functions");
        const bool has_pattern = std::any_of(list.begin(), list.end(), [](const json& entry) { return entry.value("type", "") == "pattern"; });
        if (!has_pattern) continue;
        at(command.at("t_start").get<double>());
        ASSERT_EQ(command.at("links").size(), 1u);
        ASSERT_EQ(command.at("links")[0], json({{"from", "substation_3"}, {"to", "ARP_2"}}));
        this->command({{"corruption_functions", list}}, "substation_3", "ARP_2");
        EXPECT_EQ(rtu_link.getCorruptionFunctionConfigs(), configured);
        if (list[0].at("pattern") == "clear") {
            clears++;
            EXPECT_EQ(rtu_link.corruptionFunctionsApplied(), 1u);
            EXPECT_TRUE(contingencies(rtu_link).empty());
            // The link as it was: the true value, to the noise of the link
            EXPECT_NEAR(through(rtu_link, "NETWORK_B3_U_value", 230.0), 230.0, 0.01);
        } else {
            contingencies_sent++;
            EXPECT_EQ(rtu_link.corruptionFunctionsApplied(), 2u);
            ASSERT_EQ(contingencies(rtu_link).size(), 1u);
            EXPECT_EQ(contingencies(rtu_link)[0].at("pattern"), "frozen_values");
            // What the link delivers first, noise included, is what it keeps delivering
            frozen_voltage = through(rtu_link, "NETWORK_B3_U_value", 225.0);
            EXPECT_NEAR(frozen_voltage, 225.0, 0.01);
            at(now() + 20.0);
            EXPECT_EQ(through(rtu_link, "NETWORK_B3_U_value", 230.0), frozen_voltage);
            EXPECT_EQ(contingencies(rtu_link)[0].at("corrupted"), 1);
        }
    }
    EXPECT_EQ(contingencies_sent, 1u);
    EXPECT_EQ(clears, 1u);
}

TEST_F(ElementContingencies, ADumpInTheMiddleOfAContingencyContinuesIdentically) {
    // What the link from RTU_2 (configured noise) delivers from t = 1 to t = 80, with a noisy contingency, a frozen
    // one and a replayed one in force over different stretches, and a clear at t = 70
    const auto drive = [this](double from, double to, std::vector<double>& delivered) {
        for (double t = from; t < to; t += 1.0) {
            at(t);
            if (t == 10.0) contingency(pattern("noisy_values", {{"stddev", 2.0}, {"duration", 35}}), "RTU_2", "ROUTER");
            if (t == 20.0) contingency(pattern("frozen_values", {{"signals", {"FROZEN"}}, {"duration", 40}}), "RTU_2", "ROUTER");
            if (t == 25.0) contingency(pattern("replayed_values", {{"signals", {"REPLAYED"}}, {"record", 5}}), "RTU_2", "ROUTER");
            if (t == 70.0) contingency(kClear, "RTU_2", "ROUTER");
            for (const char* id : {"U", "FROZEN", "REPLAYED"}) delivered.push_back(through(link("RTU_2", "ROUTER"), id, 100.0 + 3.0 * std::sin(0.3 * t)));
        }
    };
    std::vector<double> straight;
    drive(1.0, 80.0, straight);
    const json final_state = link("RTU_2", "ROUTER").getElementState();

    for (double dump_at : {15.0, 32.0, 50.0}) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        std::vector<double> resumed;
        drive(1.0, dump_at, resumed);
        at(dump_at - 0.5);
        const json state_at_dump = link("RTU_2", "ROUTER").getElementState();
        const size_t applied_at_dump = link("RTU_2", "ROUTER").corruptionFunctionsApplied();
        restore(dump(), dump_at - 0.5);
        EXPECT_EQ(link("RTU_2", "ROUTER").getElementState(), state_at_dump) << "dump at " << dump_at;
        EXPECT_EQ(link("RTU_2", "ROUTER").corruptionFunctionsApplied(), applied_at_dump) << "dump at " << dump_at;
        drive(dump_at, 80.0, resumed);
        ASSERT_EQ(resumed.size(), straight.size());
        for (size_t i = 0; i < straight.size(); i++) EXPECT_EQ(resumed[i], straight[i]) << "dump at " << dump_at << ", value " << i;
        EXPECT_EQ(link("RTU_2", "ROUTER").getElementState(), final_state) << "dump at " << dump_at;
    }
}

TEST_F(ElementContingencies, AfterARestoreAContingencyStillEndsAndIsRemoved) {
    at(10.0);
    contingency(pattern("falsified_values", {{"gain", 2.0}, {"duration", 30}}));
    contingency(pattern("falsified_values", {{"bias", 10.0}, {"duration", 50}}));
    at(20.0);
    restore(dump(), 20.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 3u);
    EXPECT_EQ(through("U", 400.0), 812.0);
    at(40.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 2u);
    EXPECT_EQ(through("U", 400.0), 411.0);
    at(60.0);
    EXPECT_EQ(link().corruptionFunctionsApplied(), 1u);
    // A contingency sent after the restore has a stream of its own too: the count of those applied is part of the dump
    contingency(pattern("falsified_values", {{"gain", 2.0}}));
    EXPECT_EQ(contingencies().size(), 1u);
}

// --- The states sent again when an element comes back -----------------------------------------------------------------

TEST_F(ResentStates, AClearOfTheNetworkDeliversTheStatesSentAgainAsTheyAre) {
    // The failure is on the node, the integrity contingency on its link: two elements, cleared by one command
    failTheRtu();
    at(20.0);
    EXPECT_EQ(graph_->clearContingencies(), 2u);
    EXPECT_TRUE(rtu().isAvailable());
    EXPECT_TRUE(contingencies(uplink()).empty());
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
}

TEST_F(ResentStates, AClearOfTheNetworkCountsAnElementOnceAndClearsItsIntegrityContingenciesFirst) {
    // The failure and the integrity contingency are on the same link
    failTheLink();
    at(20.0);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    EXPECT_TRUE(uplink().isAvailable());
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
    EXPECT_EQ(graph_->clearContingencies(), 0u);
}

TEST_F(ResentStates, AnElementEndsItsIntegrityContingenciesBeforeItsFailure) {
    // The clear of one element, as the element does it by itself
    failTheLink();
    at(20.0);
    EXPECT_TRUE(uplink().clearContingencies());
    EXPECT_TRUE(uplink().isAvailable());
    EXPECT_TRUE(contingencies(uplink()).empty());
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
    EXPECT_FALSE(uplink().clearContingencies());
}

TEST_F(ResentStates, ACommandThatClearsBothOnALinkDeliversTheStatesSentAgainAsTheyAre) {
    // What the "Clear contingencies" entry of the Argus card sends for one element
    failTheLink();
    at(20.0);
    command({{"drop_function", kClear}, {"corruption_functions", json::array({kClear})}}, "RTU_A", "SCADA");
    EXPECT_TRUE(uplink().isAvailable());
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
}

TEST_F(ResentStates, ACommandThatClearsBothOnANodeDeliversTheStatesSentAgainAsTheyAre) {
    // The states that RTU_A sends again cross RTU_A itself first
    at(1.0);
    sendState("CLOSED", true);
    sendState("OPEN", false);
    at(10.0);
    received();
    const json failed = {{"drop_function", pattern("failure")}, {"corruption_functions", json::array({pattern("wrong_states")})}};
    graph_->addCharacteristicsToNode("RTU_A", failed);
    ASSERT_FALSE(rtu().isAvailable());
    ASSERT_EQ(contingencies(rtu()).size(), 1u);
    at(20.0);
    const json clear = {{"drop_function", kClear}, {"corruption_functions", json::array({kClear})}};
    graph_->addCharacteristicsToNode("RTU_A", clear, Mode::Validate);
    graph_->addCharacteristicsToNode("RTU_A", clear, Mode::Execute);
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
    // and the same through the clear of the whole network
    graph_->addCharacteristicsToNode("RTU_A", failed);
    at(30.0);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    at(31.0);
    EXPECT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 1.0, 30.0}, {"OPEN", 0.0, 30.0}}));
}

TEST_F(ResentStates, ACommandThatRemovesTheDropFunctionAndClearsDeliversTheStatesSentAgainAsTheyAre) {
    failTheLink();
    at(20.0);
    command({{"drop_function", json::object()}, {"corruption_functions", json::array({kClear})}}, "RTU_A", "SCADA");
    EXPECT_TRUE(uplink().isAvailable());
    at(21.0);
    EXPECT_EQ(received(), kTrueStatesAt20);
}

TEST_F(ResentStates, TheCorruptionListOfACommandIsInPlaceWhenItsDropFunctionMakesTheElementAvailable) {
    // The command that ends the failure of the link also lays a contingency over it: the states sent again cross it
    at(1.0);
    sendState("CLOSED", true);
    sendState("OPEN", false);
    at(10.0);
    command({{"drop_function", pattern("failure")}}, "RTU_A", "SCADA");
    at(20.0);
    received();
    command({{"drop_function", kClear}, {"corruption_functions", json::array({pattern("wrong_states")})}}, "RTU_A", "SCADA");
    at(21.0);
    EXPECT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 0.0, 20.0}, {"OPEN", 1.0, 20.0}}));
}

TEST_F(ResentStates, AFailureAndAContingencyOfTheSameDurationEndTogether) {
    at(1.0);
    sendState("CLOSED", true);
    sendState("OPEN", false);
    at(10.0);
    received();
    command({{"drop_function", pattern("failure", {{"duration", 10}})}, {"corruption_functions", json::array({pattern("wrong_states", {{"duration", 10}})})}},
            "RTU_A", "SCADA");
    ASSERT_FALSE(uplink().isAvailable());
    at(21.0);
    EXPECT_TRUE(uplink().isAvailable());
    EXPECT_EQ(received(), kTrueStatesAt20);  // the end of the window is not part of it
}

TEST_F(ElementContingencies, ACommandGivesWhatItsThreeFunctionsGiveOneByOne) {
    // A delay function, a drop function and a corruption list in one command, on an element that stays available: the
    // element delivers what it delivers when the three are sent in three commands, in any order. Each draws from its
    // own stream.
    const json delay = {{"type", "gauss"}, {"mean", 0.1}, {"stddev", 0.02}};
    const json drop = {{"type", "random"}, {"value", 0.3}};
    const json corruption = json::array({{{"type", "noise"}, {"stddev", 1.0}}, pattern("noisy_values", {{"stddev", 5.0}})});
    struct Outcome {
        bool dropped;
        double value, time_received;
        bool operator==(const Outcome&) const = default;
    };
    const auto outcomes = [&](const std::vector<json>& commands) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        at(10.0);
        for (const json& c : commands) command(c, "RTU_2", "ROUTER");
        std::vector<Outcome> all;
        size_t dropped = 0;
        for (int i = 0; i < 300; i++) {
            at(10.0 + 0.1 * (i + 1));
            MeasurementSent sent("U", Value(100.0 + i), now(), "SCADA", {}, "topic", std::nullopt);
            MeasurementReceived received(sent, now());
            const bool lost = link("RTU_2", "ROUTER").apply(received);
            dropped += lost;
            all.push_back({lost, received.value.to_double(), received.time_received});
        }
        EXPECT_GT(dropped, 50u);
        EXPECT_LT(dropped, 150u);
        return all;
    };
    const auto together = outcomes({{{"delay_function", delay}, {"drop_function", drop}, {"corruption_functions", corruption}}});
    EXPECT_EQ(together, outcomes({{{"delay_function", delay}}, {{"drop_function", drop}}, {{"corruption_functions", corruption}}}));
    EXPECT_EQ(together, outcomes({{{"corruption_functions", corruption}}, {{"drop_function", drop}}, {{"delay_function", delay}}}));
}

// --- Messages held by a stalled queue -----------------------------------------------------------------------------------

namespace {

// 10 ms per message, a buffer of 0.505 s of work (50 messages)
const json kQueue = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 0.505}};

json stallFor(double duration, double delay = 0.0) {
    json p = pattern("stall", {{"duration", duration}});
    if (delay > 0) p["delay"] = delay;
    return p;
}

// The network of the fixture above, its messages carried as the information flow model carries them: a message crosses
// the elements of its path when it is sent and is delivered at the time it shows; one that an element holds goes on
// from that element when the element lets it go.
class HeldMessages : public ElementContingencies {
    protected:
        void SetUp() override {
            ElementContingencies::SetUp();
            subscribe();
            command({{"delay_function", kQueue}});
        }

        void subscribe() {
            Orchestrator::get().subscribe<MeasurementSent>([this](const MeasurementSent& sent) { carry<MeasurementReceived>(sent); });
            Orchestrator::get().subscribe<ControlSent>([this](const ControlSent& sent) { carry<ControlReceived>(sent); });
            Orchestrator::get().subscribe<MeasurementReceived>(
                [this](const MeasurementReceived& m) { delivered_.push_back({m.id, m.value.to_double(), m.time_received}); });
            Orchestrator::get().subscribe<ControlReceived>(
                [this](const ControlReceived& c) { delivered_.push_back({c.id, c.value.to_double(), c.time_received}); });
        }

        template <class Received, class Sent>
        void carry(const Sent& sent) {
            Received received(sent, now());
            if (graph_->propagate<NetworkGraph::From::kStart>(received)) return;  // the code of the information flow model
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        // RTU_1 sends the measurement 'id' to the SCADA, now
        void send(const std::string& id, double value) {
            Orchestrator::get().emit(MeasurementSent(id, Value(value), now(), "SCADA", graph_->getPath("RTU_1", "SCADA"), "topic", std::nullopt));
        }

        // The SCADA sends the command 'id' to RTU_1, now
        void order(const std::string& id, double value) {
            Orchestrator::get().emit(ControlSent(id, Value(value), now(), "RTU_1", graph_->getPath("SCADA", "RTU_1"), "topic", std::nullopt));
        }

        void restoreAt(double t) {
            restore(dump(), t);
            subscribe();
        }

        // What was delivered since the last call, in the order of delivery
        std::vector<Delivery> received() {
            std::vector<Delivery> all = std::move(delivered_);
            delivered_.clear();
            return all;
        }

        size_t held(CommunicationElement& element) { return element.getElementState().value("held_messages", size_t(0)); }
        size_t held() { return held(link()); }

        // No callback of any element is left in the event queue: the clock does not move (the orchestrator of the
        // tests keeps one event of its own, at the end of its first two periods)
        void nothingLeftArmed() {
            const double t = now();
            Orchestrator::get().run(1e6);
            EXPECT_EQ(now(), t);
        }

        // Five measurements M0..M4 of values 0..4 sent at t = 12 through a link stalled from t = 10 to t = 20
        void fiveHeld() {
            at(10.0);
            command({{"delay_function", stallFor(10.0)}});
            at(12.0);
            for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
            at(19.9);
            ASSERT_TRUE(received().empty());
            ASSERT_EQ(held(), 5u);
        }

        // M0..M4 delivered from 'from' on, one every 10 ms, with the bias of +1 of their link
        static std::vector<Delivery> fiveFrom(double from, double added = 1.0) {
            std::vector<Delivery> d;
            for (int i = 0; i < 5; i++) d.push_back({"M" + std::to_string(i), i + added, from + 0.01 * (i + 1)});
            return d;
        }

        static void expectSame(const std::vector<Delivery>& got, const std::vector<Delivery>& expected) {
            ASSERT_EQ(got.size(), expected.size());
            for (size_t i = 0; i < got.size(); i++) {
                EXPECT_EQ(got[i].id, expected[i].id) << i;
                EXPECT_EQ(got[i].value, expected[i].value) << i;
                EXPECT_NEAR(got[i].time_received, expected[i].time_received, 1e-9) << i;
            }
        }

        std::vector<Delivery> delivered_;
};

}  // namespace

TEST_F(HeldMessages, AtTheEndOfTheStallWhatTheLinkHeldLeavesInItsOrder) {
    fiveHeld();
    EXPECT_EQ(link().getElementState().at("delay_function").at("paused_until"), 20.0);
    at(21.0);
    expectSame(received(), fiveFrom(20.0));
    EXPECT_EQ(held(), 0u);
    EXPECT_FALSE(link().getElementState().contains("held_messages"));
    nothingLeftArmed();
}

TEST_F(HeldMessages, AClearLetsWhatIsHeldLeaveFromThatInstantBeforeWhatComesAfter) {
    fiveHeld();
    at(15.0);
    command({{"delay_function", kClear}});
    EXPECT_TRUE(received().empty());  // they leave from the event loop, on the simulation thread
    send("AFTER", 9.0);
    at(15.5);
    auto expected = fiveFrom(15.0);
    expected.push_back({"AFTER", 10.0, 15.06});
    expectSame(received(), expected);
    EXPECT_EQ(held(), 0u);
    at(21.0);  // the callback armed for the end of the stall finds nothing to do
    EXPECT_TRUE(received().empty());
}

TEST_F(HeldMessages, ClearingTheNetworkLetsWhatIsHeldLeave) {
    fiveHeld();
    at(15.0);
    EXPECT_EQ(graph_->clearContingencies(), 1u);
    at(15.5);
    expectSame(received(), fiveFrom(15.0));
}

TEST_F(HeldMessages, TheBufferLosesWhatItLostWithoutHolding) {
    // 80 messages during the stall, one every 50 ms: the buffer keeps 50 and loses 30; the 50 leave at the clear
    at(10.0);
    command({{"delay_function", stallFor(10.0)}});
    for (int i = 0; i < 80; i++) {
        at(10.0 + 0.05 * i);
        send("M" + std::to_string(i), i);
    }
    EXPECT_EQ(held(), 50u);
    EXPECT_EQ(link().getElementState().at("delay_function").at("dropped"), 30);
    at(15.0);
    command({{"delay_function", kClear}});
    at(16.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 50u);
    for (size_t i = 0; i < got.size(); i++) {
        EXPECT_EQ(got[i].id, "M" + std::to_string(i));
        EXPECT_NEAR(got[i].time_received, 15.0 + 0.01 * static_cast<double>(i + 1), 1e-9);
    }
}

TEST_F(HeldMessages, AStallReplacedByAShorterOrALongerOneMovesTheirDeparture) {
    fiveHeld();
    at(14.0);
    command({{"delay_function", stallFor(2.0)}});   // ends at t = 16 instead of t = 20
    at(15.9);
    EXPECT_TRUE(received().empty());
    at(17.0);
    expectSame(received(), fiveFrom(16.0));
    // and a longer one: from t = 30 to t = 40, made longer at t = 35 until t = 50
    at(30.0);
    command({{"delay_function", stallFor(10.0)}});
    at(31.0);
    for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
    at(35.0);
    command({{"delay_function", stallFor(15.0)}});
    at(49.9);
    EXPECT_TRUE(received().empty());
    at(51.0);
    expectSame(received(), fiveFrom(50.0));
}

TEST_F(HeldMessages, AStallThatStartsLaterHoldsTheMessagesWhoseWorkCrossesItsStart) {
    // A stall from t = 10, sent at t = 9; 100 messages at t = 9.5 (1 s of work): those served before t = 10 leave,
    // the others are held, and leave from the clear at t = 11 on
    at(9.0);
    command({{"delay_function", stallFor(2.0, 1.0)}});
    command({{"delay_function", {{"type", "queue"}, {"update", true}, {"max_backlog_seconds", 2.0}}}});
    at(9.5);
    for (int i = 0; i < 100; i++) send("M" + std::to_string(i), i);
    at(10.5);
    const auto before = received();
    EXPECT_NEAR(static_cast<double>(before.size()), 50.0, 1.0);
    for (const auto& d : before) EXPECT_LE(d.time_received, 10.0 + 1e-9);
    EXPECT_EQ(held(), 100u - before.size());
    command({{"delay_function", kClear}});   // at t = 10.5: the servers work again
    at(12.0);
    const auto after = received();
    ASSERT_EQ(after.size(), 100u - before.size());
    for (size_t i = 0; i < after.size(); i++) EXPECT_NEAR(after[i].time_received, 10.5 + 0.01 * static_cast<double>(before.size() + i + 1) - 0.5, 1e-9) << i;
}

TEST_F(HeldMessages, MeasurementsAndCommandsAreHeldByANode) {
    // The router stalls: the measurements of RTU_1 and the commands of the SCADA wait in it, in their order
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", kQueue}});
    at(10.0);
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", stallFor(5.0)}});
    at(12.0);
    send("M", 1.0);
    order("OPEN", 0.0);
    send("N", 2.0);
    at(14.0);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(held(graph_->getNode(graph_->getPath("RTU_1", "SCADA")[1])), 3u);
    at(16.0);
    expectSame(received(), {{"M", 2.0, 15.01}, {"OPEN", 0.0, 15.02}, {"N", 3.0, 15.03}});
}

TEST_F(HeldMessages, AMessageHeldByTwoElementsInARowWaitsForBoth) {
    // The link stalls until t = 20, the router behind it until t = 25
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", kQueue}});
    at(10.0);
    command({{"delay_function", stallFor(10.0)}});
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", stallFor(15.0)}});
    at(12.0);
    for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
    at(21.0);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(held(), 0u);
    EXPECT_EQ(held(graph_->getNode(graph_->getPath("RTU_1", "SCADA")[1])), 5u);
    at(26.0);
    expectSame(received(), fiveFrom(25.0));
}

TEST_F(HeldMessages, TheCorruptionOfTheElementIsJudgedWhenTheMessageLeavesIt) {
    // A falsification of +10 laid over the link from t = 18 to t = 23: the messages held from t = 12 leave at t = 20,
    // inside its window; one that left at t = 5 was not in it. A falsification that is over when they leave does not act.
    at(5.0);
    send("EARLY", 0.0);
    at(10.0);
    command({{"delay_function", stallFor(10.0)}});
    contingency(pattern("falsified_values", {{"bias", 10.0}, {"delay", 8.0}, {"duration", 5.0}}));
    contingency(pattern("falsified_values", {{"bias", 100.0}, {"delay", 1.0}, {"duration", 4.0}}));
    at(12.0);
    for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
    at(21.0);
    auto expected = fiveFrom(20.0, 11.0);
    expected.insert(expected.begin(), {"EARLY", 1.0, 5.01});
    expectSame(received(), expected);
}

TEST_F(HeldMessages, ADumpKeepsWhatIsHeldForTheEndOfTheStallOrAClear) {
    for (const bool clear : {false, true}) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        subscribe();
        command({{"delay_function", kQueue}});
        fiveHeld();
        restoreAt(19.9);
        EXPECT_EQ(held(), 5u);
        if (clear) {
            at(19.95);
            command({{"delay_function", kClear}});
            at(21.0);
            expectSame(received(), fiveFrom(19.95));
        } else {
            at(21.0);
            expectSame(received(), fiveFrom(20.0));
        }
        EXPECT_EQ(held(), 0u);
        nothingLeftArmed();
    }
}

TEST_F(HeldMessages, AnotherDelayFunctionLetsWhatIsHeldLeaveAtOnce) {
    for (const json& replacement : {json{{"type", "fixed"}, {"delay", 0.1}}, json{{"type", "queue"}, {"reset", true}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}},
                                    json::object()}) {
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        subscribe();
        command({{"delay_function", kQueue}});
        fiveHeld();
        at(15.0);
        command({{"delay_function", replacement}});
        at(16.0);
        std::vector<Delivery> expected;
        for (int i = 0; i < 5; i++) expected.push_back({"M" + std::to_string(i), i + 1.0, 15.0});
        expectSame(received(), expected);
        EXPECT_EQ(held(), 0u);
        at(21.0);  // the callback armed for the end of the stall finds nothing to do
        EXPECT_TRUE(received().empty());
        nothingLeftArmed();
    }
}

TEST_F(HeldMessages, WhatIsHeldLeavesOnTheSimulationThreadWhateverTheThreadOfTheCommand) {
    // A command applied by another thread (as when the simulation is paused): the messages leave from the event loop
    fiveHeld();
    std::vector<std::thread::id> threads;
    Orchestrator::get().subscribe<MeasurementReceived>([&threads](const MeasurementReceived&) { threads.push_back(std::this_thread::get_id()); });
    at(15.0);
    std::thread other([this] { command({{"delay_function", kClear}}); });
    other.join();
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(held(), 5u);  // not let go by the thread of the command
    at(15.5);
    expectSame(received(), fiveFrom(15.0));
    ASSERT_EQ(threads.size(), 5u);
    for (const auto& id : threads) EXPECT_EQ(id, std::this_thread::get_id());
}

TEST_F(HeldMessages, AQueueThatHoldsNothingLeavesNoCallbackAndNoState) {
    // A queue without a stall: messages lost by its buffer are lost, nothing is held, nothing is armed
    at(10.0);
    for (int i = 0; i < 60; i++) send("M" + std::to_string(i), i);
    at(11.0);
    EXPECT_EQ(received().size(), 50u);
    EXPECT_FALSE(link().getElementState().contains("held_messages"));
    nothingLeftArmed();
}

TEST_F(ResentStates, AStateHeldByTheRtuIsKeptByItWhenItLeaves) {
    // RTU_A stalls while it sends CLOSED: the state leaves RTU_A at the end of the stall, and RTU_A keeps it then, so
    // that it sends it again at the next general interrogation (behind the interrogation in the queue of RTU_A)
    graph_->addCharacteristicsToNode("RTU_A", {{"delay_function", kQueue}});
    at(1.0);
    graph_->addCharacteristicsToNode("RTU_A", {{"delay_function", stallFor(4.0)}});
    sendState("CLOSED", true);
    at(4.0);
    EXPECT_TRUE(received().empty());
    at(6.0);
    EXPECT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 1.0, 5.01}}));
    command({{"drop_function", pattern("failure")}}, "RTU_A", "SCADA");
    at(10.0);
    command({{"drop_function", kClear}}, "RTU_A", "SCADA");
    at(11.0);
    EXPECT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 1.0, 10.02}}));
}

namespace {

// ROUTER -> SCADA: a queue of 10 ms per message with a buffer of 3 s, stalled from t = 10 to t = 20. At t = 12 RTU_2
// sends 200 messages H0..H199 (2 s of work), which the stall holds, and RTU_1 sends N through a link of 9 s: N reaches
// the queue at t = 21, after the end the stall has then, behind the work held there.
class HeldBehind : public HeldMessages {
    protected:
        void SetUp() override {
            HeldMessages::SetUp();
            command({{"delay_function", {{"type", "fixed"}, {"delay", 9.0}}}});
            command({{"delay_function", kQueue}}, "ROUTER", "SCADA");
            command({{"delay_function", {{"type", "queue"}, {"update", true}, {"max_backlog_seconds", 3.0}}}}, "ROUTER", "SCADA");
        }

        void heldAndN(double stall_from = 10.0, double stall_for = 10.0) {
            at(stall_from);
            command({{"delay_function", stallFor(stall_for)}}, "ROUTER", "SCADA");
            at(12.0);
            for (int i = 0; i < 200; i++) {
                Orchestrator::get().emit(MeasurementSent("H" + std::to_string(i), Value(0.0), now(), "SCADA", graph_->getPath("RTU_2", "SCADA"), "topic", std::nullopt));
            }
            send("N", 1.0);
        }

        CommunicationLink& queue() { return link("ROUTER", "SCADA"); }

        // The time at which 'id' was delivered, and the last time at which an H was
        static void timesOf(const std::vector<Delivery>& got, const std::string& id, double& t, double& last_h) {
            t = -1.0;
            last_h = -1.0;
            for (const auto& d : got) {
                if (d.id == id) t = d.time_received;
                else if (d.id[0] == 'H') last_h = std::max(last_h, d.time_received);
            }
        }
};

}  // namespace

TEST_F(HeldMessages, AMessageLetGoLeavesNoEarlierThanItReachesTheElement) {
    // RTU_1 -> ROUTER takes 5 s; ROUTER -> SCADA is stalled from 10 to 20. M, sent at 12, reaches the stalled link at
    // 17 and is held there; at 13 the link gets another delay function: M leaves it when it reaches it, at 17
    command({{"delay_function", {{"type", "fixed"}, {"delay", 5.0}}}});
    command({{"delay_function", kQueue}}, "ROUTER", "SCADA");
    at(10.0);
    command({{"delay_function", stallFor(10.0)}}, "ROUTER", "SCADA");
    at(12.0);
    send("M", 1.0);
    EXPECT_EQ(held(link("ROUTER", "SCADA")), 1u);
    at(13.0);
    command({{"delay_function", {{"type", "fixed"}, {"delay", 0.1}}}}, "ROUTER", "SCADA");
    at(30.0);
    expectSame(received(), {{"M", 2.0, 17.0}});
}

TEST_F(HeldMessages, AHeldMessageThatALongerStallLosesIsDeliveredNowhere) {
    // RTU_1 -> ROUTER takes 0.8 s; ROUTER -> SCADA (10 ms per message, a buffer of 0.505 s) is stalled from 10 to 20.
    // H0..H49, sent at 14.2, reach it at 15 and are held. M, sent at 19.5, reaches it at 20.3, after the stall, but
    // waits behind the 50, which leave from 20.01: it is held too. At 19.7 the stall is made to end at 26.5: M meets
    // the 50 at once, 0.51 s of work with its own, more than the buffer. It is lost, and the element drops it
    command({{"delay_function", {{"type", "fixed"}, {"delay", 0.8}}}});
    command({{"delay_function", kQueue}}, "ROUTER", "SCADA");
    at(10.0);
    command({{"delay_function", stallFor(10.0)}}, "ROUTER", "SCADA");
    at(14.2);
    for (int i = 0; i < 50; i++) send("H" + std::to_string(i), i);
    at(19.5);
    send("M", 100.0);
    EXPECT_EQ(held(link("ROUTER", "SCADA")), 51u);
    at(19.7);
    command({{"delay_function", stallFor(6.8)}}, "ROUTER", "SCADA");
    at(40.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 50u);
    for (size_t i = 0; i < got.size(); i++) {
        EXPECT_EQ(got[i].id, "H" + std::to_string(i));
        EXPECT_NEAR(got[i].time_received, 26.5 + 0.01 * static_cast<double>(i + 1), 1e-9) << i;
    }
    EXPECT_EQ(held(link("ROUTER", "SCADA")), 0u);
    nothingLeftArmed();
}

TEST_F(HeldMessages, AClearBeforeTheEndLeavesOneCallbackThatDoesNothingAtTheOldEnd) {
    // The link stalls from 10 to 20, the router from 10 to 30 (10 ms per message each); M0..M4 are sent at 12. The
    // link is cleared at 14: they leave it at 14.01..14.05 and the router holds them. The router is cleared at 15:
    // they leave it at 15.01..15.05 (the router lets them go by a callback at 15, armed by the command) and nothing is
    // held any more. The callback armed before for the end of the router's stall is not taken out of the event
    // queue: it comes at 30 and does nothing
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", kQueue}});
    CommunicationElement& router = graph_->getNode(graph_->getPath("RTU_1", "SCADA")[1]);
    at(10.0);
    command({{"delay_function", stallFor(10.0)}});
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", stallFor(20.0)}});
    at(12.0);
    for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
    at(14.0);
    command({{"delay_function", kClear}});
    at(15.0);
    EXPECT_EQ(held(), 0u);
    EXPECT_EQ(held(router), 5u);
    graph_->addCharacteristicsToNode("ROUTER", {{"delay_function", kClear}});
    EXPECT_EQ(held(router), 5u);  // let go by a callback armed for 15, after the command
    at(15.005);
    EXPECT_EQ(held(router), 0u);
    at(17.0);
    expectSame(received(), fiveFrom(15.0));
    Orchestrator::get().run(1e6);
    EXPECT_EQ(now(), 30.0);
    EXPECT_TRUE(received().empty());
    nothingLeftArmed();
}

TEST_F(HeldBehind, AClearMovesAMessageThatWaitsBehindHeldWorkAfterTheEnd) {
    // N is held although it reaches the queue after the stall: its time depends on it. Cleared at 15, the held work is
    // done at 17 and N, which reaches the queue at 21, leaves at 21.01 as from an idle queue
    heldAndN();
    EXPECT_EQ(held(queue()), 201u);
    at(15.0);
    command({{"delay_function", kClear}}, "ROUTER", "SCADA");
    at(40.0);
    double n, last_h;
    timesOf(received(), "N", n, last_h);
    EXPECT_NEAR(last_h, 17.0, 1e-9);
    EXPECT_NEAR(n, 21.01, 1e-9);
    nothingLeftArmed();
}

TEST_F(HeldBehind, ALongerStallMovesAMessageThatWaitsBehindHeldWork) {
    // The stall is made to end at 25 instead of 20: the held work is done at 27, and N, which now reaches the queue
    // during the stall, leaves behind it
    heldAndN();
    at(15.0);
    command({{"delay_function", stallFor(10.0)}}, "ROUTER", "SCADA");
    at(40.0);
    double n, last_h;
    timesOf(received(), "N", n, last_h);
    EXPECT_NEAR(last_h, 27.0, 1e-9);
    EXPECT_NEAR(n, 27.01, 1e-9);
}

TEST_F(HeldBehind, AMessageSentBeforeAStallStartsIsHeldWhenItReachesTheQueueAfterIt) {
    // At 9 a stall is given from 10 to 13.5 (a delay of 1 s). At 9.5, 200 messages: the first 50 leave before 10, the
    // other 150 are held. N, sent at 9.5 too, reaches the queue at 18.5, after the end of the stall and the work held:
    // it would leave at 18.51. Made longer at 12.4, until 22.4, the stall moves N behind the held work, done at 23.9
    at(9.0);
    command({{"delay_function", stallFor(3.5, 1.0)}}, "ROUTER", "SCADA");
    at(9.5);
    for (int i = 0; i < 200; i++) {
        Orchestrator::get().emit(MeasurementSent("H" + std::to_string(i), Value(0.0), now(), "SCADA", graph_->getPath("RTU_2", "SCADA"), "topic", std::nullopt));
    }
    send("N", 1.0);
    EXPECT_EQ(held(queue()), 151u);
    at(12.4);
    command({{"delay_function", stallFor(10.0)}}, "ROUTER", "SCADA");
    at(40.0);
    double n, last_h;
    timesOf(received(), "N", n, last_h);
    EXPECT_NEAR(last_h, 23.9, 1e-9);
    EXPECT_NEAR(n, 23.91, 1e-9);
}

TEST_F(HeldBehind, AtTheEndOfTheStallAMessageThatWaitsBehindHeldWorkKeepsItsTime) {
    heldAndN();
    at(40.0);
    double n, last_h;
    timesOf(received(), "N", n, last_h);
    EXPECT_NEAR(last_h, 22.0, 1e-9);
    EXPECT_NEAR(n, 22.01, 1e-9);
    nothingLeftArmed();
}

TEST_F(HeldBehind, TwoMessagesAfterTheEndKeepTheirOrderOnTheServer) {
    // N2 reaches the queue 5 ms after N and waited behind it: after the clear it is served after N, not beside it
    heldAndN();
    at(12.005);
    send("N2", 2.0);
    at(15.0);
    command({{"delay_function", kClear}}, "ROUTER", "SCADA");
    at(40.0);
    const auto got = received();
    double n, n2, last_h;
    timesOf(got, "N", n, last_h);
    timesOf(got, "N2", n2, last_h);
    EXPECT_NEAR(n, 21.01, 1e-9);
    EXPECT_NEAR(n2, 21.02, 1e-9);
}

TEST_F(HeldMessages, AHeldMessageMeetsTheLatencyInForceWhenItLeaves) {
    // A latency of 1 s from t = 15: the messages held since 12 leave the queue at the end of the stall and take it
    fiveHeld();
    at(15.0);
    command({{"delay_function", pattern("latency", {{"extra_delay", 1.0}, {"duration", 30.0}})}});
    at(25.0);
    expectSame(received(), fiveFrom(21.0));
}

TEST_F(HeldMessages, AHeldMessageKeepsItsServiceUnderADegradedCapacityAndMeetsItsExtraDelay) {
    // Half the capacity and 0.5 s more from t = 15: the held messages keep the service they were given at 12 and take
    // the extra delay in force when they leave
    fiveHeld();
    at(15.0);
    command({{"delay_function", pattern("degraded_capacity", {{"factor", 0.5}, {"extra_delay", 0.5}, {"duration", 30.0}})}});
    at(25.0);
    expectSame(received(), fiveFrom(20.5));
}

TEST_F(HeldMessages, ANewDescriptionThatKeepsTheStallKeepsWhatIsHeld) {
    fiveHeld();
    at(15.0);
    command({{"delay_function", {{"type", "queue"}, {"update", true}, {"max_backlog_seconds", 2.0}}}});
    at(19.9);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(held(), 5u);
    at(21.0);
    expectSame(received(), fiveFrom(20.0));
    nothingLeftArmed();
}

TEST_F(HeldMessages, TheDestinationHoldsWhatReachesIt) {
    // The SCADA itself stalls: what reaches it is delivered at the end of the stall
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", kQueue}});
    at(10.0);
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", stallFor(5.0)}});
    at(12.0);
    send("M", 1.0);
    at(14.0);
    EXPECT_TRUE(received().empty());
    at(16.0);
    expectSame(received(), {{"M", 2.0, 15.01}});
}

TEST_F(HeldMessages, NothingIsKeptInMemoryOnceNothingIsHeld) {
    fiveHeld();
    EXPECT_GT(link().heldCapacity(), 0u);
    at(21.0);
    EXPECT_EQ(received().size(), 5u);
    EXPECT_EQ(link().heldCapacity(), 0u);
}

TEST_F(ResentStates, AGeneralInterrogationHeldByTheRtuIsAnsweredWhenItLeaves) {
    // RTU_A stalls from 9.5 to 14.5; the link to the SCADA fails from 5 to 10. At 10 the SCADA sends a general
    // interrogation, which RTU_A holds: RTU_A answers it when it lets it go, at 14.5, and sends its states again then
    graph_->addCharacteristicsToNode("RTU_A", {{"delay_function", kQueue}});
    at(1.0);
    sendState("CLOSED", true);
    at(2.0);
    ASSERT_EQ(received(), (std::vector<Delivery>{{"CLOSED", 1.0, 1.01}}));
    at(5.0);
    command({{"drop_function", pattern("failure")}}, "RTU_A", "SCADA");
    at(9.5);
    graph_->addCharacteristicsToNode("RTU_A", {{"delay_function", stallFor(5.0)}});
    at(10.0);
    command({{"drop_function", kClear}}, "RTU_A", "SCADA");
    at(14.4);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(rtu().getElementState().value("held_messages", size_t(0)), 1u);
    at(20.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].id, "CLOSED");
    EXPECT_NEAR(got[0].time_received, 14.52, 1e-9);  // the interrogation leaves at 14.51, the state behind it
}

TEST_F(HeldMessages, AMessageHeldAtTheEndOfAPathThatRepeatsItsDestinationIsDeliveredOnce) {
    // A path whose destination is repeated (…, SCADA, SCADA): the walk applies the SCADA once, as the destination. The
    // SCADA stalls from 10 to 15; M, sent at 12 along that path, is held by it and delivered once when the stall is
    // over, as P, sent at the same time along the plain path, right behind it. The SCADA serves the three messages of
    // the test, not more
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", kQueue}});
    auto path = graph_->getPath("RTU_1", "SCADA");
    path.push_back(path.back());
    at(5.0);
    Orchestrator::get().emit(MeasurementSent("A", Value(1.0), now(), "SCADA", path, "topic", std::nullopt));
    at(9.0);
    ASSERT_EQ(received().size(), 1u);
    at(10.0);
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", stallFor(5.0)}});
    at(12.0);
    Orchestrator::get().emit(MeasurementSent("M", Value(2.0), now(), "SCADA", path, "topic", std::nullopt));
    Orchestrator::get().emit(MeasurementSent("P", Value(3.0), now(), "SCADA", graph_->getPath("RTU_1", "SCADA"), "topic", std::nullopt));
    at(30.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].id, "M");
    EXPECT_EQ(got[1].id, "P");
    EXPECT_NEAR(got[0].time_received, 15.01, 1e-9);
    EXPECT_NEAR(got[1].time_received, 15.02, 1e-9);
    EXPECT_EQ(graph_->getNode(path.back()).getElementState().at("delay_function").at("served"), 3);
    nothingLeftArmed();
}

TEST_F(HeldMessages, AMessageHeldOnALinkOfAPathThatRepeatsItsDestinationIsDeliveredOnce) {
    // The same with the link stalled: D, sent at 12.5 along the path that repeats the SCADA, leaves the link behind
    // M0..M4 and is delivered once, at the SCADA, with the bias of the link
    auto path = graph_->getPath("RTU_1", "SCADA");
    path.push_back(path.back());
    fiveHeld();
    at(12.5);
    Orchestrator::get().emit(MeasurementSent("D", Value(9.0), now(), "SCADA", path, "topic", std::nullopt));
    at(30.0);
    auto expected = fiveFrom(20.0);
    expected.push_back({"D", 10.0, 20.06});
    expectSame(received(), expected);
    nothingLeftArmed();
}

TEST_F(HeldMessages, AMessageReleasedIntoAnElementWhoseStallIsOverLeavesItAsIfNotHeld) {
    // The link stalls from 10 to 20, the SCADA (a queue too) from 10 to 15. M0..M4, sent at 12, leave the link at
    // 20.01..20.05 and reach the SCADA after the end of its stall; the SCADA has seen nothing sent after 12, so to
    // the SCADA its stall may still go on: it holds them, and lets them go at once, at the time they have without the
    // stall, 20.02..20.06, each once
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", kQueue}});
    at(10.0);
    command({{"delay_function", stallFor(10.0)}});
    graph_->addCharacteristicsToNode("SCADA", {{"delay_function", stallFor(5.0)}});
    at(12.0);
    for (int i = 0; i < 5; i++) send("M" + std::to_string(i), i);
    at(30.0);
    expectSame(received(), fiveFrom(20.01));
    CommunicationElement& scada = graph_->getNode(graph_->getPath("RTU_1", "SCADA").back());
    EXPECT_EQ(held(scada), 0u);
    EXPECT_EQ(scada.getElementState().at("delay_function").at("served"), 5);
    nothingLeftArmed();
}

TEST_F(HeldMessages, WithAFewMessagesOnTheirWayAClearLetsWhatTheLinkHeldGoFromTheClear) {
    // The link from the router to the SCADA serves a message in 0.1 ms. RTU_1 sends 100 messages every 0.1 s, which
    // reach the router at once; RTU_2 sends one a second, which its link delays by 4.2 s. The link to the SCADA stalls
    // for 600 s at 100 and is cleared at 190: the few on their way hold back the folds of the log behind them, about
    // 4 200 entries, and the queue does not give up. Everything sent from 100 to 190 is delivered from the clear on,
    // one after the other, not at the end the stall had (700)
    const json fast = {{"type", "queue"}, {"link_rate_bps", 4800000}, {"message_size_bytes", 60}};
    json late = fast;
    late["propagation_delay"] = 4.2;
    command({{"delay_function", fast}});
    command({{"delay_function", late}}, "RTU_2", "ROUTER");
    command({{"delay_function", fast}}, "ROUTER", "SCADA");
    const auto send2 = [this](const std::string& id) {
        Orchestrator::get().emit(MeasurementSent(id, Value(0.0), now(), "SCADA", graph_->getPath("RTU_2", "SCADA"), "topic", std::nullopt));
    };
    at(100.0);
    command({{"delay_function", stallFor(600.0)}}, "ROUTER", "SCADA");
    size_t sent = 0;
    for (int step = 1; step <= 900; step++) {
        at(100.0 + 0.1 * step - 0.05);
        for (int i = 0; i < 100; i++, sent++) send("F" + std::to_string(sent), 0.0);
        if (step % 10 == 0) {
            send2("S" + std::to_string(step / 10));
            sent++;
        }
        if (step == 900) break;
    }
    at(190.0);
    EXPECT_TRUE(received().empty());
    EXPECT_FALSE(link("ROUTER", "SCADA").getElementState()["delay_function"].contains("held_given_for_good"));
    command({{"delay_function", kClear}}, "ROUTER", "SCADA");
    at(250.0);
    const auto got = received();
    EXPECT_EQ(got.size(), sent);
    double last = 0.0;
    for (const auto& d : got) {
        EXPECT_GT(d.time_received, 190.0) << d.id;
        last = std::max(last, d.time_received);
    }
    // 90 090 messages of 0.1 ms each from the clear, the last of RTU_2 reaching the link 4.2 s after it was sent
    EXPECT_LT(last, 190.0 + 0.0001 * static_cast<double>(sent) + 0.01);
    Orchestrator::get().run(1e6);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(held(link("ROUTER", "SCADA")), 0u);
}

TEST_F(HeldMessages, AStallEndedEarlyThenMovedTwiceGivesTheTimesOfALinkThatNeverFolds) {
    // The link from the router to the SCADA serves a message in 0.5 ms. RTU_1 sends one message every millisecond
    // from 99 to 106, which reach the router at once (the link busy half the time); RTU_2 sends one every 10 ms, which
    // its link delays by 0.35 s. The link
    // to the SCADA stalls for 10 s at 100; at 101.1 a stall of 12 s from 101.6 (the first one ends then); at 102.6 a
    // stall of 30 s; a clear at 104.05. The link folds its log from 8 entries on, and from 256, as it does: every
    // message is delivered at the time the same link gives it when it never folds, to the bit, and none sent after 100
    // while a stall is in force
    const auto run = [this](size_t fold_first) {
        const size_t kept = ifm::QueueDelay::fold_first_;
        ifm::QueueDelay::fold_first_ = fold_first;
        const json fast = {{"type", "queue"}, {"link_rate_bps", 960000}, {"message_size_bytes", 60}};
        json late = fast;
        late["propagation_delay"] = 0.35;
        command({{"delay_function", fast}});
        command({{"delay_function", late}}, "RTU_2", "ROUTER");
        command({{"delay_function", fast}}, "ROUTER", "SCADA");
        const std::vector<std::pair<double, json>> commands = {
            {100.0, stallFor(10.0)}, {101.1, stallFor(12.0, 0.5)}, {102.6, stallFor(30.0)}, {104.05, kClear}};
        size_t next = 0;
        std::map<std::string, double> times;
        for (int step = 0; step < 7000; step++) {
            const double t = 99.0005 + 0.001 * step;
            for (; next < commands.size() && commands[next].first <= t; next++) {
                at(commands[next].first);
                command({{"delay_function", commands[next].second}}, "ROUTER", "SCADA");
            }
            at(t);
            send("F" + std::to_string(step), 0.0);
            if (step % 10 == 0)
                Orchestrator::get().emit(
                    MeasurementSent("S" + std::to_string(step), Value(0.0), now(), "SCADA", graph_->getPath("RTU_2", "SCADA"), "topic", std::nullopt));
        }
        at(200.0);
        for (const auto& d : received()) times[d.id] = d.time_received;
        EXPECT_EQ(held(link("ROUTER", "SCADA")), 0u);
        ifm::QueueDelay::fold_first_ = kept;
        return times;
    };
    const uint64_t folds = ifm::QueueDelay::folds_;
    const auto never = run(1u << 30);
    ASSERT_EQ(never.size(), 7700u);  // 7000 from RTU_1, 700 from RTU_2
    for (size_t fold_first : {size_t(8), ifm::QueueDelay::kFoldFirst}) {
        TearDown();
        SetUp();
        const auto got = run(fold_first);
        ASSERT_EQ(got.size(), never.size()) << fold_first;
        size_t apart = 0, in_a_stall = 0;
        for (const auto& [id, time] : got) {
            if (never.at(id) != time) apart++;
            const int step = std::stoi(id.substr(1));
            if (99.0005 + 0.001 * step > 100.0 && ((time > 100.0 && time <= 101.1) || (time > 101.6 && time <= 104.05))) in_a_stall++;
        }
        EXPECT_EQ(apart, 0u) << fold_first;
        EXPECT_EQ(in_a_stall, 0u) << fold_first;
    }
    EXPECT_GT(ifm::QueueDelay::folds_, folds);
}
