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
  onCleanup,
  onMount,
  Show,
} from "solid-js";
import {
  applyEvent,
  describeRun,
  fetchRunState,
  getAssistantToken,
  getAssistantUrl,
  sendMessage,
  setAssistantToken,
  setAssistantUrl,
  stepLabel,
  stopAnswer,
  type AssistantEvent,
  type Message,
  type RunState,
} from "../chat";

// The conversation lives outside the component, so that closing and reopening
// the panel keeps it.
const [messages, setMessages] = createSignal<Message[]>([]);
const [conversationId, setConversationId] = createSignal<string | null>(null);
const [busy, setBusy] = createSignal(false);
let abort: AbortController | null = null;

const SUGGESTIONS = [
  "Start a 5-minute run on the 4Bus network with no event.",
  "Open line PL1 now.",
  "Where does the run stand, and what is scheduled?",
];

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
    await sendMessage(question, conversationId(), onEvent, abort.signal);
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
}

export function GmAssistant() {
  const [input, setInput] = createSignal("");
  const [run, setRun] = createSignal<RunState | null>(null);
  const [showSettings, setShowSettings] = createSignal(false);
  const [url, setUrl] = createSignal(getAssistantUrl());
  const [token, setToken] = createSignal(getAssistantToken());
  let bottomRef!: HTMLDivElement;
  let inputRef!: HTMLTextAreaElement;

  const refreshRun = async () => setRun(await fetchRunState());

  onMount(() => {
    void refreshRun();
    const timer = setInterval(() => void refreshRun(), 3000);
    onCleanup(() => clearInterval(timer));
  });

  createEffect(() => {
    messages();
    bottomRef?.scrollIntoView({ block: "end" });
  });

  const submit = () => {
    const text = input();
    setInput("");
    void ask(text);
  };

  const handleKeyDown = (event: KeyboardEvent) => {
    if (event.key === "Enter" && !event.shiftKey) {
      event.preventDefault();
      submit();
    }
  };

  const saveUrl = () => {
    setAssistantUrl(url());
    setAssistantToken(token());
    setUrl(getAssistantUrl());
    setShowSettings(false);
    void refreshRun();
  };

  return (
    <div class="flex flex-col w-full h-full min-h-0 bg-sidebar-bg text-fg overflow-hidden">
      <div class="px-3 py-2 border-b border-pre-border bg-bg text-xs shrink-0 space-y-1">
        <div class="flex items-center gap-2">
          <span
            class="inline-block w-2 h-2 rounded-full shrink-0"
            classList={{
              "bg-toast-border-success": run()?.state === "running",
              "bg-toast-border-error": run() === null,
              "bg-sidebar-non-existant":
                run() !== null && run()?.state !== "running",
            }}
          />
          <span class="flex-1 text-sidebar-fg" data-testid="run-state">
            {describeRun(run())}
          </span>
        </div>
        <div class="flex items-center gap-2 justify-end">
          <button
            class="px-2 py-0.5 rounded border border-pre-border text-sidebar-fg hover:text-fg disabled:opacity-40"
            disabled={busy() || messages().length === 0}
            onClick={newConversation}
          >
            New conversation
          </button>
          <button
            class="px-2 py-0.5 rounded border border-pre-border text-sidebar-fg hover:text-fg"
            onClick={() => setShowSettings(!showSettings())}
          >
            Service
          </button>
        </div>
      </div>

      <Show when={showSettings()}>
        <div class="px-3 py-2 border-b border-pre-border bg-bg text-xs shrink-0 space-y-1">
          <input
            class="w-full bg-transparent outline-none border border-pre-border rounded px-2 py-1 text-fg"
            value={url()}
            onInput={(event) => setUrl(event.currentTarget.value)}
            onKeyDown={(event) => event.key === "Enter" && saveUrl()}
            placeholder="Address: http://localhost:8095"
          />
          <div class="flex items-center gap-2">
            <input
              type="password"
              class="flex-1 min-w-0 bg-transparent outline-none border border-pre-border rounded px-2 py-1 text-fg"
              value={token()}
              onInput={(event) => setToken(event.currentTarget.value)}
              onKeyDown={(event) => event.key === "Enter" && saveUrl()}
              placeholder="Access token"
            />
            <button
              class="px-2 py-1 rounded bg-links text-white"
              onClick={saveUrl}
            >
              Save
            </button>
          </div>
        </div>
      </Show>

      <div class="flex-1 overflow-y-auto p-3 space-y-3 min-h-0 text-sm">
        <Show when={messages().length === 0}>
          <div class="text-sidebar-fg space-y-2">
            <p>
              Ask for a training scenario in plain words, or act on the run in
              progress.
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
                class="max-w-[92%] rounded px-3 py-2 leading-relaxed whitespace-pre-wrap break-words"
                classList={{
                  "bg-links text-white": message.role === "user",
                  "bg-bg border border-pre-border":
                    message.role === "assistant",
                }}
              >
                <For each={message.parts}>
                  {(part) =>
                    part.kind === "text" ? (
                      <Show when={part.text.trim()}>
                        <div class="mb-1 last:mb-0">{part.text.trim()}</div>
                      </Show>
                    ) : (
                      <div
                        class="mb-1 text-xs font-mono"
                        title={part.result ?? ""}
                      >
                        <span
                          classList={{
                            "text-sidebar-fg": part.status === "running",
                            "text-toast-border-success": part.status === "ok",
                            "text-toast-border-error": part.status === "error",
                          }}
                        >
                          {part.status === "running"
                            ? "…"
                            : part.status === "ok"
                              ? "✔"
                              : "✖"}{" "}
                          {stepLabel(part.name)}
                        </span>
                        <Show when={part.summary}>
                          <div class="pl-4 text-code-text break-all">
                            {part.summary}
                          </div>
                        </Show>
                        <Show when={part.status === "error" && part.result}>
                          <div class="pl-4 text-toast-border-error break-all">
                            {part.result}
                          </div>
                        </Show>
                      </div>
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
              </div>
            </div>
          )}
        </For>
        <div ref={bottomRef} />
      </div>

      <div class="p-3 border-t border-pre-border bg-bg flex gap-2 items-end shrink-0">
        <textarea
          ref={inputRef}
          value={input()}
          onInput={(event) => setInput(event.currentTarget.value)}
          onKeyDown={handleKeyDown}
          placeholder="Ask the assistant…"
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
