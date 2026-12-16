/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.api;

import java.io.IOException;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.Base64;
import java.util.List;
import java.util.Optional;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;

import io.nats.client.Connection;
import io.nats.client.Message;

public class ClickhouseClient {
    private final Connection conn;
    private final HttpClient httpClient;
    private final ObjectMapper mapper = new ObjectMapper();

    private final String clickhouseUrl;
    private final String clickhouseUsername;
    private final String clickhousePassword;
    private final String appName;

    private String simulationName = null;

    public ClickhouseClient(Connection conn, String appName) {
        this.conn = conn;
        this.httpClient = HttpClient.newHttpClient();
        this.appName = appName;

        String host = getEnvOrDefault("CLICKHOUSE_HOST", "localhost");
        String port = getEnvOrDefault("CLICKHOUSE_PORT", "8123");

        this.clickhouseUrl = "http://" + host + ":" + port + "/";
        this.clickhouseUsername = getEnvOrDefault("CLICKHOUSE_USERNAME", "");
        this.clickhousePassword = getEnvOrDefault("CLICKHOUSE_PASSWORD", "");
    }

    private String getSimulationName() {
        if (simulationName != null) {
            return simulationName;
        }
        while (true) {
            try {
                simulationName = fetchSimulationName();
                return simulationName;
            } catch (Exception e) {
                try {
                    Thread.sleep(1000); // 1 second backoff
                } catch (InterruptedException ie) {
                    Thread.currentThread().interrupt();
                    return null; // exit cleanly if interrupted
                }
            }
        }
    }

    private void sqlProtection(String s) {
        // Basic SQL injection protection
        if (!s.matches("[A-Za-z0-9_.]+")) {
            throw new IllegalArgumentException("Invalid topic");
        }
    }

    private String performClickhouseRequest(String query) throws IOException, InterruptedException {
        HttpRequest.Builder builder = HttpRequest.newBuilder()
            .uri(URI.create(clickhouseUrl))
            .timeout(Duration.ofSeconds(10))
            .header("Content-Type", "text/plain; charset=UTF-8")
            .POST(HttpRequest.BodyPublishers.ofString(query));

        if (!clickhouseUsername.isEmpty()) {
            String auth = clickhouseUsername + ":" + clickhousePassword;
            String encoded = Base64.getEncoder().encodeToString(auth.getBytes(StandardCharsets.UTF_8));
            builder.header("Authorization", "Basic " + encoded);
        }

        HttpResponse<String> response = httpClient.send(builder.build(), HttpResponse.BodyHandlers.ofString());

        if (response.statusCode() != 200) {
            throw new RuntimeException("ClickHouse query failed: " + response.body());
        }

        JsonNode root = mapper.readTree(response.body());
        return mapper.writeValueAsString(root.get("data"));
    }

    private String buildFullTableName(String tableName) {
        String simName = getSimulationName();
        return "`" + simName + "`.`" + tableName + "`";
    }

