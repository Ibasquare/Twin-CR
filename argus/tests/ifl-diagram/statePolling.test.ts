/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { startPolling } from "@/features/ifl-diagram/model/statePolling";

describe("polling of a state", () => {
  beforeEach(() => { vi.useFakeTimers(); });
  afterEach(() => { vi.useRealTimers(); });

  it("reads at once, then again one interval after each answer", async () => {
    const read = vi.fn(async () => {});
    const stop = startPolling(read, { everyMs: 1000, afterFailureMs: 5000 });
    await vi.advanceTimersByTimeAsync(0);
    expect(read).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(999);
    expect(read).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(1);
    expect(read).toHaveBeenCalledTimes(2);
    stop();
  });

  it("never has two readings in flight: a slow answer delays the next reading", async () => {
    let answer!: () => void;
    const read = vi.fn(() => new Promise<void>((resolve) => { answer = resolve; }));
    const stop = startPolling(read, { everyMs: 1000, afterFailureMs: 5000 });
    await vi.advanceTimersByTimeAsync(10_000);
    expect(read).toHaveBeenCalledTimes(1);
    answer();
    await vi.advanceTimersByTimeAsync(999);
    expect(read).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(1);
    expect(read).toHaveBeenCalledTimes(2);
    stop();
  });

  it("waits longer after a failure, and goes on", async () => {
    const read = vi.fn<() => Promise<void>>()
      .mockRejectedValueOnce(new Error("No response from the Orchestrator"))
      .mockResolvedValue();
    const stop = startPolling(read, { everyMs: 1000, afterFailureMs: 5000 });
    await vi.advanceTimersByTimeAsync(0);
    expect(read).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(4999);
    expect(read).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(1);
    expect(read).toHaveBeenCalledTimes(2);
    await vi.advanceTimersByTimeAsync(1000);
    expect(read).toHaveBeenCalledTimes(3);
    stop();
  });

  it("stops: no reading after the stop, also when one was in flight", async () => {
    let answer!: () => void;
    const read = vi.fn(() => new Promise<void>((resolve) => { answer = resolve; }));
    const stop = startPolling(read, { everyMs: 1000, afterFailureMs: 5000 });
    await vi.advanceTimersByTimeAsync(0);
    stop();
    answer();
    await vi.advanceTimersByTimeAsync(60_000);
    expect(read).toHaveBeenCalledTimes(1);
  });

  it("reads at once when asked to, without a second timer", async () => {
    const read = vi.fn(async () => {});
    const stop = startPolling(read, { everyMs: 1000, afterFailureMs: 5000 });
    await vi.advanceTimersByTimeAsync(400);
    stop.now();
    await vi.advanceTimersByTimeAsync(0);
    expect(read).toHaveBeenCalledTimes(2);
    await vi.advanceTimersByTimeAsync(999);
    expect(read).toHaveBeenCalledTimes(2);
    await vi.advanceTimersByTimeAsync(1);
    expect(read).toHaveBeenCalledTimes(3);
    stop();
  });
});
