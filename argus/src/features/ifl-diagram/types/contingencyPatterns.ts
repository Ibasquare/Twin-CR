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

export interface ContingencyPatternSpec {
  id: string;
  label: string;
  /** One line shown under the selector. */
  help: string;
  pattern: string;
  functionKey: CharacteristicKey;
  elementKinds: ElementKind[];
  requiresQueue?: boolean;
  /** Clear is also sent as a delay function when the element has a queue. */
  alsoDelayWhenQueue?: boolean;
  /** False when the pattern takes effect immediately and has no delay or duration. */
  timing?: boolean;
  parameters: ContingencyParamSpec[];
}

export interface ContingencyCatalog {
  queueHint: string;
  timing: { delay: TimingFieldSpec; duration: TimingFieldSpec };
  patterns: ContingencyPatternSpec[];
}

import catalogJson from "./contingencyPatterns.json";

export const catalog = catalogJson as ContingencyCatalog;

export function contingenciesFor(kind: ElementKind): ContingencyPatternSpec[] {
  return catalog.patterns.filter((pattern) => pattern.elementKinds.includes(kind));
}
