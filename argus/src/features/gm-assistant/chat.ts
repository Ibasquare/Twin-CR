/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * Client of the Game Master assistant service: a local service that runs the
 * assistant and streams each answer back as one JSON event per line.
 */

export const DEFAULT_ASSISTANT_URL = "http://localhost:8095";
const URL_KEY = "gm_assistant_url";
const TOKEN_KEY = "gm_assistant_token";

export type AssistantEvent =
  | { type: "start"; conversation_id: string | null }
  | { type: "text_start" }
  | { type: "text"; text: string }
  | { type: "tool"; id: string; name: string; summary: string }
  | { type: "tool_result"; id: string; name: string; ok: boolean; text: string }
  | { type: "ping" }
  | { type: "done"; conversation_id: string | null; duration_s: number }
  | { type: "error"; message: string };

export type Step = {
  kind: "step";
  id: string;
  name: string;
  summary: string;
  status: "running" | "ok" | "error";
  result?: string;
};

export type Text = { kind: "text"; text: string };

/** A message is a sequence of texts and steps, in the order they happened. */
export type Message = {
  id: string;
  role: "user" | "assistant";
  parts: (Text | Step)[];
  error?: string;
  pending: boolean;
};

export type RunState = {
  state: string;
  simulation_id?: string;
  simulation_time_s?: number;
  horizon_s?: number;
  remaining_s?: number;
};

export function getAssistantUrl(): string {
  return localStorage.getItem(URL_KEY) || DEFAULT_ASSISTANT_URL;
}

export function setAssistantUrl(url: string): void {
  const clean = url.trim().replace(/\/+$/, "");
  if (clean) localStorage.setItem(URL_KEY, clean);
  else localStorage.removeItem(URL_KEY);
}

/** The access token of the assistant service (the service prints where it keeps it). */
export function getAssistantToken(): string {
  return localStorage.getItem(TOKEN_KEY) ?? "";
}

export function setAssistantToken(token: string): void {
  const clean = token.trim();
  if (clean) localStorage.setItem(TOKEN_KEY, clean);
  else localStorage.removeItem(TOKEN_KEY);
}

function headers(json: boolean): Record<string, string> {
  return {
    ...(json ? { "Content-Type": "application/json" } : {}),
    Authorization: `Bearer ${getAssistantToken()}`,
  };
}

/** Split a buffer of JSON lines into complete events and the unfinished rest. */
export function parseEvents(buffer: string): {
  events: AssistantEvent[];
  rest: string;
} {
  const events: AssistantEvent[] = [];
  const lines = buffer.split("\n");
  const rest = lines.pop() ?? "";
  for (const line of lines) {
    if (!line.trim()) continue;
    try {
      events.push(JSON.parse(line) as AssistantEvent);
    } catch {
      // a line that is not JSON is ignored
    }
  }
  return { events, rest };
}

/** Apply one event of the answer in progress to the assistant's message. */
export function applyEvent(message: Message, event: AssistantEvent): Message {
  const parts = message.parts;
  const last = parts[parts.length - 1];
  switch (event.type) {
    case "text_start":
      return { ...message, parts: [...parts, { kind: "text", text: "" }] };
    case "text":
      return last?.kind === "text"
        ? {
            ...message,
            parts: [
              ...parts.slice(0, -1),
              { kind: "text", text: last.text + event.text },
            ],
          }
        : { ...message, parts: [...parts, { kind: "text", text: event.text }] };
    case "tool":
      return {
        ...message,
        parts: [
          ...parts,
          {
            kind: "step",
            id: event.id,
            name: event.name,
            summary: event.summary,
            status: "running",
          },
        ],
      };
    case "tool_result":
      return {
        ...message,
        parts: parts.map((part) =>
          part.kind === "step" && part.id === event.id
            ? {
                ...part,
                status: event.ok ? "ok" : "error",
                result: event.text,
              }
            : part,
        ),
      };
    case "error":
      return { ...message, error: event.message };
    case "done":
      return { ...message, pending: false };
    default:
      return message;
  }
}

const STEP_LABELS: Record<string, string> = {
  gm_dsl_reference: "Reading the scenario language",
  gm_network_elements: "Listing the network elements",
  gm_autocomplete: "Looking up a name",
  gm_validate_dsl: "Checking the scenario",
  gm_start_scenario: "Starting the run",
  gm_run_scenario: "Running the scenario",
  gm_run_status: "Reading the run status",
  gm_live_command: "Acting on the run",
  gm_cancel_event: "Cancelling an event",
  gm_read_telemetry: "Reading the measurements",
};

export function stepLabel(name: string): string {
  return STEP_LABELS[name] ?? name;
}

/** One line on the run for the panel header. */
export function describeRun(run: RunState | null): string {
  if (!run) return "Service not reachable";
  if (run.state === "unauthorized") return "Access token missing or wrong";
  if (run.state === "running") {
    return `Run in progress: ${Math.round(run.simulation_time_s ?? 0)} s of ${run.horizon_s ?? "?"} s`;
  }
  if (run.state === "finished") return "Run finished";
  return "No run in progress";
}

/**
 * Send a message and report each event of the answer.
 * Resolves when the answer is complete; rejects if the service cannot be reached.
 */
export async function sendMessage(
  message: string,
  conversationId: string | null,
  onEvent: (event: AssistantEvent) => void,
  signal?: AbortSignal,
): Promise<void> {
  const response = await fetch(`${getAssistantUrl()}/chat`, {
    method: "POST",
    headers: headers(true),
    body: JSON.stringify({ message, conversation_id: conversationId }),
    signal,
  });
  if (!response.ok || !response.body) {
    let detail = `${response.status}`;
    try {
      detail = (await response.json()).error ?? detail;
    } catch {
      // keep the status code
    }
    throw new Error(detail);
  }
  const reader = response.body.getReader();
  const decoder = new TextDecoder();
  let buffer = "";
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    buffer += decoder.decode(value, { stream: true });
    const parsed = parseEvents(buffer);
    buffer = parsed.rest;
    parsed.events.forEach(onEvent);
  }
}

export async function stopAnswer(conversationId: string | null): Promise<void> {
  if (!conversationId) return;
  await fetch(`${getAssistantUrl()}/stop`, {
    method: "POST",
    headers: headers(true),
    body: JSON.stringify({ conversation_id: conversationId }),
  }).catch(() => undefined);
}

export async function fetchRunState(): Promise<RunState | null> {
  try {
    const response = await fetch(`${getAssistantUrl()}/run`, {
      headers: headers(false),
    });
    if (response.status === 401) return { state: "unauthorized" };
    return response.ok ? ((await response.json()) as RunState) : null;
  } catch {
    return null;
  }
}
