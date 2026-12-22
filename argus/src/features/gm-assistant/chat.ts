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
  | {
      type: "start";
      conversation_id: string | null;
      engine?: string;
      model?: string | null;
    }
  | { type: "text_start" }
  | { type: "text"; text: string }
  | { type: "tool"; id: string; name: string; summary: string; server?: string }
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

/** An event of the run's scenario, as the orchestrator lists it. */
export type RunEvent = {
  id: number;
  describe: string;
  status: string;
  kind?: string;
  source?: string;
  execution_time?: number;
  interval_start?: number;
  interval_end?: number;
};

export type RunState = {
  state: string;
  simulation_id?: string;
  case?: string;
  detail?: string;
  simulation_time_s?: number;
  horizon_s?: number;
  remaining_s?: number;
  events?: RunEvent[];
};

export type EngineInfo = {
  id: string;
  label: string;
  available: boolean;
  reason: string | null;
  models: string[];
  default_model: string | null;
  note?: string;
};

export type Engines = { default: string; engines: EngineInfo[] };

/** An action the assistant asked for, waiting for the instructor's decision. */
export type PendingAction = {
  id: string;
  tool: string;
  summary: string;
  created: number;
};

export type Actions = { confirm_actions: boolean; pending: PendingAction[] };

export type ComponentState = {
  component: string;
  container: string;
  status: string;
  health?: string | null;
  image?: string;
  published_ports?: string[];
};

export type Outcome = { ok: boolean; detail: string };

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
  gm_components: "Checking the components",
  gm_logs: "Reading the logs",
  gm_session_files: "Reading the session files",
  gm_nats_peek: "Listening to the message bus",
  gm_http_get: "Asking a component",
  list_databases: "Listing the databases",
  list_tables: "Listing the tables",
  run_query: "Querying the database",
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
  choice?: { engine?: string; model?: string },
): Promise<void> {
  const response = await fetch(`${getAssistantUrl()}/chat`, {
    method: "POST",
    headers: headers(true),
    body: JSON.stringify({
      message,
      conversation_id: conversationId,
      // a conversation keeps the engine it started with
      ...(conversationId ? {} : (choice ?? {})),
    }),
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

async function getJson<T>(path: string): Promise<T | null> {
  try {
    const response = await fetch(`${getAssistantUrl()}${path}`, {
      headers: headers(false),
    });
    return response.ok ? ((await response.json()) as T) : null;
  } catch {
    return null;
  }
}

async function postJson<T>(path: string, body: unknown): Promise<T | null> {
  try {
    const response = await fetch(`${getAssistantUrl()}${path}`, {
      method: "POST",
      headers: headers(true),
      body: JSON.stringify(body),
    });
    return (await response.json()) as T;
  } catch {
    return null;
  }
}

const UNREACHABLE: Outcome = {
  ok: false,
  detail: "The assistant service did not answer.",
};

function outcome(
  reply: { ok?: boolean; detail?: string; error?: string } | null,
): Outcome {
  if (!reply) return UNREACHABLE;
  return {
    ok: reply.ok === true,
    detail: reply.detail ?? reply.error ?? (reply.ok ? "Done." : "Refused."),
  };
}

export const fetchEngines = () => getJson<Engines>("/engines");
export const fetchActions = () => getJson<Actions>("/actions");
export const fetchComponents = () => getJson<ComponentState[]>("/components");

export async function fetchLogs(
  component: string,
  grep: string,
  tail = 200,
): Promise<string> {
  const query = new URLSearchParams({ component, tail: String(tail) });
  if (grep.trim()) query.set("grep", grep.trim());
  const reply = await getJson<{ text?: string; error?: string }>(
    `/logs?${query.toString()}`,
  );
  return reply?.text ?? reply?.error ?? "The logs could not be read.";
}

/** Send DSL to the run in progress, without the assistant. */
export async function sendCommand(dsl: string): Promise<Outcome> {
  return outcome(await postJson("/run/command", { dsl }));
}

export async function cancelRunEvent(id: number): Promise<Outcome> {
  return outcome(await postJson(`/run/events/${id}/cancel`, {}));
}

export async function decideAction(
  id: string,
  allow: boolean,
): Promise<boolean> {
  const reply = await postJson<{ ok?: boolean }>(`/actions/${id}`, { allow });
  return reply?.ok === true;
}

export async function setConfirmActions(value: boolean): Promise<void> {
  await postJson("/settings", { confirm_actions: value });
}

/** Share of the run already simulated, between 0 and 1. */
export function runProgress(run: RunState | null): number {
  if (!run || !run.horizon_s) return 0;
  if (run.state === "finished") return 1;
  return Math.max(0, Math.min(1, (run.simulation_time_s ?? 0) / run.horizon_s));
}

/** When an event of the scenario happens, in simulation time. */
export function eventTime(event: RunEvent): string {
  if (event.interval_start !== undefined && event.interval_end !== undefined) {
    return `${event.interval_start} s to ${event.interval_end} s`;
  }
  return event.execution_time !== undefined ? `${event.execution_time} s` : "";
}

/** Events in the order they happen; those still to come can be cancelled. */
export function sortEvents(events: RunEvent[] | undefined): RunEvent[] {
  const at = (event: RunEvent) =>
    event.execution_time ?? event.interval_start ?? 0;
  return [...(events ?? [])].sort((a, b) => at(a) - at(b) || a.id - b.id);
}

export function canCancel(event: RunEvent): boolean {
  return event.status === "ready" || event.status === "ongoing";
}

/** Sentence shown to the instructor for an action waiting for their decision. */
export function actionTitle(action: PendingAction): string {
  switch (action.tool) {
    case "gm_start_scenario":
    case "gm_run_scenario":
      return "The assistant wants to start a run";
    case "gm_live_command":
      return "The assistant wants to act on the run";
    case "gm_cancel_event":
      return "The assistant wants to cancel an event";
    default:
      return `The assistant wants to use ${action.tool}`;
  }
}

// ---------------------------------------------------------------- text layout

export type Inline = { text: string; bold?: boolean; code?: boolean };

export type Block =
  | { type: "paragraph"; inline: Inline[] }
  | { type: "heading"; inline: Inline[] }
  | { type: "list"; ordered: boolean; items: Inline[][] }
  | { type: "code"; text: string }
  | { type: "table"; rows: Inline[][][] };

/** Split a line into plain, bold and code pieces. */
export function parseInline(line: string): Inline[] {
  const out: Inline[] = [];
  const pattern = /`([^`]+)`|\*\*([^*]+)\*\*/g;
  let position = 0;
  for (const match of line.matchAll(pattern)) {
    if (match.index > position) {
      out.push({ text: line.slice(position, match.index) });
    }
    if (match[1] !== undefined) out.push({ text: match[1], code: true });
    else out.push({ text: match[2], bold: true });
    position = match.index + match[0].length;
  }
  if (position < line.length) out.push({ text: line.slice(position) });
  return out;
}

const tableCells = (line: string) =>
  line
    .trim()
    .replace(/^\||\|$/g, "")
    .split("|")
    .map((cell) => parseInline(cell.trim()));

/**
 * Lay an answer out as blocks: paragraphs, headings, lists, tables and code.
 * The answer is never inserted as HTML: only these blocks are displayed.
 */
export function parseBlocks(text: string): Block[] {
  const blocks: Block[] = [];
  const lines = text.replace(/\r/g, "").split("\n");
  let paragraph: string[] = [];
  const flush = () => {
    if (paragraph.length > 0) {
      blocks.push({
        type: "paragraph",
        inline: parseInline(paragraph.join(" ")),
      });
      paragraph = [];
    }
  };
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];
    if (line.trimStart().startsWith("```")) {
      flush();
      const code: string[] = [];
      for (
        i++;
        i < lines.length && !lines[i].trimStart().startsWith("```");
        i++
      ) {
        code.push(lines[i]);
      }
      blocks.push({ type: "code", text: code.join("\n") });
      continue;
    }
    const heading = /^#{1,6}\s+(.*)$/.exec(line);
    const item = /^\s*(?:([-*•])|(\d+)[.)])\s+(.*)$/.exec(line);
    if (heading) {
      flush();
      blocks.push({ type: "heading", inline: parseInline(heading[1]) });
    } else if (item) {
      flush();
      const ordered = item[2] !== undefined;
      const last = blocks[blocks.length - 1];
      if (last?.type === "list" && last.ordered === ordered) {
        last.items.push(parseInline(item[3]));
      } else {
        blocks.push({ type: "list", ordered, items: [parseInline(item[3])] });
      }
    } else if (line.trim().startsWith("|") && line.trim().endsWith("|")) {
      flush();
      if (/^[\s|:-]+$/.test(line)) continue; // the rule under the header row
      const last = blocks[blocks.length - 1];
      if (last?.type === "table") last.rows.push(tableCells(line));
      else blocks.push({ type: "table", rows: [tableCells(line)] });
    } else if (!line.trim()) {
      flush();
    } else {
      paragraph.push(line.trim());
    }
  }
  flush();
  return blocks;
}

