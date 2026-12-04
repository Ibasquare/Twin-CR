# Information flow model: queueing (track B of issue #88)

This page documents the `queue` delay function of `Orchestrator/ifm-models` (branch `88_ifm_queueing_networks`,
stacked on track A, see [ifm_stochastic_processes.md](ifm_stochastic_processes.md) for the model interface, the time
functions and `relative_times`).

With track A, delay and loss are drawn independently for every message. A queue gives an element a state shared by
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
 "fluid_step": 0.01,
 "history_window": 60}
```

Give either `link_rate_bps` (with `message_size_bytes`, default 64) or `service_time` (any distribution of
[ifm_stochastic_processes.md](ifm_stochastic_processes.md#23-delay-functions), e.g. `{"type": "exponential", "mean": 0.002}`).
All other fields are optional. `background_load` is the offered work per second as a fraction of the capacity (1.5 =
a flood at 150 %) and needs a single server; `relative_times` works as for the other functions, so a trainer can start
a flood "now, ramping up over 10 s".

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

### 1.5. History kept in memory

A queue keeps the busy periods of its servers so that messages arriving out of order see a consistent state. It only
needs those a future message can still see. A message is sent at or before the current simulation time and never
arrives before it, so nothing will arrive before the latest send time the queue has seen: older history is dropped,
exactly, and a queue keeps about one coupling step of it. `history_window` (default 60 s) remains as a fallback for
callers whose send times carry no information. Dropping history never changes a result, not even in the last bit
(test `ForgettingHistoryNeverChangesAResult`).

### 1.6. Core interface

Track B adds two methods to the core interface (`DelayFunctions.h`), both with a default that leaves every existing
delay function unchanged:

- `applyWithLoss(info)` returns true when the delay function loses the message (default: `apply()`, no loss);
  `CommunicationElement::genericApply` then drops the message.
- `reconfigure(config, current_config, now, apply)` lets a stateful function take a new description in place and keep
  its state (default: not handled, the element replaces the function); `CommunicationElement::setDelayFunction` calls
  it before asking the registry.

## 2. Validation

`Orchestrator/ifm-models/tests/test_queueing.cpp` (16 tests, fixed seeds):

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
| Full buffer | 1.5 s buffer under a flood | losses while full, admission after draining | exact |
| Reproducibility, dump/restore | same seed, dump in the middle of a flood | identical trajectory | exact |
| Pruning cost | 2 million messages, 60 s history | not quadratic | < 1 s |
| Chunked schedule | 6 random workloads, in order to heavily out of order, with and without pruning | reference implementation (one sorted vector) | exact, bit for bit |
| Sizes per class | signalisation type, then kind, then default; mixed burst | computed service times | 1e-12 |
| Equal sizes | sizes all equal to the default | same queue without sizes | exact |
| Buffer in bytes | 600 bytes on 64 kbit/s, burst of 15 | 10 served | exact |
| Live flood | `update` with only the background load, relative times | backlog growth and drain | 1e-9 |
| Live change of parameters | scheduled messages, backlog and counters kept; refused change leaves the queue as it was | computed delays | exact |
| Validation only | `apply` false | untouched twin queue | exact |
| Dump/restore after a live change | dump in the middle of a live flood | identical trajectory | exact |
| Ranked instants | 7 random workloads (in order, out of order, equal instants, with and without forgetting, dump/restore) and bursts alternating small and large collections | plain sorted vector | exact |
| Message buffer on a shared element | 40 sources, 20 000 messages out of order, history forgotten every step, messages carried across steps | count over every accepted message | exact, each loss decision |
| History | 100 s at 1000 messages/s with a message buffer | at most 2500 entries kept | |
| Pruning neutrality | flooded queue with and without pruning | same delivery times | exact, bit for bit |

Cost per message on one element, one core (`bench_functions`, AMD Ryzen 9 9900X VM): 31 ns with a link rate, 57 ns
with an exponential service and a message buffer, 36 ns with a fluid flood, 53 ns with out-of-order arrivals.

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
| star, queue on every RTU link | 0.007 | 13 | 4 MB |
| star, queue with sizes per class | 0.007 | 14 | 4 MB |
| star, queue with a 200-message buffer | 0.009 | 17 | 15 MB |
| star, 600 links flooded (configured) | 0.007 | 14 | 12 MB |
| star, sizes, byte buffer, 600 links flooded by live command | 0.007 | 14 | 12 MB |
| star, plus a queue on the SCADA node (shared, grouped emission) | 0.077 | 154 | 6 MB |
| same, interleaved emission | 0.025 | 50 | 4 MB |
| same, SCADA queue with a buffer in seconds | 0.079 | 158 | 2 MB |
| same, SCADA queue with a 50 000-message buffer | 0.23 | 455 | 14 MB |
| tree, legacy `fixed` delay (reference) | 0.002 | 4 | 0.1 MB |
| tree, queue on every RTU and ARP link (shared, grouped) | 0.055 | 110 | 5 MB |
| same, interleaved emission | 0.023 | 46 | 4 MB |
| tree, queues with sizes per class | 0.056 | 112 | 5 MB |
| tree, message buffers on every RTU and ARP link | 0.15 | 302 | 28 MB |

A live command costs 2.8 microseconds per link (600 links flooded in 1.7 ms).

What made these numbers possible, measured with the same benchmark before the change:

- **Chunked server schedule.** A queue on the SCADA node with grouped emission cost 2.7 CPU s per simulated second: every
  out-of-order message moved all later busy periods of one sorted array. Busy periods are now kept in chunks of 256
  (a binary search over the chunks, then a move inside one chunk), with O(1) paths for in-order arrivals: 0.08.
- **Exact pruning** (section 1.5). A 200-message buffer on every link kept 312 MB after 30 s and was still growing:
  15 MB now.

- **Ranked instants for the message count.** With a 50 000-message buffer on the SCADA node, counting the messages
  present at the arrival of an out-of-order message scanned a sorted list of stays, and recording one moved it: 16 CPU s
  per simulated second. The arrival and departure instants are now kept in two rank structures (sorted chunks, a
  Fenwick tree over the chunk sizes), and the count is a difference of two ranks: 0.23, with the same losses and
  delays. Up to 512 instants stay in one plain vector, so a link that carries one substation's traffic costs what it
  did (17.3 ns per message against 16.8 before, same run).

A buffer counted in messages on a shared element fed out of order still costs about three times a buffer in seconds
or bytes on the same element (0.23 against 0.08): four searches in memory that is not in cache. Both leave a wide
margin for real time.

## 4. 4-bus check (2026-11-15, rerun 2026-12-04)

`docs/orchestrator/examples/4Bus/cyber_config_queueing.json`: RTU to ARP links at 64 kbit/s (10 ms propagation, 5 s
buffer), ARP to SCADA links at 256 kbit/s (5 ms propagation, 2 s buffer), 60-byte messages.
`scenarios_queueing.json`: at t = 40 s a flood on the `ARP_1` to `SCADA` link, ramping from 0 to 150 % of its capacity
over 10 s, held until t = 60 s (`relative_times`). Seed 20261115, natively built orchestrator, 100 s in 23 s wall.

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
- **Reproducible.** Two runs with the same seed give identical `_MeasurementReceived` tables (9522 rows, same hash).

Host-run note: when another simulation already holds the Dynawo ZMQ ports 5555/5556 on the host (they are hard-coded),
the orchestrator can run in a private network namespace without root with
`pasta --config-net -T <nats port>,<clickhouse port> -- bash -c "exec orchestrator_exec --from-toml config.toml"`.

**Rerun and live commands (2026-12-04, Twin-CR, assert-enabled build).** After the changes of sections 1.3 to 1.5 the
run above is bit-identical (9522 received messages, same hash), and so is the stochastic check of track A (8342). The
scheduled flood is now applied in place on the existing queue. The same flood sent live by
`live_gm_driver.py ... queue` during a real-time session (an `update` with only the background load, relative times)
gives delivery times bit-identical to the scheduled run for every message sent before the next command (6522
messages). Later in that session: halving the measurement size on `substation_1` to `ARP_1` changes its batch from
24.375..279.375 ms to 20.625..148.125 ms, the computed values; `"reset": true` at 32 kbit/s on `substation_4` to `ARP_2`
gives 331.875 ms for the last of its 21 messages; substation 3 is unchanged; an unknown class of message and an update
on an element without a queue are refused with explicit messages; no negative delay.

**Message buffers in the orchestrator (2026-12-04).** The same run with `"max_queue_messages": 25` on the RTU links
and 30 on the ARP links (bursts of 35 measurements per substation, two substations per ARP link) delivers 8602 of
the 9900 measurements sent. The rank structures of section 3 and the previous implementation give the same
`_MeasurementReceived` table (same hash).

## 5. Known limits and next steps

- Sizes are per class of message (signalisation type or kind), not per signal identifier (section 1.3).
- `max_queue_messages` on a shared element fed out of order costs about three times a buffer in seconds (section 3).
- The link rate is evaluated at the arrival of each message.
- A fluid background below capacity creates no waiting; stochastic cross traffic is not modelled yet (a Poisson
  background generator would add it at a cost proportional to its rate).
- A live change that removes a server drops the messages scheduled on it.
- `max_queue_bytes` needs a constant link rate.
- The analytic network-level tools of the plan (Jackson/BCMP steady state over a whole cyber configuration, a
  network-calculus bound checker) are not implemented; the same theory is used as test oracles above.
- History relies on send times not being ahead of the simulation time (section 1.5); every emitter of the orchestrator
  satisfies this.
