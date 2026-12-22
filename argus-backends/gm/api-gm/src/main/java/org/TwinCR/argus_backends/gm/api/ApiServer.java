/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.gm.api;

import org.TwinCR.argus_backends.common.api.ApiServerCommon;
import org.TwinCR.argus_backends.common.api.ClickhouseClient;
import org.TwinCR.argus_backends.common.api.ControllableSwitchStyleProvider;
import org.TwinCR.argus_backends.common.core.bridge.SseNatsBridge;
import org.TwinCR.argus_backends.common.core.config.ConfigCommon;
import org.TwinCR.argus_backends.common.gridmodel.ControlSenderCommon;
import org.TwinCR.argus_backends.common.telemetry.TelemetryConsumerCommon;
import org.TwinCR.argus_backends.gm.core.config.Config;
import org.TwinCR.argus_backends.gm.gridmodel.GmMapping;
import org.TwinCR.argus_backends.gm.gridmodel.GmOutput;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;

import io.nats.client.Connection;
import io.nats.client.Message;
import io.swagger.v3.oas.annotations.Operation;
import io.swagger.v3.oas.annotations.Parameter;
import io.swagger.v3.oas.annotations.enums.ParameterIn;
import io.swagger.v3.oas.annotations.responses.ApiResponse;
import io.swagger.v3.oas.annotations.tags.Tag;
import jakarta.servlet.AsyncContext;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import jakarta.ws.rs.GET;
import jakarta.ws.rs.POST;
import jakarta.ws.rs.Path;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.stream.Collectors;

public class ApiServer extends ApiServerCommon {
    private final ObjectMapper mapper = new ObjectMapper();

    /** READY reply of the orchestrator to /init */
    private ObjectNode initReply = null;
    private final Object initLock = new Object();

    public ApiServer(Config config, SseNatsBridge bridge, Connection conn, String appName, TelemetryConsumerCommon telemetryConsumer, ControlSenderCommon controlSender) throws Exception {
        super(config, bridge, conn, appName, telemetryConsumer, controlSender,
            new ControllableSwitchStyleProvider(parseControllableSwitches(config))
        );
    }

    private static Set<String> parseControllableSwitches(Config config) throws Exception {
        JsonNode scadaInputs = new ObjectMapper().readTree(config.gmInputsPath().toFile());
        Set<String> ids = new HashSet<>();
        for (JsonNode entry : scadaInputs) {
            if ("state".equals(entry.path("kind").asText())) {
                ids.add(entry.path("equipmentId").asText());
            }
        }
        return ids;
    }

    @Override
    protected void registerEndpoints(RouteRegistry registry) {
        registry.add(new MappingHandler());
        registry.add(new SubDynawoTimelineHandler());
        registry.add(new HistoryDynawoTimelineHandler());
        registry.add(new SubGmCommandsHandler());
        registry.add(new HistoryGmCommandsHandler());
        registry.add(new InitHandler());
        registry.add(new StartHandler());
        registry.add(new PauseHandler());
        registry.add(new ResumeHandler());
        registry.add(new StopHandler());
        registry.add(new FastForwardHandler());
        registry.add(new ChangeNetworkCharacteristicsHandler());
        registry.add(new SetLinkCharacteristicsHandler());
        registry.add(new SetNodeCharacteristicsHandler());
        registry.add(new ClearNetworkContingenciesHandler());
        registry.add(new GetLinkStateHandler());
        registry.add(new GetNodeStateHandler());
        registry.add(new GetNetworkStateHandler());
        registry.add(new IflReceivedHandler());
        registry.add(new IflIntegrityRecordHandler());
        super.registerEndpoints(registry);
    }

    // -------------------------------------------------------------------------
    // Mapping / streaming / history
    // -------------------------------------------------------------------------

    @Path("/mapping")
    class MappingHandler extends RouteHandler {
        @Override public String path() { return "/mapping"; }

