// Staggered statements of the same instant, with the same stagger and the same links, differ by their functions only.
// The second link loses its queue at 4 seconds, before its turn: the model refuses the delay pattern for it and
// accepts the drop pattern. The statement with the delay pattern reports the link, whatever the order of the two.
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 5 seconds tagged "delay_first";
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  drop pattern packet_loss(rate: 0.2, duration: 2 s),
  stagger 5 seconds tagged "drop_second";

after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  drop pattern packet_loss(rate: 0.2, duration: 2 s),
  stagger 6 seconds tagged "drop_first";
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 6 seconds tagged "delay_second";

// Two statements that send the same change: each reports the link once.
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 7 seconds tagged "twin_a";
after 2 seconds, change network characteristics
  link from "substation_3" to "ARP_2", link from "substation_4" to "ARP_2",
  delay pattern latency(extra_delay: 0.3, duration: 2 s),
  stagger 7 seconds tagged "twin_b";

after 4 seconds, change network characteristics link from "substation_4" to "ARP_2", delay fixed 0.1 seconds;
