/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef NETWORK_GRAPH_H
#define NETWORK_GRAPH_H

#include "CommunicationElements.h"
#include "CommunicationLinks.h"
#include "CommunicationNodes.h"
#include "IntegrityRecord.h"
#include "MessageMark.h"

#include <graaflib/graph.h>
#include <graaflib/types.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <cassert>
#include <functional>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>


struct PairHash {
    std::size_t operator()(const std::pair<std::size_t, std::size_t>& p) const noexcept {
        std::size_t h1 = std::hash<std::size_t>{}(p.first);
        std::size_t h2 = std::hash<std::size_t>{}(p.second);
        return h1 ^ (h2 << 1); // Or use any other good mixing function
    }

    template <class T1, class T2>
    std::size_t operator()(const std::pair<T1, T2>& p) const noexcept {
        auto h1 = std::hash<T1>{}(p.first);
        auto h2 = std::hash<T2>{}(p.second);
        h1 ^= h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2);  // Hash function from boost
        return h1;
    }

    template<class Archive>
    void serialize(Archive& ar) {
        ar();
    }
};
CHECK_SERIALIZABLE(PairHash);

class NetworkGraph {
    public:
        /**
         * 'seed': simulation seed from which every element derives its random streams (stable hash of the element name).
         */
        NetworkGraph(std::filesystem::path cyber_config_path, const std::string& scada_location, std::optional<nlohmann::json> cycosim_config, uint64_t seed = 0);

        NetworkGraph() = default;  // Default constructor needed for deserialization
        NetworkGraph(const NetworkGraph&) = delete;  // Its elements point to it (CommunicationElement::setGraph)
        NetworkGraph& operator=(const NetworkGraph&) = delete;

        /** Where propagate() starts on the path of a message. */
        enum class From { kStart, kAfterNode, kAfterLink };

        /**
         * The elements of the path of a message, in the order of the information flow model: each node, then the link
         * to the next one, the destination last; true as soon as one of them loses or holds the message. From the start
         * for a new message (InformationFlowModel::propagateInformation), or after the element of a message that it
         * held (carryOn()): the node path[hop] (kAfterNode), or the link from path[hop] to path[hop + 1] (kAfterLink).
         * One body for both, so that a change of the propagation is made once; for a new message the code is that of
         * the propagation alone. With kInjected (a message injected at a node, MessageInjection.h, inject()), each
         * element applies its functions through appliesInjected(): only the elements it reaches see it, and only the
         * delay functions it enters. The other instantiations have none of it.
         */
        template <From kFrom, bool kInjected = false, class T>
        [[gnu::always_inline]] inline bool propagate(T& info, size_t hop = 0) const {
            return propagate<kFrom, kInjected>(this, info, hop);
        }

        /**
         * propagate() with the graph read through 'graph' (a pointer) at each element, as InformationFlowModel reads its
         * own: the code of a new message is then the one it always had.
         */
        template <From kFrom, bool kInjected = false, class Graph, class T>
        [[gnu::always_inline]] static inline bool propagate(const Graph& graph, T& info, size_t hop = 0) {
            graaf::vertex_id_t sender;
            graaf::vertex_id_t receiver;
            bool dropped = false;

            if constexpr (kFrom == From::kStart) {
                // A path of at least one element (the caller checks it)
                // Case: routing with a single element
                if (info.path.size() == 1) {
                    receiver = info.path.front();
                    dropped = applyAt<kInjected>(graph, graph->getNode(receiver), info);
                    return dropped;
                }
            }

            // Case: routing with multiple elements
            auto it = info.path.begin();
            [[maybe_unused]] bool skip_node = false;
            if constexpr (kFrom != From::kStart) {
                it += static_cast<std::ptrdiff_t>(hop);
                if constexpr (kFrom == From::kAfterLink) it++;  // on from the node the link goes to
                if (it + 1 >= info.path.end()) {
                    // The destination is next (after a link), or is the element itself (after a node)
                    if constexpr (kFrom == From::kAfterLink) {
                        return applyAt<kInjected>(graph, graph->getNode(*it), info);
                    }
                    return false;
                }
                skip_node = kFrom == From::kAfterNode;  // the node that held it is behind it
            }
            sender = *it;
            it++;
            do {
                receiver = *it;

                if (sender == receiver) {
                    it++;
                    continue;
                }

                if constexpr (kFrom == From::kAfterNode) {
                    if (!skip_node) {
                        dropped = applyAt<kInjected>(graph, graph->getNode(sender), info);
                        if (dropped)
                            return true;
                    }
                    skip_node = false;
                } else {
                    dropped = applyAt<kInjected>(graph, graph->getNode(sender), info);
                    if (dropped)
                        return true;
                }

                dropped = applyAt<kInjected>(graph, graph->getLink(sender, receiver), info);
                if (dropped)
                    return true;

                sender = *it;
                it++;
            } while (it != info.path.end());

            dropped = applyAt<kInjected>(graph, graph->getNode(receiver), info);
            return dropped;
        }

