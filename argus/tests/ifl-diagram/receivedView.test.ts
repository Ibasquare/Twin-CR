/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  RECEIVED_LIMITS,
  receivedRows,
  sourcesOnScreen,
  type ReceivedReply,
} from "@/features/ifl-diagram/model/receivedView";

// Read from the database of a 4Bus session at t = 748 s: a stall of 8 s on ARP_1 -> SCADA from t = 737 s
// (substation_1), and on substation_3 -> ARP_2 a packet loss of 30 % with one falsified voltage, for 6 s.
const REPLY: ReceivedReply = {
  time: 748,
  from: 734,
  to: 749,
  sources: [
    {
      source: "substation_1",
      destination: "SCADA",
      seconds: [
        [734, 35, 35, 0, 0.053], [735, 35, 35, 0, 0.046], [736, 35, 35, 0, 0.047], [737, 35, 35, 0, 8.033],
        [738, 35, 35, 0, 7.28], [739, 35, 35, 0, 6.508], [740, 35, 12, 0, 5.735], [741, 35, 0, 0, 0],
        [742, 35, 0, 0, 0], [743, 35, 0, 0, 0], [744, 35, 0, 0, 0], [745, 35, 32, 0, 0.056],
        [746, 35, 35, 0, 0.056], [747, 35, 35, 0, 0.057],
      ],
    },
    {
      source: "substation_3",
      destination: "SCADA",
      seconds: [
        [734, 19, 19, 0, 0.031], [735, 19, 19, 0, 0.052], [736, 19, 19, 0, 0.034], [737, 19, 16, 1, 0.049],
        [738, 19, 13, 0, 0.038], [739, 19, 16, 1, 0.034], [740, 19, 10, 1, 0.032], [741, 19, 15, 0, 0.052],
        [742, 19, 11, 0, 0.039], [743, 19, 19, 0, 0.043], [744, 19, 19, 0, 0.048], [745, 19, 19, 0, 0.037],
        [746, 19, 19, 0, 0.049], [747, 19, 19, 0, 0.04],
      ],
    },
  ],
};

