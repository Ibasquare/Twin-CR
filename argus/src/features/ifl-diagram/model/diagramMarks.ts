/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { markOf, type ElementState, type Mark } from "./elementState";

/**
 * Marks of the diagram: the nodes and links that are out of service, carried by their backup path or under a
 * contingency, read from the orchestrator with `get_network_state` for the elements on screen.
 */

export interface LinkName {
  from: string;
  to: string;
}

export interface DiagramElements {
  nodes: string[];
  links: LinkName[];
}

export interface NetworkStateReply {
  time: number;
  nodes?: { node: string; state: ElementState }[];
  links?: { link: LinkName; state: ElementState }[];
}

export interface DiagramMarks {
  nodes: Map<string, Mark>;
  /** Keyed by `linkKey(from, to)`, one entry per direction. */
  links: Map<string, Mark>;
}

export interface RequestLimits {
  /** Largest number of elements of one `get_network_state` command. */
  perRequest: number;
  /** Largest number of commands of one refresh. */
  maxRequests: number;
}

export interface MarksResult {
  /** Elements of the diagram that carry a mark. */
  marked: number;
  /** Elements whose state was asked for, and elements on screen. */
  asked: number;
  total: number;
  /** False once the orchestrator refused the opposite direction of a drawn link: only drawn directions are asked. */
  bothDirections: boolean;
  /** Whether one of the elements read has a backup path, carrying or not. */
  withBackup: boolean;
}

/**
 * How each mark is drawn: one colour, a line style of its own, and its words in the legend. Round dots far apart for
 * an element carried by its backup path, dashes for one out of service.
 */
export const MARK_COLOUR = "#d946ef";
export interface MarkStyle {
  dash: string | null;
  dots?: boolean;
  legend: string;
}
export const MARK_STYLES: Record<Exclude<Mark, "none">, MarkStyle> = {
  contingency: { dash: null, legend: "contingency in force" },
  rerouted: { dash: "1 8", dots: true, legend: "carried by the backup path" },
  out: { dash: "6 4", legend: "out of service" },
};

/** The orchestrator takes 500 elements per command; four commands cover what a screen can show legibly. */
export const DEFAULT_LIMITS: RequestLimits = { perRequest: 500, maxRequests: 4 };

const MARK_ATTRIBUTE = "data-ifm-mark";
const NODE_SELECTOR = "circle[data-node], rect[data-node]";
const LINE_SELECTOR = "line[data-from][data-to]";

export const linkKey = (from: string, to: string) => `${from}\u0000${to}`;

const onScreen = (el: Element) => (el as SVGElement).style?.display !== "none";

/**
 * The nodes and links on screen. A line stands for both directions of a link unless told otherwise.
 * The nodes with several links come first, and the links between them: on a view that holds more elements than
 * can be read, they are the ones whose state is read.
 */
export function diagramElements(svg: SVGSVGElement, options: { bothDirections?: boolean } = {}): DiagramElements {
  const both = options.bothDirections ?? true;
  const nodes = new Set<string>();
  const others: string[] = [];
  svg.querySelectorAll<SVGElement>(NODE_SELECTOR).forEach((el) => {
    if (!onScreen(el) || !el.dataset.node) return;
    if (el.classList.contains("ifl-hub")) nodes.add(el.dataset.node);
    else others.push(el.dataset.node);
  });
  others.forEach((id) => nodes.add(id));
  const seen = new Set<string>();
  const links: LinkName[] = [];
  const add = (from: string, to: string) => {
    const key = linkKey(from, to);
    if (seen.has(key)) return;
    seen.add(key);
    links.push({ from, to });
  };
  const lines = [...svg.querySelectorAll<SVGElement>(LINE_SELECTOR)];
  for (const leaf of [false, true]) {
    for (const el of lines) {
      const { from, to } = el.dataset;
      if (el.classList.contains("ifl-leaf-link") !== leaf || !onScreen(el) || !from || !to) continue;
      add(from, to);
      if (both) add(to, from);
    }
  }
  return { nodes: [...nodes], links };
}

