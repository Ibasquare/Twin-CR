/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

export type ElementKind = "node" | "edge";
/** A delay or drop pattern replaces the function sent under its key; an integrity pattern is an entry of a list. */
export type CharacteristicKey = "delay_function" | "drop_function" | "corruption_functions";

export interface NumberBound {
  min?: number;
  max?: number;
  exclusiveMin?: number;
  exclusiveMax?: number;
}

/**
 * A field of a contingency. "double": a number within the bounds. "boolean": a tick box, sent when ticked.
 * "choice": one of `choices`. "list": texts separated by commas, each one of `choices` when they are given.
 */
export interface ContingencyParamSpec extends NumberBound {
  name: string;
  /** Field label; the name with spaces when absent. */
  label?: string;
  type: "double" | "boolean" | "choice" | "list";
  default?: number | string;
  optional?: boolean;
  /** Values of a choice ("" stands for a field left empty), or values allowed in a list. */
  choices?: string[];
  /** What the selector shows for each choice, in the same order. */
  choiceLabels?: string[];
  /** The value is sent inside this object of the pattern (the plausibility check), not at its top level. */
  group?: string;
  /** What an empty field stands for. */
  placeholder?: string;
}

export interface TimingFieldSpec extends NumberBound {
  name: string;
  label: string;
  type: "double";
  default?: number;
  optional?: boolean;
  omitDefault?: boolean;
}

/** One pattern of a contingency made of several, e.g. a short outage followed by a longer delay. */
export interface ContingencyFunctionSpec {
  functionKey: CharacteristicKey;
  pattern: string;
  /** Names of the parameters sent with this pattern. None when absent. */
  parameters?: string[];
  /** Parameter whose value is the duration of this pattern, in place of the common duration. */
  durationFrom?: string;
  /** The pattern is sent only when this parameter has the value (`equals`) or another one (`differsFrom`). */
  onlyWhen?: { parameter: string; equals?: number; differsFrom?: number };
  /** The pattern is sent to the backup path of the element, under `"backup"`, not to its primary path. */
  onBackup?: boolean;
  /** The pattern is sent only when the backup path of the element has this function. */
  onlyWhenBackupHas?: "delay_function" | "drop_function";
}

/**
 * What a contingency becomes on an element with a backup path: a failure of the primary path is then a rerouted
 * outage, which the element models itself, so the form asks for less.
 */
export interface BackupVariantSpec {
  /** One line shown under the selector, in place of the contingency's. */
  help?: string;
  /** Names of the fields kept; all of them when absent. */
  parameters?: string[];
  functions: ContingencyFunctionSpec[];
  /** Whether the element must have a queue; false when absent. */
  requiresQueue?: boolean;
}

export interface ContingencyPatternSpec {
  id: string;
  label: string;
  /** One line shown under the selector. */
  help: string;
  /** Single pattern, sent with every parameter. Absent when `functions` lists several. */
  pattern?: string;
  functionKey?: CharacteristicKey;
  functions?: ContingencyFunctionSpec[];
  elementKinds: ElementKind[];
  requiresQueue?: boolean;
  /** On a link: whether "both directions" is ticked when the contingency is chosen. */
  bothDirections?: boolean;
  /** Clear is also sent as a delay function when the element has a queue. */
  alsoDelayWhenQueue?: boolean;
  /** False when the pattern takes effect immediately and has no delay or duration. */
  timing?: boolean;
  /** Its own fields, followed by those of its `parameterSets`. */
  parameters: ContingencyParamSpec[];
  /** Names of the sets of fields, shared between contingencies, that follow its own. */
  parameterSets?: string[];
  /** What it becomes on an element with a backup path; the same as without when absent. */
  withBackup?: BackupVariantSpec;
}

export interface ContingencyCatalog {
  queueHint: string;
  bothDirectionsLabel: string;
  timing: { delay: TimingFieldSpec; duration: TimingFieldSpec };
  /** Fields that several contingencies take: the selection of the signals, the credibility, the plausibility check. */
  parameterSets: Record<string, ContingencyParamSpec[]>;
  patterns: ContingencyPatternSpec[];
}

import catalogJson from "./contingencyPatterns.json";

const written = catalogJson as ContingencyCatalog;

/** The catalog, each contingency with the fields of its sets after its own. */
export const catalog: ContingencyCatalog = {
  ...written,
  patterns: written.patterns.map((pattern) => ({
    ...pattern,
    parameters: [...pattern.parameters, ...(pattern.parameterSets ?? []).flatMap((name) => written.parameterSets[name] ?? [])],
  })),
};

export function contingenciesFor(kind: ElementKind): ContingencyPatternSpec[] {
  return catalog.patterns.filter((pattern) => pattern.elementKinds.includes(kind));
}
