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

/**
 * What the model says became of the non-credible messages (`get_integrity_record`, read through the Game Master):
 * per second of emission, [second, rejected, flagged, delivered, lost_in_reset, forged_rejected, forged_delivered].
 * The first four counts are of the messages of the source; a forged message is counted under the last two only.
 */
export type IntegritySecond = [number, number, number, number, number, number, number];

export interface IntegrityPair {
  source: string;
  destination: string;
  /** The seconds with a count other than 0, in increasing order. */
  seconds: IntegritySecond[];
  /**
   * Messages of the source rejected at each element or lost in the reset of a session that a check there ended, over
   * the seconds returned; beyond three elements in a second, under `OTHER_ELEMENTS`.
   */
  rejected_at: Record<string, number>;
}

export interface IntegrityRecordReply {
  /** Simulation time of the model when it answered. */
  time: number;
  /** The seconds the reply covers, both included: those asked within those the model keeps; null when none. */
  from: number | null;
  to: number | null;
  /** Messages of pairs beyond those the model can keep, not recorded. */
  overflow: number;
  /** Pairs left out of the reply for its size. */
  omitted: number;
  sources: IntegrityPair[];
}

/** A record with the seconds it was asked for: those the line of the panel sums up. */
export interface IntegrityReading {
  from: number;
  to: number;
  record: IntegrityRecordReply;
}

/**
 * What the record says of one second of a bar, made to agree with what the database says of it: the rejected
 * messages (lost at an element, by an integrity check or another function there, or in the reset of a session) are at
 * most those missing, the non-credible ones delivered at most those that arrived changed, the flagged ones at most
 * the non-credible ones. The received and changed counts of such a bar leave out the forged messages delivered.
 */
export interface BarIntegrity {
  rejected: number;
  nonCredible: number;
  flagged: number;
}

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
  /** Present when the record of the model covers that second (one of the seconds the line sums up). */
  integrity?: BarIntegrity;
}

/** The parts of the line of a row that come from the record: the sums of those of its bars, over the seconds the line sums up. */
export interface RowIntegrity {
  /**
   * Of what the database did not show received: `rejected`, what the model lost at an element (an integrity check, or
   * another function there) or in the reset of a session; `missing`, the rest (lost on the way, or still held).
   * Together they are `sent - received` of the line.
   */
  rejected: number;
  missing: number;
  /** What arrived changed, delivered non-credible; the rest of what arrived changed is `credible`. */
  nonCredible: number;
  credible: number;
  /** Non-credible messages delivered with their validity set to invalid by a check. */
  flagged: number;
  forgedRejected: number;
  forgedDelivered: number;
  /**
   * The element where every message of `rejected` was rejected or lost in a reset; null when there are several, or
   * when the line does not count every one the record gives.
   */
  rejectedAt: string | null;
}

export interface ReceivedRow {
  source: string;
  destination: string;
  bars: ReceivedBar[];
  summary: { sent: number; received: number; changed: number; maxDelay: number };
  /** The split given by the record of the model; null without a record that covers the row. */
  integrity: RowIntegrity | null;
  /** The whole line of the row. */
  text: string;
  /** The parts of `text`, each with what it tells: something missing, something that arrived changed, or neither. */
  parts: ReceivedPart[];
}

/**
 * What a part of the line tells: `missing` (without a record, the share received when messages are missing; with
 * one, what is neither received nor rejected), `rejected`, `changed` (changed and credible, or changed without a record), `nonCredible`, `forged`.
 */
export type ReceivedTone = "plain" | "missing" | "changed" | "nonCredible" | "rejected" | "forged";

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
  /** Seconds of emission the model keeps in its record: the latest one it saw and the ones before it. */
  recordSeconds: 120,
  /** Longest wait for the record, in milliseconds: past it the panel is drawn without it. */
  recordMs: 2000,
  /** Pause after the record could not be had (time limit, refusal, not a record), in milliseconds: it is not asked. */
  recordPauseMs: 30000,
};

