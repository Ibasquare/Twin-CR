/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "IntegrityRecord.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string_view>

namespace {

void add(std::vector<std::pair<std::string, uint32_t>>& counts, const std::string& name, uint32_t n) {
    for (auto& [k, v] : counts) {
        if (k == name) {
            v += n;
            return;
        }
    }
    counts.emplace_back(name, n);
}

}  // namespace

IntegrityRecord::Second* IntegrityRecord::row(const InformationReceived& info) {
    if (!std::isfinite(info.time_sent)) return nullptr;
    const auto second = static_cast<int64_t>(std::floor(info.time_sent));
    latest_ = std::max(latest_, second);
    const int64_t first = latest_ - kWindowSeconds + 1;
    if (second < first) return nullptr;  // older than the seconds kept
    auto key = std::make_pair(info.topic, info.destination);
    auto it = pairs_.find(key);
    if (it == pairs_.end()) {
        if (pairs_.size() >= kMaxPairs) {
            overflow_++;
            return nullptr;
        }
        it = pairs_.emplace(std::move(key), std::vector<Second>{}).first;
    }
    auto& seconds = it->second;
    // The seconds that left the window
    auto kept = std::lower_bound(seconds.begin(), seconds.end(), first, [](const Second& s, int64_t t) { return s.second < t; });
    seconds.erase(seconds.begin(), kept);
    auto at = std::lower_bound(seconds.begin(), seconds.end(), second, [](const Second& s, int64_t t) { return s.second < t; });
    if (at == seconds.end() || at->second != second) {
        Second s;
        s.second = second;
        at = seconds.insert(at, std::move(s));
    }
    return &*at;
}

void IntegrityRecord::lost(const InformationReceived& info, uint8_t mark, const std::string& element) {
    Second* s = row(info);
    if (!s) return;
    // A forged message is not a message of the source: it is counted apart, wherever it is lost
    if (mark & message_mark::kForged) {
        s->counts[kForgedRejected]++;
        return;
    }
    if (mark & message_mark::kLostInReset) {
        s->counts[kLostInReset]++;
    } else if (mark & message_mark::kNonCredible) {
        s->counts[kRejected]++;
    } else {
        return;
    }
    // The first elements of the second by name; the others together
    bool listed = false;
    for (const auto& [name, n] : s->rejected_at) listed = listed || name == element;
    const std::string& name = listed || s->rejected_at.size() < kElementsPerSecond ? element : std::string(kOtherElements);
    add(s->rejected_at, name, 1);
}

void IntegrityRecord::delivered(const InformationReceived& info, uint8_t mark) {
    if (!(mark & (message_mark::kNonCredible | message_mark::kFlagged | message_mark::kForged))) return;
    Second* s = row(info);
    if (!s) return;
    if (mark & message_mark::kForged) {
        s->counts[kForgedDelivered]++;
        return;
    }
    if (mark & message_mark::kNonCredible) s->counts[kDelivered]++;
    if (mark & message_mark::kFlagged) s->counts[kFlagged]++;
}

std::optional<std::pair<int64_t, int64_t>> IntegrityRecord::window() const {
    if (latest_ == std::numeric_limits<int64_t>::min()) return std::nullopt;
    return std::make_pair(latest_ - kWindowSeconds + 1, latest_);
}

nlohmann::json IntegrityRecord::reply(double now, const std::vector<std::string>& sources, std::optional<int64_t> from, std::optional<int64_t> to,
                                      size_t max_pairs, size_t max_bytes) const {
    // The seconds covered: those asked, within those kept
    std::optional<std::pair<int64_t, int64_t>> covered;
    if (const auto kept = window()) {
        const int64_t low = std::max(from.value_or(kept->first), kept->first);
        const int64_t high = std::min(to.value_or(kept->second), kept->second);
        if (low <= high) covered = std::make_pair(low, high);
    }
    nlohmann::json reply = {{"time", now}, {"overflow", overflow_}};
    reply["from"] = covered ? nlohmann::json(covered->first) : nlohmann::json(nullptr);
    reply["to"] = covered ? nlohmann::json(covered->second) : nlohmann::json(nullptr);
    nlohmann::json entries = nlohmann::json::array();
    size_t omitted = 0;
    size_t bytes = 0;     // the entries returned, written compactly, each with its separator
    bool full = false;    // a pair was omitted: so are the ones after it
    // Whether a pair has something to show in the seconds covered
    const auto shows = [&](const std::vector<Second>& seconds) {
        for (const Second& s : seconds) {
            if (s.second < covered->first || s.second > covered->second) continue;
            for (uint32_t c : s.counts) {
                if (c != 0) return true;
            }
        }
        return false;
    };
    const auto take = [&](const std::pair<std::string, std::string>& key, const std::vector<Second>& seconds) {
        // A pair that is omitted is only counted: nothing of it is written (the reply is built under the lock of the model)
        if (full || entries.size() >= max_pairs) {
            if (shows(seconds)) {
                full = true;
                omitted++;
            }
            return;
        }
        nlohmann::json rows = nlohmann::json::array();
        std::vector<std::pair<std::string, uint32_t>> rejected_at;
        for (const Second& s : seconds) {
            if (s.second < covered->first || s.second > covered->second) continue;
            nlohmann::json row = nlohmann::json::array({s.second});
            bool any = false;
            for (uint32_t c : s.counts) {
                row.push_back(c);
                any = any || c != 0;
            }
            if (!any) continue;
            rows.push_back(std::move(row));
            for (const auto& [name, n] : s.rejected_at) add(rejected_at, name, n);
        }
        if (rows.empty()) return;
        nlohmann::json at = nlohmann::json::object();
        for (const auto& [name, n] : rejected_at) at[name] = n;
        nlohmann::json entry = {{"source", key.first}, {"destination", key.second}, {"seconds", std::move(rows)}, {"rejected_at", std::move(at)}};
        const size_t size = entry.dump().size() + 1;
        if (bytes + size > max_bytes) {
            full = true;
            omitted++;
            return;
        }
        bytes += size;
        entries.push_back(std::move(entry));
    };
    if (covered) {
        if (sources.empty()) {
            for (const auto& [key, seconds] : pairs_) take(key, seconds);
        } else {
            std::set<std::string_view> asked;  // a source asked twice is returned once
            for (const auto& source : sources) {
                if (!asked.insert(source).second) continue;
                for (auto it = pairs_.lower_bound({source, std::string()}); it != pairs_.end() && it->first.first == source; ++it) take(it->first, it->second);
            }
        }
    }
    reply["sources"] = std::move(entries);
    reply["omitted"] = omitted;
    return reply;
}
