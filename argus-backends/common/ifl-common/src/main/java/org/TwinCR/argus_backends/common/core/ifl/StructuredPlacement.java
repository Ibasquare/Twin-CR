/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

import java.util.ArrayList;
import java.util.Collection;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Random;
import java.util.TreeSet;

/**
 * Placement of a large network from its structure.
 *
 * <p>A communication network of the size of a country is mostly made of nodes with one link (the substations)
 * around a few nodes with several (the concentrators and the centres). A force layout over all the nodes costs the
 * square of their number at each step and does not settle at that size. Here the nodes with several links are
 * placed first, by a force layout among themselves in which each one takes the room of the group it carries, and
 * the nodes with one link are then set around their neighbour, on a spiral that covers a disc evenly.
 *
 * <p>A node that already has a place (a geographical position) keeps it, and holds its neighbour near: a
 * concentrator without a position sits among its substations when they have one. The result depends on the network only,
 * not on the order in which its nodes and links are given.
 */
public final class StructuredPlacement {

    /** Distance between two neighbouring nodes of a group, in the units of the diagram. */
    public static final double SPACING = 8.0;

    private static final double GOLDEN_ANGLE = Math.PI * (3.0 - Math.sqrt(5.0));
    /** Room left between two groups, and length of a link between them beyond their own radii. */
    private static final double GROUP_GAP   = 2.0 * SPACING;
    static final double LINK_LENGTH = 4.0 * SPACING;

    private static final double CENTER_X = 600.0;
    private static final double CENTER_Y = 400.0;
    private static final int    ITERATIONS      = 300;
    private static final double SPRING_STRENGTH = 0.05;
    /** Pull of a node toward its fixed nodes with one link, at most: a spring for each, bounded to stay stable. */
    private static final double ANCHOR_STRENGTH_MAX = 0.5;
    private static final double CENTER_STRENGTH = 0.002;
    private static final double REPULSION       = 2000.0;
    private static final double DAMPING         = 0.85;
    /**
     * Pairs of nodes examined over all the steps, to which the number of steps is cut on a network with many nodes
     * of several links. A minimum of steps is kept: beyond about 3900 such nodes the time grows again with the
     * square of their number.
     */
    private static final double PAIR_BUDGET = 150e6;

    private StructuredPlacement() {}

    /** Radius of the disc that the given number of nodes with one link takes around their neighbour. */
    public static double discRadius(int leaves) {
        return leaves == 0 ? 0.0 : SPACING * Math.sqrt(leaves + 1.5);
    }

    /** Gives a place to every node that is not fixed. */
    public static void place(Collection<Node> nodes, Collection<Link> links) {
        List<Node> all = new ArrayList<>(nodes);
        all.sort(Comparator.comparing(n -> n.id));
        int n = all.size();
        Map<String, Integer> indexOf = new HashMap<>();
        for (int i = 0; i < n; i++) indexOf.put(all.get(i).id, i);

        // Distinct neighbours, in the order of the names
        List<TreeSet<Integer>> neighbours = new ArrayList<>(n);
        for (int i = 0; i < n; i++) neighbours.add(new TreeSet<>());
        for (Link link : links) {
            Integer a = indexOf.get(link.from());
            Integer b = indexOf.get(link.to());
            if (a == null || b == null || a.equals(b)) continue;
            neighbours.get(a).add(b);
            neighbours.get(b).add(a);
        }

        // A node with one link belongs to the group of its neighbour, unless that neighbour has one link too:
        // two nodes linked to each other only are placed like the nodes with several links.
        int[] carrier = new int[n];
        for (int i = 0; i < n; i++) {
            carrier[i] = -1;
            if (neighbours.get(i).size() != 1) continue;
            int other = neighbours.get(i).first();
            if (neighbours.get(other).size() > 1) carrier[i] = other;
        }

        // The groups: for each carrier, its free nodes with one link
        List<List<Integer>> group = new ArrayList<>(n);
        for (int i = 0; i < n; i++) group.add(new ArrayList<>());
        List<Integer> carriers = new ArrayList<>();
        for (int i = 0; i < n; i++) {
            if (carrier[i] < 0) carriers.add(i);
            else if (!all.get(i).fixed) group.get(carrier[i]).add(i);
        }

        placeCarriers(all, neighbours, carriers, group);

        for (int c : carriers) {
            Node centre = all.get(c);
            List<Integer> members = group.get(c);
            for (int k = 0; k < members.size(); k++) {
                Node leaf = all.get(members.get(k));
                double radius = SPACING * Math.sqrt(k + 1.5);
                double angle = k * GOLDEN_ANGLE;
                leaf.x = centre.x + radius * Math.cos(angle);
                leaf.y = centre.y + radius * Math.sin(angle);
            }
        }
        // A fixed node with one link whose neighbour is free was not a carrier: nothing to do, it has its place.
    }

