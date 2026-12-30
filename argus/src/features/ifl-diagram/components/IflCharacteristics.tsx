/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Component, createEffect, createSignal, For, on, onMount, Show } from "solid-js";
import { FunctionEditor } from "./FunctionEditor";
import { ContingencySection } from "./ContingencySection";
import { ElementStateSection } from "./ElementStateSection";
import { changesCharacteristics, type DirectionInfo, type DirectionRead } from "../model/contingencyRequest";
import { PickInfo } from "../types";
import { backendGet, backendPost } from "@/services/backend";
import { useIflContext } from "../hooks/useIflContext";
import {
  backupOf,
  characteristicsSaveBody,
  type BackupPath,
  type CharacteristicsState,
} from "../model/characteristicsEdit";

const REQUESTER = "argus";
const RELOAD_ATTEMPTS = 6;
const RELOAD_PAUSE_MS = 500;

interface Characteristics {
  delay_function?: Record<string, unknown>;
  drop_function?: Record<string, unknown>;
  corruption_functions?: Record<string, unknown>[];
  /** Only on an element with a backup path. */
  backup?: Record<string, unknown> | null;
}

interface Props {
  selected: PickInfo;
  readOnly: boolean;
}

function nonEmpty(value?: Record<string, unknown> | null): Record<string, unknown> | null {
  return value && Object.keys(value).length > 0 ? value : null;
}

function errorMessage(error: unknown): string {
  return error instanceof Error && error.message ? error.message : String(error);
}

/** The backup block of the raw characteristics, as the contingency requests take it; null on an element without one. */
function rawBackup(data: Characteristics): Record<string, unknown> | null {
  const backup = data.backup;
  return typeof backup === "object" && backup !== null && !Array.isArray(backup) ? backup : null;
}

/** What one direction of a link has that a contingency request depends on. */
function directionOf(data: Characteristics): DirectionInfo {
  return { hasQueue: data.delay_function?.type === "queue", backup: rawBackup(data) };
}

/** The backup path of the element, read-only: the card shows it as it shows the functions it cannot edit. */
const BackupSection: Component<{ backup: BackupPath }> = (props) => {
  const functions = () => [
    { label: "Delay function", value: props.backup.delay_function },
    { label: "Drop function", value: props.backup.drop_function },
  ].filter((entry) => entry.value !== null);
  return (
    <div class="space-y-2" data-testid="ifl-backup-path">
      <span class="text-xs text-text-muted">Backup path</span>
      <div class="flex items-center gap-2 pl-2">
        <span class="w-1/3 text-xs text-text-muted">Switchover</span>
        <span class="w-2/3 text-xs font-medium">{props.backup.switchover === null ? "—" : `${props.backup.switchover} s`}</span>
      </div>
      <For each={functions()}>
        {(entry) => (
          <div class="space-y-1 pl-2">
            <div class="flex items-center gap-2">
              <span class="w-1/3 text-xs text-text-muted">{entry.label}</span>
              <span class="w-2/3 text-xs font-medium break-all">{String(entry.value!.type ?? "—")}</span>
            </div>
            <pre class="text-[10px] leading-snug font-mono whitespace-pre-wrap break-all bg-bg border border-border rounded px-2 py-1 max-h-28 overflow-auto">
              {JSON.stringify(entry.value, null, 1)}
            </pre>
          </div>
        )}
      </For>
    </div>
  );
};

const emptyState = (): CharacteristicsState => ({
  delay_function: null,
  drop_function: null,
  corruption_functions: [],
});