/** The plain text of a message, for the copy button. */
export function messageText(message: Message): string {
  return message.parts
    .filter((part): part is Text => part.kind === "text")
    .map((part) => part.text.trim())
    .filter(Boolean)
    .join("\n\n");
}

// --------------------------------------------------------------- persistence

const CONVERSATION_KEY = "gm_assistant_conversation";
const HISTORY_KEY = "gm_assistant_history";
const MAX_STORED_MESSAGES = 60;

export type Stored = {
  conversationId: string | null;
  engine: string | null;
  model: string | null;
  messages: Message[];
};

/** Keep the conversation across a restart of Argus. */
export function saveConversation(stored: Stored): void {
  try {
    localStorage.setItem(
      CONVERSATION_KEY,
      JSON.stringify({
        ...stored,
        messages: stored.messages
          .slice(-MAX_STORED_MESSAGES)
          .map((message) => ({ ...message, pending: false })),
      }),
    );
  } catch {
    // storage full or unavailable: the conversation is simply not kept
  }
}

export function loadConversation(): Stored {
  const empty: Stored = {
    conversationId: null,
    engine: null,
    model: null,
    messages: [],
  };
  try {
    const stored = JSON.parse(localStorage.getItem(CONVERSATION_KEY) ?? "null");
    if (!stored || !Array.isArray(stored.messages)) return empty;
    return { ...empty, ...stored };
  } catch {
    return empty;
  }
}

/** What the instructor typed before, most recent last, for the Up arrow. */
export function loadHistory(): string[] {
  try {
    const stored = JSON.parse(localStorage.getItem(HISTORY_KEY) ?? "[]");
    return Array.isArray(stored)
      ? stored.filter((x) => typeof x === "string")
      : [];
  } catch {
    return [];
  }
}

export function pushHistory(history: string[], entry: string): string[] {
  const next = [...history.filter((x) => x !== entry), entry].slice(-50);
  try {
    localStorage.setItem(HISTORY_KEY, JSON.stringify(next));
  } catch {
    // not kept
  }
  return next;
}