    public String queryHistory(String topic, double minTime, double maxTime) throws IOException, InterruptedException {
        sqlProtection(topic);

        String tableName;
        String timeField;
        if (appName.equals("backend_GM")) {
            tableName = "ActualMeasurement";
            timeField = "time";
        } else if (appName.equals("backend_SCADA")) {
            tableName = "MeasurementReceived";
            timeField = "time_received";
        } else {
            throw new IllegalArgumentException("appName should be backend_GM or backend_SCADA");
        }
        String fullTableName = buildFullTableName(tableName);

        String topicFilter = "topic='" + topic + "'";
        String query =
            "SELECT id, v AS value, t AS " + timeField + " FROM (" +
                // Latest value in [0, minTime) (timestamped at minTime). Avoid losing data that is only published on change
                "SELECT id, argMax(value, " + timeField + ") AS v, toFloat64(" + minTime + ") AS t FROM " + fullTableName + " " +
                "WHERE " + topicFilter + " AND " + timeField + " < " + minTime + " GROUP BY id " +
                "UNION ALL " +
                // All values in [minTime, maxTime]
                "SELECT id, value AS v, " + timeField + " AS t FROM " + fullTableName + " " +
                "WHERE " + topicFilter + " AND " + timeField + " >= " + minTime + " AND " + timeField + " < " + maxTime +
            ") ORDER BY " + timeField + " FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryLatestActualMeasurements(Optional<String> topic) throws IOException, InterruptedException {
        if (topic.isPresent()) {
            sqlProtection(topic.get());
        }

        if (!appName.equals("backend_GM")) {
            throw new IllegalArgumentException("Only backend_GM can fetch ActualMeasurement");
        }
        String fullTableName = buildFullTableName("Latest_ActualMeasurement");

        String query =
                "SELECT id, value, time FROM " + fullTableName + " FINAL ";
        if (topic.isPresent()) {
            query += "WHERE topic='" + topic.get() + "' ";
        }
        query += "FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryLatestMeasurementsReceived(String destination, String topic) throws IOException, InterruptedException {
        sqlProtection(destination);
        sqlProtection(topic);

        String fullTableName = buildFullTableName("Latest_MeasurementReceived");

        String query =
                "SELECT id, value, time_sent, time_received FROM " + fullTableName + " FINAL " +
                "WHERE destination='" + destination + "' AND topic='" + topic + "' FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryDynawoConstraints(double minTime, double maxTime) throws IOException, InterruptedException {
        String fullTableName = buildFullTableName("DynawoConstraintEvent");

        String query =
                "SELECT description, modelName, time, eventType FROM " + fullTableName + " " +
                "WHERE time >= " + minTime + " " +
                "AND time < " + maxTime + " " +
                "ORDER BY time FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryDynawoTimeline(double minTime, double maxTime) throws IOException, InterruptedException {
        String fullTableName = buildFullTableName("DynawoTimelineEvent");

        String query =
                "SELECT time, modelName, message FROM " + fullTableName + " " +
                "WHERE time >= " + minTime + " " +
                "AND time < " + maxTime + " " +
                "ORDER BY time FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryScadaCommands(double minTime, double maxTime) throws IOException, InterruptedException {
        String fullTableName = buildFullTableName("SCADACommand");

        String query =
                "SELECT time, command, command_source FROM " + fullTableName + " " +
                "WHERE time >= " + minTime + " " +
                "AND time < " + maxTime + " " +
                "ORDER BY time FORMAT JSON";

        return performClickhouseRequest(query);
    }

    public String queryGmCommands(double minTime, double maxTime) throws IOException, InterruptedException {
        String fullTableName = buildFullTableName("GameMasterCommand");

        String query =
                "SELECT time, command, command_source FROM " + fullTableName + " " +
                "WHERE time >= " + minTime + " " +
                "AND time < " + maxTime + " " +
                "ORDER BY time FORMAT JSON";

        return performClickhouseRequest(query);
    }

    private String fetchSimulationName() throws Exception {
        ObjectNode request = mapper.createObjectNode();
        request.put("command", "get_simulation_name");

        Message response = conn.request(
                "GameMasterControl." + appName,
                mapper.writeValueAsBytes(request),
                Duration.ofSeconds(2)
        );

        if (response == null) {
            throw new RuntimeException("No response from Orchestrator");
        }

        JsonNode node = mapper.readTree(response.getData());
        if (!"OK".equals(node.get("status").asText())) {
            throw new RuntimeException("Simulation name request failed");
        }

        return node.get("reply").asText();
    }

    private static String getEnvOrDefault(String key, String defaultValue) {
        String value = System.getenv(key);
        return value != null ? value : defaultValue;
    }

    public void createEstimatedValuesTableIfNotExists() throws IOException, InterruptedException {
        String fullTableName = buildFullTableName("EstimatedValues");
        String query =
            "CREATE TABLE IF NOT EXISTS " + fullTableName + " (" +
            "    equipmentId String," +
            "    kind        String," +
            "    side        Nullable(String)," +
            "    value       Float64," +
            "    time        Float64," +
            "    topic       String" +
            ") ENGINE = MergeTree()" +
            " ORDER BY time";
        performClickhouseRequest(query);
    }

