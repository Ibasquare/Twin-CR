/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// The integrity contingency "forged_messages" (ForgedMessages.h): its description and the messages it gives the node.

#include "ForgedMessages.h"

#include "ContingencyPatterns.h"
#include "MessageMark.h"
#include "Tase2.h"

#include <cmath>
#include <stdexcept>

namespace ifm {

using json = nlohmann::json;

namespace {

// The strings of a message go to fixed fields of 128 characters of the broker, as the names of the nodes
constexpr size_t kMaxStringLength = 127;

[[noreturn]] void fail(const std::string& what) {
    throw std::invalid_argument("Pattern 'forged_messages': " + what);
}

constexpr const char* kKeys = "destination, rate, credibility, messages, delay, duration";

std::string stringOf(const json& entry, const char* key, size_t index) {
    const std::string where = "message " + std::to_string(index) + " of 'messages'";
    if (!entry.contains(key)) fail(where + ": give '" + key + "'");
    const json& v = entry.at(key);
    if (!v.is_string() || v.get<std::string>().empty()) fail(where + ": '" + key + "' must be a non-empty string");
    std::string s = v.get<std::string>();
    if (s.size() > kMaxStringLength) fail(where + ": '" + key + "' has more than " + std::to_string(kMaxStringLength) + " characters");
    return s;
}

ForgedMessages::Listed listedOf(const json& entry, size_t index) {
    const std::string where = "message " + std::to_string(index) + " of 'messages'";
    if (!entry.is_object()) fail(where + " must be an object {\"id\", \"topic\", \"value\", \"kind\", \"validity\"}");
    for (const auto& [key, value] : entry.items()) {
        (void) value;
        if (key != "id" && key != "topic" && key != "value" && key != "kind" && key != "validity")
            fail(where + ": unknown key '" + key + "' (id, topic, value, kind, validity)");
    }
    ForgedMessages::Listed m;
    m.id = stringOf(entry, "id", index);
    if (m.id == ForgedMessages::kFillerId) fail(where + ": '" + m.id + "' is the identifier of the filler messages; leave 'messages' out to send them");
    m.topic = stringOf(entry, "topic", index);
    if (!entry.contains("value")) fail(where + ": give 'value' (a number or true/false)");
    const json& value = entry.at("value");
    if (!value.is_number() && !value.is_boolean()) fail(where + ": 'value' must be a number or true/false");
    if (value.is_number_float() && !std::isfinite(value.get<double>())) fail(where + ": 'value' must be finite");
    if (value.is_number_integer() && !value.is_number_unsigned() && (value.get<int64_t>() < INT32_MIN || value.get<int64_t>() > INT32_MAX))
        m.value = Value(value.get<double>());
    else if (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(INT32_MAX))
        m.value = Value(value.get<double>());
    else
        m.value = Value(value);
    const std::string kind = entry.contains("kind") && entry.at("kind").is_string() ? entry.at("kind").get<std::string>() : (entry.contains("kind") ? "?" : "measurement");
    if (kind == "control") m.control = true;
    else if (kind != "measurement") fail(where + ": 'kind' must be \"measurement\" (the default) or \"control\"");
    if (entry.contains("validity")) {
        const json& v = entry.at("validity");
        const std::string name = v.is_string() ? v.get<std::string>() : "";
        if (name == "good") m.validity = tase2::QUALITY_VALIDITY_GOOD;
        else if (name == "invalid") m.validity = tase2::QUALITY_VALIDITY_INVALID;
        else if (name == "questionable") m.validity = tase2::QUALITY_VALIDITY_QUESTIONABLE;
        else fail(where + ": 'validity' must be \"good\", \"invalid\" or \"questionable\" (leave it out for a message without TASE.2 data)");
    }
    return m;
}

}  // namespace

std::shared_ptr<ForgedMessages> ForgedMessages::fromJson(const json& config, const FunctionContext& context) {
    auto f = std::make_shared<ForgedMessages>(context.seed);
    f->configure(config, context);
    return f;
}

void ForgedMessages::configure(const json& config, const FunctionContext& context) {
    if (context.link)
        fail("the messages leave from a node: send the pattern to the node they start from (\"nodes\"), not to a link");
    for (const auto& [key, value] : config.items()) {
        (void) value;
        if (key == "type" || key == "pattern" || key == "destination" || key == "rate" || key == "credibility" || key == "messages" ||
            key == "delay" || key == "duration")
            continue;
        fail("unknown parameter '" + key + "' (" + kKeys + ")");
    }
    if (!config.contains("destination")) fail("give 'destination' (the node the messages go to)");
    const json& destination = config.at("destination");
    if (!destination.is_string() || destination.get<std::string>().empty()) fail("'destination' must be the name of a node");
    destination_ = destination.get<std::string>();

    if (!config.contains("rate")) fail("give 'rate' (messages per second, at most " + std::to_string(static_cast<int>(kMaxRate)) + ")");
    const json& rate = config.at("rate");
    if (!rate.is_number() || !(rate.get<double>() > 0) || !std::isfinite(rate.get<double>()))
        fail("'rate' must be a positive number of messages per second");
    rate_ = rate.get<double>();
    if (rate_ > kMaxRate)
        fail("'rate' is at most " + std::to_string(static_cast<int>(kMaxRate)) +
             " messages per second; a larger volume is the load of a queue: send the pattern \"ddos\" as \"delay_function\" of the elements it loads");

    non_credible_ = true;
    if (config.contains("credibility")) {
        const json& c = config.at("credibility");
        const std::string name = c.is_string() ? c.get<std::string>() : "";
        if (name == "credible") non_credible_ = false;
        else if (name != "non_credible") fail("'credibility' must be \"non_credible\" (the default: a check rejects them) or \"credible\"");
    }

    messages_.clear();
    if (config.contains("messages")) {
        const json& list = config.at("messages");
        if (!list.is_array() || list.empty() || list.size() > kMaxListed)
            fail("'messages' must be a list of 1 to " + std::to_string(kMaxListed) + " messages; leave it out to send filler messages");
        for (size_t i = 0; i < list.size(); i++) messages_.push_back(listedOf(list[i], i));
    }

    std::tie(from_, to_) = patterns::windowOf(config, "forged_messages", context.now);
    next_ = 0;
    sent_ = reached_ = rejected_ = lost_ = 0;
}

uint8_t ForgedMessages::mark() const {
    return non_credible_ ? static_cast<uint8_t>(message_mark::kForged | message_mark::kNonCredible) : message_mark::kForged;
}

double ForgedMessages::nextEmission() const {
    const double t = from_ + static_cast<double>(next_) / rate_;
    return t < to_ ? t : std::numeric_limits<double>::infinity();
}

void ForgedMessages::take(Message& message) {
    if (messages_.empty()) {
        message.control = false;
        message.filler = true;
        message.id = kFillerId;
        message.topic = kFillerId;
        message.value = Value(0.0);
        message.tase2_data.reset();
    } else {
        const Listed& m = messages_[next_ % messages_.size()];
        message.control = m.control;
        message.filler = false;
        message.id = m.id;
        message.topic = m.topic;
        message.value = m.value;
        if (m.validity >= 0) {
            const auto type = m.control ? tase2::SignalisationType::TC : tase2::SignalisationType::TM;
            message.tase2_data = tase2::Tase2Extension{m.id, type, tase2::CAUSE_SPONTANEOUS, m.validity, false};
        } else {
            message.tase2_data.reset();
        }
    }
    next_++;
    sent_++;
}

bool ForgedMessages::owns(const std::string& id, const std::string& topic, const std::string& destination, bool filler) const {
    if (destination != destination_) return false;
    if (filler) return messages_.empty();
    for (const Listed& m : messages_)
        if (m.id == id && m.topic == topic) return true;
    return false;
}

void ForgedMessages::ended(Outcome outcome) {
    switch (outcome) {
        case Outcome::kReached: reached_++; return;
        case Outcome::kRejected: rejected_++; return;
        case Outcome::kLost: lost_++; return;
    }
}

json ForgedMessages::state(double now) const {
    (void) now;
    json s = {{"type", "forged_messages"},
              {"destination", destination_},
              {"rate", rate_},
              {"credibility", non_credible_ ? "non_credible" : "credible"},
              {"from", from_},
              {"messages", messages_.size()},
              {"sent", sent_},
              {"reached_destination", reached_},
              {"rejected", rejected_},
              {"lost", lost_}};
    if (std::isfinite(to_)) s["to"] = to_;
    return s;
}

}  // namespace ifm
