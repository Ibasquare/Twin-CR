/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createMemo, createSignal, createUniqueId, For, onCleanup, Show } from "solid-js";
import { backendPost } from "@/services/backend";
import { useIflContext } from "../hooks/useIflContext";
import {
  RECEIVED_LIMITS,
  barStack,
  integrityReader,
  receivedRows,
  rowsBySource,
  sameSources,
  sourcesOnScreen,
  sourcesWindow,
  topRow,
  worstRow,
  type BarTone,
  type IntegrityReading,
  type IntegrityRecordReply,
  type ReceivedBar,
  type ReceivedReply,
  type ReceivedRow,
  type ReceivedTone,
} from "../model/receivedView";
import { startPolling, type Polling } from "../model/statePolling";

// The reading costs the database of the session a query on the traffic of the sources shown: it is made every
// five seconds, and only while the panel is open; while the list is scrolled, at most once in `afterScrollMs`.
const TIMES = { everyMs: 5000, afterFailureMs: 10000, afterScrollMs: 150 };
// In a list that scrolls every node takes one row of this height, in pixels: the place of a row tells its node
const ROW_HEIGHT = 24;
const BAR_WIDTH = 3;
const BAR_HEIGHT = 16;
// Violet for the values that arrived changed: it stands apart from the four other colours, also for a reader who
// does not tell red from green or blue from yellow. Blue for the rejected messages (lost at an element, or in the reset
// of a session) and magenta for the values delivered non-credible, which the record of the model tells apart (Game
// Master mode): each at 3:1 or more on the light and the dark surfaces of the panel, and apart from the colours a part
// can touch in a bar under the simulated deficiencies of red-green vision. The line of text names every part: no part
// is told by its colour alone; its text takes a shade of the same hue (TEXT_CLASSES).
const COLOURS = {
  all: "#0f9d8f", part: "#d9722e", none: "#c62828", late: "#e0a800", changed: "#8b5cf6", nonCredible: "#dd13c7", rejected: "#4570a8",
};

interface Props {
  /** The diagram, to know which nodes are on screen. */
  svg: () => SVGSVGElement | null;
}

function errorMessage(error: unknown): string {
  return error instanceof Error && error.message ? error.message : String(error);
}

function barTitle(bar: ReceivedBar): string {
  if (bar.level === "silent") return `t = ${bar.second} s: nothing sent`;
  const late = bar.late ? " (late)" : "";
  const delay = bar.received > 0 ? `, delay up to ${bar.maxDelay.toFixed(2)} s${late}` : "";
  const integrity = bar.integrity;
  if (!integrity) {
    const changed = bar.changed > 0 ? `, ${bar.changed} changed` : "";
    return `t = ${bar.second} s: ${bar.received} of ${bar.sent} received${delay}${changed}`;
  }
  const changed = Math.min(bar.changed, bar.received);
  const missing = Math.max(0, bar.sent - bar.received);
  const counts = [
    [changed - integrity.nonCredible, "changed credible"],
    [integrity.nonCredible, integrity.flagged > 0 ? `changed non-credible (${integrity.flagged} flagged invalid)` : "changed non-credible"],
    [integrity.rejected, "rejected"],
    [missing - integrity.rejected, "missing"],
  ] as const;
  const parts = counts.filter(([n]) => n > 0).map(([n, what]) => `, ${n} ${what}`).join("");
  return `t = ${bar.second} s: ${bar.received} of ${bar.sent} received${delay}${parts}`;
}

function toneColour(tone: BarTone, bar: ReceivedBar): string {
  if (tone === "received") return bar.late ? COLOURS.late : COLOURS[bar.level as "all" | "part"];
  if (tone === "missing") return COLOURS.none;
  return COLOURS[tone];
}

