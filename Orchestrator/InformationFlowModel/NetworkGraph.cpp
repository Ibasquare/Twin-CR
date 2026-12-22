/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "NetworkGraph.h"
#include "BackupPath.h"
#include "CommunicationNodes.h"
#include "FunctionRegistry.h"
#include "CycosimNode.h"
#include "Orchestrator.h"
#include "RTU.h"

#include <graaflib/algorithm/shortest_path/bfs_shortest_path.h>
#include "graaflib/types.h"
#include <mimalloc.h>
#include <optional>
#include <regex>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cassert>
#include <memory>
#include <stdexcept>
#include <unordered_set>
#include <fstream>
#include <vector>


NetworkGraph::NetworkGraph(std::filesystem::path cyber_config_path, const std::string& scada_location, std::optional<nlohmann::json> cycosim_config, uint64_t seed):
seed_(seed) {
    spdlog::info("Information flow model: random streams derived from seed {}", seed_);
    auto config = nlohmann::json::parse(std::ifstream(cyber_config_path));

    if (!config.contains("links"))
        throw std::runtime_error("Cyber configs does not contains 'links'");

    auto links = config["links"];

    graaf::undirected_graph<std::string, std::string> undirected_graph;  // Temporary graph used to identify non-unique routes
    std::unordered_map<std::string, graaf::vertex_id_t> undirected_graph_node_name_to_id;

    if (cycosim_config.has_value()) {
        cycosim_nodes_ = cycosim_config.value()["cycosim_nodes"];
    }

    // Parse elements from links (including nodes)
    for (auto link: links) {
        try {
            std::string source = link["from"];
            std::string source_type = link["fromtype"];
            std::string destination = link["to"];
            std::string destination_type = link["totype"];

            addCommunicationNodeToGraph(source, source_type);
            addCommunicationNodeToGraph(destination, destination_type);

            std::string channel_type = source_type + "2" + destination_type;
            addCommunicationLinkToGraph(source, destination, channel_type);
            // Assume bidirectionnal links
            channel_type = destination_type + "2" + source_type;
            addCommunicationLinkToGraph(destination, source, channel_type);

            // Also construct undirected graph
            if (!undirected_graph_node_name_to_id.contains(source)) {
                const auto node_graph_id = undirected_graph.add_vertex(source);
                undirected_graph_node_name_to_id[source] = node_graph_id;
            }
            if (!undirected_graph_node_name_to_id.contains(destination)) {
                const auto node_graph_id = undirected_graph.add_vertex(destination);
                undirected_graph_node_name_to_id[destination] = node_graph_id;
            }
            undirected_graph.add_edge(undirected_graph_node_name_to_id[destination], undirected_graph_node_name_to_id[source], source + "2" + destination);

        } catch (const nlohmann::detail::type_error& e) {
            throw std::invalid_argument("Invalid link: " + std::string(e.what()) + " in:\n" + link.dump());
        }
    }

    // Check for uniqueness of routes to and from all nodes by traversing the graph
    std::unordered_set<graaf::vertex_id_t> seen_vertices = {};
    std::unordered_set<graaf::vertex_id_t> duplicate_vertices = {};
    bool err = false;
    auto start_node = undirected_graph.get_vertices().begin();
    if (start_node == undirected_graph.get_vertices().end())
        throw std::invalid_argument("Graph is empty");
    checkRouteUniqueness(undirected_graph, start_node->first, nullptr, seen_vertices, duplicate_vertices);
    for (auto vertex : duplicate_vertices) {
        spdlog::critical("Multiple paths from {} to {}", undirected_graph.get_vertex(vertex), start_node->second);
        err = true;
    }
    if (err)
        throw std::runtime_error("Invalid graph");

    // Parse nodes individual characteristics. A contingency beyond the bound of the forged messages refuses the file
    loading_ = true;
    std::unordered_set<std::string> nodes_with_specific_characteristics;
    if (config.contains("nodes_characteristics")) {
        for (auto node_charactistics : config["nodes_characteristics"]) {
            std::string node_name = node_charactistics["node"];
            if (!node_name_to_id_.contains(node_name)) {
                spdlog::warn("Setting characteristics for node {} that does not exist", node_name);
                continue;
            }
            nodes_with_specific_characteristics.insert(node_name);
            addCharacteristicsToNode(node_name, node_charactistics);
        }
    }

    // Parse nodes generic characteristics (for nodes without individual specifications)
    if (config.contains("nodes_characteristics_by_node_type")) {
        for (auto node_characteristics : config["nodes_characteristics_by_node_type"]) {
            std::string node_type = node_characteristics["type"];
            for (const auto& [key, node] : graph_.get_vertices()) {
                if (node->getType() == node_type && !nodes_with_specific_characteristics.contains(node->getName())) {
                    addCharacteristicsToNode(node->getName(), node_characteristics);
                }
            }
        }
    }

    loading_ = false;

    // Parse links individual characteristics
    std::unordered_set<std::string> links_with_specific_characteristics;
    if (config.contains("links_characteristics")) {
        for (auto link_charactistics : config["links_characteristics"]) {
            std::string source = link_charactistics["from"];
            std::string destination = link_charactistics["to"];
            if (!link_names_.contains(source + "2" + destination)) {
                spdlog::warn("Setting characteristics for link from {} to {} that does not exist", source, destination);
                continue;
            }
            links_with_specific_characteristics.insert(source + "2" + destination);
            addCharacteristicsToLink(source, destination, link_charactistics);
        }
    }

    // Parse links generic characteristics (for links without individual specifications)
    if (config.contains("links_characteristics_by_link_type")) {
        for (auto link_characteristics : config["links_characteristics_by_link_type"]) {
            std::string channel_type;
            try {
                std::string source_type = link_characteristics["fromtype"];
                std::string destination_type = link_characteristics["totype"];
                channel_type = source_type + "2" + destination_type;
            } catch (const nlohmann::detail::type_error& e) {
                throw std::invalid_argument("Invalid link characteristics: " + std::string(e.what()) + " in:\n" + link_characteristics.dump());
            }

            for (const auto& [key, link] : graph_.get_edges()) {
                if (link->getChannelType() == channel_type && !links_with_specific_characteristics.contains(link->getSource() + "2" + link->getDestination())) {
                    addCharacteristicsToLink(link->getSource(), link->getDestination(), link_characteristics);
                }
            }
        }
    }

    // Check which IFL node should publish intermediary values
    const auto& configToml = Orchestrator::get().getConfig();
    const auto& publishing_nodes_node = configToml["master"]["publishing_ifl_nodes"];
    if (publishing_nodes_node) {
        const auto* publishing_nodes = publishing_nodes_node.as_array();
        if (!publishing_nodes) {
            throw std::invalid_argument("publishing_ifl_nodes must be an array of strings (handles regexes)");
        }

        for (const auto& node : *publishing_nodes) {
            const auto* pattern = node.as_string();
            if (!pattern) {
                throw std::invalid_argument("publishing_ifl_nodes must be an array of strings (handles regexes)");
            }
            std::regex reg;
            try {
                reg = std::regex(pattern->get());
            } catch (const std::regex_error& e) {
                throw std::invalid_argument(fmt::format("Invalid regex pattern in publishing_ifl_nodes: '{}', {}", pattern->get(), e.what()));
            }

            bool match = false;
            for (const auto& [_, node] : graph_.get_vertices()) {
                const std::string& node_name = node->getName();
                spdlog::trace("Tried to match {} to pattern {}: {}", node_name, pattern->get(), std::regex_match(node_name, reg));
                if (std::regex_match(node_name, reg)) {
                    spdlog::debug("IFL node {} matched to publishing_ifl_nodes pattern {}", node_name, pattern->get());
                    node->setPublishIntermediaryInfo(true);
                    match = true;
                }
            }
            if (!match) {
                spdlog::warn("No match found for regex pattern {} in publishing_ifl_nodes", pattern->get());
            }
        }
    }

    reportOneWayBackups();

    // Workaround json not releasing memory (https://github.com/nlohmann/json/issues/1924)
    config.clear();
    mi_collect(true);

    addMonitoredPaths(scada_location);
}

