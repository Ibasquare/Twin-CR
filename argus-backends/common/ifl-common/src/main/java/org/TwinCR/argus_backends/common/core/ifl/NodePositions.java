/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;

/**
 * The geographical positions of the nodes of the diagram, from the positions file of the run
 * ({@code input_files.geo_data}).
 *
 * <p>An entry of the file is a position with the code of a substation ({@code code_poste}), with the name of a
 * node of the diagram ({@code ifl_node}), or with both, the code being then for the map of the grid only. A node
 * named by an entry takes its position. The file can
 * also give the names under which the node of a substation is looked for ({@code ifl_node_names}), tried in their
 * order: {@code {code}} stands for the code, and a {@code *} at the end for any ending. A network whose nodes carry
 * the codes of its substations gives {@code ["{code}"]}.
 *
 * <p>With these names a position goes to one node and a node takes one position; of the entries of one node or of
 * one code, the last counts. Under a name with a star the longest codes come first, so that a code does not take
 * the node of a longer code it begins, and the first node in the order of the character codes of the names is
 * taken. The result depends on
 * the names of the nodes and on the order of the entries only, not on the order in which the nodes are given.
 *
 * <p>A file without {@code ifl_node_names} leaves its codes to the layout, which looks for their nodes as it did
 * before these names existed (see InformationFlowModelLayout): the diagram of such a file does not change.
 */
final class NodePositions {
    static final String NAMES_KEY = "ifl_node_names";
    static final String CODE = "{code}";
    /** What the file holds: its positions, the names of the nodes (none if it gives none), the entries left out. */
    record Content(List<GeoFeature> features, List<String> names, int skipped) {}

    private NodePositions() {}

    /** Reads the file at a path. A file that cannot be read or used is refused with its path and the reason. */
    static Content readFile(Path path) {
        try {
            return read(new ObjectMapper().readTree(Files.readString(path)));
        } catch (IOException | IllegalArgumentException e) {
            throw new RuntimeException("Failed to load geo data: " + path + ": " + e.getMessage(), e);
        }
    }

    /** Reads the file. An entry without a name or without a position is left out and counted. */
    static Content read(JsonNode root) {
        List<GeoFeature> features = new ArrayList<>();
        int skipped = 0;
        for (JsonNode feature : root.path("features")) {
            JsonNode properties = feature.path("properties");
            String node = text(properties.path("ifl_node"));
            String code = text(properties.path("code_poste"));
            JsonNode point = properties.path("geo_point_poste");  // [latitude, longitude]
            Double latitude = number(point.path(0));
            Double longitude = number(point.path(1));
            if ((node == null && code == null) || latitude == null || longitude == null) {
                skipped++;
                continue;
            }
            features.add(new GeoFeature(node, code, longitude, latitude));
        }
        return new Content(features, names(root.path(NAMES_KEY)), skipped);
    }

    // A number, also when it is written as text
    private static Double number(JsonNode value) {
        if (value.isNumber())
            return value.asDouble();
        if (value.isTextual()) {
            try {
                return Double.valueOf(value.asText().trim());
            } catch (NumberFormatException e) {
                return null;
            }
        }
        return null;
    }

    private static String text(JsonNode value) {
        if (value.isMissingNode() || value.isNull() || value.isContainerNode())
            return null;
        String text = value.asText();
        return text.isEmpty() ? null : text;
    }

    private static List<String> names(JsonNode value) {
        if (value.isMissingNode() || value.isNull())
            return List.of();
        String expected = "'" + NAMES_KEY + "' of the positions file must be a list of names that contain " + CODE
            + ", for instance [\"" + CODE + "\", \"RTU_" + CODE + "\"]";
        if (!value.isArray() || value.isEmpty())
            throw new IllegalArgumentException(expected);
        List<String> names = new ArrayList<>();
        for (JsonNode name : value) {
            if (!name.isTextual() || !name.asText().contains(CODE))
                throw new IllegalArgumentException(expected + ": found " + name);
            names.add(name.asText());
        }
        return List.copyOf(names);
    }

    /**
     * The position of each node that has one, by the name of the node. Without names, only the nodes named by an
     * entry are placed.
     */
    static Map<String, GeoFeature> ofNodes(Collection<String> nodeIds, List<GeoFeature> features, List<String> names) {
        // A node or a code given more than once: its last entry counts
        Map<String, GeoFeature> byNode = new LinkedHashMap<>();
        Map<String, GeoFeature> lastOfCode = new LinkedHashMap<>();
        for (GeoFeature feature : features) {
            if (feature.node() != null)
                byNode.put(feature.node(), feature);
            else
                lastOfCode.put(feature.codePoste(), feature);
        }
        TreeSet<String> free = new TreeSet<>(nodeIds);
        Map<String, GeoFeature> placed = new LinkedHashMap<>();
        for (GeoFeature feature : byNode.values()) {
            if (free.remove(feature.node()))
                placed.put(feature.node(), feature);
        }
        List<GeoFeature> byCode = new ArrayList<>(lastOfCode.values());
        for (String name : names) {
            boolean anyEnding = name.endsWith("*");
            String pattern = anyEnding ? name.substring(0, name.length() - 1) : name;
            List<GeoFeature> left = new ArrayList<>();
            List<GeoFeature> ordered = byCode;
            if (anyEnding) {  // The longest codes first, in the order of the file for the same length
                ordered = new ArrayList<>(byCode);
                ordered.sort(Comparator.comparingInt((GeoFeature feature) -> feature.codePoste().length()).reversed());
            }
            for (GeoFeature feature : ordered) {
                String wanted = pattern.replace(CODE, feature.codePoste());
                String node = wanted;
                if (anyEnding) {
                    node = free.ceiling(wanted);  // The first name from 'wanted' on: it starts with it, or none does
                    if (node == null || !node.startsWith(wanted))
                        node = wanted;
                }
                if (free.remove(node))
                    placed.put(node, feature);
                else
                    left.add(feature);
            }
            byCode = left;
        }
        return placed;
    }
}