// The text of a part in the hue of its part of the bar, a shade darker on the light surfaces of the panel and lighter
// on the dark ones, at 4.5:1 or more on each, a row under the pointer included (#fafafa, #e8e8e8 and the hover colour
// #e6e6e6 for the light themes; #121417, #21252b and the hover colour of the dark theme #373d48 for the dark ones).
// The dark shades follow the theme class that Argus sets on the page (.dark, .one-dark): its `dark:` variant follows
// the system setting, not the theme chosen.
const TEXT_CLASSES: Record<ReceivedTone, string> = {
  plain: "",
  missing: "text-[#ce031f] [.dark_&]:text-[#ff837a] [.one-dark_&]:text-[#ff837a]",
  changed: "text-[#7744de] [.dark_&]:text-[#af98ff] [.one-dark_&]:text-[#af98ff]",
  nonCredible: "text-[#bb03a8] [.dark_&]:text-[#ff71e8] [.one-dark_&]:text-[#ff71e8]",
  rejected: "text-[#3d679e] [.dark_&]:text-[#7cabe6] [.one-dark_&]:text-[#7cabe6]",
  forged: "font-semibold",
};

const Strip: Component<{ row: ReceivedRow }> = (props) => (
  <svg
    width={props.row.bars.length * BAR_WIDTH}
    height={BAR_HEIGHT + 4}
    class="shrink-0"
    data-testid="ifl-received-strip"
  >
    <For each={props.row.bars}>
      {(bar, index) => (
        <Show when={bar.level !== "silent"}>
          <g>
            <title>{barTitle(bar)}</title>
            {/* From the top of the bar: rejected, non-credible, changed, then the rest of it; or missing when nothing arrived */}
            <For each={barStack(bar, BAR_HEIGHT)}>
              {(segment) => (
                <rect
                  x={index() * BAR_WIDTH}
                  y={4 + segment.y}
                  width={BAR_WIDTH - 1}
                  height={segment.height}
                  fill={toneColour(segment.tone, bar)}
                  opacity={segment.tone === "missing" ? 0.35 : 1}
                />
              )}
            </For>
          </g>
        </Show>
      )}
    </For>
  </svg>
);

const ROW_CLASS = "flex items-center gap-2 w-full text-left hover:bg-[var(--theme-hover)] rounded px-1";

interface NodeRowsProps {
  name: string;
  rows: ReceivedRow[] | undefined;
  /** A reply named the node. */
  read: boolean;
  /** One row for the node, of its destination that fares worst, instead of one row per destination. */
  single: boolean;
  onOpen: () => void;
}

/**
 * The rows of one node: one per destination, or one that says the node sent nothing, or was not read yet. In a list
 * that scrolls a node has one row, since the place of a row tells its node. A click opens the card of the node; the
 * rows carry no tooltip, which would cover the next ones under a pointer that rests on the list to scroll it.
 */
const NodeRows: Component<NodeRowsProps> = (props) => {
  const drawn = () => (props.rows && props.single ? [worstRow(props.rows)] : props.rows);
  const others = () => (props.single && props.rows ? props.rows.length - 1 : 0);
  return (
    <Show
      when={drawn()}
      fallback={
        <button class={ROW_CLASS} style={{ height: `${ROW_HEIGHT}px` }} onClick={props.onOpen}>
          <span class="w-36 shrink-0 truncate">{props.name}</span>
          <span class="whitespace-nowrap text-text-muted">{props.read ? "nothing sent" : "…"}</span>
        </button>
      }
    >
      <For each={drawn()}>
        {(row) => (
          <button class={ROW_CLASS} style={{ height: `${ROW_HEIGHT}px` }} onClick={props.onOpen}>
            <span class="w-36 shrink-0 truncate">
              {row.source} <span class="text-text-muted">→ {row.destination}</span>
            </span>
            <Strip row={row} />
            <span class="whitespace-nowrap">
              <For each={row.parts}>
                {(part, index) => (
                  <>
                    {index() > 0 ? ", " : ""}
                    <span class={TEXT_CLASSES[part.tone]}>
                      {part.text}
                    </span>
                  </>
                )}
              </For>
            </span>
            <Show when={others() > 0}>
              <span class="whitespace-nowrap text-text-muted">(worst of {others() + 1} destinations)</span>
            </Show>
          </button>
        )}
      </For>
    </Show>
  );
};

/**
 * The panel "Nodes" of the diagram: the nodes on screen, the ends of the network first and by name, and for each
 * what its destinations received from it over the last minute: the share of the messages received, the delay, and
 * the values that arrived changed. When one request does not hold the nodes on screen, the list scrolls through all
 * of them: only those in view are drawn and read, and a node has one row. Closed until asked for.
 */