namespace graaf::algorithm {

template <typename E, graph_type T, typename WEIGHT_T>
std::optional<graph_path<WEIGHT_T>> bfs_shortest_path_to_type(
    const graph<std::shared_ptr<CommunicationNode>, E, T>& graph, vertex_id_t start_vertex,
    const std::vector<std::string>& target_types) {
  std::unordered_map<vertex_id_t, detail::path_vertex<WEIGHT_T>> vertex_info{
      {start_vertex, {start_vertex, 0, start_vertex}}};

  const auto callback{[&vertex_info](const edge_id_t& edge) {
    const auto [source, target]{edge};

    if (!vertex_info.contains(target)) {
      vertex_info[target] = {target, vertex_info[source].dist_from_start + 1,
                             source};
    }
  }};

  std::optional<vertex_id_t> end_vertex;
  // We keep searching until we have reached a vertex whose type is in target_types
  const auto search_termination_strategy{
      [&end_vertex, &target_types, &graph](const vertex_id_t vertex_id) {
        if (std::find(target_types.begin(), target_types.end(), graph.get_vertex(vertex_id)->getType()) != target_types.end()) {
            end_vertex = vertex_id;
            return true;
        }
        return false;
      }};

  breadth_first_traverse(graph, start_vertex, callback,
                         search_termination_strategy);

  if (!end_vertex.has_value()) {
    return std::nullopt;
  }

  return reconstruct_path(start_vertex, *end_vertex, vertex_info);
}

}  // namespace graaf::algorithm

