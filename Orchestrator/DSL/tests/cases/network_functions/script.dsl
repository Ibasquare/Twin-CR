// Any delay or drop function of the information flow model: its type, then its parameters by name, as the cyber
// configuration file writes them. A function given as a parameter is written the same way.

// A queue in steady state: the delays are drawn from its steady state while nothing acts on it
after 1 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay queue(link_rate_bps: 128000, message_size_bytes: 300, propagation_delay: 0.02, max_backlog_seconds: 2,
              offered_messages_per_second: 40, coupling_step: 1 s);

// Only the listed parameters of the queue the link has; 'none' removes one
after 2 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay queue(update: true, offered_messages_per_second: 30, max_backlog_seconds: none);

// A queue described by a service time, on a node, with a size per class of message
after 3 seconds, change network characteristics
  node "ARP_2",
  delay queue(service_time: exponential(mean: 0.002), servers: 2, propagation_delay: 0.001);

after 4 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  delay queue(link_rate_bps: 64000, message_sizes_bytes: (TS: 60, TM: 300, control: 80));

// A random delay, a delay that varies in time
after 5 seconds, change network characteristics
  link from "substation_2" to "ARP_1",
  delay lognormal(mean: 0.05, stddev: 0.02, fifo: true);

after 6 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  delay fixed(delay: ramp(start: 100, end: 160, from: 0.1, to: 2));

// Loss processes: bursts, outages and repairs, a selection of the messages, several at once, a rate that changes
after 7 seconds, change network characteristics
  link from "substation_4" to "ARP_2",
  drop gilbert_elliott(mean_good_duration: 1 min, mean_bad_duration: 2 s, p_loss_bad: 0.5);

after 8 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  drop outage_repair(up_duration: exponential(mean: 1 h), down_duration: lognormal(mean: 15 min, stddev: 10 min),
                     start_up: true);

after 9 seconds, change network characteristics
  node "ARP_1",
  drop selective(kinds: [control], share: 0.3, per: destination);

after 10 seconds, change network characteristics
  node "SCADA",
  drop combined(functions: [random(value: 0.01), selective(topics: ["substation_1"])]);

after 11 seconds, change network characteristics
  link from "SCADA" to "ARP_1",
  drop random(value: step(time: 300, before: 0, after: 0.3));

// 'none' removes the function of the element
after 12 seconds, change network characteristics
  link from "substation_2" to "ARP_1", node "ARP_1",
  delay none,
  drop none;
