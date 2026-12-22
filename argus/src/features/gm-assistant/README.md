# Assistant panel

A panel for the Game Master: the instructor describes a training scenario in
plain words, asks for an action on the run in progress, or asks what happened,
and an assistant writes the PowerEventDSL, runs it and reports what the
measurements, the logs and the components show.

The assistant itself runs in a separate local service, the "assistant
service", which the panel reaches over HTTP. Its address (default
`http://localhost:8095`) and its access token are set with the "Service"
button; every request carries the token.

## What the panel offers

- **Chat.** Answers are laid out as paragraphs, lists, tables and code (never
  inserted as HTML). Each step the assistant takes is listed; a click shows
  what came back. "Copy" copies an answer. The Up arrow recalls earlier
  requests. The conversation is kept when Argus restarts.
- **Engine and model.** The engine that answers (for example Claude Code, Codex
  or a local model) and its model are chosen at the top; the service says which
  are available. A conversation keeps the engine it started with.
- **Confirmation of actions.** When the assistant wants to start a run, act on
  it or cancel an event, a card shows exactly what it would do, with "Allow"
  and "Refuse". Nothing is done before the instructor allows it. The "Run" tab
  has the switch that turns this off.
- **Run tab.** State and progress of the run, its scenario events (those still
  to come can be cancelled), and direct commands in the scenario language, sent
  to the run as written after a check, without the assistant.
- **Stack tab.** State of each component of the stack and its logs, with a
  filter and automatic refresh.

## Requests to the assistant service

| Request                                                     | Purpose                                             |
| ----------------------------------------------------------- | --------------------------------------------------- |
| `POST /chat` `{message, conversation_id?, engine?, model?}` | one answer, streamed as one JSON event per line     |
| `POST /stop` `{conversation_id}`                            | stop the answer in progress                         |
| `GET /engines`                                              | engines, their models, which is the default         |
| `GET /run`                                                  | state of the current run and its events             |
| `POST /run/command` `{dsl}`                                 | check, then send, a direct command                  |
| `POST /run/events/{id}/cancel`                              | cancel a scheduled event                            |
| `GET /actions`, `POST /actions/{id}` `{allow}`              | actions waiting for the instructor, and the answer  |
| `POST /settings` `{confirm_actions}`                        | turn the confirmation of actions on or off          |
| `GET /components`, `GET /logs?component=&tail=&grep=`       | state of the components, log lines of one component |

Events of an answer: `start`, `text_start`, `text`, `tool`, `tool_result`,
`ping`, `done`, `error` (see `chat.ts`).

The panel is registered in the Game Master layout only
(`src/config/layouts/game-master.ts`).
