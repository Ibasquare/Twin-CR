/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it, vi } from "vitest";
import {
  applyMarks,
  diagramElements,
  legendStyles,
  MARK_STYLES,
  readDiagramMarks,
  stateRequests,
  type DiagramElements,
  type NetworkStateReply,
} from "@/features/ifl-diagram/model/diagramMarks";

/** A diagram as the back end draws it: one line per pair of nodes, named in one direction. */
function diagram(): SVGSVGElement {
  const holder = document.createElement("div");
  holder.innerHTML = `
    <svg xmlns="http://www.w3.org/2000/svg">
      <line x1="0" y1="0" x2="1" y2="1" stroke="orange" data-from="ARP_1" data-to="SCADA"/>
      <line x1="0" y1="0" x2="1" y2="1" stroke="orange" data-from="ARP_2" data-to="SCADA"/>
      <line x1="0" y1="0" x2="1" y2="1" stroke="#999" data-from="substation_1" data-to="ARP_1" style="display: none"/>
      <circle cx="0" cy="0" r="10" fill="orange" data-node="SCADA"/>
      <circle cx="0" cy="0" r="10" fill="orange" data-node="ARP_1"/>
      <rect cx="0" cy="0" x="0" y="0" width="5" height="5" fill="red" data-node="ARP_2"/>
      <circle cx="0" cy="0" r="5" fill="steelblue" data-node="substation_1" style="display: none"/>
      <text x="0" y="0">SCADA</text>
    </svg>`;
  return holder.querySelector("svg")!;
}

const TIME = 100;
const QUIET = { available: true };
const OUT = { available: false, drop_function: { pattern: "failure", from: 90, to: 120 } };
const STALLED = { available: true, delay_function: { servers: 1, patterns: [{ pattern: "stall", from: 95, to: 110 }] } };

describe("elements of the diagram", () => {
  it("are the nodes and lines on screen, each line in both directions", () => {
    expect(diagramElements(diagram())).toEqual({
      nodes: ["SCADA", "ARP_1", "ARP_2"],
      links: [
        { from: "ARP_1", to: "SCADA" }, { from: "SCADA", to: "ARP_1" },
        { from: "ARP_2", to: "SCADA" }, { from: "SCADA", to: "ARP_2" },
      ],
    });
  });

  it("come with the nodes that have several links first, and the links between them: the first to be read", () => {
    // As the viewer leaves the diagram: those nodes drawn last, over the others, and marked as such
    const holder = document.createElement("div");
    holder.innerHTML = `
      <svg xmlns="http://www.w3.org/2000/svg">
        <line data-from="s1" data-to="ARP_1" class="ifl-leaf-link"/>
        <line data-from="s2" data-to="ARP_1" class="ifl-leaf-link"/>
        <line data-from="ARP_1" data-to="SCADA"/>
        <circle data-node="s1"/>
        <circle data-node="s2"/>
        <circle data-node="SCADA" class="ifl-hub"/>
        <circle data-node="ARP_1" class="ifl-hub"/>
      </svg>`;
    const elements = diagramElements(holder.querySelector("svg")!, { bothDirections: false });
    expect(elements.nodes).toEqual(["SCADA", "ARP_1", "s1", "s2"]);
    expect(elements.links).toEqual([
      { from: "ARP_1", to: "SCADA" }, { from: "s1", to: "ARP_1" }, { from: "s2", to: "ARP_1" },
    ]);
  });

  it("are the drawn directions only when asked so", () => {
    expect(diagramElements(diagram(), { bothDirections: false }).links).toEqual([
      { from: "ARP_1", to: "SCADA" }, { from: "ARP_2", to: "SCADA" },
    ]);
  });
});

describe("requests for the state of the diagram", () => {
  const many = (n: number): DiagramElements => ({
    nodes: Array.from({ length: n }, (_, i) => `n${i}`),
    links: Array.from({ length: n }, (_, i) => ({ from: `n${i}`, to: "hub" })),
  });

  it("is one request while the elements fit the limit of a command", () => {
    const { requests, asked, total } = stateRequests(many(250), { perRequest: 500, maxRequests: 4 });
    expect(requests).toHaveLength(1);
    expect(requests[0].nodes).toHaveLength(250);
    expect(requests[0].links).toHaveLength(250);
    expect([asked, total]).toEqual([500, 500]);
  });

  it("splits a longer list, nodes first, no request above the limit", () => {
    const { requests, asked, total } = stateRequests(many(600), { perRequest: 500, maxRequests: 4 });
    expect(requests.map((r) => [r.nodes.length, r.links.length])).toEqual([[500, 0], [100, 400], [0, 200]]);
    expect([asked, total]).toEqual([1200, 1200]);
  });

  it("stops at the largest number of requests and says how many elements it covers", () => {
    const { requests, asked, total } = stateRequests(many(1500), { perRequest: 500, maxRequests: 4 });
    expect(requests).toHaveLength(4);
    expect([asked, total]).toEqual([2000, 3000]);
  });

  it("is no request for an empty diagram", () => {
    expect(stateRequests({ nodes: [], links: [] }, { perRequest: 500, maxRequests: 4 }).requests).toEqual([]);
  });
});