    /** Force layout among the nodes that carry a group or have several links; each takes the room of its group. */
    private static void placeCarriers(List<Node> all, List<TreeSet<Integer>> neighbours, List<Integer> carriers,
                                      List<List<Integer>> group) {
        int count = carriers.size();
        if (count == 0) return;
        Node[] node = new Node[count];
        double[] room = new double[count];
        Map<Integer, Integer> slot = new HashMap<>();
        for (int i = 0; i < count; i++) {
            node[i] = all.get(carriers.get(i));
            room[i] = discRadius(group.get(carriers.get(i)).size());
            slot.put(carriers.get(i), i);
        }
        List<int[]> springs = new ArrayList<>();
        for (int i = 0; i < count; i++) {
            for (int other : neighbours.get(carriers.get(i))) {
                Integer j = slot.get(other);
                if (j != null && j > i) springs.add(new int[] {i, j});
            }
        }

        // Start: among the fixed neighbours when there are some, else anywhere on the canvas
        Random rng = new Random(42);
        boolean anyFree = false;
        // What holds a free node: the middle of its fixed nodes with one link, and how many they are
        double[] anchorX = new double[count];
        double[] anchorY = new double[count];
        double[] anchorPull = new double[count];
        for (int i = 0; i < count; i++) {
            double jitterX = (rng.nextDouble() - 0.5) * 2.0 * SPACING;
            double jitterY = (rng.nextDouble() - 0.5) * 2.0 * SPACING;
            double anywhereX = 50.0 + rng.nextDouble() * 1100.0;
            double anywhereY = 50.0 + rng.nextDouble() * 700.0;
            if (node[i].fixed) continue;
            anyFree = true;
            double sumX = 0.0, sumY = 0.0;
            int fixedNeighbours = 0;
            double leafX = 0.0, leafY = 0.0;
            int fixedLeaves = 0;
            for (int other : neighbours.get(carriers.get(i))) {
                Node neighbour = all.get(other);
                if (neighbour.fixed) {
                    sumX += neighbour.x;
                    sumY += neighbour.y;
                    fixedNeighbours++;
                    if (!slot.containsKey(other)) {
                        leafX += neighbour.x;
                        leafY += neighbour.y;
                        fixedLeaves++;
                    }
                }
            }
            if (fixedLeaves > 0) {
                anchorX[i] = leafX / fixedLeaves;
                anchorY[i] = leafY / fixedLeaves;
                anchorPull[i] = Math.min(ANCHOR_STRENGTH_MAX, fixedLeaves * SPRING_STRENGTH);
            }
            node[i].x = fixedNeighbours > 0 ? sumX / fixedNeighbours + jitterX : anywhereX;
            node[i].y = fixedNeighbours > 0 ? sumY / fixedNeighbours + jitterY : anywhereY;
        }
        if (!anyFree) return;

        double pairs = Math.max(1.0, count * (count - 1) / 2.0);
        int iterations = (int) Math.max(10, Math.min(ITERATIONS, PAIR_BUDGET / 2.0 / pairs));
        int settling   = (int) Math.max(5, Math.min(400, PAIR_BUDGET / 2.0 / pairs));

        double[] vx = new double[count];
        double[] vy = new double[count];
        double[] fx = new double[count];
        double[] fy = new double[count];
        for (int iteration = 0; iteration < iterations; iteration++) {
            java.util.Arrays.fill(fx, 0.0);
            java.util.Arrays.fill(fy, 0.0);
            for (int i = 0; i < count; i++) {
                for (int j = i + 1; j < count; j++) {
                    if (node[i].fixed && node[j].fixed) continue;
                    double dx = node[i].x - node[j].x;
                    double dy = node[i].y - node[j].y;
                    double distance = Math.max(Math.sqrt(dx * dx + dy * dy), 1.0);
                    double force = REPULSION / (distance * distance);
                    fx[i] += dx / distance * force;
                    fy[i] += dy / distance * force;
                    fx[j] -= dx / distance * force;
                    fy[j] -= dy / distance * force;
                }
            }
            for (int[] spring : springs) {
                int i = spring[0], j = spring[1];
                double dx = node[j].x - node[i].x;
                double dy = node[j].y - node[i].y;
                double distance = Math.max(Math.sqrt(dx * dx + dy * dy), 1.0);
                double force = (distance - (room[i] + room[j] + LINK_LENGTH)) * SPRING_STRENGTH;
                fx[i] += dx / distance * force;
                fy[i] += dy / distance * force;
                fx[j] -= dx / distance * force;
                fy[j] -= dy / distance * force;
            }
            double maxStep = 60.0 - 55.0 * iteration / iterations;
            for (int i = 0; i < count; i++) {
                if (node[i].fixed) continue;
                fx[i] += (CENTER_X - node[i].x) * CENTER_STRENGTH + (anchorX[i] - node[i].x) * anchorPull[i];
                fy[i] += (CENTER_Y - node[i].y) * CENTER_STRENGTH + (anchorY[i] - node[i].y) * anchorPull[i];
                vx[i] = (vx[i] + fx[i]) * DAMPING;
                vy[i] = (vy[i] + fy[i]) * DAMPING;
                double speed = Math.sqrt(vx[i] * vx[i] + vy[i] * vy[i]);
                if (speed > maxStep) {
                    vx[i] *= maxStep / speed;
                    vy[i] *= maxStep / speed;
                }
                node[i].x += vx[i];
                node[i].y += vy[i];
            }
            separate(node, room);
        }
        for (int pass = 0; pass < settling; pass++) {
            if (!separate(node, room)) break;
        }
    }

