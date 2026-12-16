/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * What the viewer keeps of a diagram once it is drawn, so that a pan or a zoom reads no attribute of the diagram
 * and writes to an element only when something changes for it. On a network of thousands of nodes that is the
 * difference between following the pointer and not.
 *
 * The diagram comes from the back end as lines (`data-from`, `data-to`) and, for each node, a shape (`data-node`)
 * followed by its label. Nodes and labels keep a constant size on screen: `applySizes` writes it to the elements
 * shown, when the zoom factor or the level of detail changes. The width of the lines belongs to the style sheet of
 * the viewer, which needs no zoom factor for it.
 */

export interface DiagramNode {
  id: string;
  /** Lower-case name, for the search. */
  key: string;
  x: number;
  y: number;
  /** Number of distinct neighbours. */
  degree: number;
  /** A node with several links: it structures the network, and is drawn and named first. */
  hub: boolean;
  el: SVGElement;
  label: SVGElement | null;
  shown: boolean;
  labelShown: boolean;
  /** The sizes of `DiagramIndex.sizes` at which the shape and the label were last written. */
  sized: number;
  labelSized: number;
}

export interface DiagramLink {
  from: DiagramNode;
  to: DiagramNode;
  el: SVGElement;
  shown: boolean;
}

export interface DiagramIndex {
  /** By number of links, then by name: the order in which labels are given room. */
  nodes: DiagramNode[];
  links: DiagramLink[];
  extent: { x: [number, number]; y: [number, number] } | null;
  /** Set by `cull`: a search is in force. */
  searching: boolean;
  /** Counts the changes of zoom factor or level of detail seen by `applySizes`. */
  sizes: number;
  sizesKey: string;
}

export interface View {
  left: number;
  right: number;
  top: number;
  bottom: number;
}

export type Detail = "far" | "mid" | "near";

/** Number of nodes on screen above which the diagram is drawn with less detail. */
export const DETAIL = { farAbove: 1200, midAbove: 250 };

/** Radius of a node on screen, in pixels, by level of detail. */
export const NODE_RADIUS: Record<Detail, { hub: number; leaf: number }> = {
  far: { hub: 6, leaf: 2 },
  mid: { hub: 8, leaf: 3.5 },
  near: { hub: 10, leaf: 5 },
};

export const LABELS = {
  /** Size of the text on screen, in pixels, and its place from the edge and the centre of its node. */
  fontSize: 14,
  gap: 4,
  drop: 5,
  /**
   * Room a label takes on screen, in pixels: from the centre of its node to its text, per character, in height.
   * The width of a character is that of the names in capitals in the font of the viewer, rounded up.
   */
  offset: 14,
  charWidth: 9,
  height: 16,
  /** Labels of nodes with one link shown at the middle distance. */
  midLeaves: 150,
  /** Labels shown at most. */
  max: 600,
};

/** Distance within which a link is taken, and smallest radius within which a node is, in pixels. */
const PICK_PIXELS = 5;

function number(el: Element, name: string): number {
  return parseFloat(el.getAttribute(name) ?? "0");
}

function show(el: SVGElement, shown: boolean) {
  el.style.display = shown ? "" : "none";
}

