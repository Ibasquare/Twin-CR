/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createEffect, createResource, createSignal, createUniqueId, For, Match, on, Show, Switch } from "solid-js";
import { backendGet } from "@/services/backend";
import { useIflContext } from "../hooks/useIflContext";
import {
  buildDirectionRequests,
  contingencyForm,
  destinationChoices,
  requestsAtAction,
  variantOf,
  type DirectionInfo,
  type DirectionRead,
} from "../model/contingencyRequest";
import {
  catalog,
  contingenciesFor,
  type ContingencyParamSpec,
  type ContingencyPatternSpec,
  type ElementKind,
} from "../types/contingencyPatterns";

interface Props {
  elementKind: ElementKind;
  /** The name of the node, for a contingency that names another node; absent on a link. */
  elementName?: string;
  hasQueue: boolean;
  /** The backup path of the element as its characteristics give it back; null when it has none. */
  backup: Record<string, unknown> | null;
  /**
   * What the opposite direction of a link had when the card read it; null for a node, or when it could not be read
   * (the form then takes it as this one). Only the form depends on it: Apply reads both directions again.
   */
  reverse: DirectionInfo | null;
  /** Reads, at the time of Apply, what this element has and, when asked, the opposite direction of the link. */
  readDirections: (bothDirections: boolean) => Promise<{ here: DirectionRead; reverse: DirectionRead | null }>;
  /** Sends the body to the element, and `reverseBody` to the opposite direction of the link when there is one. */
  post: (body: Record<string, unknown>, reverseBody: Record<string, unknown> | null) => Promise<void>;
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

  // The nodes of the network, read once a contingency that names a node is chosen; null when they could not be read,
  // and the orchestrator then checks the name
  const namesNode = () => selected()?.parameters.some((param) => param.type === "node") === true;
  const [nodeList] = createResource(
    () => namesNode() || undefined,
    () => backendGet<string[]>("/ifl-nodes").then((names) => (Array.isArray(names) ? names.map(String) : null)).catch(() => null),
  );
  const nodeNames = () => (nodeList.loading ? null : nodeList() ?? null);
  const listId = createUniqueId();

  const both = () => props.elementKind === "edge" && bothDirections();
  const here = (): DirectionInfo => ({ hasQueue: props.hasQueue, backup: props.backup });
  // The form shows what each direction had when the card read it, an unread opposite direction taken as this one;
  // Apply builds the requests from a new reading of both
  const opposite = (): DirectionInfo | null => (both() ? props.reverse ?? here() : null);
  const form = () => contingencyForm(patternId(), opposite() ? [here(), opposite()!] : [here()]);

  const draft = () => {
    const id = patternId();
    if (!id) return null;
    return buildDirectionRequests({
      patternId: id,
      elementKind: props.elementKind,
      ...here(),
      values: values(),
      delay: delay(),
      duration: duration(),
      elementName: props.elementName,
      nodeNames: nodeNames(),
    }, opposite());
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
    const id = patternId();
    if (!id || draft()?.ok !== true) return;
    setPosting(true);
    setFailure(null);
    setConfirmation(null);
    try {
      const read = await props.readDirections(both());
      const result = requestsAtAction(
        {
          patternId: id,
          elementKind: props.elementKind,
          values: values(),
          delay: delay(),
          duration: duration(),
          elementName: props.elementName,
          nodeNames: nodeNames(),
        },
        read.here,
        read.reverse,
      );
      if (!result.ok) {
        setFailure(result.message);
        return;
      }
      await props.post(result.body, result.reverseBody);
      if (result.note) setFailure(result.note);
      else setConfirmation(result.confirmation);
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
              const blocked = () => !!variantOf(pattern, props.backup).requiresQueue && !props.hasQueue;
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
            <p class="text-xs text-text-muted">{form()?.help ?? pattern().help}</p>
            <Show when={form()?.note}>
              {(note) => <p class="text-xs text-text-muted">{note()}</p>}
            </Show>
            <Show when={namesNode() && !nodeList.loading && nodeList() === null}>
              <p class="text-xs text-text-muted">The nodes of the network could not be read: the orchestrator checks the name.</p>
            </Show>
            <For each={form()?.parameters ?? []}>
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
                    <Match when={param.type === "node"}>
                      <input
                        class={inputClass(param.name)}
                        title={fieldError(param.name) ?? ""}
                        placeholder={param.placeholder ?? ""}
                        list={listId}
                        value={values()[param.name] ?? ""}
                        onInput={(event) => setField(param.name, event.currentTarget.value)}
                      />
                      <datalist id={listId}>
                        <For each={destinationChoices(nodeNames(), props.elementName)}>{(name) => <option value={name} />}</For>
                      </datalist>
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
