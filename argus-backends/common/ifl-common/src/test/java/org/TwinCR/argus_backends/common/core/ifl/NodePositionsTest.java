/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Map;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;

class NodePositionsTest {

    private static JsonNode json(String text) throws Exception {
        return new ObjectMapper().readTree(text.replace('\'', '"'));
    }

    /** The names of a network whose nodes carry a prefix before the code, and sometimes an ending after it. */
    private static final List<String> PREFIXED = List.of("RTU_ICCP_{code}", "RTU_ICCP_{code}*");

    private static GeoFeature at(String code, double longitude) {
        return new GeoFeature(code, longitude, 45.0);
    }

    private static GeoFeature onNode(String node, double longitude) {
        return new GeoFeature(node, null, longitude, 45.0);
    }

    // ---- the file ----

    @Test
    void aPositionIsReadWithTheCodeOfItsSubstation() throws Exception {
        NodePositions.Content content = NodePositions.read(json(
            "{'features': [{'properties': {'code_poste': 'S1', 'geo_point_poste': [48.5, 2.25]}}]}"));
        assertEquals(List.of(new GeoFeature(null, "S1", 2.25, 48.5)), content.features());
        assertTrue(content.names().isEmpty());  // No names in the file: the nodes are looked for as before
        assertEquals(0, content.skipped());
    }

    @Test
    void aPositionCanNameItsNode() throws Exception {
        NodePositions.Content content = NodePositions.read(json(
            "{'features': ["
            + "{'properties': {'ifl_node': 'ARP_1', 'geo_point_poste': [47.0, 1.5]}},"
            + "{'properties': {'ifl_node': 'RTU_S1', 'code_poste': 'S1', 'geo_point_poste': [48.5, 2.25]}}]}"));
        assertEquals(List.of(new GeoFeature("ARP_1", null, 1.5, 47.0), new GeoFeature("RTU_S1", "S1", 2.25, 48.5)),
            content.features());
    }

    @Test
    void theFileCanGiveTheNamesOfTheNodes() throws Exception {
        NodePositions.Content content = NodePositions.read(json(
            "{'ifl_node_names': ['{code}', 'SUB_{code}*'], 'features': []}"));
        assertEquals(List.of("{code}", "SUB_{code}*"), content.names());
    }

    @Test
    void anEntryWithoutANameOrWithoutAPositionIsLeftOutAndCounted() throws Exception {
        NodePositions.Content content = NodePositions.read(json(
            "{'features': ["
            + "{'properties': {'geo_point_poste': [48.5, 2.25]}},"
            + "{'properties': {'code_poste': 'S1'}},"
            + "{'properties': {'code_poste': 'S2', 'geo_point_poste': [48.5]}},"
            + "{'properties': {'code_poste': 'S3', 'geo_point_poste': ['north', 'east']}},"
            + "{'properties': {'code_poste': null, 'geo_point_poste': [48.5, 2.25]}},"
            + "{},"
            + "{'properties': {'code_poste': 'S4', 'geo_point_poste': [44.0, 5.0]}}]}"));
        assertEquals(List.of(new GeoFeature(null, "S4", 5.0, 44.0)), content.features());
        assertEquals(6, content.skipped());
    }

    @Test
    void aPositionWrittenAsTextOrWithAThirdValueIsReadAsItWas() throws Exception {
        NodePositions.Content content = NodePositions.read(json(
            "{'features': ["
            + "{'properties': {'code_poste': 'S1', 'geo_point_poste': ['48.5', '2.25']}},"
            + "{'properties': {'code_poste': 'S2', 'geo_point_poste': [44.0, 5.0, 120]}}]}"));
        assertEquals(List.of(new GeoFeature(null, "S1", 2.25, 48.5), new GeoFeature(null, "S2", 5.0, 44.0)),
            content.features());
        assertEquals(0, content.skipped());
    }

