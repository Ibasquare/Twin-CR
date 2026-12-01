/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect } from "vitest";
import { it } from "@effect/vitest";
import { Effect, Stream, Chunk } from "effect";
import { HttpClientRequest, HttpClientError } from "@effect/platform";
import { mockIPC } from "@tauri-apps/api/mocks";

import { executeSSERequest } from "@/services/http-client";

const bytes = (s: string) => new TextEncoder().encode(s);

describe("executeSSERequest", () => {
  it.effect("should read SSE stream and encode correctly", () =>
    Effect.gen(function* () {
      mockIPC((cmd, args: any) => {
        if (cmd === "sse") {
          const channel = args.onEvent;

          setTimeout(
            () => channel.onmessage(bytes('data: {"data": "chunk1"}\n\n')),
            10,
          );
          setTimeout(
            () => channel.onmessage(bytes('data: {"data": "chunk2"}\n\n')),
            20,
          );
          setTimeout(() => channel.onmessage({ type: "end" }), 30);
        }
      });

      const req = HttpClientRequest.get("https://api.test/stream");
      const res = yield* executeSSERequest("client-1", "req-sse", req, {});

      expect(res.status).toBe(200);
      expect(res.headers["content-type"]).toBe("text/event-stream");

      const binaryChunks = yield* Stream.runCollect(res.stream);

      const decoder = new TextDecoder();
      const chunks = Chunk.toArray(binaryChunks).map((bytes) =>
        decoder.decode(bytes),
      );
      expect(chunks).toEqual([
        'data: {"data": "chunk1"}\n\n',
        'data: {"data": "chunk2"}\n\n',
      ]);
    }),
  );

  it.effect("should propagate a terminal error", () =>
    Effect.gen(function* () {
      mockIPC((cmd, args: any) => {
        if (cmd === "sse") {
          const channel = args.onEvent;
          setTimeout(
            () =>
              channel.onmessage({ type: "error", message: "Connection lost" }),
            10,
          );
        }
      });

      const req = HttpClientRequest.get("https://api.test/stream");
      const res = yield* executeSSERequest("client-1", "req-err", req, {});

      const err = yield* Effect.flip(Stream.runCollect(res.stream));

      expect(err._tag).toBe("ResponseError");
      expect(String((err as HttpClientError.ResponseError).cause)).toContain(
        "Connection lost",
      );
    }),
  );

  it.effect("ignores messages after the terminal error", () =>
    Effect.gen(function* () {
      mockIPC((cmd, args: any) => {
        if (cmd === "sse") {
          const channel = args.onEvent;
          setTimeout(() => {
            channel.onmessage({
              type: "error",
              message: "API request failed with status 404: ",
              status: 404,
            });
            // Must not throw on the already errored stream.
            channel.onmessage({ type: "end" });
            channel.onmessage(bytes("data: late\n\n"));
          }, 10);
        }
      });

      const req = HttpClientRequest.get("https://api.test/stream");
      const res = yield* executeSSERequest(
        "client-1",
        "req-err-close",
        req,
        {},
      );

      const err = yield* Effect.flip(Stream.runCollect(res.stream));
      expect(String((err as HttpClientError.ResponseError).cause)).toContain(
        "(HTTP 404)",
      );
    }),
  );
});
