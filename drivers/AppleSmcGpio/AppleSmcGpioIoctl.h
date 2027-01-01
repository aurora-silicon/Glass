/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Diagnostic IOCTL contract of the AppleSmcGpio miniport, reachable through
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION (APPLE_SMC_DIAG_IOCTL = 0x00480008u)
 * on GUID_DEVINTERFACE_APPLE_SMC.
 *
 * Canonical definitions live in common/smc/AppleSmcDiagProtocol.h; this header
 * re-exports them so existing includes remain compatible.
 */

#include "../../common/smc/AppleSmcDiagProtocol.h"

/* Internal device control, kernel clients only. No pin, key, value or
 * timing parameters. Not part of the public SMC diagnostic protocol. */
#define IOCTL_INTERNAL_APPLE_SMC_N1_RESET \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x941, METHOD_BUFFERED, FILE_ANY_ACCESS)
