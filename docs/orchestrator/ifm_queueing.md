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

- **Service time** *s*: `message_size_bytes * 8 / link_rate_bps` (transmission on a link), or a `service_time`
  distribution (processing in a node: an RTU, a gateway CPU). The rate and every distribution parameter may vary in time.
- **Work ahead**: the IFM messages already scheduled on the servers, plus the backlog of an optional fluid
  `background_load` (cross traffic or a flood not represented by IFM messages).
- **Buffer**: a message is lost when it finds `max_queue_messages` messages in the element (waiting or in service), or
  when the work ahead of it plus its own service exceeds `max_backlog_seconds` (a buffer of *B* bytes on a link of
  rate *R* holds *8B/R* seconds of work).

```json
{"type": "queue",
 "link_rate_bps": 64000, "message_size_bytes": 60,
 "servers": 1,
 "propagation_delay": 0.01,
 "max_queue_messages": 50,
 "max_backlog_seconds": 2.0,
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

### 1.3. Core interface

Losses in a queue need one addition to the core interface (`DelayFunctions.h`): `applyWithLoss(info)` returns true when
the delay function loses the message; the default implementation calls `apply()` and returns false, so every existing
delay function is unchanged, and `CommunicationElement::genericApply` drops the message when it returns true. This is
the only core change of track B (9 lines in 2 files).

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

Cost per message on one core (`bench_functions`, AMD Ryzen 9 9900X VM): 88 ns with a link rate, 157 ns with an
exponential service and a message buffer, 68 ns with a fluid flood, 83 ns with out-of-order arrivals, i.e. 6 to 15
million element applications per second.

## 3. 4-bus check (2026-11-15)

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

## 4. Known limits and next steps

- One message size per element: measurements and controls of different sizes are not distinguished yet.
- The link rate is evaluated at the arrival of each message.
- A fluid background below capacity creates no waiting; stochastic cross traffic is not modelled yet (a Poisson
  background generator would add it at a cost proportional to its rate).
- Replacing a queue with a Game Master command creates a new, empty queue (the backlog of the old one is forgotten).
- The analytic network-level tools of the plan (Jackson/BCMP steady state over a whole cyber configuration, a
  network-calculus bound checker) are not implemented; the same theory is used as test oracles above.
- History of 60 s (`history_window`): a message arriving more than that before the latest arrival sees a free server.
