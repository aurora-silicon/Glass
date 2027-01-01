/*
 * Copyright 2026 the Asahi Linux contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * ABI conformance gate for agxw_bridge_ddi.h's vendored WDDM DDI *callback*
 * declarations, exactly parallel to agx_d3dkmt_conformance.cpp for the thunk
 * ABI.
 *
 * NEVER part of the Mesa build. Compiled -- syntax-only, by the same
 * aarch64-w64-mingw32 cross compiler the real build uses -- with -I pointed at
 * the staged real WDK/SDK headers (um/d3dumddi.h + shared/d3dukmdt.h +
 * shared/d3dkmthk.h), which the Aurora UMD build already stages and proves
 * compile cleanly under llvm-mingw. See gpu/honeykrisp-port/bridge/README.md
 * for the exact compile command; run it with:
 *
 *   AURORA_ASAHI_WORKSPACE=... zsh gpu/honeykrisp-port/bridge/run-conformance.sh
 *
 * The real headers are included at global scope; agxw_bridge_ddi.h is included
 * inside `namespace vend`, so both sets of types coexist and every size and
 * field offset is compared pairwise at compile time. A layout drift -- an
 * offset off by a field, a version-gated device-callback slot that shifts --
 * is a hard compile error naming the exact member.
 *
 * This is the load-bearing correctness check for the runtime-device bridge:
 * these structs are written by dxgkrnl, so a wrong offset is memory
 * corruption on hardware. It is verifiable on a macOS host with no Windows.
 */

#include <windows.h>
/* d3dukmdt.h and d3dumddi.h refuse direct inclusion and need the D3D9
 * prerequisite types; d3d10umddi.h is the supported entry point that pulls the
 * full DDI chain (including D3DDDICB_ and D3DDDI_DEVICECALLBACKS), exactly as
 * the Aurora UMD includes it. */
#include <d3d10umddi.h>

#include <cstddef>
#include <cstdbool>
#include <cstdint>
#include <type_traits>
#define AURORA_GPU_BRIDGE_API
#include "aurora_gpu_bridge.h"
static_assert(AURORA_GPU_BRIDGE_ABI_VERSION == 4, "publisher ABI");
static_assert(sizeof(AuroraGpuBridge) == (sizeof(void *) == 8 ? 64 : 36),
              "Win32/Win64 bridge v4 size");
static_assert(offsetof(AuroraGpuBridge, hRTAdapter) == (sizeof(void *) == 8 ? 48 : 28),
              "ABI4 appends adapter");

namespace vend {
#include "agxw_bridge_ddi.h"
}

#define CHECK_SIZE(REAL, VEND)                                                 \
   static_assert(sizeof(REAL) == sizeof(vend::VEND),                          \
                 "sizeof mismatch: " #REAL " vs " #VEND)

#define CHECK_OFF(REAL, VEND, RF, VF)                                         \
   static_assert(offsetof(REAL, RF) == offsetof(vend::VEND, VF),             \
                 "offset mismatch: " #REAL "." #RF " vs " #VEND "." #VF)

/* Pointer-width context handle must be a real HANDLE, not the 32-bit
 * D3DKMT_HANDLE the thunk path uses. */
static_assert(sizeof(vend::agxw_ddi_handle) == sizeof(HANDLE), "ctx handle");

static_assert(std::is_same<PFND3DDDI_QUERYADAPTERINFOCB,
              HRESULT (APIENTRY *)(HANDLE, const D3DDDICB_QUERYADAPTERINFO *)>::value,
              "QueryAdapterInfo callback uses runtime adapter");
CHECK_SIZE(D3DDDICB_QUERYADAPTERINFO, agxw_ddi_queryadapterinfo);
CHECK_OFF(D3DDDICB_QUERYADAPTERINFO, agxw_ddi_queryadapterinfo, pPrivateDriverData, pPrivateDriverData);
CHECK_OFF(D3DDDICB_QUERYADAPTERINFO, agxw_ddi_queryadapterinfo, PrivateDriverDataSize, PrivateDriverDataSize);

CHECK_SIZE(D3DDDICB_ESCAPE, agxw_ddi_escape);
CHECK_OFF(D3DDDICB_ESCAPE, agxw_ddi_escape, hDevice, hDevice);
CHECK_OFF(D3DDDICB_ESCAPE, agxw_ddi_escape, Flags, Flags);
CHECK_OFF(D3DDDICB_ESCAPE, agxw_ddi_escape, pPrivateDriverData, pPrivateDriverData);
CHECK_OFF(D3DDDICB_ESCAPE, agxw_ddi_escape, PrivateDriverDataSize, PrivateDriverDataSize);
CHECK_OFF(D3DDDICB_ESCAPE, agxw_ddi_escape, hContext, hContext);
static_assert(std::is_same<PFND3DDDI_ESCAPECB,
              HRESULT (APIENTRY *)(HANDLE, const D3DDDICB_ESCAPE *)>::value,
              "Escape callback requires runtime adapter and const typed payload");
static_assert(sizeof(vend::agxw_ddi_handle) != sizeof(D3DKMT_HANDLE) ||
                 sizeof(HANDLE) == sizeof(D3DKMT_HANDLE),
              "ctx handle is pointer-width");

/* ---- D3DDDICB_ALLOCATE + D3DDDI_ALLOCATIONINFO2 (reused agx_kmt_) ---- */
CHECK_SIZE(D3DDDICB_ALLOCATE, agxw_ddi_allocate);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, pPrivateDriverData,
          pPrivateDriverData);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, PrivateDriverDataSize,
          PrivateDriverDataSize);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, hResource, hResource);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, hKMResource, hKMResource);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, NumAllocations, NumAllocations);
