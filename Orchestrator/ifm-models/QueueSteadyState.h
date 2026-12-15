/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_QUEUE_STEADY_STATE_H
#define IFM_QUEUE_STEADY_STATE_H

#include <optional>

/**
 * Closed-form wait of a queue offered a Poisson load, used by the "queue" delay function for the elements on which
 * nothing acts (QueueDelayFunction.h).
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

}  // namespace ifm::steady

#endif // IFM_QUEUE_STEADY_STATE_H
