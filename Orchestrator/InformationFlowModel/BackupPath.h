/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef BACKUP_PATH_H
#define BACKUP_PATH_H

#include "DelayFunctions.h"
#include "DropFunctions.h"
#include "Information.h"
#include "SerialisationHelper.h"
#include "../utils/Mode.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>

/**
 * The backup path of an element (a link is a logical channel: when the equipment under its primary path fails, traffic
 * is rerouted). Configured under "backup" next to the element's own functions:
 *
 *   "backup": {"switchover": 5, "delay_function": {...}, "drop_function": {...}}
 *
 * When the primary (the element's own drop function) becomes unavailable at T_down, messages are lost for the
 * switchover S (the primary's drop function decides), then the backup carries them until the primary is back at T_up:
 * a message whose time at the element is in the carrying interval [T_down + S, T_up) goes through the backup's drop
 * function then its delay function, and not through the primary's. The corruption functions of the element apply on
 * both paths.
 *
 * The model applies the whole path of a message when it is sent, so an element sees message times ahead of the clock
 * by the delay upstream of it. The carrying interval is therefore set one change of availability ahead: while the
 * primary is up and its next outage is known, the interval starts at that outage plus S and has no end yet; while it
 * is down, the interval ends at its known repair. The changes of availability of the primary are found on a copy of
 * its drop function, so the function itself is not advanced.
 */
class BackupPath {
    public:
        static constexpr double kNever = std::numeric_limits<double>::infinity();

        BackupPath() = default;  // also for deserialization

        /**
         * Check the keys and the switchover of a block (not its functions). 'creating': the element has no backup yet,
         * so the block must give its switchover. Throws std::invalid_argument with what to write instead.
         */
        static void checkBlock(const nlohmann::json& block, bool creating);

        /** True if a message reaching the element at time t takes the backup. */
        bool carries(double t) const { return t >= carries_from_ && t < carries_until_; }

        /** The backup's drop function, then its delay function. True if the message is lost. */
        bool apply(InformationReceived& info, bool is_control);

        /** An injected message reaches the element (DelayFunction::simulateUntil): told to the backup's delay function. */
        DelayFunction::Simulation simulateUntil(double until, double now) {
            return delay_function_ ? delay_function_->simulateUntil(until, now) : DelayFunction::Simulation{};
        }

        /** After the element applied it (DelayFunction::undoUnlessEntered). */
        void undoUnlessEntered(const DelayFunction::Simulation& before) {
            if (delay_function_) delay_function_->undoUnlessEntered(before);
        }

        double switchover() const { return switchover_; }
        void setSwitchover(double switchover) { switchover_ = switchover; }

        /**
         * Give the backup a delay or a drop function from its description, as the element does for its own (patterns
         * laid over, queue patterns in place, "clear", {} removes). With Mode::Validate nothing changes.
         * 'seed' is the seed of the function's random stream.
         */
        void setDelayFunction(const nlohmann::json& config, uint64_t seed, double now, Mode mode);
        void setDropFunction(const nlohmann::json& config, uint64_t seed, double now, Mode mode);

        /** End the patterns carried by the backup's functions ('drop_seed' as for setDropFunction). Returns whether something changed. */
        bool clearContingencies(uint64_t drop_seed, double now);

        /** The availability of the primary at the clock: records the start of an outage. */
        void primaryIs(bool up, double now);
        bool primaryUp() const { return primary_up_; }

        /** Set the carrying interval from the primary's drop function (may be null) at the clock. */
        void plan(const std::shared_ptr<DropFunction>& primary, double now);

        /** Earliest time after 'now' at which the availability of the element may change because of the backup. */
        double nextCheck(double now) const;

        /** Read the availability of the backup's drop function at the clock (at one of its changes, or any time). */
        void checkBackup(double now);

        /** The element is available if the primary is, or if the backup carries at the clock and is itself available. */
        bool elementAvailable(double now) const { return primary_up_ || (carries(now) && backup_up_); }

        /** Description read back ("backup" of getElementConfig). */
        nlohmann::json config() const;

        /** Live state ("backup" of getElementState). */
        nlohmann::json state(double now) const;

        template<class Archive>
        void serialize(Archive& ar) {
            ar(carries_from_, carries_until_, delay_function_, drop_function_, switchover_, delay_function_config_, drop_function_config_,
               primary_up_, down_since_, backup_up_);
        }

    private:
        // Read on the message path first
        double carries_from_ = kNever;
        double carries_until_ = kNever;
        std::shared_ptr<DelayFunction> delay_function_;
        std::shared_ptr<DropFunction> drop_function_;

        double switchover_ = 0.0;
        nlohmann::json delay_function_config_ = {};
        nlohmann::json drop_function_config_ = {};
        bool primary_up_ = true;
        double down_since_ = kNever;  // start of the current outage of the primary, as seen by the backup
        bool backup_up_ = true;       // availability of the backup's drop function at the clock
};
CHECK_SERIALIZABLE(BackupPath);

namespace ifm {

/**
 * Description kept for a drop function given 'config' while it had the description 'previous': a pattern is laid
 * over the function, its description keeps that of the function under "over", and the "clear" pattern gives it back.
 */
nlohmann::json describeDropFunction(const nlohmann::json& config, const nlohmann::json& previous);

/** True for the description of a contingency pattern ({"type": "pattern", ...}). */
bool isPattern(const nlohmann::json& description);

/**
 * Availability of 'function' at 'now', read on a copy so that the function itself is not advanced. Unlike
 * makesUnavailable(), it does not depend on how far messages ahead of the clock have advanced the function.
 */
bool availableAtOnACopy(const std::shared_ptr<DropFunction>& function, double now);

/**
 * Next change of availability of 'function' after 'now', from its availability 'up' at 'now', found on a copy so that
 * the function itself is not advanced. Infinity if none is known.
 */
double nextAvailabilityChange(const std::shared_ptr<DropFunction>& function, double now, bool up);

}  // namespace ifm

#endif // BACKUP_PATH_H
