// JSON commands that the model accepts when they arrive and refuses when they are applied (case.toml) are reported in
// the list of the events, as the statements of a script are, and the reports are kept when the simulation is restarted.
// A statement that staggers a change at the instant of a JSON command, on the same links: each reports its own.
after 3 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 1 s),
  stagger 2 seconds;

// Two links lose their queue at 4 seconds
after 4 seconds, change network characteristics
  link from "substation_4" to "ARP_2", link from "ARP_1" to "SCADA",
  delay fixed 0.1 seconds;
