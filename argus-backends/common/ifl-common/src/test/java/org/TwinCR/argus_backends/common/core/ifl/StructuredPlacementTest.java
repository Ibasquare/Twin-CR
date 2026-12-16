/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTimeout;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Random;

import org.junit.jupiter.api.Test;

class StructuredPlacementTest {

    /** A network as the layout holds it: its nodes by name and its links. */
    private static final class Network {
        final Map<String, Node> nodes = new LinkedHashMap<>();
        final List<Link> links = new ArrayList<>();

        Network link(String from, String to) {
            nodes.computeIfAbsent(from, Node::new);
            nodes.computeIfAbsent(to, Node::new);
            links.add(new Link(from, to));
            return this;
        }

        Network fix(String id, double x, double y) {
            Node node = nodes.get(id);
            node.x = x;
            node.y = y;
            node.fixed = true;
            return this;
        }

        Node at(String id) {
            return nodes.get(id);
        }

        void place() {
            StructuredPlacement.place(nodes.values(), links);
        }
    }

    /** A centre, 'hubs' concentrators linked to it, and 'leaves' substations for each concentrator. */
    private static Network tree(int hubs, int leaves) {
        Network network = new Network();
        for (int h = 0; h < hubs; h++) {
            String hub = String.format("HUB_%03d", h);
            network.link(hub, "CENTRE");
            for (int l = 0; l < leaves; l++)
                network.link(String.format("%s_SUB_%03d", hub, l), hub);
        }
        return network;
    }

    private static double distance(Node a, Node b) {
        return Math.hypot(a.x - b.x, a.y - b.y);
    }

    private static void assertAllPlaced(Network network) {
        for (Node node : network.nodes.values())
            assertTrue(Double.isFinite(node.x) && Double.isFinite(node.y), node.id + " has no place");
    }

    @Test
    void theNodesWithOneLinkSitAroundTheirNeighbourWithoutCoveringEachOther() {
        Network network = tree(1, 100);
        network.place();
        assertAllPlaced(network);
        Node hub = network.at("HUB_000");
        double reach = StructuredPlacement.discRadius(100);
        List<Node> leaves = network.nodes.values().stream().filter(n -> n.id.contains("_SUB_")).toList();
        assertEquals(100, leaves.size());
        for (Node leaf : leaves) {
            assertTrue(distance(leaf, hub) <= reach, leaf.id + " is outside the disc of its hub");
            assertTrue(distance(leaf, hub) >= StructuredPlacement.SPACING, leaf.id + " is on its hub");
        }
        for (int i = 0; i < leaves.size(); i++)
            for (int j = i + 1; j < leaves.size(); j++)
                assertTrue(distance(leaves.get(i), leaves.get(j)) >= 0.8 * StructuredPlacement.SPACING,
                    leaves.get(i).id + " covers " + leaves.get(j).id);
    }

    @Test
    void theGroupsOfTwoConcentratorsDoNotOverlap() {
        Network network = tree(60, 100);
        network.place();
        assertAllPlaced(network);
        double reach = StructuredPlacement.discRadius(100);
        List<Node> hubs = network.nodes.values().stream().filter(n -> n.id.matches("HUB_\\d+")).toList();
        assertEquals(60, hubs.size());
        for (int i = 0; i < hubs.size(); i++)
            for (int j = i + 1; j < hubs.size(); j++)
                assertTrue(distance(hubs.get(i), hubs.get(j)) >= 2 * reach * 0.99,
                    hubs.get(i).id + " and " + hubs.get(j).id + " overlap: " + distance(hubs.get(i), hubs.get(j)));
        // The centre has no group of its own, but is not under one
        for (Node hub : hubs)
            assertTrue(distance(hub, network.at("CENTRE")) >= reach * 0.99, hub.id + " covers the centre");
    }

    @Test
    void aGroupStaysNearTheNodeItIsLinkedTo() {
        Network network = tree(60, 100);
        network.place();
        double reach = StructuredPlacement.discRadius(100);
        // 60 discs packed around a centre fit in a circle of about sqrt(60 / 0.6) disc radii
        for (Node node : network.nodes.values())
            assertTrue(distance(node, network.at("CENTRE")) <= 16 * reach, node.id + " is far away");
    }