        /**
         * One element of propagate(): its functions applied to the message, as element.apply(info) for a message of
         * the model; for an injected message, through appliesInjected().
         */
        template <bool kInjected, class Graph, class Element, class T>
        [[gnu::always_inline]] static inline bool applyAt(const Graph& graph, Element& element, T& info) {
            if constexpr (kInjected) return graph->appliesInjected(element, info);
            else {
                (void) graph;
                return element.apply(info);
            }
        }

        /**
         * A message that an element held goes on from it: the rest of its path (propagate()), then its delivery at its
         * time_received, unless an element loses or holds it. 'hop' is where the element is (positionIn()), 'link'
         * whether it is a link; a hop off the path loses the message, with an error.
         */
        void carryOn(MeasurementReceived& info, size_t hop, bool link);
        void carryOn(ControlReceived& info, size_t hop, bool link);

        /**
         * The end of the path of the message in progress (MessageMark.h): delivered at its destination, or lost or held
         * on the way ('lost'). A marked message that is delivered goes to the integrity record. A message without a
         * mark costs the test of its mark. Called under the lock that applies the path, inside the scope of the path
         * (message_mark::PathScope), which gives back the mark that was in progress before it.
         */
        [[gnu::always_inline]] inline void pathEnded(const InformationReceived& info, bool lost) {
            if (message_mark::current()) [[unlikely]] endMarkedPath(info, lost);
        }

        /** A marked message lost at the element from 'from' to 'to' (a node: from == to, 'link' false). */
        void recordLost(const InformationReceived& info, uint8_t mark, graaf::vertex_id_t from, graaf::vertex_id_t to, bool link);

        /**
         * The path of the messages injected at the node 'node' (MessageInjection.h) to the node named 'destination'.
         * Throws std::invalid_argument, with what to write instead, when there is none: an unknown destination, the
         * node itself, no route, or a route through a node that forwards its messages to a co-simulated network.
         */
        std::vector<graaf::vertex_id_t> injectionPath(graaf::vertex_id_t node, const std::string& destination);
        std::vector<graaf::vertex_id_t> injectionPath(const std::string& node, const std::string& destination) {
            const auto it = node_name_to_id_.find(node);
            if (it == node_name_to_id_.end()) throw std::invalid_argument(node + " not in network graph");
            return injectionPath(it->second, destination);
        }

        /**
         * Sends a message of the contingency 'sender' (MessageInjection::take) at 'now' on 'path', with the mark of the
         * contingency (and message_mark::kFiller for a filler message), as the message in progress
         * (message_mark::PathScope): the elements of the path from its first node (propagate() with kInjected), the end
         * of the path (pathEnded()), and its delivery at its time_received unless an element loses or holds it or it is
         * a filler message. What became of it is told to 'sender' (found by its identity on the node) when its path
         * ends; a held message carries the identity of 'sender'. The fields of 'message' are moved; 'path' is lent to a filler message and given back.
         */
        void inject(ifm::MessageInjection& sender, ifm::MessageInjection::Message& message, std::vector<graaf::vertex_id_t>& path, double now);

