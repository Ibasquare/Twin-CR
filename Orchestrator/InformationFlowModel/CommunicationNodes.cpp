/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "CommunicationNodes.h"
#include "Broker.h"
#include "CommunicationElements.h"
#include "Information.h"
#include "Orchestrator.h"


CommunicationNode::CommunicationNode(std::string name, std::string type) :
name_(name),
type_(type),
publish_intermediary_info_(false) {
    //
}

bool CommunicationNode::apply(MeasurementReceived& info) {
    bool dropped = CommunicationElement::apply(info);
    if (dropped) return dropped;

    // Publish intermediary info (except when info arrives at its destination since it is no longer intermediary then,
    // and for a filler message, MessageInjection.h, which is never published)
    if (publish_intermediary_info_ && info.destination != name_ && !(message_mark::current() & message_mark::kFiller)) {
        Orchestrator::get().scheduleEvent(
            info.time_received,
            makeCallback<&CommunicationNode::publishIntermediaryMeasurement>(this, info)
        );
    }

    return dropped;
}

bool CommunicationNode::apply(ControlReceived& info) {
    bool dropped = CommunicationElement::apply(info);
    if (dropped) return dropped;

    // Publish intermediary info (except when info arrives at its destination since it is no longer intermediary then,
    // and for a filler message, MessageInjection.h, which is never published)
    if (publish_intermediary_info_ && info.destination != name_ && !(message_mark::current() & message_mark::kFiller)) {
        Orchestrator::get().scheduleEvent(
            info.time_received,
            makeCallback<&CommunicationNode::publishIntermediaryControl>(this, info)
        );
    }

    return dropped;
}

// Cold, so that the compiler does not make one body of it and of the end of apply(), which then calls it
[[gnu::cold]] void CommunicationNode::afterRelease(MeasurementReceived& info) {
    if (publish_intermediary_info_ && info.destination != name_) {
        Orchestrator::get().scheduleEvent(info.time_received, makeCallback<&CommunicationNode::publishIntermediaryMeasurement>(this, info));
    }
}

[[gnu::cold]] void CommunicationNode::afterRelease(ControlReceived& info) {
    if (publish_intermediary_info_ && info.destination != name_) {
        Orchestrator::get().scheduleEvent(info.time_received, makeCallback<&CommunicationNode::publishIntermediaryControl>(this, info));
    }
}

void CommunicationNode::publishIntermediaryMeasurement(const MeasurementReceived& info) {
    Broker::get().publishIntermediaryMeasurement(info, name_);
}

void CommunicationNode::publishIntermediaryControl(const ControlReceived& info) {
    Broker::get().publishIntermediaryControl(info, name_);
}
