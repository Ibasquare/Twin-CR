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
  barParts,
  receivedRows,
  rowsBySource,
  sameSources,
  sourcesOnScreen,
  sourcesWindow,
  topRow,
  worstRow,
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

describe("rows of the nodes panel", () => {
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
      second: 748, sent: 0, received: 0, changed: 0, maxDelay: 0, level: "silent", share: 0, changedShare: 0, late: false,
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

  it("gives the share of the messages of a second that arrived changed, to draw it in the bar of that second", () => {
    const falsified = receivedRows(REPLY)[1];
    const at = (second: number) => falsified.bars.find((bar) => bar.second === second)!;
    // One of the 19 messages sent: the bar of the second is as tall as the share received, this part of it changed
    expect(at(737).changedShare).toBeCloseTo(1 / 19);
    expect(at(737).share).toBeCloseTo(16 / 19);
    expect(at(738).changedShare).toBe(0);
    const whole: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 5, 0.02], [13, 0, 4, 2, 0.02]] }],
    };
    // A message received that the table of sent messages does not hold: the share is of those received
    expect(receivedRows(whole)[0].bars.slice(2, 4).map((bar) => bar.changedShare)).toEqual([1, 0.5]);
    // More changed values than messages, which the database should not tell: the whole second, not more
    const over: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 7, 0.02]] }],
    };
    expect(receivedRows(over)[0].bars[2].changedShare).toBe(1);
  });

  it("sums the window up without its last seconds, whose messages may still be on their way", () => {
    const [stalled, falsified] = receivedRows(REPLY);
    // Seconds 734 to 746: 13 seconds of 35 messages, 289 received
    expect(stalled.summary).toEqual({ sent: 455, received: 289, changed: 0, maxDelay: 8.033 });
    expect(stalled.text).toBe("64 % received, delay up to 8.0 s");
    expect(falsified.summary).toEqual({ sent: 247, received: 214, changed: 3, maxDelay: 0.052 });
    expect(falsified.text).toBe("87 % received, delay up to 0.05 s, 1.4 % changed");
  });

  it("says 'all received' only when nothing is missing, not when the share rounds to 100 %", () => {
    const one = (received: number): ReceivedReply => ({
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 1000, received, 0, 0.02]] }],
    });
    expect(receivedRows(one(1000))[0].text).toBe("all received, delay up to 0.02 s");
    expect(receivedRows(one(999))[0].text).toBe("99.9 % received, delay up to 0.02 s");
    expect(receivedRows(one(0))[0].text).toBe("nothing received");
    // Nor "0 %" while a message arrived
    expect(receivedRows(one(4))[0].text).toBe("0.4 % received, delay up to 0.02 s");
    const few: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5000, 1, 0, 0.02]] }],
    };
    expect(receivedRows(few)[0].text).toBe("<0.1 % received, delay up to 0.02 s");
  });

  it("tells what is missing from what arrived changed, each part of the line with its tone", () => {
    const quiet: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 0, 0.02], [13, 5, 5, 0, 0.02]] }],
    };
    const changedOnly: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 5, 2, 0.02]] }],
    };
    expect(receivedRows(changedOnly)[0].text).toBe("all received, delay up to 0.02 s, 40 % changed");
    expect(receivedRows(changedOnly)[0].parts).toEqual([
      { text: "all received", tone: "plain" },
      { text: "delay up to 0.02 s", tone: "plain" },
      { text: "40 % changed", tone: "changed" },
    ]);
    expect(receivedRows(REPLY)[0].parts).toEqual([
      { text: "64 % received", tone: "missing" },
      { text: "delay up to 8.0 s", tone: "plain" },
    ]);
    expect(receivedRows(REPLY)[1].parts.map((part) => part.tone)).toEqual(["missing", "plain", "changed"]);
    expect(receivedRows(quiet)[0].parts.map((part) => part.tone)).toEqual(["plain", "plain"]);
    const lost: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 0, 0, 0]] }],
    };
    expect(receivedRows(lost)[0].parts).toEqual([{ text: "nothing received", tone: "missing" }]);
  });

  it("gives the changed values as a share of those received, never 0 % or 100 % for some of them", () => {
    const one = (received: number, changed: number): string => {
      const reply: ReceivedReply = {
        time: 20, from: 10, to: 21,
        sources: [{ source: "s", destination: "SCADA", seconds: [[12, received, received, changed, 0.02]] }],
      };
      return receivedRows(reply)[0].parts.at(-1)!.text;
    };
    expect(one(200, 30)).toBe("15 % changed");
    expect(one(200, 5)).toBe("2.5 % changed");
    expect(one(5000, 1)).toBe("<0.1 % changed");
    expect(one(5000, 4999)).toBe("99.9 % changed");
    expect(one(40, 40)).toBe("all changed");
    expect(one(40, 41)).toBe("all changed");
    // One decimal below 10 %, none from 10 %: 9.97 % is not "10.0 %"
    expect(one(10000, 997)).toBe("10 % changed");
    expect(one(10000, 994)).toBe("9.9 % changed");
  });

  it("does not speak of changed values where nothing was received", () => {
    const reply: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, 5, 0, 2, 0]] }],
    };
    expect(receivedRows(reply)[0].text).toBe("nothing received");
  });

  it("says so when a source sent nothing in the part of the window that is summed up", () => {
    const late: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[20, 5, 2, 0, 0.02]] }],
    };
    expect(receivedRows(late)[0].text).toBe("nothing sent");
    expect(receivedRows(late)[0].parts).toEqual([{ text: "nothing sent", tone: "plain" }]);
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

