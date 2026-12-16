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
 * those received so far, those received with another value than sent, and the largest transit delay.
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
  /** A message of that second took `RECEIVED_LIMITS.lateSeconds` or more to arrive. */
  late: boolean;
}

export interface ReceivedRow {
  source: string;
  destination: string;
  bars: ReceivedBar[];
  summary: { sent: number; received: number; changed: number; maxDelay: number };
  text: string;
  /** The destination misses messages or received changed values. */
  alert: boolean;
}

export const RECEIVED_LIMITS = {
  /** Largest number of names of one request: the back end refuses more. */
  maxSources: 20,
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
  // Never "100 %" while a message is missing
  return percent >= 99.5 ? `${Math.min(99.9, Math.floor(percent * 10) / 10).toFixed(1)} % received` : `${Math.round(percent)} % received`;
}

function summaryText(summary: ReceivedRow["summary"]): string {
  if (summary.sent === 0 && summary.received === 0) return "nothing sent";
  const parts = [shareText(summary.sent, summary.received)];
  if (summary.received > 0) parts.push(`delay up to ${delayText(summary.maxDelay)}`);
  if (summary.changed > 0) parts.push(`${summary.changed} value${summary.changed === 1 ? "" : "s"} changed`);
  return parts.join(", ");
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
      bars.push({ second, sent, received, changed, maxDelay, level, share, late });
      if (second < to - settle) {
        summary.sent += sent;
        summary.received += received;
        summary.changed += changed;
        summary.maxDelay = Math.max(summary.maxDelay, maxDelay);
      }
    }
    return {
      source: series.source,
      destination: series.destination,
      bars,
      summary,
      text: summaryText(summary),
      alert: summary.received < summary.sent || summary.changed > 0,
    };
  });
}

/**
 * The names to ask the back end for: the nodes on screen, those with the fewest links first (measurements come
 * from the ends of the network), within the limit of one request. A node that sends nothing costs nothing and
 * comes back without a row.
 */
export function sourcesOnScreen(svg: SVGSVGElement): { sources: string[]; onScreen: number } {
  const degree = new Map<string, number>();
  svg.querySelectorAll<SVGElement>("line[data-from][data-to]").forEach((line) => {
    for (const end of [line.dataset.from!, line.dataset.to!]) degree.set(end, (degree.get(end) ?? 0) + 1);
  });
  const names: string[] = [];
  svg.querySelectorAll<SVGElement>("circle[data-node], rect[data-node]").forEach((el) => {
    const name = el.dataset.node;
    if (name && el.style?.display !== "none" && !names.includes(name)) names.push(name);
  });
  const ordered = names
    .map((name, index) => ({ name, index, links: degree.get(name) ?? 0 }))
    .sort((a, b) => a.links - b.links || a.index - b.index)
    .map((entry) => entry.name);
  return { sources: ordered.slice(0, RECEIVED_LIMITS.maxSources), onScreen: names.length };
}
