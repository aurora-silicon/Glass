/* SPDX-License-Identifier: MIT
 *
 * Aurora GPU in-process bridge: publisher + exported acquire ABI.
 * See aurora_gpu_bridge.h for the model and tritonBridge.h for the lifetime.
 *
 * State:
 *   - a thread-local "current" bridge, set around the nested DXVK factory
 *     call so the same-thread synchronous handoff is unambiguous;
 *   - a process-wide SRW-locked table of reserved/live bridges. A nested DXVK
 *     factory may create Vulkan on a worker thread, so that thread may acquire
 *     the sole unambiguous entry while its outer D3D device is still being
 *     constructed. Commit only changes its long-lived visibility/count; every
 *     failed create unpublishes the reservation before returning.
 *
 * Nothing here calls a runtime callback; it only stores and hands out the
 * table pointer + runtime handles. A requested bridge reservation can fail
 * CreateDevice before the nested backend is created.
 */

#include "triton.h"
#include "tritonBridge.h"
#include "aurora_gpu_bridge.h"
#include "triton_log.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Bound is generous: one entry per live D3D device with an Aurora UMD.  A
 * real desktop has a handful; the array keeps the lock region tiny and never
 * allocates. */
#define TRITON_BRIDGE_MAX 32

struct triton_bridge_entry {
    /* STABLE, process-lifetime copy of the runtime callback table. v1
     * published `&pD->KTCallbacks` -- a pointer into the RUNTIME-OWNED private
     * device block, which the runtime recycles across Create/Destroy; a
     * Honeykrisp winsys that outlived its D3D device then called through
     * freed, recycled memory (measured: LogonUI 0xc0000005 in
     * vulkan_asahi.dll's allocation flow during abnormal XAML teardown,
     * 0.1.340 -- a wild indirect call WER attributed to the caller frame).
     * g_bridge[] is static, so this copy and the generation cell below remain
     * dereferenceable forever. */
    D3DDDI_DEVICECALLBACKS callbacks_copy;
    /* v3 in-flight drain: consumers hold this across every callback so
     * unpublish can WAIT for stragglers instead of only revoking them.
     * Static storage like the generation cell, so it stays valid forever. */
    volatile LONG in_flight;
    /* Revocation cell handed to consumers (AuroraGpuBridge v2): bumped on
     * unpublish and on slot reuse, never memset, so a captured value is never
     * reissued and a stale provider degrades to device-removed instead of a
     * wild call. */
    volatile LONG generation;
    void *hRTDevice;
    void *hRTAdapter;
    PFND3DDDI_QUERYADAPTERINFOCB query_adapter_info;
    const struct TRITON_DEVICE *owner; /* identity key for retire */
    int in_use;
    int retiring;
    int committed; /* visible to AcquireSingleActive only after Commit */
};

static SRWLOCK g_bridge_lock = SRWLOCK_INIT;
static struct triton_bridge_entry g_bridge[TRITON_BRIDGE_MAX];
static unsigned int g_bridge_count;

/* Thread-local current bridge (the synchronous nested-create handoff). */
static DWORD g_tls = TLS_OUT_OF_INDEXES;
static INIT_ONCE g_tls_once = INIT_ONCE_STATIC_INIT;
static DWORD g_resource_tls = TLS_OUT_OF_INDEXES;
static INIT_ONCE g_resource_tls_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK
tritonBridgeTlsInit(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    g_tls = TlsAlloc();
    return TRUE;
}

static DWORD
tritonBridgeTls(void)
{
    InitOnceExecuteOnce(&g_tls_once, tritonBridgeTlsInit, NULL, NULL);
    return g_tls;
}

static BOOL CALLBACK
tritonBridgeResourceTlsInit(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    g_resource_tls = TlsAlloc();
    return TRUE;
}

static DWORD
tritonBridgeResourceTls(void)
{
    InitOnceExecuteOnce(&g_resource_tls_once,
                        tritonBridgeResourceTlsInit, NULL, NULL);
    return g_resource_tls;
}

int
tritonBridgeRuntimeDeviceRequested(void)
{
    /* The UCRT table, as in Mesa: the gate keeps the variable out of the Win32
     * block, which child processes inherit. */
    char value[64] = {0};
    size_t len = 0u;
    errno_t err = getenv_s(&len, value, sizeof(value), "HONEYKRISP_RT_DEVICE");

    return err == 0 && len > 1u && value[0] != '\0' && value[0] != '0';
}

