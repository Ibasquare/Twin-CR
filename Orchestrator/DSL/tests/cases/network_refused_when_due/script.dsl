// A statement is checked against the network as it is when the statement is loaded. The network can have changed
// when it comes due: the link has lost its queue, so the model refuses the pattern then. The statement is not
// applied, what waits for its tag does not start, and the run goes on.
after 2 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay fixed 0.1 seconds;

after 4 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern latency(extra_delay: 0.3, duration: 30 s)
  tagged "slowed";

after "slowed" is completed, change network characteristics node "ARP_1", drop pattern node_failure(duration: 5 s);

when load "01_1" output "P" > 200, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern stall(duration: 5 s);

after 8 seconds, change network characteristics node "ARP_2", drop pattern node_failure(duration: 5 s);