CHECK_OFF(D3DDDICB_ALLOCATE, agxw_ddi_allocate, pAllocationInfo2,
          pAllocationInfo2);
CHECK_SIZE(D3DDDI_ALLOCATIONINFO2, agx_kmt_allocationinfo2);
CHECK_OFF(D3DDDI_ALLOCATIONINFO2, agx_kmt_allocationinfo2, hAllocation,
          hAllocation);
CHECK_OFF(D3DDDI_ALLOCATIONINFO2, agx_kmt_allocationinfo2, pPrivateDriverData,
          pPrivateDriverData);
CHECK_OFF(D3DDDI_ALLOCATIONINFO2, agx_kmt_allocationinfo2, GpuVirtualAddress,
          GpuVirtualAddress);

/* ---- D3DDDICB_DEALLOCATE2 ---- */
CHECK_SIZE(D3DDDICB_DEALLOCATE2, agxw_ddi_deallocate2);
CHECK_OFF(D3DDDICB_DEALLOCATE2, agxw_ddi_deallocate2, hResource, hResource);
CHECK_OFF(D3DDDICB_DEALLOCATE2, agxw_ddi_deallocate2, NumAllocations,
          NumAllocations);
CHECK_OFF(D3DDDICB_DEALLOCATE2, agxw_ddi_deallocate2, HandleList, HandleList);
CHECK_OFF(D3DDDICB_DEALLOCATE2, agxw_ddi_deallocate2, Flags, Flags);

constexpr D3DDDICB_DESTROYALLOCATION2FLAGS
real_destroy_flags(unsigned assume_not_in_use, unsigned synchronous)
{
   D3DDDICB_DESTROYALLOCATION2FLAGS flags = {};
   flags.AssumeNotInUse = assume_not_in_use;
   flags.SynchronousDestroy = synchronous;
   return flags;
}
/*
 * COVERAGE NOTE -- read before "strengthening" this back.
 *
 * What we WANT to assert is that AssumeNotInUse really occupies bit 0 and
 * SynchronousDestroy bit 1 of the union, i.e. that our vendored constants match
 * the WDK's actual bit positions. That is NOT expressible here, and the two
 * obvious ways to write it are both hard errors on this toolchain:
 *
 *   - writing the bitfield then reading `.Value` reads an INACTIVE union member,
 *     which clang 22 rejects in a constant expression under every -std tried
 *     (c++17/20/2b) -- "read of member 'Value' of union with active member ...
 *     is not allowed in a constant expression";
 *   - std::bit_cast<UINT>(flags) is rejected too -- "bit_cast from a union type
 *     is not allowed in a constant expression".
 *
 * Tying a named bitfield to a numeric value requires crossing the active-member
 * boundary either way, so there is no constexpr form. A runtime check is also
 * unavailable: this gate is -fsyntax-only and cross-compiled to Windows ARM64,
 * so the translation unit is never linked or executed on the build host.
 *
 * So this asserts the part that IS host-provable -- the two fields are
 * independent single-bit fields, read back through the ACTIVE member, and our
 * vendored constants are the first two bits -- and deliberately does NOT prove
 * the field-to-bit mapping. That mapping stays covered empirically: every
 * DestroyAllocation2 on hardware exercises it, and a mismatch surfaces as
 * allocation-teardown failures rather than silence.
 */
constexpr bool destroy_flag_layout_ok()
{
   D3DDDICB_DESTROYALLOCATION2FLAGS a = {};
   a.AssumeNotInUse = 1u;
   D3DDDICB_DESTROYALLOCATION2FLAGS b = {};
   b.SynchronousDestroy = 1u;
   return a.AssumeNotInUse == 1u && a.SynchronousDestroy == 0u &&
          b.SynchronousDestroy == 1u && b.AssumeNotInUse == 0u &&
          AGXW_DDI_DESTROY_ASSUME_NOT_IN_USE == (1u << 0) &&
          AGXW_DDI_DESTROY_SYNCHRONOUS == (1u << 1);
}
static_assert(destroy_flag_layout_ok(),
              "DestroyAllocation2 flag bits / vendored constants");

