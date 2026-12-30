/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * What the orchestrator says an element of the information flow model is doing (`get_node_state`,
 * `get_link_state`, `get_network_state`), read for the card of the element and for the marks of the diagram.
 * The times of a state are simulation times; they are shown as what is left from the time of the reply.
 */

type Json = Record<string, unknown>;

export interface ElementState {
  available?: boolean;
  delay_function?: Json;
  drop_function?: Json;
  corruption_functions?: Json[];
  integrity_contingencies?: Json[];
  /** Messages that the element keeps until the end of a stall of its queue is known; absent when there are none. */
  held_messages?: number;
  /**
   * The backup path, only on an element that has one: whether it carries the messages and whether its own loss lets
   * them through, at the time of the reply; when it carries (`carries_from`, `carries_until`), when known.
   */
  backup?: Json;
}

export interface ElementStateReply {
  time: number;
  state: ElementState;
}

export interface Contingency {
  /** The pattern as the command names it. */
  name: string;
  /** For an integrity contingency: its effect and the values it changed so far. */
  detail: string | null;
  /** False for a contingency sent with a delay that has not elapsed. */
  inForce: boolean;
  /** Seconds before it starts; null once in force. */
  startsIn: number | null;
  /** Seconds before it ends; null when it has no end. */
  endsIn: number | null;
}

export type Mark = "none" | "contingency" | "rerouted" | "out";

export interface StateLine {
  label: string;
  value: string;
  alert?: boolean;
}

const YEAR = 365 * 86400;

