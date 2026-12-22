// A corruption function whose window is over when its statement comes due is put in place and stays inactive, as for
// the same command sent to the orchestrator for that time: the statement is applied, with its other functions.
// The window runs from 1 second to 4 seconds: it is open when the script is loaded and over at 6 seconds.
after 6 seconds, change network characteristics link from "ARP_1" to "SCADA",
  corruption drift(rate: 0.001, cap: 0.03, start: 1, duration: 3, signals: ["NETWORK_B1_U_value"]),
  delay pattern latency(extra_delay: 0.3, duration: 20 s);
