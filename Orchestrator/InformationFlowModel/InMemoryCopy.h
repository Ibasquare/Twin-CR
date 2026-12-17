/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_IN_MEMORY_COPY_H
#define IFM_IN_MEMORY_COPY_H

#include <ser20/ser20.hpp>
#include <ser20/archives/binary.hpp>

#include <type_traits>

namespace ifm {

/**
 * True while the model copies a function by saving it and loading it back at once, in the same process and with
 * the binary archives (a copy that looks ahead without advancing the original). Random engines are then saved as
 * their raw bytes, much faster than their text form. A dump never sets it, so dumps keep the text form.
 */
inline thread_local bool copying_in_memory = false;

/** Sets copying_in_memory for its lifetime, and gives it back the value it had (a copy may be made inside another). */
class CopyingInMemory {
    public:
        CopyingInMemory() : previous_(copying_in_memory) { copying_in_memory = true; }
        ~CopyingInMemory() { copying_in_memory = previous_; }
        CopyingInMemory(const CopyingInMemory&) = delete;
        CopyingInMemory& operator=(const CopyingInMemory&) = delete;

    private:
        bool previous_;
};

/** Saves or loads a random engine as its raw bytes, for a copy in memory (see copying_in_memory). */
template <class Archive, class Engine>
bool copyEngineInMemory(Archive& ar, Engine& rng) {
    if constexpr (std::is_trivially_copyable_v<Engine> &&
                  (std::is_same_v<Archive, ser20::BinaryOutputArchive> || std::is_same_v<Archive, ser20::BinaryInputArchive>)) {
        if (copying_in_memory) {
            ar(ser20::binary_data(&rng, sizeof rng));
            return true;
        }
    }
    return false;
}

}  // namespace ifm

#endif // IFM_IN_MEMORY_COPY_H
