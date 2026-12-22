/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * What the destinations received from the sources of measurements, as the Game Master back end reads it from the
 * database of the session (`/ifl-received`): per source, destination and second of emission, the messages sent,
 * those received so far, those received with another value or validity than sent, and the largest transit delay.
 */

/** [second of emission, sent, received, changed, largest delay in seconds] */
export type ReceivedSecond = [number, number, number, number, number];

export interface ReceivedSeries {
  source: string;
  destination: string;
  seconds: ReceivedSecond[];
}

export interface ReceivedReply {
  /** Simulation time of the reading; null before the first time step of the session. */
  time: number | null;
  /** The window: seconds `from` to `to - 1`. */
  from?: number;
  to?: number;
  sources: ReceivedSeries[];
}

export type BarLevel = "silent" | "all" | "part" | "none";

export interface ReceivedBar {
  second: number;
  sent: number;
  received: number;
  changed: number;
  maxDelay: number;
  level: BarLevel;
  /** Share of the messages of that second received so far, between 0 and 1. */
  share: number;
  /** Share of the messages of that second that arrived with another value or validity than sent, between 0 and 1. */
  changedShare: number;
  /** A message of that second took `RECEIVED_LIMITS.lateSeconds` or more to arrive. */
  late: boolean;
}

export interface ReceivedRow {
  source: string;
  destination: string;
  bars: ReceivedBar[];
  summary: { sent: number; received: number; changed: number; maxDelay: number };
  /** The whole line of the row. */
  text: string;
  /** The parts of `text`, each with what it tells: something missing, something that arrived changed, or neither. */
  parts: ReceivedPart[];
}

export type ReceivedTone = "plain" | "missing" | "changed";

export interface ReceivedPart {
  text: string;
  tone: ReceivedTone;
}

export const RECEIVED_LIMITS = {
  /** Largest number of names of one request: the back end refuses more. */
  maxSources: 20,
  /** Rows of the list in view when it scrolls: fewer than one request holds, so that a row coming into view is read. */
  rowsShown: 18,
  /** Simulated seconds shown. */
  span: 60,
  /** Last seconds of the window left out of the summary: their messages may still be on their way. */
  settle: 2,
  /** Transit delay from which a message is shown as late, in seconds. */
  lateSeconds: 1,
};

function levelOf(sent: number, received: number): BarLevel {
  if (sent === 0 && received === 0) return "silent";
  if (received >= sent) return "all";
  return received === 0 ? "none" : "part";
}

function delayText(seconds: number): string {
  if (seconds < 1) return `${seconds.toFixed(2)} s`;
  return seconds < 10 ? `${seconds.toFixed(1)} s` : `${Math.round(seconds)} s`;
}

function shareText(sent: number, received: number): string {
  if (received >= sent) return "all received";
  if (received === 0) return "nothing received";
  const percent = (100 * received) / sent;
  // Never "100 %" while a message is missing, nor "0 %" while one arrived
  if (percent < 0.1) return "<0.1 % received";
  if (percent < 1) return `${(Math.floor(percent * 10) / 10).toFixed(1)} % received`;
  return percent >= 99.5 ? `${Math.min(99.9, Math.floor(percent * 10) / 10).toFixed(1)} % received` : `${Math.round(percent)} % received`;
}

function changedText(received: number, changed: number): string {
  if (changed >= received) return "all changed";
  const percent = (100 * changed) / received;
  // Never "0 %" for a changed value, nor "100 %" while one arrived as sent
  if (percent < 0.1) return "<0.1 % changed";
  if (percent >= 99.5) return `${Math.min(99.9, Math.floor(percent * 10) / 10).toFixed(1)} % changed`;
  // One decimal below 10 %, as the figure reads once rounded: 9.97 % is "10 %"
  const tenths = Math.round(percent * 10) / 10;
  return tenths < 10 ? `${tenths.toFixed(1)} % changed` : `${Math.round(percent)} % changed`;
}

