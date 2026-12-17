/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { schema } from "../types/functionsSchema";

export type FunctionClass = "delay_function" | "drop_function" | "corruption_function";

export interface CharacteristicsState {
  delay_function: Record<string, unknown> | null;
  drop_function: Record<string, unknown> | null;
  corruption_functions: Record<string, unknown>[];
}

/** A scalar the simple form can show in a text or checkbox field. */
function isSimpleValue(value: unknown): boolean {
  const kind = typeof value;
  return kind === "number" || kind === "boolean" || kind === "string";
}

/**
 * "form" when every parameter is a scalar listed for that type.
 * "json" when the type is unknown or a value is an object, an array, or a key the schema does not list.
 * An empty description is an editable "(none)".
 */
export function functionEditorMode(
  functionClass: FunctionClass,
  value: Record<string, unknown> | null | undefined,
): "form" | "json" {
  if (!value || Object.keys(value).length === 0) return "form";
  const type = value.type;
  if (typeof type !== "string" || type === "") return "json";
  const entry = schema[functionClass]?.[type];
  if (!entry) return "json";
  for (const [key, param] of Object.entries(value)) {
    if (key === "type") continue;
    if (!(key in entry.parameters) || !isSimpleValue(param)) return "json";
  }
  return "form";
}

function deepEqual(a: unknown, b: unknown): boolean {
  if (a === b) return true;
  if (a === null || b === null || typeof a !== "object" || typeof b !== "object") return false;
  if (Array.isArray(a) || Array.isArray(b)) {
    if (!Array.isArray(a) || !Array.isArray(b) || a.length !== b.length) return false;
    return a.every((item, index) => deepEqual(item, b[index]));
  }
  const aRecord = a as Record<string, unknown>;
  const bRecord = b as Record<string, unknown>;
  const keys = Object.keys(aRecord);
  if (keys.length !== Object.keys(bRecord).length) return false;
  return keys.every((key) => Object.prototype.hasOwnProperty.call(bRecord, key) && deepEqual(aRecord[key], bRecord[key]));
}

/**
 * Body of a characteristics save: only the functions that differ from what was loaded.
 * A function cleared by the user is sent as an empty object.
 */
export function characteristicsSaveBody(
  loaded: CharacteristicsState,
  edited: CharacteristicsState,
): Record<string, unknown> {
  const body: Record<string, unknown> = {};
  if (!deepEqual(loaded.delay_function, edited.delay_function)) {
    body.delay_function = edited.delay_function ?? {};
  }
  if (!deepEqual(loaded.drop_function, edited.drop_function)) {
    body.drop_function = edited.drop_function ?? {};
  }
  if (!deepEqual(loaded.corruption_functions, edited.corruption_functions)) {
    body.corruption_functions = edited.corruption_functions;
  }
  return body;
}

/** The backup path of an element, as its characteristics give it back. Not edited from the card: Save never sends it. */
export interface BackupPath {
  /** Seconds during which messages are lost before the backup carries them; null when not a number. */
  switchover: number | null;
  delay_function: Record<string, unknown> | null;
  drop_function: Record<string, unknown> | null;
}

function described(value: unknown): Record<string, unknown> | null {
  return typeof value === "object" && value !== null && !Array.isArray(value) && Object.keys(value).length > 0
    ? (value as Record<string, unknown>)
    : null;
}

/** The backup path in the characteristics of an element; null on an element without one. */
export function backupOf(characteristics: Record<string, unknown>): BackupPath | null {
  const backup = characteristics.backup;
  if (typeof backup !== "object" || backup === null || Array.isArray(backup)) return null;
  const block = backup as Record<string, unknown>;
  const switchover = typeof block.switchover === "number" && Number.isFinite(block.switchover) ? block.switchover : null;
  return { switchover, delay_function: described(block.delay_function), drop_function: described(block.drop_function) };
}
