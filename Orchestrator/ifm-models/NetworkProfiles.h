/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_NETWORK_PROFILES_H
#define IFM_NETWORK_PROFILES_H

#include <nlohmann/json.hpp>

/**
 * Built-in profiles of the network generator (NetworkGenerator.h): what a kind of link or node typically looks like
 * in a power-utility telecommunication network, as ranges in which the generator draws.
 *
 * A profile holds a "delay_function" and a "drop_function" written like in a cyber configuration, where a value may
 * be a draw: {"draw": "uniform" | "log_uniform", "min": a, "max": b} or {"draw": "choice", "values": [...]}.
 * The ranges are orders of magnitude. "basis" says for each profile what comes from published measurements or
 * requirement surveys and what is only a rule of thumb (docs/orchestrator/ifm_network_generator.md lists the
 * sources); they are meant to be replaced by measured values where a utility has them: a configuration may redefine
 * or extend any profile ("profiles").
 *
 * Links are queues served at the link rate; their buffer is given in seconds of work, which stays cheap on an element
 * shared by many sources. Nodes are queues with an exponential service time per message (single server, so that a
 * flood can be laid over them). Loss is bursty (Gilbert-Elliott) with rare outages on wide-area links.
 */
namespace ifm {

inline nlohmann::json builtinProfiles() {
    static const char* const kProfiles = R"json({
  "station_bus": {
    "description": "Substation station bus: switched Ethernet carrying IEC 61850 GOOSE and MMS",
    "basis": "Measured: 100 Mbit/s or 1 Gbit/s switched Ethernet, network share of the IEC 61850-5 transfer time (3 ms for trips) well under 1 ms. Rule of thumb: GOOSE frames of 100 to 300 bytes, loss rate",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [100000000.0, 1000000000.0]}, "message_size_bytes": 200, "propagation_delay": {"draw": "log_uniform", "min": 5e-06, "max": 0.0001}, "max_backlog_seconds": {"draw": "log_uniform", "min": 0.005, "max": 0.05}},
    "drop_function": {"type": "random", "value": {"draw": "log_uniform", "min": 1e-09, "max": 1e-07}}
  },
  "process_bus": {
    "description": "Substation process bus: switched Ethernet carrying IEC 61850-9-2 sampled values",
    "basis": "Measured: 4000 or 4800 sampled-value frames per second per merging unit, frames of 984 bits, queuing of 15 to 123 microseconds with 12 merging units. Rule of thumb: loss rate",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [100000000.0, 1000000000.0]}, "message_size_bytes": 123, "propagation_delay": {"draw": "log_uniform", "min": 5e-06, "max": 0.0001}, "max_backlog_seconds": {"draw": "log_uniform", "min": 0.002, "max": 0.02}},
    "drop_function": {"type": "random", "value": {"draw": "log_uniform", "min": 1e-09, "max": 1e-07}}
  },
  "control_centre_lan": {
    "description": "Local network of a control centre",
    "basis": "Rule of thumb: 1 Gbit/s switched Ethernet, as the station bus",
    "delay_function": {"type": "queue", "link_rate_bps": 1000000000.0, "message_size_bytes": 300, "propagation_delay": {"draw": "log_uniform", "min": 5e-06, "max": 0.0001}, "max_backlog_seconds": {"draw": "log_uniform", "min": 0.005, "max": 0.05}},
    "drop_function": {"type": "random", "value": {"draw": "log_uniform", "min": 1e-09, "max": 1e-07}}
  },
  "wan_iec104": {
    "description": "Substation to control centre over the utility wide-area network (IEC 60870-5-104 over SDH/PDH or MPLS)",
    "basis": "Surveys of utility requirements: 9.6 to 100 kbit/s needed per site, SCADA latency within 100 to 250 ms, availability of 99.9 % or more for most utilities; measured on MPLS: loss of 1e-6 harmless, 1e-4 unusable. IEC 104 APDU of at most 253 bytes. Rule of thumb: 64 kbit/s to 2 Mbit/s channels, about 80 bytes on the wire for a time-tagged measurement, burst lengths, repair times",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [64000, 128000, 256000, 512000, 2048000]}, "message_size_bytes": 80, "propagation_delay": {"draw": "log_uniform", "min": 0.005, "max": 0.05}, "max_backlog_seconds": {"draw": "uniform", "min": 1.0, "max": 5.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 600, "max": 36000}, "mean_bad_duration": {"draw": "log_uniform", "min": 0.05, "max": 2.0}, "p_loss_good": {"draw": "log_uniform", "min": 1e-07, "max": 1e-05}, "p_loss_bad": {"draw": "uniform", "min": 0.5, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 1000000.0, "max": 100000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 60, "max": 1800}, "stddev": {"draw": "log_uniform", "min": 30.0, "max": 900.0}}}
    ]}
  },
  "serial_iec101": {
    "description": "Legacy serial telecontrol link (IEC 60870-5-101 on a leased line or power-line carrier)",
    "basis": "IEC 60870-5-101 interoperability lists: 100 to 9600 bit/s on V.24 circuits, up to 64 kbit/s on X.24/X.27; power-line carrier often below 20 kbit/s; scan cycles of 2 to 4 s. Rule of thumb: frames of 20 to 30 bytes, bit error rates of 1e-6 to 1e-4 in bursts, repair times",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [1200, 2400, 4800, 9600, 19200, 64000]}, "message_size_bytes": 30, "propagation_delay": {"draw": "log_uniform", "min": 0.01, "max": 0.1}, "max_backlog_seconds": {"draw": "uniform", "min": 2.0, "max": 10.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 300, "max": 7200}, "mean_bad_duration": {"draw": "log_uniform", "min": 0.2, "max": 5.0}, "p_loss_good": {"draw": "log_uniform", "min": 1e-05, "max": 0.001}, "p_loss_bad": {"draw": "uniform", "min": 0.5, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 300000.0, "max": 30000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 120, "max": 3600}, "stddev": {"draw": "log_uniform", "min": 60.0, "max": 1800.0}}}
    ]}
  },
  "wan_iccp": {
    "description": "Link between control centres (ICCP / TASE.2, IEC 60870-6, over a redundant wide-area network)",
    "basis": "TASE.2 over MMS/TCP (MMS messages of at most 8000 bytes). Rule of thumb: 256 kbit/s to 10 Mbit/s, reports of a few hundred bytes, latency and availability as the telecontrol wide-area network with redundancy",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [256000, 2048000, 10000000.0]}, "message_size_bytes": 300, "propagation_delay": {"draw": "log_uniform", "min": 0.005, "max": 0.03}, "max_backlog_seconds": {"draw": "uniform", "min": 0.2, "max": 1.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 3600, "max": 86400}, "mean_bad_duration": {"draw": "log_uniform", "min": 0.05, "max": 1.0}, "p_loss_good": {"draw": "log_uniform", "min": 1e-07, "max": 1e-05}, "p_loss_bad": {"draw": "uniform", "min": 0.3, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 10000000.0, "max": 1000000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 30, "max": 600}, "stddev": {"draw": "log_uniform", "min": 15.0, "max": 300.0}}}
    ]}
  },
  "cellular_lte": {
    "description": "Public or private LTE access (distribution automation, backup of a wired link)",
    "basis": "Field tests: 0.2 to 0.3 % of datagrams lost on a private cellular network, 99.4 % of messages delivered within 10 s on public LTE; five-nines availability reported as not viable on public mobile networks. Rule of thumb: uplink of 1 to 20 Mbit/s, one-way latency of 30 to 100 ms, burst and outage lengths",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "log_uniform", "min": 1000000.0, "max": 20000000.0}, "message_size_bytes": 80, "propagation_delay": {"draw": "uniform", "min": 0.03, "max": 0.1}, "max_backlog_seconds": {"draw": "uniform", "min": 1.0, "max": 5.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 60, "max": 1800}, "mean_bad_duration": {"draw": "log_uniform", "min": 0.5, "max": 5.0}, "p_loss_good": {"draw": "log_uniform", "min": 0.0001, "max": 0.003}, "p_loss_bad": {"draw": "uniform", "min": 0.3, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 30000.0, "max": 1000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 30, "max": 900}, "stddev": {"draw": "log_uniform", "min": 15.0, "max": 450.0}}}
    ]}
  },
  "satellite_vsat": {
    "description": "Geostationary satellite link (remote site or backup)",
    "basis": "Field report on SCADA over a geostationary link: about 500 ms round trip, availability of about 99 % after correction, weather outages of seconds to minutes. Rule of thumb: 9.6 kbit/s to 2 Mbit/s, loss in fades",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [9600, 64000, 256000, 512000, 2048000]}, "message_size_bytes": 80, "propagation_delay": {"draw": "uniform", "min": 0.25, "max": 0.35}, "max_backlog_seconds": {"draw": "uniform", "min": 2.0, "max": 10.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 600, "max": 36000}, "mean_bad_duration": {"draw": "log_uniform", "min": 1.0, "max": 60.0}, "p_loss_good": {"draw": "log_uniform", "min": 1e-05, "max": 0.001}, "p_loss_bad": {"draw": "uniform", "min": 0.2, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 3000.0, "max": 100000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 10, "max": 300}, "stddev": {"draw": "log_uniform", "min": 5.0, "max": 150.0}}}
    ]}
  },
  "radio_narrowband": {
    "description": "Narrowband UHF/VHF radio used for telecontrol",
    "basis": "Vendor data: 9.6 to 60 kbit/s in a 12.5 kHz channel, up to 120 kbit/s in 25 kHz; requirement surveys: alarms within 1 s, peer-to-peer within 100 ms. Rule of thumb: loss of 0.1 to 2 %, burst and outage lengths",
    "delay_function": {"type": "queue", "link_rate_bps": {"draw": "choice", "values": [9600, 19200, 64000, 120000]}, "message_size_bytes": 30, "propagation_delay": {"draw": "uniform", "min": 0.02, "max": 0.1}, "max_backlog_seconds": {"draw": "uniform", "min": 2.0, "max": 10.0}},
    "drop_function": {"type": "combined", "functions": [
      {"type": "gilbert_elliott", "mean_good_duration": {"draw": "log_uniform", "min": 30, "max": 600}, "mean_bad_duration": {"draw": "log_uniform", "min": 0.5, "max": 10.0}, "p_loss_good": {"draw": "log_uniform", "min": 0.001, "max": 0.02}, "p_loss_bad": {"draw": "uniform", "min": 0.3, "max": 1.0}},
      {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 30000.0, "max": 1000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 60, "max": 3600}, "stddev": {"draw": "log_uniform", "min": 30, "max": 1800}}}
    ]}
  },
  "ethernet_switch": {
    "description": "Substation or control-centre Ethernet switch (store and forward)",
    "basis": "Measured: 4 to 10 microseconds of switching plus store and forward, 11 microseconds for a 64-byte frame to 127 microseconds for a 1518-byte frame at 100 Mbit/s",
    "delay_function": {"type": "queue", "service_time": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 1e-05, "max": 0.00013}}, "max_backlog_seconds": {"draw": "log_uniform", "min": 0.005, "max": 0.05}}
  },
  "router": {
    "description": "Wide-area router or multiplexer",
    "basis": "Rule of thumb: forwarding in tens to hundreds of microseconds on utility edge equipment, repair in minutes to hours",
    "delay_function": {"type": "queue", "service_time": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 2e-05, "max": 0.0002}}, "max_backlog_seconds": {"draw": "log_uniform", "min": 0.05, "max": 0.5}},
    "drop_function": {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 3000000.0, "max": 300000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 300, "max": 7200}, "stddev": {"draw": "log_uniform", "min": 150, "max": 3600}}}
  },
  "rtu_gateway": {
    "description": "Remote terminal unit, data concentrator or protocol gateway",
    "basis": "Measured on protection devices: processing cycle of 2 to 2.5 ms. Rule of thumb: 0.5 to 5 ms per message for a remote terminal unit or gateway, repair in minutes to hours",
    "delay_function": {"type": "queue", "service_time": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 0.0005, "max": 0.005}}, "max_backlog_seconds": {"draw": "uniform", "min": 1.0, "max": 5.0}},
    "drop_function": {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 1000000.0, "max": 100000000.0}}, "down_duration": {"type": "lognormal", "mean": {"draw": "log_uniform", "min": 300, "max": 7200}, "stddev": {"draw": "log_uniform", "min": 150, "max": 3600}}}
  },
  "scada_front_end": {
    "description": "Front-end processor of a SCADA system",
    "basis": "Rule of thumb: 1000 to 10 000 messages per second per front-end processor; give the traffic so that it is sized for the whole telemetry",
    "delay_function": {"type": "queue", "service_time": {"type": "exponential", "mean": {"draw": "log_uniform", "min": 0.0001, "max": 0.001}}, "max_backlog_seconds": {"draw": "uniform", "min": 0.5, "max": 2.0}}
  }
})json";
    return nlohmann::json::parse(kProfiles);
}

}  // namespace ifm

#endif // IFM_NETWORK_PROFILES_H
