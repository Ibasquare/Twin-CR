// What an event shows for itself is a statement the engine reads back: the names in order, the values as the model
// receives them (a time in seconds, a word between quotes), a name that is a word of the language between quotes
// unless the language allows it there ("s" is no parameter of a queue: it is here as such a word). A whole number
// is kept digit for digit, beyond what a number with a fraction holds: a seed is such a number.
after 3 seconds, change network characteristics
  link from "ARP_1" to "SCADA", node "ARP_2",
  stagger 1.5 min,
  backup(switchover: 5 s, drop_function: ()),
  corruption pattern falsified_values(value: -1.5, plausibility: (min: -0.000001, max: 235), duration: 2 min,
                                      bias: -9007199254740993, selection_seed: 18446744073709551615),
  corruption RandomNoiseControlCorruption(noise_min: 0, noise_max: 1, likelihood: 0.5),
  drop pattern selective_loss(kinds: [control], share: 0.3, per: destination, delay: 2 s,
                              selection_seed: 9007199254740993),
  delay queue(link_rate_bps: 128000, message_sizes_bytes: ("TS": 60, control: 80), pause: (start: 30.5, end: 40, "s": 1),
              service_rate_factor: none);

after 6 seconds, change network characteristics node "ARP_1", drop pattern failure;
after 8 seconds, clear network contingencies;