describe("rows of the received panel", () => {
  it("has one row per source and destination, in the order of the reply", () => {
    expect(receivedRows(REPLY).map((row) => [row.source, row.destination])).toEqual([
      ["substation_1", "SCADA"], ["substation_3", "SCADA"],
    ]);
  });

  it("has one bar per second of the window, also for the seconds without a message", () => {
    const [row] = receivedRows(REPLY);
    expect(row.bars).toHaveLength(15);
    expect(row.bars[0].second).toBe(734);
    expect(row.bars[14]).toEqual({
      second: 748, sent: 0, received: 0, changed: 0, maxDelay: 0, level: "silent", share: 0, late: false,
    });
  });

  it("grades each second: all received, part, none, with the share received", () => {
    const [stalled] = receivedRows(REPLY);
    const at = (second: number) => stalled.bars.find((bar) => bar.second === second)!;
    expect(at(736)).toMatchObject({ level: "all", share: 1 });
    expect(at(740)).toMatchObject({ level: "part", share: 12 / 35 });
    expect(at(741)).toMatchObject({ level: "none", share: 0 });
  });

  it("flags the seconds whose messages took a second or more: received, but late", () => {
    const [stalled, falsified] = receivedRows(REPLY);
    expect(stalled.bars.filter((bar) => bar.late).map((bar) => bar.second)).toEqual([737, 738, 739, 740]);
    expect(falsified.bars.some((bar) => bar.late)).toBe(false);
    expect(RECEIVED_LIMITS.lateSeconds).toBe(1);
  });

  it("flags the seconds in which a received value differs from the value sent", () => {
    const falsified = receivedRows(REPLY)[1];
    expect(falsified.bars.filter((bar) => bar.changed > 0).map((bar) => bar.second)).toEqual([737, 739, 740]);
  });

  it("sums the window up without its last seconds, whose messages may still be on their way", () => {
    const [stalled, falsified] = receivedRows(REPLY);
    // Seconds 734 to 746: 13 seconds of 35 messages, 289 received
    expect(stalled.summary).toEqual({ sent: 455, received: 289, changed: 0, maxDelay: 8.033 });
    expect(stalled.text).toBe("64 % received, delay up to 8.0 s");
    expect(falsified.summary).toEqual({ sent: 247, received: 214, changed: 3, maxDelay: 0.052 });
    expect(falsified.text).toBe("87 % received, delay up to 0.05 s, 3 values changed");
  });

  it("says 'all received' only when nothing is missing, not when the share rounds to 100 %", () => {
    const one = (received: number): ReceivedReply => ({
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 1000, received, 0, 0.02]] }],
    });
    expect(receivedRows(one(1000))[0].text).toBe("all received, delay up to 0.02 s");
    expect(receivedRows(one(999))[0].text).toBe("99.9 % received, delay up to 0.02 s");
    expect(receivedRows(one(0))[0].text).toBe("nothing received");
  });

  it("marks a row whose destination misses messages or gets changed values", () => {
    const quiet: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 0, 0.02], [13, 5, 5, 0, 0.02]] }],
    };
    const changedOnly: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 2, 0.02]] }],
    };
    expect(receivedRows(changedOnly)[0].alert).toBe(true);
    expect(receivedRows(changedOnly)[0].text).toBe("all received, delay up to 0.02 s, 2 values changed");
    expect(receivedRows(REPLY).map((row) => row.alert)).toEqual([true, true]);
    expect(receivedRows(quiet)[0].alert).toBe(false);
  });

  it("says so when a source sent nothing in the part of the window that is summed up", () => {
    const late: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[20, 5, 2, 0, 0.02]] }],
    };
    expect(receivedRows(late)[0].text).toBe("nothing sent");
    expect(receivedRows(late)[0].alert).toBe(false);
  });

  it("has no row before the first time step of the session", () => {
    expect(receivedRows({ time: null, sources: [] })).toEqual([]);
  });

  it("counts a message received that the table of sent messages does not hold as received in full", () => {
    const resent: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 4, 6, 0, 0.02]] }],
    };
    expect(receivedRows(resent)[0].bars[2]).toMatchObject({ level: "all", share: 1 });
    expect(receivedRows(resent)[0].text).toBe("all received, delay up to 0.02 s");
  });
});

describe("sources asked for", () => {
  function diagram(names: string[], hidden: string[] = []): SVGSVGElement {
    const holder = document.createElement("div");
    holder.innerHTML = `<svg xmlns="http://www.w3.org/2000/svg">${names
      .map((name) => `<circle data-node="${name}" ${hidden.includes(name) ? 'style="display: none"' : ""}/>`)
      .join("")}</svg>`;
    return holder.querySelector("svg")!;
  }

  it("are the nodes on screen, in the order of the diagram", () => {
    expect(sourcesOnScreen(diagram(["SCADA", "ARP_1", "substation_1"], ["ARP_1"]))).toEqual({
      sources: ["SCADA", "substation_1"], onScreen: 2,
    });
  });

  it("take the nodes with the fewest links first: measurements come from the ends of the network", () => {
    const holder = document.createElement("div");
    holder.innerHTML = `<svg xmlns="http://www.w3.org/2000/svg">
      <line data-from="ARP_1" data-to="SCADA"/><line data-from="substation_1" data-to="ARP_1"/>
      <line data-from="substation_2" data-to="ARP_1" style="display: none"/>
      <circle data-node="SCADA"/><circle data-node="ARP_1"/><circle data-node="substation_1"/>
    </svg>`;
    expect(sourcesOnScreen(holder.querySelector("svg")!).sources).toEqual(["SCADA", "substation_1", "ARP_1"]);
  });

  it("stop at the limit of one request, and say how many nodes are on screen", () => {
    const names = Array.from({ length: 30 }, (_, i) => `n${i}`);
    const { sources, onScreen } = sourcesOnScreen(diagram(names));
    expect(sources).toHaveLength(RECEIVED_LIMITS.maxSources);
    expect(sources[0]).toBe("n0");
    expect(onScreen).toBe(30);
  });
});
