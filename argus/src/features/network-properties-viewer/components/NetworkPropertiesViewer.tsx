/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  createSignal, createEffect, createMemo,
  onMount, onCleanup, Show, type Component,
} from "solid-js";
import { ComponentTypeConfig } from "../types";
import { ValueType } from "@/services/mapping/types";
import { createGrid, type GridApi, type ColDef, type GridOptions } from "ag-grid-community";
import { AllCommunityModule, ModuleRegistry } from "ag-grid-community";
import { DslCommand, editsToCommands } from "./dslUtils";
import { ScadaControlPopup } from "./ScadaControlPopup";
import { DslControlPopup } from "./DslControlPopup";
import { Mode } from "@/services/app-mode";
import { agGridCustomTheme } from "@/styles/agGridCustomTheme";
import { useElementData } from "../hooks/useElementData";
import { usePendingEdits } from "../hooks/usePendingEdits";
import { SingleElementPopup } from "./SingleElementPopup";
import {
  CONNECTED_PREFIX, compareIds, fetchConnectedElements, fetchTypeOf, isTechnicalType, openElementsTable,
} from "../dynamicModelLinks";

ModuleRegistry.registerModules([AllCommunityModule]);

interface NetworkPropertiesViewerProps {
  componentType: string;
  config: ComponentTypeConfig;
  elementIds?: string[];
}

const BADGE_CLASS = "px-1.5 py-0.5 rounded-[3px] text-[9px] font-bold uppercase tracking-wider";

// Header on two lines: the column name, then a badge (e.g. SIMU for a simulated value, INPUT for a control)
function badgeHeader(label: string, badge: () => { text: string; class: string }) {
  return class {
    private el: HTMLElement = document.createElement("div");
    init() {
      this.el.className = "flex flex-col items-start justify-center gap-0.5 py-1";
      const labelEl = document.createElement("span");
      labelEl.innerText = label;
      const badgeEl = document.createElement("span");
      const { text, class: badgeClass } = badge();
      badgeEl.className = `${BADGE_CLASS} ${badgeClass}`;
      badgeEl.innerText = text;
      this.el.appendChild(labelEl);
      this.el.appendChild(badgeEl);
    }
    getGui() { return this.el; }
    destroy() {}
  };
}

const INPUT_BADGE = { text: "INPUT", class: "bg-amber-500/20 text-amber-500 border border-amber-500/30" };

function formatDynamicValue(value: unknown, valueType: ValueType | undefined): string {
  if (value === null || value === undefined) return "";
  if (typeof value !== "number") return String(value);
  if (valueType === "bool") return value !== 0 ? "✓" : "✗";
  if (valueType === "int") return String(Math.round(value));
  return value.toFixed(3);
}

function evaluateCustomColumn(expression: string, row: Record<string, unknown>): unknown {
  try {
    const keys = Object.keys(row);
    const vals = keys.map((k) => row[k]);
    // eslint-disable-next-line no-new-func
    return new Function(...keys, `return (${expression});`)(...vals);
  } catch {
    return null;
  }
}

