# Assistant panel

A chat panel for the Game Master: the instructor describes a training scenario
in plain words, or asks for an action on the run in progress, and an assistant
writes the PowerEventDSL, runs it and reports what the measurements show.

The panel only displays the conversation. The assistant itself runs in a
separate local service, the "assistant service", which the panel reaches over
HTTP. Its address (default `http://localhost:8095`) and its access token are
set with the "Service" button; every request carries the token:

| Request                                    | Purpose                                             |
| ------------------------------------------ | --------------------------------------------------- |
| `POST /chat` `{message, conversation_id?}` | one answer, streamed as one JSON event per line     |
| `POST /stop` `{conversation_id}`           | stop the answer in progress                         |
| `GET /run`                                 | state of the current run, shown in the panel header |

Events of an answer: `start`, `text_start`, `text`, `tool`, `tool_result`,
`ping`, `done`, `error` (see `chat.ts`). The conversation is kept when the panel
is closed and reopened, and is lost when Argus restarts.

The panel is registered in the Game Master layout only
(`src/config/layouts/game-master.ts`).
