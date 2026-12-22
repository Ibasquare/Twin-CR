// A case with a cyber_config.json runs on the real information flow model: the network commands of the script are
// checked by the model when the script is loaded and applied to it when they come due, so the golden holds what the
// model was given, what it holds at the end, and the refusals in its own words.
after 2 seconds, change network characteristics
  node "ARP_1",
  drop random 0.25;

after 4 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  delay fixed 0.15 seconds;
