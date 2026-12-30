/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  backupLine,
  contingenciesOf,
  formatDuration,
  heldLine,
  markOf,
  stateLines,
  type ElementState,
} from "@/features/ifl-diagram/model/elementState";

// Replies of an orchestrator on the 4Bus example, read while the contingencies named in each were in force.

/** Link under a flood and a stall sent together. */
const STALLED_LINK: ElementState = {
  available: true,
  delay_function: {
    background_backlog_seconds: 0.4801604703636214,
    busy_until: 2049.826462519559,
    dropped: 511,
    live_changes: 4,
    mode: "simulated",
    patterns: [
      { from: 2019.079390227489, pattern: "ddos", to: 2059.079390227489 },
      { from: 2019.079390227489, pattern: "stall", to: 2049.079390227489 },
    ],
    paused_until: 2049.079390227489,
    served: 108837,
    servers: 1,
    utilisation: 0.22641318992469556,
  },
  drop_function: {
    functions: [
      { next_transition: 19080.987773435976, state: "good", stationary_loss_probability: 1.753678966005609e-05 },
      { availability: 0.9999997985507653, next_transition: 1054984499.6244051, state: "up" },
    ],
  },
};

/** Node under a failure of 30 s. */
const FAILED_NODE: ElementState = {
  available: false,
  delay_function: { busy_until: null, dropped: 0, mode: "steady_state", served: 80563, servers: 1, utilisation: 0.006743418578788652 },
  drop_function: {
    base: { availability: 0.9996710173561064, next_transition: 5151832.208733687, state: "up" },
    from: 2020.0495532624197,
    pattern: "failure",
    to: 2050.04955326242,
  },
};

/** Link with a falsification without an end and a freeze that starts 5 s after the reading. */
const FALSIFIED_LINK: ElementState = {
  available: true,
  delay_function: { busy_until: null, dropped: 0, mode: "steady_state", served: 38456, servers: 1, utilisation: 3.041499865577792e-05 },
  drop_function: {},
  integrity_contingencies: [
    { active: true, corrupted: 4, effect: "bias", from: 2020.0495532624197, kinds: ["analogue"], pattern: "falsified_values" },
    { active: false, corrupted: 0, effect: "frozen", from: 2030.0495532624197, kinds: ["analogue", "status"], pattern: "frozen_values", signals: 0, to: 2055.04955326242 },
  ],
};

/** Link with a packet loss laid over its loss processes, and added latency. */
const LOSSY_LINK: ElementState = {
  available: true,
  delay_function: {
    background_backlog_seconds: 0.0,
    busy_until: null,
    dropped: 0,
    live_changes: 5,
    mode: "simulated",
    patterns: [{ from: 2020.0495532624197, pattern: "latency", to: 2045.0495532624197 }],
    served: 80560,
    servers: 1,
    utilisation: 0.16800166462014146,
  },
  drop_function: {
    base: {
      functions: [
        { next_transition: 4844.611722884773, state: "good", stationary_loss_probability: 0.00011580618628668642 },
        { availability: 0.9999995394065581, next_transition: 17510495.363845598, state: "up" },
      ],
    },
    from: 2020.0495532624197,
    pattern: "packet_loss",
    to: 2045.0495532624197,
  },
};

const QUIET_LINK: ElementState = { available: true };

const TIME = 2025.0010344242726;