        @GET
        @Tag(name = "Mapping")
        @Operation(summary = "Get GM variable mapping")
        @ApiResponse(responseCode = "200", description = "Variable mapping as JSON")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            respondjson(resp, 200, GmMapping.getJson());
        }
    }

    @Path("/sub-dynawo-timeline")
    class SubDynawoTimelineHandler extends RouteHandler {
        @Override public String path() { return "/sub-dynawo-timeline"; }

        @GET
        @Tag(name = "Streaming")
        @Operation(summary = "Subscribe to Dynawo timeline events via SSE")
        @ApiResponse(responseCode = "200", description = "SSE stream of Dynawo timeline events")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            AsyncContext async = req.startAsync();
            async.setTimeout(0);
            respondSse(resp);
            bridge.register("Dynawo.Timeline", sseClient(resp));
        }
    }

    @Path("/history-dynawo-timeline")
    class HistoryDynawoTimelineHandler extends RouteHandler {
        @Override public String path() { return "/history-dynawo-timeline"; }

        @GET
        @Tag(name = "History")
        @Operation(summary = "Query historical Dynawo timeline events")
        @Parameter(name = "min", in = ParameterIn.QUERY, required = true, description = "Start of time range")
        @Parameter(name = "max", in = ParameterIn.QUERY, required = true, description = "End of time range")
        @ApiResponse(responseCode = "200", description = "JSON array of Dynawo timeline history")
        @ApiResponse(responseCode = "400", description = "Invalid min/max parameters")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            try {
                Map<String, String> params = splitQuery(req.getQueryString());
                double min = Double.parseDouble(params.get("min"));
                double max = Double.parseDouble(params.get("max"));
                respondjson(resp, 200, clickhouseClient.queryDynawoTimeline(min, max));
            } catch (NumberFormatException e) {
                respondError(resp, 400, "Invalid min/max parameters");
            }
        }
    }

    @Path("/sub-gm-commands")
    class SubGmCommandsHandler extends RouteHandler {
        @Override public String path() { return "/sub-gm-commands"; }

        @GET
        @Tag(name = "Streaming")
        @Operation(summary = "Subscribe to game master commands via SSE")
        @ApiResponse(responseCode = "200", description = "SSE stream of game master commands")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            AsyncContext async = req.startAsync();
            async.setTimeout(0);
            respondSse(resp);
            bridge.register("GameMasterControl.>", sseClient(resp));
        }
    }

    @Path("/history-gm-commands")
    class HistoryGmCommandsHandler extends RouteHandler {
        @Override public String path() { return "/history-gm-commands"; }

        @GET
        @Tag(name = "History")
        @Operation(summary = "Query historical commands sent from Gm clients")
        @Parameter(name = "min", in = ParameterIn.QUERY, required = true, description = "Start of time range")
        @Parameter(name = "max", in = ParameterIn.QUERY, required = true, description = "End of time range")
        @ApiResponse(responseCode = "200", description = "JSON array of Gm commands (time, command, command_source)")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            double min = Double.parseDouble(params.get("min"));
            double max = Double.parseDouble(params.get("max"));
            respondjson(resp, 200, clickhouseClient.queryGmCommands(min, max));
        }
    }

    // -------------------------------------------------------------------------
    // Simulation control
    // -------------------------------------------------------------------------

    @Path("/init")
    class InitHandler extends RouteHandler {
        @Override public String path() { return "/init"; }

        @POST
        @Tag(name = "Simulation")
        @Operation(summary = "Initialize the simulation from filesystem config")
        @ApiResponse(responseCode = "200", description = "Command accepted, or already initialized (\"already_initialized\": true)")
        @ApiResponse(responseCode = "400", description = "Only available in FILESYSTEM mode")
        @ApiResponse(responseCode = "500", description = "Command rejected or no response")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            if (config.getInputSource() != ConfigCommon.InputSource.FILESYSTEM) {
                respondError(resp, 400, "This endpoint is only available in FILESYSTEM mode");
                return;
            }
            // Held during the request: a concurrent init waits for this one instead of being sent to the orchestrator
            synchronized (initLock) {
                if (initReply != null) {
                    ObjectNode already = initReply.deepCopy();
                    already.put("already_initialized", true);
                    respondjson(resp, 200, mapper.writeValueAsString(already));
                    return;
                }
                String requestJson = "{\"config_path\": \"" + config.configPath() + "\"}";
                Message reply = conn.request(
                    "Start",
                    requestJson.getBytes(StandardCharsets.UTF_8),
                    Duration.ofSeconds(60)
                );
                if (reply == null) {
                    respondError(resp, 500, "No response from the Orchestrator");
                    return;
                }
                JsonNode replyJson = mapper.readTree(reply.getData());
                JsonNode status = replyJson.get("status");
                if (status != null && "READY".equals(status.asText()) && replyJson instanceof ObjectNode ready) {
                    initReply = ready;
                    respondjson(resp, 200, mapper.writeValueAsString(replyJson));
                } else {
                    respondjson(resp, 500, mapper.writeValueAsString(replyJson));
                }
            }
        }
    }

    @Path("/start")
    class StartHandler extends RouteHandler {
        @Override public String path() { return "/start"; }

        @POST
        @Tag(name = "Simulation")
        @Operation(summary = "Start the simulation")
        @ApiResponse(responseCode = "200", description = "Command accepted")
        @ApiResponse(responseCode = "500", description = "Command rejected or no response")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            String requestJson = "{\"command\": \"start\"}";
            Message reply = conn.request(
                "Start",
                requestJson.getBytes(StandardCharsets.UTF_8),
                Duration.ofSeconds(10)
            );
            if (reply == null) {
                respondError(resp, 500, "No response from the Orchestrator");
                return;
            }
            JsonNode replyJson = mapper.readTree(reply.getData());
            JsonNode status = replyJson.get("status");
            if (status != null && "STARTED".equals(status.asText())) {
                respondjson(resp, 200, mapper.writeValueAsString(replyJson));
            } else {
                respondjson(resp, 500, mapper.writeValueAsString(replyJson));
            }
        }
    }

    @Path("/resume") class ResumeHandler      extends SimulationControlHandler { ResumeHandler()      { super("resume"); } }
    @Path("/pause")  class PauseHandler        extends SimulationControlHandler { PauseHandler()       { super("pause"); } }
    @Path("/stop")   class StopHandler         extends SimulationControlHandler { StopHandler()        { super("stop"); } }
    @Path("/fast-forward") class FastForwardHandler extends SimulationControlHandler { FastForwardHandler() { super("fast-forward"); } }

    class SimulationControlHandler extends RouteHandler {
        private final String command;

        SimulationControlHandler(String command) { this.command = command; }

        @Override public String path() { return "/" + command; }

        @POST
        @Tag(name = "Simulation")
        @Operation(summary = "Send a simulation control command")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "Command accepted")
        @ApiResponse(responseCode = "400", description = "Missing requester")
        @ApiResponse(responseCode = "500", description = "Command rejected or no response")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String requester = params.get("requester");
            if (requester == null || requester.isEmpty()) {
                respondError(resp, 400, "Missing requester");
                return;
            }
            String requestJson = "{\"command\": \"" + command + "\"}";
            Message reply = conn.request(
                "GameMasterControl." + requester,
                requestJson.getBytes(StandardCharsets.UTF_8),
                Duration.ofSeconds(10)
            );
            if (reply == null) {
                respondError(resp, 500, "No response from the Orchestrator");
                return;
            }
            JsonNode replyJson = mapper.readTree(reply.getData());
            JsonNode status = replyJson.get("status");
            if (status != null && "OK".equals(status.asText())) {
                respondjson(resp, 200, mapper.writeValueAsString(replyJson));
            } else {
                respondjson(resp, 500, mapper.writeValueAsString(replyJson));
            }
        }
    }

    @Path("/change-network-characteristics")
    class ChangeNetworkCharacteristicsHandler extends RouteHandler {
        @Override public String path() { return "/change-network-characteristics"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "Change network characteristics (delay, drop, corruption) for nodes and/or links",
                   requestBody = @io.swagger.v3.oas.annotations.parameters.RequestBody(
                       description = "Characteristics to apply (e.g. delay, drop, corruption)",
                       content = @io.swagger.v3.oas.annotations.media.Content(
                           mediaType = "application/json",
                           schema = @io.swagger.v3.oas.annotations.media.Schema(example =
                               "{\"drop_function\": {\"type\": \"fixed\", \"value\": false}, \"corruption_functions\": [{\"type\": \"RandomNoiseMeasurementCorruption\", \"likelihood\": 0.01, \"noise_min\": -0.01, \"noise_max\": 0.01}], \"delay_function\": {\"type\": \"fixed\", \"delay\": 0.1}}"
                           )
                       )
                   ))
        @Parameter(name = "nodes", in = ParameterIn.QUERY, description = "Comma-separated list of node names to modify")
        @Parameter(name = "links", in = ParameterIn.QUERY, description = "Comma-separated list of links to modify, each as 'from:to'")
        @Parameter(name = "t_start", in = ParameterIn.QUERY, description = "Simulation time at which to apply the change")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "Characteristics updated")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "No response from the Orchestrator")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;

            // Read extra characteristics from request body
            String body = new String(req.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
            JsonNode bodyJson = body.isBlank() ? mapper.createObjectNode() : mapper.readTree(body);

            // Build scenario
            com.fasterxml.jackson.databind.node.ObjectNode scenario = mapper.createObjectNode();
            scenario.put("command", "change_network_characteristics");

            // Optional nodes list
            String nodesParam = params.get("nodes");
            if (nodesParam != null && !nodesParam.isEmpty()) {
                List<String> nodes = Arrays.stream(nodesParam.split(","))
                    .map(n -> n.trim())
                    .collect(Collectors.toList());
                scenario.set("nodes", mapper.valueToTree(nodes));
            }

            // Optional links list (format: "from:to,from:to,...")
            String linksParam = params.get("links");
            if (linksParam != null && !linksParam.isEmpty()) {
                com.fasterxml.jackson.databind.node.ArrayNode links = mapper.createArrayNode();
                for (String link : linksParam.split(",")) {
                    String[] parts = link.trim().split(":");
                    if (parts.length == 2) {
                        links.add(mapper.createObjectNode()
                            .put("from", parts[0])
                            .put("to", parts[1]));
                    }
                }
                scenario.set("links", links);
            }

            // Optional t_start
            String tStart = params.get("t_start");
            if (tStart != null && !tStart.isEmpty()) {
                scenario.put("t_start", Double.parseDouble(tStart));
            }

            // Merge body fields (characteristics like delay, drop, corruption)
            bodyJson.fields().forEachRemaining(e -> scenario.set(e.getKey(), e.getValue()));

            JsonNode replyJson = requestOrchestratorControl(requester, scenario);
            JsonNode status = replyJson != null ? replyJson.get("status") : null;
            if (status != null && "OK".equals(status.asText())) {
                respondjson(resp, 200, mapper.writeValueAsString(replyJson));
            } else {
                respondjson(resp, 500, mapper.writeValueAsString(replyJson));
            }
        }
    }

    @Path("/set-link-characteristics")
    class SetLinkCharacteristicsHandler extends RouteHandler {
        @Override public String path() { return "/set-link-characteristics"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "Set characteristics of a link between two nodes")
        @Parameter(name = "from", in = ParameterIn.QUERY, required = true, description = "Source node name")
        @Parameter(name = "to", in = ParameterIn.QUERY, required = true, description = "Destination node name")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "OK")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "No response from the Orchestrator")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String from = getRequiredParam(params, "from", resp);
            String to = getRequiredParam(params, "to", resp);
            String requester = getRequiredParam(params, "requester", resp);

            JsonNode body = MAPPER.readTree(req.getInputStream());
            ObjectNode scenario = MAPPER.createObjectNode();
            scenario.put("command", "change_network_characteristics");
            scenario.set("links", MAPPER.valueToTree(List.of(Map.of("from", from, "to", to))));
            // Merge characteristics fields directly into the scenario object
            scenario.setAll((ObjectNode) body);

            JsonNode reply = requestOrchestratorControl(requester, scenario);
            JsonNode status = reply.get("status");
            if (status != null && "OK".equals(status.asText())) {
                respondjson(resp, 200, MAPPER.writeValueAsString(reply));
            } else {
                respondjson(resp, 500, MAPPER.writeValueAsString(reply));
            }
        }
    }

    @Path("/set-node-characteristics")
    class SetNodeCharacteristicsHandler extends RouteHandler {
        @Override public String path() { return "/set-node-characteristics"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "Set characteristics of a node")
        @Parameter(name = "node", in = ParameterIn.QUERY, required = true, description = "Node name")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "OK")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "No response from the Orchestrator")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String node = getRequiredParam(params, "node", resp);
            String requester = getRequiredParam(params, "requester", resp);

            JsonNode body = MAPPER.readTree(req.getInputStream());
            ObjectNode scenario = MAPPER.createObjectNode();
            scenario.put("command", "change_network_characteristics");
            scenario.set("nodes", MAPPER.valueToTree(List.of(node)));
            // Merge characteristics fields directly into the scenario object
            scenario.setAll((ObjectNode) body);

            JsonNode reply = requestOrchestratorControl(requester, scenario);
            JsonNode status = reply.get("status");
            if (status != null && "OK".equals(status.asText())) {
                respondjson(resp, 200, MAPPER.writeValueAsString(reply));
            } else {
                respondjson(resp, 500, MAPPER.writeValueAsString(reply));
            }
        }
    }

    @Path("/clear-network-contingencies")
    class ClearNetworkContingenciesHandler extends RouteHandler {
        @Override public String path() { return "/clear-network-contingencies"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "End the contingency patterns of every node and link")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "OK")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "No response from the Orchestrator")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;

            ObjectNode scenario = MAPPER.createObjectNode();
            scenario.put("command", "clear_network_contingencies");

            JsonNode reply = requestOrchestratorControl(requester, scenario);
            JsonNode status = reply != null ? reply.get("status") : null;
            if (status != null && "OK".equals(status.asText())) {
                respondjson(resp, 200, MAPPER.writeValueAsString(reply));
            } else {
                respondjson(resp, 500, MAPPER.writeValueAsString(reply));
            }
        }
    }

    // The state of an element names the contingencies in force on it: these routes belong to the Game Master.

    /** Answer with the "reply" of a state command, or with the refusal of the orchestrator. */
    private void respondState(HttpServletResponse resp, JsonNode reply) throws Exception {
        JsonNode status = reply != null ? reply.get("status") : null;
        if (status != null && "OK".equals(status.asText()) && reply.has("reply")) {
            respondjson(resp, 200, MAPPER.writeValueAsString(reply.get("reply")));
        } else {
            respondjson(resp, 500, MAPPER.writeValueAsString(reply));
        }
    }

    @Path("/get-link-state")
    class GetLinkStateHandler extends RouteHandler {
        @Override public String path() { return "/get-link-state"; }

        @GET
        @Tag(name = "Information Flow")
        @Operation(summary = "Get what a link is doing: availability, state of its functions, contingencies in force")
        @Parameter(name = "from", in = ParameterIn.QUERY, required = true, description = "Source node name")
        @Parameter(name = "to", in = ParameterIn.QUERY, required = true, description = "Destination node name")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "Simulation time of the reading and state of the link, as JSON")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "Refused by the Orchestrator, or no response from it")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String from = getRequiredParam(params, "from", resp); if (from == null) return;
            String to = getRequiredParam(params, "to", resp); if (to == null) return;
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;
            JsonNode scenario = MAPPER.valueToTree(Map.of(
                "command", "get_link_state",
                "link", Map.of("from", from, "to", to)
            ));
            respondState(resp, requestOrchestratorControl(requester, scenario));
        }
    }

    @Path("/get-node-state")
    class GetNodeStateHandler extends RouteHandler {
        @Override public String path() { return "/get-node-state"; }

        @GET
        @Tag(name = "Information Flow")
        @Operation(summary = "Get what a node is doing: availability, state of its functions, contingencies in force")
        @Parameter(name = "node", in = ParameterIn.QUERY, required = true, description = "Node name")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "Simulation time of the reading and state of the node, as JSON")
        @ApiResponse(responseCode = "400", description = "Missing parameters")
        @ApiResponse(responseCode = "500", description = "Refused by the Orchestrator, or no response from it")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"GET".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String node = getRequiredParam(params, "node", resp); if (node == null) return;
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;
            JsonNode scenario = MAPPER.valueToTree(Map.of(
                "command", "get_node_state",
                "node", node
            ));
            respondState(resp, requestOrchestratorControl(requester, scenario));
        }
    }

    @Path("/get-network-state")
    class GetNetworkStateHandler extends RouteHandler {
        @Override public String path() { return "/get-network-state"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "Get the state of several nodes and links in one reply",
                   description = "Body: {\"nodes\": [<node>, ...], \"links\": [{\"from\": <node>, \"to\": <node>}, ...]}. "
                               + "One of the two lists is enough; the Orchestrator takes at most 500 elements per request.")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "Simulation time of the reading and states, in the order of the request")
        @ApiResponse(responseCode = "400", description = "Missing parameters, or a body that is not a JSON object")
        @ApiResponse(responseCode = "500", description = "Refused by the Orchestrator, or no response from it")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;

            JsonNode body;
            try {
                body = MAPPER.readTree(req.getInputStream());
            } catch (IOException e) {
                respondError(resp, 400, "The body is not JSON: " + e.getMessage());
                return;
            }
            if (body == null || !body.isObject()) {
                respondError(resp, 400, "The body is a JSON object with \"nodes\" and \"links\"");
                return;
            }
            // Only the two lists are passed on: the command is the one of this route whatever the body holds
            ObjectNode scenario = MAPPER.createObjectNode();
            scenario.put("command", "get_network_state");
            if (body.has("nodes")) scenario.set("nodes", body.get("nodes"));
            if (body.has("links")) scenario.set("links", body.get("links"));
            respondState(resp, requestOrchestratorControl(requester, scenario));
        }
    }

    @Path("/ifl-received")
    class IflReceivedHandler extends RouteHandler {
        @Override public String path() { return "/ifl-received"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "What the destinations received from some sources over the last seconds",
                   description = "Body: {\"sources\": [<topic of measurements>, ...], \"span\": <simulated seconds>}. "
                               + "At most 20 sources; the span is kept between 10 and 120 s (60 when absent). "
                               + "Per source, destination and second of emission: messages sent, received so far, "
                               + "received with another value or validity than sent, largest transit delay. "
                               + "Read from the database of the session; a name that sends nothing is left out.")
        @ApiResponse(responseCode = "200", description = "Simulation time, window and one series per source and destination")
        @ApiResponse(responseCode = "400", description = "A body that is not as described")
        @ApiResponse(responseCode = "504", description = "The database did not answer")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            JsonNode body;
            try {
                body = MAPPER.readTree(req.getInputStream());
            } catch (IOException e) {
                respondError(resp, 400, "The body is not JSON: " + e.getMessage());
                return;
            }
            JsonNode names = body != null ? body.get("sources") : null;
            if (names == null || !names.isArray()) {
                respondError(resp, 400, "The body is a JSON object with a list \"sources\"");
                return;
            }
            List<String> sources = new java.util.ArrayList<>();
            for (JsonNode name : names) {
                if (!name.isTextual()) {
                    respondError(resp, 400, "A source is a name");
                    return;
                }
                sources.add(name.asText());
            }
            int span = body.path("span").asInt(60);
            try {
                respondjson(resp, 200, clickhouseClient.queryReceived(sources, span));
            } catch (IllegalArgumentException e) {
                respondError(resp, 400, e.getMessage());
            } catch (IOException | RuntimeException e) {
                respondError(resp, 504, e.getMessage());
            }
        }
    }

    @Path("/ifl-integrity-record")
    class IflIntegrityRecordHandler extends RouteHandler {
        @Override public String path() { return "/ifl-integrity-record"; }

        @POST
        @Tag(name = "Information Flow")
        @Operation(summary = "What the model says became of the non-credible messages of some sources",
                   description = "Body: {\"sources\": [<topic of measurements>, ...], \"from\": <second>, \"to\": <second>}. "
                               + "1 to " + ClickhouseClient.RECEIVED_MAX_SOURCES + " sources, as for /ifl-received; from and to "
                               + "are seconds of emission, both included, and may be left out. Sends get_integrity_record "
                               + "to the Orchestrator and answers with its reply: per source, destination and second, the "
                               + "non-credible messages lost at an element (by an integrity check or another function), flagged, "
                               + "delivered non-credible, messages lost in the reset of a session, "
                               + "and the forged ones.")
        @Parameter(name = "requester", in = ParameterIn.QUERY, required = true, description = "Requester identifier")
        @ApiResponse(responseCode = "200", description = "The record: simulation time, seconds covered and one entry per source and destination")
        @ApiResponse(responseCode = "400", description = "Missing requester, or a body that is not as described")
        @ApiResponse(responseCode = "500", description = "Refused by the Orchestrator, or no response from it")
        @Override
        public void handle(String target, HttpServletRequest req, HttpServletResponse resp) throws Exception {
            addCorsHeaders(resp);
            if (!"POST".equalsIgnoreCase(req.getMethod())) {
                respondError(resp, 405, "Method Not Allowed");
                return;
            }
            Map<String, String> params = splitQuery(req.getQueryString());
            String requester = getRequiredParam(params, "requester", resp); if (requester == null) return;

            JsonNode body;
            try {
                body = MAPPER.readTree(req.getInputStream());
            } catch (IOException e) {
                respondError(resp, 400, "The body is not JSON: " + e.getMessage());
                return;
            }
            JsonNode sources = body != null ? body.get("sources") : null;
            // An empty list would ask the Orchestrator for every pair it records: it is refused, as on /ifl-received
            if (sources == null || !sources.isArray() || sources.isEmpty()
                    || sources.size() > ClickhouseClient.RECEIVED_MAX_SOURCES) {
                respondError(resp, 400, "The body is a JSON object with a list \"sources\" of 1 to "
                    + ClickhouseClient.RECEIVED_MAX_SOURCES + " names");
                return;
            }
            // Only the sources and the seconds are passed on; the Orchestrator checks them and says what is wrong
            ObjectNode scenario = MAPPER.createObjectNode();
            scenario.put("command", "get_integrity_record");
            scenario.set("sources", sources);
            if (body.has("from")) scenario.set("from", body.get("from"));
            if (body.has("to")) scenario.set("to", body.get("to"));
            respondState(resp, requestOrchestratorControl(requester, scenario));
        }
    }

    @Override
    protected String orchestratorControlTopic() {
        return "GameMasterControl";
    }

    @Override
    protected Optional<String> outputTopic(String outputId) {
        GmOutput output = GmMapping.id_2_gmOutput.get(outputId);
        return output == null ? Optional.empty() : Optional.ofNullable(output.topic());
    }
}