    public void insertEstimatedValues(List<EstimatedValue> rows) throws IOException, InterruptedException {
        if (rows.isEmpty()) return;
        createEstimatedValuesTableIfNotExists();

        String fullTableName = buildFullTableName("EstimatedValues");

        StringBuilder sb = new StringBuilder();
        sb.append("INSERT INTO ").append(fullTableName)
        .append(" (equipmentId, kind, side, value, time, topic) FORMAT JSONEachRow\n");

        for (EstimatedValue row : rows) {
            sb.append("{")
            .append("\"equipmentId\":\"").append(row.equipmentId()).append("\",")
            .append("\"kind\":\"").append(row.kind()).append("\",")
            .append("\"side\":").append(row.side().map(s -> "\"" + s + "\"").orElse("null")).append(",")
            .append("\"value\":").append(row.value()).append(",")
            .append("\"time\":").append(row.time()).append(",")
            .append("\"topic\":\"").append(row.topic()).append("\"")
            .append("}\n");
        }

        performClickhouseRequest(sb.toString());
    }

    public String queryEstimatedValues(Optional<String> topic, double minTime, double maxTime) throws IOException, InterruptedException {
        createEstimatedValuesTableIfNotExists();
        if (topic.isPresent()) {
            sqlProtection(topic.get());
        }

        String fullTableName = buildFullTableName("EstimatedValues");

        String query = "SELECT equipmentId, kind, side, value, time, topic FROM " + fullTableName + " WHERE ";
        if (topic.isPresent()) {
            query += "topic='" + topic.get() + "' AND ";
        }
        query += "time >= " + minTime + " AND time < " + maxTime + " ORDER BY time FORMAT JSON";

        return performClickhouseRequest(query);
    }
    /** Largest number of sources of one {@link #queryReceived} call, and bounds of its window in simulated seconds. */
    public static final int RECEIVED_MAX_SOURCES = 20;
    public static final int RECEIVED_MIN_SPAN = 10;
    public static final int RECEIVED_MAX_SPAN = 120;

    /** A name as a ClickHouse string literal. Control characters are refused; quote and backslash are escaped. */
    static String sqlString(String s) {
        for (int i = 0; i < s.length(); i++) {
            if (Character.isISOControl(s.charAt(i))) {
                throw new IllegalArgumentException("Invalid name");
            }
        }
        return "'" + s.replace("\\", "\\\\").replace("'", "\\'") + "'";
    }

    private JsonNode requestClickhouseData(String query) throws IOException, InterruptedException {
        return mapper.readTree(performClickhouseRequest(query));
    }

