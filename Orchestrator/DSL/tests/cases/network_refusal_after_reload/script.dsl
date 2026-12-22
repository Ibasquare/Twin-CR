// What an event reports is kept when the simulation is restarted from a dump.
// A pattern goes to two links 2 seconds apart from 1 second on.
after 1 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 20 s),
  stagger 2 seconds;

// Two links lose their queue at 2 seconds: the second link of the staggered change is passed over at 3 seconds
after 2 seconds, change network characteristics
  link from "substation_4" to "ARP_2", link from "ARP_1" to "SCADA",
  delay fixed 0.1 seconds;

// ... and this pattern is refused when it comes due at 4 seconds
after 4 seconds, change network characteristics link from "ARP_1" to "SCADA", delay pattern latency(extra_delay: 0.3, duration: 5 s);
