/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef INFORMATION_FLOW_MODEL_H
#define INFORMATION_FLOW_MODEL_H

#include "CommunicationElements.h"
#include "Information.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "SerialisationHelper.h"
#include "ClickHouseLogger.h"

#include <toml++/toml.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <nlohmann/json.hpp>

class InformationFlowModel {
    public:
        InformationFlowModel(bool with_subscriptions, ClickHouseLogger& logger, std::optional<nlohmann::json> cycosim_config);

        /**
         * Construct from previously dumped archive fetched from Clickhouse
         */
        InformationFlowModel(ClickHouseLogger& logger, double time);

        /**
         * Dump state to binary archive
         */
        void dumpState(const std::filesystem::path dump_path);

        void handleMeasurementSent(const MeasurementSent& info);
        void handleControlSent(const ControlSent& info);
        void handleDumpStateEvent(const DumpStateEvent& event);

        bool handleCycosimMeasurement(const MeasurementSent &info);
        bool handleCycosimControl(const ControlSent &info);

        /**
         * Apply the delay, drop, and corruption function of all CommunicationElements between the source and destination of 'info'
         */
        template<typename T>
        bool propagateInformation(T& info);

        /**
         * Get the list of vertices (by vertex_id) from the CommunicationNode with name 'source' to the one with name 'destination'
         */
        std::vector<graaf::vertex_id_t> getPath(const std::string& source, const std::string& destination) const;

        /**
         * Set the characteristics of the node with name "node_name". The characteristics are read from the "characteristics" json.
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void addCharacteristicsToNode(const std::string& node_name, const nlohmann::json::basic_json::value_type& characteristics, Mode mode=Mode::Execute) {
            if (mode == Mode::Execute && mustHandOverToMainThread()) {
                // Live command received on another thread: applied by the simulation thread, as an event at the current
                // simulation time (validation already ran here)
                Orchestrator::get().scheduleEvent(Orchestrator::get().getCurrentTime(),
                    makeCallback<&InformationFlowModel::addCharacteristicsToNode>(this, node_name, nlohmann::json(characteristics), mode));
                return;
            }
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            network_graph_->addCharacteristicsToNode(node_name, characteristics, mode);
        }

        /**
         * Set the characteristics of the link from "source" to "destination". The characteristics are read from the "characteristics" json.
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void addCharacteristicsToLink(const std::string& source, const std::string& destination, const nlohmann::json::basic_json::value_type& characteristics, Mode mode=Mode::Execute) {
            if (mode == Mode::Execute && mustHandOverToMainThread()) {
                Orchestrator::get().scheduleEvent(Orchestrator::get().getCurrentTime(),
                    makeCallback<&InformationFlowModel::addCharacteristicsToLink>(this, source, destination, nlohmann::json(characteristics), mode));
                return;
            }
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            network_graph_->addCharacteristicsToLink(source, destination, characteristics, mode);
        }

        /**
         * End the contingency patterns of every node and link of the network.
         */
        void clearContingencies() {
            if (mustHandOverToMainThread()) {
                Orchestrator::get().scheduleEvent(Orchestrator::get().getCurrentTime(),
                    makeCallback<&InformationFlowModel::clearContingencies>(this));
                return;
            }
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            const size_t cleared = network_graph_->clearContingencies();
            spdlog::info("Contingency patterns cleared on {} elements of the information flow model", cleared);
        }

        nlohmann::json getLinkConfig(const std::string& source, std::string destination) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->getLinkConfig(source, destination);
        }

        std::vector<std::string> listNodes() {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->listNodes();
        }

        std::vector<std::string> listDestinations(const std::string& source) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->listDestinations(source);
        }

        nlohmann::json getNodeConfig(const std::string& node_name) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->getNodeConfig(node_name);
        }

        /**
         * Throws std::invalid_argument, with what to write instead, when messages injected at the node 'node' have no
         * path to the node 'destination' (NetworkGraph::injectionPath): for the check of a scenario file.
         */
        void checkInjection(const std::string& node, const std::string& destination) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            network_graph_->injectionPath(node, destination);
        }

        /** NetworkGraph::checkInjectedTotal. */
        void checkInjectedTotal(const std::vector<std::string>& nodes, const nlohmann::json& list) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            network_graph_->checkInjectedTotal(nodes, list);
        }

        /**
         * The messages per second (MessageInjection::unitsOf) of the contingencies of the model that inject messages
         * and whose window ends after 'after', on the nodes not named in 'except' (NetworkGraph::injectedUnitsAfter):
         * for the check of a scenario file.
         */
        int64_t injectedUnitsAfter(double after, const std::vector<std::string>& except) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->injectedUnitsAfter(after, except);
        }

        /** The commands checked while it lives are those of the time 't' for the bound (NetworkGraph::BoundCheckTime). */
        NetworkGraph::BoundCheckTime boundCheckedAt(double t) { return NetworkGraph::BoundCheckTime(*network_graph_, t); }

        nlohmann::json getNodeState(const std::string& node_name) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->getNodeState(node_name);
        }

        nlohmann::json getLinkState(const std::string& source, const std::string& destination) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->getLinkState(source, destination);
        }

        /**
         * 'observer' is called for each marked message delivered, at the end of its path, under the lock of the model
         * (NetworkGraph::setMarkedDeliveryObserver). It is not part of a dump.
         */
        void setMarkedDeliveryObserver(std::function<void(const InformationReceived&, uint8_t)> observer) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            network_graph_->setMarkedDeliveryObserver(std::move(observer));
        }

        /** The reply of get_integrity_record (IntegrityRecord::reply), from an empty record before the first marked message. */
        nlohmann::json getIntegrityRecord(const std::vector<std::string>& sources, std::optional<int64_t> from, std::optional<int64_t> to, size_t max_pairs) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            const double now = Orchestrator::get().getCurrentTime();
            if (const IntegrityRecord* record = network_graph_->integrityRecord()) return record->reply(now, sources, from, to, max_pairs);
            return IntegrityRecord{}.reply(now, sources, from, to, max_pairs);
        }

        nlohmann::json getPathConfig(const std::string& source, const std::string& destination) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            return network_graph_->getPathConfig(source, destination);
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(network_graph_);
        }

    private:
        /**
         * True when a change made from the calling thread must be applied by the simulation thread, so that it acts
         * at a defined simulation time. A paused simulation processes no new event: the change is then applied at
         * once by the caller, under the mutex.
         */
        static bool mustHandOverToMainThread() {
            return !Orchestrator::get().isMainThread() && !Orchestrator::get().isPaused();
        }

        void initSubscriptions();
        void loadPlugins();

        std::unique_ptr<NetworkGraph> network_graph_;
        std::recursive_mutex& mutex_ = CommunicationElement::stateMutex();  // Also taken by the simulation thread
        std::unordered_set<std::string> cycosim_nodes_;
        ClickHouseLogger& logger_;
};
CHECK_SERIALIZABLE(InformationFlowModel);

#endif // INFORMATION_FLOW_MODEL_H
