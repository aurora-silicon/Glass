/* SPDX-License-Identifier: MIT */
/* The one call of the real client that ApplePowerBudget.c makes. main.c answers it. */
#pragma once
#include "AppleSmcDiagProtocol.h"
NTSTATUS AppleSmcClientCallIrp(PDEVICE_OBJECT Device, PFILE_OBJECT File, const APPLE_SMCGPIO_DIAG_IN *In,
                               APPLE_SMCGPIO_DIAG_OUT *Out, ULONG TimeoutMs);