int
tritonBridgeBeginResource(struct triton_bridge_resource_scope *scope,
                          struct TRITON_DEVICE *pD, void *hRTResource,
                          unsigned int allocation_flags_set,
                          unsigned int allocation_flags_clear,
                          unsigned long long allocation_reserved,
                          unsigned int allocation_info_flags,
                          unsigned int vidpn_source_id,
                          unsigned int secondary_enabled,
                          unsigned int secondary_flags_set,
                          unsigned int secondary_flags_clear,
                          unsigned int secondary_info_flags,
                          unsigned int secondary_vidpn_source_id)
{
    const int consumer_expected = tritonBridgeRuntimeDeviceRequested();
    if (scope == NULL || pD == NULL || pD->hRTDevice.handle == NULL ||
        hRTResource == NULL)
        return consumer_expected ? -1 : 0;
    DWORD tls = tritonBridgeResourceTls();
    if (tls == TLS_OUT_OF_INDEXES || TlsGetValue(tls) != NULL)
        return consumer_expected ? -1 : 0;

    memset(scope, 0, sizeof(*scope));
    scope->owner = pD;
    scope->hRTResource = hRTResource;
    scope->allocation_flags_set = allocation_flags_set;
    scope->allocation_flags_clear = allocation_flags_clear;
    scope->allocation_reserved = allocation_reserved;
    scope->allocation_info_flags = allocation_info_flags;
    scope->vidpn_source_id = vidpn_source_id;
    scope->secondary_enabled = secondary_enabled;
    scope->secondary_flags_set = secondary_flags_set;
    scope->secondary_flags_clear = secondary_flags_clear;
    scope->secondary_info_flags = secondary_info_flags;
    scope->secondary_vidpn_source_id = secondary_vidpn_source_id;
    scope->consumer_expected = consumer_expected;
    if (!TlsSetValue(tls, scope)) {
        memset(scope, 0, sizeof(*scope));
        return consumer_expected ? -1 : 0;
    }
    return 1;
}

int
tritonBridgeEndResource(struct triton_bridge_resource_scope *scope,
                        unsigned int *hKMResource,
                        unsigned int *hAllocation,
                        unsigned int *secondary_hAllocation,
                        unsigned long long *allocation_size)
{
    if (scope == NULL)
        return 0;
    DWORD tls = tritonBridgeResourceTls();
    if (tls != TLS_OUT_OF_INDEXES && TlsGetValue(tls) == scope)
        (void)TlsSetValue(tls, NULL);

    const int claimed = scope->claimed;
    const int consumer_expected = scope->consumer_expected;
#if AGX_GPU_DIAG >= 2
    const int completed_dbg = scope->completed;
    const unsigned int status_dbg = scope->status;
    const unsigned int allocation_dbg = scope->hAllocation;
    const unsigned int secondary_dbg = scope->secondary_hAllocation;
    const unsigned long long size_dbg = scope->allocation_size;
#endif
    const int ok = claimed && scope->completed &&
                   scope->status == 0u && scope->hAllocation != 0u &&
                   (!scope->secondary_enabled ||
                    scope->secondary_hAllocation != 0u);
    if (ok) {
        if (hKMResource != NULL)
            *hKMResource = scope->hKMResource;
        if (hAllocation != NULL)
            *hAllocation = scope->hAllocation;
        if (secondary_hAllocation != NULL)
            *secondary_hAllocation = scope->secondary_hAllocation;
        if (allocation_size != NULL)
            *allocation_size = scope->allocation_size;
    }
    /* Say WHICH of the four conditions failed. "handoff failed closed" alone
     * is unactionable: the caller logs import_hr, which is S_OK whenever the
     * nested CreateTexture2D succeeded, so the message reads "failed ...
     * hr=0x00000000" and names nothing. Measured 2026-08-15: 67/67 shared
     * textures refused this way with no indication whether the consumer never
     * claimed, never completed, reported a status, or returned a null
     * allocation -- four very different bugs behind one line. */
#if AGX_GPU_DIAG >= 2
    if (!ok) {
        TR_LOG("bridge: end resource NOT OK claimed=%d completed=%d "
               "status=0x%08x hAllocation=%u secondary=%u size=%llu consumer_expected=%d",
               claimed, completed_dbg, status_dbg, allocation_dbg, secondary_dbg,
               (unsigned long long)size_dbg, consumer_expected);
    }
#endif
    memset(scope, 0, sizeof(*scope));
    /* 0 is reserved for explicit non-bridge A/B. Once bridge mode is
     * requested, even a failure before the consumer can claim this TLS scope
     * is terminal: legacy Allocate/adoption would create a second owner. */
    return ok ? 1 : ((claimed || consumer_expected) ? -1 : 0);
}

