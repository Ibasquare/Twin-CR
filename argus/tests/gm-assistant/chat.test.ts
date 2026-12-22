/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  applyEvent,
  describeRun,
  parseEvents,
  stepLabel,
  type Message,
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
