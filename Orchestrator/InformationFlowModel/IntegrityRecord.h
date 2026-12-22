/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_INTEGRITY_RECORD_H
#define IFM_INTEGRITY_RECORD_H

#include "Information.h"
#include "MessageMark.h"

#include <nlohmann/json.hpp>
#include <ser20/types/array.hpp>
#include <ser20/types/map.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/utility.hpp>
#include <ser20/types/vector.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/**
 * What became of the non-credible messages, per pair (source, destination) and per second: the record that the
 * command get_integrity_record reads.
 *
 * The source of a message is its topic. A second is the whole second of the time the message was sent. For each pair
 * and each second, among the last kWindowSeconds seconds seen (the latest second of emission seen and the 119 before
 * it), the record counts, for the messages of the source:
 *   rejected         non-credible messages lost at an element (an integrity check that drops them, or another
 *                    function that loses them);
 *   flagged          non-credible messages delivered with the validity invalid by an integrity check;
 *   delivered        non-credible messages delivered to their destination, flagged ones included;
 *   lost_in_reset    messages lost in the reset of a session that an integrity check ended;
 * with the elements where the messages were rejected or lost in a reset (the kElementsPerSecond first ones of the
 * second by name, the others together under kOtherElements), and apart, for the messages injected at a node under
 * the topic of the source (message_mark::kForged, the integrity contingency "forged_messages" with a list of
 * messages; its filler messages are never recorded), whatever their credibility:
 *   forged_rejected  forged messages lost at an element (a check, a reset, another function);
 *   forged_delivered forged messages delivered to their destination.
 * A forged message is counted there only and names no element.
 * A message without a mark never touches the record. A pair is kept from the first message recorded for it; when
 * kMaxPairs pairs are kept, the messages of a new pair are counted under "overflow" only. The record is part of the
 * dump of the network graph.
 */
class IntegrityRecord {
    public:
        static constexpr int64_t kWindowSeconds = 120;
        static constexpr size_t kMaxPairs = 10000;
        // The pairs of one reply, written compactly: half of the largest message of a NATS server as configured by
        // default (1 MiB), which leaves room for the rest of the reply
        static constexpr size_t kMaxReplyBytes = 512 * 1024;
        static constexpr size_t kElementsPerSecond = 3;
        static constexpr const char* kOtherElements = "(other elements)";

        enum Column : size_t { kRejected = 0, kFlagged, kDelivered, kLostInReset, kForgedRejected, kForgedDelivered, kColumns };

        /** A message with the mark 'mark' (MessageMark.h) lost at 'element' (its name). */
        void lost(const InformationReceived& info, uint8_t mark, const std::string& element);

        /** A message with the mark 'mark' that reaches its destination. */
        void delivered(const InformationReceived& info, uint8_t mark);

        bool empty() const { return pairs_.empty() && overflow_ == 0; }
        size_t pairs() const { return pairs_.size(); }
        uint64_t overflow() const { return overflow_; }

        /** The first second kept and the latest one seen; none before the first message recorded. */
        std::optional<std::pair<int64_t, int64_t>> window() const;

        /**
         * The reply of get_integrity_record at simulation time 'now': the pairs of the 'sources' asked (every pair when
         * empty; a source asked twice once), their seconds from 'from' to 'to' (whole seconds, both included; by default
         * the seconds kept), the non-zero ones only, in increasing order. A pair with no second in the range is left
         * out. "from" and "to" of the reply are the seconds it covers: those asked within those kept (null when none).
         * At most 'max_pairs' pairs, taking at most 'max_bytes' bytes written compactly: from the first pair that does
         * not fit, the pairs are counted under "omitted".
         */
        nlohmann::json reply(double now, const std::vector<std::string>& sources, std::optional<int64_t> from, std::optional<int64_t> to,
                             size_t max_pairs, size_t max_bytes = kMaxReplyBytes) const;

        template <class Archive>
        void serialize(Archive& ar) {
            ar(pairs_, latest_, overflow_);
        }

        struct Second {
            int64_t second = 0;
            std::array<uint32_t, kColumns> counts{};
            std::vector<std::pair<std::string, uint32_t>> rejected_at;  // at most kElementsPerSecond + 1 entries

            template <class Archive>
            void serialize(Archive& ar) {
                ar(second, counts, rejected_at);
            }
        };

    private:
        /** The row of the second of 'info' for its pair; null when the message is older than the window or the pair cannot be kept. */
        Second* row(const InformationReceived& info);

        std::map<std::pair<std::string, std::string>, std::vector<Second>> pairs_;  // (source, destination): seconds in increasing order
        int64_t latest_ = std::numeric_limits<int64_t>::min();                       // latest second seen
        uint64_t overflow_ = 0;
};

#endif // IFM_INTEGRITY_RECORD_H