        /**
         * A message injected at a node, held by an element, goes on from it (carryOn()) on the walk of injected messages:
         * its identity is that of its contingency, 'injection' (HeldMessage::injection).
         */
        void carryOnInjected(MeasurementReceived& info, size_t hop, bool link, uint64_t injection);
        void carryOnInjected(ControlReceived& info, size_t hop, bool link, uint64_t injection);

        /** A message injected at a node, held by an element, that the element loses when it would let it go. */
        void injectedHeldLost(const HeldMessage& message);

        /**
         * A message injected at a node, held by an element, that the element loses when it lets it go (its corruption
         * functions): the end of its path, as the message in progress, for the contingency of identity 'injection'.
         */
        void injectedHeldEnded(const InformationReceived& info, uint64_t injection);

        /** The contingency whose message is in progress: its identity, for a message that an element holds. */
        uint64_t injectionInProgress() const { return injecting_.identity; }

        /**
         * The messages per second of the contingencies of the model that inject messages and that their end has not
         * removed yet, in force or to come; without those of 'except' (a node whose contingencies a command clears) if
         * it is given. In the units of MessageInjection::unitsOf(), an exact sum. Kept up to date as the nodes change
         * (injectedUnitsChanged), without a walk over the nodes at each command.
         */
        int64_t injectedUnits(const CommunicationElement* except = nullptr) const {
            return injected_units_ - (except ? except->injectedUnitsKept() : 0);
        }

        /** A node whose contingencies inject 'delta' more (CommunicationElement::injectionsChanged). */
        void injectedUnitsChanged(int64_t delta) { injected_units_ += delta; }

        /**
         * The same, by a walk over the nodes, for the contingencies whose window ends after 'after' only
         * (CommunicationElement::injectedUnits): without those of 'except', or of the nodes named in 'except'.
         */
        int64_t injectedUnitsAfter(double after, const CommunicationElement* except) const;
        int64_t injectedUnitsAfter(double after, const std::vector<std::string>& except) const;

        /**
         * The time the bound of the forged messages is checked at for a command checked in 'mode' at 'now': for a check
         * when the command is received, the time of the command (BoundCheckTime), else 'now'.
         */
        double boundTime(Mode mode, double now) const {
            return mode == Mode::Validate && bound_check_time_ > now ? bound_check_time_ : now;
        }

        /**
         * While it lives, the commands that its thread checks (Mode::Validate) are those of the time 't' for the bound
         * (boundTime()). The time is that of the thread: commands are checked on the thread that receives them, and
         * two of them can be checked at once.
         */
        class BoundCheckTime {
            public:
                explicit BoundCheckTime(double t) : before_(bound_check_time_) { bound_check_time_ = t; }
                BoundCheckTime(BoundCheckTime&& other) noexcept : before_(other.before_), set_(std::exchange(other.set_, false)) {}
                ~BoundCheckTime() {
                    if (set_) bound_check_time_ = before_;
                }
                BoundCheckTime(const BoundCheckTime&) = delete;
                BoundCheckTime& operator=(const BoundCheckTime&) = delete;
                BoundCheckTime& operator=(BoundCheckTime&&) = delete;

            private:
                double before_;
                bool set_ = true;
        };

        /**
         * A command that gives the corruption list 'list' to several nodes (each one checked on its own already): refused
         * if the forged messages of the model would go beyond MessageInjection::kMaxTotalRate with those of every node.
         */
        void checkInjectedTotal(const std::vector<std::string>& nodes, const nlohmann::json& list) const;