/** The line of a row: share received, largest delay, share of the values received that arrived changed. */
function summaryParts(summary: ReceivedRow["summary"]): ReceivedPart[] {
  if (summary.sent === 0 && summary.received === 0) return [{ text: "nothing sent", tone: "plain" }];
  const parts: ReceivedPart[] = [
    { text: shareText(summary.sent, summary.received), tone: summary.received < summary.sent ? "missing" : "plain" },
  ];
  if (summary.received > 0) parts.push({ text: `delay up to ${delayText(summary.maxDelay)}`, tone: "plain" });
  if (summary.received > 0 && summary.changed > 0) {
    parts.push({ text: changedText(summary.received, summary.changed), tone: "changed" });
  }
  return parts;
}

/** One row per source and destination, with a bar for each second of the window. */
export function receivedRows(reply: ReceivedReply, settle: number = RECEIVED_LIMITS.settle): ReceivedRow[] {
  if (reply.time === null || reply.from === undefined || reply.to === undefined) return [];
  const { from, to } = reply;
  return reply.sources.map((series) => {
    const bySecond = new Map(series.seconds.map((entry) => [entry[0], entry]));
    const bars: ReceivedBar[] = [];
    const summary = { sent: 0, received: 0, changed: 0, maxDelay: 0 };
    for (let second = from; second < to; second++) {
      const [, sent, received, changed, maxDelay] = bySecond.get(second) ?? [second, 0, 0, 0, 0];
      const level = levelOf(sent, received);
      const share = level === "silent" ? 0 : level === "all" ? 1 : received / sent;
      const late = received > 0 && maxDelay >= RECEIVED_LIMITS.lateSeconds;
      const changedShare = changed > 0 ? Math.min(1, changed / Math.max(sent, received)) : 0;
      bars.push({ second, sent, received, changed, maxDelay, level, share, changedShare, late });
      if (second < to - settle) {
        summary.sent += sent;
        summary.received += received;
        summary.changed += changed;
        summary.maxDelay = Math.max(summary.maxDelay, maxDelay);
      }
    }
    const parts = summaryParts(summary);
    return {
      source: series.source,
      destination: series.destination,
      bars,
      summary,
      text: parts.map((part) => part.text).join(", "),
      parts,
    };
  });
}

/** Smallest height of the changed part of a bar, in pixels: one changed value among many still shows. */
const CHANGED_MIN = 3;

/**
 * The bar of a second, in whole pixels: its height, of which the part at its top whose values arrived changed, and
 * the gap that sets this part apart from the rest, which is drawn in the colour of the second (the two are then told
 * by their place too, not by their colour alone). The bar is as tall as the share received, full only when nothing
 * is missing, and whole when nothing arrived (the panel draws it pale). The changed part has the share of the
 * messages sent that arrived changed, `CHANGED_MIN` pixels at least; it leaves two pixels to the colour of the
 * second while a value arrived as sent, one on a bar too short for more, and takes the whole bar when every value
 * received arrived changed.
 */
export function barParts(bar: ReceivedBar, height: number): { height: number; changed: number; gap: number } {
  if (bar.level === "silent") return { height: 0, changed: 0, gap: 0 };
  if (bar.level === "none") return { height, changed: 0, gap: 0 };
  const tall = bar.level === "all" ? height : Math.min(height - 1, Math.max(2, Math.round(bar.share * height)));
  if (bar.changed <= 0) return { height: tall, changed: 0, gap: 0 };
  if (bar.changed >= bar.received) return { height: tall, changed: tall, gap: 0 };
  const room = tall - 3;
  if (room < 1) return { height: tall, changed: 1, gap: 0 };
  const wanted = Math.max(CHANGED_MIN, Math.round(bar.changedShare * height));
  return { height: tall, changed: Math.min(wanted, room), gap: 1 };
}

const byName = new Intl.Collator("en", { numeric: true, sensitivity: "base" }).compare;

/**
 * The nodes on screen: the ends of the network first (a node with one neighbour, or none: measurements come from
 * there), then the other nodes; each group by name, the letters whatever their case and a number at its value.
 * A neighbour counts once, as for the hubs of the diagram: a link may be drawn in both directions.
 * The back end is asked for those the list shows, one request of them at a time (`sourcesWindow`).
 */
