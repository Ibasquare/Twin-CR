/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Cause, Effect, Exit } from "effect";
import { describe, expect, it } from "vitest";
import {
  buildContingencyRequest,
  buildDirectionRequests,
  contingencyForm,
  destinationChoices,
  formRequestInput,
  requestsAtAction,
  type DirectionRead,
} from "@/features/ifl-diagram/model/contingencyRequest";
import { catalog, contingenciesFor } from "@/features/ifl-diagram/types/contingencyPatterns";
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

describe("contingencies on an element with a backup path", () => {
  // The backup path as the characteristics of the element give it back
  const backup = { switchover: 5, delay_function: { type: "queue", link_rate_bps: 128000 }, drop_function: { type: "fixed", value: false } };
  const backupWithoutLoss = { switchover: 5 };
  const failure = (pattern: string, timing: Record<string, number> = {}) => ({ type: "pattern", pattern, ...timing });

  it("sends a rerouted outage as a failure of the primary alone, with its start and duration, queue or not", () => {
    for (const hasQueue of [true, false]) {
      expect(buildContingencyRequest({
        patternId: "router_outage_rerouted", elementKind: "edge", hasQueue, backup,
        values: { switchover: "8", extra_delay: "0.3", factor: "0.5" }, delay: "2", duration: "60",
      })).toEqual({
        ok: true,
        body: { drop_function: failure("router_failure", { delay: 2, duration: 60 }) },
        confirmation: "Applied: Router outage (traffic rerouted), 60 s",
      });
    }
    // Until cleared, and the fields the backup makes useless are not checked
    expect(buildContingencyRequest({
      patternId: "router_outage_rerouted", elementKind: "edge", hasQueue: false, backup: backupWithoutLoss,
      values: { switchover: "x", factor: "2" },
    })).toEqual({ ok: true, body: { drop_function: failure("router_failure") }, confirmation: "Applied: Router outage (traffic rerouted)" });
  });

  it("sends an outage without a backup path as the same failure on the primary and on the backup, in one command", () => {
    const sent = failure("router_failure", { delay: 5, duration: 30 });
    expect(buildContingencyRequest({
      patternId: "router_outage", elementKind: "edge", hasQueue: true, backup, delay: 5, duration: "30",
    })).toEqual({
      ok: true,
      body: { drop_function: sent, backup: { drop_function: sent } },
      confirmation: "Applied: Router outage (no backup path), 30 s",
    });
  });

  it("does the same for the two outages of a node", () => {
    expect(buildContingencyRequest({ patternId: "node_outage_backup", elementKind: "node", hasQueue: false, backup, duration: 20 }))
      .toEqual({ ok: true, body: { drop_function: failure("node_failure", { duration: 20 }) }, confirmation: "Applied: Node outage (backup takes over), 20 s" });
    expect(buildContingencyRequest({ patternId: "node_outage", elementKind: "node", hasQueue: false, backup }))
      .toEqual({
        ok: true,
        body: { drop_function: failure("node_failure"), backup: { drop_function: failure("node_failure") } },
        confirmation: "Applied: Node outage (no backup)",
      });
  });

  it("builds on an element without a backup the requests of an element that never had one", () => {
    for (const patternId of ["router_outage_rerouted", "router_outage", "clear"]) {
      const input = { patternId, elementKind: "edge" as const, hasQueue: true, values: { factor: "0.5" }, duration: 30 };
      const plain = buildContingencyRequest(input);
      expect(buildContingencyRequest({ ...input, backup: null })).toEqual(plain);
      expect(buildContingencyRequest({ ...input, backup: undefined })).toEqual(plain);
    }
  });

  it("clears the loss of the backup too, whatever the backup had when last read", () => {
    const cleared = { type: "pattern", pattern: "clear" };
    expect(buildContingencyRequest({ patternId: "clear", elementKind: "edge", hasQueue: true, backup })).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: cleared, delay_function: cleared, corruption_functions: [cleared], backup: { drop_function: cleared } },
    });
    // A failure laid on a backup without a loss of its own since the last reading is cleared as well
    for (const had of [backupWithoutLoss, { switchover: 5, drop_function: {} }]) {
      expect(buildContingencyRequest({ patternId: "clear", elementKind: "node", hasQueue: false, backup: had })).toEqual({
        ok: true,
        confirmation: "Applied: Clear contingencies",
        body: { drop_function: cleared, corruption_functions: [cleared], backup: { drop_function: cleared } },
      });
    }
    // No backup: no backup key, which the orchestrator would refuse with the whole command
    expect(buildContingencyRequest({ patternId: "clear", elementKind: "node", hasQueue: false, backup: null })).toEqual({
      ok: true,
      confirmation: "Applied: Clear contingencies",
      body: { drop_function: cleared, corruption_functions: [cleared] },
    });
  });

  it("builds the request of each direction of a link from what that direction has", () => {
    const both = buildDirectionRequests(
      { patternId: "router_outage_rerouted", elementKind: "edge", hasQueue: true, backup, duration: 60 },
      { hasQueue: true, backup: null },
    );
    expect(both).toEqual({
      ok: true,
      body: { drop_function: failure("router_failure", { duration: 60 }) },
      reverseBody: {
        drop_function: failure("router_failure", { duration: 5 }),
        delay_function: { type: "pattern", pattern: "latency", extra_delay: 0.05, duration: 60 },
      },
      confirmation: "Applied: Router outage (traffic rerouted), 60 s",
    });

    const reversed = buildDirectionRequests(
      { patternId: "router_outage", elementKind: "edge", hasQueue: false, backup: null },
      { hasQueue: false, backup },
    );
    expect(reversed).toEqual({
      ok: true,
      body: { drop_function: failure("router_failure") },
      reverseBody: { drop_function: failure("router_failure"), backup: { drop_function: failure("router_failure") } },
      confirmation: "Applied: Router outage (no backup path)",
    });

    const oneWay = buildDirectionRequests({ patternId: "router_outage", elementKind: "edge", hasQueue: false, backup }, null);
    expect(oneWay.ok && oneWay.reverseBody).toBeNull();
  });

  it("says what the opposite direction lacks", () => {
    expect(buildDirectionRequests(
      { patternId: "router_outage_rerouted", elementKind: "edge", hasQueue: false, backup },
      { hasQueue: false, backup: null },
    )).toEqual({ ok: false, errors: { pattern: "Opposite direction: needs a queue on this element" } });

    expect(buildDirectionRequests(
      { patternId: "router_outage_rerouted", elementKind: "edge", hasQueue: false, backup, values: { switchover: "30" }, duration: 20 },
      { hasQueue: true, backup: null },
    )).toEqual({ ok: false, errors: { switchover: "Must not exceed the duration" } });
  });

  it("asks only for the fields that one of the directions uses", () => {
    const names = (form: ReturnType<typeof contingencyForm>) => form?.parameters.map((spec) => spec.name);
    const withBackup = contingencyForm("router_outage_rerouted", [{ hasQueue: true, backup }]);
    expect(names(withBackup)).toEqual([]);
    expect(withBackup?.help).toContain("backup path");
    expect(withBackup?.note).toBeNull();

    const without = contingencyForm("router_outage_rerouted", [{ hasQueue: true, backup: null }]);
    expect(names(without)).toEqual(["switchover", "extra_delay", "factor", "recovery"]);
    expect(without?.help).toBe(catalog.patterns.find((p) => p.id === "router_outage_rerouted")!.help);

    const mixed = contingencyForm("router_outage_rerouted", [{ hasQueue: true, backup }, { hasQueue: true, backup: null }]);
    expect(names(mixed)).toEqual(["switchover", "extra_delay", "factor", "recovery"]);
    expect(mixed?.note).toBe("One direction has a backup path and the other has not: each is sent what it has.");

    expect(contingencyForm("router_outage_rerouted", [{ hasQueue: true, backup }, { hasQueue: false, backup }])?.note).toBeNull();
    expect(contingencyForm("unknown", [{ hasQueue: true, backup }])).toBeNull();
  });
});

