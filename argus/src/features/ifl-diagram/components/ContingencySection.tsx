/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createEffect, createSignal, For, Match, on, Show, Switch } from "solid-js";
import { useIflContext } from "../hooks/useIflContext";
import { buildContingencyRequest } from "../model/contingencyRequest";
import {
  catalog,
  contingenciesFor,
  type ContingencyParamSpec,
  type ContingencyPatternSpec,
  type ElementKind,
} from "../types/contingencyPatterns";

interface Props {
  elementKind: ElementKind;
  hasQueue: boolean;
  /** Sends the body to the element, and to the opposite link as well when `bothDirections` is set. */
  post: (body: Record<string, unknown>, bothDirections: boolean) => Promise<void>;
}

function fieldLabel(name: string): string {
  const spaced = name.replace(/_/g, " ");
  return spaced.charAt(0).toUpperCase() + spaced.slice(1);
}

function defaultsOf(pattern: ContingencyPatternSpec): Record<string, string> {
  const values: Record<string, string> = {};
  for (const param of pattern.parameters) {
    values[param.name] = param.default !== undefined ? String(param.default) : "";
  }
  return values;
}

/** What the selector of a choice shows for one of its values. */
function choiceLabel(param: ContingencyParamSpec, index: number): string {
  return param.choiceLabels?.[index] ?? param.choices?.[index] ?? "";
}

