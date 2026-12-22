// An element that a staggered change passes over is reported by the event that sent that change, and is left as it was.
// An action staggers a pattern on two links from 2 seconds, 1 second apart: both links have it at 3 seconds.
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 1 seconds;

// A trigger sends the same two links another staggered change when it fires at 6 seconds, 3 seconds apart: a
// corruption and a backup path beside the delay pattern.
when load "01_1" output "P" > 200, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  corruption drift(rate: 0.001, cap: 0.03, start: 30, duration: 120, signals: ["NETWORK_B1_U_value"]),
  backup(switchover: 5 s),
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 3 seconds;

// The second link loses its queue at 7 seconds, before its turn at 9 seconds: the model refuses the pattern for it.
// The trigger reports it, not the action of 2 seconds, and the link gets nothing of the change: no corruption, no
// backup path.
after 7 seconds, change network characteristics link from "substation_4" to "ARP_2", delay fixed 0.1 seconds;
