/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { backendGet } from "@/services/backend";
import { openInCentral } from "@/utils/openInCentral";
import { defaultComponentTypeConfig } from "./types";

/** Prefix of the columns of the dynamic model tables listing the connected elements of a type (e.g. connected_generator) */
export const CONNECTED_PREFIX = "connected_";

/** An element connected to a dynamic model, in the table of its type: network component type, or model library */
export interface ConnectedElement {
  type: string;
  id: string;
}

/** A dynamic model related to a network element: its own model, or one connected to it (e.g. its OmegaRef) */
export interface RelatedDynamicModel {
  model: string;
  lib: string;
  own: boolean;
}

export const fetchConnectedElements = (modelId: string) =>
  backendGet<ConnectedElement[]>(`/network/dynamic-model-connections?id=${encodeURIComponent(modelId)}`);

export const fetchRelatedDynamicModels = (staticId: string) =>
  backendGet<RelatedDynamicModel[]>(`/network/related-dynamic-models?id=${encodeURIComponent(staticId)}`);

export const fetchTypeOf = (id: string) =>
  backendGet<{ type: string }>(`/network/type-of?id=${encodeURIComponent(id)}`).then((r) => r.type);

/** Open a table of some elements of a component type, as a tab (focused if already open) */
export function openElementsTable(componentType: string, elementIds: string[], title: string) {
  openInCentral({
    id: `network-properties-${componentType}-${elementIds.join(",")}`,
    title,
    elementTag: "network-properties-viewer",
    params: { componentType, config: defaultComponentTypeConfig(), elementIds },
  });
}

/** Ids sorted as an operator expects them: case-insensitive, numbers by value (GEN_2 before GEN_10) */
export const compareIds = new Intl.Collator(undefined, { numeric: true, sensitivity: "base" }).compare;

// Generic pypowsybl views of the network (all the identifiables, injections...), of no use to an operator
const TECHNICAL_NETWORK_TYPES = new Set([
  "identifiable", "injection", "branch", "terminal", "properties", "alias", "internal_connection", "sub_network",
  "bus_from_bus_breaker_view",
]);
// Dynawo models that only make a parameter of another model updatable
const TECHNICAL_MODEL_PREFIX = "DYNModelUpdatable";

/** A table of no use to an operator, hidden by default */
export const isTechnicalType = (type: string) => TECHNICAL_NETWORK_TYPES.has(type) || type.startsWith(TECHNICAL_MODEL_PREFIX);

export const TECHNICAL_TYPES_DESCRIPTION = [...TECHNICAL_NETWORK_TYPES, `${TECHNICAL_MODEL_PREFIX}*`].join(", ");
