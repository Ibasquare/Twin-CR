/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the core model interface (FunctionRegistry.h): registry behaviour with the core legacy functions only,
// then the plugin route: libifm_models loaded with dlopen into a host that exports its symbols, as orchestrator_exec does.
// The tests run in order inside one process because a loaded plugin cannot be unloaded.

#include "FunctionRegistry.h"
#include "MessageMark.h"
#include "Tase2.h"

#include <gtest/gtest.h>

#include <memory>
#include <sstream>

using json = nlohmann::json;
using namespace ifm;

namespace {

struct TestInfo : public InformationReceived {
    TestInfo(double time_sent) : InformationReceived("TM_1", Value(1.0), time_sent, "SCADA", {}, "topic", std::nullopt, time_sent) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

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

const FunctionContext kContext{42, 0.0};

void loadModelsPlugin() {
    PluginLoader::load(IFM_MODELS_PLUGIN_PATH, "/");
}

}  // namespace

TEST(Registry, A_CoreLegacyFunctionsAreRegistered) {
    auto& delays = DelayFunctionRegistry::get();
    auto& drops = DropFunctionRegistry::get();
    EXPECT_TRUE(delays.has("fixed"));
    EXPECT_TRUE(delays.has("gauss"));
    EXPECT_TRUE(drops.has("fixed"));
    EXPECT_TRUE(drops.has("random"));
    EXPECT_EQ(delays.provider("fixed"), "core");
    EXPECT_EQ(drops.provider("random"), "core");
    EXPECT_FALSE(delays.has("lognormal"));
    EXPECT_FALSE(drops.has("outage_repair"));

    auto fixed = delays.create(json{{"type", "fixed"}, {"delay", 0.25}}, kContext);
    TestInfo info(1.0);
    fixed->apply(info);
    EXPECT_DOUBLE_EQ(info.time_received, 1.25);

    // A delay is never negative: refused for "fixed", clamped at zero for "gauss"
    EXPECT_THROW(delays.create(json{{"type", "fixed"}, {"delay", -0.1}}, kContext), std::invalid_argument);
    auto gauss = delays.create(json{{"type", "gauss"}, {"mean", 0.0}, {"stddev", 1.0}}, kContext);
    for (int i = 0; i < 10000; i++) {
        TestInfo draw(1.0);
        gauss->apply(draw);
        ASSERT_GE(draw.time_received, 1.0) << i;
    }
    // No spread: the mean itself (std::normal_distribution is not defined for a zero deviation)
    auto constant = delays.create(json{{"type", "gauss"}, {"mean", 0.2}, {"stddev", 0.0}}, kContext);
    TestInfo no_spread(1.0);
    constant->apply(no_spread);
    EXPECT_DOUBLE_EQ(no_spread.time_received, 1.2);
    EXPECT_THROW(delays.create(json{{"type", "gauss"}, {"mean", 0.2}, {"stddev", -0.1}}, kContext), std::invalid_argument);

    auto random = drops.create(json{{"type", "random"}, {"value", 1.0}}, kContext);
    EXPECT_TRUE(random->apply(0.0));
    EXPECT_TRUE(random->makesUnavailable());
    EXPECT_FALSE(std::isfinite(random->nextAvailabilityTransition(0.0)));
}

TEST(Registry, B_UnknownOrMalformedTypesAreRejectedWithTheListOfTypes) {
    try {
        DelayFunctionRegistry::get().create(json{{"type", "nope"}}, kContext);
        FAIL() << "expected invalid_argument";
    } catch (const std::invalid_argument& e) {
        std::string what = e.what();
        EXPECT_NE(what.find("nope"), std::string::npos);
        EXPECT_NE(what.find("fixed (core)"), std::string::npos);
    }
    EXPECT_THROW(DelayFunctionRegistry::get().create(json{{"delay", 1.0}}, kContext), std::invalid_argument);
    EXPECT_THROW(DelayFunctionRegistry::get().create(json(3.0), kContext), std::invalid_argument);
    EXPECT_THROW(DropFunctionRegistry::get().create(json{{"type", "fixed"}}, kContext), nlohmann::json::out_of_range);  // missing "value"
}

TEST(Plugin, C_MissingPluginIsReported) {
    EXPECT_THROW(PluginLoader::load("does_not_exist.so", "/tmp"), std::invalid_argument);
    EXPECT_TRUE(PluginLoader::loaded().empty());
}

TEST(Plugin, D_LoadingTheModelsPluginRegistersAndOverridesFunctions) {
    loadModelsPlugin();
    ASSERT_EQ(PluginLoader::loaded().size(), 1u);
    PluginLoader::load(IFM_MODELS_PLUGIN_PATH, "/");  // idempotent
    EXPECT_EQ(PluginLoader::loaded().size(), 1u);

    auto& delays = DelayFunctionRegistry::get();
    auto& drops = DropFunctionRegistry::get();
    for (const char* type : {"lognormal", "gamma", "exponential", "uniform", "pareto", "weibull", "distribution", "normal"})
        EXPECT_TRUE(delays.has(type)) << type;
    EXPECT_TRUE(drops.has("gilbert_elliott"));
    EXPECT_TRUE(drops.has("outage_repair"));
    // The core names are now served by the models, with a superset of the syntax
    EXPECT_EQ(delays.provider("fixed"), "ifm-models");
    EXPECT_EQ(delays.provider("gauss"), "ifm-models");
    EXPECT_EQ(drops.provider("random"), "ifm-models");
    EXPECT_EQ(drops.provider("fixed"), "core");

    // Core syntax still accepted ...
    auto fixed = delays.create(json{{"type", "fixed"}, {"delay", 0.25}}, kContext);
    TestInfo info(1.0);
    fixed->apply(info);
    EXPECT_DOUBLE_EQ(info.time_received, 1.25);
    // ... and the extended one
    auto ramp = delays.create(json{{"type", "fixed"}, {"delay", {{"type", "ramp"}, {"start", 10}, {"end", 20}, {"from", 0.0}, {"to", 1.0}}}, {"fifo", true}}, kContext);
    TestInfo mid(15.0);
    ramp->apply(mid);
    EXPECT_DOUBLE_EQ(mid.time_received, 15.5);
    EXPECT_TRUE(ramp->state(0.0).contains("last_departure"));
}

TEST(Plugin, E_PluginFunctionsSerialiseThroughTheHostArchives) {
    loadModelsPlugin();
    // A function defined in the plugin, created through the registry, dumped and restored by the host: the ser20
    // polymorphic bindings registered by the plugin must be the host's (shared registries across the shared object)
    auto& delays = DelayFunctionRegistry::get();
    std::shared_ptr<DelayFunction> delay = delays.create(json{{"type", "lognormal"}, {"mean", 0.1}, {"stddev", 0.03}, {"fifo", true}}, FunctionContext{7, 0.0});
    for (int i = 0; i < 50; i++) {
        TestInfo info(i * 0.1);
        delay->apply(info);
    }
    auto copy = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(delay));
    ASSERT_NE(copy, nullptr);
    for (int i = 50; i < 500; i++) {
        TestInfo a(i * 0.1), b(i * 0.1);
        delay->apply(a);
        copy->apply(b);
        ASSERT_DOUBLE_EQ(a.time_received, b.time_received) << i;
    }

