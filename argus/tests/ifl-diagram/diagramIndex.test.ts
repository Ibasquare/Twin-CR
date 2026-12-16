/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import {
  applySizes,
  cull,
  detailOf,
  DETAIL,
  indexDiagram,
  LABELS,
  pick,
  placeLabels,
  viewOf,
  type DiagramIndex,
} from "@/features/ifl-diagram/model/diagramIndex";

interface Spec {
  nodes: Array<{ id: string; x: number; y: number; rect?: boolean }>;
  links: Array<[string, string]>;
}

/** A diagram as the back end draws it: lines, then for each node its shape and its label. */
function diagram(spec: Spec): SVGSVGElement {
  const at = new Map(spec.nodes.map((n) => [n.id, n]));
  const lines = spec.links
    .map(([a, b]) => `<line x1="${at.get(a)!.x}" y1="${at.get(a)!.y}" x2="${at.get(b)!.x}" y2="${at.get(b)!.y}" stroke="#999" data-from="${a}" data-to="${b}"/>`)
    .join("");
  const nodes = spec.nodes
    .map((n) => {
      const shape = n.rect
        ? `<rect cx="${n.x}" cy="${n.y}" x="${n.x - 2.5}" y="${n.y - 2.5}" width="5" height="5" base_r="5.0" data-node="${n.id}"/>`
        : `<circle cx="${n.x}" cy="${n.y}" r="5.0" base_r="5.0" data-node="${n.id}"/>`;
      return `${shape}<text x="${n.x + 2}" y="${n.y}" font-size="10" class="ifl-text-nodes">${n.id}</text>`;
    })
    .join("");
  const holder = document.createElement("div");
  holder.innerHTML = `<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="800">${lines}${nodes}</svg>`;
  return holder.querySelector("svg")!;
}

/** A centre with two concentrators and their substations: 'leaves' substations for each concentrator. */
function star(leaves: number, spread = 40): Spec {
  const nodes: Spec["nodes"] = [{ id: "SCADA", x: 500, y: 500 }];
  const links: Spec["links"] = [];
  for (const [hub, hx] of [["ARP_1", 300], ["ARP_2", 700]] as const) {
    nodes.push({ id: hub, x: hx, y: 500 });
    links.push([hub, "SCADA"]);
    for (let i = 0; i < leaves; i++) {
      const id = `${hub}_sub_${String(i).padStart(3, "0")}`;
      const row = Math.floor(i / 10) * 2 + (hub === "ARP_1" ? 0 : 1);  // the two groups never share a place
      nodes.push({ id, x: hx - 100 + (i % 10) * spread / 2, y: 300 + row * spread / 4 });
      links.push([id, hub]);
    }
  }
  return { nodes, links };
}

const shownNodes = (index: DiagramIndex) => index.nodes.filter((n) => n.el.style.display !== "none").map((n) => n.id);
const shownLabels = (index: DiagramIndex) =>
  index.nodes.filter((n) => n.label && n.label.style.display !== "none").map((n) => n.id);

describe("index of a diagram", () => {
  it("knows each node by its place, its links and its label", () => {
    const index = indexDiagram(diagram(star(3)));
    expect(index.nodes).toHaveLength(9);
    const arp = index.nodes.find((n) => n.id === "ARP_1")!;
    expect([arp.x, arp.y, arp.degree, arp.hub]).toEqual([300, 500, 4, true]);
    expect(arp.label?.textContent).toBe("ARP_1");
    const leaf = index.nodes.find((n) => n.id === "ARP_1_sub_000")!;
    expect([leaf.degree, leaf.hub]).toEqual([1, false]);
    expect(index.extent).toEqual({ x: [200, 700], y: [300, 500] });
  });

  it("counts a neighbour once when the diagram has a line for each direction", () => {
    const spec = star(2);
    spec.links.push(...spec.links.map(([a, b]) => [b, a] as [string, string]));
    const index = indexDiagram(diagram(spec));
    expect(index.nodes.find((n) => n.id === "ARP_1")!.degree).toBe(3);
    expect(index.nodes.find((n) => n.id === "ARP_1_sub_000")!.hub).toBe(false);
  });

  it("orders the nodes by the number of their links, then by name: the order in which labels are given room", () => {
    const index = indexDiagram(diagram(star(3)));
    expect(index.nodes.slice(0, 4).map((n) => n.id)).toEqual(["ARP_1", "ARP_2", "SCADA", "ARP_1_sub_000"]);
  });

  it("marks the nodes with several links, and the links that end at a node with one", () => {
    const svg = diagram(star(2));
    indexDiagram(svg);
    expect(svg.querySelector('[data-node="ARP_1"]')!.classList.contains("ifl-hub")).toBe(true);
    expect(svg.querySelector('[data-node="ARP_1_sub_000"]')!.classList.contains("ifl-hub")).toBe(false);
    expect(svg.querySelector('line[data-from="ARP_1_sub_000"]')!.classList.contains("ifl-leaf-link")).toBe(true);
    expect(svg.querySelector('line[data-from="ARP_1"]')!.classList.contains("ifl-leaf-link")).toBe(false);
  });

  it("draws the nodes with several links last, over the others", () => {
    const svg = diagram(star(2));
    indexDiagram(svg);
    const shapes = [...svg.querySelectorAll("[data-node]")].map((el) => (el as SVGElement).dataset.node);
    expect(shapes.slice(-3).sort()).toEqual(["ARP_1", "ARP_2", "SCADA"]);
  });
});