/* ---- D3DDDICB_EVICT ---- */
CHECK_SIZE(D3DDDICB_EVICT, agxw_ddi_evict);
CHECK_OFF(D3DDDICB_EVICT, agxw_ddi_evict, NumAllocations, NumAllocations);
CHECK_OFF(D3DDDICB_EVICT, agxw_ddi_evict, AllocationList, AllocationList);
CHECK_OFF(D3DDDICB_EVICT, agxw_ddi_evict, Flags, Flags);
CHECK_OFF(D3DDDICB_EVICT, agxw_ddi_evict, NumBytesToTrim, NumBytesToTrim);

/* ---- D3DDDICB_LOCK2 / UNLOCK2 / INVALIDATECACHE ---- */
CHECK_SIZE(D3DDDICB_LOCK2, agxw_ddi_lock2);
CHECK_OFF(D3DDDICB_LOCK2, agxw_ddi_lock2, hAllocation, hAllocation);
CHECK_OFF(D3DDDICB_LOCK2, agxw_ddi_lock2, Flags, Flags);
CHECK_OFF(D3DDDICB_LOCK2, agxw_ddi_lock2, pData, pData);
CHECK_SIZE(D3DDDICB_UNLOCK2, agxw_ddi_unlock2);
CHECK_OFF(D3DDDICB_UNLOCK2, agxw_ddi_unlock2, hAllocation, hAllocation);
CHECK_SIZE(D3DDDICB_INVALIDATECACHE, agxw_ddi_invalidatecache);
CHECK_OFF(D3DDDICB_INVALIDATECACHE, agxw_ddi_invalidatecache, hAllocation,
          hAllocation);
CHECK_OFF(D3DDDICB_INVALIDATECACHE, agxw_ddi_invalidatecache, Offset, Offset);
CHECK_OFF(D3DDDICB_INVALIDATECACHE, agxw_ddi_invalidatecache, Length, Length);

/* ---- Paging queue ---- */
CHECK_SIZE(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue);
CHECK_OFF(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue, Priority,
          Priority);
CHECK_OFF(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue, hPagingQueue,
          hPagingQueue);
CHECK_OFF(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue, hSyncObject,
          hSyncObject);
CHECK_OFF(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue,
          FenceValueCPUVirtualAddress, FenceValueCPUVirtualAddress);
CHECK_OFF(D3DDDICB_CREATEPAGINGQUEUE, agxw_ddi_createpagingqueue,
          PhysicalAdapterIndex, PhysicalAdapterIndex);
CHECK_SIZE(D3DDDI_DESTROYPAGINGQUEUE, agxw_ddi_destroypagingqueue);
CHECK_OFF(D3DDDI_DESTROYPAGINGQUEUE, agxw_ddi_destroypagingqueue, hPagingQueue,
          hPagingQueue);

/* ---- GPU VA ---- */
CHECK_SIZE(D3DDDICB_FREEGPUVIRTUALADDRESS, agxw_ddi_freegpuva);
CHECK_OFF(D3DDDICB_FREEGPUVIRTUALADDRESS, agxw_ddi_freegpuva, BaseAddress,
          BaseAddress);
CHECK_OFF(D3DDDICB_FREEGPUVIRTUALADDRESS, agxw_ddi_freegpuva, Size, Size);
CHECK_SIZE(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva);
CHECK_OFF(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva, hContext,
          hContext);
CHECK_OFF(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva, hFenceObject,
          hFenceObject);
CHECK_OFF(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva, NumOperations,
          NumOperations);
CHECK_OFF(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva, Operations,
          Operations);
CHECK_OFF(D3DDDICB_UPDATEGPUVIRTUALADDRESS, agxw_ddi_updategpuva, FenceValue,
          FenceValue);

/* ---- Contexts + submission ---- */
CHECK_SIZE(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual,
          NodeOrdinal, NodeOrdinal);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual,
          EngineAffinity, EngineAffinity);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual, Flags,
          Flags);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual,
          pPrivateDriverData, pPrivateDriverData);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual,
          PrivateDriverDataSize, PrivateDriverDataSize);
CHECK_OFF(D3DDDICB_CREATECONTEXTVIRTUAL, agxw_ddi_createcontextvirtual,
          hContext, hContext);
CHECK_SIZE(D3DDDICB_DESTROYCONTEXT, agxw_ddi_destroycontext);
CHECK_OFF(D3DDDICB_DESTROYCONTEXT, agxw_ddi_destroycontext, hContext, hContext);

