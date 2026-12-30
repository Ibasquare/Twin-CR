/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { For } from "solid-js";
import { render } from "solid-js/web";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { ClipInspector } from "@/features/dsl-timeline/components/ClipInspector";
import { TimelineClip } from "@/features/dsl-timeline/components/TimelineClip";
import { WhenEventsDrawer } from "@/features/dsl-timeline/components/WhenEventsDrawer";
import { TimelineProvider, useTimeline } from "@/features/dsl-timeline/context/TimelineContext";
import type { DslEvent } from "@/features/dsl-timeline/types";
import type { DslClientService } from "@/services/dsl/service";

// What the DSL engine answers on /queue/list
const engine = vi.hoisted(() => ({ events: [] as unknown[] }));

vi.mock("@/config/runtime", async () => {
  const { Effect, Layer, ManagedRuntime, Stream } = await import("effect");
  const { DslClient } = await import("@/services/dsl/service");
  const { TimeClient } = await import("@/services/time/service");
  const dsl = {
    get: (endpoint: string) =>
      Effect.sync(() => (endpoint === "/queue/list" ? structuredClone(engine.events) : { status: "OK" })),
  } as unknown as DslClientService;
  return {
    systemRuntime: ManagedRuntime.make(
      Layer.merge(Layer.succeed(DslClient, dsl), Layer.succeed(TimeClient, { time: Stream.never } as never)),
    ),
  };
});

const refusedCommand =
  '{"command":"change_network_characteristics","delay_function":{"pattern":"latency","type":"pattern"},"links":[{"from":"ARP_1","to":"SCADA"}],"nodes":[],"t_start":6}';

const wholeRefused: DslEvent = {
  id: 7,
  kind: "json_command",
  status: "interrupted",
  tag: null,
  source: "JSON command",
  describe: refusedCommand,
  execution_time: 6,
  refusal: "the link from ARP_1 to SCADA refuses it: Pattern 'latency' needs an element with a \"queue\" delay function",
};

const staggered: DslEvent = {
  ...wholeRefused,
  id: 8,
  status: "completed",
  describe: '{"command":"change_network_characteristics","stagger":2,"t_start":3}',
  execution_time: 3,
  refusal: undefined,
  passed_over: ["The link from substation_4 to ARP_2 did not get the staggered change at 5 s: no queue"],
};

const statement: DslEvent = {
  id: 9,
  kind: "action",
  status: "completed",
  tag: null,
  source: "script.dsl",
  describe: "at 4 seconds, open switch \"S1\";",
  execution_time: 4,
};

const refusedTrigger: DslEvent = {
  id: 10,
  kind: "conditional",
  status: "interrupted",
  tag: null,
  source: "script.dsl",
  describe: 'when "FLOW_A" > 100, change network characteristics link from "ARP_1" to "SCADA", delay pattern stall(duration: 4);',
  refusal: "Pattern 'stall' needs an element with a \"queue\" delay function",
};

const staggeredTrigger: DslEvent = {
  ...refusedTrigger,
  id: 11,
  status: "completed",
  refusal: undefined,
  passed_over: [
    "The link from substation_4 to ARP_2 did not get the staggered change at 5 s: no queue",
    "The link from ARP_1 to SCADA did not get the staggered change at 7 s: no queue",
  ],
};

describe("what the model refused, in the timeline", () => {
  let root: HTMLDivElement;
  let dispose: () => void;
  let timeline: ReturnType<typeof useTimeline>;

  const Probe = () => {
    timeline = useTimeline();
    return null;
  };
  const byTestId = (id: string) => root.querySelector(`[data-testid="${id}"]`);

  const show = async (events: DslEvent[], id?: number) => {
    engine.events = events;
    dispose = render(
      () => (
        <TimelineProvider>
          <Probe />
          <For each={timeline.events()}>
            {(ev) => <TimelineClip ev={ev} layout={{ ...ev, t1: 0, t2: 20, track: 0 } as never} trackHeight={40} />}
          </For>
          <WhenEventsDrawer />
          <ClipInspector />
        </TimelineProvider>
      ),
      root,
    );
    await vi.waitFor(() => expect([...timeline.events(), ...timeline.whenEvents()]).toHaveLength(events.length));
    if (id !== undefined) timeline.setSelectedId(String(id));
  };

  beforeEach(() => {
    root = document.body.appendChild(document.createElement("div"));
  });
  afterEach(() => {
    dispose();
    root.remove();
  });

  it("is placed at its time and shows why it was not applied", async () => {
    await show([wholeRefused, statement], 7);
    expect(timeline.events()[0]).toMatchObject({ type: "at", trigger: 6 });
    expect(byTestId("clip-refusal")?.textContent).toBe(`Not applied:${wholeRefused.refusal}`);
    expect(byTestId("clip-passed-over")).toBeNull();
    expect(root.textContent).toContain(refusedCommand);
    expect(root.textContent).toContain("JSON Command");
    expect(root.textContent).not.toContain("DSL Command");
    // Nothing is left to edit
    expect(root.querySelector('button[title^="Edit"]')).toBeNull();
  });

  it("shows the reason before the rest of the inspector", async () => {
    await show([wholeRefused], 7);
    const timing = [...root.querySelectorAll("span")].find((span) => span.textContent?.trim() === "Timing")!;
    expect(byTestId("clip-refusal")!.compareDocumentPosition(timing) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
  });

  it("has a clip that names it, not the start of its JSON", async () => {
    await show([wholeRefused, statement], 9);
    const clips = [...root.querySelectorAll(".timeline-clip")].map((clip) => clip.textContent);
    expect(clips[0]).toContain("JSON Command");
    expect(clips[0]).not.toContain("{");
    expect(clips[1]).toContain(statement.describe);
  });

  it("shows the elements that its stagger passed over", async () => {
    await show([staggered], 8);
    expect(byTestId("clip-passed-over")?.textContent).toBe(`Applied, except:${staggered.passed_over![0]}`);
    expect(byTestId("clip-refusal")).toBeNull();
  });

  it("shows an element passed over after the command was first listed", async () => {
    await show([staggered], 8);
    const second = "The link from ARP_1 to SCADA did not get the staggered change at 7 s: no queue";
    engine.events = [{ ...staggered, passed_over: [...staggered.passed_over!, second] }];
    await vi.waitFor(() => expect(byTestId("clip-passed-over")?.textContent).toContain(second), { timeout: 5000 });
  });

  it("leaves a DSL statement as it was", async () => {
    await show([wholeRefused, statement], 9);
    expect(root.textContent).toContain("DSL Command");
    expect(byTestId("clip-refusal")).toBeNull();
  });

  // The statements that wait for a condition or a tag have no clip: they are the rows of the drawer
  it("does not hide why a trigger was not applied", async () => {
    await show([refusedTrigger, statement]);
    expect(byTestId("when-refusal")?.textContent).toBe(`Not applied:${refusedTrigger.refusal}`);
    expect(byTestId("when-passed-over")).toBeNull();
  });

  it("lists the elements that the stagger of a trigger passed over", async () => {
    await show([staggeredTrigger]);
    expect(byTestId("when-passed-over")?.textContent).toBe(`Applied, except:${staggeredTrigger.passed_over!.join("")}`);
    expect(byTestId("when-refusal")).toBeNull();
  });
});
