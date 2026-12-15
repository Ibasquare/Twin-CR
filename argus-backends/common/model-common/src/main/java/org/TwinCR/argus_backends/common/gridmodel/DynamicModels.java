/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.gridmodel;

import org.TwinCR.argus_backends.common.core.util.FileLoader;

import javax.xml.stream.XMLInputFactory;
import javax.xml.stream.XMLStreamConstants;
import javax.xml.stream.XMLStreamException;
import javax.xml.stream.XMLStreamReader;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.function.Function;

/**
 * Dynamic models of the Dynawo .dyd files (blackBoxModel) and their connections (macroConnect and connect), e.g. the
 * generators synchronized by the DYNModelOmegaRef.
 */
public final class DynamicModels {
    public static final String NETWORK = "NETWORK";
    public static final String CONNECTED_PREFIX = "connected_";

    public record Model(String id, String lib, String staticId) {}

    /** A connected element: a dynamic model (with its static id, if any), or a network element (model NETWORK) */
    public record Connection(String model, String lib, String staticId) {}

    /** An element as shown in the tables: its id in the table of the given type (network component type or model library) */
    public record Element(String type, String id) {}

    /** A dynamic model related to a network element: its own model, or a model connected to it (e.g. the OmegaRef) */
    public record RelatedModel(String model, String lib, boolean own) {}

    private record Neighbor(String model, String name) {}

    private final Map<String, Model> modelsById = new HashMap<>();
    private final Map<String, List<Model>> modelsByLib = new TreeMap<>();
    private final Map<String, Set<Neighbor>> neighbors = new HashMap<>();
    private final Map<String, List<Model>> modelsByStaticId = new HashMap<>();
    private final Map<String, Set<String>> modelsByNetworkName = new HashMap<>();  // Models connected to a network element

    private static XMLInputFactory xmlInputFactory() {
        XMLInputFactory factory = XMLInputFactory.newFactory();
        factory.setProperty(XMLInputFactory.SUPPORT_DTD, false);
        return factory;
    }

    /** The .dyd files of a Dynawo jobs file, as written in it (relative to the jobs file) */
    public static List<String> dydFiles(Path jobFile) {
        List<String> dydFiles = new ArrayList<>();
        try (InputStream is = FileLoader.open(jobFile)) {
            XMLStreamReader reader = xmlInputFactory().createXMLStreamReader(is);
            while (reader.hasNext()) {
                if (reader.next() == XMLStreamConstants.START_ELEMENT && "dynModels".equals(reader.getLocalName())) {
                    dydFiles.add(reader.getAttributeValue(null, "dydFile"));
                }
            }
            reader.close();
        } catch (IOException | XMLStreamException e) {
            throw new IllegalStateException("Failed to read jobs file " + jobFile, e);
        }
        return dydFiles;
    }

    public static DynamicModels load(List<Path> dydFiles) {
        DynamicModels models = new DynamicModels();
        XMLInputFactory factory = xmlInputFactory();
        for (Path dydFile : dydFiles) {
            try (InputStream is = FileLoader.open(dydFile)) {
                XMLStreamReader reader = factory.createXMLStreamReader(is);
                while (reader.hasNext()) {
                    if (reader.next() == XMLStreamConstants.START_ELEMENT) {
                        models.read(reader);
                    }
                }
                reader.close();
            } catch (IOException | XMLStreamException e) {
                throw new IllegalStateException("Failed to read dyd file " + dydFile, e);
            }
        }
        return models;
    }

    private void read(XMLStreamReader reader) {
        switch (reader.getLocalName()) {
            case "blackBoxModel" -> {
                Model model = new Model(reader.getAttributeValue(null, "id"), reader.getAttributeValue(null, "lib"),
                                        reader.getAttributeValue(null, "staticId"));
                modelsById.put(model.id(), model);
                modelsByLib.computeIfAbsent(model.lib(), lib -> new ArrayList<>()).add(model);
                if (model.staticId() != null) {
                    modelsByStaticId.computeIfAbsent(model.staticId(), id -> new ArrayList<>()).add(model);
                }
            }
            case "macroConnect", "connect" -> {
                Neighbor side1 = new Neighbor(reader.getAttributeValue(null, "id1"), reader.getAttributeValue(null, "name1"));
                Neighbor side2 = new Neighbor(reader.getAttributeValue(null, "id2"), reader.getAttributeValue(null, "name2"));
                neighbors.computeIfAbsent(side1.model(), id -> new LinkedHashSet<>()).add(side2);
                neighbors.computeIfAbsent(side2.model(), id -> new LinkedHashSet<>()).add(side1);
                for (Neighbor[] pair : new Neighbor[][] {{side1, side2}, {side2, side1}}) {
                    if (NETWORK.equals(pair[0].model()) && pair[0].name() != null) {
                        modelsByNetworkName.computeIfAbsent(pair[0].name(), name -> new LinkedHashSet<>()).add(pair[1].model());
                    }
                }
            }
            default -> {}
        }
    }