int
tritonBridgeBeginHandoff(struct TRITON_DEVICE *pD)
{
    if (pD == NULL || pD->hRTDevice.handle == NULL || pD->pAdapter == NULL ||
        pD->pAdapter->hRTAdapter.handle == NULL ||
        pD->pAdapter->query_adapter_info == NULL)
        return 0;

    DWORD tls = tritonBridgeTls();
    if (tls == TLS_OUT_OF_INDEXES || TlsGetValue(tls) != NULL)
        return 0;

    /* Reserve and fill the stable slot before the nested DXVK create runs:
     * the consumer acquiring on this thread must receive slot storage, never
     * pointers into this recyclable TRITON_DEVICE block. */
    AcquireSRWLockExclusive(&g_bridge_lock);
    int slot = -1;
    for (int i = 0; i < TRITON_BRIDGE_MAX; ++i) {
        if (g_bridge[i].in_use && g_bridge[i].owner == pD) {
            ReleaseSRWLockExclusive(&g_bridge_lock);
            return 0; /* Never overwrite an existing or draining tenancy. */
        }
        if (slot < 0 && !g_bridge[i].in_use &&
            g_bridge[i].generation < INT32_MAX - 1)
            slot = i;
    }
    if (slot >= 0) {
        struct triton_bridge_entry *e = &g_bridge[slot];
        /* New tenancy: revoke anything captured against a previous tenant of
         * this slot BEFORE the fields change. */
        InterlockedIncrement(&e->generation);
        e->callbacks_copy = pD->KTCallbacks;
        e->hRTDevice = pD->hRTDevice.handle;
        e->hRTAdapter = pD->pAdapter->hRTAdapter.handle;
        e->query_adapter_info = pD->pAdapter->query_adapter_info;
        e->owner = pD;
        e->in_use = 1;
        e->retiring = 0;
        e->committed = 0;
    }
    ReleaseSRWLockExclusive(&g_bridge_lock);

    if (slot < 0)
        TR_LOG("bridge: begin handoff overflow (>%d live devices); "
               "bridge unavailable for hRTDevice=%p",
               TRITON_BRIDGE_MAX, pD->hRTDevice.handle);
    else
        TR_LOG("bridge: begin handoff hRTDevice=%p slot=%d gen=%ld",
               pD->hRTDevice.handle, slot,
               (long)g_bridge[slot].generation);
    if (slot < 0)
        return 0;
    if (!TlsSetValue(tls, pD)) {
        tritonBridgeUnpublish(pD);
        return 0;
    }
    return 1;
}

int
tritonBridgeSetThreadHandoff(struct TRITON_DEVICE *pD)
{
    DWORD tls = tritonBridgeTls();

    if (pD == NULL || tls == TLS_OUT_OF_INDEXES || TlsGetValue(tls) != NULL)
        return 0;
    return TlsSetValue(tls, pD) ? 1 : 0;
}

void
tritonBridgeClearThreadHandoff(struct TRITON_DEVICE *pD)
{
    DWORD tls = tritonBridgeTls();

    if (tls != TLS_OUT_OF_INDEXES && TlsGetValue(tls) == pD)
        (void)TlsSetValue(tls, NULL);
}

void
tritonBridgeCommit(struct TRITON_DEVICE *pD)
{
    if (pD == NULL || pD->hRTDevice.handle == NULL)
        return;

    /* The nested create has returned successfully; the thread-local handoff
     * has done its job. */
    DWORD tls = tritonBridgeTls();
    if (tls != TLS_OUT_OF_INDEXES && TlsGetValue(tls) == pD)
        (void)TlsSetValue(tls, NULL);

    AcquireSRWLockExclusive(&g_bridge_lock);
    int slot = -1;
    for (int i = 0; i < TRITON_BRIDGE_MAX; ++i) {
        if (g_bridge[i].in_use && !g_bridge[i].retiring && g_bridge[i].owner == pD) {
            slot = i; /* reserved by BeginHandoff */
            break;
        }
    }
    if (slot >= 0 && !g_bridge[slot].committed) {
        g_bridge[slot].committed = 1;
        g_bridge_count++;
    }
#if AGX_GPU_DIAG >= 2
    unsigned int count = g_bridge_count;
#endif
    ReleaseSRWLockExclusive(&g_bridge_lock);

    if (slot < 0)
        TR_LOG("bridge: registry overflow (>%d live devices); current-thread "
               "handoff still worked",
               TRITON_BRIDGE_MAX);
    else
        TR_LOG("bridge: committed hRTDevice=%p live=%u", pD->hRTDevice.handle,
               count);
}

