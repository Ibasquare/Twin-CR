/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { Effect, Stream } from "effect";
import { FetchRequestError, sseJsonStream } from "@/services/http-client";

/** A backend reached through the Argus HTTP client, with the API of `GmClient` and `ScadaClient`. */
export interface BackendClient {
  /** GET `endpoint` (e.g. "/history/topic?min=0&max=10") and parse the body as JSON. */
  readonly get: <T = any>(
    endpoint: string,
  ) => Effect.Effect<T, FetchRequestError>;
  /** The events of the server-sent events `endpoint` (e.g. "/time"), each parsed as JSON. */
  readonly sseStream: <T = any>(
    endpoint: string,
  ) => Stream.Stream<T, FetchRequestError>;
}

/**
 * The backend at `baseUrl`, with the same API as `GmClient` and `ScadaClient`
 * (endpoints relative to the backend) but through the Argus HTTP client
 * (window.fetch). `baseUrl` is evaluated on each request, so a backend
 * configured or moved later is picked up, e.g. on a retry.
 */
export const makeBackendClient = (
  baseUrl: Effect.Effect<string, unknown>,
): BackendClient => {
  const urlOf = (endpoint: string) =>
    baseUrl.pipe(
      Effect.map((base) => base.replace(/\/+$/, "") + endpoint),
      Effect.mapError(
        (cause) => new FetchRequestError({ url: endpoint, cause }),
      ),
    );

  return {
    get: <T = any>(endpoint: string) =>
      urlOf(endpoint).pipe(
        Effect.flatMap((url) =>
          Effect.tryPromise({
            try: async () => {
              const response = await fetch(url);
              if (!response.ok) throw new Error(`HTTP ${response.status}`);
              return (await response.json()) as T;
            },
            catch: (cause) => new FetchRequestError({ url, cause }),
          }),
        ),
      ),
    sseStream: <T = any>(endpoint: string) =>
      Stream.unwrap(
        urlOf(endpoint).pipe(Effect.map((url) => sseJsonStream<T>(url))),
      ),
  };
};