export const ContingencySection: Component<Props> = (props) => {
  const [patternId, setPatternId] = createSignal("");
  const [values, setValues] = createSignal<Record<string, string>>({});
  const [delay, setDelay] = createSignal(String(catalog.timing.delay.default ?? 0));
  const [duration, setDuration] = createSignal("");
  const [bothDirections, setBothDirections] = createSignal(false);
  const [posting, setPosting] = createSignal(false);
  const [confirmation, setConfirmation] = createSignal<string | null>(null);
  const [failure, setFailure] = createSignal<string | null>(null);

  const patterns = () => contingenciesFor(props.elementKind);
  const selected = () => patterns().find((pattern) => pattern.id === patternId());

  const draft = () => {
    const id = patternId();
    if (!id) return null;
    return buildContingencyRequest({
      patternId: id,
      elementKind: props.elementKind,
      hasQueue: props.hasQueue,
      values: values(),
      delay: delay(),
      duration: duration(),
    });
  };

  const fieldError = (name: string) => {
    const result = draft();
    return result && !result.ok ? result.errors[name] : undefined;
  };

  function selectPattern(id: string) {
    setPatternId(id);
    setConfirmation(null);
    setFailure(null);
    const pattern = patterns().find((item) => item.id === id);
    setValues(pattern ? defaultsOf(pattern) : {});
    setDelay(String(catalog.timing.delay.default ?? 0));
    setDuration("");
    setBothDirections(props.elementKind === "edge" && pattern?.bothDirections === true);
  }

  // After a clear of the whole network, what was applied from this card no longer holds.
  const ctx = useIflContext();
  createEffect(on(ctx.contingenciesCleared, () => selectPattern(""), { defer: true }));

  function setField(name: string, value: string) {
    setValues((prev) => ({ ...prev, [name]: value }));
    setConfirmation(null);
  }

  async function apply() {
    const result = draft();
    if (!result || !result.ok) return;
    setPosting(true);
    setFailure(null);
    try {
      const both = props.elementKind === "edge" && bothDirections();
      await props.post(result.body, both);
      setConfirmation(both ? `${result.confirmation}, both directions` : result.confirmation);
    } catch (error) {
      setConfirmation(null);
      setFailure(error instanceof Error && error.message ? error.message : String(error));
    } finally {
      setPosting(false);
    }
  }

  const inputClass = (name: string) =>
    fieldError(name)
      ? "w-2/3 text-xs px-2 py-1 rounded border border-red-500 bg-red-50"
      : "w-2/3 text-xs px-2 py-1 rounded border border-border bg-bg";

  return (
    <div class="space-y-2 pt-2 border-t border-border">
      <div class="flex items-center gap-2">
        <span class="w-1/3 text-xs text-text-muted">Contingency</span>
        <select
          class="w-2/3 text-xs bg-bg border border-border rounded px-2 py-1"
          value={patternId()}
          onChange={(event) => selectPattern(event.currentTarget.value)}
        >
          <option value="">(none)</option>
          <For each={patterns()}>
            {(pattern) => {
              const blocked = () => !!pattern.requiresQueue && !props.hasQueue;
              return (
                <option value={pattern.id} disabled={blocked()}>
                  {blocked() ? `${pattern.label} (${catalog.queueHint})` : pattern.label}
                </option>
              );
            }}
          </For>
        </select>
      </div>
      <Show when={fieldError("pattern")}>
        {(message) => <p class="text-xs text-red-500">{message()}</p>}
      </Show>

      <Show when={selected()}>
        {(pattern) => (
          <>
            <p class="text-xs text-text-muted">{pattern().help}</p>
            <For each={pattern().parameters}>
              {(param) => (
                <div class="flex items-center gap-2 pl-2">
                  <span class="w-1/3 text-xs text-text-muted">{param.label ?? fieldLabel(param.name)}</span>
                  <Switch>
                    <Match when={param.type === "boolean"}>
                      <input
                        type="checkbox"
                        checked={values()[param.name] === "true"}
                        onChange={(event) => setField(param.name, String(event.currentTarget.checked))}
                      />
                    </Match>
                    <Match when={param.type === "choice"}>
                      <select
                        class={inputClass(param.name)}
                        title={fieldError(param.name) ?? ""}
                        value={values()[param.name] ?? ""}
                        onChange={(event) => setField(param.name, event.currentTarget.value)}
                      >
                        <For each={param.choices ?? []}>
                          {(choice, index) => <option value={choice}>{choiceLabel(param, index())}</option>}
                        </For>
                      </select>
                    </Match>
                    <Match when={true}>
                      <input
                        class={inputClass(param.name)}
                        title={fieldError(param.name) ?? ""}
                        placeholder={param.placeholder ?? ""}
                        value={values()[param.name] ?? ""}
                        onInput={(event) => setField(param.name, event.currentTarget.value)}
                      />
                    </Match>
                  </Switch>
                </div>
              )}
            </For>
            <Show when={pattern().timing !== false}>
              <div class="flex items-center gap-2 pl-2">
                <span class="w-1/3 text-xs text-text-muted">{catalog.timing.delay.label}</span>
                <input
                  class={inputClass("delay")}
                  title={fieldError("delay") ?? ""}
                  value={delay()}
                  onInput={(event) => { setDelay(event.currentTarget.value); setConfirmation(null); }}
                />
              </div>
              <div class="flex items-center gap-2 pl-2">
                <span class="w-1/3 text-xs text-text-muted">{catalog.timing.duration.label}</span>
                <input
                  class={inputClass("duration")}
                  title={fieldError("duration") ?? ""}
                  placeholder="until cleared"
                  value={duration()}
                  onInput={(event) => { setDuration(event.currentTarget.value); setConfirmation(null); }}
                />
              </div>
            </Show>
            <Show when={props.elementKind === "edge"}>
              <label class="flex items-center gap-2 pl-2 text-xs text-text-muted">
                <input
                  type="checkbox"
                  checked={bothDirections()}
                  onChange={(event) => { setBothDirections(event.currentTarget.checked); setConfirmation(null); }}
                />
                {catalog.bothDirectionsLabel}
              </label>
            </Show>
            <button
              class="w-full text-xs bg-links text-white rounded px-3 py-1.5 hover:opacity-90 disabled:opacity-50"
              disabled={posting() || draft()?.ok !== true}
              onClick={() => void apply()}
            >
              {posting() ? "Applying…" : "Apply"}
            </button>
          </>
        )}
      </Show>

      <Show when={confirmation()}>
        {(text) => <p class="text-xs text-text-muted">{text()}</p>}
      </Show>
      <Show when={failure()}>
        {(text) => <p class="text-xs text-red-500">{text()}</p>}
      </Show>
    </div>
  );
};