describe("requests built from what each direction has at the time of the action", () => {
  const backup = { switchover: 5 };
  const cleared = { type: "pattern", pattern: "clear" };
  const failure = (pattern: string, timing: Record<string, number> = {}) => ({ type: "pattern", pattern, ...timing });
  const read = (hasQueue: boolean, withBackup: Record<string, unknown> | null): DirectionRead => ({ ok: true, has: { hasQueue, backup: withBackup } });
  const unread: DirectionRead = { ok: false, reason: "HTTP 500: no such link" };

  it("sends no backup key to an element whose backup was removed since the card opened", () => {
    // The card opened on an element with a backup; it has none any more
    for (const patternId of ["clear", "router_outage"]) {
      const result = requestsAtAction({ patternId, elementKind: "edge" }, read(false, null), null);
      expect(result.ok).toBe(true);
      if (result.ok) expect(result.body).not.toHaveProperty("backup");
    }
    const node = requestsAtAction({ patternId: "node_outage", elementKind: "node" }, read(false, null), null);
    expect(node).toEqual({ ok: true, body: { drop_function: failure("node_failure") }, reverseBody: null, confirmation: "Applied: Node outage (no backup)", note: null });
  });

  it("sends the backup clear to an element whose backup appeared since the card opened", () => {
    expect(requestsAtAction({ patternId: "clear", elementKind: "node" }, read(false, backup), null)).toEqual({
      ok: true,
      body: { drop_function: cleared, corruption_functions: [cleared], backup: { drop_function: cleared } },
      reverseBody: null,
      confirmation: "Applied: Clear contingencies",
      note: null,
    });
  });

  it("builds each direction of a link from its own fresh reading", () => {
    // This direction has no backup, the opposite one has: the opposite one's backup gets the failure and the clear
    expect(requestsAtAction({ patternId: "router_outage", elementKind: "edge", duration: 20 }, read(false, null), read(false, backup))).toEqual({
      ok: true,
      body: { drop_function: failure("router_failure", { duration: 20 }) },
      reverseBody: { drop_function: failure("router_failure", { duration: 20 }), backup: { drop_function: failure("router_failure", { duration: 20 }) } },
      confirmation: "Applied: Router outage (no backup path), 20 s, both directions",
      note: null,
    });
    expect(requestsAtAction({ patternId: "clear", elementKind: "edge" }, read(false, null), read(false, backup))).toEqual({
      ok: true,
      body: { drop_function: cleared, corruption_functions: [cleared] },
      reverseBody: { drop_function: cleared, corruption_functions: [cleared], backup: { drop_function: cleared } },
      confirmation: "Applied: Clear contingencies, both directions",
      note: null,
    });
    // The mirror case: the opposite direction has none, so it is sent no backup key
    const mirror = requestsAtAction({ patternId: "clear", elementKind: "edge" }, read(false, backup), read(false, null));
    expect(mirror.ok && mirror.reverseBody).toEqual({ drop_function: cleared, corruption_functions: [cleared] });
  });

  it("sends nothing to an opposite direction it could not read, and says so", () => {
    expect(requestsAtAction({ patternId: "clear", elementKind: "edge" }, read(false, backup), unread)).toEqual({
      ok: true,
      body: { drop_function: cleared, corruption_functions: [cleared], backup: { drop_function: cleared } },
      reverseBody: null,
      confirmation: "Applied: Clear contingencies",
      note: "Applied in this direction only. The opposite direction could not be read: HTTP 500: no such link",
    });
  });

  it("sends nothing at all when this element could not be read", () => {
    expect(requestsAtAction({ patternId: "clear", elementKind: "edge" }, unread, read(false, null))).toEqual({
      ok: false,
      message: "Not applied. This element could not be read: HTTP 500: no such link",
    });
    expect(requestsAtAction({ patternId: "node_outage", elementKind: "node" }, unread, null)).toEqual({
      ok: false,
      message: "Not applied. This element could not be read: HTTP 500: no such link",
    });
  });

  it("sends nothing when what a direction has now does not allow the contingency, and says why", () => {
    expect(requestsAtAction({ patternId: "ddos", elementKind: "edge" }, read(true, null), read(false, null))).toEqual({
      ok: false,
      message: "Not applied. Opposite direction: needs a queue on this element",
    });
    expect(requestsAtAction({ patternId: "ddos", elementKind: "edge" }, read(false, null), null)).toEqual({
      ok: false,
      message: "Not applied. Needs a queue on this element",
    });
  });
});

