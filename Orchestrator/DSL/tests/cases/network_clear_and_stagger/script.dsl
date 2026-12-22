// A change that moves from one element to the next, the end of the contingencies of one element, and of all.

// The nodes in the order written, then the links, 20 seconds apart
after 1 seconds, change network characteristics
  link from "substation_1" to "ARP_1", node "ARP_1", node "ARP_2",
  drop pattern failure(duration: 60 s),
  stagger 20 seconds;

after 2 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern stall(duration: 1 min),
  corruption pattern frozen_values(duration: 1 min)
  tagged "stalled";

// The contingencies of one element: each kind of pattern has its own 'clear'
after 10 seconds, change network characteristics
  node "ARP_1",
  drop pattern clear,
  corruption pattern clear;

after "stalled" is completed, change network characteristics
  link from "ARP_1" to "SCADA",
  delay pattern clear,
  drop pattern clear,
  corruption pattern clear;

// Those of every element, and the staggered changes in progress
after 30 seconds, clear network contingencies;
