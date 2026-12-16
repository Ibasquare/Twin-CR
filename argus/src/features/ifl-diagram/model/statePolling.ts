/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

export interface PollingTimes {
  /** Pause between an answer and the next reading. */
  everyMs: number;
  /** Pause after a reading that failed: the orchestrator may be absent, and a request then waits for its time-out. */
  afterFailureMs: number;
}

export interface Polling {
  /** Stop: no reading starts after the call. */
  (): void;
  /** Read at once instead of at the end of the pause; while a reading is in flight, right after it. */
  now(): void;
}

/**
 * Call `read` now and again after each answer, one reading at a time: a slow answer delays the next reading
 * instead of piling requests up.
 */
export function startPolling(read: () => Promise<void>, times: PollingTimes): Polling {
  let stopped = false;
  let inFlight = false;
  let again = false;
  let timer: ReturnType<typeof setTimeout> | null = null;

  const schedule = (pause: number) => {
    if (stopped) return;
    timer = setTimeout(() => { timer = null; void run(); }, pause);
  };

  async function run() {
    if (inFlight) return;
    inFlight = true;
    let pause = times.everyMs;
    try {
      await read();
    } catch {
      pause = times.afterFailureMs;
    }
    inFlight = false;
    if (again) { again = false; pause = 0; }
    schedule(pause);
  }

  const polling = (() => {
    stopped = true;
    if (timer !== null) clearTimeout(timer);
    timer = null;
  }) as Polling;
  polling.now = () => {
    if (stopped) return;
    if (inFlight) { again = true; return; }
    if (timer !== null) clearTimeout(timer);
    timer = null;
    void run();
  };

  void run();
  return polling;
}
