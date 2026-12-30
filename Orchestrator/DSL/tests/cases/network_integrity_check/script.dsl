// The check of the protection of the messages and the forged messages of the information flow model, which the language takes by name.
// "drop" is a word of the language: as a value, it is written between quotes.
after 1 seconds, change network characteristics node "SCADA", corruption integrity_check(action: "drop", kinds: [control], session_reset: 5 s);
after 2 seconds, change network characteristics node "ARP_1", corruption pattern forged_messages(destination: "SCADA", rate: 200, duration: 30 s);
after 3 seconds, change network characteristics node "ARP_2", corruption pattern forged_messages(destination: "SCADA", rate: 1, credibility: credible, duration: 2 s, messages: [(id: "NETWORK_B1_U_value", topic: "substation_1", value: 0.0, validity: good)]);
