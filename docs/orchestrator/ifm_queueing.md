# Information flow model: queueing

This page documents the `queue` delay function of `Orchestrator/ifm-models`. See
[ifm_stochastic_processes.md](ifm_stochastic_processes.md) for the model interface, the time functions and
`relative_times`, and [ifm_configuration.md](ifm_configuration.md) for the reference of every option.

With the functions of that page, delay and loss are drawn independently for every message. A queue gives an element a state shared by
every message that crosses it, so that the delay of a path depends on the traffic of the other paths through the same
element: a congested switch or link slows every path through it, a burst emitted at one instant is serialised instead
of being delivered at once, and a flood fills the buffer and makes messages lost.

## 1. Model

An element with a `queue` is a FIFO queue in front of `servers` identical non-preemptive servers, followed by a pure
propagation delay. A message arriving at time *a* waits for the work ahead of it, is served for *s* seconds, then
travels for the propagation delay:

- **Service time** *s*: message size `* 8 / link_rate_bps` (transmission on a link), or a `service_time`
  distribution (processing in a node: an RTU, a gateway CPU). The rate and every distribution parameter may vary in
  time. The size is `message_size_bytes`, or a size per class of message (section 1.3).
- **Work ahead**: the IFM messages already scheduled on the servers, plus the backlog of an optional fluid
  `background_load` (cross traffic or a flood not represented by IFM messages).
- **Buffer**: a message is lost when the work ahead of it plus its own service exceeds `max_backlog_seconds`, or the
  same buffer given in bytes with `max_queue_bytes` (*B* bytes on a link of rate *R* hold *8B/R* seconds of work; needs
  a constant link rate; the smaller of the two applies), or when it finds `max_queue_messages` messages in the element
  (waiting or in service). The count is exact whatever the order in which the IFM processed the messages: arrivals
  up to the instant minus departures up to it. On an element shared by many sources the buffer in seconds or bytes
  is about three times cheaper (section 3).

```json
{"type": "queue",
 "link_rate_bps": 64000, "message_size_bytes": 60,
 "message_sizes_bytes": {"TM": 28, "TS": 20, "control": 40},
 "servers": 1,
 "propagation_delay": 0.01,
 "max_queue_messages": 50,
 "max_backlog_seconds": 2.0,
 "max_queue_bytes": 16000,
 "background_load": {"type": "ramp", "start": 40, "end": 50, "from": 0.0, "to": 1.5},
 "pause": {"start": 70, "end": 80},
 "fluid_step": 0.01,
 "history_window": 60}
```