export const ReceivedPanel: Component<Props> = (props) => {
  const ctx = useIflContext();
  const [open, setOpen] = createSignal(false);
  // The reply with the names it was asked for, and the record of the model for it when there is one: a node is read
  // once a reply names it
  const [listed, setListed] = createSignal<{ reply: ReceivedReply; sources: string[]; integrity: IntegrityReading | null } | null>(null);
  const reply = () => listed()?.reply ?? null;
  const [error, setError] = createSignal<string | null>(null);
  const [names, setNames] = createSignal<string[]>([]);
  // The row at the top of the list and the rows that fit in it, as the list was last scrolled and measured
  const [top, setTop] = createSignal(0);
  const [inView, setInView] = createSignal(RECEIVED_LIMITS.rowsShown);
  const shown = createMemo(() => sourcesWindow(names(), top(), inView()));
  const bySource = createMemo(() => {
    const current = listed();
    return current ? rowsBySource(receivedRows(current.reply, RECEIVED_LIMITS.settle, current.integrity)) : new Map<string, ReceivedRow[]>();
  });
  // The legend names the parts of the record when a row shows them. Violet is "value changed" in every row: in a row
  // with the split those values are the credible ones (the line says "changed credible"), in a row without it their
  // credibility is not known
  const split = createMemo(() => [...bySource().values()].some((rows) => rows.some((row) => row.integrity !== null)));
  const readNames = createMemo(() => new Set(listed()?.sources ?? []));
  // The record is not asked for 30 s after it could not be had: the readings are then shown at once, without the
  // split. A question given up is not cancelled (the back end helpers take no signal); its answer is not used.
  const readRecord = integrityReader((body) => backendPost<IntegrityRecordReply>("/ifl-integrity-record?requester=argus", body));
  let polling: Polling | null = null;
  let soon: ReturnType<typeof setTimeout> | null = null;
  // The names of the last request, answered or not, and the opening of the panel it was made for
  let asked: string[] = [];
  let opening = 0;
  let rowsBox: HTMLDivElement | undefined;
  const placeId = createUniqueId();

  /** Where the list stands: the row at its top, and how many rows fit in it. */
  function place() {
    if (!rowsBox) return;
    // A row that shows in part counts: at the end of the list the last row is then the last name
    if (rowsBox.clientHeight >= ROW_HEIGHT) setInView(Math.ceil(rowsBox.clientHeight / ROW_HEIGHT));
    setTop(topRow(rowsBox.scrollTop, ROW_HEIGHT));
  }

  /** A reading for the names the list shows now, not sooner than `afterScrollMs` after it was found wanting. */
  function readSoon() {
    if (soon !== null || sameSources(shown().sources, asked)) return;
    soon = setTimeout(() => {
      soon = null;
      polling?.now();
    }, TIMES.afterScrollMs);
  }

  async function read() {
    const svg = props.svg();
    if (!svg) return;
    const mine = opening;
    const onScreen = sourcesOnScreen(svg);
    if (!sameSources(onScreen, names())) setNames(onScreen);
    // A view with fewer nodes has a shorter list, which may stand elsewhere
    place();
    const { sources } = shown();
    asked = sources;
    if (sources.length === 0) {
      setListed(null);
      return;
    }
    try {
      const answer = await backendPost<ReceivedReply>("/ifl-received?requester=argus", { sources, span: RECEIVED_LIMITS.span });
      // The panel was closed meanwhile, and maybe opened again: this answer is of a reading that was given up
      if (mine !== opening) return;
      // The record of the model for the seconds this answer sums up; without it, after a refusal or past its time
      // limit, the rows are those of the database alone
      const integrity = await readRecord(answer, sources);
      if (mine !== opening) return;
      // The list may have moved meanwhile: the rows still in view are of this answer, the others of the next one
      setListed({ reply: answer, sources, integrity });
      setError(null);
      readSoon();
    } catch (cause) {
      if (mine === opening) {
        asked = [];
        setListed(null);
        setError(errorMessage(cause));
      }
      throw cause;
    }
  }

  /** The list was scrolled: the names follow at once, their rows with a reading that is not asked for at each step. */
  function onScroll() {
    place();
    readSoon();
  }

  /** A click on a row opens the card of its node. The list takes the focus: a row leaves the page once scrolled away. */
  function openCard(name: string) {
    rowsBox?.focus({ preventScroll: true });
    ctx.setSelected({ elementType: "node", nodeId: name });
  }

  function stop() {
    opening += 1;
    asked = [];
    polling?.();
    polling = null;
    if (soon !== null) clearTimeout(soon);
    soon = null;
  }

  function toggle() {
    stop();
    const next = !open();
    setOpen(next);
    if (next) polling = startPolling(read, TIMES);
  }

  onCleanup(stop);

  return (
    <div
      class="absolute top-3 left-3 z-30 bg-popover-bg border border-border rounded text-[11px] text-text shadow-popout"
      data-testid="ifl-received-panel"
    >
      <button
        class="flex items-center gap-2 px-2 py-1 w-full text-left hover:opacity-80"
        title="The nodes on screen, and what the destinations received from them; a click on a node opens its card"
        onClick={toggle}
      >
        <span class="font-mono">{open() ? "▾" : "▸"}</span>
        <span class="font-semibold tracking-wide">Nodes</span>
        <Show when={open() && reply()?.time != null}>
          <span class="ml-auto font-mono text-text-muted">t = {Math.floor(reply()!.time!)} s</span>
        </Show>
      </button>
      <Show when={open()}>
        <Show when={shown().scrolls}>
          <p id={placeId} class="px-2 pb-1 text-text-muted whitespace-nowrap" data-testid="ifl-received-page">
            {shown().from} to {shown().to} of the {shown().of} on screen (ends of the network first, by name)
          </p>
        </Show>
        <Show when={error()}>
          {(message) => <p class="px-2 text-text-muted break-words max-w-xs">Not available: {message()}</p>}
        </Show>
        <Show when={reply()?.time === null}>
          <p class="px-2 text-text-muted">The simulation has not started.</p>
        </Show>
        {/* The list stays when a reading fails: its place is kept, and the rows wait for the next reading */}
        <Show when={reply()?.time !== null}>
          {/* A list that scrolls is as tall as the rows it shows, fewer than one request reads; above and below the
              rows drawn, the room of those that are not keeps each row at its place and the scroll bar at its size */}
          <div
            ref={rowsBox}
            class="mx-2 pr-2 overflow-y-auto max-h-[60vh]"
            style={{ "overflow-anchor": "none", height: shown().scrolls ? `${RECEIVED_LIMITS.rowsShown * ROW_HEIGHT}px` : undefined }}
            tabindex={0}
            role="region"
            aria-label="Nodes on screen"
            aria-describedby={shown().scrolls ? placeId : undefined}
            data-testid="ifl-received-rows"
            onScroll={onScroll}
          >
            <Show when={shown().of === 0}>
              <p class="text-text-muted">No node on screen.</p>
            </Show>
            <div aria-hidden="true" style={{ height: `${shown().first * ROW_HEIGHT}px` }} />
            <For each={shown().sources}>
              {(name) => (
                <NodeRows
                  name={name}
                  rows={bySource().get(name)}
                  read={readNames().has(name)}
                  single={shown().scrolls}
                  onOpen={() => openCard(name)}
                />
              )}
            </For>
            <div
              aria-hidden="true"
              style={{ height: `${(shown().of - shown().first - shown().sources.length) * ROW_HEIGHT}px` }}
            />
          </div>
        </Show>
        <div class="px-2 pb-2">
          <div class="flex items-center gap-3 pt-1 text-text-muted">
            <span>last {RECEIVED_LIMITS.span} s, by second of emission, read every 5 s</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.all }} />all</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.part }} />part</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.none, opacity: 0.35 }} />none</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.late }} />late (1 s or more)</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.changed }} />value changed</span>
            <Show when={split()}>
              <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.nonCredible }} />changed non-credible</span>
              <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.rejected }} />rejected</span>
            </Show>
          </div>
        </div>
      </Show>
    </div>
  );
};
