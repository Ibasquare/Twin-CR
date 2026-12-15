/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { type Component, createSignal, onCleanup } from "solid-js";
import { FiRotateCcw } from "solid-icons/fi";
import { backendPost } from "@/services/backend";
import { useIflContext } from "../hooks/useIflContext";

const REQUESTER = "argus";
const CONFIRM_MS = 4000;
const RESULT_MS = 3000;

type Step = "idle" | "confirm" | "sending" | "done" | "failed";

function errorMessage(error: unknown): string {
  return error instanceof Error ? error.message : String(error);
}

/**
 * Ends the contingencies of every node and link of the network. The first press asks for a second one,
 * so that a slip does not clear a running exercise.
 */
export const ClearAllContingencies: Component = () => {
  const ctx = useIflContext();
  const [step, setStep] = createSignal<Step>("idle");
  const [failure, setFailure] = createSignal<string | null>(null);
  let timer: ReturnType<typeof setTimeout> | undefined;

  const backToIdleIn = (ms: number) => {
    clearTimeout(timer);
    timer = setTimeout(() => setStep("idle"), ms);
  };
  onCleanup(() => clearTimeout(timer));

  async function press() {
    if (step() === "sending") return;
    if (step() !== "confirm") {
      setFailure(null);
      setStep("confirm");
      backToIdleIn(CONFIRM_MS);
      return;
    }
    clearTimeout(timer);
    setStep("sending");
    try {
      await backendPost(`/clear-network-contingencies?requester=${REQUESTER}`, {});
      setStep("done");
      ctx.notifyContingenciesCleared();
    } catch (cause) {
      setFailure(errorMessage(cause));
      setStep("failed");
    }
    backToIdleIn(RESULT_MS);
  }

  const label = () => {
    switch (step()) {
      case "confirm": return "CONFIRM CLEAR ALL";
      case "sending": return "CLEARING";
      case "done": return "CLEARED";
      case "failed": return "CLEAR FAILED";
      default: return "CLEAR ALL";
    }
  };

  const tone = () => {
    if (step() === "confirm") return "bg-links text-white border-transparent";
    if (step() === "failed") return "text-red-500 border-red-500";
    return "bg-transparent text-[var(--fg)] opacity-60 border-[var(--border)] hover:opacity-100 hover:border-[var(--border-hover)]";
  };

  return (
    <button
      onClick={() => void press()}
      disabled={step() === "sending"}
      title={failure() ?? "End the contingencies of every node and link"}
      class={`flex items-center gap-1.5 px-2 py-1 rounded text-[10px] font-mono tracking-widest transition-all duration-200 border disabled:opacity-40 ${tone()}`}
    >
      <FiRotateCcw class="size-3" />
      <span>{label()}</span>
    </button>
  );
};