    @Test
    void aFileIsReadFromItsPath(@TempDir Path folder) throws Exception {
        Path file = folder.resolve("positions.json");
        Files.writeString(file, "{\"ifl_node_names\": [\"{code}\"], \"features\": "
            + "[{\"properties\": {\"code_poste\": \"S1\", \"geo_point_poste\": [48.5, 2.25]}}]}");
        NodePositions.Content content = NodePositions.readFile(file);
        assertEquals(List.of(new GeoFeature(null, "S1", 2.25, 48.5)), content.features());
        assertEquals(List.of("{code}"), content.names());
    }

    @Test
    void aFileThatCannotBeUsedIsRefusedWithItsPathAndTheReason(@TempDir Path folder) throws Exception {
        Path names = folder.resolve("names.json");
        Files.writeString(names, "{\"ifl_node_names\": [\"RTU_\"], \"features\": []}");
        RuntimeException error = assertThrows(RuntimeException.class, () -> NodePositions.readFile(names));
        assertTrue(error.getMessage().contains("names.json"), error.getMessage());
        assertTrue(error.getMessage().contains("ifl_node_names"), error.getMessage());
        Path broken = folder.resolve("broken.json");
        Files.writeString(broken, "{\"features\": [");
        error = assertThrows(RuntimeException.class, () -> NodePositions.readFile(broken));
        assertTrue(error.getMessage().contains("broken.json"), error.getMessage());
        assertThrows(RuntimeException.class, () -> NodePositions.readFile(folder.resolve("absent.json")));
    }

    @Test
    void aFileWithoutEntriesGivesNoPosition() throws Exception {
        NodePositions.Content content = NodePositions.read(json("{}"));
        assertTrue(content.features().isEmpty());
        assertEquals(0, content.skipped());
    }

    @Test
    void aNameOfNodesWithoutTheCodeIsRefused() throws Exception {
        IllegalArgumentException error = assertThrows(IllegalArgumentException.class,
            () -> NodePositions.read(json("{'ifl_node_names': ['RTU_'], 'features': []}")));
        assertTrue(error.getMessage().contains("ifl_node_names"), error.getMessage());
        assertTrue(error.getMessage().contains("{code}"), error.getMessage());
        assertThrows(IllegalArgumentException.class,
            () -> NodePositions.read(json("{'ifl_node_names': '{code}', 'features': []}")));
        assertThrows(IllegalArgumentException.class,
            () -> NodePositions.read(json("{'ifl_node_names': [], 'features': []}")));
        assertThrows(IllegalArgumentException.class,
            () -> NodePositions.read(json("{'ifl_node_names': [12], 'features': []}")));
    }

    // ---- the nodes ----

