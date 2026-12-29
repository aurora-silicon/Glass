/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * What turns Low Power Mode on: Windows' energy saver (the button, or the battery level it starts at),
 * the power mode "Best power efficiency", and a power plan of the power saver kind.
 *
 * What can go wrong, and the rule against it:
 *  LS-1  A switch is not heard. The power mode is no power setting, so a power setting callback never
 *        tells of it. Windows reports it, together with the energy saver, as the effective power mode.
 *  LS-2  Windows before 11 24H2 has no such report for drivers, and a missing import would keep the
 *        CPU driver from loading. The routine is looked up; without it the other switches still count.
 *  LS-3  One button press arrives as several reports, on different threads at the same moment. Each one
 *        is taken in and answered as a whole before the next, or an old answer could stay.
 *  LS-4  One switch goes off while another is still on. The mode ends with the last one.
 *  LS-5  The CPU driver starts with the first boot drivers. The effective power mode is asked for when
 *        they all have started, not from DriverEntry.
 *  LS-6  A power mode this driver does not know. Only the two it knows as saving turn the mode on.
 *  LS-7  Windows repeats a value. The clocks are only touched when the answer changes.
 */

#include <ntddk.h>

/* Calls Changed(TRUE or FALSE) at PASSIVE_LEVEL, one call at a time, when the answer changes. */
VOID LowPowerSwitchStart(PDEVICE_OBJECT Device, VOID (*Changed)(BOOLEAN On));

/* PASSIVE_LEVEL, once, when the boot drivers have started. */
VOID LowPowerSwitchBooted(PDEVICE_OBJECT Device);

/* Switches: APPLE_LOW_POWER_SWITCH_*, those that are on. PowerMode: the last one reported. Any IRQL. */
VOID LowPowerSwitchStatus(PULONG Switches, PULONG PowerMode);
