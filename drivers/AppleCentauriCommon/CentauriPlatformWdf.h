/* SPDX-License-Identifier: MIT */
#pragma once
#include "Centauri.h"
#include "CentauriPlatformCore.h"

typedef struct _CEN_PLATFORM_PROVIDER CEN_PLATFORM_PROVIDER;
typedef struct _CEN_PROVIDER_LEASE {
    CEN_PLATFORM_PROVIDER *Provider;
    ULONG Function;
    BOOLEAN Live;
} CEN_PROVIDER_LEASE;

/* Embed in the owning bus/filter's WDF context, never on its stack. All Host
 * callbacks and memory resources must outlive this context's retained owner
 * reference. All entry points and callbacks run at PASSIVE_LEVEL. The owner
 * must retract query-interface registrations and drain pending queries before Stop
 * and must not release MMIO/DMA resources after a failed Stop. */
struct _CEN_PLATFORM_PROVIDER {
    struct cen_core Core;
    WDFOBJECT Owner;
    WDFWAITLOCK Lock;
    PDEVICE_OBJECT RadioPdo[2];
    CEN_PROVIDER_LEASE Leases[2];
    volatile LONG References;
    BOOLEAN OwnerHeld;
    BOOLEAN Closing;
    NTSTATUS LastStatus;
    /* Consumer references and leases dropped by an owner stop (diagnostics). */
    ULONG AbandonedReferences, AbandonedLeases;
    /* Owner hook for RequestRecovery (set by the owner after Initialize). */
    VOID (*Recover)(PVOID Context, ULONG Function, ULONG Reason, BOOLEAN CaptureCrash);
    PVOID RecoverContext;
    /* Owner hook for RegisterStandby (set by the owner after Initialize). */
    VOID (*Standby)(PVOID Context, ULONG Function, BOOLEAN (*Quiet)(PVOID, BOOLEAN), PVOID QuietContext);
    PVOID StandbyContext;
    /* Owner hook for CEN_INTERRUPT_INTERFACE.Register (set by the owner after Initialize). */
    BOOLEAN (*Interrupt)(PVOID Context, ULONG Function, VOID (*Notify)(PVOID), PVOID NotifyContext);
    PVOID InterruptContext;
};

NTSTATUS CenPlatformProviderInitialize(CEN_PLATFORM_PROVIDER *Provider,
    WDFOBJECT Owner, WDFWAITLOCK Lock, const struct cen_host *Host, const struct cen_config *Config);
NTSTATUS CenPlatformProviderBoot(CEN_PLATFORM_PROVIDER *Provider, const VOID *Firmware, SIZE_T Length);
/* Bind the actual radio PDOs after the ROM-to-boot re-enumeration. */
NTSTATUS CenPlatformProviderBindRadio(CEN_PLATFORM_PROVIDER *Provider, ULONG Function, PDEVICE_OBJECT Pdo);
/* Produces the existing CEN_PLATFORM_INTERFACE for WDF registration on each
 * radio's actual lower stack. A sibling Control FDO cannot answer those IRPs.
 * This call does not register a device or claim hardware resources. */
NTSTATUS CenPlatformProviderDescribe(CEN_PLATFORM_PROVIDER *Provider, CEN_PLATFORM_INTERFACE *Interface);
/* The same for the optional interrupt interface. */
VOID CenPlatformProviderDescribeInterrupt(CEN_PLATFORM_PROVIDER *Provider, CEN_INTERRUPT_INTERFACE *Interface);
NTSTATUS CenPlatformProviderStop(CEN_PLATFORM_PROVIDER *Provider);
