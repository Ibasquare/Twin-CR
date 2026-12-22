/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  createEffect,
  createMemo,
  createSignal,
  For,
  onCleanup,
  onMount,
  Show,
} from "solid-js";
import {
  actionTitle,
  applyEvent,
  decideAction,
  describeRun,
  fetchActions,
  fetchEngines,
  fetchRunState,
  getAssistantToken,
  getAssistantUrl,
  loadConversation,
  loadHistory,
  messageText,
  pushHistory,
  runProgress,
  saveConversation,
  sendMessage,
  setAssistantToken,
  setAssistantUrl,
  setConfirmActions,
  stepLabel,
  stopAnswer,
  type Actions,
  type AssistantEvent,
  type Engines,
  type Message,
  type RunState,
  type Step,
} from "../chat";
import { Markdown } from "./Markdown";
import { RunTab } from "./RunTab";
import { StackTab } from "./StackTab";

// The conversation lives outside the component, so that closing and reopening
// the panel keeps it; it is also stored, so that a restart of Argus keeps it.
const stored = loadConversation();
const [messages, setMessages] = createSignal<Message[]>(stored.messages);
const [conversationId, setConversationId] = createSignal<string | null>(
  stored.conversationId,
);
const [engine, setEngine] = createSignal<string | null>(stored.engine);
const [model, setModel] = createSignal<string | null>(stored.model);
const [busy, setBusy] = createSignal(false);
const [history, setHistory] = createSignal<string[]>(loadHistory());
let abort: AbortController | null = null;

const persist = () =>
  saveConversation({
    conversationId: conversationId(),
    engine: engine(),
    model: model(),
    messages: messages(),
  });

const SUGGESTIONS = [
  "Start a 5-minute run on the 4Bus network with no event.",
  "Open line PL1 now.",
  "Where does the run stand, and what is scheduled?",
  "Are all the components healthy? Anything wrong in the logs?",
  "How did the flow on line PL3 change during this run?",
];

type Tab = "chat" | "run" | "stack";

function updateLast(update: (message: Message) => Message) {
  setMessages((all) =>
    all.map((message, index) =>
      index === all.length - 1 ? update(message) : message,
    ),
  );
}

async function ask(text: string) {
  const question = text.trim();
  if (!question || busy()) return;
  setBusy(true);
  setHistory((all) => pushHistory(all, question));
  setMessages((all) => [
    ...all,
    {
      id: crypto.randomUUID(),
      role: "user",
      parts: [{ kind: "text", text: question }],
      pending: false,
    },
    {
      id: crypto.randomUUID(),
      role: "assistant",
      parts: [],
      pending: true,
    },
  ]);
  abort = new AbortController();
  const onEvent = (event: AssistantEvent) => {
    if (
      (event.type === "start" || event.type === "done") &&
      event.conversation_id
    ) {
      setConversationId(event.conversation_id);
    }
    updateLast((message) => applyEvent(message, event));
  };
  try {
    await sendMessage(question, conversationId(), onEvent, abort.signal, {
      ...(engine() ? { engine: engine()! } : {}),
      ...(model() ? { model: model()! } : {}),
    });
  } catch (error) {
    const stopped = abort.signal.aborted;
    updateLast((message) => ({
      ...message,
      error: stopped
        ? "Stopped."
        : `The assistant service did not answer (${error instanceof Error ? error.message : String(error)}).`,
    }));
  } finally {
    updateLast((message) => ({ ...message, pending: false }));
    abort = null;
    setBusy(false);
    persist();
  }
}

function stop() {
  void stopAnswer(conversationId());
  abort?.abort();
}

function newConversation() {
  if (busy()) return;
  setMessages([]);
  setConversationId(null);
  persist();
}

function StepLine(props: { step: Step }) {
  const [open, setOpen] = createSignal(false);
  return (
    <div class="mb-1 text-xs font-mono">
      <button
        class="text-left"
        classList={{
          "text-sidebar-fg": props.step.status === "running",
          "text-toast-border-success": props.step.status === "ok",
          "text-toast-border-error": props.step.status === "error",
        }}
        title="Show what came back"
        onClick={() => setOpen(!open())}
      >
        {props.step.status === "running"
          ? "…"
          : props.step.status === "ok"
            ? "✔"
            : "✖"}{" "}
        {stepLabel(props.step.name)}
      </button>
      <Show when={props.step.summary}>
        <div class="pl-4 text-code-text break-all">{props.step.summary}</div>
      </Show>
      <Show
        when={(open() || props.step.status === "error") && props.step.result}
      >
        <pre
          class="ml-4 mt-0.5 p-1 rounded bg-pre-bg border border-pre-border whitespace-pre-wrap break-all max-h-40 overflow-y-auto"
          classList={{
            "text-toast-border-error": props.step.status === "error",
            "text-code-text": props.step.status !== "error",
          }}
        >
          {props.step.result}
        </pre>
      </Show>
    </div>
  );
}

