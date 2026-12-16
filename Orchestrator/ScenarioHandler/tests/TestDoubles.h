/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef SCENARIO_HANDLER_TEST_DOUBLES_H
#define SCENARIO_HANDLER_TEST_DOUBLES_H

#include <cstddef>

namespace scenario_handler_tests {

/** Forget the dumps that the logger double keeps in memory (TestDoubles.cpp). */
void forgetDumps();

/** Number of dumps kept. */
size_t dumpCount();

}  // namespace scenario_handler_tests

#endif // SCENARIO_HANDLER_TEST_DOUBLES_H
