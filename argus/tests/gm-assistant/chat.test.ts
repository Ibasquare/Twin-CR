/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  actionTitle,
  applyEvent,
  canCancel,
  cancelRunEvent,
  decideAction,
  describeRun,
  eventTime,
  fetchEngines,
  fetchLogs,
  loadConversation,
  loadHistory,
  messageText,
  parseBlocks,
  parseEvents,
  parseInline,
  pushHistory,
  runProgress,
  saveConversation,
  sendCommand,
  sendMessage,
  setAssistantToken,
  sortEvents,
  stepLabel,
  type Message,
  type RunEvent,
} from "@/features/gm-assistant/chat";

const empty: Message = {
  id: "a",
  role: "assistant",
  parts: [],
  pending: true,
};

describe("parseEvents", () => {
  it("returns complete events and keeps the unfinished one", () => {
    const { events, rest } = parseEvents(
      '{"type":"text","text":"Hel"}\n{"type":"text","text":"lo"}\n{"type":"te',
    );
    expect(events).toEqual([
      { type: "text", text: "Hel" },
      { type: "text", text: "lo" },
    ]);
    expect(rest).toBe('{"type":"te');
  });

  it("ignores an event that is not JSON", () => {
    expect(parseEvents("nope\n\n").events).toEqual([]);
  });
});

describe("applyEvent", () => {
  it("keeps texts and steps in the order they happened", () => {
    let message = empty;
    message = applyEvent(message, { type: "text_start" });
    message = applyEvent(message, { type: "text", text: "Opening " });
    message = applyEvent(message, { type: "text", text: "PL1." });
    message = applyEvent(message, {
      type: "tool",
      id: "t1",
      name: "gm_live_command",
      summary: 'after 1 seconds, open line "PL1";',
    });
    expect(message.parts[1]).toMatchObject({ kind: "step", status: "running" });
    message = applyEvent(message, {
      type: "tool_result",
      id: "t1",
      name: "gm_live_command",
      ok: true,
      text: "Accepted",
    });
    message = applyEvent(message, { type: "text_start" });
    message = applyEvent(message, { type: "text", text: "Line PL1 is open." });
    expect(message.parts).toEqual([
      { kind: "text", text: "Opening PL1." },
      {
        kind: "step",
        id: "t1",
        name: "gm_live_command",
        summary: 'after 1 seconds, open line "PL1";',
        status: "ok",
        result: "Accepted",
      },
      { kind: "text", text: "Line PL1 is open." },
    ]);
    message = applyEvent(message, {
      type: "done",
      conversation_id: "c",
      duration_s: 1,
    });
    expect(message.pending).toBe(false);
  });

  it("starts a text even without a start event, and ignores a keep-alive", () => {
    let message = applyEvent(empty, { type: "text", text: "Hello" });
    message = applyEvent(message, { type: "ping" });
    expect(message.parts).toEqual([{ kind: "text", text: "Hello" }]);
  });

  it("marks a refused step and keeps the error", () => {
    let message = applyEvent(empty, {
      type: "tool",
      id: "t1",
      name: "gm_live_command",
      summary: "",
    });
    message = applyEvent(message, {
      type: "tool_result",
      id: "t1",
      name: "gm_live_command",
      ok: false,
      text: "Error: rejected",
    });
    expect(message.parts[0]).toMatchObject({ status: "error" });
    message = applyEvent(message, { type: "error", message: "stopped" });
    expect(message.error).toBe("stopped");
  });
});

describe("labels", () => {
  it("names the steps and the run for the instructor", () => {
    expect(stepLabel("gm_live_command")).toBe("Acting on the run");
    expect(stepLabel("other")).toBe("other");
    expect(describeRun(null)).toBe("Service not reachable");
    expect(
      describeRun({
        state: "running",
        simulation_time_s: 84.2,
        horizon_s: 180,
      }),
    ).toBe("Run in progress: 84 s of 180 s");
    expect(describeRun({ state: "none" })).toBe("No run in progress");
    expect(describeRun({ state: "unauthorized" })).toBe(
      "Access token missing or wrong",
    );
  });
});