describe("contingencies of an element state", () => {
  it("lists the patterns of the queue with their time left", () => {
    expect(contingenciesOf(STALLED_LINK, TIME)).toEqual([
      { name: "ddos", detail: null, inForce: true, startsIn: null, endsIn: expect.closeTo(34.08, 2) },
      { name: "stall", detail: null, inForce: true, startsIn: null, endsIn: expect.closeTo(24.08, 2) },
    ]);
  });

  it("finds a drop pattern laid over a function, and none in the function under it", () => {
    expect(contingenciesOf(FAILED_NODE, TIME)).toEqual([
      { name: "failure", detail: null, inForce: true, startsIn: null, endsIn: expect.closeTo(25.05, 2) },
    ]);
  });

  it("lists the queue patterns before the drop pattern", () => {
    expect(contingenciesOf(LOSSY_LINK, TIME).map((c) => c.name)).toEqual(["latency", "packet_loss"]);
  });

  it("gives an integrity contingency its effect and its count, and no end when it has none", () => {
    const [falsified, frozen] = contingenciesOf(FALSIFIED_LINK, TIME);
    expect(falsified).toEqual({
      name: "falsified_values", detail: "bias, 4 values changed", inForce: true, startsIn: null, endsIn: null,
    });
    expect(frozen).toEqual({
      name: "frozen_values", detail: "frozen, 0 values changed", inForce: false,
      startsIn: expect.closeTo(5.05, 2), endsIn: expect.closeTo(30.05, 2),
    });
  });

  it("leaves out a contingency whose window is over", () => {
    expect(contingenciesOf(STALLED_LINK, 2055).map((c) => c.name)).toEqual(["ddos"]);
    expect(contingenciesOf(STALLED_LINK, 2060)).toEqual([]);
  });

  it("finds a drop pattern inside a combined function", () => {
    const state: ElementState = {
      available: true,
      drop_function: { functions: [{ state: "good" }, { pattern: "flapping", from: 10, to: 40, base: {} }] },
    };
    expect(contingenciesOf(state, 20).map((c) => c.name)).toEqual(["flapping"]);
  });

  it("says what a selective loss selected and lost", () => {
    const state: ElementState = {
      available: true,
      drop_function: {
        pattern: "selective_loss", from: 10, to: 70,
        overlay: { kinds: ["control"], selected: 1200, lost: 1200 },
      },
    };
    expect(contingenciesOf(state, 20)).toEqual([
      { name: "selective_loss", detail: "1,200 messages selected, 1,200 lost", inForce: true, startsIn: null, endsIn: 50 },
    ]);
  });

  it("finds a drop pattern under another pattern", () => {
    const state: ElementState = {
      available: false,
      drop_function: { pattern: "failure", from: 15, to: 25, base: { pattern: "packet_loss", from: 10, to: 40, base: {} } },
    };
    expect(contingenciesOf(state, 20).map((c) => c.name)).toEqual(["failure", "packet_loss"]);
  });

  it("has none on an element without a function", () => {
    expect(contingenciesOf(QUIET_LINK, TIME)).toEqual([]);
  });
});

describe("mark of an element on the diagram", () => {
  it("is 'out' while the element is out of service", () => {
    expect(markOf(FAILED_NODE, TIME)).toBe("out");
  });

  it("is 'contingency' while one is in force on an element in service", () => {
    expect(markOf(STALLED_LINK, TIME)).toBe("contingency");
    expect(markOf(FALSIFIED_LINK, TIME)).toBe("contingency");
    expect(markOf(LOSSY_LINK, TIME)).toBe("contingency");
  });

  it("is 'none' for a contingency that has not started", () => {
    const later: ElementState = { available: true, integrity_contingencies: [FALSIFIED_LINK.integrity_contingencies![1]] };
    expect(markOf(later, TIME)).toBe("none");
  });

  it("is 'none' on a quiet element, and on one that only has loss processes", () => {
    expect(markOf(QUIET_LINK, TIME)).toBe("none");
    expect(markOf({ available: true, drop_function: STALLED_LINK.drop_function }, TIME)).toBe("none");
  });

  it("is 'out' for an element down by its own outage process, without a pattern", () => {
    expect(markOf({ available: false, drop_function: { state: "down", next_transition: 2100, availability: 0.99 } }, TIME)).toBe("out");
  });
});

