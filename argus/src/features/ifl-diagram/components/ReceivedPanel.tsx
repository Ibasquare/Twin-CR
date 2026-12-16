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
  RECEIVED_LIMITS,
  receivedRows,
  sourcesOnScreen,
  type ReceivedBar,
  type ReceivedReply,
  type ReceivedRow,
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
 * received, the delay, and the values that arrived changed. Closed until asked for.
 */
export const ReceivedPanel: Component<Props> = (props) => {
  const ctx = useIflContext();
  const [open, setOpen] = createSignal(false);
  const [reply, setReply] = createSignal<ReceivedReply | null>(null);
  const [error, setError] = createSignal<string | null>(null);
  const [asked, setAsked] = createSignal({ sources: 0, onScreen: 0 });
  let polling: Polling | null = null;

  async function read() {
    const svg = props.svg();
    if (!svg) return;
    const { sources, onScreen } = sourcesOnScreen(svg);
    setAsked({ sources: sources.length, onScreen });
    if (sources.length === 0) {
      setReply(null);
      return;
    }
    try {
      setReply(await backendPost<ReceivedReply>("/ifl-received?requester=argus", { sources, span: RECEIVED_LIMITS.span }));
      setError(null);
    } catch (cause) {
      setReply(null);
      setError(errorMessage(cause));
      throw cause;
    }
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
    const current = reply();
    return current ? receivedRows(current) : [];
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
        <div class="px-2 pb-2 space-y-1 max-h-[60vh] overflow-y-auto">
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
          <Show when={!error() && reply() && rows().length === 0}>
            <p class="text-text-muted">
              {reply()!.time === null ? "The simulation has not started." : "No node on screen sends measurements."}
            </p>
          </Show>
          <div class="flex items-center gap-3 pt-1 text-text-muted">
            <span>last {RECEIVED_LIMITS.span} s, by second of emission, read every 5 s</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.all }} />all</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.part }} />part</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.none, opacity: 0.35 }} />none</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-2" style={{ background: COLOURS.late }} />late (1 s or more)</span>
            <span class="flex items-center gap-1"><span class="inline-block w-2 h-1" style={{ background: COLOURS.changed }} />value changed</span>
          </div>
          <Show when={asked().onScreen > asked().sources}>
            <p class="text-text-muted">
              Asked for {asked().sources} of the {asked().onScreen} nodes on screen: zoom in for the others.
            </p>
          </Show>
        </div>
      </Show>
    </div>
  );
};
