/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

export type ElementKind = "node" | "edge";
export type CharacteristicKey = "delay_function" | "drop_function";

export interface NumberBound {
  min?: number;
  max?: number;
  exclusiveMin?: number;
  exclusiveMax?: number;
}

export interface ContingencyParamSpec extends NumberBound {
  name: string;
  /** Field label; the name with spaces when absent. */
  label?: string;
  type: "double";
  default?: number;
  optional?: boolean;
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
  parameters: ContingencyParamSpec[];
}

export interface ContingencyCatalog {
  queueHint: string;
  bothDirectionsLabel: string;
  timing: { delay: TimingFieldSpec; duration: TimingFieldSpec };
  patterns: ContingencyPatternSpec[];
}

import catalogJson from "./contingencyPatterns.json";

export const catalog = catalogJson as ContingencyCatalog;

export function contingenciesFor(kind: ElementKind): ContingencyPatternSpec[] {
  return catalog.patterns.filter((pattern) => pattern.elementKinds.includes(kind));
}