/** The name under which the model counts the elements beyond the first three that rejected messages in a second. */
const OTHER_ELEMENTS = "(other elements)";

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

/** `part` of `whole` with `label`: "all" when it is all of it; never "0 %" for a part, nor "100 %" while some is not. */
function partText(whole: number, part: number, label: string): string {
  if (part >= whole) return `all ${label}`;
  const percent = (100 * part) / whole;
  if (percent < 0.1) return `<0.1 % ${label}`;
  if (percent >= 99.5) return `${Math.min(99.9, Math.floor(percent * 10) / 10).toFixed(1)} % ${label}`;
  // One decimal below 10 %, as the figure reads once rounded: 9.97 % is "10 %"
  const tenths = Math.round(percent * 10) / 10;
  return tenths < 10 ? `${tenths.toFixed(1)} % ${label}` : `${Math.round(percent)} % ${label}`;
}

function rejectedAtText(at: RowIntegrity["rejectedAt"]): string {
  return at ? ` at ${at}` : "";
}

/**
 * The line of a row, in the order of the parts of its bars from their foot: share received, largest delay, share of
 * the values received that arrived changed (with a record: credible, then non-credible), then with a record the
 * shares of the messages sent that were rejected and that are missing, and the forged messages apart.
 */
function summaryParts(summary: ReceivedRow["summary"], integrity: RowIntegrity | null): ReceivedPart[] {
  const forged: ReceivedPart[] = [];
  if (integrity && (integrity.forgedDelivered > 0 || integrity.forgedRejected > 0)) {
    const counts = [];
    if (integrity.forgedDelivered > 0) counts.push(`${integrity.forgedDelivered} delivered`);
    if (integrity.forgedRejected > 0) counts.push(`${integrity.forgedRejected} rejected`);
    forged.push({ text: `forged: ${counts.join(", ")}`, tone: "forged" });
  }
  if (summary.sent === 0 && summary.received === 0) return [{ text: "nothing sent", tone: "plain" }, ...forged];
  const missingTone = summary.received < summary.sent && !integrity ? "missing" : "plain";
  const parts: ReceivedPart[] = [{ text: shareText(summary.sent, summary.received), tone: missingTone }];
  if (summary.received > 0) parts.push({ text: `delay up to ${delayText(summary.maxDelay)}`, tone: "plain" });
  if (!integrity) {
    if (summary.received > 0 && summary.changed > 0) {
      parts.push({ text: partText(summary.received, summary.changed, "changed"), tone: "changed" });
    }
    return parts;
  }
  if (integrity.credible > 0) parts.push({ text: partText(summary.received, integrity.credible, "changed credible"), tone: "changed" });
  if (integrity.nonCredible > 0) {
    const flagged =
      integrity.flagged <= 0 ? "" : integrity.flagged >= integrity.nonCredible ? " (all flagged invalid)" : ` (${integrity.flagged} flagged invalid)`;
    parts.push({ text: partText(summary.received, integrity.nonCredible, "changed non-credible") + flagged, tone: "nonCredible" });
  }
  if (integrity.rejected > 0) {
    parts.push({ text: partText(summary.sent, integrity.rejected, "rejected") + rejectedAtText(integrity.rejectedAt), tone: "rejected" });
  }
  if (integrity.missing > 0) parts.push({ text: partText(summary.sent, integrity.missing, "missing"), tone: "missing" });
  return [...parts, ...forged];
}

/** The seconds the line of a row sums up, both included: those the record is asked for. Null when there are none. */
export function integrityWindow(reply: ReceivedReply, settle: number = RECEIVED_LIMITS.settle): { from: number; to: number } | null {
  if (reply.time === null || reply.from === undefined || reply.to === undefined) return null;
  const to = reply.to - settle - 1;
  return to >= reply.from ? { from: reply.from, to } : null;
}

