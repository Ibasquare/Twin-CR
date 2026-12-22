/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

import { For, Match, Switch } from "solid-js";
import { parseBlocks, type Inline } from "../chat";

function Pieces(props: { inline: Inline[] }) {
  return (
    <For each={props.inline}>
      {(piece) =>
        piece.code ? (
          <code class="px-1 rounded bg-pre-bg text-code-text font-mono text-[0.85em]">
            {piece.text}
          </code>
        ) : piece.bold ? (
          <strong>{piece.text}</strong>
        ) : (
          <>{piece.text}</>
        )
      }
    </For>
  );
}

/** An answer laid out as paragraphs, lists, tables and code (never as HTML). */
export function Markdown(props: { text: string }) {
  return (
    <div class="space-y-2">
      <For each={parseBlocks(props.text)}>
        {(block) => (
          <Switch>
            <Match when={block.type === "paragraph" && block}>
              {(b) => (
                <p>
                  <Pieces inline={b().inline} />
                </p>
              )}
            </Match>
            <Match when={block.type === "heading" && block}>
              {(b) => (
                <p class="font-semibold">
                  <Pieces inline={b().inline} />
                </p>
              )}
            </Match>
            <Match when={block.type === "list" && block}>
              {(b) => (
                <ul
                  class="pl-5 space-y-0.5"
                  classList={{
                    "list-decimal": b().ordered,
                    "list-disc": !b().ordered,
                  }}
                >
                  <For each={b().items}>
                    {(item) => (
                      <li>
                        <Pieces inline={item} />
                      </li>
                    )}
                  </For>
                </ul>
              )}
            </Match>
            <Match when={block.type === "code" && block}>
              {(b) => (
                <pre class="p-2 rounded bg-pre-bg border border-pre-border text-code-text text-xs font-mono overflow-x-auto whitespace-pre">
                  {b().text}
                </pre>
              )}
            </Match>
            <Match when={block.type === "table" && block}>
              {(b) => (
                <div class="overflow-x-auto">
                  <table class="text-xs border-collapse">
                    <tbody>
                      <For each={b().rows}>
                        {(row, index) => (
                          <tr classList={{ "font-semibold": index() === 0 }}>
                            <For each={row}>
                              {(cell) => (
                                <td class="border border-pre-border px-2 py-0.5 align-top">
                                  <Pieces inline={cell} />
                                </td>
                              )}
                            </For>
                          </tr>
                        )}
                      </For>
                    </tbody>
                  </table>
                </div>
              )}
            </Match>
          </Switch>
        )}
      </For>
    </div>
  );
}
