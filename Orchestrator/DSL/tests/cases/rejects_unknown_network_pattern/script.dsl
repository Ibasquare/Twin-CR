// A script naming a pattern that the model does not have is refused as a whole when it is loaded at the start of
// the run: the first statement is valid and is not applied either.
after 2 seconds, change network characteristics node "ARP_1", drop pattern node_failure(duration: 20 s);
after 4 seconds, change network characteristics node "ARP_2", drop pattern node_meltdown(duration: 20 s);