/** Reads the diagram once. Marks its elements for the style sheet, and puts the nodes with several links on top. */
export function indexDiagram(svg: SVGSVGElement): DiagramIndex {
  const byId = new Map<string, DiagramNode>();
  svg.querySelectorAll<SVGElement>("circle[data-node], rect[data-node]").forEach((el) => {
    const id = el.dataset.node ?? "";
    if (!id || byId.has(id)) return;
    const next = el.nextElementSibling;
    const label = next && next.tagName.toLowerCase() === "text" ? (next as SVGElement) : null;
    const x = number(el, "cx");
    const y = number(el, "cy");
    byId.set(id, {
      id, key: id.toLowerCase(), x, y, degree: 0, hub: false, el, label,
      shown: true, labelShown: true, sized: -1, labelSized: -1,
    });
  });

  const neighbours = new Map<DiagramNode, Set<DiagramNode>>();
  const links: DiagramLink[] = [];
  svg.querySelectorAll<SVGElement>("line[data-from][data-to]").forEach((el) => {
    const from = byId.get(el.dataset.from ?? "");
    const to = byId.get(el.dataset.to ?? "");
    if (!from || !to) return;
    links.push({ from, to, el, shown: true });
    if (!neighbours.has(from)) neighbours.set(from, new Set());
    if (!neighbours.has(to)) neighbours.set(to, new Set());
    neighbours.get(from)!.add(to);
    neighbours.get(to)!.add(from);
  });

  const nodes = [...byId.values()];
  for (const node of nodes) {
    node.degree = neighbours.get(node)?.size ?? 0;
    node.hub = node.degree > 1;
    node.el.classList.toggle("ifl-hub", node.hub);
    node.label?.classList.toggle("ifl-hub-label", node.hub);
  }
  for (const link of links) link.el.classList.toggle("ifl-leaf-link", !link.from.hub || !link.to.hub);
  // Drawn last, a node with several links is not covered by the nodes around it
  for (const node of nodes) {
    if (!node.hub) continue;
    const parent = node.el.parentNode;
    if (!parent) continue;
    parent.appendChild(node.el);
    if (node.label) parent.appendChild(node.label);
  }

  nodes.sort((a, b) => b.degree - a.degree || (a.id < b.id ? -1 : a.id > b.id ? 1 : 0));
  let extent: DiagramIndex["extent"] = null;
  for (const node of nodes) {
    if (!extent) extent = { x: [node.x, node.x], y: [node.y, node.y] };
    extent.x = [Math.min(extent.x[0], node.x), Math.max(extent.x[1], node.x)];
    extent.y = [Math.min(extent.y[0], node.y), Math.max(extent.y[1], node.y)];
  }
  return { nodes, links, extent, searching: false, sizes: 0, sizesKey: "" };
}

/** The part of the diagram under a window of the given size, with a margin in pixels around it. */
export function viewOf(transform: { k: number; x: number; y: number }, width: number, height: number, marginPx: number): View {
  const margin = marginPx / transform.k;
  return {
    left: -transform.x / transform.k - margin,
    right: (width - transform.x) / transform.k + margin,
    top: -transform.y / transform.k - margin,
    bottom: (height - transform.y) / transform.k + margin,
  };
}

/**
 * Shows the nodes in the view (those a search names, when there is one) and the links with an end among them, and
 * hides the rest with their labels. The labels of the nodes shown are the business of `placeLabels`.
 */
export function cull(index: DiagramIndex, view: View, search: string): { nodes: number; hubs: number } {
  const query = search.toLowerCase().trim();
  index.searching = query.length > 0;
  let count = 0;
  let hubs = 0;
  for (const node of index.nodes) {
    const shown =
      node.x >= view.left && node.x <= view.right && node.y >= view.top && node.y <= view.bottom &&
      (!index.searching || node.key.includes(query));
    if (shown) {
      count++;
      if (node.hub) hubs++;
    }
    if (shown !== node.shown) {
      node.shown = shown;
      show(node.el, shown);
    }
    if (!shown && node.label && node.labelShown) {
      node.labelShown = false;
      show(node.label, false);
    }
  }
  for (const link of index.links) {
    const shown = link.from.shown || link.to.shown;
    if (shown !== link.shown) {
      link.shown = shown;
      show(link.el, shown);
    }
  }
  return { nodes: count, hubs };
}

export function detailOf(nodesInView: number): Detail {
  if (nodesInView > DETAIL.farAbove) return "far";
  return nodesInView > DETAIL.midAbove ? "mid" : "near";
}

/**
 * Gives a label to the nodes shown, in the order of the index, as long as it covers no label already given:
 * the nodes with the most links are named first. From far only the nodes with several links are named, at the
 * middle distance a limited number of the others too; a search names what it found at any distance.
 * Returns the number of labels shown.
 */
