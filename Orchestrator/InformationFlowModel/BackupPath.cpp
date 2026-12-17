/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "BackupPath.h"
#include "FunctionRegistry.h"

#include <ser20/archives/binary.hpp>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <sstream>
#include <stdexcept>
#include <string>

namespace ifm {

bool isPattern(const nlohmann::json& description) {
    return description.is_object() && description.value("type", std::string()) == "pattern";
}

nlohmann::json describeDropFunction(const nlohmann::json& config, const nlohmann::json& previous) {
    if (!isPattern(config)) return config;
    nlohmann::json over = isPattern(previous) ? previous.value("over", nlohmann::json()) : previous;
    if (config.value("pattern", std::string()) == "clear") return over;
    nlohmann::json description = config;
    if (!over.empty()) description["over"] = std::move(over);
    return description;
}

namespace {

/** A copy of a drop function, with its state: it draws what the function will draw, in the same order. */
std::shared_ptr<DropFunction> copyOf(const std::shared_ptr<DropFunction>& function) {
    std::shared_ptr<DropFunction> copy;
    std::stringstream data(std::ios::in | std::ios::out | std::ios::binary);
    struct InMemory {
        InMemory() { copying_in_memory = true; }
        ~InMemory() { copying_in_memory = false; }
    } in_memory;
    {
        ser20::BinaryOutputArchive out(data);
        out(function);
    }
    ser20::BinaryInputArchive in(data);
    in(copy);
    return copy;
}

}  // namespace

bool availableAtOnACopy(const std::shared_ptr<DropFunction>& function, double now) {
    if (!function) return true;
    return copyOf(function)->availableAt(now);
}

double nextAvailabilityChange(const std::shared_ptr<DropFunction>& function, double now, bool up) {
    if (!function) return BackupPath::kNever;
    double t = function->nextAvailabilityTransition(now);
    if (!std::isfinite(t)) return BackupPath::kNever;
    // A transition of the function may leave its availability as it is (a window that starts while it is down, a loss
    // that does not make the element unavailable): the copy is advanced from one transition to the next until one
    // changes it.
    std::shared_ptr<DropFunction> copy = copyOf(function);
    constexpr int kMaxTransitions = 256;
    for (int i = 0; i < kMaxTransitions && std::isfinite(t); i++) {
        if (copy->availableAt(t) != up) return t;
        const double next = copy->nextAvailabilityTransition(t);
        if (!(next > t)) break;
        t = next;
    }
    return BackupPath::kNever;
}

}  // namespace ifm

void BackupPath::checkBlock(const nlohmann::json& block, bool creating) {
    if (!block.is_object())
        throw std::invalid_argument("'backup' is an object, e.g. {\"switchover\": 5, \"delay_function\": {...}, \"drop_function\": {...}}, "
                                    "or null to remove the backup; it is " + block.dump());
    for (const auto& [key, value] : block.items()) {
        (void) value;
        if (key == "switchover" || key == "delay_function" || key == "drop_function") continue;
        if (key == "backup") throw std::invalid_argument("A backup has no backup of its own: give only its 'switchover', 'delay_function' and 'drop_function'");
        throw std::invalid_argument("Unknown key '" + key + "' in 'backup' (switchover, delay_function, drop_function)");
    }
    if (block.contains("switchover")) {
        const auto& s = block.at("switchover");
        if (!s.is_number() || !std::isfinite(s.get<double>()) || s.get<double>() < 0)
            throw std::invalid_argument("'switchover' of 'backup' is the time in seconds during which messages are lost before the backup "
                                        "carries them: a finite number, 0 or more; it is " + s.dump());
    } else if (creating) {
        throw std::invalid_argument("This element has no backup: give its 'switchover' (seconds, 0 or more) to create one, "
                                    "e.g. {\"switchover\": 5, \"delay_function\": {...}}");
    }
}

bool BackupPath::apply(InformationReceived& info, bool is_control) {
    if (drop_function_ && drop_function_->drops(info, is_control)) return true;
    if (delay_function_) {
        [[maybe_unused]] double time_before = info.time_received;
        if (delay_function_->applyWithLoss(info)) return true;  // lost by the delay function (a full buffer)
        assert(info.time_received >= time_before && "A delay function must never move time_received backwards");
    }
    return false;
}