void NetworkGraph::addMonitoredPaths(const std::string& scada_location) {
    for (auto& [node_id, node] : graph_.get_vertices()) {
        if (node->getType() == "RTU") {
            // Link to RTU is being monitored by the closest ARP (or SCADA if no ARP between the RTU and SCADA)
            auto route = graaf::algorithm::bfs_shortest_path_to_type<std::shared_ptr<CommunicationLink>, graaf::graph_type::DIRECTED, int>(graph_, node_id, {"ARP", "SCADA"});
            if (route.has_value()) {
                auto arp_id = (*route).vertices.back();
                monitored_paths_.emplace_back(MonitoredPath::create(
                    graph_.get_vertex(arp_id)->getName(),  // Closest ARP or SCADA
                    node->getName(),  // RTU
                    *this));
            } else {
                spdlog::warn("RTU {} is not connected to an ARP nor to a SCADA", node->getName());
            }

        } else if (node->getType() == "ARP") {
            // SCADA monitors its connections with all ARPs
            monitored_paths_.emplace_back(MonitoredPath::create(scada_location, node->getName(), *this));
        }
    }
}

std::optional<std::vector<graaf::vertex_id_t>> NetworkGraph::breadthFirstSearchWithCache(graaf::vertex_id_t source, graaf::vertex_id_t destination) {
    if (computed_routes_.contains({source, destination})) {
        return computed_routes_.at({source, destination});
    }

    std::unordered_map<graaf::vertex_id_t, graaf::algorithm::detail::path_vertex<int>> vertex_info{
        {source, {source, 0, source}}};

    const auto callback{[&vertex_info](const graaf::edge_id_t& edge) {
        const auto [src, target]{edge};
        if (!vertex_info.contains(target)) {
            vertex_info[target] = {target, vertex_info[src].dist_from_start + 1, src};
        }
    }};

    // Search until we reach destination or a node for which we already have a cached path to destination (using path uniqueness)
    graaf::vertex_id_t arrival_node = destination;
    const auto search_termination_strategy{
        [&](const graaf::vertex_id_t vertex_id) {
            if (vertex_id == destination) { arrival_node = destination; return true; }
            if (vertex_id != source && computed_routes_.contains({vertex_id, destination})) {
                arrival_node = vertex_id;
                return true;
            }
            return false;
        }};

    graaf::algorithm::breadth_first_traverse(graph_, source, callback, search_termination_strategy);

    // Path from source to arrival_node
    auto prefix_path = graaf::algorithm::detail::reconstruct_path(source, arrival_node, vertex_info);
    if (!prefix_path.has_value()) {
        return std::nullopt;
    }

    // Final path is prefix_path (source to arrival) + cached path from arrival to destination
    std::vector<graaf::vertex_id_t> path(prefix_path.value().vertices.begin(), prefix_path.value().vertices.end());
    if (arrival_node != destination) {
        const auto& suffix = computed_routes_.at({arrival_node, destination});
        path.insert(path.end(), suffix.begin() + 1, suffix.end());  // + 1 to avoid including twice arrival_node
    }

    cacheSubpathsToDestination(path);
    return path;
}

