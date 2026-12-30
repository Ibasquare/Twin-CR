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
  type ContingencyParamSpec,
  type ContingencyPatternSpec,
  type ElementKind,
  type NumberBound,
} from "../types/contingencyPatterns";

type Json = Record<string, unknown>;

/** What the request for one element, or one direction of a link, depends on. */
export interface DirectionInfo {
  hasQueue: boolean;
  /** The backup path as the characteristics of the element give it back; absent or null when it has none. */
  backup?: Json | null;
}

export interface ContingencyRequestInput extends DirectionInfo {
  patternId: string;
  elementKind: ElementKind;
  /** Raw field values. A missing key uses the default from the catalog. */
  values?: Record<string, unknown>;
  delay?: unknown;
  duration?: unknown;
  /** The name of the element the request goes to, for a field that names another node. */
  elementName?: string;
  /** The nodes of the network, for a field that names one; absent or null when they could not be read. */
  nodeNames?: readonly string[] | null;
}

export type ContingencyRequestResult =
  | { ok: true; body: Record<string, unknown>; confirmation: string }
  | { ok: false; errors: Record<string, string> };

export type DirectionRequestsResult =
  | { ok: true; body: Record<string, unknown>; reverseBody: Record<string, unknown> | null; confirmation: string }
  | { ok: false; errors: Record<string, string> };

export interface ContingencyForm {
  help: string;
  /** The fields that at least one of the elements the request goes to uses, in the order of the catalog. */
  parameters: ContingencyParamSpec[];
  /** Said when the two directions of a link are not sent the same contingency. */
  note: string | null;
}

const MIXED_DIRECTIONS = "One direction has a backup path and the other has not: each is sent what it has.";