describe("lines of the state section", () => {
  const line = (lines: ReturnType<typeof stateLines>, label: string) => lines.filter((l) => l.label === label);

  it("says whether the element is in service", () => {
    expect(stateLines({ time: TIME, state: STALLED_LINK })[0]).toEqual({ label: "Status", value: "In service" });
    expect(stateLines({ time: TIME, state: FAILED_NODE })[0]).toEqual({ label: "Status", value: "Out of service", alert: true });
  });

  it("gives one alert line per contingency, with what is left of it", () => {
    const lines = line(stateLines({ time: TIME, state: STALLED_LINK }), "In force");
    expect(lines).toEqual([
      { label: "In force", value: "ddos, ends in 34 s", alert: true },
      { label: "In force", value: "stall, ends in 24 s", alert: true },
    ]);
  });

  it("separates a contingency that has not started from those in force", () => {
    const lines = stateLines({ time: TIME, state: FALSIFIED_LINK });
    expect(line(lines, "In force")).toEqual([
      { label: "In force", value: "falsified_values (bias, 4 values changed), no end", alert: true },
    ]);
    expect(line(lines, "Scheduled")).toEqual([
      { label: "Scheduled", value: "frozen_values (frozen, 0 values changed), starts in 5.0 s" },
    ]);
  });

  it("says so when no contingency acts on the element", () => {
    expect(line(stateLines({ time: TIME, state: QUIET_LINK }), "In force")).toEqual([{ label: "In force", value: "no contingency" }]);
  });

  it("describes the queue: mode, counters, utilisation, pause and work in progress", () => {
    const lines = stateLines({ time: TIME, state: STALLED_LINK });
    expect(line(lines, "Queue")).toEqual([{ label: "Queue", value: "simulated, 1 server" }]);
    expect(line(lines, "Messages")).toEqual([{ label: "Messages", value: "108,837 delivered, 511 lost by the buffer" }]);
    expect(line(lines, "Utilisation")).toEqual([{ label: "Utilisation", value: "22.6 % since the start" }]);
    expect(line(lines, "Paused")).toEqual([{ label: "Paused", value: "for another 24 s", alert: true }]);
    expect(line(lines, "Backlog")).toEqual([{ label: "Backlog", value: "work scheduled for another 25 s" }]);
  });

  it("names the steady state and leaves out what a quiet queue does not have", () => {
    const lines = stateLines({ time: TIME, state: FAILED_NODE });
    expect(line(lines, "Queue")).toEqual([{ label: "Queue", value: "steady state, 1 server" }]);
    expect(line(lines, "Paused")).toEqual([]);
    expect(line(lines, "Backlog")).toEqual([]);
  });

  it("gives the state of each loss process with the time to its next change", () => {
    const lines = line(stateLines({ time: TIME, state: STALLED_LINK }), "Loss process");
    expect(lines).toEqual([
      { label: "Loss process", value: "good, next change in 4 h 44 min" },
      { label: "Loss process", value: "up, next change in more than a year" },
    ]);
  });

  it("marks a loss process in its bad or down state", () => {
    const state: ElementState = { available: false, drop_function: { state: "down", next_transition: TIME + 90, availability: 0.99 } };
    expect(line(stateLines({ time: TIME, state }), "Loss process")).toEqual([
      { label: "Loss process", value: "down, next change in 1 min 30 s", alert: true },
    ]);
  });

  it("reads the loss processes under a pattern", () => {
    const lines = line(stateLines({ time: TIME, state: LOSSY_LINK }), "Loss process");
    expect(lines.map((l) => l.value.split(",")[0])).toEqual(["good", "up"]);
  });

  it("has a line for a selective loss configured on the element, under a pattern too", () => {
    const state: ElementState = {
      available: true,
      drop_function: {
        pattern: "packet_loss", from: 10, to: 40,
        base: { topics: ["substation_1"], rate: 0.5, selected: 300, lost: 148 },
      },
    };
    expect(line(stateLines({ time: 20, state }), "Selective loss")).toEqual([
      { label: "Selective loss", value: "300 messages selected, 148 lost" },
    ]);
  });

  it("has no line of its own for the selective loss of a pattern: the contingency says it", () => {
    const state: ElementState = {
      available: true,
      drop_function: { pattern: "selective_loss", from: 10, to: 70, overlay: { kinds: ["control"], selected: 5, lost: 5 } },
    };
    expect(line(stateLines({ time: 20, state }), "Selective loss")).toEqual([]);
  });

  it("has only the status and the contingency line for an element without a function", () => {
    expect(stateLines({ time: TIME, state: QUIET_LINK })).toEqual([
      { label: "Status", value: "In service" },
      { label: "In force", value: "no contingency" },
    ]);
  });

  it("gives the state of a configured integrity function", () => {
    const state: ElementState = {
      available: true,
      corruption_functions: [{ effect: "drift", kinds: ["analogue"], from: 10.0, to: 70.0, active: true, corrupted: 12 }],
    };
    expect(line(stateLines({ time: 20, state }), "Integrity function")).toEqual([
      { label: "Integrity function", value: "drift, active, 12 values changed" },
    ]);
  });
});

