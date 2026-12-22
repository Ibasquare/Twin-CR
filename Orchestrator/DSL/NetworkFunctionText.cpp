/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "NetworkFunctionText.h"

#include "PowerEventDSLLexer.h"
#include "PowerEventDSLParser.h"

#include <antlr4-runtime.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>

namespace network_function_text {

namespace {

/** Whole numbers up to here are exact in a double, so one of them is the integer that was written. */
constexpr double LARGEST_EXACT_WHOLE_NUMBER = 9007199254740992.0;  // 2^53

bool isExactWholeNumber(double value) {
    return std::isfinite(value) && value == std::trunc(value) && std::fabs(value) <= LARGEST_EXACT_WHOLE_NUMBER;
}

/** The token types that the grammar accepts where it expects a word of the model (rule networkWord). */
const antlr4::misc::IntervalSet& wordTokenTypes() {
    static const antlr4::misc::IntervalSet types = [] {
        antlr4::ANTLRInputStream input("");
        PowerEventDSLLexer lexer(&input);
        antlr4::CommonTokenStream tokens(&lexer);
        PowerEventDSLParser parser(&tokens);
        const antlr4::atn::ATN& atn = parser.getATN();
        return atn.nextTokens(atn.ruleToStartState[PowerEventDSLParser::RuleNetworkWord]);
    }();
    return types;
}

/** True when the grammar reads 'name' as one word of the model; false when it has to stand between quotes. */
bool isWord(const std::string& name) {
    antlr4::ANTLRInputStream input(name);
    PowerEventDSLLexer lexer(&input);
    lexer.removeErrorListeners();  // a character that the lexer does not know only means that the name is no word
    antlr4::CommonTokenStream tokens(&lexer);
    tokens.fill();
    const auto all = tokens.getTokens();  // the word, then the end of the input
    if (all.size() != 2 || all[0]->getText() != name) return false;
    return wordTokenTypes().contains(static_cast<ssize_t>(all[0]->getType()));
}

std::string quoted(const std::string& text) {
    return "\"" + text + "\"";
}

std::string nameText(const std::string& name) {
    return isWord(name) ? name : quoted(name);
}

std::string valueText(const nlohmann::json& value);

/** '(name: value, ...)' without the names of 'skipped', '()' when nothing is left. */
std::string argumentsText(const nlohmann::json& object, const std::set<std::string>& skipped = {}) {
    std::string text = "(";
    bool first = true;
    for (const auto& [name, value] : object.items()) {
        if (skipped.contains(name)) continue;
        if (!first) text += ", ";
        first = false;
        text += nameText(name) + ": " + valueText(value);
    }
    return text + ")";
}

/**
 * An object as the grammar writes it: a pattern, a function by its type, or a group of parameters.
 * A pattern without a parameter needs no parentheses; a function needs them where a bare word would be a text.
 */
std::string objectText(const nlohmann::json& object, bool parentheses_when_empty) {
    const bool has_type = object.contains("type") && object.at("type").is_string();
    if (!has_type) return argumentsText(object);

    const std::string type = object.at("type").get<std::string>();
    if (type == "pattern" && object.contains("pattern") && object.at("pattern").is_string()) {
        const std::string arguments = argumentsText(object, {"type", "pattern"});
        return "pattern " + nameText(object.at("pattern").get<std::string>()) + (arguments == "()" ? "" : arguments);
    }
    const std::string arguments = argumentsText(object, {"type"});
    return nameText(type) + (arguments == "()" && !parentheses_when_empty ? "" : arguments);
}

std::string valueText(const nlohmann::json& value) {
    if (value.is_null()) return "none";
    if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
    if (value.is_number_unsigned()) return std::to_string(value.get<std::uint64_t>());
    if (value.is_number_integer()) return std::to_string(value.get<std::int64_t>());
    if (value.is_number()) return number(value.get<double>());
    if (value.is_string()) return quoted(value.get<std::string>());
    if (value.is_array()) {
        std::string text = "[";
        for (size_t i = 0; i < value.size(); i++) {
            if (i > 0) text += ", ";
            text += valueText(value[i]);
        }
        return text + "]";
    }
    return objectText(value, true);
}

}  // namespace

std::string number(double value) {
    if (isExactWholeNumber(value)) return std::to_string(static_cast<std::int64_t>(value));
    // The shortest digits that read back to the same double, in fixed notation
    std::array<char, 512> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed);
    return std::string(buffer.data(), result.ptr);
}

nlohmann::json numberValue(double value) {
    if (isExactWholeNumber(value)) return static_cast<std::int64_t>(value);
    return value;
}

std::optional<nlohmann::json> wholeNumber(const std::string& text) {
    const bool negative = !text.empty() && text.front() == '-';
    const size_t first = (negative || (!text.empty() && text.front() == '+')) ? 1 : 0;
    if (first == text.size()) return std::nullopt;
    for (size_t i = first; i < text.size(); i++) {
        if (text[i] < '0' || text[i] > '9') return std::nullopt;  // a fraction, or a reference to a parameter
    }
    std::uint64_t magnitude = 0;
    const auto result = std::from_chars(text.data() + first, text.data() + text.size(), magnitude);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size()) return std::nullopt;  // more than 64 bits
    const std::uint64_t largest = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (negative) {
        if (magnitude > largest) return std::nullopt;
        return -static_cast<std::int64_t>(magnitude);
    }
    if (magnitude > largest) return magnitude;
    return static_cast<std::int64_t>(magnitude);
}

std::string functionClause(const std::string& keyword, const nlohmann::json& function) {
    if (function.is_object() && function.empty()) return keyword + " none";
    return keyword + " " + objectText(function, false);
}

std::string backupClause(const nlohmann::json& backup) {
    if (backup.is_null()) return "backup none";
    return "backup" + argumentsText(backup);
}

std::string staggerClause(const nlohmann::json& seconds) {
    return "stagger " + valueText(seconds) + " seconds";
}

}  // namespace network_function_text
