// A trigger that calls a function: the statements of the function are checked when the trigger fires. The link has
// lost its queue by then, so the call cannot be made: nothing of the function runs, and the trigger says why.
func slow(target) {
  after 0 seconds, change network characteristics node $target, drop pattern node_failure(duration: 5 s);
  after 1 seconds, change network characteristics
    link from $target to "SCADA",
    delay pattern latency(extra_delay: 0.3, duration: 5 s);
}

after 2 seconds, change network characteristics link from "ARP_1" to "SCADA", delay fixed 0.1 seconds;

when load "01_1" output "P" > 200, slow("ARP_1") tagged "slowed";

// What waits for the trigger does not start
after "slowed" is completed, change network characteristics node "ARP_2", drop pattern packet_loss(rate: 0.5, duration: 5 s);

after 8 seconds, change network characteristics node "ARP_2", drop pattern node_failure(duration: 5 s);
