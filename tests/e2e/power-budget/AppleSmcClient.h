/* SPDX-License-Identifier: MIT */
/* The real client interface that ApplePowerBudget.c uses. main.c answers it. */
#pragma once
#include "AppleSmcDiagProtocol.h"

#define APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS 500u

typedef struct _APPLE_SMC_CLIENT {
    ULONG Epoch;
} APPLE_SMC_CLIENT, *PAPPLE_SMC_CLIENT;

ULONG AppleSmcClientEpoch(const APPLE_SMC_CLIENT *Client);
NTSTATUS AppleSmcClientCall(PAPPLE_SMC_CLIENT Client, const APPLE_SMCGPIO_DIAG_IN *In,
                            APPLE_SMCGPIO_DIAG_OUT *Out, ULONG TimeoutMs);