CHECK_SIZE(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, Commands, Commands);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, CommandLength,
          CommandLength);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, Flags, Flags);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, BroadcastContextCount,
          BroadcastContextCount);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, BroadcastContext,
          BroadcastContext);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, pPrivateDriverData,
          pPrivateDriverData);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, PrivateDriverDataSize,
          PrivateDriverDataSize);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, NumPrimaries,
          NumPrimaries);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, WrittenPrimaries,
          WrittenPrimaries);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, NumHistoryBuffers,
          NumHistoryBuffers);
CHECK_OFF(D3DDDICB_SUBMITCOMMAND, agxw_ddi_submitcommand, HistoryBufferArray,
          HistoryBufferArray);

/* ---- Sync objects ---- */
CHECK_SIZE(D3DDDICB_CREATESYNCHRONIZATIONOBJECT2, agxw_ddi_createsyncobj2);
CHECK_OFF(D3DDDICB_CREATESYNCHRONIZATIONOBJECT2, agxw_ddi_createsyncobj2, Info,
          Info);
CHECK_OFF(D3DDDICB_CREATESYNCHRONIZATIONOBJECT2, agxw_ddi_createsyncobj2,
          hSyncObject, hSyncObject);
CHECK_SIZE(D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT, agxw_ddi_destroysyncobj);
CHECK_OFF(D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT, agxw_ddi_destroysyncobj,
          hSyncObject, hSyncObject);
CHECK_SIZE(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU,
           agxw_ddi_signalsyncfromcpu);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_signalsyncfromcpu, ObjectCount, ObjectCount);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_signalsyncfromcpu, ObjectHandleArray, ObjectHandleArray);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_signalsyncfromcpu, FenceValueArray, FenceValueArray);
CHECK_SIZE(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU,
           agxw_ddi_waitsyncfromcpu);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_waitsyncfromcpu, ObjectCount, ObjectCount);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_waitsyncfromcpu, hAsyncEvent, hAsyncEvent);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU,
          agxw_ddi_waitsyncfromcpu, Flags, Flags);
CHECK_SIZE(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU,
           agxw_ddi_signalsyncfromgpu);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_signalsyncfromgpu, hContext, hContext);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_signalsyncfromgpu, ObjectCount, ObjectCount);
CHECK_OFF(D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_signalsyncfromgpu, ObjectHandleArray, ObjectHandleArray);
CHECK_SIZE(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU,
           agxw_ddi_waitsyncfromgpu);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_waitsyncfromgpu, hContext, hContext);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_waitsyncfromgpu, ObjectCount, ObjectCount);
CHECK_OFF(D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU,
          agxw_ddi_waitsyncfromgpu, ObjectHandleArray, ObjectHandleArray);

/* ---- The device callback table: every member this bridge reads must sit at
 * the runtime's offset, or a wrong pointer is fetched and called. ---- */
#define CHECK_CB_OFF(F)                                                       \
   static_assert(offsetof(D3DDDI_DEVICECALLBACKS, F) ==                        \
                    offsetof(vend::agxw_ddi_devicecallbacks, F),               \
                 "device-callback slot moved: " #F)
CHECK_CB_OFF(pfnAllocateCb);
CHECK_CB_OFF(pfnEscapeCb);
CHECK_CB_OFF(pfnDestroyContextCb);
CHECK_CB_OFF(pfnDestroySynchronizationObjectCb);
CHECK_CB_OFF(pfnCreateSynchronizationObject2Cb);
CHECK_CB_OFF(pfnMakeResidentCb);
CHECK_CB_OFF(pfnEvictCb);
CHECK_CB_OFF(pfnWaitForSynchronizationObjectFromCpuCb);
CHECK_CB_OFF(pfnSignalSynchronizationObjectFromCpuCb);
CHECK_CB_OFF(pfnWaitForSynchronizationObjectFromGpuCb);
CHECK_CB_OFF(pfnSignalSynchronizationObjectFromGpuCb);
CHECK_CB_OFF(pfnCreatePagingQueueCb);
CHECK_CB_OFF(pfnDestroyPagingQueueCb);
CHECK_CB_OFF(pfnLock2Cb);
CHECK_CB_OFF(pfnUnlock2Cb);
CHECK_CB_OFF(pfnInvalidateCacheCb);
CHECK_CB_OFF(pfnReserveGpuVirtualAddressCb);
CHECK_CB_OFF(pfnFreeGpuVirtualAddressCb);
CHECK_CB_OFF(pfnUpdateGpuVirtualAddressCb);
CHECK_CB_OFF(pfnCreateContextVirtualCb);
CHECK_CB_OFF(pfnSubmitCommandCb);
CHECK_CB_OFF(pfnDeallocate2Cb);

int main(void) { return 0; }