describe("the line of a plausibility check", () => {
  const checkLines = (state: ElementState) => stateLines({ time: 30, state }).filter((l) => l.label === "Plausibility check");

  // The state of the SCADA node of a test network as the orchestrator returns it: a check of the voltages that
  // rejected by its range the 41 values of a non-credible falsification
  const SCADA: ElementState = {
    available: true,
    corruption_functions: [
      {
        accepted: 79,
        description: {
          kinds: ["analogue"],
          plausibility: { max: 250.0, max_rate: 2.0, min: 200.0 },
          signals: ["*_U_value"],
          type: "plausibility_check",
        },
        judged: 120,
        not_flagged: 0,
        over_max_signals: 0,
        rejected: 41,
        rejected_by: { finite: 0, quality: 0, range: 41, rate: 0 },
        signals: 2,
        type: "plausibility_check",
      },
    ],
  };

  it("says what the check judged and rejected, by criterion", () => {
    expect(checkLines(SCADA)).toEqual([
      { label: "Plausibility check", value: "*_U_value analogue; 200 to 250, rate 2/s: 120 judged, 41 rejected (range 41)" },
    ]);
  });

  it("names every criterion that rejected something, and the messages it could not flag or judge with a reference", () => {
    const state: ElementState = {
      available: true,
      corruption_functions: [
        { effect: "bias", kinds: ["analogue"], from: 0, active: true, corrupted: 3 },
        {
          type: "plausibility_check", description: {}, judged: 1200, accepted: 1186, rejected: 14,
          rejected_by: { finite: 0, quality: 0, range: 2, rate: 12 }, not_flagged: 14, over_max_signals: 5, signals: 65536,
        },
        { type: "plausibility_check", description: {}, judged: 0, accepted: 0, rejected: 0,
          rejected_by: { finite: 0, quality: 0, range: 0, rate: 0 }, not_flagged: 0, over_max_signals: 0 },
      ],
    };
    expect(checkLines(state)).toEqual([
      {
        label: "Plausibility check",
        value: "1,200 judged, 14 rejected (range 2, rate 12), 14 without quality information to flag, 5 judged without a reference (beyond max_signals)",
      },
      { label: "Plausibility check", value: "0 judged, 0 rejected" },
    ]);
    expect(stateLines({ time: 30, state }).filter((l) => l.label === "Integrity function")).toHaveLength(1);
  });

  it("is not shown for the other corruption functions", () => {
    const state: ElementState = {
      available: true,
      corruption_functions: [{ effect: "drift", kinds: ["analogue"], from: 10.0, to: 70.0, active: true, corrupted: 12 }],
    };
    expect(checkLines(state)).toEqual([]);
  });

  it("says which check each line is, by what it selects and tests", () => {
    const counters = { judged: 10, accepted: 10, rejected: 0, rejected_by: { finite: 0, quality: 0, range: 0, rate: 0 }, not_flagged: 0, over_max_signals: 0 };
    const state: ElementState = {
      available: true,
      corruption_functions: [
        { type: "plausibility_check", description: { type: "plausibility_check", signals: ["*_U_value"], plausibility: { min: 200, max: 250 } }, ...counters },
        {
          type: "plausibility_check",
          description: {
            type: "plausibility_check", signals: ["B1_P_value", "B2_P_value", "B3_P_value"], topics: ["substation_*"], kinds: ["analogue"],
            share: 0.5, plausibility: { max: 500, max_rate: 2.5 }, action: "hold_last",
          },
          ...counters,
        },
        { type: "plausibility_check", description: { type: "plausibility_check", plausibility: { min: -1, max_rate: 1 }, action: "count" }, ...counters },
      ],
    };
    expect(checkLines(state).map((l) => l.value)).toEqual([
      "*_U_value; 200 to 250: 10 judged, 0 rejected",
      "B1_P_value +2 in substation_* analogue share 0.5; up to 500, rate 2.5/s; hold_last: 10 judged, 0 rejected",
      "-1 or more, rate 1/s; count: 10 judged, 0 rejected",
    ]);
  });
});