export function placeLabels(index: DiagramIndex, k: number, detail: Detail): number {
  const cellWidth = 128;
  const cells = new Map<number, Array<[number, number, number, number]>>();
  const key = (cx: number, cy: number) => cx * 73856093 + cy * 19349663;
  let placed = 0;
  let leaves = 0;
  for (const node of index.nodes) {
    if (!node.label) continue;
    let wanted = node.shown && placed < LABELS.max;
    if (wanted && !node.hub && !index.searching) {
      if (detail === "far") wanted = false;
      else if (detail === "mid" && leaves >= LABELS.midLeaves) wanted = false;
    }
    if (wanted) {
      const x0 = node.x * k;
      const x1 = x0 + LABELS.offset + node.id.length * LABELS.charWidth;
      const y0 = node.y * k - LABELS.height / 2;
      const y1 = y0 + LABELS.height;
      const cx0 = Math.floor(x0 / cellWidth), cx1 = Math.floor(x1 / cellWidth);
      const cy0 = Math.floor(y0 / LABELS.height), cy1 = Math.floor(y1 / LABELS.height);
      search: for (let cx = cx0; cx <= cx1; cx++) {
        for (let cy = cy0; cy <= cy1; cy++) {
          for (const [bx0, by0, bx1, by1] of cells.get(key(cx, cy)) ?? []) {
            if (x0 < bx1 && bx0 < x1 && y0 < by1 && by0 < y1) {
              wanted = false;
              break search;
            }
          }
        }
      }
      if (wanted) {
        for (let cx = cx0; cx <= cx1; cx++) {
          for (let cy = cy0; cy <= cy1; cy++) {
            const at = key(cx, cy);
            if (!cells.has(at)) cells.set(at, []);
            cells.get(at)!.push([x0, y0, x1, y1]);
          }
        }
        placed++;
        if (!node.hub) leaves++;
      }
    }
    if (wanted !== node.labelShown) {
      node.labelShown = wanted;
      show(node.label, wanted);
    }
  }
  return placed;
}

/**
 * Gives the nodes and the labels shown their size on screen at zoom factor `k`: a radius by level of detail, a
 * text of constant height beside its node. An element is written once per zoom factor and level of detail, so a
 * pan writes only to what comes into view.
 */
export function applySizes(index: DiagramIndex, k: number, detail: Detail): void {
  const key = `${k}:${detail}`;
  if (key !== index.sizesKey) {
    index.sizesKey = key;
    index.sizes++;
  }
  const stamp = index.sizes;
  const radius = NODE_RADIUS[detail];
  for (const node of index.nodes) {
    const pixels = node.hub ? radius.hub : radius.leaf;
    if (node.shown && node.sized !== stamp) {
      node.sized = stamp;
      const r = pixels / k;
      if (node.el.tagName.toLowerCase() === "rect") {
        // A square node is drawn with the radius as its side, as the back end draws it
        node.el.setAttribute("x", String(node.x - r / 2));
        node.el.setAttribute("y", String(node.y - r / 2));
        node.el.setAttribute("width", String(r));
        node.el.setAttribute("height", String(r));
      } else {
        node.el.setAttribute("r", String(r));
      }
    }
    if (node.label && node.labelShown && node.labelSized !== stamp) {
      node.labelSized = stamp;
      node.label.setAttribute("font-size", String(LABELS.fontSize / k));
      node.label.setAttribute("x", String(node.x + (pixels + LABELS.gap) / k));
      node.label.setAttribute("y", String(node.y + LABELS.drop / k));
    }
  }
}

export type Picked = { elementType: "node"; nodeId: string } | { elementType: "edge"; from: string; to: string };

function distanceToSegment(px: number, py: number, x1: number, y1: number, x2: number, y2: number): number {
  const dx = x2 - x1, dy = y2 - y1;
  const lengthSquared = dx * dx + dy * dy;
  if (lengthSquared === 0) return Math.hypot(px - x1, py - y1);
  const t = Math.max(0, Math.min(1, ((px - x1) * dx + (py - y1) * dy) / lengthSquared));
  return Math.hypot(px - (x1 + t * dx), py - (y1 + t * dy));
}

/** The element shown at a point of the diagram: a node first, at the size it has on screen, else a link. */
export function pick(index: DiagramIndex, x: number, y: number, k: number, detail: Detail): Picked | null {
  const radius = NODE_RADIUS[detail];
  let best: DiagramNode | null = null;
  let bestDistance = Infinity;
  for (const node of index.nodes) {
    if (!node.shown) continue;
    const distance = Math.hypot(x - node.x, y - node.y);
    const reach = Math.max(node.hub ? radius.hub : radius.leaf, PICK_PIXELS) / k;
    if (distance <= reach && distance < bestDistance) {
      best = node;
      bestDistance = distance;
    }
  }
  if (best) return { elementType: "node", nodeId: best.id };
  for (const link of index.links) {
    if (!link.shown) continue;
    if (distanceToSegment(x, y, link.from.x, link.from.y, link.to.x, link.to.y) <= PICK_PIXELS / k) {
      return { elementType: "edge", from: link.el.dataset.from!, to: link.el.dataset.to! };
    }
  }
  return null;
}
