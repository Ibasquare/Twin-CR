/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { createSignal, Show } from "solid-js";
import { useNavigate } from "@solidjs/router";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { FiX, FiArrowLeft, FiAlertCircle, FiPlay, FiMonitor } from "solid-icons/fi";
import { Effect, Exit } from "effect";

import { systemRuntime } from "@/config/runtime";
import { GmClient } from "@/services/game-master/service";
import type { GmError } from "@/services/game-master/error";
import { GmStatus } from "@/features/gm-settings";
import { describeGmError } from "@/features/gm-settings/hooks/useGmControls";
import { addNotification } from "@/features/notifications/store";
import { useAppMode } from "@/hooks/useAppMode";
import { Mode } from "@/services/app-mode";

const WRONG_MODE_HINT =
  "Is the stack started with MODE=FILESYSTEM? In CLICKHOUSE mode, the backends only start listening once a " +
  "session is launched from the lobby, and /init is refused.";

/** Unreachable backend, or its 400 "only available in FILESYSTEM mode": both mean a CLICKHOUSE stack most of the time */
const isWrongModeLikely = (error: GmError): boolean => {
  if (!("_tag" in error)) return false;
  switch (error._tag) {
    case "NetworkFail":
    case "NotConnected":
      return true;
    case "HttpError":
      return error.status === 400;
    default:
      return false;
  }
};

/**
 * Dev-only lobby for a compose stack in MODE=FILESYSTEM, where there is no configurator nor session-manager:
 * the GameMaster backend asks the orchestrator to load its own CONFIG_PATH (POST /init, the "Init orchestrator"
 * step of the legacy Python HMI), then the workspace's Start button starts the simulation.
 */
export const LocalLobby = () => {
  const appWindow = getCurrentWindow();
  const navigate = useNavigate();
  const [, setMode] = useAppMode();

  const [initializing, setInitializing] = createSignal(false);
  const [error, setError] = createSignal<string | null>(null);

  const openWorkspace = () => {
    setMode(Mode.GameMaster);
    navigate("/home");
  };

  const initialize = () => {
    setInitializing(true);
    setError(null);

    const program = Effect.gen(function* () {
      const gm = yield* GmClient;
      return yield* gm.post<{ simulation_id?: string; already_initialized?: boolean }>(
        "/init",
        "{}",
      );
    });

    systemRuntime.runCallback(program, {
      onExit: (exit) => {
        setInitializing(false);
        if (Exit.isSuccess(exit)) {
          const id = exit.value?.simulation_id ?? "";
          addNotification({
            message: exit.value?.already_initialized
              ? `Simulation ${id} was already initialized`
              : `Simulation ${id} initialized: press Start to run it`,
          });
          openWorkspace();
          return;
        }
        if (exit.cause._tag !== "Fail") {
          setError(`Initialization did not complete (${exit.cause._tag})`);
          return;
        }
        const failure = exit.cause.error as GmError;
        setError(
          isWrongModeLikely(failure)
            ? `${describeGmError(failure)}\n\n${WRONG_MODE_HINT}`
            : describeGmError(failure),
        );
      },
    });
  };

  return (
    <div class="flex flex-col h-screen overflow-hidden select-none font-sans">
      <div
        data-tauri-drag-region
        class="h-10 flex items-center justify-between px-4 bg-[var(--sidebar-bg)] border-b border-[var(--border-light)] z-50"
      >
        <div class="flex items-center gap-2">
          <button
            onClick={() => navigate(-1)}
            title="Back (sign-in or lobby)"
            class="w-7 h-7 flex items-center justify-center rounded-md hover:bg-[var(--theme-hover)] transition-all"
          >
            <FiArrowLeft class="w-4 h-4" />
          </button>
          <h1 class="text-sm font-medium">Twin-CR · Local lobby</h1>
        </div>
        <button
          onClick={() => appWindow.close()}
          class="w-7 h-7 flex items-center justify-center rounded-md hover:bg-red-500/20 hover:text-red-500 transition-all group"
        >
          <FiX class="w-4 h-4 group-active:scale-95" />
        </button>
      </div>

      <div class="relative flex-1 flex flex-col items-center justify-center p-8 bg-[var(--bg)] text-[var(--fg)]">
        <div class="flex flex-col gap-6 w-full max-w-md">
          <div class="text-center">
            <h2
              class="text-3xl font-bold tracking-tighter uppercase italic opacity-90"
              style={{
                color: "var(--title-color)",
                "font-family": "var(--title-font)",
              }}
            >
              Local lobby
            </h2>
            <p class="text-[10px] font-mono uppercase tracking-[0.4em] opacity-40 italic mt-2">
              dev · MODE=FILESYSTEM
            </p>
          </div>

          <p class="text-xs opacity-70 leading-relaxed">
            For a local compose stack started with <code>MODE=FILESYSTEM</code>. The GameMaster backend asks the
            orchestrator to load the <code>CONFIG_PATH</code> of the <code>.env</code>; the simulation then starts
            with the Start button of the workspace.
          </p>

          <Show when={error()}>
            {(message) => (
              <div class="flex items-start gap-2 p-3 text-xs rounded-lg border border-[var(--toast-border-error)] bg-[var(--toast-bg)] text-[var(--toast-border-error)]">
                <FiAlertCircle class="w-4 h-4 shrink-0 mt-0.5" />
                <span class="break-words whitespace-pre-line select-text">{message()}</span>
              </div>
            )}
          </Show>

          <div class="grid grid-cols-2 gap-3">
            <button
              type="button"
              onClick={initialize}
              disabled={initializing()}
              class="flex items-center justify-center gap-2 p-4 rounded-xl bg-[var(--links)] text-[var(--bg)] text-sm font-bold uppercase tracking-wide shadow-lg transition-all hover:-translate-y-1 disabled:opacity-60 disabled:hover:translate-y-0 outline-none focus-visible:ring-2 focus-visible:ring-white"
            >
              <FiPlay class="w-4 h-4" />
              <Show when={initializing()} fallback="Initialize">
                Initializing…
              </Show>
            </button>
            <button
              type="button"
              onClick={openWorkspace}
              disabled={initializing()}
              title="The orchestrator is already initialized"
              class="flex items-center justify-center gap-2 p-4 rounded-xl border border-dashed border-[var(--border-light)] bg-[var(--sidebar-bg)] text-sm font-bold uppercase tracking-wide transition-all hover:-translate-y-1 hover:border-[var(--links)] disabled:opacity-60 disabled:hover:translate-y-0 outline-none focus-visible:ring-2 focus-visible:ring-[var(--links)]"
            >
              <FiMonitor class="w-4 h-4" />
              Open workspace
            </button>
          </div>
        </div>
      </div>

      <div class="h-8 flex items-center justify-end px-2 border-t border-[var(--border-light)] bg-[var(--sidebar-bg)]">
        <GmStatus />
      </div>
    </div>
  );
};
