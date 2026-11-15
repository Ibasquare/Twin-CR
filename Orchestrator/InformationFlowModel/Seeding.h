/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_SEEDING_H
#define IFM_SEEDING_H

#include <cstdint>
#include <string_view>

/**
 * Seed derivation of the information flow model (part of the frozen model interface, see FunctionRegistry.h).
 *
 * A simulation seed ([information_flow_model] seed in config.toml) gives every element a seed derived from its name
 * with a stable hash, and every function of an element gets its own stream. Two runs with the same configuration and
 * seed therefore produce the same results on any platform (std::hash would not guarantee that).
 */
namespace ifm {

/** FNV-1a 64-bit hash: stable across platforms, unlike std::hash<std::string>. */
constexpr uint64_t fnv1a64(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/** SplitMix64 finaliser, used to decorrelate seeds derived from nearby inputs. */
constexpr uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/**
 * Seed of the random stream 'stream_id' of the element 'element_name' in a simulation with seed 'global_seed'.
 * Two elements with different names, or two streams of the same element, get decorrelated seeds.
 */
constexpr uint64_t deriveSeed(uint64_t global_seed, std::string_view element_name, uint64_t stream_id = 0) {
    return splitmix64(splitmix64(global_seed ^ fnv1a64(element_name)) + stream_id);
}

}  // namespace ifm

#endif // IFM_SEEDING_H
