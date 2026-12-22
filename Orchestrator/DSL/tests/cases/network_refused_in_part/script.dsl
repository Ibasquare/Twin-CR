// What the model refuses when a statement comes due is checked on the whole statement before any of it is applied.
// The link from ARP_2 to SCADA loses its queue at 2 seconds.
after 2 seconds, change network characteristics link from "ARP_2" to "SCADA", delay fixed 0.1 seconds;

// Two links, and the second one refuses the pattern by now: the first one does not get it either.
after 4 seconds, change network characteristics
  link from "ARP_1" to "SCADA", link from "ARP_2" to "SCADA",
  delay pattern latency(extra_delay: 0.3, duration: 30 s);

// A stagger: the statement is completed when the change reaches its first element, at 5 seconds, and what waits for
// its tag starts then. The second link would get the change 30 seconds later, after the end of this run.
after 5 seconds, change network characteristics
  link from "substation_1" to "ARP_1", link from "substation_2" to "ARP_1",
  delay pattern degraded_capacity(factor: 0.5, duration: 20 s),
  stagger 30 seconds
  tagged "degraded";

after "degraded" is completed, change network characteristics node "ARP_2", drop pattern node_failure(duration: 5 s);

// Another stagger, whose second link loses its queue at 6 seconds, before its turn at 8 seconds: the model refuses
// the pattern for it then. The link is passed over, the reason is kept, and the run goes on.
after 5 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern ddos(intensity: 2, duration: 20 s),
  stagger 3 seconds;

after 6 seconds, change network characteristics link from "substation_4" to "ARP_2", delay fixed 0.1 seconds;

// A trigger that arms again: its first firing is refused (no queue), which does not end it. The link gets a queue
// again at 9 seconds, and the second firing is applied.
when_rearming load "01_1" output "P" > 200, change network characteristics
  link from "ARP_2" to "SCADA",
  delay pattern stall(duration: 2 s);

after 9 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  delay queue(link_rate_bps: 256000, message_size_bytes: 60);

after 13 seconds, change network characteristics node "ARP_1", drop pattern node_failure(duration: 5 s);
