/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/*
 * Doubles of the three classes that would reach a server from the tests of the scenario handler.
 *
 * The scenario handler and the information flow model are the real ones. They refer to the ClickHouse logger, to
 * the broker and to the Dynawo interface, whose own code connects to ClickHouse, to NATS and to Dynawo. This file
 * defines the member functions of these classes that the tests can reach, so that the linker never takes the real
 * ones: the logger keeps the dumps in memory, and the broker and the Dynawo interface refuse to be used. If a test
 * comes to need a member function that is not defined here, the link fails on a symbol defined twice: it does not
 * fall back on the code that connects.
 */

#include "Broker.h"
#include "ClickHouseLogger.h"
#include "DynawoInterface.h"
#include "TestDoubles.h"

#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

std::map<std::pair<std::string, double>, std::string>& dumps() {
    static std::map<std::pair<std::string, double>, std::string> store;
    return store;
}

[[noreturn]] void notInTests(const char* what) {
    throw std::logic_error(std::string(what) + " is not available in the tests of the scenario handler");
}

}  // namespace

namespace scenario_handler_tests {

void forgetDumps() { dumps().clear(); }

size_t dumpCount() { return dumps().size(); }

}  // namespace scenario_handler_tests

// --- ClickHouse logger: dumps kept in memory, nothing else -----------------------------------------------------------

ClickHouseLogger::ClickHouseLogger(std::filesystem::path config_path, const std::string& base_db_name, double start_time, bool save_input_files) :
curl_(nullptr), config_path_(std::move(config_path)), base_db_name_(base_db_name) {
    (void) start_time; (void) save_input_files;
}

ClickHouseLogger::~ClickHouseLogger() = default;

void ClickHouseLogger::saveDump(const std::string& dump_name, double time, const std::string& bin) {
    dumps()[{dump_name, time}] = bin;
}

std::string ClickHouseLogger::loadDump(const std::string& dump_name, double time) {
    auto it = dumps().find({dump_name, time});
    if (it == dumps().end()) throw std::runtime_error("No dump of " + dump_name + " at t = " + std::to_string(time));
    return it->second;
}

void ClickHouseLogger::logOutputFile(const std::filesystem::path& path) { (void) path; }

// --- Broker: never created by these tests ----------------------------------------------------------------------------

Broker::Broker() { notInTests("The broker"); }

Broker::~Broker() = default;

void Broker::publishIntermediaryMeasurement(const MeasurementReceived& info, const std::string& location) {
    (void) info; (void) location;
    notInTests("The broker");
}

void Broker::publishIntermediaryControl(const ControlReceived& info, const std::string& location) {
    (void) info; (void) location;
    notInTests("The broker");
}

// --- Dynawo interface: the handler of the tests has none -------------------------------------------------------------

std::string DynawoInterface::getInputFromIidm(const std::string& iidm_id, const std::string& attribute) const {
    (void) iidm_id; (void) attribute;
    notInTests("The Dynawo interface");
}

std::string DynawoInterface::getOutputFromIidm(const std::string& iidm_id, const std::string& attribute) const {
    (void) iidm_id; (void) attribute;
    notInTests("The Dynawo interface");
}

std::string DynawoInterface::getInputFromDynamicModel(const std::string& dynamic_model, const std::string& kind) const {
    (void) dynamic_model; (void) kind;
    notInTests("The Dynawo interface");
}

void DynawoInterface::scaleMultiplierBy(const std::string& id, double multiplier_increase) {
    (void) id; (void) multiplier_increase;
    notInTests("The Dynawo interface");
}
