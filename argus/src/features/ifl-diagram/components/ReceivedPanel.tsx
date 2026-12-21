/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createSignal, For, onCleanup, Show } from "solid-js";
import { backendPost } from "@/services/backend";
import { useIflContext } from "../hooks/useIflContext";
import {
  pageAfterKey,
  RECEIVED_LIMITS,
  receivedRows,
  rowsInOrder,
  sameSources,
  sourcesOnScreen,
  sourcesPage,
  type ReceivedBar,
  type ReceivedReply,
  type ReceivedRow,
  type SourcesPage,
} from "../model/receivedView";
import { startPolling, type Polling } from "../model/statePolling";

// The reading costs the database of the session a query on the traffic of the sources shown: it is made every
// five seconds, and only while the panel is open.
const TIMES = { everyMs: 5000, afterFailureMs: 10000 };
const BAR_WIDTH = 3;
const BAR_HEIGHT = 16;
const COLOURS = { all: "#0f9d8f", part: "#d9722e", none: "#c62828", late: "#e0a800", changed: "#d946ef" };

interface Props {
  /** The diagram, to know which nodes are on screen. */
  svg: () => SVGSVGElement | null;
}

function errorMessage(error: unknown): string {
  return error instanceof Error && error.message ? error.message : String(error);
}

function barTitle(bar: ReceivedBar): string {
  if (bar.level === "silent") return `t = ${bar.second} s: nothing sent`;
  const changed = bar.changed > 0 ? `, ${bar.changed} changed` : "";
  const late = bar.late ? " (late)" : "";
  const delay = bar.received > 0 ? `, delay up to ${bar.maxDelay.toFixed(2)} s${late}` : "";
  return `t = ${bar.second} s: ${bar.received} of ${bar.sent} received${delay}${changed}`;
}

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
            <rect
              x={index() * BAR_WIDTH}
              y={bar.level === "none" ? 4 : 4 + BAR_HEIGHT - Math.max(2, bar.share * BAR_HEIGHT)}
              width={BAR_WIDTH - 1}
              height={bar.level === "none" ? BAR_HEIGHT : Math.max(2, bar.share * BAR_HEIGHT)}
              fill={bar.late ? COLOURS.late : COLOURS[bar.level as "all" | "part" | "none"]}
              opacity={bar.level === "none" ? 0.35 : 1}
            />
            <Show when={bar.changed > 0}>
              <rect x={index() * BAR_WIDTH} y={0} width={BAR_WIDTH - 1} height={3} fill={COLOURS.changed} />
            </Show>
          </g>
        </Show>
      )}
    </For>
  </svg>
);

/**
 * What the destinations received from the sources on screen over the last minute: the share of the messages
 * received, the delay, and the values that arrived changed. The sources are listed one page at a time, the ends of
 * the network first and by name; a slider beside the rows, upright as a scroll bar, moves through the pages. Closed
 * until asked for.
 */
