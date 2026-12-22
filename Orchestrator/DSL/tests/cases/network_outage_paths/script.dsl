// Outages of a link or of a node, with the traffic rerouted or with no path left: the outage entries of the
// Contingency list of the IFL viewer, and the backup path of an element.

// Router outage, traffic rerouted, on a link without a backup path: the messages are lost during the switchover,
// then arrive later. Both directions of the link in one statement.
after 1 seconds, change network characteristics
  link from "ARP_1" to "SCADA", link from "SCADA" to "ARP_1",
  drop pattern router_failure(duration: 5 s),
  delay pattern latency(extra_delay: 0.05, duration: 2 min);

// The same when the other path has half the capacity
after 2 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  drop pattern router_failure(duration: 5 s),
  delay pattern degraded_capacity(factor: 0.5, extra_delay: 0.05, recovery: 10 s, duration: 2 min);

// Router outage with no backup path: every message is lost
after 3 seconds, change network characteristics
  link from "substation_2" to "ARP_1",
  drop pattern router_failure(duration: 2 min);

// Node outage, a backup takes over (the node has a queue), and node outage without a backup
after 4 seconds, change network characteristics
  node "ARP_2",
  drop pattern node_failure(duration: 5 s),
  delay pattern latency(extra_delay: 0.05, duration: 2 min);

after 5 seconds, change network characteristics
  node "ARP_1",
  drop pattern node_failure(duration: 2 min);

// A backup path given to a link by a statement
after 6 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  backup(switchover: 5 s,
         delay_function: queue(link_rate_bps: 128000, message_size_bytes: 60, propagation_delay: 0.28),
         drop_function: random(value: 0.001));

// On a link that has a backup path, a failure is a rerouted outage: the backup carries after its switchover
after 7 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  drop pattern router_failure(duration: 2 min);

// No path left: the primary path and the backup path fail together
after 8 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  drop pattern router_failure(duration: 2 min),
  backup(drop_function: pattern router_failure(duration: 2 min));

// The backup path changed in place: its switchover, then its drop function removed, then the backup removed
after 9 seconds, change network characteristics link from "ARP_2" to "SCADA", backup(switchover: 2 s);
after 10 seconds, change network characteristics link from "ARP_2" to "SCADA", backup(drop_function: ());
after 11 seconds, change network characteristics link from "SCADA" to "ARP_2", backup none;