void NetworkGraph::cacheSubpathsToDestination(const std::vector<graaf::vertex_id_t>& path) {
    const size_t n = path.size();
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = i + 1; j < n; ++j) {
            auto subpath = std::make_pair(path[i], path[j]);
            if (!computed_routes_.contains(subpath)) {
                computed_routes_.emplace(subpath, std::vector<graaf::vertex_id_t>(path.begin() + i, path.begin() + j + 1));
            }
        }
    }
}

std::vector<graaf::vertex_id_t> NetworkGraph::getPath(std::string source, std::string destination) {
    graaf::vertex_id_t source_id;
    graaf::vertex_id_t destination_id;
    if (!node_name_to_id_.contains(source))
        throw std::invalid_argument(source + " not in network graph");
    source_id = node_name_to_id_.at(source);

    if (!node_name_to_id_.contains(destination))
        throw std::invalid_argument(destination + " not in network graph");
    destination_id = node_name_to_id_.at(destination);

    auto route = breadthFirstSearchWithCache(source_id, destination_id);
    if (route.has_value()) {
        return route.value();
    } else {
        throw std::invalid_argument("No route found between " + source + " and " + destination);
    }
}

void NetworkGraph::addCommunicationNodeToGraph(std::string node_name, std::string node_type) {
    // Node names end up in fixed-size char[128] fields of the Broker's ring buffer (RingBuffer.h, as 'destination'/'location').
    // Reject them here, at config load, instead of during the simulation
    constexpr size_t MAX_RING_BUFFER_FIELD_LENGTH = 128;
    if (node_name.size() >= MAX_RING_BUFFER_FIELD_LENGTH) {
        throw std::invalid_argument(
            "IFL node name '" + node_name + "' is " + std::to_string(node_name.size()) +
            " characters long, exceeding the " + std::to_string(MAX_RING_BUFFER_FIELD_LENGTH - 1) + "-character limit"
        );
    }

    if (node_name_to_id_.contains(node_name)) {
        // Node already parsed, only do sanity check
        if (node_type != graph_.get_vertex(node_name_to_id_.at(node_name))->getType()) {
            throw std::runtime_error("Node " + node_name + " already exists with a different type");
        }
        return;
    }

    // Node not already parsed, add it to graph
    auto node = std::make_shared<CommunicationNode>(node_name, node_type);
    const auto node_graph_id = graph_.add_vertex(node);

    if (cycosim_nodes_.contains(node_name)) {
        node = std::make_shared<CycosimNode>(node_name, node_type);
        graph_.get_vertex(node_graph_id) = node;
    } else if (node_type == "RTU" || node_type == "ARP") {
        node = std::make_shared<RTU>(node_name, node_type, node_graph_id);
        graph_.get_vertex(node_graph_id) = node;
    }

    if (graph_fast_node_accesser_.size() != node_graph_id) {
        throw std::runtime_error("Expected graaf node_id to be incremented one by one for each element");
    }
    node->setSeed(seed_, node_name);
    node->setGraph(this, node_graph_id, node_graph_id, false);
    graph_fast_node_accesser_.push_back(node);
    node_name_to_id_[node_name] = node_graph_id;
}