/** The body of the request of the record for the sources of a reading, each once; null when there is nothing to ask. */
export function integrityRequest(
  reply: ReceivedReply,
  sources: string[],
  settle: number = RECEIVED_LIMITS.settle,
): { sources: string[]; from: number; to: number } | null {
  const window = integrityWindow(reply, settle);
  if (!window || sources.length === 0) return null;
  return { sources: [...new Set(sources)], ...window };
}

const isCount = (v: unknown): v is number => Number.isInteger(v) && (v as number) >= 0;

function isPair(entry: unknown): entry is IntegrityPair {
  if (typeof entry !== "object" || entry === null) return false;
  const e = entry as Record<string, unknown>;
  const at = e.rejected_at;
  return typeof e.source === "string" && typeof e.destination === "string" && Array.isArray(e.seconds)
    && e.seconds.every((row) => Array.isArray(row) && row.length === 7 && Number.isInteger(row[0]) && row.slice(1).every(isCount))
    && typeof at === "object" && at !== null && !Array.isArray(at) && Object.values(at).every(isCount);
}

/** Whether an answer is a record as the schema of the reply gives it, down to each count: anything else is no record. */
function isRecord(answer: unknown): answer is IntegrityRecordReply {
  if (typeof answer !== "object" || answer === null) return false;
  const r = answer as Record<string, unknown>;
  const bound = (v: unknown) => v === null || Number.isInteger(v);
  return typeof r.time === "number" && Number.isFinite(r.time) && bound(r.from) && bound(r.to)
    && isCount(r.overflow) && isCount(r.omitted) && Array.isArray(r.sources) && r.sources.every(isPair);
}

type Asked = { status: "none" } | { status: "failed" } | { status: "read"; reading: IntegrityReading };

async function askRecord(
  ask: (body: { sources: string[]; from: number; to: number }) => Promise<IntegrityRecordReply>,
  reply: ReceivedReply,
  sources: string[],
  limitMs: number,
  settle: number,
): Promise<Asked> {
  const body = integrityRequest(reply, sources, settle);
  if (!body) return { status: "none" };
  let timer: ReturnType<typeof setTimeout> | undefined;
  const limit = new Promise<null>((resolve) => { timer = setTimeout(() => resolve(null), limitMs); });
  try {
    // A failure of `ask`, at once or in its answer, is a refusal
    let asked: Promise<IntegrityRecordReply | null>;
    try {
      asked = Promise.resolve(ask(body)).catch(() => null);
    } catch {
      asked = Promise.resolve(null);
    }
    const answer = await Promise.race([asked, limit]);
    return isRecord(answer) ? { status: "read", reading: { from: body.from, to: body.to, record: answer } } : { status: "failed" };
  } finally {
    clearTimeout(timer);
  }
}

/**
 * The record of the model for the seconds the line sums up, read with `ask`. Null when it cannot be had: nothing to
 * ask, a refusal (outside Game Master mode, an orchestrator that does not know the command), an answer that is not
 * a record, or no answer within `limitMs`; an answer that comes later is not taken. Never fails.
 */
export async function readIntegrity(
  ask: (body: { sources: string[]; from: number; to: number }) => Promise<IntegrityRecordReply>,
  reply: ReceivedReply,
  sources: string[],
  limitMs: number = RECEIVED_LIMITS.recordMs,
  settle: number = RECEIVED_LIMITS.settle,
): Promise<IntegrityReading | null> {
  const asked = await askRecord(ask, reply, sources, limitMs, settle);
  return asked.status === "read" ? asked.reading : null;
}

/**
 * A reader of the record for the panel: as `readIntegrity`, but after a time limit, a refusal or an answer that is
 * not a record it does not ask again for `pauseMs`, and answers null at once meanwhile, so that the readings of the
 * database are shown without waiting and without the split while the record cannot be had.
 */
