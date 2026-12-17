/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  Component,
  createEffect,
  createSignal,
  For,
  onCleanup,
  onMount,
  Show,
} from "solid-js";
import * as d3 from "d3";
import { useIflContext } from "../hooks/useIflContext";
import { d3Zoom } from "../../network-area-diagram/directives/d3Zoom";
import { IflTooltip } from "./IflTooltip";
import { ReceivedPanel } from "./ReceivedPanel";
import { useAppMode } from "@/hooks/useAppMode";
import { Mode } from "@/services/app-mode";
import { backendPost } from "@/services/backend";
import { applyMarks, legendStyles, MARK_COLOUR, MARK_STYLES, readDiagramMarks, type MarksResult, type NetworkStateReply } from "../model/diagramMarks";
import { startPolling, type Polling } from "../model/statePolling";
import {
  applySizes,
  cull,
  detailOf,
  indexDiagram,
  pick,
  placeLabels,
  viewOf,
  type Detail,
  type DiagramIndex,
} from "../model/diagramIndex";

false && d3Zoom;

export const IflCanvas: Component = () => {
  const ctx = useIflContext();

  let containerRef!: HTMLDivElement;
  let svgWrapRef!: HTMLDivElement;

  let currentTransform = d3.zoomIdentity;
  let refreshFrame: number | null = null;
  let lastProcessedSvg = "";
  // What is kept of the diagram shown, so that a pan or a zoom reads nothing back from it (model/diagramIndex)
  let index: DiagramIndex | null = null;
  let detail: Detail | null = null;
  let size = { width: 0, height: 0 };

  // Marks of the elements out of service or under a contingency. The state names the contingencies in force,
  // so it is read in Game Master mode only.
  const [mode] = useAppMode();
  const [marks, setMarks] = createSignal<MarksResult | null>(null);
  let marksPolling: Polling | null = null;
  let bothDirections = true;

  async function readMarks() {
    const svgEl = getSvgEl();
    if (!svgEl) return;
    try {
      const result = await readDiagramMarks(
        svgEl,
        (body) => backendPost<NetworkStateReply>("/get-network-state?requester=argus", body),
        { bothDirections },
      );
      bothDirections = result.bothDirections;
      setMarks(result);
    } catch (cause) {
      // Without a state the diagram shows no mark, rather than those of the last reading
      applyMarks(svgEl, null);
      setMarks(null);
      throw cause;
    }
  }

  createEffect(() => {
    const gameMaster = mode() !== Mode.Scada;
    marksPolling?.();
    marksPolling = null;
    if (gameMaster) {
      marksPolling = startPolling(readMarks, { everyMs: 2000, afterFailureMs: 5000 });
    } else {
      const svgEl = getSvgEl();
      if (svgEl) applyMarks(svgEl, null);
      setMarks(null);
    }
  });

  function getSvgEl(): SVGSVGElement | null {
    return svgWrapRef?.querySelector("svg") ?? null;
  }

  /**
   * A step of pan or zoom: one transform on the diagram. What is shown, named and sized is brought up to date
   * once per frame, from what is kept of the diagram and by writing only what changes.
   */
  function applyTransform(t: d3.ZoomTransform) {
    const svgEl = getSvgEl();
    if (!svgEl) return;
    let g = svgEl.querySelector<SVGGElement>("g.zoom-layer");
    if (!g) {
      g = document.createElementNS("http://www.w3.org/2000/svg", "g");
      g.classList.add("zoom-layer");
      while (svgEl.firstChild) g.appendChild(svgEl.firstChild);
      svgEl.appendChild(g);
    }
    g.setAttribute("transform", `translate(${t.x}, ${t.y}) scale(${t.k})`);
  }

  function refresh() {
    refreshFrame = null;
    const svgEl = getSvgEl();
    if (!svgEl || !index) return;
    const seen = cull(index, viewOf(currentTransform, size.width, size.height, 100), ctx.searchQuery());
    const next = detailOf(seen.nodes);
    if (next !== detail) {
      if (detail) svgEl.classList.remove(`ifl-detail-${detail}`);
      svgEl.classList.add(`ifl-detail-${next}`);
      detail = next;
    }
    placeLabels(index, currentTransform.k, next);
    applySizes(index, currentTransform.k, next);
  }

  function scheduleRefresh() {
    if (refreshFrame === null) refreshFrame = requestAnimationFrame(refresh);
  }

  createEffect(() => {
    const data = ctx.iflData();
    if (!data?.success) return;

    const isNewSvg = lastProcessedSvg !== data.svg_content;
    lastProcessedSvg = data.svg_content;

    svgWrapRef.innerHTML = data.svg_content;
    const svgEl = getSvgEl();
    index = null;
    detail = null;
    if (svgEl) {
      svgEl.removeAttribute("viewBox");
      svgEl.removeAttribute("width");
      svgEl.removeAttribute("height");
      svgEl.style.cssText =
        "width: 100%; height: 100%; pointer-events: none; overflow: visible; content-visibility: visible;";
      index = indexDiagram(svgEl);
    }
    size = { width: containerRef.clientWidth, height: containerRef.clientHeight };

    if (isNewSvg) {
      ctx.setFitCanvas(() => () => {
        const extent = index?.extent;
        if (!extent || !containerRef) return;
        ctx.fitEngine?.(extent.x, extent.y, containerRef.clientWidth, containerRef.clientHeight);
      });
      ctx.fitCanvas()();
    }
    applyTransform(currentTransform);
    // At once, not at the next frame: the reading of the marks that follows takes what is on screen
    if (refreshFrame !== null) cancelAnimationFrame(refreshFrame);
    refresh();
    // The diagram was drawn again without its marks
    marksPolling?.now();
  });

  // What is shown follows the search
  createEffect(() => {
    ctx.searchQuery();
    if (ctx.iflData()) scheduleRefresh();
  });

  // The size of the window is read when it changes, not at each step
  onMount(() => {
    const observer = new ResizeObserver(() => {
      size = { width: containerRef.clientWidth, height: containerRef.clientHeight };
      scheduleRefresh();
    });
    observer.observe(containerRef);
    onCleanup(() => observer.disconnect());
  });

  onCleanup(() => {
    if (refreshFrame !== null) cancelAnimationFrame(refreshFrame);
    marksPolling?.();
  });

  return (
    <div class="flex-1 relative overflow-hidden bg-background flex flex-col">
      <style>{`
        .layer-hide-labels .ifl-text-nodes, .layer-hide-labels .ifl-text-edges { visibility: hidden !important; }
        /* Lines keep their width on screen at any zoom. Seen from far, the links that end at a node with one
           link are drawn light, so that the structure of the network shows through. */
        .ifl-diagram line { vector-effect: non-scaling-stroke; stroke-width: 2px; }
        .ifl-diagram svg.ifl-detail-mid line.ifl-leaf-link { stroke-width: 1px; stroke-opacity: 0.6; }
        .ifl-diagram svg.ifl-detail-far line.ifl-leaf-link { stroke-width: 0.6px; stroke-opacity: 0.35; }
        .ifl-diagram svg.ifl-detail-mid line:not(.ifl-leaf-link) { stroke-width: 1.5px; stroke-opacity: 0.75; }
        .ifl-diagram svg.ifl-detail-far line:not(.ifl-leaf-link) { stroke-width: 1.2px; stroke-opacity: 0.55; }
        .ifl-diagram text { fill: gray; }
        .ifl-diagram [data-ifm-mark] { stroke: ${MARK_COLOUR} !important; stroke-width: 3px !important; stroke-opacity: 1 !important; vector-effect: non-scaling-stroke; }
        .ifl-diagram [data-ifm-mark="out"] { stroke-dasharray: ${MARK_STYLES.out.dash}; }
        .ifl-diagram [data-ifm-mark="rerouted"] { stroke-dasharray: ${MARK_STYLES.rerouted.dash}; stroke-linecap: round; }
      `}</style>

      <div class="flex flex-1 overflow-hidden relative">
        <div
          ref={containerRef}
          class="relative flex-1 overflow-hidden cursor-grab active:cursor-grabbing"
        >
          <div
            ref={svgWrapRef}
            classList={{
              "layer-hide-labels": !ctx.layers.labels,
            }}
            class="absolute inset-0 ifl-diagram"
            use:d3Zoom={{
              onZoom: (t: d3.ZoomTransform) => {
                currentTransform = t;
                applyTransform(t);
                scheduleRefresh();
              },
              onRightClick: (e: MouseEvent) => {
                if (!index) return;
                // The point of the diagram under the pointer
                const rect = containerRef.getBoundingClientRect();
                const x = (e.clientX - rect.left - currentTransform.x) / currentTransform.k;
                const y = (e.clientY - rect.top - currentTransform.y) / currentTransform.k;
                ctx.setSelected(pick(index, x, y, currentTransform.k, detail ?? "near"));
              },
              registerFit: (fn: any) => { ctx.fitEngine = fn; },
            }}
          />

          <Show when={ctx.iflData.loading}>
            <div class="absolute inset-0 bg-overlay backdrop-blur-sm grid place-content-center z-20 text-text-on-accent tracking-widest font-bold">
              Loading network...
            </div>
          </Show>

          <Show when={marks()}>
            {(read) => (
              <Show when={read().marked > 0 || read().asked < read().total}>
                <div
                  class="absolute bottom-3 left-3 z-30 bg-popover-bg border border-border rounded px-2 py-1 text-[11px] text-text space-y-0.5 pointer-events-none"
                  data-testid="ifl-marks-legend"
                >
                  <Show when={read().marked > 0}>
                    <div class="flex items-center gap-2">
                      <For each={legendStyles(read())}>
                        {(style) => (
                          <>
                            <svg width="26" height="6">
                              <line
                                x1="1" y1="3" x2="25" y2="3" stroke={MARK_COLOUR} stroke-width="3"
                                stroke-dasharray={style.dash ?? undefined}
                                stroke-linecap={style.dots ? "round" : undefined}
                              />
                            </svg>
                            <span>{style.legend}</span>
                          </>
                        )}
                      </For>
                    </div>
                  </Show>
                  <Show when={read().asked < read().total}>
                    <div class="text-text-muted">
                      State read for {read().asked} of {read().total} elements on screen: zoom in for the others.
                    </div>
                  </Show>
                </div>
              </Show>
            )}
          </Show>

          {/* What the destinations received tells which contingencies act: the Game Master's to see */}
          <Show when={mode() !== Mode.Scada}>
            <ReceivedPanel svg={getSvgEl} />
          </Show>

          <IflTooltip />
        </div>
      </div>
    </div>
  );
};
