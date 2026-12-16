/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Cause, Effect, Exit } from "effect";
import { describe, expect, it } from "vitest";
import { buildContingencyRequest } from "@/features/ifl-diagram/model/contingencyRequest";
import { catalog } from "@/features/ifl-diagram/types/contingencyPatterns";
import { failureText } from "@/services/backend/failureText";
import { HttpError, parseGmError, replyErrorMessage } from "@/services/game-master/error";

const queueMessage = "Pattern 'ddos' needs an element with a \"queue\" delay function";

describe("buildContingencyRequest", () => {
  it("builds each contingency, with defaults and without an empty optional field", () => {
    expect(buildContingencyRequest({
      patternId: "node_outage", elementKind: "node", hasQueue: false, duration: 120,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Node outage (no backup), 120 s",
      body: { drop_function: { type: "pattern", pattern: "node_failure", duration: 120 } },
    });

    expect(buildContingencyRequest({
      patternId: "router_outage", elementKind: "edge", hasQueue: false, delay: 5, duration: "30",
    })).toEqual({
      ok: true,
      confirmation: "Applied: Router outage (no backup path), 30 s",
      body: { drop_function: { type: "pattern", pattern: "router_failure", delay: 5, duration: 30 } },
    });

    expect(buildContingencyRequest({
      patternId: "flapping", elementKind: "node", hasQueue: false,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Unstable equipment (flapping)",
      body: { drop_function: { type: "pattern", pattern: "flapping", mean_up: 20, mean_down: 5 } },
    });

    expect(buildContingencyRequest({
      patternId: "packet_loss", elementKind: "edge", hasQueue: false,
      values: { rate: "0.2", mean_burst: "" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Packet loss",
      body: { drop_function: { type: "pattern", pattern: "packet_loss", rate: 0.2 } },
    });

    expect(buildContingencyRequest({
      patternId: "packet_loss", elementKind: "node", hasQueue: true,
      values: { rate: 1, mean_burst: 3 }, duration: 15,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Packet loss, 15 s",
      body: { drop_function: { type: "pattern", pattern: "packet_loss", rate: 1, mean_burst: 3, duration: 15 } },
    });

    expect(buildContingencyRequest({
      patternId: "ddos", elementKind: "node", hasQueue: true,
    })).toEqual({
      ok: true,
      confirmation: "Applied: DDoS / flood",
      body: { delay_function: { type: "pattern", pattern: "ddos", intensity: 1.5, ramp: 5 } },
    });

    expect(buildContingencyRequest({
      patternId: "degraded_capacity", elementKind: "edge", hasQueue: true,
      values: { factor: "0.1", extra_delay: "" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Degraded capacity",
      body: { delay_function: { type: "pattern", pattern: "degraded_capacity", factor: 0.1 } },
    });

    expect(buildContingencyRequest({
      patternId: "degraded_capacity", elementKind: "edge", hasQueue: true,
      values: { factor: 0.25, extra_delay: 0 },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Degraded capacity",
      body: { delay_function: { type: "pattern", pattern: "degraded_capacity", factor: 0.25, extra_delay: 0 } },
    });

    expect(buildContingencyRequest({
      patternId: "latency", elementKind: "node", hasQueue: true, values: { extra_delay: "0.05" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Added latency",
      body: { delay_function: { type: "pattern", pattern: "latency", extra_delay: 0.05 } },
    });
  });

  it("sends clear as a drop function and in the corruption functions, and also as a delay function when the element has a queue", () => {
    expect(buildContingencyRequest({
      patternId: "clear", elementKind: "edge", hasQueue: false, delay: 0, duration: "",
    })).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: { type: "pattern", pattern: "clear" }, corruption_functions: [{ type: "pattern", pattern: "clear" }] },
    });

    const cleared = { type: "pattern", pattern: "clear" };
    const withWindow = buildContingencyRequest({
      patternId: "clear", elementKind: "node", hasQueue: true, delay: 10, duration: 20,
    });
    expect(withWindow).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: cleared, delay_function: cleared, corruption_functions: [cleared] },
    });
    if (withWindow.ok) {
      expect(withWindow.body.drop_function).not.toHaveProperty("delay");
      expect(withWindow.body.drop_function).not.toHaveProperty("duration");
      expect(withWindow.body.delay_function).not.toHaveProperty("delay");
      expect(withWindow.body.delay_function).not.toHaveProperty("duration");
    }
  });

  it("omits a zero start delay and rejects values outside the catalog bounds", () => {
    const ddos = buildContingencyRequest({
      patternId: "ddos", elementKind: "node", hasQueue: true, delay: "0", duration: "",
    });
    expect(ddos.ok).toBe(true);
    if (ddos.ok) expect(ddos.body.delay_function).not.toHaveProperty("delay");

    expect(buildContingencyRequest({
      patternId: "packet_loss", elementKind: "node", hasQueue: false, values: { rate: "" },
    })).toMatchObject({ ok: false, errors: { rate: "Must be a number" } });

    expect(buildContingencyRequest({
      patternId: "packet_loss", elementKind: "node", hasQueue: false, values: { rate: 0 },
    })).toMatchObject({ ok: false, errors: { rate: "Must be in (0, 1]" } });

    expect(buildContingencyRequest({
      patternId: "packet_loss", elementKind: "node", hasQueue: false, values: { rate: 1.1, mean_burst: 0 },
    })).toMatchObject({
      ok: false,
      errors: { rate: "Must be in (0, 1]", mean_burst: "Must be greater than 0" },
    });

    expect(buildContingencyRequest({
      patternId: "flapping", elementKind: "edge", hasQueue: false, values: { mean_up: 0, mean_down: -1 },
    })).toMatchObject({
      ok: false,
      errors: { mean_up: "Must be greater than 0", mean_down: "Must be greater than 0" },
    });

    expect(buildContingencyRequest({
      patternId: "ddos", elementKind: "node", hasQueue: true, values: { intensity: 0, ramp: -1 },
    })).toMatchObject({
      ok: false,
      errors: { intensity: "Must be greater than 0", ramp: "Must be greater than or equal to 0" },
    });

    expect(buildContingencyRequest({
      patternId: "degraded_capacity", elementKind: "edge", hasQueue: true, values: { factor: "", extra_delay: -0.1 },
    })).toMatchObject({
      ok: false,
      errors: { factor: "Must be a number", extra_delay: "Must be greater than or equal to 0" },
    });

    expect(buildContingencyRequest({
      patternId: "latency", elementKind: "node", hasQueue: true, values: {},
    })).toMatchObject({ ok: false, errors: { extra_delay: "Must be a number" } });

    expect(buildContingencyRequest({
      patternId: "latency", elementKind: "node", hasQueue: true, values: { extra_delay: 0 }, delay: -1, duration: 0,
    })).toMatchObject({
      ok: false,
      errors: {
        delay: "Must be greater than or equal to 0",
        duration: "Must be greater than 0",
      },
    });
  });

  it("sends a rerouted outage as a short loss and a longer delay", () => {
    const result = buildContingencyRequest({
      patternId: "node_outage_backup",
      elementKind: "node",
      hasQueue: true,
      values: { switchover: "5", extra_delay: "0.3" },
      delay: "2",
      duration: "120",
    });
    expect(result).toEqual({
      ok: true,
      body: {
        drop_function: { type: "pattern", pattern: "node_failure", delay: 2, duration: 5 },
        delay_function: { type: "pattern", pattern: "latency", extra_delay: 0.3, delay: 2, duration: 120 },
      },
      confirmation: "Applied: Node outage (backup takes over), 120 s",
    });

    // Until cleared: the loss still ends after the switchover, the delay has no end
    const untilCleared = buildContingencyRequest({
      patternId: "router_outage_rerouted",
      elementKind: "edge",
      hasQueue: true,
    });
    expect(untilCleared).toEqual({
      ok: true,
      body: {
        drop_function: { type: "pattern", pattern: "router_failure", duration: 5 },
        delay_function: { type: "pattern", pattern: "latency", extra_delay: 0.05 },
      },
      confirmation: "Applied: Router outage (traffic rerouted)",
    });
  });

  it("gives the backup path of a rerouted outage a lower capacity when the factor is below 1", () => {
    const slower = buildContingencyRequest({
      patternId: "router_outage_rerouted",
      elementKind: "edge",
      hasQueue: true,
      values: { extra_delay: "0.1", factor: "0.5" },
      duration: "60",
    });
    expect(slower).toEqual({
      ok: true,
      body: {
        drop_function: { type: "pattern", pattern: "router_failure", duration: 5 },
        delay_function: { type: "pattern", pattern: "degraded_capacity", factor: 0.5, extra_delay: 0.1, duration: 60 },
      },
      confirmation: "Applied: Router outage (traffic rerouted), 60 s",
    });

    // A factor of 1 keeps the capacity: only the delay is added
    const sameCapacity = buildContingencyRequest({
      patternId: "router_outage_rerouted",
      elementKind: "edge",
      hasQueue: true,
      values: { factor: "1" },
    });
    expect(sameCapacity.ok && sameCapacity.body.delay_function).toEqual({
      type: "pattern",
      pattern: "latency",
      extra_delay: 0.05,
    });

    const tooHigh = buildContingencyRequest({
      patternId: "router_outage_rerouted",
      elementKind: "edge",
      hasQueue: true,
      values: { factor: "1.5" },
    });
    expect(tooHigh).toEqual({ ok: false, errors: { factor: "Must be in (0, 1]" } });
  });

  it("refuses a rerouted outage without a queue or with a switchover longer than the whole", () => {
    const noQueue = buildContingencyRequest({ patternId: "node_outage_backup", elementKind: "node", hasQueue: false });
    expect(noQueue).toEqual({ ok: false, errors: { pattern: "needs a queue on this element" } });

    const tooLong = buildContingencyRequest({
      patternId: "node_outage_backup",
      elementKind: "node",
      hasQueue: true,
      values: { switchover: "30" },
      duration: "20",
    });
    expect(tooLong).toEqual({ ok: false, errors: { switchover: "Must not exceed the duration" } });
  });

  it("refuses a delay contingency when the loaded delay function is not a queue", () => {
    for (const patternId of ["ddos", "degraded_capacity", "latency"]) {
      const result = buildContingencyRequest({
        patternId, elementKind: "node", hasQueue: false,
        values: patternId === "latency" ? { extra_delay: 1 } : patternId === "degraded_capacity" ? { factor: 0.5 } : {},
      });
      expect(result).toMatchObject({ ok: false, errors: { pattern: catalog.queueHint } });
    }
  });

  it("keeps a delay contingency available on a queue", () => {
    expect(buildContingencyRequest({
      patternId: "ddos", elementKind: "edge", hasQueue: true, values: { intensity: "2", ramp: "0" },
    })).toMatchObject({
      ok: true,
      body: { delay_function: { type: "pattern", pattern: "ddos", intensity: 2, ramp: 0 } },
    });
  });

  it("builds a flood in bursts, with its defaults, and needs a period", () => {
    expect(buildContingencyRequest({
      patternId: "pulsed_flood", elementKind: "edge", hasQueue: true, values: { period: "10" }, duration: 60,
    })).toEqual({
      ok: true,
      confirmation: "Applied: Pulsed flood, 60 s",
      body: {
        delay_function: { type: "pattern", pattern: "pulsed_flood", period: 10, duty: 0.5, intensity: 3, ramp: 0, duration: 60 },
      },
    });

    expect(buildContingencyRequest({
      patternId: "pulsed_flood", elementKind: "node", hasQueue: true,
      values: { period: 4, duty: 0.25, intensity: 5, ramp: 0.5 },
    })).toMatchObject({
      ok: true,
      body: { delay_function: { type: "pattern", pattern: "pulsed_flood", period: 4, duty: 0.25, intensity: 5, ramp: 0.5 } },
    });

    expect(buildContingencyRequest({
      patternId: "pulsed_flood", elementKind: "node", hasQueue: true, values: { duty: 1, intensity: 0, ramp: -1 },
    })).toEqual({
      ok: false,
      errors: {
        period: "Must be a number",
        duty: "Must be in (0, 1)",
        intensity: "Must be greater than 0",
        ramp: "Must be greater than or equal to 0",
      },
    });
  });

  it("builds a stall, whose duration is that of the contingency", () => {
    expect(buildContingencyRequest({
      patternId: "stall", elementKind: "edge", hasQueue: true, delay: 2, duration: "10",
    })).toEqual({
      ok: true,
      confirmation: "Applied: Interruption with buffering (stall), 10 s",
      body: { delay_function: { type: "pattern", pattern: "stall", delay: 2, duration: 10 } },
    });
  });

  it("builds an outage on a schedule, with or without a number of cycles", () => {
    expect(buildContingencyRequest({
      patternId: "periodic_outage", elementKind: "node", hasQueue: false, values: { down: "2", period: "10", cycles: "" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Outage on a schedule",
      body: { drop_function: { type: "pattern", pattern: "periodic_outage", down: 2, period: 10 } },
    });

    expect(buildContingencyRequest({
      patternId: "periodic_outage", elementKind: "edge", hasQueue: false, values: { down: 0.5, period: 30, cycles: 4 }, delay: 5,
    })).toMatchObject({
      ok: true,
      body: { drop_function: { type: "pattern", pattern: "periodic_outage", down: 0.5, period: 30, cycles: 4, delay: 5 } },
    });

    expect(buildContingencyRequest({
      patternId: "periodic_outage", elementKind: "edge", hasQueue: false, values: { down: 0, cycles: 0 },
    })).toEqual({
      ok: false,
      errors: {
        down: "Must be greater than 0",
        period: "Must be a number",
        cycles: "Must be greater than or equal to 1",
      },
    });
  });

  it("sends a recovery with the delay patterns that take one, and only when it is filled in", () => {
    expect(buildContingencyRequest({
      patternId: "degraded_capacity", elementKind: "edge", hasQueue: true,
      values: { factor: 0.1, recovery: "20" }, duration: 30,
    })).toMatchObject({
      ok: true,
      body: { delay_function: { type: "pattern", pattern: "degraded_capacity", factor: 0.1, recovery: 20, duration: 30 } },
    });

    expect(buildContingencyRequest({
      patternId: "ddos", elementKind: "node", hasQueue: true, values: { recovery: 15 }, duration: 60,
    })).toMatchObject({
      ok: true,
      body: { delay_function: { type: "pattern", pattern: "ddos", intensity: 1.5, ramp: 5, recovery: 15, duration: 60 } },
    });

    expect(buildContingencyRequest({
      patternId: "latency", elementKind: "node", hasQueue: true, values: { extra_delay: 0.2, recovery: 5 }, duration: 10,
    })).toMatchObject({
      ok: true,
      body: { delay_function: { type: "pattern", pattern: "latency", extra_delay: 0.2, recovery: 5, duration: 10 } },
    });

    // The rerouted outages pass it to their delay pattern, whichever it is
    const rerouted = buildContingencyRequest({
      patternId: "router_outage_rerouted", elementKind: "edge", hasQueue: true,
      values: { factor: "0.5", recovery: "30" }, duration: "60",
    });
    expect(rerouted.ok && rerouted.body).toEqual({
      drop_function: { type: "pattern", pattern: "router_failure", duration: 5 },
      delay_function: { type: "pattern", pattern: "degraded_capacity", factor: 0.5, extra_delay: 0.05, recovery: 30, duration: 60 },
    });
    const backup = buildContingencyRequest({
      patternId: "node_outage_backup", elementKind: "node", hasQueue: true, values: { recovery: 8 }, duration: 60,
    });
    expect(backup.ok && backup.body.delay_function).toEqual({
      type: "pattern", pattern: "latency", extra_delay: 0.05, recovery: 8, duration: 60,
    });

    const empty = buildContingencyRequest({
      patternId: "latency", elementKind: "node", hasQueue: true, values: { extra_delay: 0.2, recovery: "" },
    });
    expect(empty.ok && empty.body.delay_function).not.toHaveProperty("recovery");

    expect(buildContingencyRequest({
      patternId: "ddos", elementKind: "node", hasQueue: true, values: { recovery: -1 }, duration: 60,
    })).toMatchObject({ ok: false, errors: { recovery: "Must be greater than or equal to 0" } });
  });

  it("refuses the new delay contingencies on an element without a queue", () => {
    for (const patternId of ["pulsed_flood", "stall"]) {
      const result = buildContingencyRequest({
        patternId, elementKind: "edge", hasQueue: false, values: { period: 10 }, duration: 10,
      });
      expect(result).toMatchObject({ ok: false, errors: { pattern: catalog.queueHint } });
    }
  });

  it("builds a selective loss from the selectors that are filled in", () => {
    expect(buildContingencyRequest({
      patternId: "selective_loss", elementKind: "edge", hasQueue: false, duration: 60,
      values: { topics: "substation_1, PL*", signals: "", kinds: "control", share: "", per: "", rate: "" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Selective loss, 60 s",
      body: { drop_function: { type: "pattern", pattern: "selective_loss", topics: ["substation_1", "PL*"], kinds: ["control"], duration: 60 } },
    });

    expect(buildContingencyRequest({
      patternId: "selective_loss", elementKind: "node", hasQueue: true,
      values: { share: "0.3", per: "signal", rate: "0.5" },
    })).toEqual({
      ok: true,
      confirmation: "Applied: Selective loss",
      body: { drop_function: { type: "pattern", pattern: "selective_loss", share: 0.3, per: "signal", rate: 0.5 } },
    });

    // The commands of a share of the substations: by their destination, since their topic is their sender
    expect(buildContingencyRequest({
      patternId: "selective_loss", elementKind: "node", hasQueue: false, duration: 30,
      values: { destinations: "substation_1, substation_2", kinds: "control", share: "0.5", per: "destination" },
    })).toMatchObject({
      ok: true,
      body: { drop_function: { pattern: "selective_loss", destinations: ["substation_1", "substation_2"], kinds: ["control"], share: 0.5, per: "destination" } },
    });

    expect(buildContingencyRequest({
      patternId: "selective_loss", elementKind: "edge", hasQueue: false, values: { kinds: "command" },
    })).toMatchObject({ ok: false });
  });
});

describe("catalog of contingencies", () => {
  it("gives every entry a distinct id, a help line and the kinds of element it applies to", () => {
    const ids = catalog.patterns.map((pattern) => pattern.id);
    expect(new Set(ids).size).toBe(ids.length);
    for (const pattern of catalog.patterns) {
      expect(pattern.help.length).toBeGreaterThan(0);
      expect(pattern.elementKinds.length).toBeGreaterThan(0);
      // a delay pattern acts on a queue
      const keys = pattern.functions?.map((fn) => fn.functionKey) ?? [pattern.functionKey];
      if (pattern.id !== "clear" && keys.includes("delay_function")) expect(pattern.requiresQueue).toBe(true);
      // every parameter a function names exists
      for (const fn of pattern.functions ?? []) {
        for (const name of fn.parameters ?? []) expect(pattern.parameters.map((spec) => spec.name)).toContain(name);
      }
    }
    expect(ids).toEqual(expect.arrayContaining(["pulsed_flood", "stall", "periodic_outage"]));
  });
});

describe("reply carried by a refused characteristics command", () => {
  it("keeps the orchestrator status text", () => {
    const parsed = parseGmError({
      _tag: "ApiError",
      message: { status: 500, body: { status: queueMessage } },
    });
    expect(parsed).toBeInstanceOf(HttpError);
    expect(replyErrorMessage({ body: { status: queueMessage } }, undefined)).toBe(queueMessage);
    if (!(parsed instanceof HttpError)) return;
    expect(parsed.message).toBe(queueMessage);

    const exit = Effect.runSyncExit(Effect.fail(parsed).pipe(Effect.orDie));
    expect(Exit.isFailure(exit)).toBe(true);
    if (Exit.isFailure(exit)) {
      expect(failureText(exit.cause)).toBe(queueMessage);
      expect(Cause.pretty(exit.cause)).toContain(queueMessage);
    }
  });
});