export function integrityReader(
  ask: (body: { sources: string[]; from: number; to: number }) => Promise<IntegrityRecordReply>,
  { limitMs = RECEIVED_LIMITS.recordMs, pauseMs = RECEIVED_LIMITS.recordPauseMs, settle = RECEIVED_LIMITS.settle } = {},
): (reply: ReceivedReply, sources: string[]) => Promise<IntegrityReading | null> {
  let pausedUntil = -Infinity;
  return async (reply, sources) => {
    if (Date.now() < pausedUntil) return null;
    const asked = await askRecord(ask, reply, sources, limitMs, settle);
    if (asked.status === "failed") pausedUntil = Date.now() + pauseMs;
    return asked.status === "read" ? asked.reading : null;
  };
}

/**
 * Whether the record answers for every second of `window`: it was asked for those seconds and covers them from the
 * first one. Above its last second the model recorded nothing: those seconds count as 0. A record that covers no
 * second answers for the window when the model is not so far ahead that the window could be older than what it keeps.
 */
function recordAnswers(reading: IntegrityReading, window: { from: number; to: number }): boolean {
  const { record } = reading;
  if (reading.from !== window.from || reading.to !== window.to) return false;
  if (record.from === null || record.to === null) {
    return Math.floor(record.time) - (RECEIVED_LIMITS.recordSeconds - 1) <= window.to;
  }
  return record.from === window.from && record.to <= window.to && record.to >= record.from;
}

/** The one element of `rejected_at` that counts `count` messages, all of them; null when they are at several. */
function onlyElement(at: Record<string, number>, count: number): string | null {
  const counted = Object.entries(at).filter(([, n]) => n > 0);
  if (counted.length !== 1) return null;
  const [name, n] = counted[0];
  return name !== OTHER_ELEMENTS && n === count ? name : null;
}

/**
 * One row per source and destination, with a bar for each second of the window. With a record of the model that
 * answers for the seconds the line sums up, what is missing and what is changed are split, second by second, and the
 * line says so; without one, or for a pair the record may not hold, the row is as the database alone gives it.
 */