export function GmAssistant() {
  const [input, setInput] = createSignal("");
  const [tab, setTab] = createSignal<Tab>("chat");
  const [run, setRun] = createSignal<RunState | null>(null);
  const [engines, setEngines] = createSignal<Engines | null>(null);
  const [actions, setActions] = createSignal<Actions | null>(null);
  const [showSettings, setShowSettings] = createSignal(false);
  const [url, setUrl] = createSignal(getAssistantUrl());
  const [token, setToken] = createSignal(getAssistantToken());
  const [copied, setCopied] = createSignal<string | null>(null);
  let historyIndex = -1;
  let bottomRef!: HTMLDivElement;
  let inputRef!: HTMLTextAreaElement;

  const refreshRun = async () => setRun(await fetchRunState());
  const refreshActions = async () => setActions(await fetchActions());
  const refreshEngines = async () => {
    const reply = await fetchEngines();
    setEngines(reply);
    if (reply && !reply.engines.some((e) => e.id === engine() && e.available)) {
      setEngine(reply.default);
      setModel(null);
    }
  };

  onMount(() => {
    void refreshRun();
    void refreshEngines();
    void refreshActions();
    const slow = setInterval(() => void refreshRun(), 3000);
    // an action may be waiting for the instructor: look often while answering
    const fast = setInterval(() => void refreshActions(), 1500);
    onCleanup(() => {
      clearInterval(slow);
      clearInterval(fast);
    });
  });

  createEffect(() => {
    messages();
    actions();
    if (tab() === "chat") bottomRef?.scrollIntoView({ block: "end" });
  });

  const currentEngine = createMemo(() =>
    engines()?.engines.find((e) => e.id === engine()),
  );
  // the model in use: the one chosen, else the engine's own default
  const shownModel = () => model() ?? currentEngine()?.default_model ?? "";
  const pending = () => actions()?.pending ?? [];
  const locked = () => conversationId() !== null; // a conversation keeps its engine

  const submit = () => {
    const text = input();
    setInput("");
    historyIndex = -1;
    setTab("chat");
    void ask(text);
  };

  const handleKeyDown = (event: KeyboardEvent) => {
    if (event.key === "Enter" && !event.shiftKey) {
      event.preventDefault();
      submit();
      return;
    }
    // Up and Down walk through what was typed before, from an empty input
    const all = history();
    if (event.key === "ArrowUp" && (input() === "" || historyIndex >= 0)) {
      if (all.length === 0) return;
      event.preventDefault();
      historyIndex =
        historyIndex < 0 ? all.length - 1 : Math.max(0, historyIndex - 1);
      setInput(all[historyIndex]);
    } else if (event.key === "ArrowDown" && historyIndex >= 0) {
      event.preventDefault();
      historyIndex += 1;
      if (historyIndex >= all.length) {
        historyIndex = -1;
        setInput("");
      } else {
        setInput(all[historyIndex]);
      }
    }
  };

  const saveService = () => {
    setAssistantUrl(url());
    setAssistantToken(token());
    setUrl(getAssistantUrl());
    setShowSettings(false);
    void refreshRun();
    void refreshEngines();
    void refreshActions();
  };

  const decide = async (id: string, allow: boolean) => {
    await decideAction(id, allow);
    void refreshActions();
  };

  const changeConfirm = async (value: boolean) => {
    await setConfirmActions(value);
    void refreshActions();
  };

  const copy = async (message: Message) => {
    try {
      await navigator.clipboard.writeText(messageText(message));
      setCopied(message.id);
      setTimeout(() => setCopied(null), 1500);
    } catch {
      // the clipboard is not available: nothing to do
    }
  };

  const askFrom = (question: string) => {
    setTab("chat");
    void ask(question);
  };

  const tabButton = (id: Tab, label: string) => (
    <button
      class="px-3 py-1 text-xs border-b-2"
      classList={{
        "border-links text-fg": tab() === id,
        "border-transparent text-sidebar-fg hover:text-fg": tab() !== id,
      }}
      data-testid={`tab-${id}`}
      onClick={() => setTab(id)}
    >
      {label}
    </button>
  );

  return (
    <div class="flex flex-col w-full h-full min-h-0 bg-sidebar-bg text-fg overflow-hidden">
      <div class="px-3 pt-2 border-b border-pre-border bg-bg text-xs shrink-0 space-y-1">
        <div class="flex items-center gap-2">
          <span
            class="inline-block w-2 h-2 rounded-full shrink-0"
            classList={{
              "bg-toast-border-success": run()?.state === "running",
              "bg-toast-border-error":
                run() === null || run()?.state === "unauthorized",
              "bg-sidebar-non-existant":
                run() !== null &&
                run()?.state !== "running" &&
                run()?.state !== "unauthorized",
            }}
          />
          <span class="flex-1 text-sidebar-fg" data-testid="run-state">
            {describeRun(run())}
          </span>
          <button
            class="px-2 py-0.5 rounded border border-pre-border text-sidebar-fg hover:text-fg"
            onClick={() => setShowSettings(!showSettings())}
          >
            Service
          </button>
        </div>
        <Show when={run()?.state === "running"}>
          <div class="h-1 rounded bg-pre-bg overflow-hidden">
            <div
              class="h-full bg-links"
              style={{ width: `${Math.round(runProgress(run()) * 100)}%` }}
            />
          </div>
        </Show>
        <div class="flex items-center gap-2">
          <select
            class="flex-1 min-w-0 bg-bg border border-pre-border rounded px-1 py-0.5 text-fg disabled:opacity-60"
            value={engine() ?? ""}
            disabled={busy() || locked() || !engines()}
            title={
              locked()
                ? "A conversation keeps its engine: start a new one to change it"
                : (currentEngine()?.note ?? "")
            }
            data-testid="engine-select"
            onChange={(event) => {
              setEngine(event.currentTarget.value);
              setModel(null);
              persist();
            }}
          >
            <For each={engines()?.engines ?? []}>
              {(info) => (
                <option
                  value={info.id}
                  disabled={!info.available}
                  selected={info.id === engine()}
                >
                  {info.label}
                  {info.available ? "" : " (not available)"}
                </option>
              )}
            </For>
          </select>
          <select
            class="flex-1 min-w-0 bg-bg border border-pre-border rounded px-1 py-0.5 text-fg disabled:opacity-60"
            value={shownModel()}
            disabled={busy() || locked() || !currentEngine()}
            data-testid="model-select"
            onChange={(event) => {
              setModel(event.currentTarget.value);
              persist();
            }}
          >
            <For each={currentEngine()?.models ?? []}>
              {(name) => (
                <option value={name} selected={name === shownModel()}>
                  {name}
                </option>
              )}
            </For>
          </select>
          <button
            class="px-2 py-0.5 rounded border border-pre-border text-sidebar-fg hover:text-fg disabled:opacity-40 whitespace-nowrap"
            disabled={busy() || messages().length === 0}
            onClick={newConversation}
          >
            New
          </button>
        </div>
        <div class="flex">
          {tabButton("chat", "Chat")}
          {tabButton("run", "Run")}
          {tabButton("stack", "Stack")}
        </div>
      </div>

      <Show when={showSettings()}>
        <div class="px-3 py-2 border-b border-pre-border bg-bg text-xs shrink-0 space-y-1">
          <input
            class="w-full bg-transparent outline-none border border-pre-border rounded px-2 py-1 text-fg"
            value={url()}
            onInput={(event) => setUrl(event.currentTarget.value)}
            onKeyDown={(event) => event.key === "Enter" && saveService()}
            placeholder="Address: http://localhost:8095"
          />
          <div class="flex items-center gap-2">
            <input
              type="password"
              class="flex-1 min-w-0 bg-transparent outline-none border border-pre-border rounded px-2 py-1 text-fg"
              value={token()}
              onInput={(event) => setToken(event.currentTarget.value)}
              onKeyDown={(event) => event.key === "Enter" && saveService()}
              placeholder="Access token"
            />
            <button
              class="px-2 py-1 rounded bg-links text-white"
              onClick={saveService}
            >
              Save
            </button>
          </div>
        </div>
      </Show>

      <Show when={pending().length > 0}>
        <div class="px-3 py-2 border-b border-pre-border bg-bg shrink-0 space-y-2">
          <For each={pending()}>
            {(action) => (
              <div
                class="rounded border border-links p-2 text-xs space-y-1"
                data-testid="pending-action"
              >
                <div class="font-semibold">{actionTitle(action)}</div>
                <pre class="font-mono text-code-text whitespace-pre-wrap break-words max-h-32 overflow-y-auto">
                  {action.summary}
                </pre>
                <div class="flex gap-2">
                  <button
                    class="px-3 py-1 rounded bg-links text-white"
                    onClick={() => void decide(action.id, true)}
                  >
                    Allow
                  </button>
                  <button
                    class="px-3 py-1 rounded border border-pre-border text-sidebar-fg hover:text-fg"
                    onClick={() => void decide(action.id, false)}
                  >
                    Refuse
                  </button>
                </div>
              </div>
            )}
          </For>
        </div>
      </Show>

      <Show when={tab() === "run"}>
        <RunTab
          run={run()}
          confirmActions={actions()?.confirm_actions ?? true}
          onConfirmActions={(value) => void changeConfirm(value)}
          onChanged={() => void refreshRun()}
          onAsk={askFrom}
        />
      </Show>

      <Show when={tab() === "stack"}>
        <StackTab />
      </Show>

      <Show when={tab() === "chat"}>
        <div class="flex-1 overflow-y-auto p-3 space-y-3 min-h-0 text-sm">
          <Show when={messages().length === 0}>
            <div class="text-sidebar-fg space-y-2">
              <p>
                Ask for a training scenario in plain words, act on the run in
                progress, or ask what happened: the assistant can read the
                measurements, the logs and every component.
              </p>
              <For each={SUGGESTIONS}>
                {(suggestion) => (
                  <button
                    class="block w-full text-left px-2 py-1 rounded border border-pre-border bg-bg hover:text-fg"
                    onClick={() => void ask(suggestion)}
                  >
                    {suggestion}
                  </button>
                )}
              </For>
            </div>
          </Show>

          <For each={messages()}>
            {(message) => (
              <div
                class="flex"
                classList={{ "justify-end": message.role === "user" }}
              >
                <div
                  class="max-w-[92%] rounded px-3 py-2 leading-relaxed break-words"
                  classList={{
                    "bg-links text-white whitespace-pre-wrap":
                      message.role === "user",
                    "bg-bg border border-pre-border":
                      message.role === "assistant",
                  }}
                >
                  <For each={message.parts}>
                    {(part) =>
                      part.kind === "text" ? (
                        <Show when={part.text.trim()}>
                          <div class="mb-1 last:mb-0">
                            <Show
                              when={message.role === "assistant"}
                              fallback={part.text.trim()}
                            >
                              <Markdown text={part.text.trim()} />
                            </Show>
                          </div>
                        </Show>
                      ) : (
                        <StepLine step={part} />
                      )
                    }
                  </For>
                  <Show when={message.pending && message.parts.length === 0}>
                    <span class="text-sidebar-fg italic">Thinking…</span>
                  </Show>
                  <Show when={message.error}>
                    <div class="mt-1 text-toast-border-error">
                      {message.error}
                    </div>
                  </Show>
                  <Show
                    when={
                      message.role === "assistant" &&
                      !message.pending &&
                      messageText(message)
                    }
                  >
                    <button
                      class="mt-1 text-[11px] text-sidebar-fg hover:text-fg"
                      onClick={() => void copy(message)}
                    >
                      {copied() === message.id ? "Copied" : "Copy"}
                    </button>
                  </Show>
                </div>
              </div>
            )}
          </For>
          <div ref={bottomRef} />
        </div>
      </Show>

      <div class="p-3 border-t border-pre-border bg-bg flex gap-2 items-end shrink-0">
        <textarea
          ref={inputRef}
          value={input()}
          onInput={(event) => {
            setInput(event.currentTarget.value);
            historyIndex = -1;
          }}
          onKeyDown={handleKeyDown}
          placeholder="Ask the assistant…"
          title="Enter sends, Shift+Enter adds a line, Up recalls earlier requests"
          class="flex-1 bg-transparent outline-none resize-none text-sm text-fg placeholder:text-sidebar-non-existant min-h-[24px] max-h-[160px]"
          rows={Math.min(input().split("\n").length || 1, 6)}
        />
        <Show
          when={busy()}
          fallback={
            <button
              class="px-3 py-1 rounded bg-links text-white text-sm disabled:opacity-40"
              disabled={!input().trim()}
              onClick={submit}
            >
              Send
            </button>
          }
        >
          <button
            class="px-3 py-1 rounded border border-pre-border text-sm text-sidebar-fg hover:text-fg"
            onClick={stop}
          >
            Stop
          </button>
        </Show>
      </div>
    </div>
  );
}