/** The commands that read the state of the elements, nodes first, within the limits. */
export function stateRequests(
  elements: DiagramElements,
  limits: RequestLimits,
): { requests: DiagramElements[]; asked: number; total: number } {
  const total = elements.nodes.length + elements.links.length;
  const requests: DiagramElements[] = [];
  let asked = 0;
  while (asked < total && requests.length < limits.maxRequests) {
    const end = Math.min(asked + limits.perRequest, total);
    const nodes = elements.nodes.slice(asked, end);
    const firstLink = Math.max(0, asked - elements.nodes.length);
    const links = elements.links.slice(firstLink, firstLink + (end - asked - nodes.length));
    requests.push({ nodes, links });
    asked = end;
  }
  return { requests, asked, total };
}

const hasBackup = (state: ElementState) => typeof state.backup === "object" && state.backup !== null;

function marksOf(replies: NetworkStateReply[]): { marks: DiagramMarks; withBackup: boolean } {
  const marks: DiagramMarks = { nodes: new Map(), links: new Map() };
  let withBackup = false;
  for (const reply of replies) {
    for (const entry of reply.nodes ?? []) {
      const mark = markOf(entry.state, reply.time);
      if (mark !== "none") marks.nodes.set(entry.node, mark);
      withBackup ||= hasBackup(entry.state);
    }
    for (const entry of reply.links ?? []) {
      const mark = markOf(entry.state, reply.time);
      if (mark !== "none") marks.links.set(linkKey(entry.link.from, entry.link.to), mark);
      withBackup ||= hasBackup(entry.state);
    }
  }
  return { marks, withBackup };
}

/** The marks the legend names: that of a backup path that carries only when an element read has a backup path. */
export function legendStyles(result: MarksResult): MarkStyle[] {
  return (Object.keys(MARK_STYLES) as (keyof typeof MARK_STYLES)[])
    .filter((mark) => mark !== "rerouted" || result.withBackup)
    .map((mark) => MARK_STYLES[mark]);
}

const STRENGTH: Mark[] = ["out", "rerouted", "contingency"];

const stronger = (a: Mark | undefined, b: Mark | undefined): Mark =>
  STRENGTH.find((mark) => a === mark || b === mark) ?? "none";

/**
 * Write the marks on the diagram, and remove those that no longer hold; `null` removes them all. Elements hidden
 * by the culling are marked too. Returns the number of elements marked.
 */
export function applyMarks(svg: SVGSVGElement, marks: DiagramMarks | null): number {
  let marked = 0;
  const write = (el: Element, mark: Mark) => {
    if (mark === "none") {
      el.removeAttribute(MARK_ATTRIBUTE);
      return;
    }
    el.setAttribute(MARK_ATTRIBUTE, mark);
    marked++;
  };
  svg.querySelectorAll<SVGElement>(NODE_SELECTOR).forEach((el) => {
    write(el, marks?.nodes.get(el.dataset.node ?? "") ?? "none");
  });
  svg.querySelectorAll<SVGElement>(LINE_SELECTOR).forEach((el) => {
    const { from = "", to = "" } = el.dataset;
    write(el, stronger(marks?.links.get(linkKey(from, to)), marks?.links.get(linkKey(to, from))));
  });
  return marked;
}

/**
 * Read the state of the elements on screen and mark the diagram. A refusal while both directions of the links
 * are asked for is taken as a network whose links are one-way: the drawn directions are asked alone.
 */
export async function readDiagramMarks(
  svg: SVGSVGElement,
  post: (body: DiagramElements) => Promise<NetworkStateReply>,
  options: { bothDirections: boolean; limits?: RequestLimits },
): Promise<MarksResult> {
  const limits = options.limits ?? DEFAULT_LIMITS;
  const attempt = async (bothDirections: boolean): Promise<MarksResult> => {
    const { requests, asked, total } = stateRequests(diagramElements(svg, { bothDirections }), limits);
    const replies: NetworkStateReply[] = [];
    for (const request of requests) replies.push(await post(request));
    const { marks, withBackup } = marksOf(replies);
    return { marked: applyMarks(svg, marks), asked, total, bothDirections, withBackup };
  };
  if (!options.bothDirections) return attempt(false);
  try {
    return await attempt(true);
  } catch {
    return attempt(false);
  }
}
