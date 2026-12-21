/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

package org.TwinCR.argus_backends.common.core.ifl;

/**
 * A geographical position of the positions file: the node of the diagram it names (or null) and the code of its
 * substation (or null), one of the two at least.
 */
public record GeoFeature(String node, String codePoste, double longitude, double latitude) {
    public GeoFeature(String codePoste, double longitude, double latitude) {
        this(null, codePoste, longitude, latitude);
    }
}