export const NetworkPropertiesViewer: Component<NetworkPropertiesViewerProps> = (props) => {
  let containerRef: HTMLDivElement | undefined;
  let gridApi: GridApi | undefined;
  const [showScadaPopup, setShowScadaPopup] = createSignal(false);
  const [showDslPopup, setShowDslPopup] = createSignal(false);
  const [pendingCommands, setPendingCommands] = createSignal<DslCommand[]>([]);
  const [visibleIds, setVisibleIds] = createSignal<string[]>([]);
  const [popupElement, setPopupElement] = createSignal<{ type: string; id: string } | null>(null);

  const applyBatchUpdate = (updates: Record<string, Record<string, number | null>>) => {
    if (!gridApi) return;
    const rows: Record<string, unknown>[] = [];
    for (const [equipmentId, fields] of Object.entries(updates)) {
      const node = gridApi.getRowNode(equipmentId);
      if (!node?.data) continue;
      rows.push({ ...node.data, ...fields });
    }
    if (rows.length > 0) gridApi.applyTransactionAsync({ update: rows });
  };

  const {
    mode, schema, allRows, isMappingLoading,
    dynamicKinds, isControllable, controllability,
  } = useElementData(
    () => props.componentType,
    applyBatchUpdate,
    props.elementIds ? () => props.elementIds! : undefined,
    visibleIds
  );
  const { pendingEdits, committedEdits, addEdit, commitEdit, clearEdits, hasEdits } = usePendingEdits();

  // Show AG Grid loading overlay when ressources are being loaded
  createEffect(() => {
    const loading = isMappingLoading() || schema.loading || allRows.loading;
    if (!gridApi) return;
    gridApi.setGridOption("loading", loading);
  });

  const colDefs = createMemo((): ColDef[] => {
    const s = schema();
    if (!s) return [];
    const visible = props.config.visibleColumns
      ? new Set(props.config.visibleColumns)
      : null;

    const baseCols: ColDef[] = s.columns.map((col) => {
      const linked = isLinkColumn(col);
      const input = s.dynamic_model && col.startsWith("target_");
      return {
        field: col,
        headerName: linked ? col.slice(CONNECTED_PREFIX.length) : col,
        // The connections to technical models are hidden unless chosen in the column configuration
        hide: visible ? !visible.has(col) && col !== "id" : linked && isTechnicalType(col.slice(CONNECTED_PREFIX.length)),
        filter: true,
        sortable: true,
        resizable: true,
        editable: (params: any) => isControllable(params.data?.id, col),
        cellClass: (params: any) => {
          const hasEdit = pendingEdits().some((e) => e.rowId === params.data?.id && e.column === col);
          if (hasEdit) return "ag-cell-edited";
          if (isControllable(params.data?.id, col)) return "ag-cell-editable-custom";
          if (linked && params.value !== null && params.value !== undefined) return "ag-cell-link";
          return "";
        },
        ...(linked ? {
          headerTooltip: "Connected elements: double-click a cell to open them",
          valueFormatter: (params: any) => params.value ?? "",  // An id, or a number of elements (no decimals)
        } : {}),
        ...(input ? {
          headerTooltip: "Input of the dynamic model: double-click a cell to edit it",
          autoHeaderHeight: true,
          headerComponent: badgeHeader(col, () => INPUT_BADGE),
        } : {}),
      };
    });

    const dynamicCols: ColDef[] = dynamicKinds().map(({ kind, side, source, field, valueType }) => ({
      field,
      headerName: side ? `${kind} (${side})` : kind,
      editable: false,
      sortable: false,
      resizable: true,
      filter: false,
      cellStyle: { fontFamily: "monospace" },
      valueFormatter: (params: any) => formatDynamicValue(params.value, valueType),
      autoHeaderHeight: true,  // Header on two lines: the name, then the source badge
      headerComponent: badgeHeader(side ? `${kind} (${side})` : kind, () =>
        source === "estim" ? { text: "ESTIM", class: "bg-purple-500/20 text-purple-400 border border-purple-500/30" }
        : mode() !== Mode.Scada ? { text: "SIMU", class: "bg-green-500/20 text-green-400 border border-green-500/30" }
        : { text: "TM/TS", class: "bg-blue-500/20 text-blue-400 border border-blue-500/30" }),
    }));

    const customCols: ColDef[] = props.config.customColumns.map((cc) => ({
      field: `__custom__${cc.name}`,
      headerName: cc.name,
      filter: true,
      sortable: true,
      resizable: true,
    }));

    const idCol = baseCols.find((c) => c.field === "id");
    const otherBaseCols = baseCols.filter((c) => c.field !== "id");
    return [
      ...(idCol ? [idCol] : []),
      ...dynamicCols,
      ...otherBaseCols,
      ...customCols,
    ];
  });

  const rowData = createMemo(() => {
    const s = schema();
    const rows = allRows();
    if (!s || !rows) return null;

    return [...(props.elementIds ?? s.ids)].sort(compareIds).filter((id) => id in rows).map((id) => {
      const values = rows[id] ?? [];
      const row: Record<string, unknown> = {};
      s.columns.forEach((col, i) => { row[col] = values[i] ?? null; });

      // Evaluate custom columns
      for (const cc of props.config.customColumns) {
        row[`__custom__${cc.name}`] = evaluateCustomColumn(cc.expression, row);
      }
      // Placeholder for dynamic values (updated live via async transactions)
      for (const { field } of dynamicKinds()) {
        row[field] = null;
      }
      for (const edit of committedEdits()) {
        if (edit.rowId === id) row[edit.column] = edit.newValue;
      }
      for (const edit of pendingEdits()) {
        if (edit.rowId === id) row[edit.column] = edit.newValue;
      }
      return row;
    });
  });

  onMount(() => {
    if (!containerRef) return;

    const options: GridOptions = {
      theme: agGridCustomTheme,
      columnDefs: colDefs(),
      rowData: [],
      pagination: true,
      paginationPageSize: 50,
      paginationPageSizeSelector: [50, 100, 250, 500],
      defaultColDef: {
        minWidth: 60,
        filter: true,
        sortable: true,
        resizable: true,
        valueFormatter: (params) => {
          if (params.value === null || params.value === undefined) return "";
          if (typeof params.value === "number") return params.value.toFixed(3);
          return String(params.value);
        },
      },
      getRowId: (params) => params.data.id,
      onCellDoubleClicked: (event) => {
        const column = event.colDef.field;
        if (!column || !isLinkColumn(column) || !event.data?.id || event.value === null || event.value === undefined) return;
        openLinkedElements(event.data.id, column, event.value)
          .catch((e) => console.error(`Failed to open ${column} of ${event.data.id}`, e));
      },
      onCellValueChanged: (event) => {
        addEdit({
          rowId: event.data.id,
          column: event.colDef.field!,
          originalValue: event.oldValue,
          newValue: event.newValue,
        });
      },
      onPaginationChanged: () => updateVisibleIds(),
      onFirstDataRendered: () => { updateVisibleIds(); autoSizeColumns(); },
      onFilterChanged: () => updateVisibleIds(),
      onSortChanged: () => updateVisibleIds(),
    };

    gridApi = createGrid(containerRef, options);
  });

  // Update col defs reactively
  createEffect(() => {
    const defs = colDefs();
    if (gridApi) {
      gridApi.setGridOption("columnDefs", defs);
      autoSizeColumns();  // e.g. the dynamic columns, added once the mapping is loaded
    }
  });

  // Update row data reactively
  createEffect(() => {
    const data = rowData();
    if (!gridApi) return;
    if (!data) return;
    gridApi.setGridOption("rowData", data);
  });

  // Refresh cell styles when edits change, or once the controllability is known (fetched after the rows may be rendered)
  createEffect(() => {
    pendingEdits();
    controllability();
    if (gridApi) gridApi.refreshCells({ force: true });
  });

  // The columns of the dynamic model tables whose cells open other elements: the connected ones, and the static element
  function isLinkColumn(column: string) {
    return !!schema()?.dynamic_model && (column.startsWith(CONNECTED_PREFIX) || column === "static_id");
  }

  // A single element in a popup, several in a table
  async function openLinkedElements(modelId: string, column: string, value: unknown) {
    if (column === "static_id") {
      setPopupElement({ type: await fetchTypeOf(String(value)), id: String(value) });
      return;
    }
    const type = column.slice(CONNECTED_PREFIX.length);
    const ids = (await fetchConnectedElements(modelId)).filter((e) => e.type === type).map((e) => e.id);
    if (ids.length === 1) {
      setPopupElement({ type, id: ids[0] });
    } else if (ids.length > 1) {
      openElementsTable(type, ids, `${modelId} — ${type.replace(/_/g, " ")}`);
    }
  }

  // Fit the columns to their header and the rendered cells (default 200 px each), so that more columns fit on screen
  const autoSizeColumns = () => gridApi?.autoSizeAllColumns();

  // Derive visible topics from current page
  const updateVisibleIds = () => {
    if (!gridApi) return;
    const currentPage = gridApi.paginationGetCurrentPage();
    const pageSize = gridApi.paginationGetPageSize();
    const start = currentPage * pageSize;
    const end = start + pageSize;
    const ids: string[] = [];
    let i = 0;
    gridApi.forEachNodeAfterFilterAndSort((node) => {
      if (i >= start && i < end && node.data?.id) ids.push(node.data.id);
      i++;
    });
    setVisibleIds(ids);
  };

  onCleanup(() => {
    gridApi?.destroy();
  });

  const dslCommands = createMemo(() => editsToCommands(pendingEdits(), props.componentType, schema()?.dynamic_model ?? false));

  const handleCommit = () => {
    if (mode() === Mode.Scada) {
      setShowScadaPopup(true);
    } else {
      setPendingCommands(dslCommands());
      setShowDslPopup(true);
    }
  };

  const handleCancel = () => {
    if (!gridApi) return;
    const revertRows: Record<string, unknown>[] = [];
    for (const edit of pendingEdits()) {
      const node = gridApi.getRowNode(edit.rowId);
      if (!node?.data) continue;
      revertRows.push({ ...node.data, [edit.column]: edit.originalValue });
    }
    if (revertRows.length > 0) gridApi.applyTransaction({ update: revertRows });
    clearEdits();
  };

  return (
    <div class="flex flex-col h-full w-full bg-[var(--bg)]">
      <Show when={hasEdits()}>
        <div class="flex items-center gap-2 px-3 py-2 border-b border-[var(--border)] bg-[var(--table-header-bg)] shrink-0">
          <span class="text-xs opacity-60">{pendingEdits().length} pending change{pendingEdits().length > 1 ? "s" : ""}</span>
          <div class="ml-auto flex gap-2">
            <button onClick={handleCancel} class="px-3 py-1.5 text-xs rounded border border-[var(--border)] hover:bg-[var(--theme-hover)] transition-colors">
              Cancel
            </button>
            <button
              onClick={() => handleCommit()}
              class="px-3 py-1.5 text-xs rounded bg-[var(--links)] text-white hover:opacity-90 transition-all"
            >
              Commit
            </button>
          </div>
        </div>
      </Show>

      <div
        ref={containerRef}
        class="flex-1 w-full"
      />

      <Show when={popupElement()}>
        {(element) => (
          <SingleElementPopup
            open={true}
            onClose={() => setPopupElement(null)}
            componentType={element().type}
            elementId={element().id}
          />
        )}
      </Show>

      <Show when={showScadaPopup()}>
        <ScadaControlPopup
          open={showScadaPopup()}
          onClose={() => setShowScadaPopup(false)}
          edits={pendingEdits()}
          requester="network-properties-viewer"
          onSuccess={(edits) => {
            edits.forEach((edit) => {
              commitEdit(edit.rowId, edit.column);
            });
            setShowScadaPopup(false);
          }}
        />
      </Show>

      <Show when={showDslPopup()}>
        <DslControlPopup
          open={showDslPopup()}
          onClose={() => setShowDslPopup(false)}
          commands={pendingCommands()}
          onSuccess={(ids) => {
            ids.forEach((cmdId) => {
              const cmd = pendingCommands().find((c) => c.id === cmdId);
              if (cmd) commitEdit(cmd.originalEdit.rowId, cmd.originalEdit.column);
            });
            if (!hasEdits()) setShowDslPopup(false);
          }}
        />
      </Show>
    </div>
  );
};
