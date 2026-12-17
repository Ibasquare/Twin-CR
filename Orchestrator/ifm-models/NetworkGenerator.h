/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_NETWORK_GENERATOR_H
#define IFM_NETWORK_GENERATOR_H

#include "NetworkProfiles.h"
#include "QueueSteadyState.h"
#include "Seeding.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * Generator of queueing networks for the information flow model.
 *
 * Input: a cyber configuration that only describes the graph ("links", with the types of the nodes) and a "generator"
 * object. Output: the same configuration with a delay function (a queue) and a drop function for every link and node
 * that was given a profile, ready for the orchestrator, and a report (offered load, utilisation, mean delays).
 *
 *   "generator": {
 *     "seed": 20261204,
 *     "link_profiles": [{"fromtype": "RTU", "totype": "ARP", "profile": "wan_iec104"},
 *                       {"from": "ARP_1", "to": "SCADA", "profile": "wan_iccp"}],
 *     "node_profiles": [{"type": "ARP", "profile": "rtu_gateway"}, {"node": "SCADA", "profile": "scada_front_end"}],
 *     "default_link_profile": "wan_iec104",                     // optional, for links without a hint
 *     "default_node_profile": "router",                         // optional
 *     "profiles": {"my_radio": {"extends": "radio_narrowband", "delay_function": {"propagation_delay": 0.02}}},
 *     "traffic": {"sink": "SCADA", "messages_per_second": {"RTU": 83}, "max_utilisation": 0.7, "coupling_step": 1.0,
 *                 "steady_state": false}
 *   }
 *
 * A link may also carry its own hint: {"from": "S1", "fromtype": "RTU", "to": "A1", "totype": "ARP",
 * "link_type": "satellite_vsat"}. "profile" is accepted as a backward-compatible alias.
 *
 * A link rule or a link hint may also give the link a backup path: "backup_type" (a link profile) and
 * "backup_switchover" (seconds). The hint of a link that names a "backup_type" gives its backup; otherwise the rule
 * that gives its profile does. The backup is drawn from its profile like the link (draws of its own), sized for the
 * traffic of the link as the link is, and written on both directions as {"backup": {"switchover", "delay_function",
 * "drop_function"}}; the report gives, for each loaded direction, the utilisation and the mean time of the backup when
 * it carries that traffic. A backup hint on a link that has no profile is refused. A link with a direction given in
 * "links_characteristics" has a generated backup only if every direction given by hand has a "backup" of its own.
 *
 * A profile (NetworkProfiles.h) is a pair of ordinary function descriptions in which any value may be replaced by a
 * draw: {"draw": "uniform", "min": a, "max": b}, {"draw": "log_uniform", "min": a, "max": b} or
 * {"draw": "choice", "values": [...]}. Each draw is a pure function of (seed, element, parameter): the same seed gives
 * the same network on any platform, and adding or removing an element does not change the others. Both directions of
 * a link start with the same draw; traffic-aware capacity adjustment changes only the direction that carries the
 * declared load.
 *
 * With "traffic", the generator computes the load offered to every element by the sources (the graph is a tree, so
 * the route of each source to the sink is unique), raises the capacity of the elements that would exceed
 * 'max_utilisation', and reports for each element the utilisation and the mean time in the element of an open
 * queueing network with Poisson sources (M/G/1 or M/M/c per element; exact product form, Jackson's theorem, when the
 * services are exponential). The IFM emits one batch per source at each coupling step rather than a Poisson stream:
 * with "coupling_step" the generator also raises the buffers ('max_backlog_seconds', 'max_queue_messages',
 * 'max_queue_bytes') that could not hold the messages of one step arriving at once, and the report gives the time for
 * an element to serve the batches of one step, which bounds the delay added by the bursts. Every change is listed in
 * the report under "adjusted_for_load", with the value that was drawn.
 *
 * "message_size_bytes" in "traffic" (default 64, the default of a queue) is the size of a message on the links whose
 * profile gives none; it is written in the queue of such a link when it carries declared traffic.
 *
 * With "steady_state": true in "traffic" (and a "coupling_step"), every loaded generated queue is written with
 * 'coupling_step', and with its load as 'offered_messages_per_second' when the queue has a closed-form wait for it:
 * such an element draws its delays from the steady state of the report and is simulated, with arrivals spread over the
 * step, only while a flood or a reduced capacity acts on it (QueueDelayFunction.h). The other loaded generated queues
 * are simulated with spread arrivals. The report counts both ("steady_state_elements", "simulated_elements" in the
 * summary) and lists under "left_as_given" the loaded elements described in the input, which are not touched.
 */