function isObject(value: unknown): value is Json {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function numberOf(value: unknown): number | null {
  return typeof value === "number" && Number.isFinite(value) ? value : null;
}

function objectsOf(value: unknown): Json[] {
  return Array.isArray(value) ? value.filter(isObject) : [];
}

/** A duration for a reader: one decimal under ten seconds, then the two largest units. */
export function formatDuration(seconds: number): string {
  const s = Math.max(0, seconds);
  if (s >= YEAR) return "more than a year";
  if (Math.round(s * 10) < 100) return `${s.toFixed(1)} s`;
  if (s < 59.5) return `${Math.round(s)} s`;
  const whole = Math.round(s);
  if (whole < 3600) return `${Math.floor(whole / 60)} min ${whole % 60} s`;
  if (whole < 86400) return `${Math.floor(whole / 3600)} h ${Math.floor((whole % 3600) / 60)} min`;
  return `${Math.floor(whole / 86400)} d ${Math.floor((whole % 86400) / 3600)} h`;
}

/** The contingency of an entry that carries a pattern and its window; null once the window is over. */
function contingencyOf(entry: Json, time: number, detail: string | null): Contingency | null {
  const from = numberOf(entry.from);
  const to = numberOf(entry.to);
  if (to !== null && to <= time) return null;
  const inForce = from === null || from <= time;
  return {
    name: String(entry.pattern),
    detail,
    inForce,
    startsIn: inForce ? null : from! - time,
    endsIn: to === null ? null : to - time,
  };
}

/** What a selective loss did so far, from its state; null for the state of anything else. */
function selectiveDetail(state: unknown): string | null {
  if (!isObject(state)) return null;
  const selected = numberOf(state.selected);
  const lost = numberOf(state.lost);
  if (selected === null || lost === null) return null;
  return `${selected.toLocaleString("en-US")} messages selected, ${lost.toLocaleString("en-US")} lost`;
}

/** Drop patterns of a drop-function state: on the function itself, under a pattern, or in a combined function. */
function dropPatterns(state: Json, time: number, into: Contingency[]): void {
  if (typeof state.pattern === "string") {
    const found = contingencyOf(state, time, selectiveDetail(state.overlay));
    if (found) into.push(found);
  }
  if (isObject(state.base)) dropPatterns(state.base, time, into);
  for (const member of objectsOf(state.functions)) dropPatterns(member, time, into);
}

/** The selective losses configured on the element, in the order of the function (that of a pattern is said by it). */
function selectiveLosses(state: Json, into: string[]): void {
  const detail = typeof state.pattern === "string" ? null : selectiveDetail(state);
  if (detail) into.push(detail);
  if (isObject(state.base)) selectiveLosses(state.base, into);
  for (const member of objectsOf(state.functions)) selectiveLosses(member, into);
}

/** The loss processes of a drop-function state, in the order of the function. */
function lossProcesses(state: Json, into: Json[]): void {
  if (typeof state.state === "string") into.push(state);
  if (isObject(state.base)) lossProcesses(state.base, into);
  for (const member of objectsOf(state.functions)) lossProcesses(member, into);
}

/**
 * Forged messages that the node sends: where to, how many per second, their credibility, filler or listed messages,
 * then those sent and, among those whose path ended, those that reached the destination, were rejected or were lost
 * (a part of 0 is not named).
 */
function forgedDetail(entry: Json): string | null {
  const count = (n: number) => n.toLocaleString("en-US");
  // A rate below one: its significant digits, so that a slow one does not read 0
  const rateOf = (n: number) => (n < 1 ? n.toLocaleString("en-US", { maximumSignificantDigits: 3 }) : count(n));
  const rate = numberOf(entry.rate);
  const listed = numberOf(entry.messages);
  const sent = numberOf(entry.sent);
  const head = [
    typeof entry.destination === "string" ? `to ${entry.destination}` : "",
    rate !== null ? `${rateOf(rate)} per s` : "",
    entry.credibility === "non_credible" ? "non-credible" : entry.credibility === "credible" ? "credible" : "",
    listed === null ? "" : listed > 0 ? `${count(listed)} listed message${listed === 1 ? "" : "s"}` : "filler messages",
  ].filter((part) => part !== "");
  const parts = [
    sent !== null ? `${count(sent)} sent` : "",
    ...([["reached_destination", "reached the destination"], ["rejected", "rejected"], ["lost", "lost"]] as const).map(([key, words]) => {
      const n = numberOf(entry[key]);
      return n !== null && n > 0 ? `${count(n)} ${words}` : "";
    }),
  ].filter((part) => part !== "");
  if (head.length === 0) return parts.length === 0 ? null : parts.join(", ");
  return parts.length === 0 ? head.join(", ") : `${head.join(", ")}: ${parts.join(", ")}`;
}

function integrityDetail(entry: Json): string | null {
  if (entry.pattern === "forged_messages") return forgedDetail(entry);
  const changed = numberOf(entry.corrupted) ?? 0;
  return `${String(entry.effect)}, ${changed.toLocaleString("en-US")} values changed`;
}

/** The contingencies that act on the element or are scheduled on it: queue patterns, drop patterns, integrity. */
export function contingenciesOf(state: ElementState, time: number): Contingency[] {
  const found: Contingency[] = [];
  for (const pattern of objectsOf(state.delay_function?.patterns)) {
    const entry = contingencyOf(pattern, time, null);
    if (entry) found.push(entry);
  }
  if (isObject(state.drop_function)) dropPatterns(state.drop_function, time, found);
  for (const integrity of objectsOf(state.integrity_contingencies)) {
    const entry = contingencyOf(integrity, time, integrityDetail(integrity));
    if (entry) found.push(entry);
  }
  return found;
}

/**
 * How the diagram shows the element: out of service, carried by its backup path, under a contingency in force, or as
 * usual. A backup that carries says more than the failure of the primary that made it carry.
 */
export function markOf(state: ElementState, time: number): Mark {
  if (state.available === false) return "out";
  if (isObject(state.backup) && state.backup.carrying === true) return "rerouted";
  return contingenciesOf(state, time).some((c) => c.inForce) ? "contingency" : "none";
}

function contingencyText(c: Contingency): string {
  const name = c.detail ? `${c.name} (${c.detail})` : c.name;
  if (!c.inForce) return `${name}, starts in ${formatDuration(c.startsIn ?? 0)}`;
  return c.endsIn === null ? `${name}, no end` : `${name}, ends in ${formatDuration(c.endsIn)}`;
}

function queueLines(queue: Json, time: number): StateLine[] {
  const lines: StateLine[] = [];
  const servers = numberOf(queue.servers);
  if (servers === null) return lines;
  const mode = queue.mode === "steady_state" ? "steady state" : typeof queue.mode === "string" ? queue.mode : null;
  const count = `${servers} server${servers === 1 ? "" : "s"}`;
  lines.push({ label: "Queue", value: mode ? `${mode}, ${count}` : count });
  const served = numberOf(queue.served);
  const dropped = numberOf(queue.dropped);
  if (served !== null && dropped !== null) {
    lines.push({
      label: "Messages",
      value: `${served.toLocaleString("en-US")} delivered, ${dropped.toLocaleString("en-US")} lost by the buffer`,
    });
  }
  const utilisation = numberOf(queue.utilisation);
  if (utilisation !== null) {
    lines.push({ label: "Utilisation", value: `${(utilisation * 100).toFixed(1)} % since the start` });
  }
  const paused = numberOf(queue.paused_until);
  if (paused !== null && paused > time) {
    lines.push({ label: "Paused", value: `for another ${formatDuration(paused - time)}`, alert: true });
  }
  const busy = numberOf(queue.busy_until);
  if (busy !== null && busy > time) {
    lines.push({ label: "Backlog", value: `work scheduled for another ${formatDuration(busy - time)}` });
  }
  return lines;
}

/** The messages that the element holds for the end of a stall; null when it holds none. */
export function heldLine(state: ElementState): StateLine | null {
  const held = numberOf(state.held_messages);
  if (held === null || held <= 0) return null;
  const count = held.toLocaleString("en-US");
  return { label: "Held", value: `${count} message${held === 1 ? "" : "s"} held`, alert: true };
}

/**
 * The backup path of the element: carrying, with the end of it when known, or idle, with the time left before it
 * carries during a switchover. A backup whose own loss stops the messages while it should carry is "down", as an
 * alert: nothing gets through; while the primary works, an idle backup that is unavailable is only said.
 * Null on an element without one.
 */
export function backupLine(state: ElementState, time: number): StateLine | null {
  const backup = state.backup;
  if (!isObject(backup)) return null;
  const label = "Backup path";
  const up = backup.available !== false;
  if (backup.carrying === true) {
    const until = numberOf(backup.carries_until);
    if (!up) {
      return { label, value: until === null ? "backup down, end not known" : `backup down, primary back in ${formatDuration(until - time)}`, alert: true };
    }
    return { label, value: until === null ? "carrying, end not known" : `carrying, ends in ${formatDuration(until - time)}` };
  }
  // A start within one switchover from now is that of an outage of the primary already under way
  const from = numberOf(backup.carries_from);
  const switchover = numberOf(backup.switchover);
  const soon = from !== null && switchover !== null && from > time && from - time <= switchover;
  const value = soon ? `idle, carries in ${formatDuration(from! - time)}` : "idle";
  if (up) return { label, value };
  return soon ? { label, value: `${value}, backup unavailable`, alert: true } : { label, value: `${value}, backup unavailable` };
}

function lossLine(process: Json, time: number): StateLine {
  const state = String(process.state);
  const next = numberOf(process.next_transition);
  const value = next !== null && next > time ? `${state}, next change in ${formatDuration(next - time)}` : state;
  return state === "bad" || state === "down"
    ? { label: "Loss process", value, alert: true }
    : { label: "Loss process", value };
}

function integrityFunctionLine(entry: Json): StateLine {
  const active = entry.active === true ? "active" : "inactive";
  const changed = numberOf(entry.corrupted) ?? 0;
  return {
    label: "Integrity function",
    value: `${String(entry.effect)}, ${active}, ${changed.toLocaleString("en-US")} values changed`,
  };
}

/**
 * A plausibility check of the element (corruption function "plausibility_check"): which check it is (what it selects,
 * its range and rate, its action when not "flag"), then what it judged and rejected, by criterion; null for the state
 * of another function.
 */
function plausibilityCheckLine(entry: Json): StateLine | null {
  if (entry.type !== "plausibility_check") return null;
  const description = isObject(entry.description) ? entry.description : {};
  const texts = (value: unknown): string[] => (Array.isArray(value) ? value.map(String) : []);
  const listed = (value: unknown): string => {
    const all = texts(value);
    return all.length > 2 ? `${all[0]} +${all.length - 1}` : all.join(", ");
  };
  const topics = listed(description.topics);
  const share = numberOf(description.share);
  const selection = [listed(description.signals), topics && `in ${topics}`, texts(description.kinds).join("/"), share !== null ? `share ${share}` : ""]
    .filter((part) => part !== "")
    .join(" ");
  const p = isObject(description.plausibility) ? description.plausibility : {};
  const [min, max, rate] = [numberOf(p.min), numberOf(p.max), numberOf(p.max_rate)];
  const tests = [
    min !== null && max !== null ? `${min} to ${max}` : min !== null ? `${min} or more` : max !== null ? `up to ${max}` : "",
    rate !== null ? `rate ${rate}/s` : "",
  ].filter((part) => part !== "").join(", ");
  const action = typeof description.action === "string" && description.action !== "flag" ? description.action : "";
  const which = [selection, tests, action].filter((part) => part !== "").join("; ");
  const judged = numberOf(entry.judged) ?? 0;
  const rejected = numberOf(entry.rejected) ?? 0;
  const by = isObject(entry.rejected_by) ? entry.rejected_by : {};
  const criteria = ["finite", "quality", "range", "rate"]
    .map((name) => [name, numberOf(by[name]) ?? 0] as const)
    .filter(([, n]) => n > 0)
    .map(([name, n]) => `${name} ${n.toLocaleString("en-US")}`);
  let value = `${judged.toLocaleString("en-US")} judged, ${rejected.toLocaleString("en-US")} rejected`;
  if (criteria.length > 0) value += ` (${criteria.join(", ")})`;
  const notFlagged = numberOf(entry.not_flagged) ?? 0;
  if (notFlagged > 0) value += `, ${notFlagged.toLocaleString("en-US")} without quality information to flag`;
  const over = numberOf(entry.over_max_signals) ?? 0;
  if (over > 0) value += `, ${over.toLocaleString("en-US")} judged without a reference (beyond max_signals)`;
  return { label: "Plausibility check", value: which === "" ? value : `${which}: ${value}` };
}

/** The lines of the state section of a card, in reading order: status, contingencies, backup path, queue, loss, integrity. */
export function stateLines(reply: ElementStateReply): StateLine[] {
  const { state, time } = reply;
  const lines: StateLine[] = [
    state.available === false
      ? { label: "Status", value: "Out of service", alert: true }
      : { label: "Status", value: "In service" },
  ];
  const contingencies = contingenciesOf(state, time);
  const inForce = contingencies.filter((c) => c.inForce);
  if (inForce.length === 0) lines.push({ label: "In force", value: "no contingency" });
  for (const c of inForce) lines.push({ label: "In force", value: contingencyText(c), alert: true });
  for (const c of contingencies.filter((entry) => !entry.inForce)) {
    lines.push({ label: "Scheduled", value: contingencyText(c) });
  }
  const backup = backupLine(state, time);
  if (backup) lines.push(backup);
  if (isObject(state.delay_function)) lines.push(...queueLines(state.delay_function, time));
  const held = heldLine(state);
  if (held) lines.push(held);
  if (isObject(state.drop_function)) {
    const processes: Json[] = [];
    lossProcesses(state.drop_function, processes);
    for (const process of processes) lines.push(lossLine(process, time));
    const selective: string[] = [];
    selectiveLosses(state.drop_function, selective);
    for (const value of selective) lines.push({ label: "Selective loss", value });
  }
  for (const entry of objectsOf(state.corruption_functions)) {
    if (typeof entry.effect === "string") lines.push(integrityFunctionLine(entry));
    const check = plausibilityCheckLine(entry);
    if (check) lines.push(check);
  }
  return lines;
}