void NetworkGraph::addCommunicationLinkToGraph(std::string source, std::string destination, std::string channel_type) {
    std::string link_name = source + "2" + destination;

    if (link_names_.contains(link_name))
        throw std::runtime_error("Link " + source + "-" + destination + " already exists");
    link_names_.insert(link_name);

    auto link = std::make_shared<CommunicationLink>(source, destination, channel_type);
    link->setSeed(seed_, link_name);
    link->setGraph(this, node_name_to_id_[source], node_name_to_id_[destination], true);
    graph_.add_edge(node_name_to_id_[source], node_name_to_id_[destination], link);
    graph_fast_link_accesser_.insert({{node_name_to_id_[source], node_name_to_id_[destination]}, link});
}

void NetworkGraph::addCharacteristicsToNode(std::string node_name, const nlohmann::json::basic_json::value_type &characteristics, Mode mode) {
    if (!node_name_to_id_.contains(node_name))
        throw std::invalid_argument(node_name + " does not exist");
    try {
        auto& node = getNode(node_name_to_id_[node_name]);

        // The corruption list first: a drop function can make the element available again, and the states that are
        // sent again at that moment cross the element as the command leaves it
        if (characteristics.contains("corruption_functions")) {
            node.setCorruptionFunctions(characteristics["corruption_functions"], mode);
        }
        // The backup before the primary's functions: a failure given in the same command is then an outage it sees
        if (characteristics.contains("backup")) {
            node.setBackup(characteristics["backup"], mode);
        }
        if (characteristics.contains("delay_function")) {
            node.setDelayFunction(characteristics["delay_function"], mode);
        }
        if (characteristics.contains("drop_function")) {
            node.setDropFunction(characteristics["drop_function"], mode);
        }
    } catch (const nlohmann::detail::type_error& e) {
        throw std::invalid_argument("Invalid node characteristics: " + std::string(e.what()) + " in:\n" + characteristics.dump());
    } catch (const ifm::MessageInjection::BeyondTheBound& e) {
        // Checked when the command was received; at its time, other contingencies can have taken the room: nobody is
        // there to answer to, and the node is left as it is (the corruption list goes first, nothing has changed)
        if (mode != Mode::Execute || loading_) throw;
        spdlog::error("The command for node '{}' is not applied: {}", node_name, e.what());
    }
}

void NetworkGraph::checkInjectedTotal(const std::vector<std::string>& nodes, const nlohmann::json& list) const {
    if (nodes.size() < 2 || !list.is_array()) return;  // one node: its own check has counted it
    // The messages per second that the list gives each node, after its last "clear"
    const double now = Orchestrator::get().getCurrentTime();
    int64_t list_units = 0;
    bool clears = false;
    for (const auto& config : list) {
        if (config.empty() || !ifm::isPattern(config)) continue;
        if (config.value("pattern", std::string()) == "clear") {
            clears = true;
            list_units = 0;
            continue;
        }
        ifm::FunctionContext context{0, now};
        context.validate_only = true;
        const auto function = ifm::CorruptionFunctionRegistry::get().create(config, context);
        if (const auto* injection = dynamic_cast<const ifm::MessageInjection*>(function.get())) list_units += injection->rateUnits();
    }
    if (list_units == 0) return;
    std::vector<std::string> cleared;
    int64_t total = injected_units_;
    if (clears) {  // the contingencies of the nodes of the command end, once each
        cleared = nodes;
        std::sort(cleared.begin(), cleared.end());
        cleared.erase(std::unique(cleared.begin(), cleared.end()), cleared.end());
        for (const auto& name : cleared)
            if (const auto it = node_name_to_id_.find(name); it != node_name_to_id_.end()) total -= getNode(it->second).injectedUnitsKept();
    }
    list_units *= static_cast<int64_t>(nodes.size());
    // Beyond the bound, without the contingencies whose window is over at the time of the command
    if (total + list_units > ifm::MessageInjection::kMaxTotalUnits) total = injectedUnitsAfter(boundTime(Mode::Validate, now), cleared);
    total += list_units;
    if (total > ifm::MessageInjection::kMaxTotalUnits) throw ifm::MessageInjection::BeyondTheBound(ifm::MessageInjection::totalRefusal(total));
}