describe("a duration in words", () => {
  it.each([
    [0.04, "0.0 s"],
    [5.049, "5.0 s"],
    [9.96, "10 s"],
    [24.078, "24 s"],
    [90, "1 min 30 s"],
    [3600, "1 h 0 min"],
    [17055.98, "4 h 44 min"],
    [200000, "2 d 7 h"],
    [400 * 86400, "more than a year"],
  ])("%f s is written '%s'", (seconds, text) => {
    expect(formatDuration(seconds)).toBe(text);
  });
});

describe("messages held for the end of a stall", () => {
  it("says how many messages the element holds, as an alert", () => {
    expect(heldLine({ ...STALLED_LINK, held_messages: 1234 })).toEqual({ label: "Held", value: "1,234 messages held", alert: true });
    expect(heldLine({ held_messages: 1 })).toEqual({ label: "Held", value: "1 message held", alert: true });
  });

  it("has no line when the element holds nothing", () => {
    expect(heldLine(STALLED_LINK)).toBeNull();
    expect(heldLine({ held_messages: 0 })).toBeNull();
  });

  it("comes after the queue in the state section", () => {
    const labels = stateLines({ time: TIME, state: { ...STALLED_LINK, held_messages: 168 } }).map((l) => l.label);
    expect(labels.indexOf("Held")).toBe(labels.indexOf("Backlog") + 1);
    expect(labels.filter((l) => l === "Held")).toHaveLength(1);
  });
});

