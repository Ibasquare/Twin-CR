/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_QUEUE_STEADY_STATE_H
#define IFM_QUEUE_STEADY_STATE_H

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

/**
 * Closed-form wait of a queue offered a Poisson load, used by the "queue" delay function for the elements on which
 * nothing acts (QueueDelayFunction.h), and by the network generator to tell which elements those are
 * (NetworkGenerator.h). Standard library and nlohmann::json only.
 *
 * One server: the probability of waiting is the utilisation and the mean wait is given by Pollaczek-Khinchine, for
 * any service time of squared coefficient of variation 'scv'. Several servers: Erlang C, exact for an exponential
 * service (scv = 1) and scaled by (1 + scv) / 2 otherwise (Allen-Cunneen approximation).
 */
namespace ifm::steady {

struct Wait {
    double probability = 0.0;  // of waiting at all
    double mean = 0.0;         // mean wait in seconds, over every message
};

/** No value when the element cannot keep up ('rate' messages per second of mean service 'mean_service' on 'servers'). */
inline std::optional<Wait> waitOf(double mean_service, double scv, int servers, double rate) {
    if (!(rate > 0) || !(mean_service > 0) || servers < 1) return std::nullopt;
    const double rho = rate * mean_service / servers;
    if (rho >= 1) return std::nullopt;
    if (servers == 1) return Wait{rho, rate * mean_service * mean_service * (1.0 + scv) / (2.0 * (1.0 - rho))};
    const double a = rate * mean_service;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < servers; k++) {
        term *= a / k;
        sum += term;
    }
    term *= a / servers;
    const double probability = term / (1.0 - rho) / (sum + term / (1.0 - rho));
    return Wait{probability, probability * mean_service / (servers * (1.0 - rho)) * (1.0 + scv) / 2.0};
}

/** Value of a parameter written as a constant: a number, or {"type": "constant", "value": x}. */
inline std::optional<double> constantOf(const nlohmann::json& value) {
    if (value.is_number()) return value.get<double>();
    if (value.is_object() && value.value("type", std::string()) == "constant" && value.contains("value") && value.at("value").is_number())
        return value.at("value").get<double>();
    return std::nullopt;
}

/** Number taken by 'key' when no pattern acts on the queue (a pattern records it under "_nominal"); none if it varies in time. */
inline std::optional<double> nominalNumber(const nlohmann::json& queue, const char* key) {
    if (queue.contains("_nominal") && queue.at("_nominal").contains(key) && queue.at("_nominal").at(key).is_number()) return queue.at("_nominal").at(key).get<double>();
    if (queue.contains(key) && queue.at(key).is_number()) return queue.at(key).get<double>();
    return std::nullopt;
}

struct Service {
    double mean = 0.0;  // seconds per message
    double scv = 0.0;   // squared coefficient of variation of the service time
    int servers = 1;
};

/**
 * Service of a "queue" description when the wait of the queue has a closed form: an exponential service with a
 * constant mean and no shift (any number of servers), or a constant link rate with one message size on one server.
 * The values are the nominal ones, those the queue has when no pattern acts on it. No value for any other queue.
 * This is the one place that decides it: the queue and the network generator both ask here.
 */
inline std::optional<Service> serviceOf(const nlohmann::json& queue) {
    if (!queue.is_object()) return std::nullopt;
    Service service;
    service.servers = queue.value("servers", 1);
    if (queue.contains("service_time")) {
        const auto& law = queue.at("service_time");
        if (!law.is_object() || law.value("type", std::string()) != "exponential" || !law.contains("mean")) return std::nullopt;
        const auto mean = constantOf(law.at("mean"));
        const auto shift = law.contains("shift") ? constantOf(law.at("shift")) : std::optional<double>(0.0);
        const auto factor = queue.contains("service_rate_factor") ? nominalNumber(queue, "service_rate_factor") : std::optional<double>(1.0);
        if (!mean || !shift || *shift != 0.0 || !factor) return std::nullopt;
        service.mean = *mean / *factor;
        service.scv = 1.0;
        return service;
    }
    const auto rate = nominalNumber(queue, "link_rate_bps");
    if (!rate || service.servers != 1) return std::nullopt;
    const double size = queue.value("message_size_bytes", 64.0);
    if (queue.contains("message_sizes_bytes") && queue.at("message_sizes_bytes").is_object())
        for (const auto& [name, value] : queue.at("message_sizes_bytes").items()) {
            (void) name;
            if (!value.is_number() || value.get<double>() != size) return std::nullopt;  // a mix of sizes that the queue does not know
        }
    service.mean = size * 8.0 / *rate;
    return service;
}

/** Closed-form wait of a "queue" description offered 'rate' messages per second; none when the queue is simulated. */
inline std::optional<Wait> waitOfQueue(const nlohmann::json& queue, double rate) {
    const auto service = serviceOf(queue);
    if (!service) return std::nullopt;
    return waitOf(service->mean, service->scv, service->servers, rate);
}

}  // namespace ifm::steady

#endif // IFM_QUEUE_STEADY_STATE_H