        /**
         * A delay function that an injected message enters sees the messages one by one until this time after the
         * arrival of the message at its element at least (DelayFunction::simulateUntil); the next one renews it.
         */
        static constexpr double kInjectedSimulatedFor = 1.0;

        /**
         * An injected message reaches 'element' (propagate() with kInjected), at info.time_received: the element
         * applies its functions to it (apply()), its delay functions told first (injectedMessageArrives()); the one
         * the message did not enter (lost by the drop function before it, or the other one of a link and its backup)
         * is left as it was (injectedMessageApplied()). Returns what apply() returns.
         */
        template <class T>
        [[gnu::noinline, gnu::cold]] bool appliesInjected(CommunicationElement& element, T& info) const;

        /**
         * Called with each marked message that is delivered, and its mark, after the record (for tests and tools that
         * follow messages one by one; not dumped). Empty: nothing is called.
         */
        void setMarkedDeliveryObserver(std::function<void(const InformationReceived&, uint8_t)> observer) { marked_delivery_observer_ = std::move(observer); }

        /** The integrity record (IntegrityRecord.h); null until a marked message is recorded. */
        const IntegrityRecord* integrityRecord() const { return integrity_record_.get(); }

        CommunicationNode& getNode(graaf::vertex_id_t id) const { return *graph_fast_node_accesser_[id]; }
        size_t nodeCount() const { return graph_fast_node_accesser_.size(); }
        std::shared_ptr<CommunicationNode> getNodePtr(graaf::vertex_id_t id) { return graph_fast_node_accesser_[id]; }

        CommunicationLink& getLink(graaf::vertex_id_t source, graaf::vertex_id_t destination) const {
            auto it = graph_fast_link_accesser_.find({source, destination});
            assert(it != graph_fast_link_accesser_.end());  // Only checks in debug mode
            return *it->second;
        }
        std::shared_ptr<CommunicationLink> getLinkPtr(graaf::vertex_id_t source, graaf::vertex_id_t destination) {
            auto it = graph_fast_link_accesser_.find({source, destination});
            assert(it != graph_fast_link_accesser_.end());  // Only checks in debug mode
            return it->second;
        }

        void addMonitoredPaths(const std::string& scada_location);

        /** Logs, once, the links with a backup path in one direction only. */
        void reportOneWayBackups() const;

        /**
         * Get the list of vertices (by vertex_id) from the CommunicationNode with name 'source' to the one with name 'destination'
         */
        std::vector<graaf::vertex_id_t> getPath(std::string source, std::string destination);

        /**
         * Set the characteristics of the node with name "node_name". The characteristics are read from the "characteristics" json.
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void addCharacteristicsToNode(std::string node_name, const nlohmann::json::basic_json::value_type& characteristics, Mode mode=Mode::Execute);

        /**
         * Set the characteristics of the link from "source" to "destination". The characteristics are read from the "characteristics" json.
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void addCharacteristicsToLink(std::string source, std::string destination, const nlohmann::json::basic_json::value_type& characteristics, Mode mode=Mode::Execute);

        /**
         * End the contingency patterns of every node and link. Returns the number of elements that carried one.
         */
        size_t clearContingencies();

        CommunicationLink& getLinkOrThrow(std::string source, std::string destination) const {
            if (!node_name_to_id_.contains(source))
                throw std::invalid_argument(source + " does not exist");
            if (!node_name_to_id_.contains(destination))
                throw std::invalid_argument(destination + " does not exist");

            auto source_id = node_name_to_id_.at(source);
            auto destination_id = node_name_to_id_.at(destination);
            auto it = graph_fast_link_accesser_.find({source_id, destination_id});
            if (it == graph_fast_link_accesser_.end())
                throw std::invalid_argument("No link from " + source + " to " + destination + " exists");
            return *it->second;
        }

        nlohmann::json getLinkConfig(const std::string& source, const std::string& destination) {
            return getLinkOrThrow(source, destination).getElementConfig();
        }

