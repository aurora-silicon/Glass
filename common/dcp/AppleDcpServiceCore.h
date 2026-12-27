/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_SERVICE_CORE_H
#define ASI_APPLE_DCP_SERVICE_CORE_H

#include "../../drivers/AppleRtkit/AppleAfkCore.h"

#define ASI_DCP_EPIC_SUBTYPE_ANNOUNCE 0x30u
#define ASI_DCP_SERVICE_NAME_SIZE 33u
#define ASI_DCP_SERVICE_MAX_DEPTH 16u

enum asi_dcp_service_status {
    ASI_DCP_SERVICE_OK = 0,
    ASI_DCP_SERVICE_ERR_ARGUMENT = -140,
    ASI_DCP_SERVICE_ERR_WIRE = -141,
    ASI_DCP_SERVICE_ERR_PROPERTIES = -142,
    ASI_DCP_SERVICE_ERR_RANGE = -143,
};

struct asi_dcp_service_announcement {
    char name[ASI_DCP_SERVICE_NAME_SIZE];
    char provider_class[ASI_DCP_SERVICE_NAME_SIZE];
    int64_t unit;
    uint16_t sequence;
};

/*
 * Parse one AFK queue payload containing an EPIC REPORT/ANNOUNCE. Supports
 * the legacy direct 32-byte name and the DCP serialized property dictionary
 * carrying EPICName, EPICProviderClass, and EPICUnit.
 */
int asi_dcp_service_announcement_parse(
    const uint8_t *payload, size_t payload_size,
    struct asi_dcp_service_announcement *announcement);

#endif