/** Editors mounted from one loaded snapshot. A new revision builds a fresh group, so local edits are not reset. */
const Editors: Component<{
  revision: number;
  delay: Record<string, unknown> | null;
  drop: Record<string, unknown> | null;
  corruption: Record<string, unknown>[];
  readOnly: boolean;
  onDelay: (params: Record<string, unknown> | null, valid: boolean) => void;
  onDrop: (params: Record<string, unknown> | null, valid: boolean) => void;
  onCorruption: (items: Record<string, unknown>[], valid: boolean[]) => void;
}> = (props) => {
  const delayInit = props.delay;
  const dropInit = props.drop;
  const [items, setItems] = createSignal(props.corruption.slice());
  const [itemValid, setItemValid] = createSignal(props.corruption.map(() => true));

  function publish(next: Record<string, unknown>[], valid: boolean[]) {
    setItems(next);
    setItemValid(valid);
    props.onCorruption(next, valid);
  }

  return (
    <div data-revision={props.revision} class="space-y-3">
      <FunctionEditor
        functionClass="delay_function"
        initParams={delayInit ?? undefined}
        readOnly={props.readOnly}
        onChange={props.onDelay}
      />
      <FunctionEditor
        functionClass="drop_function"
        initParams={dropInit ?? undefined}
        readOnly={props.readOnly}
        onChange={props.onDrop}
      />
      <div class="space-y-2">
        <span class="text-xs text-text-muted">Corruption functions</span>
        <For each={items()}>
          {(cp, index) => (
            <div class="pl-2 border-l border-border">
              <FunctionEditor
                functionClass="corruption_function"
                initParams={cp}
                readOnly={props.readOnly}
                onChange={(params, valid) => {
                  if (!params) {
                    publish(items().filter((_, j) => j !== index()), itemValid().filter((_, j) => j !== index()));
                    return;
                  }
                  publish(
                    items().map((item, j) => j === index() ? params : item),
                    itemValid().map((flag, j) => j === index() ? valid : flag),
                  );
                }}
              />
              <Show when={!props.readOnly}>
                <button
                  class="text-xs text-red-400 hover:text-red-600 mt-1"
                  onClick={() => publish(
                    items().filter((_, j) => j !== index()),
                    itemValid().filter((_, j) => j !== index()),
                  )}
                >
                  Remove
                </button>
              </Show>
            </div>
          )}
        </For>
        <Show when={!props.readOnly}>
          <button
            class="text-xs text-accent hover:text-accent-hover"
            onClick={() => publish([...items(), {}], [...itemValid(), true])}
          >
            + Add corruption
          </button>
        </Show>
      </div>
    </div>
  );
};

