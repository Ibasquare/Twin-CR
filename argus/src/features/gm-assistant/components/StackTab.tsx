/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  createEffect,
  createSignal,
  For,
  on,
  onCleanup,
  onMount,
  Show,
} from "solid-js";
import { fetchComponents, fetchLogs, type ComponentState } from "../chat";

const NAMES: Record<string, string> = {
  orchestrator: "Orchestrator (the simulation)",
  nats: "Message bus",
  clickhouse: "Database",
  backend: "Game Master back end",
};

/** The components of the stack and their logs. */
export function StackTab() {
  const [components, setComponents] = createSignal<ComponentState[] | null>(
    null,
  );
  const [selected, setSelected] = createSignal("orchestrator");
  const [filter, setFilter] = createSignal("");
  const [follow, setFollow] = createSignal(true);
  const [text, setText] = createSignal("");
  let logRef!: HTMLPreElement;

  const refresh = async () => {
    setComponents(await fetchComponents());
    setText(await fetchLogs(selected(), filter()));
    if (follow() && logRef) logRef.scrollTop = logRef.scrollHeight;
  };

  onMount(() => {
    void refresh();
    const timer = setInterval(() => follow() && void refresh(), 4000);
    onCleanup(() => clearInterval(timer));
  });

  createEffect(on(selected, () => void refresh(), { defer: true }));

  return (
    <div class="flex-1 flex flex-col p-3 gap-3 min-h-0 text-sm">
      <ul class="space-y-1 shrink-0">
        <Show
          when={components()}
          fallback={
            <li class="text-sidebar-fg text-xs">Service not reachable.</li>
          }
        >
          <For each={components()}>
            {(component) => (
              <li>
                <button
                  class="w-full flex items-center gap-2 px-2 py-1 rounded border text-left text-xs"
                  classList={{
                    "border-links bg-bg": selected() === component.component,
                    "border-pre-border": selected() !== component.component,
                  }}
                  onClick={() => setSelected(component.component)}
                >
                  <span
                    class="inline-block w-2 h-2 rounded-full shrink-0"
                    classList={{
                      "bg-toast-border-success": component.status === "running",
                      "bg-toast-border-error":
                        component.status !== "running" &&
                        component.status !== "absent",
                      "bg-sidebar-non-existant": component.status === "absent",
                    }}
                  />
                  <span class="flex-1">
                    {NAMES[component.component] ?? component.component}
                  </span>
                  <span class="text-sidebar-fg">
                    {component.status}
                    {component.health ? `, ${component.health}` : ""}
                  </span>
                </button>
              </li>
            )}
          </For>
        </Show>
      </ul>

      <div class="flex items-center gap-2 shrink-0 text-xs">
        <input
          class="flex-1 min-w-0 bg-transparent outline-none border border-pre-border rounded px-2 py-1 text-fg"
          value={filter()}
          onInput={(event) => setFilter(event.currentTarget.value)}
          onKeyDown={(event) => event.key === "Enter" && void refresh()}
          placeholder="Only lines containing… (Enter)"
        />
        <label class="flex items-center gap-1 text-sidebar-fg">
          <input
            type="checkbox"
            checked={follow()}
            onChange={(event) => setFollow(event.currentTarget.checked)}
          />
          Follow
        </label>
        <button
          class="px-2 py-1 rounded border border-pre-border text-sidebar-fg hover:text-fg"
          onClick={() => void refresh()}
        >
          Refresh
        </button>
      </div>

      <pre
        ref={logRef}
        class="flex-1 min-h-0 overflow-auto p-2 rounded bg-pre-bg border border-pre-border text-code-text text-[11px] leading-snug font-mono whitespace-pre-wrap break-all"
        data-testid="stack-logs"
      >
        {text()}
      </pre>
    </div>
  );
}