export const ReceivedPanel: Component<Props> = (props) => {
  const ctx = useIflContext();
  const [open, setOpen] = createSignal(false);
  // The reply with the names it was asked for: the rows follow those names, not the page the slider is on by then
  const [listed, setListed] = createSignal<{ reply: ReceivedReply; sources: string[] } | null>(null);
  const reply = () => listed()?.reply ?? null;
  const [error, setError] = createSignal<string | null>(null);
  const [wanted, setWanted] = createSignal(0);
  const [shown, setShown] = createSignal<SourcesPage>(sourcesPage([], 0));
  let polling: Polling | null = null;
  let rowsBox: HTMLDivElement | undefined;

  /** The page wanted of the nodes now on screen. */
  function pageNow(): SourcesPage | null {
    const svg = props.svg();
    if (!svg) return null;
    // The page wanted is kept as it is: a view with fewer nodes shows its last page, and the page comes back with
    // the nodes
    const current = sourcesPage(sourcesOnScreen(svg), wanted());
    setShown(current);
    return current;
  }

  async function read() {
    const current = pageNow();
    if (!current) return;
    const { sources } = current;
    if (sources.length === 0) {
      setListed(null);
      return;
    }
    try {
      const answer = await backendPost<ReceivedReply>("/ifl-received?requester=argus", { sources, span: RECEIVED_LIMITS.span });
      // The slider moved meanwhile: this answer is of another page, and the reading of the page shown follows
      if (!sameSources(sources, shown().sources)) return;
      setListed({ reply: answer, sources });
      setError(null);
    } catch (cause) {
      setListed(null);
      setError(errorMessage(cause));
      throw cause;
    }
  }

  /** The slider moved: the place in the list follows at once, the rows (dimmed until then) with the next reading. */
  function turnTo(page: number) {
    setWanted(page);
    pageNow();
    if (rowsBox) rowsBox.scrollTop = 0;
    polling?.now();
  }

  /** The keys of the slider are those of a scroll bar: down is further in the list, whatever the web view does. */
  function onSliderKey(event: KeyboardEvent) {
    const page = pageAfterKey(event.key, shown().page, shown().pages);
    if (page === null) return;
    event.preventDefault();
    if (page !== shown().page) turnTo(page);
  }

  function toggle() {
    polling?.();
    polling = null;
    const next = !open();
    setOpen(next);
    if (next) polling = startPolling(read, TIMES);
  }

  onCleanup(() => polling?.());

  const rows = () => {
    const current = listed();
    return current ? rowsInOrder(receivedRows(current.reply), current.sources) : [];
  };
  /** The rows on screen are of another page than the one the slider is on: its reading is on its way. */
  const stale = () => {
    const current = listed();
    return current !== null && !sameSources(current.sources, shown().sources);
  };

  return (
    <div
      class="absolute top-3 left-3 z-30 bg-popover-bg border border-border rounded text-[11px] text-text shadow-popout"
      data-testid="ifl-received-panel"
    >
      <button
        class="flex items-center gap-2 px-2 py-1 w-full text-left hover:opacity-80"
        title="What the destinations received from the sources on screen"
        onClick={toggle}
      >
        <span class="font-mono">{open() ? "▾" : "▸"}</span>
        <span class="font-semibold tracking-wide">Received</span>
        <Show when={open() && reply()?.time != null}>
          <span class="ml-auto font-mono text-text-muted">t = {Math.floor(reply()!.time!)} s</span>
        </Show>
      </button>
      <Show when={open()}>
        <Show when={shown().pages > 1}>
          <p class="px-2 pb-1 text-text-muted whitespace-nowrap" data-testid="ifl-received-page">
            Nodes {shown().from} to {shown().to} of the {shown().of} on screen (ends of the network first, by name)
          </p>
        </Show>
        <div class="flex items-stretch gap-2 px-2">
          {/* With pages the rows have at least the height of a full page of single rows, so that the slider beside
              them keeps its length from one page to the next; a page with more rows makes the box taller before it
              scrolls */}
          <div
            ref={rowsBox}
            class="grow space-y-1 overflow-y-auto max-h-[60vh]"
            classList={{ "opacity-40": stale(), "min-h-[min(30rem,60vh)]": shown().pages > 1 }}
          >
            <Show when={error()}>
              {(message) => <p class="text-text-muted break-words max-w-xs">Not available: {message()}</p>}
            </Show>
            <For each={rows()}>
              {(row) => (
                <button
                  class="flex items-center gap-2 w-full text-left hover:bg-[var(--theme-hover)] rounded px-1"
                  title={`Open the card of ${row.source}`}
                  onClick={() => ctx.setSelected({ elementType: "node", nodeId: row.source })}
                >
                  <span class="w-36 shrink-0 truncate">
                    {row.source} <span class="text-text-muted">→ {row.destination}</span>
                  </span>
                  <Strip row={row} />
                  <span class="whitespace-nowrap" classList={{ "text-red-500": row.alert }}>{row.text}</span>
                </button>
              )}
            </For>
            <Show when={!error() && reply() && rows().length === 0 && !stale()}>
              <p class="text-text-muted">
                {reply()!.time === null
                  ? "The simulation has not started."
                  : shown().pages > 1
                    ? "None of these nodes sends measurements."
                    : "No node on screen sends measurements."}
              </p>
            </Show>
          </div>
          <Show when={shown().pages > 1}>
            {/* An ordinary slider turned upright, the first page at the top: the web views do not agree on how an
                upright one is asked for, nor on which end its first value is. Its length is the height of the rows. */}
            <div class="relative shrink-0 w-4" style={{ "container-type": "size" }}>
              <input
                type="range"
                class="absolute top-0 left-0 h-4 m-0 origin-top-left accent-[#0f9d8f]"
                style={{ width: "100cqh", transform: "rotate(90deg) translateY(-100%)" }}
                min={0}
                max={shown().pages - 1}
                step={1}
                value={shown().page}
                aria-label="Nodes on screen"
                aria-orientation="vertical"
                aria-valuetext={`Nodes ${shown().from} to ${shown().to} of ${shown().of}`}
                data-testid="ifl-received-slider"
                onInput={(event) => turnTo(Number(event.currentTarget.value))}
                onKeyDown={onSliderKey}
              />
            </div>
          </Show>
        </div>
        <div class="px-2 pb-2">
          <div class="flex items-center gap-3 pt-1 text-text-muted">
            <span>last {RECEIVED_LIMITS.span} s, by second of emission, read every 5 s</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.all }} />all</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.part }} />part</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.none, opacity: 0.35 }} />none</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.late }} />late (1 s or more)</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-1" style={{ background: COLOURS.changed }} />value changed</span>
          </div>
        </div>
      </Show>
    </div>
  );
};
