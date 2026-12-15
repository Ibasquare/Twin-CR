/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  catalog,
  type ContingencyFunctionSpec,
  type ContingencyPatternSpec,
  type ElementKind,
  type NumberBound,
} from "../types/contingencyPatterns";

export interface ContingencyRequestInput {
  patternId: string;
  elementKind: ElementKind;
  hasQueue: boolean;
  /** Raw field values. A missing key uses the default from the catalog. */
  values?: Record<string, unknown>;
  delay?: unknown;
  duration?: unknown;
}

export type ContingencyRequestResult =
  | { ok: true; body: Record<string, unknown>; confirmation: string }
  | { ok: false; errors: Record<string, string> };

interface ResolvedNumber {
  omit: boolean;
  value?: number;
  error?: string;
}

function parseDouble(raw: unknown): { ok: true; empty: true } | { ok: true; empty: false; value: number } | { ok: false } {
  if (raw === undefined || raw === null) return { ok: true, empty: true };
  if (typeof raw === "number") {
    return Number.isFinite(raw) ? { ok: true, empty: false, value: raw } : { ok: false };
  }
  if (typeof raw === "string") {
    const trimmed = raw.trim();
    if (trimmed === "") return { ok: true, empty: true };
    const value = Number(trimmed);
    return Number.isFinite(value) ? { ok: true, empty: false, value } : { ok: false };
  }
  return { ok: false };
}

function boundsMessage(value: number, bound: NumberBound): string | null {
  const aboveMin = bound.exclusiveMin === undefined || value > bound.exclusiveMin;
  const aboveInclusive = bound.min === undefined || value >= bound.min;
  const belowMax = bound.max === undefined || value <= bound.max;
  const belowExclusive = bound.exclusiveMax === undefined || value < bound.exclusiveMax;
  if (aboveMin && aboveInclusive && belowMax && belowExclusive) return null;

  const hasLower = bound.exclusiveMin !== undefined || bound.min !== undefined;
  const hasUpper = bound.max !== undefined || bound.exclusiveMax !== undefined;
  if (hasLower && hasUpper) {
    const lower = bound.exclusiveMin !== undefined ? `(${bound.exclusiveMin}` : `[${bound.min}`;
    const upper = bound.exclusiveMax !== undefined ? `${bound.exclusiveMax})` : `${bound.max}]`;
    return `Must be in ${lower}, ${upper}`;
  }
  if (bound.exclusiveMin !== undefined) return `Must be greater than ${bound.exclusiveMin}`;
  if (bound.min !== undefined) return `Must be greater than or equal to ${bound.min}`;
  if (bound.max !== undefined) return `Must be less than or equal to ${bound.max}`;
  return `Must be less than ${bound.exclusiveMax}`;
}

function resolveNumber(
  spec: NumberBound & { optional?: boolean; default?: number; omitDefault?: boolean },
  raw: unknown,
): ResolvedNumber {
  const parsed = parseDouble(raw);
  if (!parsed.ok) return { omit: false, error: "Must be a number" };

  let value: number;
  if (parsed.empty) {
    if (spec.default !== undefined) value = spec.default;
    else if (spec.optional) return { omit: true };
    else return { omit: false, error: "Must be a number" };
  } else {
    value = parsed.value;
  }

  const message = boundsMessage(value, spec);
  if (message) return { omit: false, error: message };
  if (spec.omitDefault && spec.default !== undefined && value === spec.default) return { omit: true };
  return { omit: false, value };
}

function confirmationOf(label: string, duration: number | undefined): string {
  return duration === undefined ? `Applied: ${label}` : `Applied: ${label}, ${duration} s`;
}

/** Build the set-characteristics body for one contingency, or the field errors. */
export function buildContingencyRequest(input: ContingencyRequestInput): ContingencyRequestResult {
  const pattern: ContingencyPatternSpec | undefined = catalog.patterns.find((item) => item.id === input.patternId);
  if (!pattern) return { ok: false, errors: { pattern: "Unknown contingency" } };
  if (!pattern.elementKinds.includes(input.elementKind)) {
    return { ok: false, errors: { pattern: "Not available for this element" } };
  }

  const errors: Record<string, string> = {};
  if (pattern.requiresQueue && !input.hasQueue) errors.pattern = catalog.queueHint;

  const parameters: Record<string, number> = {};
  for (const spec of pattern.parameters) {
    const resolved = resolveNumber(spec, input.values?.[spec.name]);
    if (resolved.error) errors[spec.name] = resolved.error;
    else if (!resolved.omit && resolved.value !== undefined) parameters[spec.name] = resolved.value;
  }

  // A pattern with timing disabled takes effect at once; delay and duration are ignored.
  const timed = pattern.timing !== false;
  const delay = timed ? resolveNumber(catalog.timing.delay, input.delay) : undefined;
  const duration = timed ? resolveNumber(catalog.timing.duration, input.duration) : undefined;
  if (delay?.error) errors.delay = delay.error;
  if (duration?.error) errors.duration = duration.error;
  const sentDuration = duration && !duration.omit ? duration.value : undefined;
  // A part of the contingency with a duration of its own does not outlast it
  for (const spec of pattern.functions ?? []) {
    const part = spec.durationFrom ? parameters[spec.durationFrom] : undefined;
    if (part !== undefined && sentDuration !== undefined && part > sentDuration && !errors[spec.durationFrom!]) {
      errors[spec.durationFrom!] = "Must not exceed the duration";
    }
  }
  if (Object.keys(errors).length > 0) return { ok: false, errors };

  const functions: ContingencyFunctionSpec[] = pattern.functions ?? [
    { functionKey: pattern.functionKey!, pattern: pattern.pattern!, parameters: pattern.parameters.map((spec) => spec.name) },
  ];
  const body: Record<string, unknown> = {};
  for (const spec of functions) {
    if (spec.onlyWhen) {
      const value = parameters[spec.onlyWhen.parameter];
      if (spec.onlyWhen.equals !== undefined && value !== spec.onlyWhen.equals) continue;
      if (spec.onlyWhen.differsFrom !== undefined && value === spec.onlyWhen.differsFrom) continue;
    }
    const fn: Record<string, unknown> = { type: "pattern", pattern: spec.pattern };
    for (const name of spec.parameters ?? []) {
      if (name in parameters) fn[name] = parameters[name];
    }
    if (delay && !delay.omit && delay.value !== undefined) fn.delay = delay.value;
    const own = spec.durationFrom ? parameters[spec.durationFrom] : sentDuration;
    if (own !== undefined) fn.duration = own;
    body[spec.functionKey] = fn;
    if (pattern.alsoDelayWhenQueue && input.hasQueue) body.delay_function = { ...fn };
  }
  return { ok: true, body, confirmation: confirmationOf(pattern.label, sentDuration) };
}