    /**
     * What the destinations received from the given sources (topics of measurements) over the last
     * {@code spanSeconds} simulated seconds, per second of emission: messages sent, messages received so far,
     * messages received with another value or validity than sent, and the largest transit delay.
     *
     * Both tables are sorted by topic then time, so the cost follows the traffic of the sources asked for, not
     * the size of the session: the caller bounds the sources and the window.
     *
     * Reply: {"time": t, "from": a, "to": b, "sources": [{"source", "destination",
     *         "seconds": [[second, sent, received, changed, max_delay], ...]}]}; "time" is null before the first
     * time step of the session.
     */
    public String queryReceived(List<String> sources, int spanSeconds) throws IOException, InterruptedException {
        if (sources.isEmpty() || sources.size() > RECEIVED_MAX_SOURCES) {
            throw new IllegalArgumentException("Between 1 and " + RECEIVED_MAX_SOURCES + " sources");
        }
        int span = Math.max(RECEIVED_MIN_SPAN, Math.min(RECEIVED_MAX_SPAN, spanSeconds));
        StringBuilder names = new StringBuilder();
        for (String source : sources) {
            if (names.length() > 0) names.append(", ");
            names.append(sqlString(source));
        }

        // This reading is repeated by a client: without a session it fails at once, where the other queries wait
        if (simulationName == null) {
            try {
                simulationName = fetchSimulationName();
            } catch (Exception e) {
                throw new IOException("No simulation to read: " + e.getMessage());
            }
        }

        ObjectNode reply = mapper.createObjectNode();
        var list = reply.putArray("sources");
        JsonNode clock = requestClickhouseData(
            "SELECT max(value) AS now, count() AS steps FROM " + buildFullTableName("TimeUpdate") + " FORMAT JSON");
        if (clock.isEmpty() || clock.get(0).get("steps").asLong() == 0) {
            reply.putNull("time");
            return mapper.writeValueAsString(reply);
        }
        double now = clock.get(0).get("now").asDouble();
        long to = (long) Math.floor(now) + 1;
        long from = Math.max(0, to - span);
        reply.put("time", now);
        reply.put("from", from);
        reply.put("to", to);

        String window = "time_sent >= " + from + " AND time_sent < " + to;
        String query =
            "SELECT topic, destination, sec, " +
                "toUInt32(countIf(n_sent > 0)) AS sent, " +
                "toUInt32(countIf(n_recv > 0)) AS received, " +
                // Two values that are not numbers are the same value: a comparison alone would call them different
                "toUInt32(countIf(n_sent > 0 AND n_recv > 0 AND (q_recv != q_sent " +
                    "OR NOT (v_recv = v_sent OR (isNaN(v_recv) AND isNaN(v_sent)))))) AS changed, " +
                "maxIf(delay, n_recv > 0) AS max_delay " +
            "FROM (" +
                // One row per message: a message is known by its identifier and its time of emission
                "SELECT topic, destination, id, time_sent, toInt32(floor(time_sent)) AS sec, " +
                    "countIf(src = 0) AS n_sent, countIf(src = 1) AS n_recv, " +
                    "anyIf(value, src = 0) AS v_sent, anyIf(value, src = 1) AS v_recv, " +
                    "anyIf(quality, src = 0) AS q_sent, anyIf(quality, src = 1) AS q_recv, " +
                    "maxIf(delay, src = 1) AS delay " +
                "FROM (" +
                    "SELECT topic, destination, id, time_sent, value, ifNull(validity, -1) AS quality, " +
                        "0 AS src, toFloat64(0) AS delay " +
                    "FROM " + buildFullTableName("MeasurementSent") + " " +
                    "WHERE topic IN (" + names + ") AND " + window + " " +
                    "UNION ALL " +
                    // A message is received after it is sent: the bound on time_received lets the sorting key work
                    "SELECT topic, destination, id, time_sent, value, ifNull(validity, -1) AS quality, " +
                        "1 AS src, time_received - time_sent AS delay " +
                    "FROM " + buildFullTableName("MeasurementReceived") + " " +
                    "WHERE topic IN (" + names + ") AND time_received >= " + from + " AND " + window +
                ") GROUP BY topic, destination, id, time_sent" +
            ") GROUP BY topic, destination, sec ORDER BY topic, destination, sec FORMAT JSON";

        ObjectNode current = null;
        for (JsonNode row : requestClickhouseData(query)) {
            String source = row.get("topic").asText();
            String destination = row.get("destination").asText();
            if (current == null || !current.get("source").asText().equals(source)
                    || !current.get("destination").asText().equals(destination)) {
                current = list.addObject();
                current.put("source", source);
                current.put("destination", destination);
                current.putArray("seconds");
            }
            var second = ((com.fasterxml.jackson.databind.node.ArrayNode) current.get("seconds")).addArray();
            second.add(row.get("sec").asLong());
            second.add(row.get("sent").asLong());
            second.add(row.get("received").asLong());
            second.add(row.get("changed").asLong());
            second.add(row.get("max_delay").asDouble());
        }
        return mapper.writeValueAsString(reply);
    }
}
