/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createSignal, Index, onCleanup, onMount, Show } from "solid-js";
import { backendGet } from "@/services/backend";
import { PickInfo } from "../types";
import { stateLines, type ElementStateReply } from "../model/elementState";
import { startPolling } from "../model/statePolling";

const REQUESTER = "argus";
const TIMES = { everyMs: 1000, afterFailureMs: 5000 };

interface Props {
  selected: PickInfo;
}

function errorMessage(error: unknown): string {
  return error instanceof Error && error.message ? error.message : String(error);
}

/**
 * What the element is doing now: in service or not, the contingencies in force with what is left of them, its
 * queue and its loss processes. Read from the orchestrator every second while the card is open.
 */
export const ElementStateSection: Component<Props> = (props) => {
  const [reply, setReply] = createSignal<ElementStateReply | null>(null);
  const [error, setError] = createSignal<string | null>(null);

  // The card is built again for each element shown, so the address does not change while this section lives
  const sel = props.selected;
  const url = sel.elementType === "node"
    ? `/get-node-state?node=${encodeURIComponent(sel.nodeId)}&requester=${REQUESTER}`
    : `/get-link-state?from=${encodeURIComponent(sel.from)}&to=${encodeURIComponent(sel.to)}&requester=${REQUESTER}`;

  onMount(() => {
    const stop = startPolling(async () => {
      try {
        setReply(await backendGet<ElementStateReply>(url));
        setError(null);
      } catch (cause) {
        // A state that can no longer be read is not shown as if it still held
        setReply(null);
        setError(errorMessage(cause));
        throw cause;
      }
    }, TIMES);
    onCleanup(stop);
  });

  return (
    <div class="mt-3 pt-3 border-t border-border space-y-1" data-testid="ifl-element-state">
      <div class="flex justify-between items-baseline">
        <span class="text-xs text-text-muted">State</span>
        <Show when={reply()}>
          {(current) => <span class="text-[10px] font-mono text-text-muted">t = {current().time.toFixed(1)} s</span>}
        </Show>
      </div>
      <Show when={error()}>
        {(message) => <p class="text-xs text-text-muted break-words">Not available: {message()}</p>}
      </Show>
      <Show when={reply()}>
        {(current) => (
          <Index each={stateLines(current())}>
            {(line) => (
              <div class="flex gap-2 text-xs leading-snug">
                <span class="w-24 shrink-0 text-text-muted">{line().label}</span>
                <span class="break-words min-w-0" classList={{ "text-red-500": line().alert === true }}>
                  {line().value}
                </span>
              </div>
            )}
          </Index>
        )}
      </Show>
    </div>
  );
};
