// The engine is dumped and rebuilt from its dump at 3 seconds, and the information flow model with it: the statements
// that were waiting come due as written, with their nested functions, their empty group and their 'none'.
after 1 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  backup(switchover: 5 s, delay_function: queue(link_rate_bps: 128000, message_size_bytes: 60));

after 2 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern stall(duration: 30 s)
  tagged "stalled";

after 4 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  drop pattern router_failure(duration: 2 min),
  backup(drop_function: pattern router_failure(duration: 2 min));

after 5 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  delay queue(update: true, offered_messages_per_second: 30, max_backlog_seconds: none),
  backup(drop_function: ());

after 6 seconds, change network characteristics link from "SCADA" to "ARP_2", backup none, drop none;

after "stalled" is completed, change network characteristics
  node "ARP_1",
  corruption pattern frozen_values(kinds: [analogue], duration: 1 min);

after 8 seconds, clear network contingencies;