describe("reading the marks of the diagram", () => {
  const reply: NetworkStateReply = {
    time: TIME,
    nodes: [{ node: "SCADA", state: QUIET }, { node: "ARP_1", state: QUIET }, { node: "ARP_2", state: OUT }],
    links: [
      { link: { from: "ARP_1", to: "SCADA" }, state: QUIET },
      { link: { from: "SCADA", to: "ARP_1" }, state: STALLED },
      { link: { from: "ARP_2", to: "SCADA" }, state: QUIET },
      { link: { from: "SCADA", to: "ARP_2" }, state: QUIET },
    ],
  };

  it("posts the elements of the diagram and marks what is out of service or under a contingency", async () => {
    const post = vi.fn(async (_body: unknown) => reply);
    const svg = diagram();
    const result = await readDiagramMarks(svg, post, { bothDirections: true });
    expect(post).toHaveBeenCalledTimes(1);
    expect(post.mock.calls[0][0]).toEqual({
      nodes: ["SCADA", "ARP_1", "ARP_2"],
      links: [
        { from: "ARP_1", to: "SCADA" }, { from: "SCADA", to: "ARP_1" },
        { from: "ARP_2", to: "SCADA" }, { from: "SCADA", to: "ARP_2" },
      ],
    });
    expect(result).toEqual({ marked: 2, asked: 7, total: 7, bothDirections: true, withBackup: false });
    expect(svg.querySelector('[data-node="ARP_2"]')!.getAttribute("data-ifm-mark")).toBe("out");
    expect(svg.querySelector('[data-node="SCADA"]')!.hasAttribute("data-ifm-mark")).toBe(false);
    // The line takes the mark of the direction that has one
    expect(svg.querySelector('line[data-from="ARP_1"]')!.getAttribute("data-ifm-mark")).toBe("contingency");
    expect(svg.querySelector('line[data-from="ARP_2"]')!.hasAttribute("data-ifm-mark")).toBe(false);
  });

  it("asks for the drawn directions only once a request with both was refused", async () => {
    const oneWay: NetworkStateReply = { time: TIME, nodes: reply.nodes, links: [reply.links![0], reply.links![2]] };
    const post = vi.fn<(body: unknown) => Promise<NetworkStateReply>>()
      .mockRejectedValueOnce(new Error("links[1]: SCADA -> ARP_1 does not exist"))
      .mockResolvedValue(oneWay);
    const svg = diagram();
    const result = await readDiagramMarks(svg, post, { bothDirections: true });
    expect(post).toHaveBeenCalledTimes(2);
    expect(post.mock.calls[1][0]).toEqual({
      nodes: ["SCADA", "ARP_1", "ARP_2"],
      links: [{ from: "ARP_1", to: "SCADA" }, { from: "ARP_2", to: "SCADA" }],
    });
    expect(result).toEqual({ marked: 1, asked: 5, total: 5, bothDirections: false, withBackup: false });
  });

  it("fails with the reason when the drawn directions are refused too", async () => {
    const post = vi.fn(async () => { throw new Error("No response from the Orchestrator"); });
    await expect(readDiagramMarks(diagram(), post, { bothDirections: false })).rejects.toThrow("No response from the Orchestrator");
    expect(post).toHaveBeenCalledTimes(1);
  });

  it("asks nothing for an empty diagram", async () => {
    const post = vi.fn(async () => reply);
    const empty = document.createElementNS("http://www.w3.org/2000/svg", "svg");
    expect(await readDiagramMarks(empty, post, { bothDirections: true })).toEqual({ marked: 0, asked: 0, total: 0, bothDirections: true, withBackup: false });
    expect(post).not.toHaveBeenCalled();
  });
});

