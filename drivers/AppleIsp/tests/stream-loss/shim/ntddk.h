/* SPDX-License-Identifier: MIT */
/*
 * As much of the kernel as AppleIspStream.c and AppleIspDirect.c use, for the
 * host.  What waits, locks, allocates or touches a register is in
 * StreamLossTests.c; there every such call is a place where another thread may
 * run.
 */
#ifndef SHIM_NTDDK_H
#define SHIM_NTDDK_H
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define VOID void
#define TRUE 1
#define FALSE 0
#define NTAPI
#define KSDDKAPI
#define EXTERN_C extern
#define FORCEINLINE inline
#define __forceinline inline
#define __stdcall
#define PAGED_CODE() ((void)0)
#define C_ASSERT(e) _Static_assert(e, #e)
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define _In_
#define _In_opt_
#define _In_z_
#define _Out_
#define _Out_opt_
#define _Inout_
#define _Inout_opt_
#define _In_reads_(n)
#define _In_reads_bytes_(n)
#define _Out_writes_(n)
#define _Out_writes_bytes_(n)
#define _Inout_updates_(n)
#define _Inout_updates_bytes_(n)
#define _IRQL_requires_max_(l)
#define _IRQL_requires_(l)
#define _Acquires_lock_(l)
#define _Releases_lock_(l)
#define _Must_inspect_result_
#define _Success_(e)
#define _Outptr_
#define _Outptr_opt_