describe("what is on screen", () => {
  it("is the part of the diagram under the window, with a margin", () => {
    // zoom 2, diagram point (100, 50) at the top-left corner of a 800 x 600 window
    expect(viewOf({ k: 2, x: -200, y: -100 }, 800, 600, 0)).toEqual({ left: 100, right: 500, top: 50, bottom: 350 });
    expect(viewOf({ k: 2, x: -200, y: -100 }, 800, 600, 100).left).toBe(50);
  });

  it("hides the nodes and labels outside, and the links with no end inside", () => {
    const svg = diagram(star(3));
    const index = indexDiagram(svg);
    // Around ARP_1 and the centre only
    const seen = cull(index, { left: 250, right: 550, top: 450, bottom: 550 }, "");
    expect(shownNodes(index).sort()).toEqual(["ARP_1", "SCADA"]);
    expect(seen).toEqual({ nodes: 2, hubs: 2 });
    expect((svg.querySelector('line[data-from="ARP_2"]') as SVGElement).style.display).toBe("");  // one end inside
    expect((svg.querySelector('line[data-from="ARP_2_sub_000"]') as SVGElement).style.display).toBe("none");
  });

  it("shows again what comes back in view", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, { left: 250, right: 550, top: 450, bottom: 550 }, "");
    cull(index, { left: 0, right: 1000, top: 0, bottom: 1000 }, "");
    expect(shownNodes(index)).toHaveLength(9);
  });

  it("keeps only the nodes that a search names, with the links that touch them", () => {
    const svg = diagram(star(3));
    const index = indexDiagram(svg);
    const seen = cull(index, { left: 0, right: 1000, top: 0, bottom: 1000 }, " arp_2_SUB ");
    expect(shownNodes(index).sort()).toEqual(["ARP_2_sub_000", "ARP_2_sub_001", "ARP_2_sub_002"]);
    expect(seen.nodes).toBe(3);
    expect((svg.querySelector('line[data-from="ARP_2_sub_000"]') as SVGElement).style.display).toBe("");
    expect((svg.querySelector('line[data-from="ARP_1_sub_000"]') as SVGElement).style.display).toBe("none");
  });

  it("has four sides: a node beyond any of them is hidden", () => {
    const index = indexDiagram(diagram({ nodes: [{ id: "A", x: 500, y: 500 }, { id: "B", x: 9000, y: 9000 }], links: [["A", "B"]] }));
    const a = index.nodes.find((n) => n.id === "A")!;
    const around = { left: 400, right: 600, top: 400, bottom: 600 };
    for (const [side, value] of [["left", 501], ["right", 499], ["top", 501], ["bottom", 499]] as const) {
      cull(index, { ...around, [side]: value }, "");
      expect(a.el.style.display, side).toBe("none");
      cull(index, around, "");
      expect(a.el.style.display, side).toBe("");
    }
  });

  it("writes to an element only when its visibility changes", () => {
    const svg = diagram(star(3));
    const index = indexDiagram(svg);
    const view = { left: 250, right: 550, top: 450, bottom: 550 };
    cull(index, view, "");
    // From here on, every write to the style of an element of the diagram is counted
    let writes = 0;
    const counted = (el: SVGElement) => {
      const style = new Proxy(el.style, {
        set(target, property, value) {
          writes++;
          return Reflect.set(target, property, value);
        },
      });
      Object.defineProperty(el, "style", { get: () => style });
    };
    index.nodes.forEach((n) => { counted(n.el); if (n.label) counted(n.label); });
    index.links.forEach((l) => counted(l.el));

    cull(index, view, "");
    cull(index, { ...view, right: 560 }, "");
    expect(writes).toBe(0);
    // ARP_2, at 700, comes into view: its shape, and the links of its three substations
    cull(index, { ...view, right: 710 }, "");
    expect(writes).toBe(1 + 3);
  });
});