describe("answer layout", () => {
  it("splits a line into plain, bold and code pieces", () => {
    expect(parseInline("Line **PL1** is `open` now")).toEqual([
      { text: "Line " },
      { text: "PL1", bold: true },
      { text: " is " },
      { text: "open", code: true },
      { text: " now" },
    ]);
    expect(parseInline("<img src=x onerror=alert(1)>")).toEqual([
      { text: "<img src=x onerror=alert(1)>" },
    ]);
  });

  it("lays an answer out as blocks", () => {
    const blocks = parseBlocks(
      [
        "## Result",
        "The line opened",
        "at 27 s.",
        "",
        "- PL3: 99 MW",
        "- PL2: 40 MW",
        "1. first",
        "",
        "| line | MW |",
        "|------|----|",
        "| PL3 | 99 |",
        "```",
        'at 30 seconds, open line "PL1";',
        "```",
      ].join("\n"),
    );
    expect(blocks.map((block) => block.type)).toEqual([
      "heading",
      "paragraph",
      "list",
      "list",
      "table",
      "code",
    ]);
    expect(blocks[1]).toEqual({
      type: "paragraph",
      inline: [{ text: "The line opened at 27 s." }],
    });
    expect(blocks[2]).toMatchObject({ ordered: false, items: { length: 2 } });
    expect(blocks[3]).toMatchObject({ ordered: true });
    expect(blocks[4]).toMatchObject({ rows: { length: 2 } });
    expect(blocks[5]).toEqual({
      type: "code",
      text: 'at 30 seconds, open line "PL1";',
    });
  });

  it("gives the plain text of a message for copying", () => {
    expect(
      messageText({
        ...empty,
        parts: [
          { kind: "text", text: " One. " },
          { kind: "step", id: "1", name: "x", summary: "", status: "ok" },
          { kind: "text", text: "Two." },
        ],
      }),
    ).toBe("One.\n\nTwo.");
  });
});

describe("run", () => {
  const events: RunEvent[] = [
    { id: 0, describe: "b", status: "ready", execution_time: 60 },
    {
      id: 1,
      describe: "a",
      status: "ongoing",
      interval_start: 20,
      interval_end: 40,
    },
    { id: 2, describe: "c", status: "completed", execution_time: 5 },
  ];

  it("orders the events and says which can be cancelled", () => {
    expect(sortEvents(events).map((event) => event.id)).toEqual([2, 1, 0]);
    expect(events.map(canCancel)).toEqual([true, true, false]);
    expect(eventTime(events[0])).toBe("60 s");
    expect(eventTime(events[1])).toBe("20 s to 40 s");
    expect(sortEvents(undefined)).toEqual([]);
  });

  it("measures the progress of the run", () => {
    expect(runProgress(null)).toBe(0);
    expect(
      runProgress({ state: "running", simulation_time_s: 45, horizon_s: 180 }),
    ).toBe(0.25);
    expect(runProgress({ state: "finished", horizon_s: 180 })).toBe(1);
    expect(
      runProgress({ state: "running", simulation_time_s: 500, horizon_s: 180 }),
    ).toBe(1);
  });

  it("names the new steps and the waiting actions", () => {
    expect(stepLabel("gm_logs")).toBe("Reading the logs");
    expect(stepLabel("run_query")).toBe("Querying the database");
    const action = { id: "a", summary: "", created: 0 };
    expect(actionTitle({ ...action, tool: "gm_live_command" })).toBe(
      "The assistant wants to act on the run",
    );
    expect(actionTitle({ ...action, tool: "gm_start_scenario" })).toBe(
      "The assistant wants to start a run",
    );
    expect(actionTitle({ ...action, tool: "other" })).toContain("other");
  });
});