typedef char CHAR;
typedef unsigned char UCHAR, BOOLEAN, KIRQL, *PUCHAR, *PBOOLEAN;
typedef uint16_t USHORT, WCHAR;
typedef int32_t LONG, NTSTATUS;
typedef uint32_t ULONG, *PULONG;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG, KAFFINITY, ULONG_PTR;
typedef size_t SIZE_T;
typedef void *PVOID, *HANDLE;
typedef const WCHAR *PCWSTR;
typedef int DEVICE_POWER_STATE, SYSTEM_POWER_STATE;
typedef struct { ULONG Data1; USHORT Data2, Data3; UCHAR Data4[8]; } GUID;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { ULONG_PTR Information; NTSTATUS Status; } IO_STATUS_BLOCK;
typedef struct { LARGE_INTEGER EndOfFile; } FILE_STANDARD_INFORMATION;
typedef struct { int x; } OBJECT_ATTRIBUTES;
typedef struct _IRP { IO_STATUS_BLOCK IoStatus; } *PIRP;
enum { CmResourceTypeMemory = 3, CmResourceTypeMemoryLarge = 7 };
typedef struct _CM_PARTIAL_RESOURCE_DESCRIPTOR {
    UCHAR Type;
    USHORT Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct _CM_PARTIAL_RESOURCE_LIST {
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[1];
} CM_PARTIAL_RESOURCE_LIST, *PCM_PARTIAL_RESOURCE_LIST;
typedef struct _CM_FULL_RESOURCE_DESCRIPTOR {
    CM_PARTIAL_RESOURCE_LIST PartialResourceList;
} CM_FULL_RESOURCE_DESCRIPTOR;
typedef struct _CM_RESOURCE_LIST {
    ULONG Count;
    CM_FULL_RESOURCE_DESCRIPTOR List[1];
} CM_RESOURCE_LIST, *PCM_RESOURCE_LIST;
static inline ULONGLONG RtlCmDecodeMemIoResource(PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc,
                                                 ULONGLONG *Start)
{
    if (Start)
        *Start = (ULONGLONG)Desc->u.Memory.Start.QuadPart;
    return (ULONGLONG)Desc->u.Memory.Length;
}
typedef struct _KINTERRUPT *PKINTERRUPT;
typedef PVOID PDEVICE_OBJECT;
typedef ULONG_PTR PFN_NUMBER;
typedef struct _MDL *PMDL;
#define PAGE_SIZE 0x1000u

#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_WAIT_0 0
#define STATUS_TIMEOUT 0x102
#define STATUS_PENDING 0x103
#define NT_ERR(x) ((NTSTATUS)(0xC0000000u | (x)))
#define STATUS_INVALID_PARAMETER NT_ERR(0x0d)
#define STATUS_INVALID_DEVICE_REQUEST NT_ERR(0x10)
#define STATUS_DEVICE_BUSY NT_ERR(0x80000011u)
#define STATUS_BUFFER_OVERFLOW NT_ERR(0x80000005u)
#define STATUS_INSUFFICIENT_RESOURCES NT_ERR(0x9a)
#define STATUS_DEVICE_NOT_READY NT_ERR(0xa3)
#define STATUS_IO_TIMEOUT NT_ERR(0xb5)
#define STATUS_NOT_SUPPORTED NT_ERR(0xbb)
#define STATUS_DEVICE_POWER_FAILURE NT_ERR(0x9e)
#define STATUS_FILE_INVALID NT_ERR(0x98)
#define STATUS_OBJECT_NAME_NOT_FOUND NT_ERR(0x34)
#define STATUS_NOT_FOUND NT_ERR(0x225)
#define STATUS_DEVICE_CONFIGURATION_ERROR NT_ERR(0x182)
#define STATUS_DATA_ERROR NT_ERR(0x3e)
#define STATUS_NO_SUCH_DEVICE NT_ERR(0x0e)
#define STATUS_INVALID_DEVICE_STATE NT_ERR(0x184)
#define STATUS_INTERNAL_ERROR NT_ERR(0xe5)
#define STATUS_DEVICE_PROTOCOL_ERROR NT_ERR(0x186)
#define STATUS_INVALID_IMAGE_FORMAT NT_ERR(0x7b)
#define STATUS_END_OF_FILE NT_ERR(0x11)
#define STATUS_INVALID_BUFFER_SIZE NT_ERR(0x206)

/* ---- objects one can wait for ---- */
enum { OBJ_MUTEX = 1, OBJ_EVENT, OBJ_THREAD };
typedef struct { int Type, Rank, Owner, Depth; } KMUTEX;
typedef struct { int Type; BOOLEAN Sync, Set; } KEVENT;
typedef struct { int Held; } KSPIN_LOCK;
typedef struct _KDPC *PKDPC;
typedef VOID KDEFERRED_ROUTINE(PKDPC, PVOID, PVOID, PVOID);
typedef struct _KDPC { KDEFERRED_ROUTINE *Routine; PVOID Context; } KDPC;
typedef struct { ULONGLONG Due, Period; PKDPC Dpc; BOOLEAN Active; } KTIMER;
typedef VOID KSTART_ROUTINE(PVOID);
enum { Executive, KernelMode, WaitAny, NotificationEvent, SynchronizationEvent,
       NotificationTimer, IO_NO_INCREMENT, MmCached, MmNonCached, POOL_FLAG_NON_PAGED,
       THREAD_ALL_ACCESS, PASSIVE_LEVEL, DISPATCH_LEVEL, DPFLTR_IHVVIDEO_ID,
       DPFLTR_ERROR_LEVEL, DPFLTR_INFO_LEVEL, PAGE_READWRITE, PAGE_READONLY, PAGE_NOCACHE,
       PAGE_WRITECOMBINE };
extern PVOID PsThreadTypeObject, *PsThreadType;

VOID KeInitializeMutex(KMUTEX *M, ULONG Level);
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS KeWaitForMultipleObjects(ULONG Count, PVOID *Objects, int Type, int Reason, int Mode,
                                  BOOLEAN Alertable, PLARGE_INTEGER Timeout, PVOID Blocks);
LONG KeReleaseMutex(KMUTEX *M, BOOLEAN Wait);
VOID KeInitializeEvent(KEVENT *E, int Type, BOOLEAN State);
LONG KeSetEvent(KEVENT *E, int Increment, BOOLEAN Wait);
VOID KeInitializeTimerEx(KTIMER *T, int Type);
BOOLEAN KeSetTimerEx(KTIMER *T, LARGE_INTEGER Due, LONG Period, PKDPC Dpc);
BOOLEAN KeCancelTimer(KTIMER *T);
VOID KeInitializeDpc(PKDPC Dpc, KDEFERRED_ROUTINE *Routine, PVOID Context);
VOID KeFlushQueuedDpcs(VOID);
VOID KeInitializeSpinLock(KSPIN_LOCK *L);
VOID KeAcquireSpinLock(KSPIN_LOCK *L, KIRQL *Irql);
VOID KeReleaseSpinLock(KSPIN_LOCK *L, KIRQL Irql);
KIRQL KeAcquireInterruptSpinLock(PKINTERRUPT I);
VOID KeReleaseInterruptSpinLock(PKINTERRUPT I, KIRQL Irql);
KIRQL KeGetCurrentIrql(VOID);
ULONGLONG KeQueryInterruptTime(VOID);
VOID KeStallExecutionProcessor(ULONG Us);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
NTSTATUS PsCreateSystemThread(HANDLE *H, ULONG Access, PVOID A, HANDLE P, PVOID C, KSTART_ROUTINE *Start, PVOID Context);
VOID PsTerminateSystemThread(NTSTATUS Status);
NTSTATUS ObReferenceObjectByHandle(HANDLE H, ULONG Access, PVOID Type, int Mode, PVOID *Object, PVOID Info);
VOID ObDereferenceObject(PVOID Object);
PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T Size, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High, PHYSICAL_ADDRESS Bound, int Cache);
PVOID MmAllocateContiguousMemory(SIZE_T Size, PHYSICAL_ADDRESS High);
VOID MmFreeContiguousMemorySpecifyCache(PVOID P, SIZE_T Size, int Cache);
VOID MmFreeContiguousMemory(PVOID P);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID P);
/* Pages that lie apart, StreamLossTests.c hands them out. */
#define MM_ALLOCATE_FULLY_REQUIRED 0x4u
#define MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS 0x20u
#define NormalPagePriority 16u
#define MdlMappingNoExecute 0x40000000u
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High, PHYSICAL_ADDRESS Skip,
                             SIZE_T Total, int Cache, ULONG Flags);