        /**
         * Return all nodes in alphabetical order
         */
        std::vector<std::string> listNodes() const {
            std::vector<std::string> names;
            names.reserve(node_name_to_id_.size());
            for (auto& [name, id] : node_name_to_id_) names.push_back(name);
            std::sort(names.begin(), names.end());
            return names;
        }

        /**
         * Return all nodes that can be reached in one hop from 'source'
         */
        std::vector<std::string> listDestinations(const std::string& source) const {
            if (!node_name_to_id_.contains(source)) return {};
            std::vector<std::string> names;
            for (auto neighbour : graph_.get_neighbors(node_name_to_id_.at(source))) {
                names.push_back(getNode(neighbour).getName());
            }
            std::sort(names.begin(), names.end());
            return names;
        }

        nlohmann::json getNodeConfig(const std::string& node_name) {
            if (!node_name_to_id_.contains(node_name))
                throw std::invalid_argument(node_name + " does not exist");
            return getNode(node_name_to_id_[node_name]).getElementConfig();
        }

        nlohmann::json getPathConfig(const std::string& source, const std::string& destination);

        nlohmann::json getNodeState(const std::string& node_name) {
            if (!node_name_to_id_.contains(node_name))
                throw std::invalid_argument(node_name + " does not exist");
            return getNode(node_name_to_id_[node_name]).getElementState();
        }

        nlohmann::json getLinkState(const std::string& source, const std::string& destination) {
            return getLinkOrThrow(source, destination).getElementState();
        }

        /** Re-arm the availability callbacks of every element (after deserialisation). */
        void rescheduleAvailabilityProcesses() {
            for (auto& node : graph_fast_node_accesser_) node->rescheduleAvailabilityProcess();
            for (auto& [key, link] : graph_fast_link_accesser_) link->rescheduleAvailabilityProcess();
        }

        // Serialization
        template<class Archive>
        void save(Archive& ar) const {
            ar(graph_.get_vertices(), graph_.get_edges(), graph_fast_node_accesser_, graph_fast_link_accesser_, node_name_to_id_, link_names_, monitored_paths_, computed_routes_, seed_);
            // The integrity record last, and only when there is one: the dump of a model without marked messages is
            // the one written before the record existed
            if (integrity_record_ && !integrity_record_->empty()) ar(kIntegrityRecordTag, *integrity_record_);
        }

        template <class Archive>
        void load(Archive& ar) {
            std::unordered_map<graaf::vertex_id_t, std::shared_ptr<CommunicationNode>> vertices;
            std::unordered_map<graaf::edge_id_t, std::shared_ptr<CommunicationLink>, graaf::edge_id_hash> edges;
            ar(vertices, edges, graph_fast_node_accesser_, graph_fast_link_accesser_, node_name_to_id_, link_names_, monitored_paths_, computed_routes_, seed_);
            loadIntegrityRecord(ar);

            // Rebuild graph manually as it cannot be automatically serialized
            for (graaf::vertex_id_t i = 0; i < graph_fast_node_accesser_.size(); i++) {
                graaf::vertex_id_t node_id = graph_.add_vertex(graph_fast_node_accesser_[i]);
                if (node_id != i) {
                    spdlog::critical("{} != {}", node_id, i);
                    throw std::runtime_error("Expected graaf node_id to be incremented one by one for each element");
                }
            }
            for (auto& [key, edge] : edges) {
                graph_.add_edge(key.first, key.second, edge);
            }
            for (graaf::vertex_id_t i = 0; i < graph_fast_node_accesser_.size(); i++) graph_fast_node_accesser_[i]->setGraph(this, i, i, false);
            for (auto& [key, link] : graph_fast_link_accesser_) link->setGraph(this, key.first, key.second, true);
            // Orchestrator callbacks are not part of the dump
            rescheduleAvailabilityProcesses();
        }

    private:
        static constexpr uint64_t kIntegrityRecordTag = 0x7265636f72640001;  // what follows is the integrity record