    @Test
    void aNodeLinkedToManyGroupsComesToRestInTheirMiddle() {
        Network network = tree(60, 100);
        network.place();
        double x = 0, y = 0;
        for (int h = 0; h < 60; h++) {
            x += network.at(String.format("HUB_%03d", h)).x / 60;
            y += network.at(String.format("HUB_%03d", h)).y / 60;
        }
        Node centre = network.at("CENTRE");
        double off = Math.hypot(centre.x - x, centre.y - y);
        assertTrue(off <= 0.5 * StructuredPlacement.discRadius(100), "the centre is " + off + " from the middle of its groups");
    }

    @Test
    void aNodeWithAGivenPlaceIsNotMoved() {
        Network network = tree(3, 20);
        network.fix("HUB_000", 100, 200).fix("HUB_001", 900, 250).fix("HUB_000_SUB_004", 130, 260);
        network.place();
        assertAllPlaced(network);
        assertEquals(100, network.at("HUB_000").x);
        assertEquals(200, network.at("HUB_000").y);
        assertEquals(900, network.at("HUB_001").x);
        assertEquals(130, network.at("HUB_000_SUB_004").x);
        assertEquals(260, network.at("HUB_000_SUB_004").y);
        // The free nodes with one link of a fixed node are around it
        assertTrue(distance(network.at("HUB_000_SUB_005"), network.at("HUB_000")) <= StructuredPlacement.discRadius(19));
    }

    @Test
    void aGroupMakesRoomForAFixedOneWithoutMovingIt() {
        Network network = new Network();
        for (int l = 0; l < 50; l++) {
            network.link("FIXED_SUB_" + l, "FIXED");
            network.link("FREE_SUB_" + l, "FREE");
        }
        network.link("FREE", "FIXED").link("FIXED", "OTHER").link("OTHER", "OTHER_SUB");
        network.fix("FIXED", 300, 300);
        network.place();
        assertEquals(300, network.at("FIXED").x);
        assertEquals(300, network.at("FIXED").y);
        assertTrue(distance(network.at("FREE"), network.at("FIXED")) >= 2 * StructuredPlacement.discRadius(50) * 0.99);
    }

    @Test
    void linkedNodesEndCloseToEachOther() {
        // A chain of twelve nodes, each with three nodes of one link: placed anywhere, its links would be
        // hundreds of units long
        Network network = new Network();
        for (int i = 0; i < 12; i++) {
            if (i > 0) network.link("C" + (i - 1), "C" + i);
            for (int l = 0; l < 3; l++)
                network.link("C" + i + "_SUB_" + l, "C" + i);
        }
        network.place();
        double rest = 2 * StructuredPlacement.discRadius(3) + StructuredPlacement.LINK_LENGTH;
        for (int i = 1; i < 12; i++) {
            double length = distance(network.at("C" + (i - 1)), network.at("C" + i));
            assertTrue(length <= 2.5 * rest, "link " + i + " is " + length + " long");
        }
    }

    @Test
    void aLinkFromANodeToItselfChangesNothing() {
        Network plain = tree(2, 10);
        plain.place();
        Network looped = tree(2, 10).link("HUB_000_SUB_003", "HUB_000_SUB_003").link("HUB_001", "HUB_001");
        looped.place();
        for (Node node : plain.nodes.values()) {
            assertEquals(node.x, looped.at(node.id).x, node.id);
            assertEquals(node.y, looped.at(node.id).y, node.id);
        }
    }

    @Test
    void aConcentratorSitsAmongItsSubstationsWhenTheyHaveAGivenPlace() {
        // Two regions on a map, 900 units apart; their concentrators have no place of their own and are both
        // linked to a centre
        Network network = new Network();
        double[][] region = {{200, 200}, {1000, 600}};
        for (int r = 0; r < 2; r++) {
            network.link("HUB_" + r, "CENTRE");
            for (int l = 0; l < 30; l++) {
                String leaf = "HUB_" + r + "_SUB_" + l;
                network.link(leaf, "HUB_" + r);
                network.fix(leaf, region[r][0] + (l % 6 - 2.5) * 20, region[r][1] + (l / 6 - 2.0) * 20);
            }
        }
        network.place();
        for (int r = 0; r < 2; r++) {
            Node hub = network.at("HUB_" + r);
            assertTrue(Math.hypot(hub.x - region[r][0], hub.y - region[r][1]) <= 40,
                hub.id + " at " + hub.x + ", " + hub.y);
        }
        Node centre = network.at("CENTRE");
        assertTrue(centre.x > 300 && centre.x < 900 && centre.y > 250 && centre.y < 550, "centre at " + centre.x + ", " + centre.y);
    }