    std::shared_ptr<DropFunction> outage = DropFunctionRegistry::get().create(json{
        {"type", "outage_repair"},
        {"up_duration", {{"type", "exponential"}, {"mean", 1000.0}}},
        {"down_duration", {{"type", "fixed"}, {"value", 10.0}}},
        {"first_transition_at", 30.0}
    }, FunctionContext{9, 5.0});
    EXPECT_DOUBLE_EQ(outage->nextAvailabilityTransition(5.0), 30.0);
    EXPECT_TRUE(outage->availableAt(29.0));
    EXPECT_FALSE(outage->availableAt(31.0));
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(outage));
    EXPECT_DOUBLE_EQ(restored->nextAvailabilityTransition(31.0), 40.0);
    EXPECT_EQ(restored->state(0.0)["state"], "down");
}

TEST(Plugin, F_RelativeTimesAreCountedFromActivation) {
    loadModelsPlugin();
    // A live command activated at t = 300 with an outage "in 5 s for 10 s"
    auto outage = DropFunctionRegistry::get().create(json{
        {"type", "outage_repair"}, {"relative_times", true}, {"first_transition_at", 5.0},
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", 10.0}}}
    }, FunctionContext{11, 300.0});
    EXPECT_DOUBLE_EQ(outage->nextAvailabilityTransition(300.0), 305.0);
    EXPECT_TRUE(outage->availableAt(304.9));
    EXPECT_FALSE(outage->availableAt(305.0));
    EXPECT_DOUBLE_EQ(outage->nextAvailabilityTransition(305.0), 315.0);
    EXPECT_TRUE(outage->availableAt(315.0));

    EXPECT_THROW(DelayFunctionRegistry::get().create(json{{"type", "gauss"}, {"mean", 0.1}, {"stddev", 0.01}, {"min", -1.0}}, kContext),
                 std::invalid_argument);
    EXPECT_THROW(DelayFunctionRegistry::get().create(json{{"type", "gauss"}, {"mean", 0.1}, {"stddev", -0.01}}, kContext),
                 std::invalid_argument);
    // No spread: the mean itself, raised to "min"
    auto no_spread = DelayFunctionRegistry::get().create(json{{"type", "gauss"}, {"mean", 0.1}, {"stddev", 0.0}, {"min", 0.3}}, kContext);
    TestInfo constant(1.0);
    no_spread->apply(constant);
    EXPECT_DOUBLE_EQ(constant.time_received, 1.3);

    // Without "relative_times" the instant is absolute: a first transition before the activation is refused
    EXPECT_THROW(DropFunctionRegistry::get().create(json{
        {"type", "outage_repair"}, {"first_transition_at", 5.0},
        {"up_duration", {{"type", "exponential"}, {"mean", 1e6}}},
        {"down_duration", {{"type", "fixed"}, {"value", 10.0}}}
    }, FunctionContext{11, 300.0}), std::invalid_argument);

    // A delay ramp over the 20 s following activation at t = 40
    auto ramp = DelayFunctionRegistry::get().create(json{
        {"type", "fixed"}, {"relative_times", true},
        {"delay", {{"type", "ramp"}, {"start", 0}, {"end", 20}, {"from", 0.1}, {"to", 1.1}}}
    }, FunctionContext{1, 40.0});
    TestInfo before(39.0), middle(50.0), after(70.0);
    ramp->apply(before);
    ramp->apply(middle);
    ramp->apply(after);
    EXPECT_DOUBLE_EQ(before.time_received, 39.1);
    EXPECT_DOUBLE_EQ(middle.time_received, 50.6);
    EXPECT_DOUBLE_EQ(after.time_received, 71.1);
}