namespace ifm {

namespace generator {

/** Uniform number in [0, 1) for (seed, element, parameter); independent of every other draw. */
inline double uniform01(uint64_t seed, const std::string& element, const std::string& parameter) {
    const uint64_t x = splitmix64(deriveSeed(seed, element) ^ fnv1a64(parameter));
    return static_cast<double>(x >> 11) * 0x1.0p-53;
}

inline double roundSignificant(double x, int digits) {
    if (x == 0 || !std::isfinite(x)) return x;
    // Through the decimal writing, so that the value is the closest double to the rounded number (54000000, not 53999999.99999999)
    char text[40];
    std::snprintf(text, sizeof(text), "%.*e", digits - 1, x);
    return std::strtod(text, nullptr);
}

inline double roundUpSignificant(double x, int digits) {
    if (x <= 0 || !std::isfinite(x)) return x;
    const double scale = std::pow(10.0, digits - 1 - static_cast<int>(std::floor(std::log10(x))));
    return std::ceil(x * scale * (1 - 1e-12)) / scale;
}

/** Replace every {"draw": ...} found in 'node' by its value. 'path' names the parameter. */
inline nlohmann::json resolveDraws(const nlohmann::json& node, uint64_t seed, const std::string& element, const std::string& path) {
    if (node.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (size_t i = 0; i < node.size(); i++) out.push_back(resolveDraws(node[i], seed, element, path + "/" + std::to_string(i)));
        return out;
    }
    if (!node.is_object()) return node;
    if (!node.contains("draw")) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [key, value] : node.items()) out[key] = resolveDraws(value, seed, element, path + "/" + key);
        return out;
    }
    const std::string kind = node.at("draw").get<std::string>();
    const double u = uniform01(seed, element, path);
    if (kind == "choice") {
        const auto& values = node.at("values");
        if (!values.is_array() || values.empty()) throw std::invalid_argument("Draw at " + path + ": 'values' must be a non-empty list");
        return values[std::min(values.size() - 1, static_cast<size_t>(u * static_cast<double>(values.size())))];
    }
    const double lo = node.at("min").get<double>(), hi = node.at("max").get<double>();
    if (!(lo <= hi)) throw std::invalid_argument("Draw at " + path + ": 'min' must not exceed 'max'");
    double x;
    if (kind == "uniform") {
        x = lo + (hi - lo) * u;
    } else if (kind == "log_uniform") {
        if (!(lo > 0)) throw std::invalid_argument("Draw at " + path + ": 'log_uniform' needs a positive 'min'");
        x = lo * std::pow(hi / lo, u);
    } else {
        throw std::invalid_argument("Draw at " + path + ": unknown draw '" + kind + "' (uniform, log_uniform, choice)");
    }
    if (node.value("integer", false)) return static_cast<int64_t>(std::llround(x));
    return std::clamp(roundSignificant(x, 3), std::min(lo, roundSignificant(lo, 3)), std::max(hi, roundSignificant(hi, 3)));
}

/** Built-in profiles, with the profiles of the configuration added or laid over them ("extends" names the base). */
inline nlohmann::json resolveProfiles(const nlohmann::json& generator_config) {
    nlohmann::json all = builtinProfiles();
    if (!generator_config.contains("profiles")) return all;
    const auto& custom = generator_config.at("profiles");
    if (!custom.is_object()) throw std::invalid_argument("Generator: 'profiles' must be an object");
    std::set<std::string> resolving, resolved_names;
    std::function<nlohmann::json(const std::string&)> resolve = [&](const std::string& name) -> nlohmann::json {
        if (resolved_names.contains(name)) return all.at(name);
        if (!custom.contains(name)) {
            if (all.contains(name)) return all.at(name);
            throw std::invalid_argument("Unknown profile '" + name + "'");
        }
        if (!resolving.insert(name).second) throw std::invalid_argument("Profile inheritance cycle at '" + name + "'");
        const auto& definition = custom.at(name);
        if (!definition.is_object()) throw std::invalid_argument("Profile '" + name + "' must be an object");
        nlohmann::json profile = nlohmann::json::object();
        if (definition.contains("extends")) {
            const std::string base = definition.at("extends").get<std::string>();
            try {
                profile = resolve(base);
            } catch (const std::invalid_argument&) {
                if (!custom.contains(base) && !all.contains(base))
                    throw std::invalid_argument("Profile '" + name + "' extends the unknown profile '" + base + "'");
                throw;
            }
        }
        nlohmann::json patch = definition;
        patch.erase("extends");
        profile.merge_patch(patch);
        all[name] = profile;
        resolving.erase(name);
        resolved_names.insert(name);
        return all.at(name);
    };
    for (const auto& [name, definition] : custom.items()) {
        (void) definition;
        resolve(name);
    }
    return all;
}

struct Service {
    bool known = false;
    double mean = 0.0;   // seconds per message
    double scv = 1.0;    // squared coefficient of variation of the service time
    double servers = 1.0;
    double propagation = 0.0;
    bool by_rate = false;
};