describe("both directions of a link without a backup path", () => {
  // The opposite direction is sent what it has: when the two directions differ, this is not the body of this one
  it("blocks a queue contingency when the opposite direction has no queue", () => {
    for (const patternId of ["ddos", "stall", "router_outage_rerouted"]) {
      const result = buildDirectionRequests({ patternId, elementKind: "edge", hasQueue: true, backup: null, duration: 10 }, { hasQueue: false, backup: null });
      expect(result).toEqual({ ok: false, errors: { pattern: "Opposite direction: needs a queue on this element" } });
    }
  });

  it("clears the delay of the opposite direction exactly when it has a queue", () => {
    const cleared = { type: "pattern", pattern: "clear" };
    const toQueue = buildDirectionRequests({ patternId: "clear", elementKind: "edge", hasQueue: false, backup: null }, { hasQueue: true, backup: null });
    expect(toQueue).toEqual({
      ok: true,
      body: { drop_function: cleared, corruption_functions: [cleared] },
      reverseBody: { drop_function: cleared, delay_function: cleared, corruption_functions: [cleared] },
      confirmation: "Applied: Clear contingencies",
    });
    const toPlain = buildDirectionRequests({ patternId: "clear", elementKind: "edge", hasQueue: true, backup: null }, { hasQueue: false, backup: null });
    expect(toPlain).toEqual({
      ok: true,
      body: { drop_function: cleared, delay_function: cleared, corruption_functions: [cleared] },
      reverseBody: { drop_function: cleared, corruption_functions: [cleared] },
      confirmation: "Applied: Clear contingencies",
    });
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

  it("gives the form on an element with a backup path only fields of the contingency, and no delay pattern", () => {
    const withBackup = catalog.patterns.filter((pattern) => pattern.withBackup);
    expect(withBackup.map((pattern) => pattern.id).sort()).toEqual(["clear", "node_outage", "node_outage_backup", "router_outage", "router_outage_rerouted"]);
    for (const pattern of withBackup) {
      const variant = pattern.withBackup!;
      for (const name of variant.parameters ?? []) expect(pattern.parameters.map((spec) => spec.name)).toContain(name);
      for (const fn of variant.functions) {
        if (pattern.id !== "clear") expect(fn.functionKey).toBe("drop_function");
        for (const name of fn.parameters ?? []) expect(variant.parameters ?? []).toContain(name);
      }
    }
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

describe("forged messages", () => {
  const NODES = ["ARP_1", "SCADA", "substation_1", "substation_2"];
  const entry = () => catalog.patterns.find((pattern) => pattern.id === "forged_messages")!;
  const rateSpec = () => entry().parameters.find((spec) => spec.name === "rate")!;
  const request = (values: Record<string, unknown>, more: Record<string, unknown> = {}) => buildContingencyRequest({
    patternId: "forged_messages", elementKind: "node", hasQueue: false, elementName: "substation_2", nodeNames: NODES,
    values, ...more,
  });
  const errorsOf = (result: ReturnType<typeof buildContingencyRequest>) => (result.ok ? {} : result.errors);

  it("is an entry for nodes only, with a destination, a rate and a credibility, and says what happens to the messages", () => {
    const pattern = entry();
    expect(pattern.label).toBe("Forged messages");
    expect(pattern.elementKinds).toEqual(["node"]);
    expect(pattern.pattern).toBe("forged_messages");
    expect(pattern.functionKey).toBe("corruption_functions");
    expect(pattern.timing).not.toBe(false);
    expect(pattern.withBackup).toBeUndefined();
    expect(pattern.parameters.map((spec) => [spec.name, spec.type])).toEqual([
      ["destination", "node"], ["rate", "double"], ["credibility", "choice"],
    ]);
    expect(pattern.parameters.find((spec) => spec.name === "credibility")).toMatchObject({ default: "non_credible", choices: ["non_credible", "credible"] });
    expect(pattern.help).toContain("did not receive");
    expect(pattern.help).toContain("integrity check");
    expect(pattern.help).toContain("The destination receives none of them: they only load the elements on the way.");
    expect(contingenciesFor("node").map((p) => p.id)).toContain("forged_messages");
    expect(contingenciesFor("edge").map((p) => p.id)).not.toContain("forged_messages");
  });

  it("sends filler messages: one entry of the corruption functions, without a list of messages", () => {
    expect(request({ destination: "SCADA", rate: "2000" }, { delay: 10, duration: 30 })).toEqual({
      ok: true,
      confirmation: "Applied: Forged messages, 30 s",
      body: {
        corruption_functions: [{
          type: "pattern", pattern: "forged_messages", destination: "SCADA", rate: 2000, credibility: "non_credible", delay: 10, duration: 30,
        }],
      },
    });
    const credible = request({ destination: " SCADA ", rate: 0.5, credibility: "credible" });
    expect(credible.ok && credible.body).toEqual({
      corruption_functions: [{ type: "pattern", pattern: "forged_messages", destination: "SCADA", rate: 0.5, credibility: "credible" }],
    });
    expect(credible.ok && credible.confirmation).toBe("Applied: Forged messages");
  });

  it("asks for a rate above 0 and at most the bound of the model, kept in the catalogue alone", () => {
    const max = rateSpec().max!;
    expect(rateSpec().exclusiveMin).toBe(0);
    expect(max).toBeGreaterThan(0);
    expect(max).toBeLessThanOrEqual(20000);
    expect(request({ destination: "SCADA", rate: max }).ok).toBe(true);
    expect(request({ destination: "SCADA", rate: 1e-3 }).ok).toBe(true);
    expect(errorsOf(request({ destination: "SCADA", rate: max + 0.5 }))).toEqual({ rate: `Must be in (0, ${max}]` });
    expect(errorsOf(request({ destination: "SCADA", rate: 0 }))).toEqual({ rate: `Must be in (0, ${max}]` });
    expect(errorsOf(request({ destination: "SCADA", rate: -5 }))).toEqual({ rate: `Must be in (0, ${max}]` });
    expect(errorsOf(request({ destination: "SCADA", rate: "" }))).toEqual({ rate: "Must be a number" });
    expect(errorsOf(request({ destination: "SCADA", rate: "fast" }))).toEqual({ rate: "Must be a number" });
    // A plain decimal number: no other base, no separator
    for (const raw of ["0x10", "0b1", "0o7", "1_000", "1,5", "Infinity", "--1", "1e"]) {
      expect(errorsOf(request({ destination: "SCADA", rate: raw }))).toEqual({ rate: "Must be a number" });
    }
    for (const [raw, value] of [[" 12 ", 12], ["0.5", 0.5], [".5", 0.5], ["5.", 5], ["+3", 3], ["1e3", 1000], ["2.5E-1", 0.25]] as const) {
      const built = request({ destination: "SCADA", rate: raw });
      expect(built.ok && (built.body.corruption_functions as Record<string, unknown>[])[0].rate).toBe(value);
    }
    expect(errorsOf(request({ destination: "SCADA", rate: 10, credibility: "maybe" }))).toEqual({ credibility: "Must be one of non_credible, credible" });
    expect(errorsOf(request({ destination: "SCADA", rate: 10 }, { delay: -1, duration: 0 }))).toEqual({
      delay: "Must be greater than or equal to 0", duration: "Must be greater than 0",
    });
  });

  it("asks for another node of the network as the destination", () => {
    expect(errorsOf(request({ rate: 10 }))).toEqual({ destination: "Must name a node" });
    expect(errorsOf(request({ destination: "  ", rate: 10 }))).toEqual({ destination: "Must name a node" });
    expect(errorsOf(request({ destination: "substation_2", rate: 10 }))).toEqual({ destination: "Must be another node than this one" });
    expect(errorsOf(request({ destination: "scada", rate: 10 }))).toEqual({ destination: "Must be a node of the network" });
    // Without the list of the nodes, not read yet or empty, any other name: the orchestrator checks it
    expect(request({ destination: "scada", rate: 10 }, { nodeNames: null }).ok).toBe(true);
    expect(request({ destination: "scada", rate: 10 }, { nodeNames: [] }).ok).toBe(true);
    expect(request({ destination: "scada", rate: 10 }, { nodeNames: undefined }).ok).toBe(true);
    expect(errorsOf(request({ destination: "substation_2", rate: 10 }, { nodeNames: [] }))).toEqual({ destination: "Must be another node than this one" });
    expect(errorsOf(request({ destination: "", rate: 10 }, { nodeNames: [] }))).toEqual({ destination: "Must name a node" });
    expect(errorsOf(request({ destination: "substation_2", rate: 10 }, { nodeNames: null }))).toEqual({ destination: "Must be another node than this one" });
  });

  it("offers as destinations the nodes of the network except this one", () => {
    expect(destinationChoices(NODES, "substation_2")).toEqual(["ARP_1", "SCADA", "substation_1"]);
    expect(destinationChoices(null, "substation_2")).toEqual([]);
  });

  it("is refused on a link, in one direction or both", () => {
    const onLink = { patternId: "forged_messages", elementKind: "edge" as const, hasQueue: true, values: { destination: "SCADA", rate: 10 } };
    expect(errorsOf(buildContingencyRequest(onLink))).toEqual({ pattern: "Not available for this element" });
    const both = buildDirectionRequests(onLink, { hasQueue: true });
    expect(both.ok ? {} : both.errors).toEqual({ pattern: "Not available for this element" });
  });

  it("is sent the same on a node with a backup path, as the other integrity contingencies are", () => {
    const backup = { switchover: 5, delay_function: { type: "queue", servers: 1 } };
    const without = request({ destination: "SCADA", rate: 10 });
    expect(request({ destination: "SCADA", rate: 10 }, { backup })).toEqual(without);
    const falsified = (more: Record<string, unknown>) =>
      buildContingencyRequest({ patternId: "falsified_bias", elementKind: "node", hasQueue: false, values: { bias: 1 }, ...more });
    expect(falsified({ backup })).toEqual(falsified({}));
    expect(contingencyForm("forged_messages", [{ hasQueue: false, backup }])?.parameters.map((spec) => spec.name)).toEqual(["destination", "rate", "credibility"]);
  });

  it("builds the input of the form with the node, its name and the list of the nodes it read", () => {
    const form = { patternId: "forged_messages", elementKind: "node" as const, elementName: "substation_2", values: { destination: "scada", rate: "10" }, delay: "0", duration: "" };
    expect(formRequestInput(form, NODES)).toEqual({ ...form, nodeNames: NODES });
    expect(formRequestInput(form, null)).toEqual({ ...form, nodeNames: null });
    const built = buildContingencyRequest({ ...formRequestInput(form, NODES), hasQueue: false });
    expect(errorsOf(built)).toEqual({ destination: "Must be a node of the network" });
  });

  it("checks the destination again when applied, against the list it is given then", () => {
    const here: DirectionRead = { ok: true, has: { hasQueue: false } };
    const input = { patternId: "forged_messages", elementKind: "node" as const, values: { destination: "SCADA", rate: 10 }, elementName: "substation_2" };
    expect(requestsAtAction({ ...input, nodeNames: NODES }, here, null)).toMatchObject({ ok: true, confirmation: "Applied: Forged messages" });
    expect(requestsAtAction({ ...input, nodeNames: ["substation_2"] }, here, null)).toEqual({
      ok: false, message: "Not applied. Destination: Must be a node of the network",
    });
  });
});
