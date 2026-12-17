/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  backupOf,
  characteristicsSaveBody,
  functionEditorMode,
  type CharacteristicsState,
} from "@/features/ifl-diagram/model/characteristicsEdit";

const queue = {
  type: "queue",
  link_rate_bps: 1_000_000,
  background_load: { type: "ramp", start: 0, end: 5, from: 0, to: 1.5 },
};

const pattern = { type: "pattern", pattern: "major_router_failure", duration: 120 };

describe("functionEditorMode", () => {
  it("keeps a schema function with scalar parameters in the form", () => {
    expect(functionEditorMode("delay_function", null)).toBe("form");
    expect(functionEditorMode("delay_function", {})).toBe("form");
    expect(functionEditorMode("delay_function", { type: "fixed", delay: 0.1 })).toBe("form");
    expect(functionEditorMode("delay_function", { type: "gauss", mean: 1, stddev: 0.2 })).toBe("form");
    expect(functionEditorMode("drop_function", { type: "fixed", value: false })).toBe("form");
    expect(functionEditorMode("drop_function", { type: "random", value: "0.2" })).toBe("form");
    expect(functionEditorMode("corruption_function", { type: "NoCorruption", likelihood: 1 })).toBe("form");
    expect(functionEditorMode("delay_function", { type: "fixed" })).toBe("form");
  });

  it("shows read-only JSON when the type or a parameter is outside the simple form", () => {
    expect(functionEditorMode("drop_function", pattern)).toBe("json");
    expect(functionEditorMode("delay_function", queue)).toBe("json");
    expect(functionEditorMode("delay_function", { type: "lognormal", mean: 0.1, stddev: 0.02 })).toBe("json");
    expect(functionEditorMode("delay_function", { type: "fixed", delay: { type: "constant", value: 1 } })).toBe("json");
    expect(functionEditorMode("delay_function", { type: "fixed", delay: 0.1, fifo: true })).toBe("json");
    expect(functionEditorMode("drop_function", { type: "random", value: [0.1, 0.2] })).toBe("json");
    expect(functionEditorMode("corruption_function", { type: "NoCorruption", likelihood: 1, note: "x" })).toBe("json");
    expect(functionEditorMode("delay_function", { delay: { type: "constant", value: 1 } })).toBe("json");
  });
});

describe("characteristicsSaveBody", () => {
  const loaded: CharacteristicsState = {
    delay_function: queue,
    drop_function: pattern,
    corruption_functions: [{ type: "NoCorruption", likelihood: 1 }],
  };

  it("sends nothing when the user has not modified a function", () => {
    expect(characteristicsSaveBody(loaded, {
      delay_function: { background_load: queue.background_load, link_rate_bps: queue.link_rate_bps, type: "queue" },
      drop_function: { duration: 120, pattern: "major_router_failure", type: "pattern" },
      corruption_functions: [{ likelihood: 1, type: "NoCorruption" }],
    })).toEqual({});
  });

  it("sends only the function the user changed", () => {
    const random = { type: "random", value: 0.2 };
    expect(characteristicsSaveBody(loaded, { ...loaded, drop_function: random })).toEqual({
      drop_function: random,
    });
    expect(characteristicsSaveBody(loaded, { ...loaded, delay_function: { type: "fixed", delay: 0.1 } })).toEqual({
      delay_function: { type: "fixed", delay: 0.1 },
    });
    const added = [...loaded.corruption_functions, { type: "ShiftMeasurementCorruption", likelihood: 1, shift_value: 2 }];
    expect(characteristicsSaveBody(loaded, { ...loaded, corruption_functions: added })).toEqual({
      corruption_functions: added,
    });
  });

  it("sends an empty object when the user clears a function", () => {
    expect(characteristicsSaveBody(loaded, { ...loaded, delay_function: null })).toEqual({ delay_function: {} });
    expect(characteristicsSaveBody(loaded, { ...loaded, drop_function: null, delay_function: null })).toEqual({
      delay_function: {},
      drop_function: {},
    });
  });
});

describe("backupOf", () => {
  const backupQueue = { type: "queue", link_rate_bps: 128000, message_size_bytes: 300, propagation_delay: 0.28 };
  const backupLoss = { type: "gilbert_elliott", p_gb: 0.001, p_bg: 0.1 };

  it("is the backup path read back with the characteristics: its switchover and its functions", () => {
    expect(backupOf({ delay_function: queue, backup: { switchover: 5, delay_function: backupQueue, drop_function: backupLoss } }))
      .toEqual({ switchover: 5, delay_function: backupQueue, drop_function: backupLoss });
  });

  it("leaves out a function the backup does not have", () => {
    expect(backupOf({ backup: { switchover: 0 } })).toEqual({ switchover: 0, delay_function: null, drop_function: null });
    expect(backupOf({ backup: { switchover: 2, drop_function: {} } })).toEqual({ switchover: 2, delay_function: null, drop_function: null });
  });

  it("is null on an element without a backup", () => {
    expect(backupOf({ delay_function: queue, drop_function: pattern })).toBeNull();
    expect(backupOf({ backup: null })).toBeNull();
    expect(backupOf({ backup: "none" })).toBeNull();
  });

  it("keeps a switchover that is not a number out of the card", () => {
    expect(backupOf({ backup: { delay_function: backupQueue } })).toEqual({ switchover: null, delay_function: backupQueue, drop_function: null });
  });
});