describe("level of detail", () => {
  it("follows the number of nodes on screen", () => {
    expect(detailOf(DETAIL.farAbove + 1)).toBe("far");
    expect(detailOf(DETAIL.farAbove)).toBe("mid");
    expect(detailOf(DETAIL.midAbove + 1)).toBe("mid");
    expect(detailOf(DETAIL.midAbove)).toBe("near");
    expect(detailOf(0)).toBe("near");
  });
});

describe("labels", () => {
  const everything = { left: 0, right: 1000, top: 0, bottom: 1000 };

  function overlaps(index: DiagramIndex, k: number): number {
    const boxes = index.nodes
      .filter((n) => n.label && n.label.style.display !== "none")
      .map((n) => ({ x: n.x * k, y: n.y * k - LABELS.height / 2, w: LABELS.offset + n.id.length * LABELS.charWidth, h: LABELS.height }));
    let count = 0;
    for (let i = 0; i < boxes.length; i++)
      for (let j = i + 1; j < boxes.length; j++) {
        const a = boxes[i], b = boxes[j];
        if (a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h) count++;
      }
    return count;
  }

  it("are all shown when there is room", () => {
    const index = indexDiagram(diagram(star(3, 400)));
    cull(index, everything, "");
    expect(placeLabels(index, 4, "near")).toBe(9);
    expect(overlaps(index, 4)).toBe(0);
  });

  it("never overlap: a label that would cover one already placed is left out", () => {
    const index = indexDiagram(diagram(star(40, 10)));  // substations 5 units apart
    cull(index, everything, "");
    const placed = placeLabels(index, 1, "near");
    expect(placed).toBeGreaterThan(3);
    expect(placed).toBeLessThan(83);
    expect(overlaps(index, 1)).toBe(0);
  });

  it("go to the nodes with the most links first", () => {
    const index = indexDiagram(diagram(star(40, 10)));
    cull(index, everything, "");
    placeLabels(index, 1, "near");
    expect(shownLabels(index)).toEqual(expect.arrayContaining(["ARP_1", "ARP_2", "SCADA"]));
  });

  it("are those of the nodes with several links only, seen from far", () => {
    const index = indexDiagram(diagram(star(3, 400)));
    cull(index, everything, "");
    expect(placeLabels(index, 4, "far")).toBe(3);
    expect(shownLabels(index).sort()).toEqual(["ARP_1", "ARP_2", "SCADA"]);
  });

  it("are limited in number at the middle distance", () => {
    const spec = star(0);
    for (let i = 0; i < LABELS.midLeaves + 50; i++) {
      spec.nodes.push({ id: `s${i}`, x: 10 + (i % 20) * 400, y: 10 + Math.floor(i / 20) * 100 });
      spec.links.push([`s${i}`, "ARP_1"]);
    }
    const index = indexDiagram(diagram(spec));
    cull(index, { left: 0, right: 1e5, top: 0, bottom: 1e5 }, "");
    // Two nodes with several links (SCADA, ARP_1); ARP_2 and the others have one
    expect(placeLabels(index, 1, "mid")).toBe(2 + LABELS.midLeaves);
    expect(placeLabels(index, 1, "near")).toBe(2 + 1 + LABELS.midLeaves + 50);
  });

  it("are not given to a node that is not on screen", () => {
    const index = indexDiagram(diagram(star(3, 400)));
    cull(index, { left: 250, right: 550, top: 450, bottom: 550 }, "");
    placeLabels(index, 4, "near");
    expect(shownLabels(index).sort()).toEqual(["ARP_1", "SCADA"]);
  });

  it("of the nodes that a search names are shown whatever the distance", () => {
    const index = indexDiagram(diagram(star(3, 400)));
    cull(index, everything, "sub_001");
    expect(placeLabels(index, 4, "far")).toBe(2);
  });
});

