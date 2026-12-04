/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import {
  createContext,
  useContext,
  createSignal,
  createEffect,
  onCleanup,
  type ParentComponent,
} from "solid-js";
import { isServer } from "solid-js/web";
import { emit, listen } from "@tauri-apps/api/event";

type Theme = "light" | "dark" | "one-dark" | "isa-101" | "system";

export const THEME_CHANGED_EVENT = "argus:theme-changed";

interface ThemeChangedPayload {
  syncId: string;
  theme: Theme;
}

interface ThemeContextType {
  theme: () => Theme;
  setTheme: (theme: Theme) => void;
}

const ThemeContext = createContext<ThemeContextType>();

interface ThemeProviderProps {
  syncId: string;
}

export const ThemeProvider: ParentComponent<ThemeProviderProps> = (props) => {
  const getStorageKey = () => `theme-${props.syncId}`;

  const [theme, setThemeState] = createSignal<Theme>(
    (!isServer && (localStorage.getItem(getStorageKey()) as Theme)) || "system",
  );

  createEffect(() => {
    if (isServer) return;
    const key = getStorageKey();
    const saved = localStorage.getItem(key) as Theme;
    if (saved && saved !== theme()) {
      setThemeState(saved);
    }
  });

  const setTheme = (newTheme: Theme) => {
    setThemeState(newTheme);
    if (!isServer) {
      localStorage.setItem(getStorageKey(), newTheme);
      emit(THEME_CHANGED_EVENT, {
        syncId: props.syncId,
        theme: newTheme,
      }).catch(console.error);
    }
  };

  createEffect(() => {
    if (isServer) return;
    const key = getStorageKey();

    const handleStorageChange = (e: StorageEvent) => {
      if (e.key === key && e.newValue) {
        setThemeState(e.newValue as Theme);
      }
    };

    window.addEventListener("storage", handleStorageChange);

    const unlistenPromise = listen<ThemeChangedPayload>(
      THEME_CHANGED_EVENT,
      (event) => {
        if (event.payload?.syncId === props.syncId && event.payload.theme) {
          setThemeState(event.payload.theme);
        }
      },
    );

    onCleanup(() => {
      window.removeEventListener("storage", handleStorageChange);
      unlistenPromise.then((unlisten) => unlisten()).catch(() => {});
    });
  });

  createEffect(() => {
    if (isServer) return;
    const currentTheme = theme();

    const isSystemDark = window.matchMedia(
      "(prefers-color-scheme: dark)",
    ).matches;
    const effectiveIsDark =
      currentTheme === "dark" || (currentTheme === "system" && isSystemDark);

    document.documentElement.classList.remove("dark", "one-dark", "isa-101");

    if (currentTheme === "one-dark") {
      document.documentElement.classList.add("one-dark");
    } else if (currentTheme === "isa-101") {
      document.documentElement.classList.add("isa-101");
    } else if (effectiveIsDark) {
      document.documentElement.classList.add("dark");
    }
  });

  createEffect(() => {
    if (isServer) return;
    const mediaQuery = window.matchMedia("(prefers-color-scheme: dark)");

    const handleChange = (e: MediaQueryListEvent) => {
      if (theme() === "system") {
        if (e.matches) {
          document.documentElement.classList.add("dark");
        } else {
          document.documentElement.classList.remove("dark");
        }
      }
    };

    mediaQuery.addEventListener("change", handleChange);
    onCleanup(() => mediaQuery.removeEventListener("change", handleChange));
  });

  return (
    <ThemeContext.Provider value={{ theme, setTheme }}>
      {props.children}
    </ThemeContext.Provider>
  );
};

export const useTheme = () => {
  const context = useContext(ThemeContext);
  if (!context)
    throw new Error("useTheme should be use in ThemeProvider");
  return context;
};
