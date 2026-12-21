/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  pageAfterKey,
  RECEIVED_LIMITS,
  receivedRows,
  rowsInOrder,
  sameSources,
  sourcesOnScreen,
  sourcesPage,
  type ReceivedReply,
  type ReceivedRow,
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

  it("are the nodes on screen, by name whatever the case of the letters", () => {
    expect(sourcesOnScreen(diagram(["substation_1", "SCADA", "ARP_1", "arp_2"], ["ARP_1"]))).toEqual([
      "arp_2", "SCADA", "substation_1",
    ]);
  });

  it("put a number in a name at its value: 2 before 10", () => {
    expect(sourcesOnScreen(diagram(["n10", "n2", "N1"]))).toEqual(["N1", "n2", "n10"]);
  });

  it("start with the ends of the network, where measurements come from; then the other nodes, by name too", () => {
    const holder = document.createElement("div");
    holder.innerHTML = `<svg xmlns="http://www.w3.org/2000/svg">
      <line data-from="ARP_1" data-to="SCADA"/><line data-from="SCADA" data-to="ARP_2"/>
      <line data-from="substation_2" data-to="ARP_1"/><line data-from="substation_1" data-to="ARP_1"/>
      <line data-from="substation_3" data-to="ARP_2" style="display: none"/>
      <circle data-node="SCADA"/><circle data-node="ARP_2"/><circle data-node="ARP_1"/>
      <circle data-node="substation_2"/><circle data-node="substation_1"/><circle data-node="alone"/>
    </svg>`;
    expect(sourcesOnScreen(holder.querySelector("svg")!)).toEqual([
      "alone", "substation_1", "substation_2", "ARP_1", "ARP_2", "SCADA",
    ]);
  });

  it("count a neighbour once, as the diagram does: a link drawn in both directions leaves an end an end", () => {
    const holder = document.createElement("div");
    holder.innerHTML = `<svg xmlns="http://www.w3.org/2000/svg">
      <line data-from="substation_1" data-to="ARP_1"/><line data-from="ARP_1" data-to="substation_1"/>
      <line data-from="ARP_1" data-to="SCADA"/>
      <circle data-node="ARP_1"/><circle data-node="substation_1"/>
    </svg>`;
    expect(sourcesOnScreen(holder.querySelector("svg")!)).toEqual(["substation_1", "ARP_1"]);
  });

  it("are all the nodes on screen, also beyond the limit of one request", () => {
    const names = Array.from({ length: 30 }, (_, i) => `n${i}`);
    expect(sourcesOnScreen(diagram(names))).toHaveLength(30);
  });

  it("name a node once, also when it is drawn twice", () => {
    expect(sourcesOnScreen(diagram(["b", "a", "b"]))).toEqual(["a", "b"]);
  });
});

describe("page of the sources", () => {
  const names = Array.from({ length: 45 }, (_, i) => `n${i + 1}`);

  it("is the first names up to the limit of one request", () => {
    const page = sourcesPage(names, 0);
    expect(page.sources).toEqual(names.slice(0, RECEIVED_LIMITS.maxSources));
    expect(page).toMatchObject({ page: 0, pages: 3, from: 1, to: 20, of: 45 });
  });

  it("goes on where the page before stopped", () => {
    expect(sourcesPage(names, 1)).toMatchObject({ sources: names.slice(20, 40), page: 1, from: 21, to: 40 });
  });

  it("ends with the names left", () => {
    expect(sourcesPage(names, 2)).toMatchObject({ sources: names.slice(40), page: 2, from: 41, to: 45 });
  });

  it("falls back on the last page when the view has fewer nodes than before", () => {
    expect(sourcesPage(names.slice(0, 25), 2)).toMatchObject({ sources: names.slice(20, 25), page: 1, pages: 2 });
    expect(sourcesPage(names, -1).page).toBe(0);
  });

  it("takes a page that is not a whole number as the page it lies in, and no number as the first page", () => {
    expect(sourcesPage(names, 1.7)).toMatchObject({ page: 1, from: 21, to: 40 });
    expect(sourcesPage(names, Number.NaN)).toMatchObject({ page: 0, from: 1, to: 20 });
  });

  it("is one page when all the names fit in one request", () => {
    expect(sourcesPage(names.slice(0, 20), 0)).toMatchObject({ pages: 1, from: 1, to: 20, of: 20 });
  });

  it("is empty without a node on screen", () => {
    expect(sourcesPage([], 3)).toEqual({ sources: [], page: 0, pages: 0, from: 0, to: 0, of: 0 });
  });
});

describe("keys of the slider, which stands beside the rows as a scroll bar does", () => {
  it("go further in the list with the down arrow, and back with the up arrow", () => {
    expect(pageAfterKey("ArrowDown", 3, 10)).toBe(4);
    expect(pageAfterKey("ArrowUp", 3, 10)).toBe(2);
  });

  it("go ten pages at a time with the page keys", () => {
    expect(pageAfterKey("PageDown", 3, 40)).toBe(13);
    expect(pageAfterKey("PageUp", 13, 40)).toBe(3);
  });

  it("go to the first and to the last page with Home and End", () => {
    expect(pageAfterKey("Home", 3, 10)).toBe(0);
    expect(pageAfterKey("End", 3, 10)).toBe(9);
  });

  it("stop at the ends of the list", () => {
    expect(pageAfterKey("ArrowUp", 0, 10)).toBe(0);
    expect(pageAfterKey("ArrowDown", 9, 10)).toBe(9);
    expect(pageAfterKey("PageDown", 5, 10)).toBe(9);
    expect(pageAfterKey("PageUp", 5, 10)).toBe(0);
  });

  it("take the right and left arrows as the down and up ones", () => {
    expect(pageAfterKey("ArrowRight", 3, 10)).toBe(4);
    expect(pageAfterKey("ArrowLeft", 3, 10)).toBe(2);
  });

  it("stay on the only page there is", () => {
    expect(pageAfterKey("ArrowDown", 0, 1)).toBe(0);
    expect(pageAfterKey("End", 0, 0)).toBe(0);
  });

  it("leave the other keys to the page", () => {
    expect(pageAfterKey("Tab", 3, 10)).toBeNull();
    expect(pageAfterKey("a", 3, 10)).toBeNull();
  });
});

describe("rows of another page than the one shown", () => {
  it("are told by the names they were asked for", () => {
    expect(sameSources(["a", "b"], ["a", "b"])).toBe(true);
    expect(sameSources(["a", "b"], ["b", "a"])).toBe(false);
    expect(sameSources(["a", "b"], ["a"])).toBe(false);
    expect(sameSources([], [])).toBe(true);
  });
});

describe("rows in the order of the names asked for", () => {
  const row = (source: string, destination: string) => ({ source, destination }) as ReceivedRow;

  it("follow the names, and keep the order of the destinations of one source", () => {
    const rows = [row("b", "SCADA"), row("A", "ARP_2"), row("A", "SCADA"), row("c", "SCADA")];
    expect(rowsInOrder(rows, ["A", "b", "c"]).map((r) => `${r.source}>${r.destination}`)).toEqual([
      "A>ARP_2", "A>SCADA", "b>SCADA", "c>SCADA",
    ]);
  });

  it("put a source that was not asked for last", () => {
    expect(rowsInOrder([row("x", "SCADA"), row("a", "SCADA")], ["a"]).map((r) => r.source)).toEqual(["a", "x"]);
  });
});