/** Mean service of a "queue" description for the report: constants only (a value that varies in time is not analysed). */
inline Service serviceOf(const nlohmann::json& delay_function, double default_size) {
    Service s;
    if (!delay_function.is_object() || delay_function.value("type", std::string()) != "queue") return s;
    s.servers = delay_function.value("servers", 1);
    if (delay_function.contains("propagation_delay") && delay_function.at("propagation_delay").is_number())
        s.propagation = delay_function.at("propagation_delay").get<double>();
    if (delay_function.contains("link_rate_bps") && delay_function.at("link_rate_bps").is_number()) {
        s.mean = delay_function.value("message_size_bytes", default_size) * 8.0 / delay_function.at("link_rate_bps").get<double>();
        s.scv = 0.0;
        s.by_rate = true;
        s.known = true;
    } else if (delay_function.contains("service_time") && delay_function.at("service_time").is_object()) {
        const auto& d = delay_function.at("service_time");
        const std::string type = d.value("type", std::string());
        if (type == "fixed" && d.contains("value") && d.at("value").is_number()) {
            s.mean = d.at("value").get<double>();
            s.scv = 0.0;
            s.known = true;
        } else if (d.contains("mean") && d.at("mean").is_number()) {
            if (d.contains("shift") && !d.at("shift").is_number()) return s;  // a shift that varies in time
            s.mean = d.at("mean").get<double>() + (d.contains("shift") && d.at("shift").is_number() ? d.at("shift").get<double>() : 0.0);
            if (type == "exponential") {
                const double m = d.at("mean").get<double>();
                s.scv = s.mean > 0 ? (m * m) / (s.mean * s.mean) : 1.0;
            } else if (d.contains("stddev") && d.at("stddev").is_number() && s.mean > 0) {
                const double sd = d.at("stddev").get<double>();
                s.scv = (sd * sd) / (s.mean * s.mean);
            }
            s.known = true;
        }
    }
    return s;
}

/** Mean time in an element (waiting + service) offered 'rate' messages per second; infinity when it cannot keep up. */
inline double meanSojourn(const Service& s, double rate) {
    const double rho = rate * s.mean / s.servers;
    if (rho >= 1) return std::numeric_limits<double>::infinity();
    if (s.servers <= 1) return s.mean + rate * s.mean * s.mean * (1.0 + s.scv) / (2.0 * (1.0 - rho));  // Pollaczek-Khinchine
    // M/M/c (Erlang C), scaled by (1 + scv) / 2 for other service laws (Allen-Cunneen approximation)
    const int c = static_cast<int>(s.servers);
    const double a = rate * s.mean;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < c; k++) {
        term *= a / k;
        sum += term;
    }
    term *= a / c;
    const double wait_probability = term / (1.0 - rho) / (sum + term / (1.0 - rho));
    return s.mean + wait_probability * s.mean / (c * (1.0 - rho)) * (1.0 + s.scv) / 2.0;
}

inline std::string linkKey(const std::string& a, const std::string& b) {
    return a < b ? "link:" + a + "|" + b : "link:" + b + "|" + a;
}

}  // namespace generator

struct GeneratedNetwork {
    nlohmann::json config;  // cyber configuration for the orchestrator
    nlohmann::json report;  // what was generated and, with "traffic", the analysis
};

/**
 * Generate the queueing network of a cyber configuration that contains a "generator" object (see the top of this
 * file). 'seed' replaces the seed of the configuration when given.
 */