    public Set<String> libraries() {
        return modelsByLib.keySet();
    }

    public List<Model> models(String lib) {
        return modelsByLib.getOrDefault(lib, List.of());
    }

    /**
     * The elements connected to a model. A network element without name (connect to a NETWORK variable) is skipped,
     * as its static id cannot be known
     */
    public List<Connection> connections(String modelId) {
        List<Connection> connections = new ArrayList<>();
        for (Neighbor neighbor : neighbors.getOrDefault(modelId, Set.of())) {
            if (NETWORK.equals(neighbor.model())) {
                if (neighbor.name() != null) {
                    connections.add(new Connection(NETWORK, null, neighbor.name()));
                }
            } else {
                Model model = modelsById.get(neighbor.model());
                connections.add(new Connection(neighbor.model(), model == null ? null : model.lib(), model == null ? null : model.staticId()));
            }
        }
        return connections;
    }

    /**
     * The elements connected to a model, as shown in the tables (the elements without a table are skipped): a static
     * element in the table of its network component type (staticType, null if none), else a dynamic model in the table
     * of its library
     */
    public List<Element> connectedElements(String modelId, Function<String, String> staticType) {
        Set<Element> elements = new LinkedHashSet<>();
        for (Connection connection : connections(modelId)) {
            String type = connection.staticId() == null ? null : staticType.apply(connection.staticId());
            if (type != null) {
                elements.add(new Element(type, connection.staticId()));
            } else if (connection.lib() != null) {
                elements.add(new Element(connection.lib(), connection.model()));
            }
        }
        return new ArrayList<>(elements);
    }

    /**
     * The dynamic models related to a network element: its own models (static id), then the models connected to them
     * or to the element itself (e.g. its OmegaRef, or the regulator of which it is the pilot point)
     */
    public List<RelatedModel> relatedModels(String staticId) {
        Map<String, RelatedModel> related = new LinkedHashMap<>();
        List<Model> own = modelsByStaticId.getOrDefault(staticId, List.of());
        own.forEach(model -> related.put(model.id(), new RelatedModel(model.id(), model.lib(), true)));
        List<String> connected = new ArrayList<>(modelsByNetworkName.getOrDefault(staticId, Set.of()));
        own.forEach(model -> neighbors.getOrDefault(model.id(), Set.of()).forEach(neighbor -> connected.add(neighbor.model())));
        for (String modelId : connected) {
            Model model = modelsById.get(modelId);
            if (model != null) related.putIfAbsent(modelId, new RelatedModel(modelId, model.lib(), false));
        }
        return new ArrayList<>(related.values());
    }

    /**
     * One table per model library, in the format of the network tables, sorted by id: id, static_id, a
     * connected_<type> column per type of connected element (see connectedElements: its id if only one, else their
     * number), and a target_<kind> column (no value) per control kind
     */
    public Map<String, NetworkTableExtractor.NetworkTable> tables(Function<String, Set<String>> controlKinds,
                                                                 Function<String, String> staticType) {
        Map<String, NetworkTableExtractor.NetworkTable> tables = new LinkedHashMap<>();
        for (Map.Entry<String, List<Model>> entry : modelsByLib.entrySet()) {
            List<Model> models = entry.getValue().stream().sorted(Comparator.comparing(Model::id)).toList();
            Map<String, Map<String, List<String>>> connectedByModel = new HashMap<>();  // model -> type -> ids
            Set<String> types = new TreeSet<>();
            Set<String> kinds = new LinkedHashSet<>();
            for (Model model : models) {
                Map<String, List<String>> byType = new LinkedHashMap<>();
                connectedElements(model.id(), staticType)
                    .forEach(element -> byType.computeIfAbsent(element.type(), type -> new ArrayList<>()).add(element.id()));
                connectedByModel.put(model.id(), byType);
                types.addAll(byType.keySet());
                kinds.addAll(controlKinds.apply(model.id()));
            }

            List<String> columns = new ArrayList<>(List.of("id", "static_id"));
            types.forEach(type -> columns.add(CONNECTED_PREFIX + type));
            kinds.forEach(kind -> columns.add("target_" + kind));

            Map<String, Object[]> rows = new LinkedHashMap<>();
            for (Model model : models) {
                Object[] row = new Object[columns.size()];
                row[0] = model.id();
                row[1] = model.staticId();
                connectedByModel.get(model.id()).forEach((type, ids) ->
                    row[columns.indexOf(CONNECTED_PREFIX + type)] = ids.size() == 1 ? ids.get(0) : ids.size());
                rows.put(model.id(), row);
            }
            tables.put(entry.getKey(), new NetworkTableExtractor.NetworkTable(columns, rows));
        }
        return tables;
    }
}
