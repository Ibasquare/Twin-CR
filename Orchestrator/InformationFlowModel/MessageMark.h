/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#pragma once

#include <cstdint>

/**
 * The mark of a message inside the information flow model.
 *
 * The model applies the whole path of a message when the message is sent (NetworkGraph::propagate()); a message that
 * an element holds goes on from it later (NetworkGraph::carryOn()). The mark belongs to the message whose path is being
 * applied, the message in progress: it is not a field of the message, so that the message keeps its size (each delivery
 * that the event loop schedules allocates it). It is 0 when a message starts its path; the functions of the elements
 * read and change it through message_mark::current(); the end of the path reads it (the integrity record) and sets it
 * back to what it was before the path. A message that an element holds keeps its mark (HeldMessage) until it goes on. Nothing of it is written
 * where a message leaves the model (the database, the log, the broker, a co-simulated network).
 *
 * The mark is per thread: a path is applied on one thread, whole. A path may be applied inside another one, on the
 * same thread: an RTU that answers a general interrogation sends its answers while the interrogation is on its path.
 * Each path therefore has its scope (message_mark::PathScope): it starts with its own mark and gives back, when it
 * ends, the mark that was in progress before it. Two models used in turn on one thread do not see each other's mark.
 */
namespace message_mark {
inline constexpr uint8_t kNonCredible = 1;   // a non-credible message: its protection fails where it is verified
inline constexpr uint8_t kForged = 2;        // a message injected at a node (MessageInjection.h)
inline constexpr uint8_t kFlagged = 4;       // flagged invalid by an integrity check (kept to the destination)
inline constexpr uint8_t kFiller = 8;        // with kForged: a filler message, never delivered, recorded or published
inline constexpr uint8_t kHeld = 16;         // with kForged: an element holds it, and its path goes on later (not kept)
inline constexpr uint8_t kLostInReset = 64;  // with kLost: lost by the reset of a session that a check ended
inline constexpr uint8_t kLost = 128;        // a corruption function lost it at its element: it goes no further
}  // namespace message_mark

// Code built into the executable (the core, the bundled models, a test) reaches the variable at a fixed offset of the
// thread (one load); a plugin (a shared library, position-independent but not an executable) through the dynamic linker.
#if defined(__ELF__) && (defined(__PIE__) || !defined(__PIC__))
#define IFM_MESSAGE_MARK_TLS_MODEL __attribute__((tls_model("local-exec")))
#else
#define IFM_MESSAGE_MARK_TLS_MODEL
#endif

namespace ifm {
// The mark of the message in progress on this thread. One definition, in the core (FunctionRegistry.cpp); a model
// loaded as a plugin reaches the same variable through the symbols the executable exports (ifm::*).
extern constinit thread_local uint8_t message_in_progress_mark IFM_MESSAGE_MARK_TLS_MODEL;
}  // namespace ifm

namespace message_mark {
/** The mark of the message in progress on this thread. */
[[gnu::always_inline]] inline uint8_t& current() {
    return ifm::message_in_progress_mark;
}

/**
 * The path of one message, from where it is applied to where that ends (delivered, lost, held, or a function that
 * throws): the message in progress starts with 'mark' (0 for a new message; its own for a held message that goes on),
 * and the mark that was in progress before is given back at the end.
 */
class PathScope {
    public:
        [[gnu::always_inline]] explicit PathScope(uint8_t mark = 0) : before_(current()) { current() = mark; }
        [[gnu::always_inline]] ~PathScope() { current() = before_; }
        PathScope(const PathScope&) = delete;
        PathScope& operator=(const PathScope&) = delete;

    private:
        uint8_t before_;
};
}  // namespace message_mark