export function receivedRows(
  reply: ReceivedReply,
  settle: number = RECEIVED_LIMITS.settle,
  reading: IntegrityReading | null = null,
): ReceivedRow[] {
  if (reply.time === null || reply.from === undefined || reply.to === undefined) return [];
  const { from, to } = reply;
  const window = integrityWindow(reply, settle);
  const answers = reading !== null && window !== null && recordAnswers(reading, window);
  // A pair the record does not give holds nothing, unless the record is not whole
  const whole = answers && reading.record.overflow === 0 && reading.record.omitted === 0;
  const pairs = new Map<string, IntegrityPair>();
  if (answers) {
    for (const pair of reading.record.sources) {
      const key = JSON.stringify([pair.source, pair.destination]);
      if (!pairs.has(key)) pairs.set(key, pair);
    }
  }
  return reply.sources.map((series) => {
    const pair = pairs.get(JSON.stringify([series.source, series.destination]));
    const split = answers && (pair !== undefined || whole);
    const recorded = new Map((pair?.seconds ?? []).map((entry) => [entry[0], entry]));
    const bySecond = new Map(series.seconds.map((entry) => [entry[0], entry]));
    const bars: ReceivedBar[] = [];
    const summary = { sent: 0, received: 0, changed: 0, maxDelay: 0 };
    let recordedRejected = 0;
    const integrity: RowIntegrity = {
      rejected: 0, missing: 0, nonCredible: 0, credible: 0, flagged: 0, forgedRejected: 0, forgedDelivered: 0, rejectedAt: null,
    };
    for (let second = from; second < to; second++) {
      const [, sent, dbReceived, dbChanged, maxDelay] = bySecond.get(second) ?? [second, 0, 0, 0, 0];
      const summed = second < to - settle;
      const [, rejected, flagged, delivered, lostInReset, forgedRejected, forgedDelivered] =
        (split && summed ? recorded.get(second) : undefined) ?? [second, 0, 0, 0, 0, 0, 0];
      // The database counts a forged message delivered as one received from the source: the record says how many
      const received = Math.max(0, dbReceived - forgedDelivered);
      const changed = forgedDelivered > 0 ? Math.min(dbChanged, received) : dbChanged;
      const level = levelOf(sent, received);
      const share = level === "silent" ? 0 : level === "all" ? 1 : received / sent;
      const late = received > 0 && maxDelay >= RECEIVED_LIMITS.lateSeconds;
      const changedShare = changed > 0 ? Math.min(1, changed / Math.max(sent, received)) : 0;
      const bar: ReceivedBar = { second, sent, received, changed, maxDelay, level, share, changedShare, late };
      if (split && summed) {
        // The model and the database count at different instants: the model's counts are held to the database's.
        // The line sums what the bars draw: a second that received more than it sent counts what it sent
        const counted = Math.min(received, sent);
        const missing = sent - counted;
        const changedReceived = Math.min(changed, received);
        const barRejected = Math.min(rejected + lostInReset, missing);
        const nonCredible = Math.min(delivered, changedReceived);
        bar.integrity = { rejected: barRejected, nonCredible, flagged: Math.min(flagged, nonCredible) };
        const countedChanged = Math.min(changedReceived, counted);
        const countedNonCredible = Math.min(nonCredible, countedChanged);
        summary.sent += sent;
        summary.received += counted;
        summary.changed += countedChanged;
        summary.maxDelay = Math.max(summary.maxDelay, maxDelay);
        integrity.rejected += barRejected;
        integrity.missing += missing - barRejected;
        recordedRejected += rejected + lostInReset;
        integrity.nonCredible += countedNonCredible;
        integrity.credible += countedChanged - countedNonCredible;
        integrity.flagged += Math.min(bar.integrity.flagged, countedNonCredible);
        integrity.forgedRejected += forgedRejected;
        integrity.forgedDelivered += forgedDelivered;
      } else if (summed) {
        summary.sent += sent;
        summary.received += received;
        summary.changed += changed;
        summary.maxDelay = Math.max(summary.maxDelay, maxDelay);
      }
      bars.push(bar);
    }
    if (split) {
      // rejected_at covers every second the record returned: an element is named only when the line counts every
      // rejection of the record, none cut to agree with the database, and the element counts them all
      const outside = (pair?.seconds ?? []).some(([second, rejected, , , lostInReset]) =>
        (second < from || second >= to - settle) && rejected + lostInReset > 0);
      if (integrity.rejected > 0 && integrity.rejected === recordedRejected && !outside) {
        integrity.rejectedAt = onlyElement(pair?.rejected_at ?? {}, recordedRejected);
      }
    }
    const parts = summaryParts(summary, split ? integrity : null);
    return {
      source: series.source,
      destination: series.destination,
      bars,
      summary,
      integrity: split ? integrity : null,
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
 * received arrived changed. `tall`, when given, is the height of the bar instead of the one of its share.
 */
export function barParts(bar: ReceivedBar, height: number, tall?: number): { height: number; changed: number; gap: number } {
  if (bar.level === "silent") return { height: 0, changed: 0, gap: 0 };
  if (bar.level === "none") return { height, changed: 0, gap: 0 };
  tall ??= bar.level === "all" ? height : Math.min(height - 1, Math.max(2, Math.round(bar.share * height)));
  if (bar.changed <= 0) return { height: tall, changed: 0, gap: 0 };
  if (bar.changed >= bar.received) return { height: tall, changed: tall, gap: 0 };
  const room = tall - 3;
  if (room < 1) return { height: tall, changed: 1, gap: 0 };
  const wanted = Math.max(CHANGED_MIN, Math.round(bar.changedShare * height));
  return { height: tall, changed: Math.min(wanted, room), gap: 1 };
}

/**
 * A part of the bar of a second, from the top of the bar, in whole pixels: `received` in the colour of the second,
 * `changed` (credible, or without a record), `nonCredible`, `rejected`, and `missing` (neither received nor rejected)
 * drawn only when nothing arrived (in a bar that shows a part received, what is missing is the empty room above it).
 */
export type BarTone = "received" | "changed" | "nonCredible" | "rejected" | "missing";

export interface BarSegment {
  tone: BarTone;
  y: number;
  height: number;
}

/**
 * The parts of the bar of a second, from its top, in whole pixels, each apart from the next by a gap of one pixel.
 * Without a record of that second, the bar of `barParts`. With one:
 * - the part rejected sits on the part received, apart by a gap; it reaches the top of the bar when nothing else is missing,
 *   and leaves at least one empty pixel above it otherwise. The part received then gives way to it when it has to:
 *   two pixels for the rejected part and its gap, three with a missing pixel. When nothing arrived the bar is whole:
 *   the rejected part at its foot, the missing part pale above it;
 * - the changed part of `barParts` is split, non-credible at its top, credible under it, apart by a gap, one pixel
 *   each at least. A changed part of two pixels has no room for the gap. When the part received has three or four
 *   pixels the changed part takes two of them, so that each part that is not 0 shows: on two pixels there is room for
 *   two parts only, non-credible and what arrived as sent, and the credible part is left out.
 */
export function barStack(bar: ReceivedBar, height: number): BarSegment[] {
  if (bar.level === "silent") return [];
  const integrity = bar.integrity;
  const absent = Math.max(0, bar.sent - bar.received);
  const rejected = integrity ? Math.min(integrity.rejected, absent) : 0;
  const missing = absent - rejected;
  const rejectedPixels = (room: number) => Math.min(Math.max(1, Math.round((rejected / bar.sent) * height)), room);

  if (bar.level === "none") {
    if (rejected === 0) return [{ tone: "missing", y: 0, height }];
    if (missing === 0) return [{ tone: "rejected", y: 0, height }];
    const r = rejectedPixels(height - 2);
    return [{ tone: "missing", y: 0, height: height - r - 1 }, { tone: "rejected", y: height - r, height: r }];
  }

  const parts = barParts(bar, height);
  let tall = parts.height;
  const segments: BarSegment[] = [];
  if (rejected > 0) {
    tall = Math.min(tall, height - (missing > 0 ? 3 : 2));
    const above = height - tall;
    const r = missing > 0 ? rejectedPixels(above - 2) : above - 1;
    segments.push({ tone: "rejected", y: above - 1 - r, height: r });
  }
  // The part received, as `barParts` draws it for that height
  const inner = tall === parts.height ? parts : barParts(bar, height, tall);
  const top = height - tall;
  const nonCredible = integrity ? Math.min(integrity.nonCredible, bar.changed, bar.received) : 0;
  const credible = Math.min(bar.changed, bar.received) - nonCredible;
  let changed = inner.changed;
  let gap = inner.gap;
  // Both changed parts get a pixel once the part received has three: two for them, one for what arrived as sent
  if (nonCredible > 0 && credible > 0 && changed < 2 && tall >= 3) {
    changed = 2;
    gap = tall >= 4 ? 1 : 0;
  }
  if (changed > 0) {
    if (nonCredible === 0 || credible === 0) {
      segments.push({ tone: nonCredible > 0 ? "nonCredible" : "changed", y: top, height: changed });
    } else if (changed >= 3) {
      const n = Math.min(Math.max(1, Math.round((nonCredible / (nonCredible + credible)) * (changed - 1))), changed - 2);
      segments.push({ tone: "nonCredible", y: top, height: n }, { tone: "changed", y: top + n + 1, height: changed - n - 1 });
    } else if (changed === 2) {
      segments.push({ tone: "nonCredible", y: top, height: 1 }, { tone: "changed", y: top + 1, height: 1 });
    } else {
      segments.push({ tone: "nonCredible", y: top, height: 1 });
    }
  }
  const rest = tall - changed - gap;
  if (rest > 0) segments.push({ tone: "received", y: top + changed + gap, height: rest });
  return segments;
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