describe("service requests", () => {
  const reply = (body: unknown, ok = true) =>
    ({ ok, status: ok ? 200 : 400, json: async () => body }) as Response;

  beforeEach(() => {
    localStorage.clear();
    setAssistantToken("secret");
  });
  afterEach(() => vi.unstubAllGlobals());

  it("sends the engine only when a conversation starts", async () => {
    const bodies: Record<string, unknown>[] = [];
    vi.stubGlobal(
      "fetch",
      vi.fn(async (_url: string, init: RequestInit) => {
        bodies.push(JSON.parse(String(init.body)));
        const chunks = [
          new TextEncoder().encode(
            '{"type":"done","conversation_id":"c","duration_s":1}\n',
          ),
        ];
        return {
          ok: true,
          body: {
            getReader: () => ({
              read: async () =>
                chunks.length > 0
                  ? { done: false, value: chunks.shift() }
                  : { done: true, value: undefined },
            }),
          },
        } as unknown as Response;
      }),
    );
    const seen: string[] = [];
    const choice = { engine: "ollama", model: "small" };
    await sendMessage("hi", null, (e) => seen.push(e.type), undefined, choice);
    await sendMessage(
      "again",
      "c",
      (e) => seen.push(e.type),
      undefined,
      choice,
    );
    expect(bodies[0]).toEqual({
      message: "hi",
      conversation_id: null,
      engine: "ollama",
      model: "small",
    });
    expect(bodies[1]).toEqual({ message: "again", conversation_id: "c" });
    expect(seen).toEqual(["done", "done"]);
  });

  it("sends a direct command and reports the outcome", async () => {
    const calls: [string, RequestInit][] = [];
    vi.stubGlobal(
      "fetch",
      vi.fn(async (url: string, init: RequestInit) => {
        calls.push([url, init]);
        return reply({ ok: false, detail: "unknown element PL9" });
      }),
    );
    expect(await sendCommand('after 1 seconds, open line "PL9";')).toEqual({
      ok: false,
      detail: "unknown element PL9",
    });
    expect(calls[0][0]).toBe("http://localhost:8095/run/command");
    expect((calls[0][1].headers as Record<string, string>).Authorization).toBe(
      "Bearer secret",
    );
    await cancelRunEvent(3);
    expect(calls[1][0]).toBe("http://localhost:8095/run/events/3/cancel");
    await decideAction("0123456789abcdef", true);
    expect(calls[2][0]).toBe("http://localhost:8095/actions/0123456789abcdef");
    expect(JSON.parse(String(calls[2][1].body))).toEqual({ allow: true });
  });

  it("says so when the service does not answer", async () => {
    vi.stubGlobal(
      "fetch",
      vi.fn(async () => {
        throw new Error("down");
      }),
    );
    expect((await sendCommand("x")).ok).toBe(false);
    expect(await fetchEngines()).toBeNull();
    expect(await fetchLogs("orchestrator", "")).toBe(
      "The logs could not be read.",
    );
  });

  it("filters the logs", async () => {
    let asked = "";
    vi.stubGlobal(
      "fetch",
      vi.fn(async (url: string) => {
        asked = url;
        return reply({ text: "ERROR x" });
      }),
    );
    expect(await fetchLogs("nats", " error ")).toBe("ERROR x");
    expect(asked).toBe(
      "http://localhost:8095/logs?component=nats&tail=200&grep=error",
    );
  });
});

describe("kept between sessions", () => {
  beforeEach(() => localStorage.clear());

  it("keeps the conversation, without anything still pending", () => {
    saveConversation({
      conversationId: "c",
      engine: "codex",
      model: null,
      messages: [{ ...empty, pending: true }],
    });
    const stored = loadConversation();
    expect(stored.conversationId).toBe("c");
    expect(stored.engine).toBe("codex");
    expect(stored.messages[0].pending).toBe(false);
  });

  it("starts empty when nothing or something unreadable is stored", () => {
    expect(loadConversation().messages).toEqual([]);
    localStorage.setItem("gm_assistant_conversation", "{not json");
    expect(loadConversation()).toMatchObject({ conversationId: null });
  });

  it("remembers what was typed, most recent last, without repeats", () => {
    let history = pushHistory([], "one");
    history = pushHistory(history, "two");
    history = pushHistory(history, "one");
    expect(history).toEqual(["two", "one"]);
    expect(loadHistory()).toEqual(["two", "one"]);
  });
});
