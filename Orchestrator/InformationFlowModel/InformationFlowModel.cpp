/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "InformationFlowModel.h"
#include "FunctionRegistry.h"
#include "ClickHouseLogger.h"
#include "Orchestrator.h"
#include "../utils/TomlExtension.h"

#include <graaflib/graph.h>
#include <spdlog/spdlog.h>
#include <memory>
#include <sstream>


InformationFlowModel::InformationFlowModel(bool with_subscriptions, ClickHouseLogger& logger, std::optional<nlohmann::json> cycosim_config):
logger_(logger) {
    const auto& working_dir = Orchestrator::get().getWorkingDir();
    const auto& config = Orchestrator::get().getConfig();

    std::filesystem::path cyber_config_file = working_dir / get_or_throw<std::string>(config, {"input_files", "cyber_config_file"});
    std::string scada_location = get_or_throw<std::string>(config, {"hmi", "location"});

    loadPlugins();

    // Simulation seed of the random streams: [information_flow_model] seed = 12345 (same config + same seed => same results)
    auto seed = static_cast<uint64_t>(get_or_continue<int64_t>(config, {"information_flow_model", "seed"}).value_or(0));

    network_graph_ = std::make_unique<NetworkGraph>(cyber_config_file, scada_location, cycosim_config, seed);

    if (with_subscriptions) {
        initSubscriptions();
    }
}

InformationFlowModel::InformationFlowModel(ClickHouseLogger& logger, double time): logger_(logger) {
    loadPlugins();  // Plugin-defined functions must be registered before the dump is deserialised
    auto string_buf = logger_.loadDump("InformationFlowModel", time);
    std::istringstream ss(string_buf);
    ser20::BinaryInputArchive ar(ss);
    ar(*this);

    initSubscriptions();
}

void InformationFlowModel::initSubscriptions() {
    Orchestrator::get().subscribeTo<MeasurementSent, &InformationFlowModel::handleMeasurementSent>(this);
    Orchestrator::get().subscribeTo<ControlSent, &InformationFlowModel::handleControlSent>(this);
    Orchestrator::get().subscribeTo<DumpStateEvent, &InformationFlowModel::handleDumpStateEvent>(this);
}

void InformationFlowModel::dumpState(const std::filesystem::path dump_path){
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::ofstream os(dump_path, std::ios::binary);
    ser20::BinaryOutputArchive archive(os);
    archive(*this);
}

void InformationFlowModel::handleMeasurementSent(const MeasurementSent& info) {
    // Copy info in a MeasurementReceived event (with time_received=current_time)
    auto info_received = MeasurementReceived(info, Orchestrator::get().getCurrentTime());
    // Apply delay, drop and corruption functions on the created MeasurementReceived event (possibly modifying info.time_received and info.value)
    bool dropped = propagateInformation<MeasurementReceived>(info_received);
    if (!dropped) {
        // Emit the event if it is not dropped
        Orchestrator::get().emitLater(std::move(info_received), info_received.time_received);
    }
}

void InformationFlowModel::handleControlSent(const ControlSent& info) {
    // Copy info in a ControlReceived event (with time_received=current_time)
    auto info_received = ControlReceived(info, Orchestrator::get().getCurrentTime());
    // Apply delay, drop and corruption functions on the created ControlReceived event (possibly modifying info.time_received and info.value)
    bool dropped = propagateInformation<ControlReceived>(info_received);
    if (!dropped) {
        // Emit the event if it is not dropped
        Orchestrator::get().emitLater(std::move(info_received), info_received.time_received);
    }
}

void InformationFlowModel::handleDumpStateEvent(const DumpStateEvent& event) {
    std::ostringstream bin(std::ios::binary);
    ser20::BinaryOutputArchive archive(bin);
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        archive(*this);
    }
    logger_.saveDump("InformationFlowModel", event.time, bin.str());
}

std::vector<graaf::vertex_id_t> InformationFlowModel::getPath(const std::string& source, const std::string& destination) const {
    return network_graph_->getPath(source, destination);
}

template<typename T>
bool InformationFlowModel::propagateInformation(T& info) {
    // Uncontended except while another thread reads or changes characteristics (Game Master commands and getters)
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    graaf::vertex_id_t sender;
    graaf::vertex_id_t receiver;
    bool dropped = false;

    if (info.path.size() < 1) {
        throw std::runtime_error("Information routing should contain at least 1 elements: " + std::string(info));
    }
    // Case: routing with a single element
    if (info.path.size() == 1) {
        receiver = info.path.front();
        dropped = network_graph_->getNode(receiver).apply(info);
        return dropped;
    }

    // Case: routing with multiple elements
    auto it = info.path.begin();
    sender = *it;
    it++;
    do {
        receiver = *it;

        if (sender == receiver) {
            it++;
            continue;
        }

        dropped = network_graph_->getNode(sender).apply(info);
        if (dropped)
            return true;

        dropped = network_graph_->getLink(sender, receiver).apply(info);
        if (dropped)
            return true;

        sender = *it;
        it++;
    } while (it != info.path.end());

    dropped = network_graph_->getNode(receiver).apply(info);
    return dropped;
}

void InformationFlowModel::loadPlugins() {
    // [information_flow_model] plugins = ["libifm_models.so"]: shared libraries registering extra delay/drop functions
    const auto& config = Orchestrator::get().getConfig();
    const auto& working_dir = Orchestrator::get().getWorkingDir();
    if (auto plugins = config["information_flow_model"]["plugins"].as_array()) {
        for (const auto& entry : *plugins) {
            if (auto path = entry.value<std::string>()) {
                ifm::PluginLoader::load(*path, working_dir.string());
            } else {
                throw std::invalid_argument("[information_flow_model] plugins must be a list of strings");
            }
        }
    }
    spdlog::info("Information flow model: {} delay and {} drop function types available", ifm::DelayFunctionRegistry::get().types().size(), ifm::DropFunctionRegistry::get().types().size());
}