        /** The integrity record at the end of a dump, if it has one: a dump that ends before it has none. */
        template <class Archive>
        void loadIntegrityRecord(Archive& ar) {
            integrity_record_.reset();
            uint64_t tag = 0;
            try {
                ar(tag);
            } catch (const ser20::Exception&) {
                return;  // the end of the dump
            }
            if (tag != kIntegrityRecordTag) throw std::runtime_error("unexpected data after the network graph in the dump");
            integrity_record_ = std::make_unique<IntegrityRecord>();
            ar(*integrity_record_);
        }

        [[gnu::cold, gnu::noinline]] void endMarkedPath(const InformationReceived& info, bool lost);
        std::function<void(const InformationReceived&, uint8_t)> marked_delivery_observer_;

        /** What became of an injected message whose path ends: told to the contingency that sent it, on its first node. */
        [[gnu::cold, gnu::noinline]] void injectedPathEnded(const InformationReceived& info, uint8_t mark, bool lost);

        template <class T>
        void injectAs(T& info, uint8_t mark, double now);
        template <class T>
        void carryOnInjectedFrom(T& info, size_t hop, bool link, uint64_t injection);

        // injectedUnits(): the sum of the rates the nodes keep (not dumped; a graph read from a dump is a new one, and
        // its nodes give their rates again)
        int64_t injected_units_ = 0;
        // boundTime() for the commands that this thread checks when they are received (BoundCheckTime)
        static inline thread_local double bound_check_time_ = -std::numeric_limits<double>::infinity();
        // While the cyber configuration file is read: a contingency beyond the bound refuses the file
        bool loading_ = false;
        // The injected message in progress: the identity of its contingency (MessageInjection::identity), which its
        // outcome is credited to, and the instant it is sent or released at
        struct Injecting {
            uint64_t identity = 0;
            double now = 0.0;
        };
        Injecting injecting_;

        void addCommunicationNodeToGraph(std::string name, std::string type);
        void addCommunicationLinkToGraph(std::string source, std::string destination, std::string channel_type);
        template <class T>
        void carryOnFrom(T& info, size_t hop, bool link);
        std::optional<std::vector<graaf::vertex_id_t>> breadthFirstSearchWithCache(graaf::vertex_id_t source, graaf::vertex_id_t destination);

        /**
         * Given a path A->B->C->D, cache the subpaths with keys (source, destination) = (A,D), (B,D), (C,D)
         */
        void cacheSubpathsToDestination(const std::vector<graaf::vertex_id_t>& path);

        template <typename V, typename E>
        static void checkRouteUniqueness(const graaf::undirected_graph<V, E>& graph, graaf::vertex_id_t root, const graaf::vertex_id_t* root_root, std::unordered_set<graaf::vertex_id_t>& seen_vertices, std::unordered_set<graaf::vertex_id_t>& duplicate_vertices);

        graaf::directed_graph<std::shared_ptr<CommunicationNode>, std::shared_ptr<CommunicationLink>> graph_;
        std::vector<std::shared_ptr<CommunicationNode>> graph_fast_node_accesser_;
        std::unordered_map<std::pair<graaf::vertex_id_t, graaf::vertex_id_t>, std::shared_ptr<CommunicationLink>, PairHash> graph_fast_link_accesser_;
        std::unordered_map<std::string, graaf::vertex_id_t> node_name_to_id_;
        std::unordered_set<std::string> link_names_;
        std::vector<std::shared_ptr<MonitoredPath>> monitored_paths_;
        std::unordered_map<std::pair<graaf::vertex_id_t, graaf::vertex_id_t>, std::vector<graaf::vertex_id_t>, PairHash> computed_routes_;
        std::unordered_set<std::string> cycosim_nodes_;
        uint64_t seed_ = 0;
        std::unique_ptr<IntegrityRecord> integrity_record_;  // made at the first marked message recorded
};

#endif // NETWORK_GRAPH_H