describe("backup path of an element", () => {
  // As the state names it: the primary under a failure, the backup carrying until the primary is back
  const backup = { carrying: true, available: true, switchover: 5, carries_from: TIME - 5, carries_until: TIME + 20, delay_function: { servers: 1, served: 120, dropped: 0, mode: "simulated" }, drop_function: {} };
  const REROUTED: ElementState = {
    available: true,
    drop_function: { base: { state: "up", next_transition: 1e9, availability: 0.9999 }, pattern: "failure", from: TIME - 10, to: TIME + 20 },
    backup,
  };

  it("says that the backup carries, and until when when that is known", () => {
    expect(backupLine(REROUTED, TIME)).toEqual({ label: "Backup path", value: "carrying, ends in 20 s" });
    const noEnd = { ...backup, carries_until: undefined };
    // Without an end: until cleared, or a repair whose time is not known yet
    expect(backupLine({ available: true, backup: noEnd }, TIME)).toEqual({ label: "Backup path", value: "carrying, end not known" });
  });

  it("says that the backup is idle, and when it takes over during a switchover", () => {
    const idle = { ...backup, carrying: false, carries_from: undefined, carries_until: undefined };
    expect(backupLine({ available: true, backup: idle }, TIME)).toEqual({ label: "Backup path", value: "idle" });
    // The next outage of the primary is known far ahead: not a switchover
    expect(backupLine({ available: true, backup: { ...idle, carries_from: TIME + 86400 } }, TIME)).toEqual({ label: "Backup path", value: "idle" });
    expect(backupLine({ available: false, backup: { ...idle, carries_from: TIME + 3.2, carries_until: TIME + 30 } }, TIME))
      .toEqual({ label: "Backup path", value: "idle, carries in 3.2 s" });
  });

  it("says that the backup is down, as an alert, when it should carry: nothing gets through", () => {
    expect(backupLine({ available: false, backup: { ...backup, available: false } }, TIME))
      .toEqual({ label: "Backup path", value: "backup down, primary back in 20 s", alert: true });
    expect(backupLine({ available: false, backup: { ...backup, available: false, carries_until: undefined } }, TIME))
      .toEqual({ label: "Backup path", value: "backup down, end not known", alert: true });
    // During the switchover the primary is already down
    expect(backupLine({ available: false, backup: { ...backup, carrying: false, available: false, carries_from: TIME + 3.2 } }, TIME))
      .toEqual({ label: "Backup path", value: "idle, carries in 3.2 s, backup unavailable", alert: true });
  });

  it("says that an idle backup is unavailable without an alert while the primary works", () => {
    expect(backupLine({ available: true, backup: { ...backup, carrying: false, available: false, carries_from: undefined } }, TIME))
      .toEqual({ label: "Backup path", value: "idle, backup unavailable" });
  });

  it("has no line on an element without a backup", () => {
    expect(backupLine(QUIET_LINK, TIME)).toBeNull();
    expect(backupLine(STALLED_LINK, TIME)).toBeNull();
  });

  it("comes once, after the contingencies and before the queue, in the state section", () => {
    const labels = stateLines({ time: TIME, state: { ...REROUTED, delay_function: STALLED_LINK.delay_function } }).map((l) => l.label);
    expect(labels.filter((l) => l === "Backup path")).toHaveLength(1);
    expect(labels.indexOf("Backup path")).toBe(labels.lastIndexOf("In force") + 1);
    expect(labels.indexOf("Queue")).toBe(labels.indexOf("Backup path") + 1);
    expect(stateLines({ time: TIME, state: STALLED_LINK }).map((l) => l.label)).not.toContain("Backup path");
  });

  it("marks the element 'rerouted' on the diagram while the backup carries, and 'out' when nothing carries", () => {
    expect(markOf(REROUTED, TIME)).toBe("rerouted");
    expect(markOf({ available: true, backup }, TIME)).toBe("rerouted");
    expect(markOf({ ...REROUTED, available: false, backup: { ...backup, available: false } }, TIME)).toBe("out");
    // During the switchover the failure is a contingency in force; an idle backup changes nothing
    expect(markOf({ ...REROUTED, backup: { ...backup, carrying: false } }, TIME)).toBe("contingency");
    expect(markOf({ available: true, backup: { ...backup, carrying: false } }, TIME)).toBe("none");
  });
});

