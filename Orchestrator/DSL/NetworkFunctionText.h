/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef DSL_NETWORK_FUNCTION_TEXT_H
#define DSL_NETWORK_FUNCTION_TEXT_H

#include <nlohmann/json.hpp>

#include <string>

/**
 * The clauses of a network action as the DSL writes them, from what the information flow model receives.
 *
 * An event shows itself as a statement, and that statement is read again when the event is edited or replayed: what
 * these functions return is parsed back to the value they were given. The parameters come in the order of their names,
 * a time in seconds, a word between quotes.
 */
namespace network_function_text {

/** A whole number without a fraction, any other in full without an exponent: the DSL reads no exponent. */
std::string number(double value);

/** The number a statement gives to the model: an integer when it is whole, as the model requires of a count or a seed. */
nlohmann::json numberValue(double value);

/** 'delay queue(...)', 'drop pattern failure(...)', and '<keyword> none' for the empty function that removes one. */
std::string functionClause(const std::string& keyword, const nlohmann::json& function);

/** 'backup(...)', or 'backup none' for the null that removes the backup path. */
std::string backupClause(const nlohmann::json& backup);

/** 'stagger 20 seconds' */
std::string staggerClause(const nlohmann::json& seconds);

}  // namespace network_function_text

#endif // DSL_NETWORK_FUNCTION_TEXT_H
