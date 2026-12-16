/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import { buildContingencyRequest, changesCharacteristics } from "@/features/ifl-diagram/model/contingencyRequest";
import { catalog, contingenciesFor } from "@/features/ifl-diagram/types/contingencyPatterns";

const integrityIds = [
  "falsified_bias",
  "falsified_gain",
  "falsified_value",
  "frozen_values",
  "replayed_values",
  "sensor_drift",
  "noisy_values",
  "wrong_states",
  "invalid_states",
  "bad_quality",
];

describe("integrity contingencies of the catalog", () => {
  it("offers them on nodes and on links, with or without a queue", () => {
    for (const kind of ["node", "edge"] as const) {
      const offered = contingenciesFor(kind).map((pattern) => pattern.id);
      expect(offered).toEqual(expect.arrayContaining(integrityIds));
    }
    for (const id of integrityIds) {
      const pattern = catalog.patterns.find((item) => item.id === id);
      expect(pattern?.functionKey).toBe("corruption_functions");
      expect(pattern?.requiresQueue).toBeFalsy();
      // the selection of the signals is offered by every one of them
      expect(pattern?.parameters.map((spec) => spec.name)).toEqual(expect.arrayContaining(["signals", "kinds", "share"]));
    }
  });

  it("sends each one as a pattern in the list of corruption functions", () => {
    expect(buildContingencyRequest({
      patternId: "falsified_bias", elementKind: "edge", hasQueue: false, values: { bias: "0.5" }, duration: 60,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Falsified values (bias), 60 s",
      body: { corruption_functions: [{ type: "pattern", pattern: "falsified_values", bias: 0.5, duration: 60 }] },
    });

    expect(buildContingencyRequest({
      patternId: "falsified_bias", elementKind: "node", hasQueue: true, values: { bias: -0.02, relative: "true" }, delay: 5,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Falsified values (bias)",
      body: { corruption_functions: [{ type: "pattern", pattern: "falsified_values", bias: -0.02, relative: true, delay: 5 }] },
    });

    expect(buildContingencyRequest({
      patternId: "falsified_gain", elementKind: "edge", hasQueue: false, values: { gain: "1.05" },
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ type: "pattern", pattern: "falsified_values", gain: 1.05 }] },
    });

    expect(buildContingencyRequest({
      patternId: "falsified_value", elementKind: "edge", hasQueue: false, values: { value: "0" },
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ type: "pattern", pattern: "falsified_values", value: 0 }] },
    });

    expect(buildContingencyRequest({
      patternId: "frozen_values", elementKind: "edge", hasQueue: false, duration: "120",
    })).toEqual({
      ok: true,
      confirmation: "Applied: Frozen values, 120 s",
      body: { corruption_functions: [{ type: "pattern", pattern: "frozen_values", duration: 120 }] },
    });

    expect(buildContingencyRequest({
      patternId: "replayed_values", elementKind: "node", hasQueue: false, duration: 300,
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ type: "pattern", pattern: "replayed_values", record: 10, duration: 300 }] },
    });

    expect(buildContingencyRequest({
      patternId: "sensor_drift", elementKind: "edge", hasQueue: false, values: { rate: "0.002", cap: "0.05", relative: true },
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ type: "pattern", pattern: "sensor_drift", rate: 0.002, cap: 0.05, relative: true }] },
    });

    expect(buildContingencyRequest({
      patternId: "noisy_values", elementKind: "edge", hasQueue: false, values: { stddev: 0.5, relative: false },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Noisy values",
      body: { corruption_functions: [{ type: "pattern", pattern: "noisy_values", stddev: 0.5 }] },
    });

    expect(buildContingencyRequest({
      patternId: "wrong_states", elementKind: "edge", hasQueue: false,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Wrong states",
      body: { corruption_functions: [{ type: "pattern", pattern: "wrong_states" }] },
    });

    expect(buildContingencyRequest({
      patternId: "bad_quality", elementKind: "edge", hasQueue: false,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Bad quality",
      body: { corruption_functions: [{ type: "pattern", pattern: "bad_quality", validity: "invalid" }] },
    });

    expect(buildContingencyRequest({
      patternId: "bad_quality", elementKind: "edge", hasQueue: false, values: { validity: "questionable" },
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ type: "pattern", pattern: "bad_quality", validity: "questionable" }] },
    });
  });

  it("sends the selection as lists and the check as an object, and leaves out what is empty", () => {
    expect(buildContingencyRequest({
      patternId: "falsified_gain", elementKind: "edge", hasQueue: false,
      values: {
        gain: 1.01, signals: " NETWORK_B1_U_value, NETWORK_B2_* ,", kinds: "analogue,control", share: "0.5",
        credibility: "non_credible", rel_tolerance: "0.03", abs_tolerance: "", max_rate: "", min: "", max: "",
      },
      duration: 30,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Falsified values (gain), 30 s",
      body: {
        corruption_functions: [{
          type: "pattern", pattern: "falsified_values", gain: 1.01,
          signals: ["NETWORK_B1_U_value", "NETWORK_B2_*"], kinds: ["analogue", "control"], share: 0.5,
          credibility: "non_credible", plausibility: { rel_tolerance: 0.03 },
          duration: 30,
        }],
      },
    });

    // A state that travels as a real number: the kind, the signals and both bounds of the positions
    expect(buildContingencyRequest({
      patternId: "wrong_states", elementKind: "edge", hasQueue: false,
      values: { kinds: "analogue", signals: "NETWORK_G1_breaker_state_value", min: 1, max: 2, credibility: "" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Wrong states",
      body: {
        corruption_functions: [{
          type: "pattern", pattern: "wrong_states",
          signals: ["NETWORK_G1_breaker_state_value"], kinds: ["analogue"], plausibility: { min: 1, max: 2 },
        }],
      },
    });

    // A position that does not exist: the same pattern, non-credible, with the valid positions and, or not, the one shown
    expect(buildContingencyRequest({
      patternId: "invalid_states", elementKind: "edge", hasQueue: false,
      values: { value: "3", kinds: "analogue", signals: "NETWORK_G1_breaker_state_value", min: "1", max: "2" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Invalid states",
      body: {
        corruption_functions: [{
          type: "pattern", pattern: "wrong_states", credibility: "non_credible", plausibility: { min: 1, max: 2 }, value: 3,
          signals: ["NETWORK_G1_breaker_state_value"], kinds: ["analogue"],
        }],
      },
    });
    expect(buildContingencyRequest({
      patternId: "invalid_states", elementKind: "edge", hasQueue: false, values: { min: 0, max: 3 },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Invalid states",
      body: { corruption_functions: [{ type: "pattern", pattern: "wrong_states", credibility: "non_credible", plausibility: { min: 0, max: 3 } }] },
    });
    expect(buildContingencyRequest({
      patternId: "invalid_states", elementKind: "edge", hasQueue: false,
    })).toEqual({ ok: false, errors: { min: "Must be a number", max: "Must be a number" } });
  });

  it("refuses a field that is missing, out of its bounds or not among its choices", () => {
    expect(buildContingencyRequest({
      patternId: "falsified_bias", elementKind: "edge", hasQueue: false,
    })).toEqual({ ok: false, errors: { bias: "Must be a number" } });

    expect(buildContingencyRequest({
      patternId: "noisy_values", elementKind: "edge", hasQueue: false,
      values: { stddev: -1, share: 1.5, kinds: "analogue, digital", abs_tolerance: -0.1 },
    })).toEqual({
      ok: false,
      errors: {
        stddev: "Must be greater than or equal to 0",
        share: "Must be in (0, 1]",
        kinds: "Must be among analogue, status, control",
        abs_tolerance: "Must be greater than or equal to 0",
      },
    });

    expect(buildContingencyRequest({
      patternId: "replayed_values", elementKind: "edge", hasQueue: false, values: { record: 0 },
    })).toEqual({ ok: false, errors: { record: "Must be greater than 0" } });

    expect(buildContingencyRequest({
      patternId: "bad_quality", elementKind: "edge", hasQueue: false, values: { validity: "bad" },
    })).toEqual({ ok: false, errors: { validity: "Must be one of invalid, questionable" } });

    // A frozen or replayed value was true: only "credible" is offered
    expect(buildContingencyRequest({
      patternId: "frozen_values", elementKind: "edge", hasQueue: false, values: { credibility: "non_credible" },
    })).toEqual({ ok: false, errors: { credibility: "Must be one of credible, or left empty" } });
    expect(buildContingencyRequest({
      patternId: "frozen_values", elementKind: "edge", hasQueue: false, values: { credibility: "credible", abs_tolerance: 0.5 },
    })).toMatchObject({
      ok: true,
      body: { corruption_functions: [{ pattern: "frozen_values", credibility: "credible", plausibility: { abs_tolerance: 0.5 } }] },
    });
  });

  it("clears them with the other contingencies of the element", () => {
    const cleared = { type: "pattern", pattern: "clear" };
    expect(buildContingencyRequest({
      patternId: "clear", elementKind: "edge", hasQueue: false,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: cleared, corruption_functions: [cleared] },
    });
    expect(buildContingencyRequest({
      patternId: "clear", elementKind: "node", hasQueue: true,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: cleared, delay_function: cleared, corruption_functions: [cleared] },
    });
  });

  it("knows that an integrity contingency leaves the characteristics of the element as they are", () => {
    const integrity = buildContingencyRequest({ patternId: "frozen_values", elementKind: "edge", hasQueue: false });
    expect(integrity.ok && changesCharacteristics(integrity.body)).toBe(false);
    const outage = buildContingencyRequest({ patternId: "router_outage", elementKind: "edge", hasQueue: false });
    expect(outage.ok && changesCharacteristics(outage.body)).toBe(true);
    const flood = buildContingencyRequest({ patternId: "ddos", elementKind: "edge", hasQueue: true });
    expect(flood.ok && changesCharacteristics(flood.body)).toBe(true);
  });
});