export const IflCharacteristics: Component<Props> = (props) => {
  const ctx = useIflContext();
  const [loading, setLoading] = createSignal(true);
  const [error, setError] = createSignal<string | null>(null);
  const [saving, setSaving] = createSignal(false);
  const [revision, setRevision] = createSignal(0);
  let snapshot: CharacteristicsState = emptyState();
  let lastRead = "";

  const [loaded, setLoaded] = createSignal<CharacteristicsState>({
    delay_function: null,
    drop_function: null,
    corruption_functions: [],
  });
  const [delayParams, setDelayParams] = createSignal<Record<string, unknown> | null>(null);
  const [dropParams, setDropParams] = createSignal<Record<string, unknown> | null>(null);
  const [corruptionParams, setCorruptionParams] = createSignal<Record<string, unknown>[]>([]);
  const [delayValid, setDelayValid] = createSignal(true);
  const [dropValid, setDropValid] = createSignal(true);
  const [corruptionValid, setCorruptionValid] = createSignal<boolean[]>([]);
  const [backup, setBackup] = createSignal<Record<string, unknown> | null>(null);
  const [reverse, setReverse] = createSignal<DirectionInfo | null>(null);

  const getUrl = () => {
    const sel = props.selected;
    if (sel.elementType === "node")
      return `/get-node-characteristics?node=${encodeURIComponent(sel.nodeId)}&requester=${REQUESTER}`;
    return `/get-link-characteristics?from=${encodeURIComponent(sel.from)}&to=${encodeURIComponent(sel.to)}&requester=${REQUESTER}`;
  };

  const setUrl = () => {
    const sel = props.selected;
    if (sel.elementType === "node")
      return `/set-node-characteristics?node=${encodeURIComponent(sel.nodeId)}&requester=${REQUESTER}`;
    return `/set-link-characteristics?from=${encodeURIComponent(sel.from)}&to=${encodeURIComponent(sel.to)}&requester=${REQUESTER}`;
  };

  /** The characteristics of the same link in the opposite direction; null for a node. */
  const reverseGetUrl = () => {
    const sel = props.selected;
    if (sel.elementType === "node") return null;
    return `/get-link-characteristics?from=${encodeURIComponent(sel.to)}&to=${encodeURIComponent(sel.from)}&requester=${REQUESTER}`;
  };

  /** The same link in the opposite direction; null for a node. */
  const reverseSetUrl = () => {
    const sel = props.selected;
    if (sel.elementType === "node") return null;
    return `/set-link-characteristics?from=${encodeURIComponent(sel.to)}&to=${encodeURIComponent(sel.from)}&requester=${REQUESTER}`;
  };

  const edited = (): CharacteristicsState => ({
    delay_function: delayParams(),
    drop_function: dropParams(),
    corruption_functions: corruptionParams(),
  });

  const saveBody = () => characteristicsSaveBody(loaded(), edited());
  const canSave = () =>
    Object.keys(saveBody()).length > 0 && delayValid() && dropValid() && corruptionValid().every(Boolean) && !saving();

  function applyLoaded(data: Characteristics) {
    const delay = nonEmpty(data.delay_function);
    const drop = nonEmpty(data.drop_function);
    const corruption = (data.corruption_functions ?? []).filter((item) => item && Object.keys(item).length > 0);
    const state: CharacteristicsState = {
      delay_function: delay,
      drop_function: drop,
      corruption_functions: corruption,
    };
    snapshot = state;
    setLoaded(state);
    setDelayParams(delay);
    setDropParams(drop);
    setCorruptionParams(corruption);
    setDelayValid(true);
    setDropValid(true);
    setCorruptionValid(corruption.map(() => true));
    setBackup(rawBackup(data));
    setRevision((value) => value + 1);
  }

  // What the opposite direction of a link has, for the form of a contingency; the requests themselves are built from
  // the reading made at the time of Apply (readDirections).
  async function loadReverse() {
    const url = reverseGetUrl();
    if (!url) return;
    try {
      setReverse(directionOf(await backendGet<Characteristics>(url)));
    } catch {
      setReverse(null);
    }
  }

  async function load() {
    try {
      const data = await backendGet<Characteristics>(getUrl());
      lastRead = JSON.stringify(data);
      applyLoaded(data);
      setError(null);
    } catch (cause) {
      setError(`Failed to fetch characteristics: ${errorMessage(cause)}`);
    } finally {
      setLoading(false);
    }
  }

  onMount(() => { void load(); void loadReverse(); });

  async function save() {
    const current = edited();
    const body = characteristicsSaveBody(loaded(), current);
    if (Object.keys(body).length === 0) return;
    setSaving(true);
    setError(null);
    try {
      await backendPost(setUrl(), body);
      setLoaded(current);
    } catch (cause) {
      setError(errorMessage(cause));
    } finally {
      setSaving(false);
    }
  }

  // The characteristics as they are when the contingency is applied; the change to wait for is from this reading.
  let readAtAction: string | null = null;

  async function readDirection(url: string): Promise<{ read: DirectionRead; raw: string | null }> {
    try {
      const data = await backendGet<Characteristics>(url);
      return { read: { ok: true, has: directionOf(data) }, raw: JSON.stringify(data) };
    } catch (cause) {
      return { read: { ok: false, reason: errorMessage(cause) }, raw: null };
    }
  }

  // Read just before Apply what each direction the command goes to has: a backup removed, added or failed since the
  // card opened changes what the orchestrator accepts.
  async function readDirections(bothDirections: boolean): Promise<{ here: DirectionRead; reverse: DirectionRead | null }> {
    const reverseUrl = bothDirections ? reverseGetUrl() : null;
    const [here, reverse] = await Promise.all([readDirection(getUrl()), reverseUrl ? readDirection(reverseUrl) : Promise.resolve(null)]);
    readAtAction = here.raw;
    // The form follows what the opposite direction has now
    if (reverse?.read.ok) setReverse(reverse.read.has);
    return { here: here.read, reverse: reverse?.read ?? null };
  }

  // The orchestrator answers a live command once it is validated and applies it at its next simulation event:
  // the element is read again until the change shows, for a few seconds at most.
  async function applyContingency(body: Record<string, unknown>, reverseBody: Record<string, unknown> | null) {
    const before = readAtAction ?? lastRead;
    readAtAction = null;
    await backendPost(setUrl(), body);
    const reverseUrl = reverseBody ? reverseSetUrl() : null;
    try {
      if (reverseUrl && reverseBody) {
        try {
          await backendPost(reverseUrl, reverseBody);
        } catch (cause) {
          throw new Error(`Applied in this direction only. ${errorMessage(cause)}`);
        }
      }
      // An integrity contingency leaves the characteristics as they are: there is no change to wait for
      if (changesCharacteristics(body)) await reloadUntilChanged(before);
    } finally {
      // Read once this direction shows its change: the opposite one, sent just after it, has had the same time
      if (reverseUrl) void loadReverse();
    }
  }

  async function reloadUntilChanged(before: string) {
    let data = await backendGet<Characteristics>(getUrl());
    for (let attempt = 0; attempt < RELOAD_ATTEMPTS && JSON.stringify(data) === before; attempt++) {
      await new Promise((resolve) => setTimeout(resolve, RELOAD_PAUSE_MS));
      data = await backendGet<Characteristics>(getUrl());
    }
    lastRead = JSON.stringify(data);
    applyLoaded(data);
  }

  // Every contingency of the network was cleared from the menu bar: the element shown may have changed
  createEffect(on(ctx.contingenciesCleared, () => {
    reloadUntilChanged(lastRead).catch((cause) => setError(`Failed to fetch characteristics: ${errorMessage(cause)}`));
    void loadReverse();
  }, { defer: true }));

  return (
    <>
    {/* The state names the contingencies in force: it is the Game Master's to see */}
    <Show when={!props.readOnly}>
      <ElementStateSection selected={props.selected} />
    </Show>
    <div class="mt-3 pt-3 border-t border-border space-y-3">
      <Show when={loading()}>
        <p class="text-xs text-text-muted">Loading characteristics…</p>
      </Show>
      <Show when={error()}>
        {(message) => <p class="text-xs text-red-500">{message()}</p>}
      </Show>
      <Show when={!loading() && revision()}>
        <Show when={revision()} keyed>
          {(rev) => (
            <Editors
              revision={rev}
              delay={snapshot.delay_function}
              drop={snapshot.drop_function}
              corruption={snapshot.corruption_functions}
              readOnly={props.readOnly}
              onDelay={(params, valid) => { setDelayParams(params); setDelayValid(valid); }}
              onDrop={(params, valid) => { setDropParams(params); setDropValid(valid); }}
              onCorruption={(items, valid) => { setCorruptionParams(items); setCorruptionValid(valid); }}
            />
          )}
        </Show>

        <Show when={backupOf({ backup: backup() })}>
          {(path) => <BackupSection backup={path()} />}
        </Show>

        <Show when={!props.readOnly}>
          <button
            class="w-full text-xs bg-links text-white rounded px-3 py-1.5 hover:opacity-90 disabled:opacity-50"
            disabled={!canSave()}
            onClick={() => void save()}
          >
            {saving() ? "Saving…" : "Save"}
          </button>
          <ContingencySection
            elementKind={props.selected.elementType}
            elementName={props.selected.elementType === "node" ? props.selected.nodeId : undefined}
            hasQueue={loaded().delay_function?.type === "queue"}
            backup={backup()}
            reverse={reverse()}
            readDirections={readDirections}
            post={applyContingency}
          />
        </Show>
      </Show>
    </div>
    </>
  );
};