TEST(Plugin, G_QueueIsRegisteredAndReportsLosses) {
    loadModelsPlugin();
    ASSERT_TRUE(DelayFunctionRegistry::get().has("queue"));
    EXPECT_EQ(DelayFunctionRegistry::get().provider("queue"), "ifm-models");
    auto queue = DelayFunctionRegistry::get().create(json{
        {"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 60}, {"max_queue_messages", 2}
    }, FunctionContext{3, 0.0});
    TestInfo a(1.0), b(1.0), c(1.0);
    EXPECT_FALSE(queue->applyWithLoss(a));
    EXPECT_FALSE(queue->applyWithLoss(b));
    EXPECT_TRUE(queue->applyWithLoss(c));  // a third message finds two in the element
    EXPECT_DOUBLE_EQ(a.time_received, 1.0075);
    EXPECT_DOUBLE_EQ(b.time_received, 1.015);
    EXPECT_EQ(queue->state(0.0)["dropped"], 1);
    // Legacy delay functions never lose a message through the hook
    auto fixed = DelayFunctionRegistry::get().create(json{{"type", "fixed"}, {"delay", 0.1}}, kContext);
    TestInfo d(2.0);
    EXPECT_FALSE(fixed->applyWithLoss(d));
    EXPECT_DOUBLE_EQ(d.time_received, 2.1);
}

// The mark of the message in progress (MessageMark.h) is one variable of the host: the functions of the plugin read
// and change the one the host reads, not a copy of their own
TEST(Plugin, H_ThePluginFunctionsShareTheMarkOfTheHost) {
    loadModelsPlugin();
    ASSERT_EQ(CorruptionFunctionRegistry::get().provider("integrity_check"), "ifm-models");
    const auto tm = tase2::Tase2Extension("id", tase2::SignalisationType::TM, tase2::CAUSE_SPONTANEOUS, tase2::QUALITY_VALIDITY_GOOD, false);
    MeasurementReceived m(MeasurementSent("TM_1", Value(10.0), 1.0, "SCADA", {0, 1}, "topic", tm), 1.0);
    // A function of the plugin marks the message: the host sees the mark
    auto bias = CorruptionFunctionRegistry::get().create(json{{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}}, kContext);
    message_mark::current() = 0;
    bias->apply(m);
    EXPECT_EQ(message_mark::current(), message_mark::kNonCredible);
    // A function of the plugin reads the mark of the host: the check loses the message the host has marked
    auto check = CorruptionFunctionRegistry::get().create(json{{"type", "integrity_check"}}, kContext);
    check->apply(m);
    EXPECT_EQ(message_mark::current(), message_mark::kNonCredible | message_mark::kLost);
    message_mark::current() = 0;
    check->apply(m);
    EXPECT_EQ(message_mark::current(), 0);
    EXPECT_EQ(check->state(1.0).at("rejected"), 1);
}
