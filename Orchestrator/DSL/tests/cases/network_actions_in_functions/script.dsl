// Network actions inside a function and behind a trigger: a parameter of the function stands for a name, a number,
// a time or a boolean of the action.
func flood(concentrator, strength, hold, signal, relative) {
  after 0 seconds, change network characteristics
    link from $concentrator to "SCADA",
    delay pattern ddos(intensity: $strength, ramp: 2 s,
                       duration: $hold seconds)
    tagged "flood";
  after "flood" is completed, change network characteristics
    node $concentrator,
    corruption pattern sensor_drift(
      rate: 0.002, relative: $relative, duration: $hold seconds,
      signals: [$signal, "NETWORK_B2_U_value"]);
}

after 2 seconds,
  flood("ARP_1", 2.5, 30, "NETWORK_B1_U_value", true);
after 4 seconds,
  flood(concentrator: "ARP_2", strength: 4, hold: 12.5,
        signal: "NETWORK_B3_U_value", relative: false);

when load "01_1" output "P" > 200, change network characteristics
  node "ARP_2",
  drop pattern node_failure(duration: 10 s);