void
tritonBridgeUnpublish(struct TRITON_DEVICE *pD)
{
    if (pD == NULL)
        return;

    DWORD tls = tritonBridgeTls();
    if (tls != TLS_OUT_OF_INDEXES && TlsGetValue(tls) == pD)
        (void)TlsSetValue(tls, NULL);

    struct triton_bridge_entry *retiring = NULL;
    LONG retiring_generation = 0;
    AcquireSRWLockExclusive(&g_bridge_lock);
    for (int i = 0; i < TRITON_BRIDGE_MAX; ++i) {
        struct triton_bridge_entry *e = &g_bridge[i];
        if (e->in_use && e->owner == pD) {
            /* Revoke BEFORE the runtime frees/recycles this TRITON_DEVICE:
             * a straggler provider call must observe the bump and degrade to
             * device-removed rather than execute a stale table. generation is
             * deliberately NOT reset: values are never reissued. */
            if (!e->retiring) {
                e->retiring = 1;
                InterlockedIncrement(&e->generation);
                if (e->committed && g_bridge_count > 0)
                    g_bridge_count--;
                e->committed = 0;
            }
            /* Revoking is not enough. A consumer that already passed the
             * generation test holds hRTDevice and will call through it; the
             * runtime device must not be freed until that call returns. This
             * is the measured dwm.exe crash -- a read of freed memory inside
             * d3d11.dll from the bridge's destroy-allocation path, because
             * DXVK destroys resources on worker threads while the main thread
             * tears the device down.
             *
             * Revoke under the lock, then drain outside it. A deadline cannot
             * make an outstanding runtime callback safe to free. */
            retiring = e;
            retiring_generation = e->generation;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_bridge_lock);
    if (retiring == NULL)
        return;
    while (InterlockedCompareExchange(&retiring->in_flight, 0, 0) != 0)
        Sleep(1);
    AcquireSRWLockExclusive(&g_bridge_lock);
    if (retiring->in_use && retiring->retiring && retiring->owner == pD &&
        retiring->generation == retiring_generation) {
        memset(&retiring->callbacks_copy, 0, sizeof(retiring->callbacks_copy));
        retiring->hRTDevice = NULL;
        retiring->hRTAdapter = NULL;
        retiring->query_adapter_info = NULL;
        retiring->owner = NULL;
        retiring->in_use = 0;
        retiring->retiring = 0;
    }
    ReleaseSRWLockExclusive(&g_bridge_lock);
}

/* Caller holds g_bridge_lock (shared or exclusive), so the generation read
 * is coherent with the fields it guards. */
static int
tritonBridgeFill(AuroraGpuBridge *out, const struct triton_bridge_entry *e)
{
    if (out == NULL || out->struct_size != sizeof(*out) ||
        out->abi_version != AURORA_GPU_BRIDGE_ABI_VERSION ||
        !e->in_use || e->retiring || e->hRTDevice == NULL || e->hRTAdapter == NULL || e->query_adapter_info == NULL)
        return 0;
    out->callbacks = &e->callbacks_copy;
    out->hRTDevice = e->hRTDevice;
    out->alive = &e->generation;
    out->alive_value = (unsigned long)e->generation;
    out->in_flight = (volatile long *)&e->in_flight;
    out->hRTAdapter = e->hRTAdapter;
    out->query_adapter_info = (const void *)e->query_adapter_info;
    return 1;
}

int __cdecl
AuroraGpuBridgeAcquireCurrentThread(AuroraGpuBridge *out)
{
    if (out == NULL || out->struct_size != sizeof(*out) ||
        out->abi_version != AURORA_GPU_BRIDGE_ABI_VERSION)
        return 0;

    DWORD tls = tritonBridgeTls();
    if (tls == TLS_OUT_OF_INDEXES)
        return 0;
    struct TRITON_DEVICE *pD = (struct TRITON_DEVICE *)TlsGetValue(tls);
    if (pD == NULL || pD->hRTDevice.handle == NULL)
        return 0;

    int ok = 0;
    AcquireSRWLockShared(&g_bridge_lock);
    for (int i = 0; i < TRITON_BRIDGE_MAX; ++i) {
        if (g_bridge[i].in_use && g_bridge[i].owner == pD) {
            ok = tritonBridgeFill(out, &g_bridge[i]);
            break;
        }
    }
    ReleaseSRWLockShared(&g_bridge_lock);
    return ok;
}

int __cdecl
AuroraGpuBridgeAcquireSingleActive(AuroraGpuBridge *out)
{
    if (out == NULL || out->struct_size != sizeof(*out) ||
        out->abi_version != AURORA_GPU_BRIDGE_ABI_VERSION)
        return 0;

    int ok = 0;
    int sole_slot = -1;
    unsigned int in_use_count = 0;
    AcquireSRWLockExclusive(&g_bridge_lock);
    for (int i = 0; i < TRITON_BRIDGE_MAX; ++i) {
        if (g_bridge[i].in_use && !g_bridge[i].retiring) {
            sole_slot = i;
            in_use_count++;
        }
    }
    /* vkCreateDevice is allowed to run on a nested factory worker before the
     * outer Triton CreateDevice can commit.  A sole reserved entry is just as
     * unambiguous as a sole committed one and is protected by the same
     * generation/in-flight lifetime contract.  Two simultaneous devices are
     * ambiguous and still fail closed. */
    if (in_use_count == 1u)
        ok = tritonBridgeFill(out, &g_bridge[sole_slot]);
    ReleaseSRWLockExclusive(&g_bridge_lock);
    return ok;
}

unsigned int __cdecl
AuroraGpuBridgeCount(void)
{
    AcquireSRWLockExclusive(&g_bridge_lock);
    unsigned int count = g_bridge_count;
    ReleaseSRWLockExclusive(&g_bridge_lock);
    return count;
}

int __cdecl
AuroraGpuResourceBridgeAcquireCurrentThread(AuroraGpuResourceBridge *out)
{
    if (out == NULL || out->struct_size != sizeof(*out) ||
        out->abi_version != AURORA_GPU_RESOURCE_BRIDGE_ABI_VERSION ||
        out->hRTDevice == NULL)
        return 0;
    DWORD tls = tritonBridgeResourceTls();
    if (tls == TLS_OUT_OF_INDEXES)
        return 0;
    struct triton_bridge_resource_scope *scope =
        (struct triton_bridge_resource_scope *)TlsGetValue(tls);
    if (scope == NULL || scope->owner == NULL || scope->claimed ||
        scope->owner->hRTDevice.handle != out->hRTDevice)
        return 0;

    scope->claimed = 1;
    out->hRTResource = scope->hRTResource;
    out->allocation_flags_set = scope->allocation_flags_set;
    out->allocation_flags_clear = scope->allocation_flags_clear;
    out->allocation_reserved = scope->allocation_reserved;
    out->allocation_info_flags = scope->allocation_info_flags;
    out->vidpn_source_id = scope->vidpn_source_id;
    out->secondary_enabled = scope->secondary_enabled;
    out->secondary_flags_set = scope->secondary_flags_set;
    out->secondary_flags_clear = scope->secondary_flags_clear;
    out->secondary_info_flags = scope->secondary_info_flags;
    out->secondary_vidpn_source_id = scope->secondary_vidpn_source_id;
    return 1;
}

void __cdecl
AuroraGpuResourceBridgeCompleteCurrentThread(
    const AuroraGpuResourceBridgeResult *result)
{
    if (result == NULL || result->struct_size != sizeof(*result) ||
        result->abi_version != AURORA_GPU_RESOURCE_BRIDGE_ABI_VERSION)
        return;
    DWORD tls = tritonBridgeResourceTls();
    if (tls == TLS_OUT_OF_INDEXES)
        return;
    struct triton_bridge_resource_scope *scope =
        (struct triton_bridge_resource_scope *)TlsGetValue(tls);
    if (scope == NULL || scope->owner == NULL || !scope->claimed ||
        scope->completed ||
        scope->owner->hRTDevice.handle != result->hRTDevice ||
        scope->hRTResource != result->hRTResource)
        return;

    scope->status = result->status;
    scope->hKMResource = result->hKMResource;
    scope->hAllocation = result->hAllocation;
    scope->secondary_hAllocation = result->secondary_hAllocation;
    scope->allocation_size = result->allocation_size;
    scope->completed = 1;
}