void BackupPath::setDelayFunction(const nlohmann::json& config, uint64_t seed, double now, Mode mode) {
    if (config.empty()) {
        if (mode == Mode::Execute) {
            delay_function_.reset();
            delay_function_config_ = {};
        }
        return;
    }
    try {
        if (delay_function_) {
            // A queue takes a pattern or a new description in place and keeps its state
            nlohmann::json effective = config;
            if (delay_function_->reconfigure(effective, delay_function_config_, now, mode == Mode::Execute)) {
                if (mode == Mode::Execute) delay_function_config_ = std::move(effective);
                return;
            }
        }
        // Holding stays off: a function of the backup gives every message its time when it arrives
        auto function = ifm::DelayFunctionRegistry::get().create(config, ifm::FunctionContext{seed, now});
        if (mode == Mode::Execute) {
            delay_function_ = std::move(function);
            delay_function_config_ = config;
        }
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config of the backup: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

void BackupPath::setDropFunction(const nlohmann::json& config, uint64_t seed, double now, Mode mode) {
    if (config.empty()) {
        if (mode == Mode::Execute) {
            drop_function_.reset();
            drop_function_config_ = {};
            backup_up_ = true;
        }
        return;
    }
    try {
        auto function = ifm::DropFunctionRegistry::get().create(config, ifm::FunctionContext{seed, now, drop_function_});
        if (mode != Mode::Execute) return;
        nlohmann::json description = ifm::describeDropFunction(config, drop_function_config_);
        if (description.empty()) {
            // A clear with nothing under the patterns: no function again
            setDropFunction(nlohmann::json(), seed, now, mode);
            return;
        }
        drop_function_ = std::move(function);
        drop_function_config_ = std::move(description);
        backup_up_ = !drop_function_->makesUnavailable();
    } catch (const nlohmann::detail::exception& e) {
        throw std::invalid_argument("Invalid config of the backup: " + std::string(e.what()) + " in:\n" + config.dump());
    }
}

bool BackupPath::clearContingencies(uint64_t drop_seed, double now) {
    static const nlohmann::json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    bool changed = false;
    if (delay_function_) {
        nlohmann::json effective = clear;
        if (delay_function_->reconfigure(effective, delay_function_config_, now, true) && effective != delay_function_config_) {
            delay_function_config_ = std::move(effective);
            changed = true;
        }
    }
    if (ifm::isPattern(drop_function_config_)) {
        setDropFunction(clear, drop_seed, now, Mode::Execute);
        changed = true;
    }
    return changed;
}

void BackupPath::primaryIs(bool up, double now) {
    if (!up && primary_up_) down_since_ = now;
    if (up) down_since_ = kNever;
    primary_up_ = up;
}

void BackupPath::plan(const std::shared_ptr<DropFunction>& primary, double now) {
    if (primary_up_) {
        // The next outage, when known; its end is known once it has started
        carries_from_ = ifm::nextAvailabilityChange(primary, now, true) + switchover_;
        carries_until_ = kNever;
    } else {
        carries_from_ = down_since_ + switchover_;
        carries_until_ = ifm::nextAvailabilityChange(primary, now, false);
    }
}

double BackupPath::nextCheck(double now) const {
    double next = kNever;
    if (carries_from_ > now && carries_from_ < carries_until_) next = carries_from_;  // the end of the switchover
    if (drop_function_) next = std::min(next, drop_function_->nextAvailabilityTransition(now));
    return next;
}

void BackupPath::checkBackup(double now) {
    backup_up_ = drop_function_ ? drop_function_->availableAt(now) : true;
}

nlohmann::json BackupPath::config() const {
    nlohmann::json c = {{"switchover", switchover_}};
    if (!delay_function_config_.empty()) c["delay_function"] = delay_function_config_;
    if (!drop_function_config_.empty()) c["drop_function"] = drop_function_config_;
    return c;
}

nlohmann::json BackupPath::state(double now) const {
    nlohmann::json s = {{"carrying", carries(now)}, {"available", backup_up_}, {"switchover", switchover_}};
    if (std::isfinite(carries_from_) && carries_from_ < carries_until_) {
        s["carries_from"] = carries_from_;
        if (std::isfinite(carries_until_)) s["carries_until"] = carries_until_;
    }
    if (delay_function_) s["delay_function"] = delay_function_->state(now);
    if (drop_function_) s["drop_function"] = drop_function_->state(now);
    return s;
}