describe("bar of a second, in pixels from its top: the changed part, a gap, the rest in the colour of the second", () => {
  const bar = (sent: number, received: number, changed: number) => {
    const reply: ReceivedReply = {
      time: 20, from: 10, to: 21,
      sources: [{ source: "s", destination: "SCADA", seconds: [[12, sent, received, changed, 0.02]] }],
    };
    return receivedRows(reply)[0].bars[2];
  };

  it("is as tall as the share received, in whole pixels, and full only when nothing is missing", () => {
    expect(barParts(bar(40, 40, 0), 16)).toEqual({ height: 16, changed: 0, gap: 0 });
    expect(barParts(bar(40, 20, 0), 16)).toEqual({ height: 8, changed: 0, gap: 0 });
    expect(barParts(bar(40, 39, 0), 16)).toEqual({ height: 15, changed: 0, gap: 0 });
    expect(barParts(bar(1000, 1, 0), 16)).toEqual({ height: 2, changed: 0, gap: 0 });
  });

  it("is whole, and pale in the panel, when nothing arrived: no changed part", () => {
    expect(barParts(bar(40, 0, 0), 16)).toEqual({ height: 16, changed: 0, gap: 0 });
    expect(barParts(bar(40, 0, 3), 16)).toEqual({ height: 16, changed: 0, gap: 0 });
  });

  it("gives the changed part its share of the messages sent, set apart from the rest by a gap", () => {
    expect(barParts(bar(40, 40, 20), 16)).toEqual({ height: 16, changed: 8, gap: 1 });
    expect(barParts(bar(40, 30, 10), 16)).toEqual({ height: 12, changed: 4, gap: 1 });
  });

  it("shows one changed value among many: three pixels at least", () => {
    expect(barParts(bar(1000, 1000, 1), 16)).toEqual({ height: 16, changed: 3, gap: 1 });
  });

  it("keeps two pixels of the colour of the second while a value arrived as sent", () => {
    expect(barParts(bar(40, 40, 39), 16)).toEqual({ height: 16, changed: 13, gap: 1 });
    // A short bar: the changed part gives way
    expect(barParts(bar(40, 12, 6), 16)).toEqual({ height: 5, changed: 2, gap: 1 });
    expect(barParts(bar(40, 8, 4), 16)).toEqual({ height: 3, changed: 1, gap: 0 });
    expect(barParts(bar(1000, 10, 1), 16)).toEqual({ height: 2, changed: 1, gap: 0 });
  });

  it("is all changed when every value received arrived changed", () => {
    expect(barParts(bar(40, 40, 40), 16)).toEqual({ height: 16, changed: 16, gap: 0 });
    expect(barParts(bar(40, 10, 10), 16)).toEqual({ height: 4, changed: 4, gap: 0 });
  });

  it("has no part for a second without a message", () => {
    expect(barParts(bar(0, 0, 0), 16)).toEqual({ height: 0, changed: 0, gap: 0 });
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

describe("names in the list, which scrolls through all the nodes on screen", () => {
  const names = Array.from({ length: 45 }, (_, i) => `n${i + 1}`);
  const { maxSources, rowsShown } = RECEIVED_LIMITS;

  it("are all the nodes on screen when one request holds them: the list does not scroll", () => {
    expect(sourcesWindow(names.slice(0, maxSources), 0)).toEqual({
      sources: names.slice(0, maxSources), first: 0, from: 1, to: maxSources, of: maxSources, scrolls: false,
    });
  });

  it("are one request of names from the row at the top of the list: those in view and the next ones", () => {
    const top = sourcesWindow(names, 0);
    expect(top.sources).toEqual(names.slice(0, maxSources));
    expect(top).toMatchObject({ first: 0, from: 1, to: rowsShown, of: 45, scrolls: true });
    expect(rowsShown).toBeLessThan(maxSources);
  });

  it("follow the list one row at a time", () => {
    expect(sourcesWindow(names, 7)).toMatchObject({ sources: names.slice(7, 27), first: 7, from: 8, to: 7 + rowsShown });
  });

  it("are the last names at the end of the list", () => {
    const end = sourcesWindow(names, 45 - rowsShown);
    expect(end).toMatchObject({ sources: names.slice(25), first: 25, from: 45 - rowsShown + 1, to: 45 });
  });

  it("are the last names when the view has fewer nodes than the list was scrolled to", () => {
    expect(sourcesWindow(names, 400)).toMatchObject({ sources: names.slice(25), first: 25, from: 45 - rowsShown + 1, to: 45 });
  });

  it("count the rows in view as the list is tall, when told", () => {
    expect(sourcesWindow(names, 3, 10)).toMatchObject({ sources: names.slice(3, 23), from: 4, to: 13 });
    expect(sourcesWindow(names, 40, 10)).toMatchObject({ sources: names.slice(25), from: 36, to: 45 });
    // A list taller than one request can fill is read as one request
    expect(sourcesWindow(names, 3, 30)).toMatchObject({ sources: names.slice(3, 23), from: 4, to: 23 });
    expect(sourcesWindow(names, 3, 0)).toMatchObject({ from: 4, to: 4 });
  });

  it("take a row that is not a whole number as the row it lies in, and no number or a negative one as the first", () => {
    expect(sourcesWindow(names, 7.9)).toMatchObject({ first: 7, from: 8 });
    expect(sourcesWindow(names, Number.NaN)).toMatchObject({ first: 0, from: 1 });
    expect(sourcesWindow(names, -3)).toMatchObject({ first: 0, from: 1 });
  });

  it("scroll from one name more than a request holds", () => {
    const one = names.slice(0, maxSources + 1);
    expect(sourcesWindow(one, 0)).toMatchObject({ sources: one.slice(0, maxSources), first: 0, from: 1, to: rowsShown, scrolls: true });
    expect(sourcesWindow(one, 3)).toMatchObject({ sources: one.slice(1), first: 1, from: 4, to: 21 });
  });

  it("are none without a node on screen", () => {
    expect(sourcesWindow([], 3)).toEqual({ sources: [], first: 0, from: 0, to: 0, of: 0, scrolls: false });
  });
});

describe("row at the top of the list", () => {
  it("is the one the list is scrolled to, rows being of one height", () => {
    expect(topRow(0, 24)).toBe(0);
    expect(topRow(23.9, 24)).toBe(0);
    expect(topRow(24, 24)).toBe(1);
    expect(topRow(24 * 3400 + 5, 24)).toBe(3400);
  });

  it("is the first one when the list is pulled past its top, or when there is nothing to tell", () => {
    expect(topRow(-12, 24)).toBe(0);
    expect(topRow(Number.NaN, 24)).toBe(0);
    expect(topRow(100, 0)).toBe(0);
  });
});

describe("names of a reading", () => {
  it("tell whether the list still shows what was asked for", () => {
    expect(sameSources(["a", "b"], ["a", "b"])).toBe(true);
    expect(sameSources(["a", "b"], ["b", "a"])).toBe(false);
    expect(sameSources(["a", "b"], ["a"])).toBe(false);
    expect(sameSources([], [])).toBe(true);
  });
});

describe("rows of each node", () => {
  const row = (source: string, destination: string) => ({ source, destination }) as ReceivedRow;

  it("are those of its destinations, in the order of the reply", () => {
    const rows = [row("b", "SCADA"), row("A", "ARP_2"), row("A", "SCADA")];
    const bySource = rowsBySource(rows);
    expect(bySource.get("A")!.map((r) => r.destination)).toEqual(["ARP_2", "SCADA"]);
    expect(bySource.get("b")).toEqual([rows[0]]);
  });

  it("are none for a node that sent nothing", () => {
    expect(rowsBySource([row("a", "SCADA")]).get("c")).toBeUndefined();
  });
});

describe("row of a node in the list that scrolls, where each node has one row", () => {
  const row = (destination: string, sent: number, received: number, changed = 0, maxDelay = 0.05) =>
    ({ source: "a", destination, summary: { sent, received, changed, maxDelay } }) as ReceivedRow;

  it("is that of its only destination", () => {
    const only = row("SCADA", 100, 100);
    expect(worstRow([only])).toBe(only);
  });

  it("is that of the destination that received the smallest share", () => {
    const rows = [row("SCADA", 100, 100), row("BACKUP", 100, 40), row("ARP_2", 50, 45)];
    expect(worstRow(rows).destination).toBe("BACKUP");
  });

  it("is, for the same share, that of the destination with the most changed values, then the largest delay", () => {
    expect(worstRow([row("SCADA", 100, 100), row("BACKUP", 100, 100, 3)]).destination).toBe("BACKUP");
    expect(worstRow([row("SCADA", 100, 100, 0, 0.05), row("BACKUP", 100, 100, 0, 2.5)]).destination).toBe("BACKUP");
  });

  it("is the first of the reply when the destinations fare alike, also when nothing was sent", () => {
    expect(worstRow([row("SCADA", 100, 100), row("BACKUP", 100, 100)]).destination).toBe("SCADA");
    expect(worstRow([row("SCADA", 0, 0), row("BACKUP", 0, 0)]).destination).toBe("SCADA");
  });
});