describe("sizes on screen", () => {
  const everything = { left: 0, right: 1000, top: 0, bottom: 1000 };
  const attr = (index: DiagramIndex, id: string, name: string) => index.nodes.find((n) => n.id === id)!.el.getAttribute(name);
  const label = (index: DiagramIndex, id: string) => index.nodes.find((n) => n.id === id)!.label!;

  it("are constant in pixels: a radius divided by the zoom factor, by level of detail", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, everything, "");
    applySizes(index, 4, "near");
    expect([attr(index, "ARP_1", "r"), attr(index, "ARP_1_sub_000", "r")]).toEqual(["2.5", "1.25"]);
    applySizes(index, 4, "far");
    expect([attr(index, "ARP_1", "r"), attr(index, "ARP_1_sub_000", "r")]).toEqual(["1.5", "0.5"]);
    applySizes(index, 0.5, "far");
    expect([attr(index, "ARP_1", "r"), attr(index, "ARP_1_sub_000", "r")]).toEqual(["12", "4"]);
  });

  it("put a label of constant height beside its node", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, everything, "");
    placeLabels(index, 2, "near");
    applySizes(index, 2, "near");
    const hub = label(index, "ARP_1");   // node at (300, 500), 10 px of radius
    expect(["font-size", "x", "y"].map((k) => hub.getAttribute(k))).toEqual(["7", "307", "502.5"]);
    const leaf = label(index, "ARP_1_sub_000");  // node at (200, 300), 5 px of radius
    expect(["x", "y"].map((k) => leaf.getAttribute(k))).toEqual(["204.5", "302.5"]);
  });

  it("keep a square node square, on its centre", () => {
    const index = indexDiagram(diagram({ nodes: [{ id: "A", x: 100, y: 200, rect: true }, { id: "B", x: 300, y: 200 }], links: [["A", "B"]] }));
    cull(index, everything, "");
    applySizes(index, 2, "near");
    // 5 px of radius at zoom 2: a side of 2.5 units
    expect(["x", "y", "width", "height"].map((k) => attr(index, "A", k))).toEqual(["98.75", "198.75", "2.5", "2.5"]);
  });

  it("are not written to what is hidden, and are when it comes into view", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, { left: 250, right: 550, top: 450, bottom: 550 }, "");
    placeLabels(index, 2, "near");
    applySizes(index, 2, "near");
    expect(attr(index, "ARP_2", "r")).toBe("5.0");                    // as the back end drew it
    expect(label(index, "ARP_2").getAttribute("font-size")).toBe("10");
    cull(index, everything, "");
    placeLabels(index, 2, "near");
    applySizes(index, 2, "near");
    expect(attr(index, "ARP_2", "r")).toBe("5");
    expect(label(index, "ARP_2").getAttribute("font-size")).toBe("7");
  });

  it("are written once: a second pass at the same zoom writes nothing", () => {
    const svg = diagram(star(3, 400));  // room for the nine labels
    const index = indexDiagram(svg);
    cull(index, everything, "");
    placeLabels(index, 2, "near");
    applySizes(index, 2, "near");
    let writes = 0;
    const observer = new MutationObserver((records) => { writes += records.length; });
    observer.observe(svg, { attributes: true, subtree: true });
    applySizes(index, 2, "near");
    return Promise.resolve().then(() => {
      expect(writes).toBe(0);
      applySizes(index, 3, "near");
      return Promise.resolve();
    }).then(() => {
      observer.disconnect();
      expect(writes).toBe(9 + 9 * 3);  // a radius for each node; a size and a place for each label
    });
  });
});

describe("element under the pointer", () => {
  const everything = { left: 0, right: 1000, top: 0, bottom: 1000 };

  it("is the node whose disc holds the point, at the size it has on screen", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, everything, "");
    // near: a node with one link is 5 px wide in radius; at zoom 2 that is 2.5 units
    expect(pick(index, 202, 300, 2, "near")).toEqual({ elementType: "node", nodeId: "ARP_1_sub_000" });
    expect(pick(index, 203, 300, 2, "near")).not.toEqual({ elementType: "node", nodeId: "ARP_1_sub_000" });
    // far: drawn smaller, but the hand keeps five pixels
    expect(pick(index, 202.4, 300, 2, "far")).toEqual({ elementType: "node", nodeId: "ARP_1_sub_000" });
  });

  it("is otherwise the link within five pixels", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, everything, "");
    expect(pick(index, 400, 502, 1, "near")).toEqual({ elementType: "edge", from: "ARP_1", to: "SCADA" });
    expect(pick(index, 400, 506, 1, "near")).toBeNull();
  });

  it("is never an element that is hidden", () => {
    const index = indexDiagram(diagram(star(3)));
    cull(index, { left: 250, right: 550, top: 450, bottom: 550 }, "");
    // A hidden node, whose link to ARP_1 is shown: the link is what is there
    expect(pick(index, 200, 300, 2, "near")).toEqual({ elementType: "edge", from: "ARP_1_sub_000", to: "ARP_1" });
    // The middle of a link between two hidden nodes
    const hidden = index.links.find((l) => l.from.id === "ARP_2_sub_000")!;
    expect(hidden.shown).toBe(false);
    expect(pick(index, (hidden.from.x + hidden.to.x) / 2, (hidden.from.y + hidden.to.y) / 2, 2, "near")).toBeNull();
  });
});
