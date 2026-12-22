// The delay and drop patterns of the information flow model, one statement each: what the Contingency list of the
// IFL viewer sends for the same entry. A pattern is written 'pattern <name>(<parameter>: <value>, ...)' after 'delay'
// or 'drop'; 'delay' and 'duration' are its start and its length, counted from the statement. A number takes a time
// unit where it is a time.
after 1 seconds, change network characteristics
  node "ARP_1",
  drop pattern node_failure(duration: 20 seconds);

after 2 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  drop pattern router_failure(delay: 5 s, duration: 2 min);

after 3 seconds, change network characteristics
  node "ARP_2",
  drop pattern flapping(mean_up: 20, mean_down: 5, duration: 60 s);

after 4 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  drop pattern periodic_outage(down: 2 s, period: 10 s, cycles: 3);

after 5 seconds, change network characteristics
  link from "substation_2" to "ARP_1",
  drop pattern packet_loss(rate: 0.2, mean_burst: 3);

// Selective loss: the commands only, then the measurements of one substation in five, one message in two
after 6 seconds, change network characteristics
  node "SCADA",
  drop pattern selective_loss(kinds: [control], duration: 5 min);

after 7 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  drop pattern selective_loss(topics: ["substation_*"], share: 0.2, rate: 0.5, selection_seed: 7);

// The delay patterns act on the queue of the element
after 8 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern ddos(intensity: 2, ramp: 5 s, recovery: 10 s, delay: 10 s, duration: 1 min);

after 9 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  delay pattern pulsed_flood(period: 10 s, duty: 0.3, intensity: 3, duration: 60 s);

after 10 seconds, change network characteristics
  link from "substation_4" to "ARP_2",
  delay pattern stall(duration: 15 s);

after 11 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  delay pattern degraded_capacity(factor: 0.25, extra_delay: 0.05, recovery: 5 s, duration: 2 min);

after 12 seconds, change network characteristics
  link from "substation_2" to "ARP_1",
  delay pattern latency(extra_delay: 0.3, recovery: 10 s, duration: 60 s);