    /**
     * Moves apart the groups that overlap, two by two; a fixed node does not move. Returns whether any did.
     */
    private static boolean separate(Node[] node, double[] room) {
        boolean moved = false;
        for (int i = 0; i < node.length; i++) {
            for (int j = i + 1; j < node.length; j++) {
                if (node[i].fixed && node[j].fixed) continue;
                double wanted = room[i] + room[j] + GROUP_GAP;
                double dx = node[i].x - node[j].x;
                double dy = node[i].y - node[j].y;
                if (Math.abs(dx) >= wanted || Math.abs(dy) >= wanted) continue;
                double distance = Math.sqrt(dx * dx + dy * dy);
                if (distance >= wanted) continue;
                if (distance < 1e-6) {
                    // On top of each other: a direction that depends on the pair only
                    double angle = (i * 31 + j) * GOLDEN_ANGLE;
                    dx = Math.cos(angle);
                    dy = Math.sin(angle);
                    distance = 1.0;
                    wanted += 1.0;
                }
                double push = (wanted - distance) / distance * 1.0001;
                double shareI = node[i].fixed ? 0.0 : (node[j].fixed ? 1.0 : 0.5);
                double shareJ = node[j].fixed ? 0.0 : (node[i].fixed ? 1.0 : 0.5);
                node[i].x += dx * push * shareI;
                node[i].y += dy * push * shareI;
                node[j].x -= dx * push * shareJ;
                node[j].y -= dy * push * shareJ;
                moved = true;
            }
        }
        return moved;
    }
}