describe("marks on the diagram", () => {
  it("removes the mark of an element that has none any more, and of every element when there is no state", () => {
    const svg = diagram();
    applyMarks(svg, { nodes: new Map([["ARP_2", "out"]]), links: new Map([["ARP_1\u0000SCADA", "contingency"]]) });
    expect(svg.querySelectorAll("[data-ifm-mark]")).toHaveLength(2);
    const marked = applyMarks(svg, { nodes: new Map(), links: new Map([["SCADA\u0000ARP_2", "out"]]) });
    expect(marked).toBe(1);
    expect(svg.querySelector('[data-node="ARP_2"]')!.hasAttribute("data-ifm-mark")).toBe(false);
    expect(svg.querySelector('line[data-from="ARP_1"]')!.hasAttribute("data-ifm-mark")).toBe(false);
    expect(svg.querySelector('line[data-from="ARP_2"]')!.getAttribute("data-ifm-mark")).toBe("out");
    expect(applyMarks(svg, null)).toBe(0);
    expect(svg.querySelectorAll("[data-ifm-mark]")).toHaveLength(0);
  });

  it("gives a line the stronger mark of its two directions", () => {
    const svg = diagram();
    applyMarks(svg, { nodes: new Map(), links: new Map([["ARP_1\u0000SCADA", "contingency"], ["SCADA\u0000ARP_1", "out"]]) });
    expect(svg.querySelector('line[data-from="ARP_1"]')!.getAttribute("data-ifm-mark")).toBe("out");
  });

  it("marks an element hidden by the culling too, so that it shows when it comes back on screen", () => {
    const svg = diagram();
    applyMarks(svg, { nodes: new Map([["substation_1", "contingency"]]), links: new Map() });
    expect(svg.querySelector('[data-node="substation_1"]')!.getAttribute("data-ifm-mark")).toBe("contingency");
  });
});

describe("mark of an element whose backup path carries", () => {
  const REROUTED = {
    available: true,
    drop_function: { pattern: "router_failure", from: 90, to: 120 },
    backup: { carrying: true, available: true, switchover: 5, carries_from: 95, carries_until: 120 },
  };

  it("is read from the state of the network", async () => {
    const reply: NetworkStateReply = {
      time: TIME,
      nodes: [{ node: "ARP_1", state: QUIET }],
      links: [{ link: { from: "ARP_1", to: "SCADA" }, state: REROUTED }, { link: { from: "SCADA", to: "ARP_1" }, state: QUIET }],
    };
    const svg = diagram();
    await readDiagramMarks(svg, async () => reply, { bothDirections: true });
    expect(svg.querySelector('line[data-from="ARP_1"]')!.getAttribute("data-ifm-mark")).toBe("rerouted");
  });

  it("gives way to 'out' and wins over 'contingency' on a line drawn for both directions", () => {
    const svg = diagram();
    applyMarks(svg, {
      nodes: new Map(),
      links: new Map([
        ["ARP_1\u0000SCADA", "rerouted"], ["SCADA\u0000ARP_1", "contingency"],
        ["ARP_2\u0000SCADA", "rerouted"], ["SCADA\u0000ARP_2", "out"],
      ]),
    });
    expect(svg.querySelector('line[data-from="ARP_1"]')!.getAttribute("data-ifm-mark")).toBe("rerouted");
    expect(svg.querySelector('line[data-from="ARP_2"]')!.getAttribute("data-ifm-mark")).toBe("out");
  });

  it("is drawn unlike the other marks, and named in the legend", () => {
    const dashes = Object.values(MARK_STYLES).map((style) => style.dash);
    expect(Object.keys(MARK_STYLES).sort()).toEqual(["contingency", "out", "rerouted"]);
    expect(new Set(dashes).size).toBe(3);
    expect(MARK_STYLES.rerouted.legend).toBe("carried by the backup path");
    // Round dots far apart (at 3 px, dots 4 px long and gaps of 6 px): unlike the plain line and the dashes of an
    // element out of service (6 px long, gaps of 4 px)
    expect(MARK_STYLES.rerouted.dash).toBe("1 8");
    expect(MARK_STYLES.rerouted.dots).toBe(true);
  });

  it("is in the legend only when an element read has a backup path", async () => {
    const quiet: NetworkStateReply = {
      time: TIME,
      nodes: [{ node: "ARP_1", state: OUT }],
      links: [{ link: { from: "ARP_1", to: "SCADA" }, state: QUIET }],
    };
    const withoutBackup = await readDiagramMarks(diagram(), async () => quiet, { bothDirections: false });
    expect(withoutBackup.withBackup).toBe(false);
    expect(legendStyles(withoutBackup).map((style) => style.legend)).toEqual(["contingency in force", "out of service"]);

    // A backup that does not carry is enough: the legend does not come and go with the outages
    const idle = { ...quiet, links: [{ link: { from: "ARP_1", to: "SCADA" }, state: { available: true, backup: { carrying: false, available: true } } }] };
    const withBackup = await readDiagramMarks(diagram(), async () => idle, { bothDirections: false });
    expect(withBackup.withBackup).toBe(true);
    expect(legendStyles(withBackup).map((style) => style.legend)).toEqual(["contingency in force", "carried by the backup path", "out of service"]);
  });
});