void NetworkGraph::reportOneWayBackups() const {
    // A backup belongs to one direction of a link: a link with one in a single direction is accepted, and said once
    std::vector<std::string> one_way;
    for (const auto& [ends, link] : graph_fast_link_accesser_) {
        if (!link->hasBackup()) continue;
        auto reverse = graph_fast_link_accesser_.find({ends.second, ends.first});
        if (reverse == graph_fast_link_accesser_.end() || !reverse->second->hasBackup()) one_way.push_back(link->getSource() + " to " + link->getDestination());
    }
    if (one_way.empty()) return;
    std::sort(one_way.begin(), one_way.end());
    std::string list;
    for (size_t i = 0; i < one_way.size() && i < 10; i++) list += (i ? ", " : "") + one_way[i];
    if (one_way.size() > 10) list += ", ...";
    spdlog::warn("Information flow model: {} link(s) have a backup path in one direction only (none in the other direction): {}", one_way.size(), list);
}

void NetworkGraph::carryOn(MeasurementReceived& info, size_t hop, bool link) {
    carryOnFrom(info, hop, link);
}

void NetworkGraph::carryOn(ControlReceived& info, size_t hop, bool link) {
    carryOnFrom(info, hop, link);
}

template <class T>
void NetworkGraph::carryOnFrom(T& info, size_t hop, bool link) {
    if (hop + (link ? 1 : 0) >= info.path.size()) {
        spdlog::error("A message held by an element that is not on its path is lost: {}", std::string(info));
        return;
    }
    const bool lost = link ? propagate<From::kAfterLink>(info, hop) : propagate<From::kAfterNode>(info, hop);
    pathEnded(info, lost);
    if (lost) return;
    const double time = info.time_received;
    Orchestrator::get().emitLater(std::move(info), time);
}

void NetworkGraph::endMarkedPath(const InformationReceived& info, bool lost) {
    const uint8_t mark = message_mark::current();
    message_mark::current() = 0;
    if (mark & message_mark::kForged) {
        injectedPathEnded(info, mark, lost);
        if (mark & message_mark::kFiller) return;  // never recorded
    }
    if (lost) return;  // a loss at an element is recorded there (CommunicationElement::lostHere); a held message keeps its mark
    if (!integrity_record_) integrity_record_ = std::make_unique<IntegrityRecord>();
    integrity_record_->delivered(info, mark);
    if (marked_delivery_observer_) marked_delivery_observer_(info, mark);
}

void NetworkGraph::recordLost(const InformationReceived& info, uint8_t mark, graaf::vertex_id_t from, graaf::vertex_id_t to, bool link) {
    if (mark & message_mark::kFiller) return;  // a filler message is never recorded
    if (!integrity_record_) integrity_record_ = std::make_unique<IntegrityRecord>();
    const std::string element = link ? getNode(from).getName() + " -> " + getNode(to).getName() : getNode(from).getName();
    integrity_record_->lost(info, mark, element);
}

// --- Messages injected at a node ------------------------------------------------------------------------------------

std::vector<graaf::vertex_id_t> NetworkGraph::injectionPath(graaf::vertex_id_t node, const std::string& destination) {
    const std::string& name = getNode(node).getName();
    const auto to = node_name_to_id_.find(destination);
    if (to == node_name_to_id_.end()) throw std::invalid_argument("the destination '" + destination + "' of the messages injected at " + name + " is not a node of the network");
    if (to->second == node) throw std::invalid_argument("the destination of the messages injected at " + name + " is the node itself: give another node");
    const auto route = breadthFirstSearchWithCache(node, to->second);
    if (!route) throw std::invalid_argument("no route from " + name + " to " + destination + " for the messages injected at " + name);
    for (const graaf::vertex_id_t v : *route) {
        if (dynamic_cast<const CycosimNode*>(&getNode(v)))
            throw std::invalid_argument("the route from " + name + " to " + destination + " crosses " + getNode(v).getName() +
                                        ", a node that forwards its messages to the co-simulated network: messages injected in the model cannot cross it");
    }
    return *route;
}

template <class T>
bool NetworkGraph::appliesInjected(CommunicationElement& element, T& info) const {
    const CommunicationElement::InjectedArrival told = element.injectedMessageArrives(info.time_received + kInjectedSimulatedFor, injecting_.now);
    const bool lost = element.apply(info);
    element.injectedMessageApplied(told);
    return lost;
}

