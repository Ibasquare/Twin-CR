/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Cause } from "effect";

/**
 * Message of a failed backend effect. `backendPost` dies on a non-200 reply;
 * the text the orchestrator sent is the message of that error, not the stack.
 */
export function failureText(cause: Cause.Cause<unknown>): string {
  const value = Cause.squash(cause);
  if (typeof value === "string" && value.length > 0) return value;
  if (value instanceof Error && value.message.length > 0) return value.message;
  return Cause.pretty(cause);
}