function isObject(value: unknown): value is Json {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/** The contingency as it applies to an element with the given backup path, or without one. */
export function variantOf(pattern: ContingencyPatternSpec, backup: Json | null | undefined): ContingencyPatternSpec {
  const variant = pattern.withBackup;
  if (!variant || !isObject(backup)) return pattern;
  const kept = variant.parameters;
  return {
    ...pattern,
    help: variant.help ?? pattern.help,
    pattern: undefined,
    functionKey: undefined,
    functions: variant.functions,
    parameters: kept === undefined ? pattern.parameters : pattern.parameters.filter((spec) => kept.includes(spec.name)),
    requiresQueue: variant.requiresQueue ?? false,
  };
}

/** What the form of a contingency asks for, when it is sent to these elements (one, or both directions of a link). */
export function contingencyForm(patternId: string, directions: DirectionInfo[]): ContingencyForm | null {
  const pattern = catalog.patterns.find((item) => item.id === patternId);
  if (!pattern || directions.length === 0) return null;
  const variants = directions.map((direction) => variantOf(pattern, direction.backup));
  const used = (spec: ContingencyParamSpec) => variants.some((variant) => variant.parameters.some((item) => item.name === spec.name));
  const withBackup = directions.map((direction) => isObject(direction.backup));
  const mixed = pattern.withBackup !== undefined && withBackup.some(Boolean) && !withBackup.every(Boolean);
  return { help: variants[0].help, parameters: pattern.parameters.filter(used), note: mixed ? MIXED_DIRECTIONS : null };
}

interface ResolvedNumber {
  omit: boolean;
  value?: number;
  error?: string;
}

const DECIMAL = /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/;

function parseDouble(raw: unknown): { ok: true; empty: true } | { ok: true; empty: false; value: number } | { ok: false } {
  if (raw === undefined || raw === null) return { ok: true, empty: true };
  if (typeof raw === "number") {
    return Number.isFinite(raw) ? { ok: true, empty: false, value: raw } : { ok: false };
  }
  if (typeof raw === "string") {
    const trimmed = raw.trim();
    if (trimmed === "") return { ok: true, empty: true };
    // A plain decimal number, with an exponent or not: not another base ("0x10"), not a word ("Infinity")
    if (!DECIMAL.test(trimmed)) return { ok: false };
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

interface ResolvedField {
  omit: boolean;
  value?: number | boolean | string | string[];
  error?: string;
}

function textOf(raw: unknown): string {
  return raw === undefined || raw === null ? "" : String(raw).trim();
}

/** The nodes a field that names another node offers: those of the network, without the element itself. */
export function destinationChoices(nodeNames: readonly string[] | null | undefined, elementName: string | undefined): string[] {
  return (nodeNames ?? []).filter((name) => name !== elementName);
}

/** What the form of a contingency holds: the request it builds, before what the element has is read. */
export interface FormValues {
  patternId: string;
  elementKind: ElementKind;
  elementName?: string;
  values: Record<string, unknown>;
  delay: unknown;
  duration: unknown;
}

/** The input of the request of a form, with the nodes of the network it read (null when it could not read them). */
export function formRequestInput(form: FormValues, nodeNames: readonly string[] | null): Omit<ContingencyRequestInput, "hasQueue" | "backup"> {
  return { ...form, nodeNames };
}

/** Where the request goes, for a field that names another node. */
interface FieldContext {
  elementName?: string;
  nodeNames?: readonly string[] | null;
}

/** The value sent for a field, whether it is left out, or what is wrong with it. */
function resolveField(spec: ContingencyParamSpec, raw: unknown, context: FieldContext = {}): ResolvedField {
  if (spec.type === "node") {
    const name = textOf(raw);
    if (name === "") return spec.optional ? { omit: true } : { omit: false, error: "Must name a node" };
    if (name === context.elementName) return { omit: false, error: "Must be another node than this one" };
    // Without the list of the nodes (not read yet, or empty), the orchestrator checks the name
    const known = context.nodeNames ?? [];
    if (known.length > 0 && !known.includes(name)) return { omit: false, error: "Must be a node of the network" };
    return { omit: false, value: name };
  }
  if (spec.type === "boolean") {
    const ticked = raw === true || textOf(raw) === "true";
    return ticked || !spec.optional ? { omit: false, value: ticked } : { omit: true };
  }
  if (spec.type === "choice") {
    const choices = spec.choices ?? [];
    const chosen = textOf(raw) === "" && typeof spec.default === "string" ? spec.default : textOf(raw);
    if (!choices.includes(chosen)) {
      const named = choices.filter((choice) => choice !== "").join(", ");
      return { omit: false, error: `Must be one of ${named}${choices.includes("") ? ", or left empty" : ""}` };
    }
    return chosen === "" ? { omit: true } : { omit: false, value: chosen };
  }
  if (spec.type === "list") {
    const items = (Array.isArray(raw) ? raw.map(textOf) : textOf(raw).split(",").map((item) => item.trim())).filter((item) => item !== "");
    if (items.length === 0) return spec.optional ? { omit: true } : { omit: false, error: "Must name at least one" };
    if (spec.choices && items.some((item) => !spec.choices!.includes(item))) {
      return { omit: false, error: `Must be among ${spec.choices.join(", ")}` };
    }
    return { omit: false, value: items };
  }
  return resolveNumber({ ...spec, default: typeof spec.default === "number" ? spec.default : undefined }, raw);
}

/**
 * Whether the characteristics the element returns change with this body: a delay or drop pattern shows there, an
 * integrity contingency is laid over the corruption functions and leaves them as they are.
 */
export function changesCharacteristics(body: Record<string, unknown>): boolean {
  return "delay_function" in body || "drop_function" in body;
}

function confirmationOf(label: string, duration: number | undefined): string {
  return duration === undefined ? `Applied: ${label}` : `Applied: ${label}, ${duration} s`;
}

/** Build the set-characteristics body for one contingency, or the field errors. */
export function buildContingencyRequest(input: ContingencyRequestInput): ContingencyRequestResult {
  const found: ContingencyPatternSpec | undefined = catalog.patterns.find((item) => item.id === input.patternId);
  if (!found) return { ok: false, errors: { pattern: "Unknown contingency" } };
  const pattern = variantOf(found, input.backup);
  if (!pattern.elementKinds.includes(input.elementKind)) {
    return { ok: false, errors: { pattern: "Not available for this element" } };
  }

  const errors: Record<string, string> = {};
  if (pattern.requiresQueue && !input.hasQueue) errors.pattern = catalog.queueHint;

  const parameters: Record<string, number | boolean | string | string[]> = {};
  for (const spec of pattern.parameters) {
    const resolved = resolveField(spec, input.values?.[spec.name], input);
    if (resolved.error) errors[spec.name] = resolved.error;
    else if (!resolved.omit && resolved.value !== undefined) parameters[spec.name] = resolved.value;
  }
  const numberOf = (name: string | undefined): number | undefined => {
    const value = name === undefined ? undefined : parameters[name];
    return typeof value === "number" ? value : undefined;
  };
  const groupOf = (name: string) => pattern.parameters.find((spec) => spec.name === name)?.group;

  // A pattern with timing disabled takes effect at once; delay and duration are ignored.
  const timed = pattern.timing !== false;
  const delay = timed ? resolveNumber(catalog.timing.delay, input.delay) : undefined;
  const duration = timed ? resolveNumber(catalog.timing.duration, input.duration) : undefined;
  if (delay?.error) errors.delay = delay.error;
  if (duration?.error) errors.duration = duration.error;
  const sentDuration = duration && !duration.omit ? duration.value : undefined;
  // A part of the contingency with a duration of its own does not outlast it
  for (const spec of pattern.functions ?? []) {
    const part = numberOf(spec.durationFrom);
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
      const value = numberOf(spec.onlyWhen.parameter);
      if (spec.onlyWhen.equals !== undefined && value !== spec.onlyWhen.equals) continue;
      if (spec.onlyWhen.differsFrom !== undefined && value === spec.onlyWhen.differsFrom) continue;
    }
    const fn: Record<string, unknown> = { type: "pattern", pattern: spec.pattern };
    for (const name of spec.parameters ?? []) {
      if (!(name in parameters)) continue;
      const group = groupOf(name);
      if (group === undefined) fn[name] = parameters[name];
      else fn[group] = { ...(fn[group] as Record<string, unknown> | undefined), [name]: parameters[name] };
    }
    if (delay && !delay.omit && delay.value !== undefined) fn.delay = delay.value;
    const own = spec.durationFrom ? numberOf(spec.durationFrom) : sentDuration;
    if (own !== undefined) fn.duration = own;
    if (spec.onBackup) {
      // The same keys as on the primary path, inside the backup path of the element
      body.backup = { ...(body.backup as Json | undefined), [spec.functionKey]: fn };
      continue;
    }
    if (spec.functionKey === "corruption_functions") {
      // An entry of the list: laid over the corruption functions of the element, which the list leaves as they are
      body.corruption_functions = [...((body.corruption_functions as unknown[] | undefined) ?? []), fn];
      continue;
    }
    body[spec.functionKey] = fn;
    if (pattern.alsoDelayWhenQueue && input.hasQueue) body.delay_function = { ...fn };
  }
  return { ok: true, body, confirmation: confirmationOf(pattern.label, sentDuration) };
}

/**
 * The request of an element and, for the opposite direction of a link, that of the opposite direction, each built
 * from what its direction has (queue, backup path) with the same fields. `reverse` null: one direction only.
 */
export function buildDirectionRequests(input: ContingencyRequestInput, reverse: DirectionInfo | null): DirectionRequestsResult {
  const forward = buildContingencyRequest(input);
  const opposite = reverse ? buildContingencyRequest({ ...input, hasQueue: reverse.hasQueue, backup: reverse.backup }) : null;
  const errors: Record<string, string> = forward.ok ? {} : { ...forward.errors };
  if (opposite && !opposite.ok) {
    for (const [name, message] of Object.entries(opposite.errors)) {
      if (name in errors) continue;
      errors[name] = name === "pattern" ? `Opposite direction: ${message}` : message;
    }
  }
  if (!forward.ok || (opposite && !opposite.ok)) return { ok: false, errors };
  return { ok: true, body: forward.body, reverseBody: opposite?.ok ? opposite.body : null, confirmation: forward.confirmation };
}

/** What the card read of one direction just before sending: what it has, or why it could not be read. */
export type DirectionRead = { ok: true; has: DirectionInfo } | { ok: false; reason: string };

export type ActionRequests =
  | { ok: true; body: Json; reverseBody: Json | null; confirmation: string; note: string | null }
  | { ok: false; message: string };

function errorsText(errors: Record<string, string>): string {
  const labelOf = (name: string) =>
    catalog.patterns.flatMap((pattern) => pattern.parameters).find((spec) => spec.name === name)?.label ??
    (name === "delay" ? catalog.timing.delay.label : name === "duration" ? catalog.timing.duration.label : name);
  return Object.entries(errors)
    .map(([name, message]) => (name === "pattern" ? message.charAt(0).toUpperCase() + message.slice(1) : `${labelOf(name)}: ${message}`))
    .join("; ");
}

/**
 * The requests of Apply, built from what each direction the command goes to has when the card reads it just before
 * sending, not from what it had when the card opened: a backup removed or added since, or a failure laid on it,
 * changes what the orchestrator accepts. A direction that could not be read is sent nothing: this element, and the
 * command is not sent at all; the opposite direction of a link, and this direction alone is sent, with a note.
 * `reverse` null: one direction only.
 */
export function requestsAtAction(
  input: Omit<ContingencyRequestInput, "hasQueue" | "backup">,
  here: DirectionRead,
  reverse: DirectionRead | null,
): ActionRequests {
  if (!here.ok) return { ok: false, message: `Not applied. This element could not be read: ${here.reason}` };
  const opposite = reverse?.ok ? reverse.has : null;
  const result = buildDirectionRequests({ ...input, ...here.has }, opposite);
  if (!result.ok) return { ok: false, message: `Not applied. ${errorsText(result.errors)}` };
  const note = reverse && !reverse.ok ? `Applied in this direction only. The opposite direction could not be read: ${reverse.reason}` : null;
  return {
    ok: true,
    body: result.body,
    reverseBody: result.reverseBody,
    confirmation: result.reverseBody ? `${result.confirmation}, both directions` : result.confirmation,
    note,
  };
}