template bool NetworkGraph::appliesInjected(CommunicationElement&, MeasurementReceived&) const;
template bool NetworkGraph::appliesInjected(CommunicationElement&, ControlReceived&) const;

template <class T>
void NetworkGraph::injectAs(T& info, uint8_t mark, double now) {
    const message_mark::PathScope scope(mark);
    const bool lost = propagate<From::kStart, true>(info);
    pathEnded(info, lost);
    if (lost || (mark & message_mark::kFiller)) return;
    Orchestrator::get().emitLater(std::move(info), now > info.time_received ? now : info.time_received);
}

void NetworkGraph::inject(ifm::MessageInjection& sender, ifm::MessageInjection::Message& message, std::vector<graaf::vertex_id_t>& path, double now) {
    const Injecting outer = injecting_;
    injecting_ = {sender.identity(), now};
    uint8_t mark = sender.mark();
    if (message.filler) mark |= message_mark::kFiller;
    static const std::string none;
    // A filler message is never delivered: it borrows the path and gives it back; a message that is delivered takes a copy
    const auto fill = [&](InformationReceived& info) {
        info.id = std::move(message.id);
        info.destination = sender.destination();
        if (message.filler) info.path = std::move(path);
        else info.path = path;
        info.topic = std::move(message.topic);
        info.tase2_data = std::move(message.tase2_data);
    };
    if (message.control) {
        ControlReceived info(ControlSent(none, message.value, now, none, {}, none, std::nullopt), now);
        fill(info);
        injectAs(info, mark, now);
        if (message.filler) path = std::move(info.path);
    } else {
        MeasurementReceived info(MeasurementSent(none, message.value, now, none, {}, none, std::nullopt), now);
        fill(info);
        injectAs(info, mark, now);
        if (message.filler) path = std::move(info.path);
    }
    injecting_ = outer;
}

template <class T>
void NetworkGraph::carryOnInjectedFrom(T& info, size_t hop, bool link, uint64_t injection) {
    if (hop + (link ? 1 : 0) >= info.path.size()) {
        spdlog::error("A message held by an element that is not on its path is lost: {}", std::string(info));
        return;
    }
    const Injecting outer = injecting_;
    injecting_ = {injection, Orchestrator::get().getCurrentTime()};
    const bool lost = link ? propagate<From::kAfterLink, true>(info, hop) : propagate<From::kAfterNode, true>(info, hop);
    const bool filler = message_mark::current() & message_mark::kFiller;  // never delivered
    pathEnded(info, lost);
    injecting_ = outer;
    if (lost || filler) return;
    const double time = info.time_received;
    Orchestrator::get().emitLater(std::move(info), time);
}

void NetworkGraph::carryOnInjected(MeasurementReceived& info, size_t hop, bool link, uint64_t injection) {
    carryOnInjectedFrom(info, hop, link, injection);
}

void NetworkGraph::carryOnInjected(ControlReceived& info, size_t hop, bool link, uint64_t injection) {
    carryOnInjectedFrom(info, hop, link, injection);
}

void NetworkGraph::injectedPathEnded(const InformationReceived& info, uint8_t mark, bool lost) {
    if (lost && (mark & message_mark::kHeld)) return;  // an element holds it: its path goes on later
    if (info.path.empty()) return;
    using Outcome = ifm::MessageInjection::Outcome;
    const Outcome outcome = !lost ? Outcome::kReached
                            : ((mark & message_mark::kLost) && !(mark & message_mark::kLostInReset)) ? Outcome::kRejected
                                                                                                       : Outcome::kLost;
    getNode(info.path.front()).injectedMessageEnded(injecting_.identity, outcome);
}

void NetworkGraph::injectedHeldEnded(const InformationReceived& info, uint64_t injection) {
    const Injecting outer = injecting_;
    injecting_ = {injection, Orchestrator::get().getCurrentTime()};
    pathEnded(info, true);
    injecting_ = outer;
}