describe("forged messages in the state of a node", () => {
  // The entry of the state as the model gives it: the pattern, then the state of its function
  const FORGED = {
    pattern: "forged_messages", type: "forged_messages", destination: "SCADA", rate: 2000, credibility: "non_credible",
    from: 2020.0, to: 2050.0, messages: 0, sent: 10000, reached_destination: 0, rejected: 9000, lost: 400,
  };
  const forged = (entry: Record<string, unknown>): ElementState => ({ available: true, integrity_contingencies: [entry] });
  const inForce = (state: ElementState) => stateLines({ time: TIME, state }).filter((l) => l.label === "In force");

  it("says where the messages go, how many per second, their credibility and what became of them", () => {
    expect(inForce(forged(FORGED))).toEqual([{
      label: "In force",
      value: "forged_messages (to SCADA, 2,000 per s, non-credible, filler messages: 10,000 sent, 9,000 rejected, 400 lost), ends in 25 s",
      alert: true,
    }]);
  });

  it("names no part of 0, and only the messages sent when none has ended its path", () => {
    const credible = { ...FORGED, credibility: "credible", rejected: 0, lost: 0, reached_destination: 9500 };
    expect(inForce(forged(credible))[0].value).toBe(
      "forged_messages (to SCADA, 2,000 per s, credible, filler messages: 10,000 sent, 9,500 reached the destination), ends in 25 s",
    );
    const fresh = { ...FORGED, sent: 0, rejected: 0, lost: 0, reached_destination: 0 };
    expect(inForce(forged(fresh))[0].value).toBe("forged_messages (to SCADA, 2,000 per s, non-credible, filler messages: 0 sent), ends in 25 s");
  });

  it("names the three parts in one order, a rate below one, listed messages, and no end", () => {
    const all = { ...FORGED, rate: 0.5, messages: 1, sent: 6, reached_destination: 1, rejected: 2, lost: 3 };
    delete (all as Record<string, unknown>).to;
    expect(inForce(forged(all))[0].value).toBe(
      "forged_messages (to SCADA, 0.5 per s, non-credible, 1 listed message: 6 sent, 1 reached the destination, 2 rejected, 3 lost), no end",
    );
    expect(inForce(forged({ ...all, messages: 3 }))[0].value).toContain("3 listed messages: 6 sent");
  });

  it("schedules one that has not started, and marks the node while it is in force", () => {
    const later = { ...FORGED, from: TIME + 5, sent: 0, rejected: 0, lost: 0 };
    expect(stateLines({ time: TIME, state: forged(later) }).filter((l) => l.label === "Scheduled")).toEqual([
      { label: "Scheduled", value: "forged_messages (to SCADA, 2,000 per s, non-credible, filler messages: 0 sent), starts in 5.0 s" },
    ]);
    expect(markOf(forged(later), TIME)).toBe("none");
    expect(markOf(forged(FORGED), TIME)).toBe("contingency");
  });

  it("prints a rate below one thousandth with its significant digits", () => {
    expect(inForce(forged({ ...FORGED, rate: 0.0005 }))[0].value).toContain("to SCADA, 0.0005 per s,");
    expect(inForce(forged({ ...FORGED, rate: 0.000123456 }))[0].value).toContain("to SCADA, 0.000123 per s,");
    expect(inForce(forged({ ...FORGED, rate: 2.5 }))[0].value).toContain("to SCADA, 2.5 per s,");
    expect(inForce(forged({ ...FORGED, rate: 12345.5 }))[0].value).toContain("to SCADA, 12,345.5 per s,");
  });

  it("prints nothing for a field the state does not give", () => {
    const { destination: _d, rate: _r, credibility: _c, messages: _m, sent: _s, ...bare } = FORGED;
    const value = inForce(forged(bare))[0].value;
    expect(value).not.toContain("undefined");
    expect(value).not.toContain("null");
    expect(value).toBe("forged_messages (9,000 rejected, 400 lost), ends in 25 s");
    expect(inForce(forged({ ...bare, rejected: 0, lost: 0 }))[0].value).toBe("forged_messages, ends in 25 s");
  });

  it("leaves the line of an integrity function as it was next to it", () => {
    const both: ElementState = { available: true, integrity_contingencies: [FALSIFIED_LINK.integrity_contingencies![0], FORGED] };
    expect(inForce(both).map((l) => l.value)).toEqual([
      "falsified_values (bias, 4 values changed), no end",
      "forged_messages (to SCADA, 2,000 per s, non-credible, filler messages: 10,000 sent, 9,000 rejected, 400 lost), ends in 25 s",
    ]);
  });
});
