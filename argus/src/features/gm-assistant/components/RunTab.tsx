/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { createSignal, For, Show } from "solid-js";
import {
  canCancel,
  cancelRunEvent,
  eventTime,
  sendCommand,
  sortEvents,
  type Outcome,
  type RunState,
} from "../chat";

const QUICK_COMMANDS = [
  { label: "Open line PL1", dsl: 'after 1 seconds, open line "PL1";' },
  { label: "Close line PL1", dsl: 'after 1 seconds, close line "PL1";' },
  {
    label: "Load L2 +20 % over 30 s",
    dsl: 'after [1 seconds, 31 seconds] with law linear, increase load "L2" input "P" by 20%;',
  },
];

/** The run in progress: where it stands, its events, and direct commands. */
export function RunTab(props: {
  run: RunState | null;
  confirmActions: boolean;
  onConfirmActions: (value: boolean) => void;
  onChanged: () => void;
  onAsk: (question: string) => void;
}) {
  const [dsl, setDsl] = createSignal("");
  const [sending, setSending] = createSignal(false);
  const [result, setResult] = createSignal<Outcome | null>(null);

  const running = () => props.run?.state === "running";

  const send = async (text: string) => {
    const command = text.trim();
    if (!command || sending()) return;
    setSending(true);
    setResult(await sendCommand(command));
    setSending(false);
    props.onChanged();
  };

  const cancel = async (id: number) => {
    setResult(await cancelRunEvent(id));
    props.onChanged();
  };

  return (
    <div class="flex-1 overflow-y-auto p-3 space-y-4 min-h-0 text-sm">
      <section class="space-y-1">
        <h3 class="text-xs uppercase tracking-wide text-sidebar-fg">Run</h3>
        <Show
          when={
            props.run && props.run.state !== "none" && props.run.simulation_id
          }
          fallback={
            <p class="text-sidebar-fg">
              No run yet. Ask the assistant for one, for example:
              <button
                class="block mt-1 w-full text-left px-2 py-1 rounded border border-pre-border bg-bg hover:text-fg"
                onClick={() =>
                  props.onAsk(
                    "Start a 5-minute run on the 4Bus network with no event.",
                  )
                }
              >
                Start a 5-minute run on the 4Bus network with no event.
              </button>
            </p>
          }
        >
          <dl class="grid grid-cols-[auto_1fr] gap-x-3 gap-y-0.5 text-xs">
            <dt class="text-sidebar-fg">Network</dt>
            <dd>{props.run?.case}</dd>
            <dt class="text-sidebar-fg">Simulation</dt>
            <dd class="font-mono break-all">{props.run?.simulation_id}</dd>
            <dt class="text-sidebar-fg">State</dt>
            <dd data-testid="run-tab-state">
              {props.run?.state}
              <Show when={running()}>
                {" "}
                — {Math.round(props.run?.simulation_time_s ?? 0)} s of{" "}
                {props.run?.horizon_s} s (
                {Math.round(props.run?.remaining_s ?? 0)} s left)
              </Show>
            </dd>
          </dl>
        </Show>
      </section>

      <section class="space-y-1">
        <h3 class="text-xs uppercase tracking-wide text-sidebar-fg">
          Scenario events
        </h3>
        <Show
          when={(props.run?.events ?? []).length > 0}
          fallback={<p class="text-sidebar-fg text-xs">No event.</p>}
        >
          <ul class="space-y-1">
            <For each={sortEvents(props.run?.events)}>
              {(event) => (
                <li class="flex items-start gap-2 px-2 py-1 rounded border border-pre-border bg-bg text-xs">
                  <span
                    class="shrink-0 px-1 rounded"
                    classList={{
                      "bg-links text-white": event.status === "ongoing",
                      "text-sidebar-fg": event.status !== "ongoing",
                    }}
                  >
                    {event.status}
                  </span>
                  <span class="flex-1 min-w-0">
                    <span class="font-mono break-words">{event.describe}</span>
                    <span class="block text-sidebar-fg">
                      {eventTime(event)}
                    </span>
                  </span>
                  <Show when={running() && canCancel(event)}>
                    <button
                      class="shrink-0 px-2 py-0.5 rounded border border-pre-border text-sidebar-fg hover:text-fg"
                      onClick={() => void cancel(event.id)}
                    >
                      Cancel
                    </button>
                  </Show>
                </li>
              )}
            </For>
          </ul>
        </Show>
      </section>

      <section class="space-y-1">
        <h3 class="text-xs uppercase tracking-wide text-sidebar-fg">
          Direct command
        </h3>
        <p class="text-xs text-sidebar-fg">
          Scenario language, sent to the run as written (checked first, no
          assistant involved).
        </p>
        <div class="flex flex-wrap gap-1">
          <For each={QUICK_COMMANDS}>
            {(quick) => (
              <button
                class="px-2 py-0.5 rounded border border-pre-border bg-bg text-xs hover:text-fg disabled:opacity-40"
                disabled={!running() || sending()}
                onClick={() => setDsl(quick.dsl)}
              >
                {quick.label}
              </button>
            )}
          </For>
        </div>
        <textarea
          class="w-full bg-transparent outline-none border border-pre-border rounded px-2 py-1 font-mono text-xs text-fg"
          rows={3}
          value={dsl()}
          onInput={(event) => setDsl(event.currentTarget.value)}
          placeholder='after 1 seconds, open line "PL1";'
        />
        <div class="flex items-center gap-2">
          <button
            class="px-3 py-1 rounded bg-links text-white text-xs disabled:opacity-40"
            disabled={!running() || sending() || !dsl().trim()}
            onClick={() => void send(dsl())}
          >
            Send to the run
          </button>
          <Show when={!running()}>
            <span class="text-xs text-sidebar-fg">No run in progress.</span>
          </Show>
        </div>
        <Show when={result()}>
          {(r) => (
            <pre
              class="p-2 rounded border border-pre-border text-xs whitespace-pre-wrap break-words"
              classList={{
                "text-toast-border-success": r().ok,
                "text-toast-border-error": !r().ok,
              }}
              data-testid="command-result"
            >
              {r().detail}
            </pre>
          )}
        </Show>
      </section>

      <section class="space-y-1">
        <h3 class="text-xs uppercase tracking-wide text-sidebar-fg">
          Assistant's actions
        </h3>
        <label class="flex items-start gap-2 text-xs">
          <input
            type="checkbox"
            checked={props.confirmActions}
            onChange={(event) =>
              props.onConfirmActions(event.currentTarget.checked)
            }
          />
          <span>
            Ask me before the assistant starts a run, acts on it or cancels an
            event.
          </span>
        </label>
      </section>
    </div>
  );
}
