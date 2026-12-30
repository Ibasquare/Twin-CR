/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { readFileSync } from "node:fs";
import { afterEach, describe, expect, it, vi } from "vitest";
import {
  RECEIVED_LIMITS,
  barParts,
  barStack,
  integrityReader,
  integrityRequest,
  integrityWindow,
  readIntegrity,
  receivedRows,
  rowsBySource,
  sameSources,
  sourcesOnScreen,
  sourcesWindow,
  topRow,
  worstRow,
  type BarSegment,
  type IntegrityPair,
  type IntegrityReading,
  type IntegrityRecordReply,
  type ReceivedBar,
  type ReceivedReply,
  type ReceivedRow,
  type ReceivedSecond,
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

// What the model says became of the non-credible messages (get_integrity_record), read with the database. The
// window of the database is seconds 10 to 20 (time 20.4: second 20 has only begun); the line sums 10 to 18 up, and
// the record is asked for those seconds.
const db = (seconds: ReceivedSecond[], source = "s", destination = "SCADA"): ReceivedReply => ({
  time: 20.4, from: 10, to: 21, sources: [{ source, destination, seconds }],
});
const pair = (seconds: number[][], rejectedAt: Record<string, number> = {}, source = "s", destination = "SCADA"): IntegrityPair => ({
  source, destination, seconds: seconds as IntegrityPair["seconds"], rejected_at: rejectedAt,
});
const record = (pairs: IntegrityPair[], over: Partial<IntegrityRecordReply> = {}): IntegrityRecordReply => ({
  time: 21.3, from: 10, to: 18, overflow: 0, omitted: 0, sources: pairs, ...over,
});
const reading = (rec: IntegrityRecordReply, from = 10, to = 18): IntegrityReading => ({ from, to, record: rec });
const rowOf = (reply: ReceivedReply, read: IntegrityReading | null) => receivedRows(reply, RECEIVED_LIMITS.settle, read)[0];

describe("seconds of the record, which are those the line sums up", () => {
  it("run from the first second of the window to the last one before the seconds left out, both included", () => {
    expect(integrityWindow(REPLY)).toEqual({ from: 734, to: 746 });
    expect(integrityWindow(db([]))).toEqual({ from: 10, to: 18 });
    expect(integrityWindow(db([]), 0)).toEqual({ from: 10, to: 20 });
  });

  it("are none before the first time step, or when the window is no longer than the seconds left out", () => {
    expect(integrityWindow({ time: null, sources: [] })).toBeNull();
    expect(integrityWindow({ time: 1.5, from: 0, to: 2, sources: [] })).toBeNull();
  });

  it("are asked for the sources of the reading, each once", () => {
    expect(integrityRequest(db([]), ["b", "a", "b"])).toEqual({ sources: ["b", "a"], from: 10, to: 18 });
    expect(integrityRequest(db([]), [])).toBeNull();
    expect(integrityRequest({ time: null, sources: [] }, ["a"])).toBeNull();
  });
});

describe("reading of the record", () => {
  afterEach(() => vi.useRealTimers());
  const rec = record([pair([[12, 1, 0, 0, 0, 0, 0]], { ARP_1: 1 })]);

  it("asks for the seconds the line sums up and keeps them with the record", async () => {
    const ask = vi.fn(async () => rec);
    expect(await readIntegrity(ask, db([]), ["s", "s"], 1000)).toEqual({ from: 10, to: 18, record: rec });
    expect(ask).toHaveBeenCalledWith({ sources: ["s"], from: 10, to: 18 });
  });

  it("is none when refused: not in Game Master mode, an orchestrator that does not know the command, no answer", async () => {
    expect(await readIntegrity(async () => { throw new Error("Unknown scenario type: get_integrity_record"); }, db([]), ["s"], 1000)).toBeNull();
  });

  it("is none when asking fails at once, before any answer", async () => {
    const ask = () => { throw new Error("no back end"); };
    expect(await readIntegrity(ask, db([]), ["s"], 1000)).toBeNull();
    const failing = vi.fn(ask);
    const reader = integrityReader(failing, { limitMs: 1000, pauseMs: 30000 });
    expect(await reader(db([]), ["s"])).toBeNull();
    expect(await reader(db([]), ["s"])).toBeNull();
    expect(failing).toHaveBeenCalledTimes(1);
  });

  it("is none when the answer is not a record", async () => {
    for (const answer of [null, "OK", { status: "error" }, { ...rec, sources: "s" }, { ...rec, time: "x" }]) {
      expect(await readIntegrity(async () => answer as unknown as IntegrityRecordReply, db([]), ["s"], 1000)).toBeNull();
    }
  });

  it("is none after the time limit, and an answer that comes later is not taken", async () => {
    vi.useFakeTimers();
    const never = readIntegrity(() => new Promise<IntegrityRecordReply>(() => {}), db([]), ["s"], 2000);
    const late = readIntegrity(() => new Promise<IntegrityRecordReply>((resolve) => setTimeout(() => resolve(rec), 2500)), db([]), ["s"], 2000);
    await vi.advanceTimersByTimeAsync(3000);
    expect(await never).toBeNull();
    expect(await late).toBeNull();
  });

  it("is not asked for without seconds to ask", async () => {
    const ask = vi.fn(async () => rec);
    expect(await readIntegrity(ask, { time: null, sources: [] }, ["s"], 1000)).toBeNull();
    expect(ask).not.toHaveBeenCalled();
  });
});

describe("rows of the nodes panel with the record of the model", () => {
  it("are those of today without a record, or with a record of other seconds", () => {
    const plain = receivedRows(REPLY);
    expect(receivedRows(REPLY, RECEIVED_LIMITS.settle, null)).toEqual(plain);
    const other = record([pair([[740, 5, 0, 0, 0, 0, 0]], { ARP_1: 5 }, "substation_1")], { from: 735, to: 746 });
    expect(receivedRows(REPLY, RECEIVED_LIMITS.settle, reading(other, 735, 746))).toEqual(plain);
    // A record that says it covers seconds it was not asked for is not of this reading
    const wider = record([pair([[740, 5, 0, 0, 0, 0, 0]], { ARP_1: 5 }, "substation_1")], { from: 733, to: 746 });
    expect(receivedRows(REPLY, RECEIVED_LIMITS.settle, reading(wider, 734, 746))).toEqual(plain);
    // A record asked for fewer seconds says nothing of the last ones, even when what it covers fits in the window
    const shorter = record([pair([[740, 5, 0, 0, 0, 0, 0]], { ARP_1: 5 }, "substation_1")], { from: 734, to: 740 });
    expect(receivedRows(REPLY, RECEIVED_LIMITS.settle, reading(shorter, 734, 745))).toEqual(plain);
    expect(receivedRows(REPLY, RECEIVED_LIMITS.settle, reading(shorter, 734, 746))[0].integrity).not.toBeNull();
  });

  it("split what is missing into rejected (by a check, or in the reset of a session) and missing", () => {
    const row = rowOf(
      db([[10, 40, 30, 0, 0.02], [11, 40, 40, 0, 0.02], [19, 40, 0, 0, 0]]),
      reading(record([pair([[10, 6, 0, 0, 2, 0, 0]], { ARP_1: 8 })])),
    );
    expect(row.integrity).toMatchObject({ rejected: 8, missing: 2, nonCredible: 0, credible: 0, flagged: 0 });
    expect(row.text).toBe("88 % received, delay up to 0.02 s, 10 % rejected at ARP_1, 2.5 % missing");
    expect(row.parts.map((part) => part.tone)).toEqual(["plain", "plain", "rejected", "missing"]);
    expect(row.bars[0].integrity).toEqual({ rejected: 8, nonCredible: 0, flagged: 0 });
    expect(row.bars[1].integrity).toEqual({ rejected: 0, nonCredible: 0, flagged: 0 });
  });

  it("never count more rejected than missing, second by second: the rest is not missing, and nothing is below 0", () => {
    // The model counts at another instant than the database: 5 rejected where 1 is missing, 3 where none is
    const row = rowOf(
      db([[10, 10, 9, 0, 0.02], [11, 10, 10, 0, 0.02]]),
      reading(record([pair([[10, 5, 0, 0, 0, 0, 0], [11, 3, 0, 0, 0, 0, 0]], { ARP_1: 8 })])),
    );
    expect(row.bars[0].integrity!.rejected).toBe(1);
    expect(row.bars[1].integrity!.rejected).toBe(0);
    expect(row.integrity).toMatchObject({ rejected: 1, missing: 0 });
    // Rejections were cut to agree with the database: the element is not named
    expect(row.text).toBe("95 % received, delay up to 0.02 s, 5.0 % rejected");
  });

  it("split what is changed into non-credible (delivered as such, at most the changed count) and credible", () => {
    const one = (changed: number, delivered: number, flagged = 0, received = 20) =>
      rowOf(db([[10, 20, received, changed, 0.02]]), reading(record([pair([[10, 0, flagged, delivered, 0, 0, 0]])])));
    const mixed = one(5, 3);
    expect(mixed.integrity).toMatchObject({ nonCredible: 3, credible: 2 });
    expect(mixed.text).toBe("all received, delay up to 0.02 s, 10 % changed credible, 15 % changed non-credible");
    expect(mixed.parts.map((part) => part.tone)).toEqual(["plain", "plain", "changed", "nonCredible"]);
    expect(one(5, 8).integrity).toMatchObject({ nonCredible: 5, credible: 0 });
    expect(one(5, 8).text).toBe("all received, delay up to 0.02 s, 25 % changed non-credible");
    // More changed values than received ones, which the database should not tell: all of those received
    expect(rowOf(db([[10, 5, 5, 7, 0.02]]), reading(record([pair([[10, 0, 0, 7, 0, 0, 0]])]))).text)
      .toBe("all received, delay up to 0.02 s, all changed non-credible");
  });

  it("say how many non-credible values were flagged invalid, never more than were delivered", () => {
    const one = (delivered: number, flagged: number) =>
      rowOf(db([[10, 20, 20, 5, 0.02]]), reading(record([pair([[10, 0, flagged, delivered, 0, 0, 0]])]))).text;
    expect(one(3, 2)).toBe("all received, delay up to 0.02 s, 10 % changed credible, 15 % changed non-credible (2 flagged invalid)");
    expect(one(3, 3)).toBe("all received, delay up to 0.02 s, 10 % changed credible, 15 % changed non-credible (all flagged invalid)");
    expect(one(2, 4)).toBe("all received, delay up to 0.02 s, 15 % changed credible, 10 % changed non-credible (all flagged invalid)");
    const over = rowOf(db([[10, 20, 20, 5, 0.02]]), reading(record([pair([[10, 0, 4, 2, 0, 0, 0]])])));
    expect(over.integrity).toMatchObject({ nonCredible: 2, flagged: 2 });
    expect(over.bars[0].integrity).toEqual({ rejected: 0, nonCredible: 2, flagged: 2 });
  });

  it("name the element where every rejected message of the line was lost, and none when there are several", () => {
    const at = (rejectedAt: Record<string, number>, rejected = 4, reset = 0) =>
      rowOf(db([[10, 40, 30, 0, 0.02]]), reading(record([pair([[10, rejected, 0, 0, reset, 0, 0]], rejectedAt)])))
        .parts.find((part) => part.tone === "rejected")!.text;
    expect(at({ ARP_1: 4 })).toBe("10 % rejected at ARP_1");
    expect(at({ "ARP_1 -> SCADA": 4 })).toBe("10 % rejected at ARP_1 -> SCADA");
    expect(at({ ARP_1: 0, ARP_2: 4 })).toBe("10 % rejected at ARP_2");
    // Several elements, or some the model counted together: none is named
    expect(at({ ARP_1: 1, ARP_2: 3 })).toBe("10 % rejected");
    expect(at({ ARP_1: 1, "(other elements)": 3 })).toBe("10 % rejected");
    // The elements do not account for every rejected message of the line: none is named
    expect(at({ ARP_1: 3 })).toBe("10 % rejected");
    expect(at({ ARP_1: 4, ARP_2: 3 })).toBe("10 % rejected");
    expect(at({})).toBe("10 % rejected");
    // Lost in the reset of a session ended at an element: counted at that element
    expect(at({ ARP_1: 4 }, 0, 4)).toBe("10 % rejected at ARP_1");
    expect(at({ ARP_1: 1, ARP_2: 3 }, 1, 3)).toBe("10 % rejected");
  });

  it("name the element of a rejection and of the resets it caused, when all happened there", () => {
    const text = (rejectedAt: Record<string, number>) =>
      rowOf(db([[10, 10, 0, 0, 0]]), reading(record([pair([[10, 1, 0, 0, 9, 0, 0]], rejectedAt)]))).text;
    expect(text({ ARP_1: 10 })).toBe("nothing received, all rejected at ARP_1");
    expect(text({ ARP_1: 1, X: 9 })).toBe("nothing received, all rejected");
    expect(text({ ARP_1: 1 })).toBe("nothing received, all rejected");
  });

  it("say forged messages apart, when there are any", () => {
    // The database counts a forged message delivered as one received from the source: 3 of the 23 received
    const text = (forgedRejected: number, forgedDelivered: number) =>
      rowOf(db([[10, 20, 20 + forgedDelivered, 0, 0.02]]), reading(record([pair([[10, 0, 0, 0, 0, forgedRejected, forgedDelivered]])])));
    expect(text(2, 3).text).toBe("all received, delay up to 0.02 s, forged: 3 delivered, 2 rejected");
    expect(text(2, 3).parts.at(-1)!.tone).toBe("forged");
    expect(text(0, 3).text).toBe("all received, delay up to 0.02 s, forged: 3 delivered");
    expect(text(2, 0).text).toBe("all received, delay up to 0.02 s, forged: 2 rejected");
    expect(text(0, 0).text).toBe("all received, delay up to 0.02 s");
  });

  it("count as received from the source only its own messages: forged ones delivered are taken out, second by second", () => {
    const one = (sent: number, received: number, forged: number[], changed = 0) =>
      rowOf(db([[10, sent, received, changed, 0.02]]), reading(record([pair([[10, 0, 0, 0, 0, ...forged]])])));
    // Forged messages rejected are no message of the source: what the source misses stays missing
    const rejected = one(10, 9, [1000, 0]);
    expect(rejected.text).toBe("90 % received, delay up to 0.02 s, 10 % missing, forged: 1000 rejected");
    expect(rejected.integrity).toMatchObject({ rejected: 0, missing: 1, forgedRejected: 1000 });
    // 24 received for 19 sent, 5 of them forged: all the source sent was received
    const all = one(19, 24, [0, 5]);
    expect(all.text).toBe("all received, delay up to 0.02 s, forged: 5 delivered");
    expect(all.bars[0]).toMatchObject({ sent: 19, received: 19, level: "all", share: 1 });
    // 15 received, 5 of them forged: 10 of the 19 sent
    const some = one(19, 15, [0, 5]);
    expect(some.text).toBe("53 % received, delay up to 0.02 s, 47 % missing, forged: 5 delivered");
    expect(some.summary).toMatchObject({ sent: 19, received: 10 });
    expect(some.bars[0]).toMatchObject({ received: 10, level: "part" });
    expect(some.bars[0].share).toBeCloseTo(10 / 19);
    // More forged delivered than received: nothing of the source, and no changed value beyond what is left
    const none = one(5, 3, [0, 4], 2);
    expect(none.text).toBe("nothing received, all missing, forged: 4 delivered");
    expect(none.bars[0]).toMatchObject({ received: 0, changed: 0, level: "none" });
    expect(one(19, 24, [0, 5], 6).summary).toMatchObject({ received: 19, changed: 6 });
  });

  it("take the seconds the line sums up only: not the one before, not those left out at the end", () => {
    const row = rowOf(
      db([[10, 10, 8, 0, 0.02], [18, 10, 8, 0, 0.02], [19, 10, 0, 0, 0], [20, 10, 0, 0, 0]]),
      reading(record([pair([[9, 5, 0, 0, 0, 0, 0], [10, 1, 0, 0, 0, 0, 0], [18, 2, 0, 0, 0, 0, 0], [19, 5, 0, 0, 0, 0, 0], [20, 5, 0, 0, 0, 0, 0]])])),
    );
    expect(row.integrity).toMatchObject({ rejected: 3, missing: 1 });
    expect(row.text).toBe("80 % received, delay up to 0.02 s, 15 % rejected, 5.0 % missing");
    expect(row.bars.find((bar) => bar.second === 18)!.integrity).toEqual({ rejected: 2, nonCredible: 0, flagged: 0 });
    // Second 19 is left out, second 20 has only begun: their bars are as today
    expect(row.bars.find((bar) => bar.second === 19)!.integrity).toBeUndefined();
    expect(row.bars.find((bar) => bar.second === 20)!.integrity).toBeUndefined();
  });

  it("take a record whose latest second is before the end of the window: nothing was recorded after it", () => {
    const row = rowOf(
      db([[10, 10, 8, 0, 0.02], [17, 10, 8, 0, 0.02]]),
      reading(record([pair([[10, 2, 0, 0, 0, 0, 0]])], { to: 12 })),
    );
    expect(row.integrity).toMatchObject({ rejected: 2, missing: 2 });
    expect(row.bars.find((bar) => bar.second === 17)!.integrity).toEqual({ rejected: 0, nonCredible: 0, flagged: 0 });
    // Nothing recorded in the window at all, and the model not so far ahead that the window could be older than its record
    const none = rowOf(db([[10, 10, 8, 0, 0.02]]), reading(record([], { from: null, to: null })));
    expect(none.text).toBe("80 % received, delay up to 0.02 s, 20 % missing");
  });

  it("leave the split out when the record does not cover the first seconds of the window, or may be of later seconds", () => {
    const seconds: ReceivedSecond[] = [[10, 10, 8, 0, 0.02], [15, 10, 8, 0, 0.02]];
    const plain = receivedRows(db(seconds));
    // The model keeps 120 s: when it is so far ahead of the database, the first seconds of the window are forgotten
    expect(receivedRows(db(seconds), RECEIVED_LIMITS.settle, reading(record([pair([[15, 2, 0, 0, 0, 0, 0]])], { from: 12 })))).toEqual(plain);
    expect(receivedRows(db(seconds), RECEIVED_LIMITS.settle, reading(record([], { time: 140.2, from: null, to: null })))).toEqual(plain);
    // 119 s ahead the whole window is still kept
    expect(rowOf(db(seconds), reading(record([], { time: 137.9, from: null, to: null }))).integrity).not.toBeNull();
  });

  it("leave the split out for a pair the record may not hold: pairs beyond its limits, or left out of its reply", () => {
    const two: ReceivedReply = {
      time: 20.4, from: 10, to: 21,
      sources: [
        { source: "s", destination: "SCADA", seconds: [[10, 10, 8, 0, 0.02]] },
        { source: "t", destination: "SCADA", seconds: [[10, 10, 8, 0, 0.02]] },
      ],
    };
    for (const over of [{ overflow: 3 }, { omitted: 1 }]) {
      const [s, t] = receivedRows(two, RECEIVED_LIMITS.settle, reading(record([pair([[10, 2, 0, 0, 0, 0, 0]])], over)));
      expect(s.integrity).toMatchObject({ rejected: 2, missing: 0 });
      expect(t.integrity).toBeNull();
      expect(t.text).toBe("80 % received, delay up to 0.02 s");
      expect(t.bars[0].integrity).toBeUndefined();
    }
    const [, t] = receivedRows(two, RECEIVED_LIMITS.settle, reading(record([pair([[10, 2, 0, 0, 0, 0, 0]])])));
    expect(t.integrity).toMatchObject({ rejected: 0, missing: 2 });
  });

  it("count a pair the record gives twice once", () => {
    const row = rowOf(
      db([[10, 10, 2, 0, 0.02]]),
      reading(record([pair([[10, 2, 0, 0, 0, 0, 0]], { ARP_1: 2 }), pair([[10, 5, 0, 0, 0, 0, 0]], { ARP_2: 5 })])),
    );
    expect(row.integrity).toMatchObject({ rejected: 2, missing: 6 });
    expect(row.text).toBe("20 % received, delay up to 0.02 s, 20 % rejected at ARP_1, 60 % missing");
  });

  it("never say 100 % or 0 % for a part while another one is there, and do not name a part of 0", () => {
    const one = (received: number, rejected: number) =>
      rowOf(db([[10, 10000, received, 0, received > 0 ? 0.02 : 0]]), reading(record([pair([[10, rejected, 0, 0, 0, 0, 0]], { ARP_1: rejected })]))).text;
    expect(one(0, 9999)).toBe("nothing received, 99.9 % rejected at ARP_1, <0.1 % missing");
    expect(one(0, 10000)).toBe("nothing received, all rejected at ARP_1");
    expect(one(9999, 1)).toBe("99.9 % received, delay up to 0.02 s, <0.1 % rejected at ARP_1");
    expect(one(5000, 0)).toBe("50 % received, delay up to 0.02 s, 50 % missing");
    expect(one(10000, 0)).toBe("all received, delay up to 0.02 s");
  });
});

describe("bar of a second with the record: from its top, missing, rejected, non-credible, changed credible, received", () => {
  const H = 16;
  const bar = (sent: number, received: number, changed: number, rejected: number | null = null, delivered = 0) => {
    const reply = db([[10, sent, received, changed, 0.02]]);
    const read = rejected === null ? null : reading(record([pair([[10, rejected, 0, delivered, 0, 0, 0]])]));
    return receivedRows(reply, RECEIVED_LIMITS.settle, read)[0].bars[0];
  };
  const stack = (...args: Parameters<typeof bar>) => barStack(bar(...args), H).map((s) => [s.tone, s.y, s.height]);

  it("is the bar of today without a record", () => {
    expect(stack(40, 40, 0)).toEqual([["received", 0, 16]]);
    expect(stack(40, 20, 0)).toEqual([["received", 8, 8]]);
    expect(stack(40, 30, 10)).toEqual([["changed", 4, 4], ["received", 9, 7]]);
    expect(stack(40, 40, 40)).toEqual([["changed", 0, 16]]);
    expect(stack(40, 0, 0)).toEqual([["missing", 0, 16]]);
    expect(stack(1000, 10, 1)).toEqual([["changed", 14, 1], ["received", 15, 1]]);
    expect(barStack(receivedRows(db([]))[0].bars[0], H)).toEqual([]);
  });

  it("draws the rejected part above the part received, apart by a gap; missing stays empty, or pale when nothing arrived", () => {
    expect(stack(40, 30, 0, 10)).toEqual([["rejected", 0, 3], ["received", 4, 12]]);
    expect(stack(40, 30, 0, 4)).toEqual([["rejected", 1, 2], ["received", 4, 12]]);
    expect(stack(40, 0, 0, 40)).toEqual([["rejected", 0, 16]]);
    expect(stack(40, 0, 0, 10)).toEqual([["missing", 0, 11], ["rejected", 12, 4]]);
    expect(stack(40, 0, 0, 0)).toEqual([["missing", 0, 16]]);
    // The rejected part has the share of the messages sent, as the part received
    expect(stack(40, 10, 0, 10)).toEqual([["rejected", 7, 4], ["received", 12, 4]]);
  });

  it("gives way to the rejected part, and to a pixel of missing, on a bar nearly full", () => {
    expect(stack(40, 39, 0, 1)).toEqual([["rejected", 0, 1], ["received", 2, 14]]);
    expect(stack(40, 38, 0, 1)).toEqual([["rejected", 1, 1], ["received", 3, 13]]);
  });

  it("splits the changed part: non-credible at its top, apart by a gap from the credible part", () => {
    expect(stack(40, 40, 20, 0, 10)).toEqual([["nonCredible", 0, 4], ["changed", 5, 3], ["received", 9, 7]]);
    expect(stack(40, 40, 20, 0, 20)).toEqual([["nonCredible", 0, 8], ["received", 9, 7]]);
    // The two parts share the pixels of the changed part less the gap between them
    expect(stack(40, 40, 20, 0, 15)).toEqual([["nonCredible", 0, 5], ["changed", 6, 2], ["received", 9, 7]]);
    expect(stack(40, 40, 40, 0, 10)).toEqual([["nonCredible", 0, 4], ["changed", 5, 11]]);
    expect(stack(40, 30, 10, 4, 5)).toEqual([["rejected", 1, 2], ["nonCredible", 4, 2], ["changed", 7, 1], ["received", 9, 7]]);
  });

  it("keeps a pixel for each part on a short bar, the non-credible one first", () => {
    expect(stack(40, 12, 6, 0, 3)).toEqual([["nonCredible", 11, 1], ["changed", 12, 1], ["received", 14, 2]]);
    // Three pixels: one for each part, touching
    expect(stack(40, 8, 4, 0, 2)).toEqual([["nonCredible", 13, 1], ["changed", 14, 1], ["received", 15, 1]]);
    // Four pixels: the two changed parts, a gap, and what arrived as sent
    expect(stack(11, 3, 2, 0, 1)).toEqual([["nonCredible", 12, 1], ["changed", 13, 1], ["received", 15, 1]]);
    // Two pixels hold two parts: non-credible, then what arrived as sent; the credible part is left out
    expect(stack(1000, 60, 2, 0, 1)).toEqual([["nonCredible", 14, 1], ["received", 15, 1]]);
  });

  it("keeps its rules whatever the counts: parts in order, apart, inside the bar, none for a count of 0", () => {
    const counts = [0, 1, 2, 3, 5, 9, 20, 39, 40];
    let checked = 0;
    for (const sent of [1, 3, 7, 40, 1000]) {
      for (const received of counts.filter((n) => n <= sent)) {
        for (const changed of counts.filter((n) => n <= received)) {
          for (const rejected of counts) {
            for (const delivered of counts) {
              const b = bar(sent, received, changed, rejected, delivered);
              const parts: BarSegment[] = barStack(b, H);
              const missing = sent - received;
              const rej = Math.min(rejected, missing);
              const nc = Math.min(delivered, changed);
              const tones = parts.map((p) => p.tone);
              expect(new Set(tones).size).toBe(tones.length);
              expect(tones.includes("rejected")).toBe(rej > 0);
              expect(tones.includes("missing")).toBe(received === 0 && missing > rej);
              expect(tones.includes("nonCredible")).toBe(received > 0 && nc > 0);
              expect(tones.includes("received")).toBe(received > changed);
              if (tones.includes("changed")) expect(changed - nc).toBeGreaterThan(0);
              for (const [i, p] of parts.entries()) {
                expect(p.height).toBeGreaterThanOrEqual(1);
                expect(p.y).toBeGreaterThanOrEqual(0);
                expect(p.y + p.height).toBeLessThanOrEqual(H);
                if (i === 0) continue;
                const above = parts[i - 1];
                const gap = p.y - (above.y + above.height);
                // On a short bar, as `barParts` draws it, a changed part of one pixel touches the rest, and two
                // changed parts of one pixel each touch; any other two parts are apart
                const short = p.tone === "received" && above.height === 1 && p.y + p.height - above.y <= 3;
                const pair = above.tone === "nonCredible" && p.tone === "changed" && above.height + p.height === 2;
                if (gap === 0) expect({ short, pair, above, p, args: [sent, received, changed, rejected, delivered] }).toMatchObject({ [short ? "short" : "pair"]: true });
                else expect(gap).toBeGreaterThanOrEqual(1);
              }
              // A bar with something missing never reaches the top in the colour of what was received
              const top = parts[0];
              if (missing > 0 && top) expect(top.y > 0 || ["rejected", "missing"].includes(top.tone)).toBe(true);
              // Two pixels for the colour of the second while a value arrived as sent, unless the bar is shorter
              const rest = parts.find((p) => p.tone === "received");
              if (rest && changed > 0) expect(rest.height).toBeGreaterThanOrEqual(Math.min(2, H - rest.y - 1));
              // Every part received that is not 0 has a pixel once the part received has three
              const receivedParts = parts.filter((p) => ["received", "changed", "nonCredible"].includes(p.tone));
              const drawn = receivedParts.length > 0 ? receivedParts.at(-1)!.y + receivedParts.at(-1)!.height - receivedParts[0].y : 0;
              if (drawn >= 3 && received > 0) {
                expect(tones.includes("changed")).toBe(changed - nc > 0);
                expect(tones.includes("nonCredible")).toBe(nc > 0);
              }
              checked++;
            }
          }
        }
      }
    }
    expect(checked).toBeGreaterThan(1000);
  });
});

describe("line of a row with the record, whatever the seconds hold", () => {
  it("says what its bars draw: the sums of their parts, a second received more than it sent counting what it sent", () => {
    // Second 10 lost its 10 messages, all rejected at ARP_1; second 11 received 10 that the table of sent messages does not hold
    const seconds: ReceivedSecond[] = [[10, 10, 0, 0, 0], [11, 0, 10, 0, 0.02]];
    const row = rowOf(db(seconds), reading(record([pair([[10, 10, 0, 0, 0, 0, 0]], { ARP_1: 10 })])));
    expect(row.text).toBe("nothing received, all rejected at ARP_1");
    expect(row.bars[0].integrity).toEqual({ rejected: 10, nonCredible: 0, flagged: 0 });
    expect(barStack(row.bars[0], 16).map((s) => s.tone)).toEqual(["rejected"]);
    // Without a record the row is the one of the database alone, as before
    expect(rowOf(db(seconds), null).text).toBe("all received, delay up to 0.02 s");
    const all = rowOf(db([[10, 10, 5, 0, 0.02], [11, 0, 5, 0, 0.02]]), reading(record([pair([[10, 5, 0, 0, 0, 0, 0]], { ARP_1: 5 })])));
    expect(all.integrity).toMatchObject({ rejected: 5, missing: 0 });
    expect(all.text).toBe("50 % received, delay up to 0.02 s, 50 % rejected at ARP_1");
    const some = rowOf(db([[10, 10, 2, 0, 0.02], [11, 0, 3, 0, 0.02]]), reading(record([pair([[10, 4, 0, 0, 0, 0, 0]], { ARP_1: 4 })])));
    expect(some.integrity).toMatchObject({ rejected: 4, missing: 4 });
    expect(some.text).toBe("20 % received, delay up to 0.02 s, 40 % rejected at ARP_1, 40 % missing");
  });

  it("sums, second by second, the parts each bar draws", () => {
    let seed = 11;
    const next = (n: number) => { seed = (seed * 1103515245 + 12345) % 2147483648; return seed % n; };
    for (let run = 0; run < 300; run++) {
      const seconds: ReceivedSecond[] = [];
      const rows: number[][] = [];
      for (let second = 10; second <= 18; second++) {
        const sent = next(4) === 0 ? 0 : next(12);
        const received = next(3) === 0 ? sent + next(6) : next(sent + 1);
        if (sent + received > 0) seconds.push([second, sent, received, next(received + 1), 0.02]);
        if (next(2) === 0) rows.push([second, next(6), next(2), next(4), next(3), next(3), next(4)]);
      }
      const row = rowOf(db(seconds), reading(record([pair(rows)])));
      const summed = row.bars.filter((bar) => bar.integrity);
      const sum = (f: (bar: ReceivedBar) => number) => summed.reduce((total, bar) => total + f(bar), 0);
      expect(row.summary.sent).toBe(sum((bar) => bar.sent));
      expect(row.summary.received).toBe(sum((bar) => Math.min(bar.received, bar.sent)));
      expect(row.integrity!.rejected).toBe(sum((bar) => bar.integrity!.rejected));
      expect(row.integrity!.rejected + row.integrity!.missing).toBe(sum((bar) => bar.sent - Math.min(bar.received, bar.sent)));
    }
  });

  it("keeps received, rejected and missing within what was sent, and names no part of what is missing when all was received", () => {
    let seed = 7;
    const next = (n: number) => { seed = (seed * 1103515245 + 12345) % 2147483648; return seed % n; };
    for (let run = 0; run < 400; run++) {
      const seconds: ReceivedSecond[] = [];
      const rows: number[][] = [];
      for (let second = 10; second <= 20; second++) {
        const sent = next(4) === 0 ? 0 : next(12);
        const received = next(3) === 0 ? sent + next(4) : next(sent + 1);
        if (sent + received > 0) seconds.push([second, sent, received, next(received + 1), 0.02]);
        if (next(2) === 0) rows.push([second, next(15), 0, next(4), next(3), 0, 0]);
      }
      const row = rowOf(db(seconds), reading(record([pair(rows, { A: 3, B: 1 })])));
      const { sent, received } = row.summary;
      const integrity = row.integrity!;
      expect(integrity.rejected).toBeGreaterThanOrEqual(0);
      expect(integrity.missing).toBeGreaterThanOrEqual(0);
      expect(integrity.rejected + integrity.missing).toBe(Math.max(0, sent - received));
      expect(Math.min(received, sent) + integrity.rejected + integrity.missing).toBeLessThanOrEqual(Math.max(sent, received));
      const tones = row.parts.map((part) => part.tone);
      if (received >= sent) expect(tones.includes("rejected") || tones.includes("missing")).toBe(false);
      if (row.text.startsWith("all received")) expect(integrity.rejected + integrity.missing).toBe(0);
    }
  });

  it("names elements only when the line counts every rejection of the record", () => {
    // 50 rejected at B in a second the database holds nothing of: the line counts none of them
    const clamped = rowOf(db([[10, 10, 9, 0, 0.02]]), reading(record([pair([[10, 1, 0, 0, 0, 0, 0], [12, 50, 0, 0, 0, 0, 0]], { A: 1, B: 50 })])));
    expect(clamped.text).toBe("90 % received, delay up to 0.02 s, 10 % rejected");
    expect(clamped.integrity!.rejectedAt).toBeNull();
    // Held in one second only
    const held = rowOf(db([[10, 10, 8, 0, 0.02]]), reading(record([pair([[10, 3, 0, 0, 0, 0, 0]], { A: 3 })])));
    expect(held.text).toBe("80 % received, delay up to 0.02 s, 20 % rejected");
    // Every rejection counted: named
    const whole = rowOf(db([[10, 10, 7, 0, 0.02]]), reading(record([pair([[10, 3, 0, 0, 0, 0, 0]], { A: 3 })])));
    expect(whole.text).toBe("70 % received, delay up to 0.02 s, 30 % rejected at A");
  });

  it("does not count forged messages of the seconds left out", () => {
    const row = rowOf(db([[10, 10, 10, 0, 0.02]]), reading(record([pair([[10, 0, 0, 0, 0, 1, 0], [19, 0, 0, 0, 0, 5, 7]])])));
    expect(row.text).toBe("all received, delay up to 0.02 s, forged: 1 rejected");
  });

  it("asks a record for a window of one second", () => {
    expect(integrityWindow({ time: 12.5, from: 10, to: 13, sources: [] })).toEqual({ from: 10, to: 10 });
  });

  it("does not take a record that covers seconds after the window", () => {
    const seconds: ReceivedSecond[] = [[10, 10, 8, 0, 0.02]];
    expect(receivedRows(db(seconds), RECEIVED_LIMITS.settle, reading(record([pair([[10, 2, 0, 0, 0, 0, 0]])], { to: 19 })))).toEqual(receivedRows(db(seconds)));
  });

  it("takes an empty record up to 119 s ahead of the end of the window, not 120", () => {
    const seconds: ReceivedSecond[] = [[10, 10, 8, 0, 0.02]];
    expect(rowOf(db(seconds), reading(record([], { time: 137.99, from: null, to: null }))).integrity).not.toBeNull();
    expect(rowOf(db(seconds), reading(record([], { time: 138, from: null, to: null }))).integrity).toBeNull();
  });
});

describe("record that is not one", () => {
  const ok = () => record([pair([[12, 1, 0, 0, 0, 0, 0]], { ARP_1: 1 })]);
  const read = (answer: unknown) => readIntegrity(async () => answer as IntegrityRecordReply, db([]), ["s"], 1000);

  it("is taken whole when every entry is as the schema says", async () => {
    expect(await read(ok())).not.toBeNull();
  });

  it("is none when a field of the reply or an entry is missing or of another kind", async () => {
    const { omitted: _omitted, ...noOmitted } = ok();
    const bad: unknown[] = [
      noOmitted,
      { ...ok(), from: 10.5 },
      { ...ok(), to: "18" },
      { ...ok(), overflow: -1 },
      { ...ok(), sources: [null] },
      { ...ok(), sources: [{ ...pair([]), source: 3 }] },
      { ...ok(), sources: [{ source: "s", destination: "SCADA", rejected_at: {} }] },
      { ...ok(), sources: [pair([[12, -5, 0, 0, 0, 0, 0]])] },
      { ...ok(), sources: [pair([[12, "3", 0, 0, 0, 0, 0]] as unknown as number[][])] },
      { ...ok(), sources: [pair([[12, 1.5, 0, 0, 0, 0, 0]])] },
      { ...ok(), sources: [pair([[12, 1, 0, 0, 0, 0]])] },
      { ...ok(), sources: [pair([[12, 1, 0, 0, 0, 0, 0, 0]])] },
      { ...ok(), time: Number.NaN },
      { ...ok(), time: Number.POSITIVE_INFINITY },
      { ...ok(), time: null },
      { ...ok(), sources: [pair([[12, 1, 0, 0, 0, 0, 0]], { A: -1 })] },
      { ...ok(), sources: [{ ...pair([[12, 1, 0, 0, 0, 0, 0]]), rejected_at: null }] },
    ];
    for (const answer of bad) expect(await read(answer)).toBeNull();
  });
});

describe("reader of the record, which pauses after a failure", () => {
  afterEach(() => vi.useRealTimers());
  const rec = record([]);

  it("does not ask again for 30 s after a time limit, and answers at once meanwhile", async () => {
    vi.useFakeTimers();
    const ask = vi.fn(() => new Promise<IntegrityRecordReply>(() => {}));
    const reader = integrityReader(ask, { limitMs: 2000, pauseMs: 30000 });
    const first = reader(db([]), ["s"]);
    await vi.advanceTimersByTimeAsync(2000);
    expect(await first).toBeNull();
    let second: IntegrityReading | null | undefined;
    void reader(db([]), ["s"]).then((r) => { second = r; });
    await vi.advanceTimersByTimeAsync(0);
    expect(second).toBeNull();
    expect(ask).toHaveBeenCalledTimes(1);
    // The pause runs from the time the failure was known, 2 s after the question
    await vi.advanceTimersByTimeAsync(29999);
    void reader(db([]), ["s"]);
    expect(ask).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(1);
    void reader(db([]), ["s"]);
    expect(ask).toHaveBeenCalledTimes(2);
  });

  it("pauses after a refusal or an answer that is not a record, not after a record", async () => {
    vi.useFakeTimers();
    for (const fail of [async () => { throw new Error("refused"); }, async () => ({ status: "error" }) as unknown as IntegrityRecordReply]) {
      const ask = vi.fn(fail);
      const reader = integrityReader(ask, { limitMs: 2000, pauseMs: 30000 });
      expect(await reader(db([]), ["s"])).toBeNull();
      expect(await reader(db([]), ["s"])).toBeNull();
      expect(ask).toHaveBeenCalledTimes(1);
    }
    const ask = vi.fn(async () => rec);
    const reader = integrityReader(ask, { limitMs: 2000, pauseMs: 30000 });
    expect(await reader(db([]), ["s"])).not.toBeNull();
    expect(await reader(db([]), ["s"])).not.toBeNull();
    expect(ask).toHaveBeenCalledTimes(2);
  });

  it("does not pause when there was nothing to ask", async () => {
    const ask = vi.fn(async () => rec);
    const reader = integrityReader(ask, { limitMs: 2000, pauseMs: 30000 });
    expect(await reader({ time: null, sources: [] }, ["s"])).toBeNull();
    expect(await reader(db([]), ["s"])).not.toBeNull();
    expect(ask).toHaveBeenCalledTimes(1);
  });
});

describe("shades of the text of the parts of a line", () => {
  // The surfaces a row is read on, hover included: the panel and the hover colour of a row, per theme
  const LIGHT = { panel: "#fafafa", "panel ISA 101": "#e8e8e8", hover: "#e6e6e6" };
  const DARK = { panel: "#121417", "panel One Dark": "#21252b", "hover, dark theme": "#373d48" };
  const channel = (c: number) => (c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4);
  const luminance = (hex: string) => {
    const [r, g, b] = [1, 3, 5].map((i) => channel(parseInt(hex.slice(i, i + 2), 16) / 255));
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
  };
  const contrast = (a: string, b: string) => {
    const [high, low] = [luminance(a), luminance(b)].sort((x, y) => y - x);
    return (high + 0.05) / (low + 0.05);
  };

  it("reads at 4.5:1 or more on every surface of its theme, a row under the pointer included", () => {
    const source = readFileSync(`${process.cwd()}/src/features/ifl-diagram/components/ReceivedPanel.tsx`, "utf8");
    const block = source.slice(source.indexOf("const TEXT_CLASSES"), source.indexOf("};", source.indexOf("const TEXT_CLASSES")));
    let checked = 0;
    for (const tone of ["missing", "changed", "nonCredible", "rejected"]) {
      const line = block.split("\n").find((l) => l.trim().startsWith(`${tone}:`))!;
      const light = /(?:^|\s|")text-\[(#[0-9a-f]{6})\]/.exec(line)![1];
      const dark = /\[\.dark_&\]:text-\[(#[0-9a-f]{6})\]/.exec(line)![1];
      for (const [surface, colour] of Object.entries(LIGHT)) expect({ tone, surface, ratio: contrast(light, colour) >= 4.5 }).toEqual({ tone, surface, ratio: true });
      for (const [surface, colour] of Object.entries(DARK)) expect({ tone, surface, ratio: contrast(dark, colour) >= 4.5 }).toEqual({ tone, surface, ratio: true });
      checked++;
    }
    expect(checked).toBe(4);
  });
});