Give either `link_rate_bps` (with `message_size_bytes`, default 64) or `service_time` (any distribution of
[ifm_stochastic_processes.md](ifm_stochastic_processes.md#23-delay-functions), e.g. `{"type": "exponential", "mean": 0.002}`).
All other fields are optional. `background_load` is the offered work per second as a fraction of the capacity (1.5 =
a flood at 150 %) and needs a single server; `relative_times` works as for the other functions, so a trainer can start
a flood "now, ramping up over 10 s". `pause` stops the servers between two instants (section 1.8).

### 1.1. Order of arrivals

The IFM pushes a message through its whole path when it is emitted, so an element sees the messages in emission order
while their arrival times at a shared element are not monotonic (two RTUs with different upstream delays). A plain
Lindley recursion in processing order would make a message wait behind one that arrives later. The queue instead keeps
the committed busy periods of each server (the departures already scheduled on the orchestrator queue cannot move) and
serves a new message in the idle time after its arrival, using every idle fragment until its service is complete. The
server is never idle while a message waits, and for in-order arrivals this is exactly the FIFO queue.

Measured on 400 000 messages at load 0.7 with half of the traffic arriving out of order (test `OutOfOrder`):

| Disorder | Exact FIFO queue | Queue model | FIFO in processing order |
|---|---|---|---|
| 30 ms (3 service times) | 21.6 ms | 22.4 ms | 31.3 ms |
| 200 ms (20 service times) | 21.6 ms | 22.9 ms | 115.2 ms |

The mean sojourn stays within 4 to 6 % of the exact queue (committed messages keep priority over later-processed ones,
which biases it upwards); individual messages are not served in exactly the same order, so per message the mean
absolute error is 6.8 ms (30 ms case) against 13.7 ms for processing-order FIFO. An exact queue would need the core to
hold messages back until every earlier arrival is known, which is out of scope.

### 1.2. Fluid background load

The backlog *B(t)* of the background follows *dB/dt = rho(t) - 1*, reflected at 0 and capped at `max_backlog_seconds`
(the excess of a flood is lost), integrated on a grid of `fluid_step` seconds. An IFM message waits *B(a)* plus the IFM
messages ahead of it. A fluid below capacity creates no backlog: it models a deterministic flood or bulk transfer, not
the randomness of cross traffic (send such traffic through the IFM, or use a stochastic `service_time`).

The backlog is counted in seconds of work, not in bytes: the background load is a fraction of the capacity the
element has at that instant, and one second of backlog is served in one second. A reduced capacity (pattern
`degraded_capacity`, a link rate or a `service_rate_factor` that varies in time) lengthens the service of the IFM
messages that arrive under it; it changes neither the growth of the backlog of a flood nor the time that backlog
takes to drain. A flood of intensity 1.5 on a link at half its rate is 150 % of that half rate, and a backlog built
before the rate fell is not made longer by the fall (test `TheBacklogIsInSecondsOfWorkWhateverTheCapacity`).

### 1.3. Message sizes per class

`message_sizes_bytes` gives a size per class of message. A class is a TASE.2 signalisation type (`TS`, `TC`, `TVC`,
`TM`, `CG`) or a kind (`measurement`, `control`). A message takes the size of its signalisation type if it has one that
is listed, else the size of its kind if listed, else `message_size_bytes`:

```json
"message_size_bytes": 60,
"message_sizes_bytes": {"TM": 28, "TS": 20, "control": 40}
```

The class of a message is read from fields it already carries and its size from a 12-entry table, so sizes cost nothing
measurable per message (section 3). Sizes per signal identifier are deliberately not offered: they would need a string
lookup for every message on every element of its path.

### 1.4. Live changes

When an element that has a queue is given a new `queue` description, by a Game Master command or a scheduled scenario,
the queue keeps its state: the messages already scheduled, the backlog of the background load and its counters. What
changes is the description:

- **Full description** (default): the parameters are replaced by the new ones, which must be complete.
- **`"update": true`**: only the listed parameters change; a `null` value removes one. A trainer can start a flood
  without restating the link:

```json
{"command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}], "nodes": [],
 "delay_function": {"type": "queue", "update": true, "relative_times": true,
                    "background_load": {"type": "linear", "times": [0, 10, 20, 20.001], "values": [0.0, 1.5, 1.5, 0.0]}}}
```

- **`"reset": true`**: the queue starts again empty, as with any other type of delay function.

A flood that is stopped (`"background_load": null`) leaves its backlog in place, and that backlog then drains at the
server rate. `get_link_characteristics` returns the description in effect after an in-place change, with absolute
times. An update on an element without a queue is refused with an explicit message.

While a contingency pattern acts on a queue, its description holds the values to come back to under `_nominal`,
under `_added` the parameters the pattern had to add in order to change them (a `propagation_delay`, a
`service_rate_factor`), and under `_patterns` the patterns in force, each with its window and the parameters it sets.
The pattern `clear` removes the three and leaves the description as it was before the first pattern. A parameter
written by hand in an `update` is the queue's own from then on: it leaves `_nominal` and `_added`, so `clear` keeps it.
An `update` sent once no pattern is in force any more also gives back, as `clear` would, the other parameters that the
patterns had changed (they are then at their final values), and leaves nothing recorded.

The state of the queue names the patterns in force, in the order in which they were sent, with the name that was
sent:

```json
"patterns": [{"pattern": "ddos", "from": 100, "to": 160, "recovery": 5}, {"pattern": "stall", "from": 120, "to": 130}]
```

`from` and `to` are simulation times; a pattern without a `duration` has no `to`, and `recovery` is given when the
pattern has one. A pattern is named from the command that sends it, also when it starts later (`delay`), until its
end, or the end of its recovery. It leaves the list earlier when another pattern, or an `update` written by hand,
sets every parameter it had set, and on `clear`. During a pause the state also gives its end as `paused_until`.

### 1.5. History kept in memory

A queue keeps the busy periods of its servers so that messages arriving out of order see a consistent state. It only
needs those a future message can still see. A message is sent at or before the current simulation time and never
arrives before it, so nothing will arrive before the latest send time the queue has seen: older history is dropped,
exactly, and a queue keeps about one coupling step of it. `history_window` (default 60 s) remains as a fallback for
callers whose send times carry no information. Dropping history never changes a result, not even in the last bit
(test `ForgettingHistoryNeverChangesAResult`).

### 1.6. Core interface

The queue uses two methods of the core interface (`DelayFunctions.h`), both with a default that leaves every other
delay function unchanged:

- `applyWithLoss(info)` returns true when the delay function loses the message (default: `apply()`, no loss);
  `CommunicationElement::genericApply` then drops the message.
- `reconfigure(config, current_config, now, apply)` lets a stateful function take a new description in place and keep
  its state (default: not handled, the element replaces the function); `CommunicationElement::setDelayFunction` calls
  it before asking the registry.

### 1.7. Steady state and spread arrivals

The orchestrator emits the messages of a coupling step at one instant. A queue that schedules every message therefore
shows the delay of that batch before any congestion: at 70 % of its capacity an element receives 0.7 s of work at
once, and the last message of the batch leaves 0.7 s later. A network of queues offered a steady stream at the same
rate (an open Jackson network when the services are exponential) has much shorter delays, the ones reported by the
network generator. Two optional parameters make a queue follow that steady state and simulate only what departs from
it.

**`offered_messages_per_second`** declares the load of the element. When the wait has a closed form under that load,
the queue does not schedule its messages: each one waits with probability `C`, for an exponential time of mean
`Wq / C`, then takes its own service and the propagation delay. `C` is the probability of waiting and `Wq` the mean
wait: the utilisation and the Pollaczek-Khinchine formula for one server, Erlang C for several exponential servers.

| Description of the queue | Steady state |
|---|---|
| `service_time` exponential with a constant mean and no shift, any `servers` | exact sojourn of the M/M/1 or M/M/c queue |
| constant `link_rate_bps`, one message size, one server | exact mean and probability of waiting, approximate shape |
| anything else, or a utilisation of 1 or more | none: the queue is simulated as without the parameter |

No message is lost by the buffer in this mode; the drop function of the element applies as usual. `state()` reports
`"mode": "steady_state"` or `"simulated"`, and the `utilisation` it reports is still the observed one, so a declared
load far from the real one is visible.

An element in steady state is simulated message by message from the command that sends it a flood (`background_load`,
pattern `ddos`), a reduced capacity (pattern `degraded_capacity`) or a pause (`pause`, pattern `stall`), also when the
pattern starts later (`delay`). It
goes back to the steady state when the pattern has ended, by a `clear` or by its own `duration`, and what it left in
the queue has drained; the flood backlog and the history of the element are then released. The queue has drained for
a message that would find no server busy and no flood backlog where it would be scheduled: at its arrival, or with
`coupling_step` at the instant of the stream of the element, which is behind its arrival. A `latency` pattern only
changes the propagation delay and keeps the element in steady state. A link rate or a `service_rate_factor` that
varies in time and was written by hand, not by a pattern, keeps the element simulated. A full `queue` description sent by a command
replaces the two parameters like any other; `"update": true` keeps them.

**`coupling_step`** (seconds, the period of the orchestrator) spreads the arrivals of a simulated queue. The element
runs one random stream of instants for all its messages: each message is scheduled an exponential time after the
previous one, in the order in which the messages reach the element, and the time it spends in the element there is
added to its real arrival. The stream runs at the rate the element observes, averaged over about four steps (the
declared load at first, when there is one), and it is kept on the step that ends when the messages are sent: it slows
down when it is ahead of that step and speeds up when it is behind. A simulated element then shows the delays of its
steady state, mean and upper quantiles, to which a contingency adds its effect, instead of the delay of the batch.
Buffers and the loss rule apply in that time, and a few steps of history are kept. `coupling_step` can be given
without `offered_messages_per_second`, for an element that has no closed form.

A flood and a change of capacity are not read at the instant of the stream, which moves around the step by a fraction
of a step. A message meets them at an instant that advances evenly over the step that ends at its arrival, from the
first message of the step to the last: a contingency starts and ends for the element at its own instants.

A message that the stream cannot place is scheduled as an arrival on its own, at an instant drawn uniformly in the
step that ends at its arrival: the messages of the first step when no load is declared, and those of a burst that
would take the stream more than one step past the instant they are sent (about twice the messages of a usual step).
An element that receives its messages every few steps, up to about five, spreads them over the time between two
sendings; beyond, each sending is taken for the messages of one step after a silence.

An element in steady state that a pattern makes simulated starts from that steady state: with the probability of
waiting, its first messages find an exponential amount of work ahead of them (one server; an element with several
servers starts empty).

The stream is held on the step, so over many steps it is slightly more regular than a Poisson stream: the delays are a
few per cent short at a high utilisation or with few messages per step. Delay of a queue with `coupling_step` and no
contingency (4 000 000 messages): the mean against the closed form, and the 99th percentile against the same queue fed
a Poisson stream in order.

| Service | Messages per step | Utilisation | Mean | 99th percentile |
|---|---|---|---|---|
| exponential | 700 | 0.7 | −0.3 % | −1.3 % |
| exponential | 70 | 0.5 | −0.2 % | −0.4 % |
| exponential | 70 | 0.7 | −0.3 % | −1.6 % |
| exponential | 70 | 0.9 | −3.0 % | −6.5 % |
| exponential | 7 | 0.7 | −6.0 % | −9.2 % |
| link rate | 70 | 0.5 | −0.1 % | −0.5 % |
| link rate | 70 | 0.7 | −0.1 % | −0.3 % |
| link rate | 700 | 0.7 | 0.0 % | 0.0 % |
| link rate | 5000 | 0.7 | 0.0 % | 0.0 % |
| link rate | 70 | 0.9 | −2.5 % | −6.0 % |
| link rate | 7 | 0.7 | −4.3 % | −9.3 % |

When the number of messages changes from one step to the next (50 and 90 in turn, or a Poisson number of mean 70, at
a utilisation of 0.7), the mean stays within 2 % of the closed form at the mean rate. Under a flood the losses and
the delays are those of the same queue fed a Poisson stream at its real instants (150 % of the capacity on a 2 s
buffer: every message lost while the buffer is full in both; 105 %: mean delay 0.868 s against 0.870 s).

The network generator writes both parameters on a whole network with `"steady_state": true`
([ifm_network_generator.md](ifm_network_generator.md)).

### 1.8. Pause of the servers

`"pause": {"start": t0, "end": t1}` stops every server of the queue from `t0` to `t1`, two simulation times
(`relative_times` counts them from the command, section 1.4). The contingency pattern `stall` sets it
([ifm_configuration.md, section 7.2](ifm_configuration.md#72-patterns)).

- **Nothing is served during the pause.** A message that arrives waits in the buffer. A message in service when the
  pause starts stops there and takes up after the end what was left of its service. No message leaves the servers in
  between.
- **From the end the queue is served at its capacity**, in the order of the arrivals: what was waiting when the pause
  started, what arrived during it, then what arrives afterwards.
- **The buffer holds what is in the element, not the wait for the end of the pause.** `max_backlog_seconds` and
  `max_queue_bytes` count the work left to do ahead of a message plus its own service, `max_queue_messages` the
  messages present. A message alone in the element is kept whenever it arrives, and a buffer of 0.71 s of work holds
  0.71 s of work whatever the length of the pause.
- **A background load keeps arriving.** During the pause its backlog follows *dB/dt = rho(t)* instead of
  *rho(t) - 1* (section 1.2): a flood fills the buffer faster, and a load below the capacity, which makes no backlog
  while the servers work, makes one. That backlog is served before the messages that arrived behind it.

Example: a link of 570 kbit/s that carries 54 messages of 300 bytes per second (4.21 ms each) with a buffer of
0.71 s, paused for 10 s. The buffer holds 168 messages, 0.707 s of work: it is full 3.1 s into the pause, the 372
messages that arrive during the rest of it are lost, and the 168 leave in the 0.71 s that follow the end. The same
with the buffer given as 50 587 bytes or as 168 messages.

The queue follows the clock of its servers, which stops during a pause. The busy periods of the servers are kept in
that clock: the work ahead of a message is read as without a pause, and the pauses that the message meets before its
departure are added to its delay. A pause that no message can meet any more is taken out and the queue is then the
same as one that never had a pause. A queue without a pause does none of this and pays nothing for it per message
(section 3).

With `coupling_step` a message meets the pause at the instant at which it meets a contingency (section 1.7): the
messages sent at the end of a step that lies in the pause are held. Every message that meets the pause is counted in
the buffer from the same instant of the schedule, whatever its place in the stream of the element, so the buffer holds
the same number of messages as without `coupling_step`, to one or two messages.

An element in steady state (section 1.7) is simulated from the command that brings the pause until what was held has
left, then goes back to its steady state and keeps nothing of the pause.

**A delivery time that the queue has given does not move, and the queue does not give one that waits for a pause.**

- A message that the element processed before it received the pause keeps its delivery time, also when that time
  falls in the pause. Its work stays ahead of what arrives during the pause.
- A message whose delivery time depends on a pause that is not over at the latest send time the queue has seen is
  held: one whose work, from the instant it meets the queue, is not done before a pause starts that is not over. This
  includes a message that arrives after the end the pause has then, behind work the pause delayed. It counts in the
  buffer and takes its place in the schedule of the servers like any message, and only its delivery time stays open.
  The element keeps it and asks the queue again at the end of the pause (`release()`). At the natural end the time is,
  to the last bit, the one that a queue that does not hold gives at once, and so is the propagation delay as long as
  the description does not change: the propagation delay is computed with the description in force at the release.
- A pause can be ended early, by `"pause": null` in an `update` or, when a `stall` set it, by the pattern `clear`, or
  replaced by a longer, a shorter or a later one. While a pause is to come, a queue that holds keeps a copy of
  itself, made at the command that brings the pause (for a pause that starts later, before it begins), and a log of
  the inputs of every message and every command it receives from then on: the send and arrival times, the kind and
  the TASE.2 type of a message, whether the queue lost it, held it or gave it its time; the description a command
  left. A command that moves the pauses, while a held message waits for one or while a message of the log has not
  arrived at the command, puts the copy back with the pauses as the command leaves them and schedules the log again,
  in the same order, with the ordinary code of the queue. The servers are then those of a queue that had these pauses
  from the command that brought the first: each serves one message at a time, and the messages that the queue
  schedules after the command are placed as in that queue. Only the times of the held messages come from this second
  pass. A message that the queue did not hold, or has already let go, keeps its delivery time, even when a moved
  pause now covers its arrival: the servers do its work where the second pass places it, after the pause. A message
  that the queue lost stays lost, so a message lost while the buffer was full under a long pause is still lost after
  a `clear`, and the messages behind it find more room than in a queue that had the short pause from the start; a
  held message that the second pass loses (a longer pause puts it beyond the buffer) is lost then, counted in
  `dropped`, and the element drops it. None leaves before it reaches the queue plus its service.
- The log keeps only what a command can still change. A command changes the pauses from its own time on, which is no
  earlier than the latest send time the queue has seen. A message that has arrived by then (one step of the fluid
  integration before, with a background: the backlog is integrated on its grid up to one step past the instant
  asked) has met the servers in a clock that no later command changes: its place in the schedules, the work ahead of
  it, its service and the decision to lose it are those of a second pass, and only the instant at which its work
  ends can move. Once the log has 256 entries, the queue folds into the copy the run at the head of the log that has
  arrived, by putting the copy back and scheduling that run again, then the rest, which gives the queue back as it
  was (tested byte for byte on eleven queues). A held message folded into the copy stays movable: the instant at
  which its work ends in the clock of the servers does not change, and a command gives it the simulation time of
  that instant over every pause from the instant it met the servers on, as the pauses really were up to the
  command and as the command leaves them after, as a second pass does. A pause that is over is taken out of the
  copy by a fold (and the schedules set forward); the folded messages that wait go past it then, as the second
  pass goes past it on its way to the end of their work, and keep where they stand. The times are those, to the
  bit, of a queue that never folds (tested on eleven queues, spread arrivals and floods among them, with up to five
  commands, folds from 2, 8 and 256 entries on). A part is
  folded when it is half of the log or more, or when the log has 131 072 entries; else the next try waits for twice
  the length, up to 131 072. The log thus stays under 256 entries when the messages arrive as they are sent, and
  never has more than 131 072 entries (32 bytes each: 4 MB). When, at a try, more than 65 536 entries of the log
  are behind one that has not arrived, the queue gives up; the entries behind are about the messages received per
  second times the longest delay upstream (1000 messages per second with 3 s upstream: a log under 12 100 entries, about four times those on their way;
  with 60 s and a `history_window` of 100 s: 131 071 entries, no give-up; tested). On a give-up, the held messages get the times that the pauses as they
  are then give them, for good: a later command moves neither them nor the work of the messages then on their way,
  and `state()` counts it as `held_given_for_good`; the queue keeps a new copy for what it holds after. At the
  largest log, a second pass (a command that moves the pauses) takes about 7 ms on one server (0.053 µs an entry;
  1 ms at 16 384 entries), and so does a fold, on the message that triggers it, at most once per 65 536 messages
  (probe of the cost table: a queue filled at 1000 messages per second, the time of each message and of the
  command). The copy keeps the background on its grid up to the latest arrival, so it grows with the longest delay
  upstream (measured with the default `fluid_step`: 16 kB without a delay, 18 kB with 3 s, 23 kB with 10 s, 40 kB
  with 30 s, 63 kB with 60 s, 74 kB with 75 s). A held message costs the queue 48 bytes while it waits. Nothing is folded after a message reached the
  queue without going through the log (in its steady state: a second pass would not come out the same), nor while
  the arrivals run more than `history_window` ahead of the send times: the log then grows to 131 072 entries and
  the queue gives up (54 messages per second with one a second 80 s on its way and the default 60 s: no fold, a log
  of 10 450 entries after 190 s of stall).
- What the second pass does not reproduce: in its steady state with messages on their way, what is scheduled again
  is simulated to the end of the log, where a queue that had the final pause from the start goes back to its steady
  state at the end of that pause; the times then differ (in a test with 3 s of upstream delay, a `clear` 4 s into a
  pause of 10 s: by up to 14 ms, and by up to 0.73 s with `coupling_step` 1). Without messages on their way they are
  equal, bit for bit (tested). With a background, the backlog of the fluid step in which the copy is made is
  integrated with the pauses known then.
- Tested on eleven queues (one server with and without a buffer, three servers, spread arrivals, a flood with a small
  and a large buffer, a buffer in messages, sparse arrivals; messages delayed upstream) and nine sequences of commands
  (a `clear`, a shorter, a longer, a longer then a `clear`, a longer then a shorter, a later pause, a later pause then
  a `clear`, a `clear` then a new pause, the same end again), with the log folded from 256 and from 8 entries on:
  where the losses are those of the reference, every message has the time the reference gives it. The comparison
  keeps the propagation delay unchanged: a held message takes the one of the description in force at its release.
  When the element lets the messages go, it applies its integrity functions as they are then and passes each one on
  along its path.

The queue holds only when its owner asks for it (`setHolding()`): the elements of a network do, a queue used on its
own (the benchmarks) does not and gives every time at once.

A description has one pause. A new one sent while a pause is in progress ends it at the command and starts at its own
`start`, or at the command when `start` is earlier. `state()` gives `paused_until` during a pause, and `busy_until` is
then the instant at which the servers will have done the work they hold.

## 2. Validation

`Orchestrator/ifm-models/tests/test_queueing.cpp` (fixed seeds):

| Property | Test | Reference | Tolerance |
|---|---|---|---|
| M/M/1 | lambda 70/s, mean service 10 ms | T = 1 / (mu - lambda) = 33.3 ms | 4 % |
| M/D/1 from link rate | 100 B at 80 kbit/s, lambda 70/s | Pollaczek-Khinchine, 21.7 ms | 3 % |
| M/M/2 | lambda 150/s, mu 100/s per server | Erlang C | 4 % |
| M/M/1/K | K = 5, rho = 0.9 | P_block = (1 - rho) rho^K / (1 - rho^(K+1)) | 5 % |
| Tandem (composition) | two exponential servers in series | Jackson / Burke: sum of the M/M/1 sojourns | 4 % |
| Shared element (consistency) | two Poisson sources on one server | both see 1 / (mu - lambda1 - lambda2); 2x slower than alone | 5 % |
| Out-of-order arrivals | section 1.1 | exact event-driven FIFO queue | 8 % on the mean |
| Burst serialisation | 35 messages at one instant on 64 kbit/s | network calculus b / R + T, reached | exact |
| Flood | 120 % on [10, 20) | backlog 2 s at 20, drains at 1 s/s | exact |
| Flood and capacity | 150 % on [10, 30) on a link at its rate, at half its rate, and whose rate falls at 30 | same backlog, drained at 1 s/s | 1e-9 |
| Full buffer | 1.5 s buffer under a flood | losses while full, admission after draining | exact |
| Reproducibility, dump/restore | same seed, dump in the middle of a flood | identical trajectory | exact |
| Pruning cost | 2 million messages, 60 s history | not quadratic | < 1 s |
| Chunked schedule | 6 random workloads, in order to heavily out of order, with and without pruning, with and without the position of the plan, with both ways of searching; batches of a coupling step and spread arrivals at loads 0.3, 0.7 and 0.95; 70 chunks grown, forgotten, merged and split; dump/restore | reference implementation (one sorted vector) | exact, bit for bit |
| Sizes per class | signalisation type, then kind, then default; mixed burst | computed service times | 1e-12 |
| Equal sizes | sizes all equal to the default | same queue without sizes | exact |
| Buffer in bytes | 600 bytes on 64 kbit/s, burst of 15 | 10 served | exact |
| Live flood | `update` with only the background load, relative times | backlog growth and drain | 1e-9 |
| Live change of parameters | scheduled messages, backlog and counters kept; refused change leaves the queue as it was | computed delays | exact |
| Validation only | `apply` false | untouched twin queue | exact |
| Dump/restore after a live change | dump in the middle of a live flood | identical trajectory | exact |
| Ranked instants | 7 random workloads (in order, out of order, equal instants, with and without forgetting, dump/restore), each also with every instant recorded where its count found it, and bursts alternating small and large collections | plain sorted vector | exact |
| Message buffer on a shared element | 40 sources, 20 000 messages out of order, history forgotten every step, messages carried across steps | count over every accepted message | exact, each loss decision |
| History | 100 s at 1000 messages/s with a message buffer | at most 2500 entries kept | |
| Pruning neutrality | flooded queue with and without pruning | same delivery times | exact, bit for bit |
| Closed-form wait | one server (exponential, constant service), three servers | Pollaczek-Khinchine, Erlang C, the generator analysis | 1e-12 |
| Steady state | about 200 000 messages in batches of one step: link rate, exponential service, three servers | closed-form mean; share of messages that do not wait; exponential law at three points | 2 %; 0.01; 0.005 |
| Steady state, no buffer loss | buffer far below the batch of a step | no message lost | exact |
| Flood on a steady-state element | `ddos` for 20 s, no `clear`; `ddos` then `clear`; `ddos` sent twice; flood written in the description | simulated, losses, back to the steady state after the drain, nothing kept afterwards | closed-form mean within 5 % afterwards |
| Overload during a reduced capacity | half the capacity for 20 s at a utilisation of 0.7 | 8 s of work served before the steady state | delay above 5 s at the end of the pattern |
| Out of order around the end of a pattern | messages that arrive after the end, or after the drain, processed before the last batches of the flood | same losses as in order | exact |
| Latency on a steady-state element | 0.2 s for 100 s | stays in steady state, mean 0.2 s higher | 0.004 s |
| Spread arrivals | eleven operating points: exponential service and link rate, 7 to 5000 messages per step, utilisation 0.5 to 0.9, 400 000 messages or more each | closed-form mean; 99th percentile of the same queue fed a Poisson stream | 3 % and 5 %; 8 % and 12 % at a utilisation of 0.9; 10 % and 15 % at 7 messages per step |
| Spread arrivals, traffic | 50 and 90 messages in turn, a Poisson number; half the traffic; ten times the traffic in one step; one message every third step, then a silence; 21 messages every third step; three sources behind 0, 30 and 400 ms; a step of half and of twice the period | closed-form mean at the observed rate; backlog of the burst | 4 % to 10 % |
| Spread arrivals, contingency | flood that fills a 2 s buffer in 4 s, 20 seeds; half the capacity for 50 s and messages that arrive 10.3 s after they were sent | no loss before the flood, every message lost while the buffer is full; the service of the instant of arrival | exact |
| Spread arrivals, start | steady-state element made simulated by a pattern, 3000 runs; again after a return to the steady state, 600 runs | closed-form mean in the first and in the second step | 6 %; 12 % |
| Spread arrivals, buffer | flood on a 0.71 s buffer | no accepted message waits more than the buffer | exact |
| Spread arrivals, send times without information | 200 000 messages all sent at 0, with and without a declared load | bounded history; delays of single arrivals | 20 % of the closed-form mean |
| Reduced capacity on a service time | fixed service, factor 0.5 and 0.25, `clear`; exponential service at half capacity | computed delays; M/M/1 sojourn | 1e-12; 12 % |
| Description after a `clear` | six queues, one to three patterns each, then `clear` | the description before the first pattern | exact |
| Dump/restore | in steady state, across a change of mode, with spread arrivals in the middle of a step during a flood | identical trajectory | exact |
| Clock of the servers | two pauses; time lost, instant at which work is done, place of a message, with and without spread arrivals; 70 chunks of busy periods and of ranked instants set forward | computed values; the same answers later | exact; 1e-9 |
| Pause, buffer | 54 messages per second of 300 bytes on 570 kbit/s, pause of 10 s, buffer of 0.71 s given in seconds, in bytes and in messages | plain event-driven server: 168 messages held, the rest lost, delivered from the end on | 1e-9; exact loss decisions |
| Pause, service | message in service at the start; pause shorter than a service; three servers; message processed before the pause was known | plain event-driven server; computed delivery times | 1e-9 |
| Pause, out-of-order arrivals | 2000 messages, every other one 0.4 s late, around a pause of 3 s | plain schedule with the pause reserved as a busy period | 1e-9 |
| Pause under a flood | 80 % of the capacity, pause of 5 s that ends while the flood is still in force, 3 s buffer; start between two steps of the integration | backlog 0.8 s per second of pause, full buffer, drained at 0.2 s per second | 1e-9; one step of the integration |
| Pause ended early | `"pause": null` in the middle; a pause replaced; a pause not started given up | servers busy from that instant with what was held; computed delays | 1e-9 |
| Pause, held messages | the link above and eight other queues (three servers, spread arrivals, steady state, steady state with spread arrivals, flood with a buffer, message buffer, batches, out-of-order arrivals); a pause that ends by itself, ended by `clear`, shortened, lengthened, given with a delay; messages whose work ends before a later pause; a message that arrives after the end behind held work, at the end, after a `clear` and after a longer pause; a `ddos` during a stall that is cleared, shortened and lengthened; a `ddos` that rises before a stall is shortened, with a message behind held work; a pause taken out while messages are held, then a `clear`; eleven queues (one server with and without a buffer, three servers, spread arrivals, a flood with a small and a large buffer, a buffer in messages, sparse arrivals; messages delayed upstream) under nine sequences of commands, with the log folded from 256 and from 8 entries on; a `clear` and a later pause with messages on their way; a message given its time before a pause moved earlier; 120 000 messages under a pause of 600 s, with and without a buffer, arriving when sent and 3 s later; 1000, 200, 100 and 54 messages per second with one per second 4.2, 25, 45 and 80 s on its way, a pause of 600 s cleared after 30 to 190 s; three to five commands on folded messages (a later pause, longer, `clear`; shorter, longer, shorter; `clear`, a new pause, `clear`; a delayed pause moved earlier twice; a pause ended early by a later one, then longer, then `clear` or not; five commands) on the eleven queues, folded from 2, 8 and 256 entries on; a pause ended early by a later one, then longer, at 200 and 1000 messages per second on one and three servers; 1000 messages per second with one per second 30 s on its way under a stall lengthened, then cleared or not; Poisson arrivals 3.5 s on their way under a stall cleared early; 140 000 messages 50 and 75 s on their way; a steady state without messages on their way, `clear`; a message lost under a long stall, then a `clear`; a held message that a longer stall puts beyond the buffer; no memory kept once nothing is held; the size of the queue | at the end, the same queue that does not hold; otherwise a queue that does not hold and knows from the first command the pauses as the last one leaves them (out-of-order arrivals: the losses and the times of what is not held); where the losses differ, the cases are listed; one server: no two departures closer than one service (with a flood, no more than in the reference); none before its arrival plus its service; computed times; held messages in the dump; every fold leaves the queue as it was; a log under 256 entries (12 288 with 3000 messages on their way, 131 072 in any case) and a copy under 32 kB; the same times, to the bit, as the queue that never folds (also in the sweep folded from 8 entries on), none sent after a pause began leaving while one is in force, and no `held_given_for_good`, under 65 536 entries behind a message on its way; above, `held_given_for_good`, held messages that a `clear` does not move then, and the same times after a dump | exact at the end; 1e-9; bytes of the state |
| Pause, held messages on a network | a link of the 4-bus network under the event loop: end of the stall, `clear` of the link and of the network, a shorter and a longer stall, a stall that starts after the command, a measurement and a command held by a node, two elements in a row, an integrity contingency at the departure, dump and restart, another delay function (also before the message reaches the element), a command from another thread, an RTU that keeps a state, a general interrogation held by the RTU; messages behind held work after a `clear`, a longer stall and a stall that starts after them; `latency` and `degraded_capacity` set during the stall; a new description that keeps the stall; a held message at its destination; a held message that a longer stall loses; a path that repeats its destination; a router stalled behind a link, cleared after it; no memory kept once nothing is held | the times of a queue that does not hold; computed times; nothing left armed, but for one callback that does nothing at the end a stall had before a `clear` (an element does not take a callback out of the event queue) | exact; 1e-9 |
| After a pause | 7000 Poisson arrivals, exponential service, pause of 3 s | the same queue without a pause, once what was held has left; nothing kept | 1e-9 |
| Pause, history | 60 s of pause at 1000 messages/s with a 500-message buffer; out-of-order arrivals around two pauses with and without forgetting | at most 2500 entries kept; same delivery times | exact; 1e-9 |
| Pause, spread arrivals | the link above with `coupling_step`, 20 seeds | no loss before, 168 messages held to within 2, every message lost while the buffer is full; each held message leaves after the end, behind the work ahead of it | 3 services |
| Pause, steady state | declared load on the link above, in batches and with spread arrivals | simulated from the command, back to the steady state after the drain, nothing kept | closed-form mean within 5 % afterwards |
| Pause or flood, steady state, spread arrivals | a stall of 4 s, a flood at 150 % for 10 s; messages that arrive 0, 0.3 and 3 s after they are sent; 20 seeds | in the second after the end, the mean time in the element of the same queue without a steady state | 30 % |
| Pause, dump/restore | in the middle of a pause under a flood with a message buffer; in the middle of a step and of a pause with spread arrivals | identical trajectory and state | exact |

Cost per message on one element, one core (`bench_functions`, AMD Ryzen 9 9900X VM): 37 ns with a link rate, 65 ns
with an exponential service and a message buffer, 42 ns with a fluid flood, 61 ns with out-of-order arrivals.

## 3. Performance at national scale

`Orchestrator/ifm-models/tests/bench_national.cpp` drives the delay functions of a synthetic graph with the orders of
magnitude of the national case: 6000 substations and 500 000 messages per simulated second. Every substation emits
its batch at each coupling step, as the orchestrator does; batch sizes are skewed (0.25 to 4 times the mean) and every
link has its own propagation delay. Two shapes: a **star** (every RTU linked to the SCADA, the shape of the national
configuration used today) and a **tree** (100 RTUs per ARP, the shape of the 4-bus example). Emission is grouped by
substation, which makes a shared element see arrivals far out of order, or interleaved.

The figure that matters is the CPU time of the delay path per simulated second, on one core (30 simulated seconds,
AMD Ryzen 9 9900X VM, `-O3`). Real time needs it well below 1, because the orchestrator also routes, logs and publishes
every message.

| Scenario | CPU s per simulated s | ns per message | Memory kept |
|---|---|---|---|
| star, legacy `fixed` delay (reference) | 0.001 | 2 | 0.1 MB |
| star, queue on every RTU link | 0.007 | 14 | 1 MB |
| star, queue with sizes per class | 0.007 | 15 | 1 MB |
| star, queue with a 200-message buffer | 0.009 | 19 | 12 MB |
| star, 600 links flooded (configured) | 0.007 | 15 | 10 MB |
| star, sizes, byte buffer, 600 links flooded by live command | 0.008 | 15 | 10 MB |
| star, plus a queue on the SCADA node (shared, grouped emission) | 0.037 | 74 | 3 MB |
| same, interleaved emission | 0.022 | 45 | 1 MB |
| same, SCADA queue with a buffer in seconds | 0.037 | 74 | 3 MB |
| same, SCADA queue with a 50 000-message buffer | 0.12 | 247 | 12 MB |
| same, RTU links and SCADA queue simulated with spread arrivals | 0.036 | 71 | 19 MB |
| tree, legacy `fixed` delay (reference) | 0.002 | 4 | 0.1 MB |
| tree, queue on every RTU and ARP link (shared, grouped) | 0.031 | 61 | 2 MB |
| same, interleaved emission | 0.021 | 42 | 1.5 MB |
| tree, queues with sizes per class | 0.031 | 62 | 2 MB |
| tree, message buffers on every RTU and ARP link | 0.087 | 174 | 25 MB |
| tree, every RTU and ARP link simulated with spread arrivals | 0.034 | 69 | 20 MB |
| tree, every RTU and ARP link in steady state | 0.015 | 30 | 0.1 MB |
| same, 600 RTU links flooded by live command and simulated meanwhile | 0.015 | 31 | 5 MB |
| star, 2 s buffer, 600 links stalled for 10 s by live command | 0.008 | 16 | 1 MB |
| tree, steady state, 600 RTU links stalled for 10 s by live command and simulated meanwhile | 0.017 | 33 | 1 MB |
| tree, spread arrivals, 600 RTU links stalled for 10 s by live command | 0.034 | 67 | 20 MB |

A live command costs about 3 microseconds per link (600 links flooded in under 2 ms).

A pause (section 1.8) costs nothing to the queues that have none: only a queue that has a background load tests
whether it has a pause, and the scheduling in the clock of the servers is kept out of the code that the other queues
run. A stalled link costs what a flooded link costs.

A queue in steady state costs one random draw per message, about half of a scheduled queue on the tree, and keeps
no history; what a flood left is released once drained. The cost of a network then grows with the number of elements under a contingency, not with its size.

Arrivals spread over the step (section 1.7) are scheduled in order on every element, shared or not, for one more
random draw per message: about the cost of the same element fed by the grouped batches (0.036 against 0.037 on the
star, 0.034 against 0.031 on the tree).

What made these numbers possible, measured with the same benchmark before the change:

- **Chunked server schedule.** A queue on the SCADA node with grouped emission cost 2.7 CPU s per simulated second: every
  out-of-order message moved all later busy periods of one sorted array. Busy periods are now kept in chunks of 256
  (a binary search over the chunks, then a move inside one chunk), with O(1) paths for in-order arrivals: 0.08.
- **One search per message.** On that element a message was still searched four times: twice to plan it, twice to
  reserve each interval it occupies. The plan now hands the position it found to the reservation: 0.037. The search
  follows the way the arrivals come. The batches of one source after the other are increasing runs, the first steps of
  a binary search repeat from one message to the next, and a search with branches is the fastest. Instants in no order
  (the messages of a burst that the stream of an element cannot place, section 1.7) make such a branch wrong half of
  the time and find nothing in the cache: they are searched without a data-dependent branch, around their expected
  place in the chunk, through an index over the chunk ends once there are many. The delivery times are the same to the
  last bit: every row of the benchmark prints a checksum of them, which none of this changed.
- **Exact pruning** (section 1.5). A 200-message buffer on every link kept 312 MB after 30 s and was still growing:
  12 MB now.

- **Ranked instants for the message count.** With a 50 000-message buffer on the SCADA node, counting the messages
  present at the arrival of an out-of-order message scanned a sorted list of stays, and recording one moved it: 16 CPU s
  per simulated second. The arrival and departure instants are now kept in two rank structures (sorted chunks, a
  Fenwick tree over the chunk sizes), and the count is a difference of two ranks: 0.23, with the same losses and
  delays. With searches without a data-dependent branch, and an arrival recorded where its count found it: 0.12. Up to 512 instants stay in one plain vector, so a link that carries one substation's traffic costs what it
  did (17.3 ns per message against 16.8 before, same run).

A buffer counted in messages on a shared element fed out of order still costs about three times a buffer in seconds
or bytes on the same element (0.12 against 0.037): three more searches in memory that is not in cache. Both leave a
wide margin for real time.

## 4. 4-bus example

`docs/orchestrator/examples/4Bus/cyber_config_queueing.json`: RTU to ARP links at 64 kbit/s (10 ms propagation, 5 s
buffer), ARP to SCADA links at 256 kbit/s (5 ms propagation, 2 s buffer), 60-byte messages.
`scenarios_queueing.json`: at t = 40 s a flood on the `ARP_1` to `SCADA` link, ramping from 0 to 150 % of its capacity
over 10 s, held until t = 60 s (`relative_times`). With `[information_flow_model] seed = 20261115` and 100 simulated
seconds:

- **Bursts are serialised.** Before the flood, substation_1's 35 measurements of a coupling step arrive between 24.375
  and 279.375 ms (7.5 ms per message on the RTU link, plus propagation and the ARP link), exactly the network-calculus
  bound. Substations 2 and 4 wait one more service of the shared ARP link (1.875 ms) behind their neighbour's first
  message: the paths through a shared element are coupled.
- **The flood slows only the paths through the flooded link.** The mean delay of substations 1 and 2 rises from 0.15
  and 0.09 s to 2.06 and 1.97 s as the backlog builds once the flood exceeds 100 % (t = 46.7 s); substations 3 and 4,
  behind `ARP_2`, are unchanged at 0.09 and 0.10 s.
- **A full buffer loses messages.** Every message of substations 1 and 2 sent between t = 53 and 59 is lost (the 2 s
  buffer is full from t = 52.3 s); after the flood stops at t = 60 s the backlog drains at 1 s per s and the delays
  are back to normal at t = 63 s.
- **Reproducible.** Two runs with the same seed give identical `_MeasurementReceived` tables.

Host-run note: when another simulation already holds the Dynawo ZMQ ports 5555/5556 on the host (they are hard-coded),
the orchestrator can run in a private network namespace without root with
`pasta --config-net -T <nats port>,<clickhouse port> -- bash -c "exec orchestrator_exec --from-toml config.toml"`.

The same flood can be sent live during a session: `Orchestrator/ifm-models/tests/live_gm_driver.py` (plan `queue`)
sends it on the Game Master interface as an `update` with only the background load, then changes a message size and
resets a link at another rate. It also sends an unknown class of message and an update on an element without a queue,
which are refused.

## 5. Known limits and next steps

- Sizes are per class of message (signalisation type or kind), not per signal identifier (section 1.3).
- `max_queue_messages` on a shared element fed out of order costs about three times a buffer in seconds (section 3).
- The link rate is evaluated at the arrival of each message, and the backlog of a flood is counted in seconds of work
  (section 1.2): a change of capacity acts on what arrives after it, not on the work already queued.
- A fluid background below capacity creates no waiting; stochastic cross traffic is not modelled yet (a Poisson
  background generator would add it at a cost proportional to its rate).
- A live change that removes a server drops the messages scheduled on it.
- A delivery time that a queue has given does not move (section 1.8): a message given its time before a pause was
  moved earlier keeps it. A loss is decided once: after a `clear`, a message lost under the longer pause stays lost.
  When more than 65 536 entries of its log are behind a message on its way to a stalled element (about the messages
  per second times the longest delay upstream), the queue gives up and the held messages get their times for good. A
  log of 131 072 entries costs 4 MB and about 7 ms for a command that moves the pause.
- `history_window` bounds how far behind the latest arrival a message may arrive. A message that arrives further
  behind meets the queue after it dropped that history, pauses included, whether it holds or not: with a pause of
  100 to 290 and one message a second 80 s on its way among 54 a second that arrive when sent, the default 60 s lets
  1073 messages sent from 270 leave before 290, inside the pause. Set it above the longest delay upstream.
- A queue has one pause at a time, and a pause stops every server: one server out of several cannot be paused alone.
- The path of a message is applied when it is sent, so a pause acts on the messages sent from the command on, and
  those that reach the element after its end do not wait for it. With `coupling_step` a simulated element delays them
  all the same, because the pause is placed in the stream of the element; an element in steady state does not once
  the messages take the length of the pause or more to reach it. Measured on the link of the example above with a
  pause of 4 s, as the mean time in the element of the messages that arrive in the second after its end: with
  messages delayed 3.9 s upstream, 0.31 s simulated and 0.35 s in steady state; delayed 4 s, 0.31 s simulated and
  0.007 s in steady state; without `coupling_step`, 0.01 s and 0.007 s in both cases.
- `max_queue_bytes` needs a constant link rate.
- A network-calculus bound checker is not implemented. The steady state of a whole cyber configuration is computed by
  the network generator for a tree with one sink.
- The steady state of a queue uses its declared load (section 1.7). When an outage upstream removes traffic, the
  elements downstream keep their nominal delay, too high by at most their wait at the nominal load; a simulated
  element sees the messages that reach it, so a pattern that makes such an element simulated (`degraded_capacity`
  with a factor of 1) gives it the delay of the traffic that is left. The steady state has no transient: an element
  shows its nominal delay from its first message.
- In steady state the delays of two messages are drawn independently, so two messages of the same step may leave an
  element in the other order. So may they with spread arrivals: the messages are served in the order in which they
  reach the element, but each adds its own time in the element to its arrival. A queue simulated without
  `coupling_step` does not reorder.
- With spread arrivals every simulated element runs its own stream: the correlation between the departures of one
  simulated element and the arrivals of the next is not kept, which is also the assumption of a Jackson network. A
  live change restarts the flood backlog at the instant of the command; instants read before it take that value.
- With spread arrivals an element takes its traffic for a steady stream at the rate it observes (section 1.7). A
  change of traffic is followed in about four steps; a burst is kept as one only beyond about twice the messages of a
  usual step; messages sent every few steps are spread over the time between two sendings. Within a step, the
  messages that reach the element first meet a contingency first. The delays are a few per cent short at a
  utilisation of 0.9 or with fewer than ten messages per step, and 12 % to 20 % short with two or three messages per
  step at a utilisation of 0.7.
- The stream of an element follows the send times of its messages. For a caller whose send times carry no information
  every message is scheduled on its own in the step that ends at its arrival: the mean delay is then up to 17 % above
  the closed form with a constant service, and below it with few messages per step.
- History relies on send times not being ahead of the simulation time (section 1.5); every emitter of the orchestrator
  satisfies this.
