// Integrity contingencies: a pattern after 'corruption' falsifies what the element delivers for a time, over the
// corruption functions the element is configured with. The selection of the signals, the credibility and the
// plausibility check are parameters like the others; a group of parameters is written between parentheses.

// Credible bias: every falsified value passes the plausibility check
after 1 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  corruption pattern falsified_values(bias: 0.02, signals: ["NETWORK_B1_*"], credibility: credible,
                                      plausibility: (abs_tolerance: 0.05, max_rate: 0.01),
                                      delay: 10 s, duration: 2 min);

// Non-credible gain: every falsified value fails it
after 2 seconds, change network characteristics
  link from "substation_2" to "ARP_1",
  corruption pattern falsified_values(gain: 1.06, kinds: [analogue], credibility: non_credible,
                                      plausibility: (min: 200, max: 235), duration: 30 s);

after 3 seconds, change network characteristics
  link from "substation_3" to "ARP_2",
  corruption pattern falsified_values(value: -1.5, signals: ["NETWORK_B3_P_value"], duration: 30 s);

after 4 seconds, change network characteristics
  node "ARP_1",
  corruption pattern frozen_values(signals: ["NETWORK_B2_U_value"], credibility: credible,
                                   plausibility: (max_rate: 0.5), duration: 1 min);

after 5 seconds, change network characteristics
  node "ARP_2",
  corruption pattern replayed_values(record: 10 s, max_samples: 16, duration: 1 min);

after 6 seconds, change network characteristics
  link from "substation_4" to "ARP_2",
  corruption pattern sensor_drift(rate: 0.002, cap: 0.05, relative: true, duration: 5 min);

after 7 seconds, change network characteristics
  link from "ARP_1" to "SCADA",
  corruption pattern noisy_values(stddev: 0.01, relative: true, share: 0.5, selection_seed: 7);

// States that travel as real numbers: wrong state, then a position that does not exist
after 8 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  corruption pattern wrong_states(kinds: [analogue], signals: ["NETWORK_G1_breaker_state_value"],
                                  plausibility: (min: 1, max: 2), duration: 60 s);

after 9 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  corruption pattern wrong_states(kinds: [analogue], signals: ["NETWORK_G2_breaker_state_value"],
                                  credibility: non_credible, plausibility: (min: 1, max: 2), value: 5, duration: 60 s);

after 10 seconds, change network characteristics
  node "ARP_1",
  corruption pattern bad_quality(validity: questionable, duration: 60 s);

// Two contingencies in one statement
after 11 seconds, change network characteristics
  link from "SCADA" to "ARP_1",
  corruption pattern falsified_values(gain: -1, kinds: [control], duration: 30 s),
  corruption pattern bad_quality(kinds: [control], duration: 30 s);

// A plausibility check on the receiving side: the node of the SCADA judges the voltages it receives
after 12 seconds, change network characteristics
  node "SCADA",
  corruption plausibility_check(plausibility: (min: 0, max: 420, max_rate: 2.0), signals: ["*_U_value"],
                                kinds: [analogue], action: count);

// An integrity function with its own time window (simulation times), in place of the functions of the element
after 13 seconds, change network characteristics
  link from "substation_1" to "ARP_1",
  corruption drift(rate: 0.001, cap: 0.03, signals: ["NETWORK_B1_U_value"], start: 30, duration: 120,
                   credibility: credible, plausibility: (rel_tolerance: 0.03));

// The contingencies of an element end with 'pattern clear'
after 14 seconds, change network characteristics
  link from "ARP_2" to "SCADA",
  corruption pattern clear;
