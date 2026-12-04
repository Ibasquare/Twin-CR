/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Context, Effect, Layer } from "effect";
import { emit } from "@tauri-apps/api/event";
import { ChartDataRow } from "./types";

export const CHART_SELECTION_CHANGED_EVENT = "argus:chart-selection-changed";

export interface ChartSelectionChangedPayload {
  chartId: string;
  action: "added" | "cleared" | "updated";
}

export const notifyChartSelectionChanged = (
  chartId: string,
  action: "added" | "cleared" | "updated" = "updated",
) => {
  const payload: ChartSelectionChangedPayload = { chartId, action };
  // Dispatch locally in DOM for current window components
  window.dispatchEvent(
    new CustomEvent("chart-selection-added", { detail: payload }),
  );
  // Broadcast via Tauri across all windows
  emit(CHART_SELECTION_CHANGED_EVENT, payload).catch(console.error);
};

const STORAGE_KEY = "curve_buckets_data";

const readStore = (): Record<string, ChartDataRow[]> => {
  const stored = localStorage.getItem(STORAGE_KEY);
  if (stored) {
    try {
      return JSON.parse(stored);
    } catch {
      return {};
    }
  }
  return {};
};

const writeStore = (newState: Record<string, ChartDataRow[]>) => {
  localStorage.setItem(STORAGE_KEY, JSON.stringify(newState));
};

export class ChartService extends Context.Tag("ChartService")<
  ChartService,
  {
    readonly getSelection: (
      dashboardId: string,
    ) => Effect.Effect<ChartDataRow[]>;
    readonly setSelection: (
      dashboardId: string,
      data: ChartDataRow[],
    ) => Effect.Effect<void>;
    readonly clearSelection: (dashboardId: string) => Effect.Effect<void>;
  }
>() {}

export const ChartServiceLive = Layer.succeed(
  ChartService,
  ChartService.of({
    getSelection: (dashboardId: string) =>
      Effect.sync(() => {
        const state = readStore();
        return state[dashboardId] || [];
      }),

    setSelection: (dashboardId: string, data: ChartDataRow[]) =>
      Effect.sync(() => {
        const state = readStore();
        const newState = { ...state, [dashboardId]: data };
        writeStore(newState);
      }),

    clearSelection: (dashboardId: string) =>
      Effect.sync(() => {
        const state = readStore();
        const newState = { ...state, [dashboardId]: [] };
        writeStore(newState);
      }),
  }),
);

