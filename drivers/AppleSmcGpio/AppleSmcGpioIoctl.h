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
