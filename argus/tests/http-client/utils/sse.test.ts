/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { afterEach, describe, expect, vi } from "vitest";
import { it } from "@effect/vitest";
import { Chunk, Effect, Stream } from "effect";

import { sseData, sseJsonStream } from "@/services/http-client";

const bytes = (...parts: string[]) =>
  Stream.fromIterable(parts.map((p) => new TextEncoder().encode(p)));

describe("sseData", () => {
  it.effect("yields the data of each event, across arbitrary chunk boundaries", () =>
    Effect.gen(function* () {
      const out = yield* Stream.runCollect(
        sseData(
          bytes(
            'id: 1\ndata: {"a":',
            "1}\n\n: comment\n\nevent: x\r\ndata: line1\r\ndata:line2\r\n\r\n",
            "data: last\n\n",
          ),
        ),
      );
      expect(Chunk.toArray(out)).toEqual(['{"a":1}', "line1\nline2", "last"]);
    }),
  );

  it.effect("drops an unterminated trailing event", () =>
    Effect.gen(function* () {
      const out = yield* Stream.runCollect(sseData(bytes("data: a\n\ndata: b")));
      expect(Chunk.toArray(out)).toEqual(["a"]);
    }),
  );
});

describe("sseJsonStream", () => {
  afterEach(() => vi.unstubAllGlobals());

  /** Stubs fetch with a response of `status` streaming `body`, kept open if `open`. */
  const stubFetch = (status: number, body: string, open = false) => {
    const fetch = vi.fn(async (_url: string, _init: RequestInit) => {
      const stream = new ReadableStream<Uint8Array>({
        start(controller) {
          controller.enqueue(new TextEncoder().encode(body));
          if (!open) controller.close();
        },
      });
      return new Response(stream, { status });
    });
    vi.stubGlobal("fetch", fetch);
    return fetch;
  };

  it.effect("parses each event as JSON, requesting text/event-stream", () =>
    Effect.gen(function* () {
      const fetch = stubFetch(200, 'data: {"a":1}\n\ndata: [2]\n\n');
      const out = yield* Stream.runCollect(sseJsonStream("http://b/time"));
      expect(Chunk.toArray(out)).toEqual([{ a: 1 }, [2]]);
      expect(fetch.mock.calls[0][1].headers).toEqual({ Accept: "text/event-stream" });
    }),
  );

  it.effect("fails with FetchRequestError on a non-OK status", () =>
    Effect.gen(function* () {
      stubFetch(500, "");
      const error = yield* Effect.flip(Stream.runDrain(sseJsonStream("http://b/time")));
      expect(error._tag).toBe("FetchRequestError");
    }),
  );

  it.effect("aborts the request when interrupted", () =>
    Effect.gen(function* () {
      const fetch = stubFetch(200, "data: 1\n\n", true);
      yield* Stream.runDrain(Stream.take(sseJsonStream("http://b/time"), 1));
      expect(fetch.mock.calls[0][1].signal?.aborted).toBe(true);
    }),
  );
});