inline GeneratedNetwork generateNetwork(const nlohmann::json& input, std::optional<uint64_t> seed = std::nullopt) {
    using nlohmann::json;
    if (!input.is_object() || !input.contains("links") || !input.at("links").is_array())
        throw std::invalid_argument("The cyber configuration must contain 'links'");
    if (!input.contains("generator") || !input.at("generator").is_object())
        throw std::invalid_argument("The cyber configuration must contain a 'generator' object");
    const json& gen = input.at("generator");
    for (const auto& [key, value] : gen.items()) {
        (void) value;
        static const std::set<std::string> known = {"seed", "link_profiles", "node_profiles", "default_link_profile", "default_node_profile", "profiles", "traffic"};
        if (!known.contains(key)) throw std::invalid_argument("Generator: unknown key '" + key + "'");
    }
    if (!seed.has_value()) {
        if (!gen.contains("seed")) throw std::invalid_argument("Generator: give a 'seed'");
        seed = gen.at("seed").get<uint64_t>();
    }
    const json profiles = generator::resolveProfiles(gen);
    auto profileNamed = [&profiles](const std::string& name) -> const json& {
        if (!profiles.contains(name)) {
            std::string names;
            for (const auto& [n, p] : profiles.items()) { (void) p; names += (names.empty() ? "" : ", ") + n; }
            throw std::invalid_argument("Generator: unknown profile '" + name + "' (" + names + ")");
        }
        return profiles.at(name);
    };

    // The graph
    struct Link { std::string from, from_type, to, to_type, hint; nlohmann::json backup; };
    std::vector<Link> links;
    std::map<std::string, std::string> node_types;
    std::vector<std::string> node_order;
    for (const auto& l : input.at("links")) {
        const std::string profile = l.value("profile", std::string());
        const std::string link_type = l.value("link_type", std::string());
        if (!profile.empty() && !link_type.empty() && profile != link_type)
            throw std::invalid_argument("Link '" + l.at("from").get<std::string>() + "' -> '" + l.at("to").get<std::string>() +
                                        "' has conflicting 'link_type' and 'profile' hints");
        Link link{l.at("from").get<std::string>(), l.at("fromtype").get<std::string>(), l.at("to").get<std::string>(), l.at("totype").get<std::string>(),
                  link_type.empty() ? profile : link_type, nullptr};
        if (l.contains("backup_type") || l.contains("backup_switchover")) link.backup = l;
        for (const auto& [name, type] : {std::pair{link.from, link.from_type}, std::pair{link.to, link.to_type}}) {
            auto [it, inserted] = node_types.emplace(name, type);
            if (inserted) node_order.push_back(name);
            else if (it->second != type) throw std::invalid_argument("Node '" + name + "' has two types: " + it->second + " and " + type);
        }
        links.push_back(std::move(link));
    }

    // Elements that the configuration already describes are left alone
    std::set<std::string> given_links, given_nodes, given_with_backup;
    for (const auto& c : input.value("links_characteristics", json::array())) {
        const std::string key = c.at("from").get<std::string>() + ">" + c.at("to").get<std::string>();
        given_links.insert(key);
        if (c.contains("backup") && !c.at("backup").is_null()) given_with_backup.insert(key);
    }
    for (const auto& c : input.value("nodes_characteristics", json::array())) given_nodes.insert(c.at("node").get<std::string>());

    // The rule of 'link_profiles' that applies to a link (by its names first, then by its node types), or null
    auto linkRule = [&](const Link& link) -> json {
        for (const auto& rule : gen.value("link_profiles", json::array())) {
            if (!rule.contains("from") && !rule.contains("to")) continue;
            const std::string a = rule.at("from").get<std::string>(), b = rule.at("to").get<std::string>();
            if ((a == link.from && b == link.to) || (a == link.to && b == link.from)) return rule;
        }
        for (const auto& rule : gen.value("link_profiles", json::array())) {
            if (rule.contains("from") || rule.contains("to")) continue;
            const std::string a = rule.at("fromtype").get<std::string>(), b = rule.at("totype").get<std::string>();
            if ((a == link.from_type && b == link.to_type) || (a == link.to_type && b == link.from_type)) return rule;
        }
        return nullptr;
    };
    auto linkProfile = [&](const Link& link) -> std::string {
        if (!link.hint.empty()) return link.hint;
        const json rule = linkRule(link);
        if (!rule.is_null()) return rule.at("profile").get<std::string>();
        return gen.value("default_link_profile", std::string());
    };
    // The backup of a link: its own hint if it names one, else the rule that gives its profile; null if none
    struct Backup { std::string profile; double switchover = 0.0; };
    auto linkBackup = [&](const Link& link) -> std::optional<Backup> {
        json source = link.backup;
        if (source.is_null() && link.hint.empty()) source = linkRule(link);
        if (source.is_null() || (!source.contains("backup_type") && !source.contains("backup_switchover"))) return std::nullopt;
        const std::string where = "Link '" + link.from + "' -> '" + link.to + "': ";
        if (!source.contains("backup_type") || !source.at("backup_type").is_string())
            throw std::invalid_argument(where + "'backup_switchover' needs a 'backup_type' (a link profile)");
        if (!source.contains("backup_switchover") || !source.at("backup_switchover").is_number() ||
            !std::isfinite(source.at("backup_switchover").get<double>()) || source.at("backup_switchover").get<double>() < 0)
            throw std::invalid_argument(where + "a 'backup_type' needs a 'backup_switchover', a finite number of seconds, 0 or more");
        return Backup{source.at("backup_type").get<std::string>(), source.at("backup_switchover").get<double>()};
    };
    auto nodeProfile = [&](const std::string& name) -> std::string {
        const json rules = gen.value("node_profiles", json::array());
        for (const auto& rule : rules)
            if (rule.contains("node") && rule.at("node").get<std::string>() == name) return rule.at("profile").get<std::string>();
        for (const auto& rule : rules)
            if (rule.contains("type") && rule.at("type").get<std::string>() == node_types.at(name)) return rule.at("profile").get<std::string>();
        return gen.value("default_node_profile", std::string());
    };
    auto instantiate = [&](const json& profile, const std::string& element) {
        json functions = json::object();
        for (const char* key : {"delay_function", "drop_function"})
            if (profile.contains(key) && !profile.at(key).is_null()) functions[key] = generator::resolveDraws(profile.at(key), *seed, element, key);
        return functions;
    };

    // One entry per direction of a link, one per node
    // A link may have a backup: its profile and functions, sized like the link's ('backup' is null otherwise)
    struct Element { bool is_link; std::string a, b, profile; json functions; double load = 0.0; bool generated = true;
                     std::string backup_profile; double switchover = 0.0; json backup = nullptr; };
    std::vector<Element> elements;
    std::map<std::string, size_t> element_index;   // "A>B" for a directed link, "@N" for a node
    for (const auto& link : links) {
        const std::string profile = linkProfile(link);
        const json functions = profile.empty() ? json::object() : instantiate(profileNamed(profile), generator::linkKey(link.from, link.to));
        if (profile.empty() && !link.backup.is_null())
            throw std::invalid_argument("Link '" + link.from + "' -> '" + link.to + "': a backup needs a profile for the link: give the link a 'link_type', "
                                        "a rule of 'link_profiles' or a 'default_link_profile'");
        std::optional<Backup> backup = linkBackup(link);
        // A direction given by hand without a backup: the other direction has none either (no one-way backup)
        for (const auto& key : {link.from + ">" + link.to, link.to + ">" + link.from})
            if (given_links.contains(key) && !given_with_backup.contains(key)) backup.reset();
        // Draws of its own, so that a backup changes nothing in the draws of the link
        const json backup_functions = backup ? instantiate(profileNamed(backup->profile), "backup:" + generator::linkKey(link.from, link.to)) : json(nullptr);
        for (const auto& [a, b] : {std::pair{link.from, link.to}, std::pair{link.to, link.from}}) {
            if (element_index.contains(a + ">" + b)) throw std::invalid_argument("Link between '" + a + "' and '" + b + "' is listed twice");
            element_index[a + ">" + b] = elements.size();
            elements.push_back(Element{true, a, b, profile, functions, 0.0, true, "", 0.0, nullptr});
            if (given_links.contains(a + ">" + b) || profile.empty()) elements.back().generated = false;
            if (backup && elements.back().generated) {
                elements.back().backup_profile = backup->profile;
                elements.back().switchover = backup->switchover;
                elements.back().backup = backup_functions;
            }
        }
    }
    for (const auto& name : node_order) {
        const std::string profile = nodeProfile(name);
        element_index["@" + name] = elements.size();
        elements.push_back(Element{false, name, "", profile, profile.empty() ? json::object() : instantiate(profileNamed(profile), "node:" + name), 0.0, true, "", 0.0, nullptr});
        if (given_nodes.contains(name) || profile.empty()) elements.back().generated = false;
    }
    // Characteristics given in the input are analysed too
    for (const auto& c : input.value("links_characteristics", json::array())) {
        auto it = element_index.find(c.at("from").get<std::string>() + ">" + c.at("to").get<std::string>());
        if (it != element_index.end()) elements[it->second].functions = c;
    }
    for (const auto& c : input.value("nodes_characteristics", json::array())) {
        auto it = element_index.find("@" + c.at("node").get<std::string>());
        if (it != element_index.end()) elements[it->second].functions = c;
    }

    json report = {{"seed", *seed}, {"elements", json::array()}};
    json adjustments = json::array();

    // Offered load: every source sends to the sink along the unique route of the tree
    std::map<std::string, std::vector<size_t>> routes;   // source -> elements crossed, in order
    double max_utilisation = 0.7, coupling_step = 0.0, default_size = 64.0;
    bool steady_state = false;
    size_t steady_elements = 0, simulated_elements = 0;
    json left_as_given = json::array();
    const bool with_traffic = gen.contains("traffic");
    if (with_traffic) {
        const json& traffic = gen.at("traffic");
        for (const auto& [key, value] : traffic.items()) {
            (void) value;
            static const std::set<std::string> known = {"sink", "sink_type", "messages_per_second", "messages_per_second_by_node", "max_utilisation", "coupling_step", "message_size_bytes", "steady_state"};
            if (!known.contains(key)) throw std::invalid_argument("Generator traffic: unknown key '" + key + "'");
        }
        max_utilisation = traffic.value("max_utilisation", 0.7);
        if (!(max_utilisation > 0) || max_utilisation >= 1) throw std::invalid_argument("Generator traffic: 'max_utilisation' must be in ]0, 1[");
        coupling_step = traffic.value("coupling_step", 0.0);
        default_size = traffic.value("message_size_bytes", 64.0);
        if (!(coupling_step >= 0)) throw std::invalid_argument("Generator traffic: 'coupling_step' must be non-negative");
        if (!(default_size > 0)) throw std::invalid_argument("Generator traffic: 'message_size_bytes' must be positive");
        steady_state = traffic.value("steady_state", false);
        if (steady_state && !(coupling_step > 0)) throw std::invalid_argument("Generator traffic: 'steady_state' needs 'coupling_step'");
        std::string sink = traffic.value("sink", std::string());
        if (sink.empty()) {
            const std::string sink_type = traffic.value("sink_type", std::string("SCADA"));
            for (const auto& name : node_order) {
                if (node_types.at(name) != sink_type) continue;
                if (!sink.empty()) throw std::invalid_argument("Generator traffic: several nodes of type " + sink_type + "; name the 'sink'");
                sink = name;
            }
        }
        if (!node_types.contains(sink)) throw std::invalid_argument("Generator traffic: no sink (give 'sink' or 'sink_type')");

        std::map<std::string, std::vector<std::string>> neighbours;
        for (const auto& link : links) {
            neighbours[link.from].push_back(link.to);
            neighbours[link.to].push_back(link.from);
        }
        std::map<std::string, std::string> towards_sink;   // next hop of each node
        std::queue<std::string> frontier;
        frontier.push(sink);
        towards_sink[sink] = "";
        while (!frontier.empty()) {
            const std::string node = frontier.front();
            frontier.pop();
            for (const auto& next : neighbours[node]) {
                if (next == towards_sink[node]) continue;
                if (towards_sink.contains(next)) throw std::invalid_argument("The graph has several routes to '" + next + "': the information flow model needs a tree");
                towards_sink[next] = node;
                frontier.push(next);
            }
        }
        const json by_type = traffic.value("messages_per_second", json::object());
        const json by_node = traffic.value("messages_per_second_by_node", json::object());
        std::set<std::string> known_types;
        for (const auto& [node, type] : node_types) {
            (void) node;
            known_types.insert(type);
        }
        for (const auto& [type, value] : by_type.items()) {
            if (!known_types.contains(type)) throw std::invalid_argument("Generator traffic: unknown node type '" + type + "'");
            if (!value.is_number() || value.get<double>() < 0)
                throw std::invalid_argument("Generator traffic: message rate for type '" + type + "' must be non-negative");
        }
        for (const auto& [node, value] : by_node.items()) {
            if (!node_types.contains(node)) throw std::invalid_argument("Generator traffic: unknown node '" + node + "'");
            if (!value.is_number() || value.get<double>() < 0)
                throw std::invalid_argument("Generator traffic: message rate for node '" + node + "' must be non-negative");
        }
        for (const auto& name : node_order) {
            double rate = by_node.contains(name) ? by_node.at(name).get<double>() : by_type.value(node_types.at(name), 0.0);
            if (!(rate > 0) || name == sink) continue;
            if (!towards_sink.contains(name))
                throw std::invalid_argument("Generator traffic: source '" + name + "' is disconnected from sink '" + sink + "'");
            std::vector<size_t>& route = routes[name];
            for (std::string node = name; ; node = towards_sink.at(node)) {
                route.push_back(element_index.at("@" + node));
                if (node == sink) break;
                route.push_back(element_index.at(node + ">" + towards_sink.at(node)));
            }
            for (size_t e : route) elements[e].load += rate;
        }
        if (routes.empty()) throw std::invalid_argument("Generator traffic: no source (give 'messages_per_second' by node type)");

        // Capacity of the generated elements that would be loaded above max_utilisation, then their buffers; the
        // backup of a link is sized for the same traffic, by the same rules
        auto size = [&](json& queue, double load, const std::string& name) {
            // The size the traffic declares is the one the analysis uses for a link that gives none: the queue is told,
            // or it would serve messages of its own default size and not carry the load it is sized for here
            if (traffic.contains("message_size_bytes") && queue.is_object() && queue.contains("link_rate_bps") && !queue.contains("message_size_bytes"))
                queue["message_size_bytes"] = default_size;
            generator::Service s = generator::serviceOf(queue, default_size);
            if (!s.known) return;
            json change = {{"element", name}, {"offered_messages_per_second", load}};
            const size_t unchanged = change.size();
            if (load * s.mean / s.servers > max_utilisation) {
                if (s.by_rate) {
                    const double bytes = queue.value("message_size_bytes", default_size);
                    const double rate = generator::roundUpSignificant(load * bytes * 8.0 / (s.servers * max_utilisation), 2);
                    change["link_rate_bps"] = {{"drawn", queue.at("link_rate_bps")}, {"used", rate}};
                    queue["link_rate_bps"] = rate;
                } else {
                    json& d = queue["service_time"];
                    const char* key = d.value("type", std::string()) == "fixed" ? "value" : "mean";
                    const double shift = d.contains("shift") && d.at("shift").is_number() ? d.at("shift").get<double>() : 0.0;
                    const double target = s.servers * max_utilisation / load;
                    if (target <= shift) throw std::invalid_argument("Generator: " + change.at("element").get<std::string>() + " cannot carry its load with the 'shift' of its service time");
                    const double scale = std::pow(10.0, 2 - static_cast<int>(std::floor(std::log10(target - shift))));
                    const double mean = std::floor((target - shift) * scale) / scale;   // rounded down: never above the target
                    change["service_time_" + std::string(key)] = {{"drawn", d.at(key)}, {"used", mean}};
                    d[key] = mean;
                }
                s = generator::serviceOf(queue, default_size);
            }
            if (coupling_step > 0) {
                // The IFM emits the messages of a coupling step at one instant: at worst the element receives them all
                // at once, so its buffer has to hold the work of one step (with four standard deviations of that work
                // when the service time is random, and one message more so that a batch that fills the buffer exactly
                // is not cut by rounding). A buffer drawn shorter would lose the end of every batch.
                const double messages = load * coupling_step;
                const double work = (messages + 1.0 + 4.0 * std::sqrt(messages * s.scv)) * s.mean / s.servers;
                auto raise = [&queue, &change](const char* key, const json& needed) {
                    if (!queue.contains(key) || !queue.at(key).is_number() || queue.at(key).get<double>() >= needed.get<double>()) return;
                    change[key] = {{"drawn", queue.at(key)}, {"used", needed}};
                    queue[key] = needed;
                };
                raise("max_backlog_seconds", generator::roundUpSignificant(work, 2));
                raise("max_queue_messages", static_cast<int64_t>(std::ceil(messages)));
                if (s.by_rate) raise("max_queue_bytes", static_cast<int64_t>(std::ceil((messages + 1.0) * queue.value("message_size_bytes", default_size))));
            }
            if (change.size() > unchanged) adjustments.push_back(change);
        };
        for (auto& element : elements) {
            if (!element.generated || !(element.load > 0)) continue;
            const std::string name = element.is_link ? element.a + " -> " + element.b : element.a;
            if (element.functions.contains("delay_function")) size(element.functions["delay_function"], element.load, name);
            if (!element.backup.is_null() && element.backup.contains("delay_function")) size(element.backup["delay_function"], element.load, name + " (backup)");
        }

        // Steady state: every loaded generated queue is told the coupling step, so that it is simulated with spread
        // arrivals when it has to be, and its load when the queue has a closed-form wait for it. The queue decides that
        // (steady::waitOfQueue, the test it applies itself): an exponential service without shift, or a constant link
        // rate with one message size on one server, below a utilisation of 1. The load is written only on an element
        // analysed with the service the queue has, so that a run shows the times of the report.
        if (steady_state) {
            for (auto& element : elements) {
                if (!(element.load > 0)) continue;
                if (!element.generated) {
                    left_as_given.push_back(element.is_link ? element.a + " -> " + element.b : element.a);
                    continue;
                }
                for (json* functions : {&element.functions, &element.backup}) {
                    if (!functions->is_object() || !functions->contains("delay_function")) continue;
                    json& queue = (*functions)["delay_function"];
                    if (!queue.is_object() || queue.value("type", std::string()) != "queue") continue;
                    queue["coupling_step"] = coupling_step;
                    const bool analysed = generator::serviceOf(queue, default_size).known && !queue.contains("service_rate_factor");
                    if (analysed && !queue.contains("background_load") && steady::waitOfQueue(queue, element.load)) {
                        queue["offered_messages_per_second"] = element.load;
                        steady_elements++;
                    } else {
                        simulated_elements++;
                    }
                }
            }
        }
    }

    // Output configuration
    json config = input;
    config.erase("generator");
    for (auto& link : config["links"]) {
        link.erase("profile");
        link.erase("link_type");
        link.erase("backup_type");
        link.erase("backup_switchover");
    }
    json link_entries = input.value("links_characteristics", json::array());
    json node_entries = input.value("nodes_characteristics", json::array());
    std::map<std::string, size_t> used_profiles;
    for (const auto& element : elements) {
        if (!element.generated) continue;
        json entry = element.is_link ? json{{"from", element.a}, {"to", element.b}} : json{{"node", element.a}};
        entry["_profile"] = element.profile;
        for (const auto& [key, value] : element.functions.items()) entry[key] = value;
        if (!element.backup.is_null()) {
            json backup = {{"switchover", element.switchover}};
            for (const auto& [key, value] : element.backup.items()) backup[key] = value;
            entry["backup"] = backup;
            used_profiles[element.backup_profile]++;
        }
        (element.is_link ? link_entries : node_entries).push_back(entry);
        used_profiles[element.profile]++;
    }
    if (!link_entries.empty()) config["links_characteristics"] = link_entries;
    if (!node_entries.empty()) config["nodes_characteristics"] = node_entries;
    config["_generated"] = {{"by", "ifm-models network generator"}, {"seed", *seed}, {"generator", gen}};

    // Report
    report["profiles"] = used_profiles;
    report["adjusted_for_load"] = adjustments;
    if (with_traffic) {
        json unstable = json::array();
        json unanalysable_elements = json::array();
        double worst_utilisation = 0.0, worst_backup_utilisation = 0.0;
        size_t backups_analysed = 0;
        std::vector<double> sojourn(elements.size(), 0.0), burst(elements.size(), 0.0);
        std::vector<bool> analysed(elements.size(), false);
        for (size_t e = 0; e < elements.size(); e++) {
            const auto& element = elements[e];
            if (!(element.load > 0)) continue;
            const generator::Service s = generator::serviceOf(element.functions.value("delay_function", json::object()), default_size);
            json row = {{"element", element.is_link ? element.a + " -> " + element.b : element.a}, {"offered_messages_per_second", element.load}};
            if (!element.profile.empty()) row["profile"] = element.profile;
            if (s.known) {
                analysed[e] = true;
                const double utilisation = element.load * s.mean / s.servers;
                sojourn[e] = generator::meanSojourn(s, element.load) + s.propagation;
                burst[e] = utilisation * coupling_step + s.propagation;   // work brought by one step, then the propagation
                worst_utilisation = std::max(worst_utilisation, utilisation);
                row["service_seconds"] = s.mean;
                row["utilisation"] = utilisation;
                if (std::isfinite(sojourn[e])) row["mean_seconds"] = sojourn[e];
                else unstable.push_back(row.at("element"));
                if (coupling_step > 0) row["one_step_of_batches_seconds"] = burst[e];
            } else {
                unanalysable_elements.push_back(row.at("element"));
            }
            if (!element.backup.is_null()) {
                // The backup when it carries the traffic of the link
                json b = {{"profile", element.backup_profile}, {"switchover", element.switchover}};
                const generator::Service sb = generator::serviceOf(element.backup.value("delay_function", json::object()), default_size);
                if (sb.known) {
                    const double utilisation = element.load * sb.mean / sb.servers;
                    const double mean = generator::meanSojourn(sb, element.load) + sb.propagation;
                    b["service_seconds"] = sb.mean;
                    b["utilisation"] = utilisation;
                    if (std::isfinite(mean)) b["mean_seconds"] = mean;
                    worst_backup_utilisation = std::max(worst_backup_utilisation, utilisation);
                    backups_analysed++;
                }
                row["backup"] = b;
            }
            report["elements"].push_back(row);
        }
        json paths = json::array();
        double sum = 0.0, worst = 0.0, worst_burst = 0.0;
        size_t analysed_paths = 0;
        json unanalysable_paths = json::array();
        for (const auto& [source, route] : routes) {
            double mean = 0.0, bound = 0.0;
            bool path_analysed = true;
            for (size_t e : route) {
                path_analysed = path_analysed && analysed[e];
                mean += sojourn[e];
                bound += burst[e];
            }
            json row = {{"source", source}, {"elements", route.size()}};
            if (path_analysed && std::isfinite(mean)) row["mean_seconds"] = mean;
            if (path_analysed && coupling_step > 0) row["one_step_of_batches_seconds"] = bound;
            paths.push_back(row);
            if (path_analysed) {
                analysed_paths++;
                sum += mean;
                worst = std::max(worst, mean);
                worst_burst = std::max(worst_burst, bound);
            } else {
                unanalysable_paths.push_back(source);
            }
        }
        report["paths"] = paths;
        report["summary"] = {{"sources", routes.size()}, {"highest_utilisation", worst_utilisation}, {"unstable_elements", unstable},
                             {"unanalysable_elements", unanalysable_elements}, {"unanalysable_paths", unanalysable_paths}};
        if (unstable.empty() && analysed_paths == routes.size()) {
            report["summary"]["mean_path_seconds"] = sum / static_cast<double>(analysed_paths);
            report["summary"]["slowest_path_mean_seconds"] = worst;
        }
        if (coupling_step > 0 && analysed_paths == routes.size()) report["summary"]["slowest_path_one_step_of_batches_seconds"] = worst_burst;
        if (backups_analysed > 0) report["summary"]["highest_backup_utilisation"] = worst_backup_utilisation;
        if (steady_state) {
            report["summary"]["steady_state_elements"] = steady_elements;
            report["summary"]["simulated_elements"] = simulated_elements;
            report["left_as_given"] = left_as_given;
        }
    }
    return {config, report};
}

}  // namespace ifm

#endif // IFM_NETWORK_GENERATOR_H