VOID MmFreePagesFromMdl(PMDL Mdl);
VOID ExFreePool(PVOID P);
ULONG MmGetMdlByteCount(PMDL Mdl);
PFN_NUMBER *MmGetMdlPfnArray(PMDL Mdl);
PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, int Mode, int Cache, PVOID At, ULONG BugCheck, ULONG Priority);
VOID MmUnmapLockedPages(PVOID P, PMDL Mdl);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Size, ULONG Protect);
VOID MmUnmapIoSpace(PVOID P, SIZE_T Size);
PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Size, ULONG Tag);
VOID ExFreePoolWithTag(PVOID P, ULONG Tag);
ULONG READ_REGISTER_ULONG(volatile ULONG *R);
VOID WRITE_REGISTER_ULONG(volatile ULONG *R, ULONG V);
ULONGLONG READ_REGISTER_ULONG64(volatile ULONGLONG *R);
VOID WRITE_REGISTER_ULONG64(volatile ULONGLONG *R, ULONGLONG V);

#define KeMemoryBarrier() __sync_synchronize()
#define _ARM64_BARRIER_SY 0
#define __dsb(x) ((void)0)
#define RtlZeroMemory(d, n) memset(d, 0, n)
VOID RtlCopyMemory(PVOID To, const void *From, SIZE_T Size);
#define RtlMoveMemory memmove
#define InterlockedExchange(p, v) __sync_lock_test_and_set(p, v)
#define InterlockedIncrement(p) __sync_add_and_fetch(p, 1)
#define DbgPrintEx(a, b, ...) ((void)0)

/* No files here: the driver goes on without the setfile. */
#define OBJ_CASE_INSENSITIVE 0
#define OBJ_KERNEL_HANDLE 0
#define FILE_SHARE_READ 0
#define FILE_OPEN 0
#define FILE_SYNCHRONOUS_IO_NONALERT 0
#define FILE_NON_DIRECTORY_FILE 0
#define FILE_ATTRIBUTE_NORMAL 0
#define FileStandardInformation 0
#define GENERIC_READ 0
#define SYNCHRONIZE 0
#define RtlInitUnicodeString(u, s) ((void)(u), (void)(s))
#define InitializeObjectAttributes(o, n, a, r, s) ((void)(o), (void)(n))
#define ZwCreateFile(...) STATUS_OBJECT_NAME_NOT_FOUND
#define ZwQueryInformationFile(...) STATUS_OBJECT_NAME_NOT_FOUND
#define ZwReadFile(...) STATUS_OBJECT_NAME_NOT_FOUND
#define ZwClose(h) ((void)(h))
#endif