    @Test
    void aFreeNodeLinkedToFixedOnesLandsAmongThem() {
        Network network = new Network();
        String[] fixed = {"A", "B", "C", "D"};
        double[][] at = {{100, 100}, {1100, 100}, {1100, 700}, {100, 700}};
        for (String id : fixed) {
            network.link(id, "CONTROL");
            network.link(id + "_SUB_1", id);
            network.link(id + "_SUB_2", id);
        }
        for (int i = 0; i < fixed.length; i++)
            network.fix(fixed[i], at[i][0], at[i][1]);
        network.place();
        Node control = network.at("CONTROL");
        assertTrue(control.x > 300 && control.x < 900 && control.y > 200 && control.y < 600,
            "CONTROL at " + control.x + ", " + control.y);
    }

    @Test
    void theSameNetworkIsPlacedTheSameWayWhateverTheOrderItIsGivenIn() {
        Network first = tree(12, 30);
        first.place();
        Network second = tree(12, 30);
        List<Node> nodes = new ArrayList<>(second.nodes.values());
        List<Link> links = new ArrayList<>(second.links);
        Collections.shuffle(nodes, new Random(7));
        Collections.shuffle(links, new Random(8));
        StructuredPlacement.place(nodes, links);
        for (Node node : first.nodes.values()) {
            assertEquals(node.x, second.at(node.id).x, node.id);
            assertEquals(node.y, second.at(node.id).y, node.id);
        }
    }

    @Test
    void aLinkGivenInBothDirectionsCountsOnce() {
        Network network = tree(2, 10);
        for (Link link : new ArrayList<>(network.links))
            network.link(link.to(), link.from());
        network.place();
        assertAllPlaced(network);
        assertTrue(distance(network.at("HUB_000_SUB_003"), network.at("HUB_000")) <= StructuredPlacement.discRadius(10));
    }

    @Test
    void aNetworkOfTheSizeOfACountryIsPlacedAtOnce() {
        Network network = tree(60, 100);  // 6061 nodes
        assertTimeout(Duration.ofSeconds(3), network::place);
    }

    @Test
    void aNetworkWithoutNodesOfOneLinkIsPlacedToo() {
        // 6000 nodes with two links each: the number of steps is cut down, and the time with it
        Network ring = new Network();
        for (int i = 0; i < 6000; i++)
            ring.link("N" + i, "N" + ((i + 1) % 6000));
        assertTimeout(Duration.ofSeconds(6), ring::place);
        assertAllPlaced(ring);
    }

    @Test
    void twoNodesLinkedToEachOtherOnlyAreSideBySide() {
        Network network = tree(2, 5).link("ALONE_1", "ALONE_2");
        network.place();
        assertAllPlaced(network);
        double gap = distance(network.at("ALONE_1"), network.at("ALONE_2"));
        assertTrue(gap >= StructuredPlacement.SPACING && gap <= 2.5 * StructuredPlacement.LINK_LENGTH, "gap " + gap);
    }

    @Test
    void separateNetworksAreNotDrawnOnTopOfEachOther() {
        Network network = new Network();
        for (int l = 0; l < 50; l++) {
            network.link("LEFT_SUB_" + l, "LEFT");
            network.link("RIGHT_SUB_" + l, "RIGHT");
        }
        network.link("LEFT", "LEFT_CENTRE").link("LEFT_CENTRE", "LEFT_2").link("LEFT_2", "LEFT");
        network.link("RIGHT", "RIGHT_CENTRE").link("RIGHT_CENTRE", "RIGHT_2").link("RIGHT_2", "RIGHT");
        network.place();
        assertAllPlaced(network);
        assertTrue(distance(network.at("LEFT"), network.at("RIGHT")) >= 2 * StructuredPlacement.discRadius(50) * 0.99);
    }
}