void NetworkGraph::injectedHeldLost(const HeldMessage& message) {
    if (message.path.empty()) return;
    getNode(message.path.front()).injectedMessageEnded(message.injection, ifm::MessageInjection::Outcome::kLost);
}

int64_t NetworkGraph::injectedUnitsAfter(double after, const CommunicationElement* except) const {
    int64_t units = 0;
    for (const auto& node : graph_fast_node_accesser_)
        if (node.get() != except) units += node->injectedUnits(after);
    return units;
}

int64_t NetworkGraph::injectedUnitsAfter(double after, const std::vector<std::string>& except) const {
    int64_t units = 0;
    for (const auto& node : graph_fast_node_accesser_)
        if (std::find(except.begin(), except.end(), node->getName()) == except.end()) units += node->injectedUnits(after);
    return units;
}

size_t NetworkGraph::clearContingencies() {
    std::vector<CommunicationElement*> elements;
    for (auto& [_, node] : graph_.get_vertices()) elements.push_back(node.get());
    for (auto& [_, link] : graph_.get_edges()) elements.push_back(link.get());
    // Two passes. The end of a failure makes its element available again, and the states that are sent again at that
    // moment cross other elements: every contingency laid over corruption functions is ended before any failure is
    std::vector<char> changed(elements.size());
    for (size_t i = 0; i < elements.size(); i++) changed[i] = elements[i]->endCorruptionContingencies();
    size_t cleared = 0;
    for (size_t i = 0; i < elements.size(); i++) {
        if (elements[i]->clearContingencies() || changed[i]) cleared++;
    }
    return cleared;
}

void NetworkGraph::addCharacteristicsToLink(std::string source, std::string destination, const nlohmann::json::basic_json::value_type &characteristics, Mode mode) {
    try {
        auto& link = getLinkOrThrow(source, destination);

        // The corruption list first: a drop function can make the element available again, and the states that are
        // sent again at that moment cross the element as the command leaves it
        if (characteristics.contains("corruption_functions")) {
            link.setCorruptionFunctions(characteristics["corruption_functions"], mode);
        }
        // The backup before the primary's functions: a failure given in the same command is then an outage it sees
        if (characteristics.contains("backup")) {
            link.setBackup(characteristics["backup"], mode);
        }
        if (characteristics.contains("delay_function")) {
            link.setDelayFunction(characteristics["delay_function"], mode);
        }
        if (characteristics.contains("drop_function")) {
            link.setDropFunction(characteristics["drop_function"], mode);
        }
    } catch (const nlohmann::detail::type_error& e) {
        throw std::invalid_argument("Invalid link characteristics: " + std::string(e.what()) + " in:\n" + characteristics.dump());
    }
}

template <typename V, typename E>
void NetworkGraph::checkRouteUniqueness(const graaf::undirected_graph<V, E>& graph, graaf::vertex_id_t root, const graaf::vertex_id_t* root_root,
    std::unordered_set<graaf::vertex_id_t>& seen_vertices,
    std::unordered_set<graaf::vertex_id_t>& duplicate_vertices) {

    for (const auto& neighbor_vertex : graph.get_neighbors(root)) {
        if (root_root != nullptr && neighbor_vertex == *root_root) {
            // Avoid coming back to previous node
        } else if (seen_vertices.contains(neighbor_vertex)) {
            duplicate_vertices.insert(neighbor_vertex);
        } else {
            seen_vertices.insert(neighbor_vertex);
            checkRouteUniqueness(graph, neighbor_vertex, &root, seen_vertices, duplicate_vertices);
        }
    }
}

nlohmann::json NetworkGraph::getPathConfig(const std::string& source, const std::string& destination) {
    if (source == destination)
        throw std::invalid_argument("Path destination must be different from source");

    auto path = getPath(source, destination);
    nlohmann::json path_config;

    size_t i = 0;
    for (; i < path.size(); i++) {
        path_config["node_names"].push_back(getNode(path[i]).getName());
        path_config["node_configs"].push_back(getNode(path[i]).getElementConfig());
        if (i < path.size() - 1)
            path_config["link_configs"].push_back(getLink(path[i], path[i+1]).getElementConfig());
    }
    return path_config;
}
