/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { describe, expect, it } from "vitest";
import fc from "fast-check";
import { Chunk, Effect, Stream } from "effect";

import { sseData } from "@/services/http-client";

describe("sseData - Property-Based Testing", () => {
  it("yields the data of each event, wherever the stream is cut into chunks", () => {
    fc.assert(
      fc.property(
        fc.array(fc.string({ unit: "binary" }).filter((d) => !/[\r\n]/.test(d))),
        fc.array(fc.nat()),
        (events, cuts) => {
          const bytes = new TextEncoder().encode(
            events.map((d) => `data: ${d}\n\n`).join(""),
          );
          const offsets = [...new Set(cuts.map((c) => c % (bytes.length + 1)))].sort(
            (a, b) => a - b,
          );
          const chunks = [0, ...offsets].map((start, i) =>
            bytes.slice(start, [...offsets, bytes.length][i]),
          );

          const out = Effect.runSync(Stream.runCollect(sseData(Stream.fromIterable(chunks))));
          expect(Chunk.toArray(out)).toEqual(events);
        },
      ),
    );
  });
});
