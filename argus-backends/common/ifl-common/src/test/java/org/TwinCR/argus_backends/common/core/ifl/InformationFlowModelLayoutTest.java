/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotSame;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertTimeout;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.time.Duration;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;

import org.junit.jupiter.api.Test;

class InformationFlowModelLayoutTest {

    /** A centre, 'hubs' concentrators linked to it, and 'leaves' substations for each concentrator. */
    private static Set<Link> tree(int hubs, int leaves) {
        Set<Link> links = new HashSet<>();
        for (int h = 0; h < hubs; h++) {
            String hub = String.format("HUB_%03d", h);
            links.add(new Link(hub, "CENTRE"));
            for (int l = 0; l < leaves; l++)
                links.add(new Link(String.format("%s_SUB_%03d", hub, l), hub));
        }
        return links;
    }

    private static double distance(Node a, Node b) {
        return Math.hypot(a.x - b.x, a.y - b.y);
    }

    @Test
    void aSmallNetworkIsLaidOutOnTheCanvas() {
        InformationFlowModelLayout.loadGraph(tree(2, 2), List.of(), List.of());
        Map<String, Node> nodes = InformationFlowModelLayout.compute().nodes();
        assertEquals(7, nodes.size());
        for (Node node : nodes.values()) {
            assertTrue(node.x >= 50 && node.x <= 1175, node.id + " x " + node.x);
            assertTrue(node.y >= 50 && node.y <= 775, node.id + " y " + node.y);
        }
        // The force layout: a link takes about the length of its spring, 30. (Placed from the structure, a node
        // with one link would be within 13 of its neighbour.)
        for (String leaf : List.of("HUB_000_SUB_000", "HUB_000_SUB_001", "HUB_001_SUB_000", "HUB_001_SUB_001")) {
            double length = distance(nodes.get(leaf.substring(0, 7)), nodes.get(leaf));
            assertTrue(length > 20 && length < 100, leaf + " at " + length);
        }
    }

    @Test
    void aLargeNetworkIsLaidOutFromItsStructure() {
        InformationFlowModelLayout.loadGraph(tree(20, 100), List.of(), List.of());
        Map<String, Node> nodes = assertTimeout(Duration.ofSeconds(3), () -> InformationFlowModelLayout.compute().nodes());
        assertEquals(2021, nodes.size());
        double reach = StructuredPlacement.discRadius(100);
        for (Node node : nodes.values()) {
            if (!node.id.contains("_SUB_")) continue;
            Node hub = nodes.get(node.id.substring(0, 7));
            assertTrue(distance(node, hub) <= reach, node.id + " is away from its hub");
        }
        assertTrue(distance(nodes.get("HUB_000"), nodes.get("HUB_001")) >= 2 * reach * 0.99);
    }

    @Test
    void theLayoutOfTheWholeNetworkIsComputedOnceForANetwork() {
        InformationFlowModelLayout.loadGraph(tree(20, 100), List.of(), List.of());
        InformationFlowModelLayout.LayoutResult first = InformationFlowModelLayout.compute();
        assertSame(first, InformationFlowModelLayout.compute());
        assertSame(first, InformationFlowModelLayout.compute(Optional.empty(), 3));
        InformationFlowModelLayout.loadGraph(tree(3, 3), List.of(), List.of());
        InformationFlowModelLayout.LayoutResult other = InformationFlowModelLayout.compute();
        assertNotSame(first, other);
        assertEquals(13, other.nodes().size());
    }

    @Test
    void aSelectionIsLaidOutOnItsOwnAndLeavesTheWholeNetworkAsItIs() {
        InformationFlowModelLayout.loadGraph(tree(20, 100), List.of(), List.of());
        InformationFlowModelLayout.LayoutResult whole = InformationFlowModelLayout.compute();
        double x = whole.nodes().get("HUB_003").x;
        InformationFlowModelLayout.LayoutResult part = InformationFlowModelLayout.compute(Optional.of(Set.of("HUB_003")), 1);
        assertEquals(102, part.nodes().size());  // the concentrator, its 100 substations, the centre
        assertEquals(101, part.links().size());
        assertSame(whole, InformationFlowModelLayout.compute());
        assertEquals(2021, whole.nodes().size());
        assertEquals(x, whole.nodes().get("HUB_003").x);
    }

    @Test
    void aNodeWithAGeographicalPositionKeepsItInALargeNetwork() {
        List<GeoFeature> geo = List.of(
            new GeoFeature("WEST", -4.0, 48.0), new GeoFeature("EAST", 8.0, 48.0),
            new GeoFeature("SOUTH", 2.0, 42.0), new GeoFeature("NORTH", 2.0, 51.0));
        Set<Link> links = tree(20, 100);
        for (String code : List.of("WEST", "EAST", "SOUTH", "NORTH"))
            links.add(new Link("RTU_ICCP_" + code, "HUB_000"));
        InformationFlowModelLayout.loadGraph(links, geo, List.of());
        Map<String, Node> nodes = InformationFlowModelLayout.compute().nodes();
        // Longitude from left to right, latitude from bottom to top, on the canvas of 1200 by 800 with its margin
        assertEquals(50.0, nodes.get("RTU_ICCP_WEST").x, 1e-9);
        assertEquals(1150.0, nodes.get("RTU_ICCP_EAST").x, 1e-9);
        assertEquals(750.0, nodes.get("RTU_ICCP_SOUTH").y, 1e-9);
        assertEquals(50.0, nodes.get("RTU_ICCP_NORTH").y, 1e-9);
        assertTrue(nodes.get("RTU_ICCP_WEST").fixed);
    }

    @Test
    void aNodeSimulatedByAnExternalNetworkSimulatorIsMarked() {
        InformationFlowModelLayout.loadGraph(tree(2, 2), List.of(), List.of("HUB_001"));
        Map<String, Node> nodes = InformationFlowModelLayout.compute().nodes();
        assertTrue(nodes.get("HUB_001").cycosimNode);
        assertTrue(!nodes.get("HUB_000").cycosimNode);
    }
}