    @Test
    void aPositionGoesToTheNodeNamedAsItsCode() {
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("S1", "S2", "SCADA"), List.of(at("S1", 1.0), at("S2", 2.0), at("S9", 9.0)),
            List.of("{code}"));
        assertEquals(Map.of("S1", at("S1", 1.0), "S2", at("S2", 2.0)), placed);
    }

    @Test
    void theNamesOfTheFileAreFollowed() {
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("GW_S1_A", "RTU_ICCP_S1", "S2"), List.of(at("S1", 1.0), at("S2", 2.0)),
            List.of("GW_{code}_A"));
        assertEquals(Map.of("GW_S1_A", at("S1", 1.0)), placed);
    }

    @Test
    void aNodeNamedByThePositionTakesItWhateverTheNames() {
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("ARP_1", "S1"), List.of(at("S1", 1.0), onNode("ARP_1", 3.0), onNode("ABSENT", 4.0)),
            List.of("RTU_{code}"));
        assertEquals(Map.of("ARP_1", onNode("ARP_1", 3.0)), placed);
    }

    @Test
    void aNodeNamedByAPositionIsNotTakenByTheCodeOfAnother() {
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("S1"), List.of(at("S1", 1.0), onNode("S1", 3.0)), List.of("{code}"));
        assertEquals(Map.of("S1", onNode("S1", 3.0)), placed);
    }

    @Test
    void anEntryThatNamesItsNodeLeavesTheCodeToTheEntriesWithoutANode() {
        // 'S1' is given twice, once for the node 'X': the node of the code keeps the entry that names no node
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("S1", "X"), List.of(at("S1", 1.0), new GeoFeature("X", "S1", 2.0, 45.0)), List.of("{code}"));
        assertEquals(Map.of("S1", at("S1", 1.0), "X", new GeoFeature("X", "S1", 2.0, 45.0)), placed);
        // And the code is not tried when the node named is not in the network
        assertTrue(NodePositions.ofNodes(List.of("S1"), List.of(new GeoFeature("ABSENT", "S1", 2.0, 45.0)),
            List.of("{code}")).isEmpty());
    }

    @Test
    void anEarlierNameComesFirstForAllThePositions() {
        // 'A' would take RTU_ICCP_AB by the name that ends with a star: the exact name of 'AB' comes before
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("RTU_ICCP_AB", "RTU_ICCP_A_1"), List.of(at("A", 1.0), at("AB", 2.0)),
            PREFIXED);
        assertEquals(Map.of("RTU_ICCP_AB", at("AB", 2.0), "RTU_ICCP_A_1", at("A", 1.0)), placed);
    }

    @Test
    void aNameEndingWithAStarTakesTheFirstNodeInTheOrderOfTheNames() {
        Map<String, GeoFeature> forward = NodePositions.ofNodes(
            List.of("RTU_ICCP_S1_P104_M_2", "RTU_ICCP_S1_P104_M_1", "RTU_ICCP_S2"), List.of(at("S1", 1.0)),
            PREFIXED);
        Map<String, GeoFeature> backward = NodePositions.ofNodes(
            List.of("RTU_ICCP_S2", "RTU_ICCP_S1_P104_M_1", "RTU_ICCP_S1_P104_M_2"), List.of(at("S1", 1.0)),
            PREFIXED);
        assertEquals(Map.of("RTU_ICCP_S1_P104_M_1", at("S1", 1.0)), forward);
        assertEquals(forward, backward);
    }

    @Test
    void aPositionGoesToOneNode() {
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("S1", "RTU_ICCP_S1"), List.of(at("S1", 1.0)), List.of("{code}", "RTU_ICCP_{code}"));
        assertEquals(Map.of("S1", at("S1", 1.0)), placed);
    }

    @Test
    void whenACodeOrANodeIsGivenMoreThanOnceItsLastEntryCounts() {
        // The second entry of 'S1' replaces the first: it does not go on to another node that starts with the name
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("RTU_ICCP_S1", "RTU_ICCP_S1_B", "ARP_1"),
            List.of(at("S1", 1.0), onNode("ARP_1", 3.0), at("S1", 2.0), onNode("ARP_1", 4.0)),
            PREFIXED);
        assertEquals(Map.of("RTU_ICCP_S1", at("S1", 2.0), "ARP_1", onNode("ARP_1", 4.0)), placed);
    }

    @Test
    void underANameEndingWithAStarTheLongestCodeComesFirst() {
        // 'A' comes first in the file and its name with a star covers the node of 'AC': 'AC' takes it all the same
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("RTU_ICCP_AC_P104_M_1"), List.of(at("A", 1.0), at("AC", 2.0)), PREFIXED);
        assertEquals(Map.of("RTU_ICCP_AC_P104_M_1", at("AC", 2.0)), placed);
    }

    @Test
    void withoutNamesOnlyTheNodesNamedByAnEntryArePlaced() {
        // The codes are then left to the layout, which looks for their nodes as it did before the names existed
        Map<String, GeoFeature> placed = NodePositions.ofNodes(
            List.of("S1", "RTU_ICCP_S1", "ARP_1"), List.of(at("S1", 1.0), onNode("ARP_1", 3.0)), List.of());
        assertEquals(Map.of("ARP_1", onNode("ARP_1", 3.0)), placed);
    }
}