export function sourcesOnScreen(svg: SVGSVGElement): string[] {
  const neighbours = new Map<string, Set<string>>();
  const link = (from: string, to: string) => {
    const known = neighbours.get(from);
    if (known) known.add(to);
    else neighbours.set(from, new Set([to]));
  };
  svg.querySelectorAll<SVGElement>("line[data-from][data-to]").forEach((line) => {
    link(line.dataset.from!, line.dataset.to!);
    link(line.dataset.to!, line.dataset.from!);
  });
  const names = new Set<string>();
  svg.querySelectorAll<SVGElement>("circle[data-node], rect[data-node]").forEach((el) => {
    const name = el.dataset.node;
    if (name && el.style?.display !== "none") names.add(name);
  });
  const inside = (name: string) => ((neighbours.get(name)?.size ?? 0) > 1 ? 1 : 0);
  return [...names].sort((a, b) => inside(a) - inside(b) || byName(a, b));
}

export interface SourcesWindow {
  /** The names to ask the back end for, and to draw: the rows in view and the next ones. */
  sources: string[];
  /** Rank of the first of them among the names, from 0. */
  first: number;
  /** Rank of the first and of the last row in view, from 1, among the `of` names. */
  from: number;
  to: number;
  of: number;
  /** One request does not hold all the names: the list scrolls through them. */
  scrolls: boolean;
}

/**
 * The names the list shows when the row `top` (from 0) is at its top and `inView` rows fit in it: one request of
 * names from that row on, the last names at the end of the list. A row past the end is the last one: the view may
 * hold fewer nodes than when the list was scrolled.
 */
export function sourcesWindow(names: string[], top: number, inView: number = RECEIVED_LIMITS.rowsShown): SourcesWindow {
  const size = RECEIVED_LIMITS.maxSources;
  const of = names.length;
  if (of <= size) return { sources: names, first: 0, from: of > 0 ? 1 : 0, to: of, of, scrolls: false };
  const view = Number.isFinite(inView) ? Math.min(Math.max(1, Math.floor(inView)), size) : RECEIVED_LIMITS.rowsShown;
  const row = Number.isFinite(top) ? Math.min(Math.max(0, Math.floor(top)), of - view) : 0;
  const first = Math.min(row, of - size);
  return { sources: names.slice(first, first + size), first, from: row + 1, to: row + view, of, scrolls: true };
}

/** The row at the top of a list scrolled by `scrollTop`, its rows being `rowHeight` tall; from 0. */
export function topRow(scrollTop: number, rowHeight: number): number {
  if (!Number.isFinite(scrollTop) || !(rowHeight > 0)) return 0;
  return Math.max(0, Math.floor(scrollTop / rowHeight));
}

/** Whether two lists name the same sources in the same order. */
export function sameSources(a: string[], b: string[]): boolean {
  return a.length === b.length && a.every((name, index) => name === b[index]);
}

/** The rows of each source, in the order of the reply; a source that sent nothing has none. */
export function rowsBySource(rows: ReceivedRow[]): Map<string, ReceivedRow[]> {
  const bySource = new Map<string, ReceivedRow[]>();
  for (const row of rows) {
    const known = bySource.get(row.source);
    if (known) known.push(row);
    else bySource.set(row.source, [row]);
  }
  return bySource;
}

/**
 * The row that stands for a node where each node has one row: that of the destination that fares worst, by the share
 * received, then the values changed, then the largest delay; the first of the reply when they fare alike.
 * `rows` holds at least one row.
 */
export function worstRow(rows: ReceivedRow[]): ReceivedRow {
  const share = ({ summary }: ReceivedRow) => (summary.sent > 0 ? Math.min(1, summary.received / summary.sent) : 1);
  return rows.reduce((worst, row) => {
    const order =
      share(row) - share(worst) || worst.summary.changed - row.summary.changed || worst.summary.maxDelay - row.summary.maxDelay;
    return order < 0 ? row : worst;
  });
}
