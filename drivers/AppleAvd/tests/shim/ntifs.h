/* SPDX-License-Identifier: MIT */
/* Minimal WDK <ntifs.h> host shim for compiling and E2E-testing AppleAvd.c. */
#ifndef AVD_SHIM_NTIFS_H_
#define AVD_SHIM_NTIFS_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#define _In_
#define _Out_
#define _Inout_
#define _In_opt_
#define _Out_opt_
#define _Inout_opt_
#define _In_reads_bytes_(x)
#define _Out_writes_bytes_(x)
#define _Must_inspect_result_
#define __forceinline inline
#define UNREFERENCED_PARAMETER(x) ((void)(x))

typedef void VOID, *PVOID;
typedef unsigned char UCHAR, *PUCHAR, BOOLEAN, BYTE;
typedef char CHAR, *PCHAR;
typedef unsigned short USHORT;
typedef wchar_t WCHAR, *PWCHAR;
typedef const WCHAR *PCWSTR;
typedef int32_t LONG, *PLONG, NTSTATUS;
typedef uint32_t ULONG, *PULONG, ACCESS_MASK;
typedef int64_t LONGLONG, LONG64;
typedef uint64_t ULONGLONG, ULONG64;
typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;
typedef void *HANDLE;
typedef ULONG_PTR PFN_NUMBER, *PPFN_NUMBER;
typedef ULONG NODE_REQUIREMENT;

#define TRUE  1
#define FALSE 0

#define PAGE_SIZE  4096u
#define PAGE_SHIFT 12u

#define PASSIVE_LEVEL  0
#define APC_LEVEL      1
#define DISPATCH_LEVEL 2

typedef UCHAR KIRQL;
typedef UCHAR KPROCESSOR_MODE;
#define KernelMode 0
#define UserMode   1

#define NT_SUCCESS(st) ((NTSTATUS)(st) >= 0)

#define STATUS_SUCCESS                   ((NTSTATUS)0x00000000)
#define STATUS_WAIT_0                    ((NTSTATUS)0x00000000)
#define STATUS_WAIT_1                    ((NTSTATUS)0x00000001)
#define STATUS_PENDING                   ((NTSTATUS)0x00000103)
#define STATUS_END_OF_FILE               ((NTSTATUS)0xC0000011)
#define STATUS_INVALID_HANDLE            ((NTSTATUS)0xC0000008)
#define STATUS_INVALID_PARAMETER         ((NTSTATUS)0xC000000D)
#define STATUS_INVALID_DEVICE_REQUEST    ((NTSTATUS)0xC0000010)
#define STATUS_ACCESS_DENIED             ((NTSTATUS)0xC0000022)
#define STATUS_BUFFER_TOO_SMALL          ((NTSTATUS)0xC0000023)
#define STATUS_CRC_ERROR                 ((NTSTATUS)0xC000003F)
#define STATUS_INSUFFICIENT_RESOURCES    ((NTSTATUS)0xC000009A)
#define STATUS_DEVICE_NOT_READY          ((NTSTATUS)0xC00000A3)
#define STATUS_DEVICE_BUSY               ((NTSTATUS)0x80000011)
#define STATUS_IO_TIMEOUT                ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_SUPPORTED             ((NTSTATUS)0xC00000BB)
#define STATUS_INVALID_IMAGE_FORMAT      ((NTSTATUS)0xC000007B)
#define STATUS_FILE_CLOSED               ((NTSTATUS)0xC0000128)
#define STATUS_INVALID_ADDRESS           ((NTSTATUS)0xC0000141)
#define STATUS_IO_DEVICE_ERROR           ((NTSTATUS)0xC0000185)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182)
#define STATUS_DEVICE_POWER_FAILURE      ((NTSTATUS)0xC000009E)
#define STATUS_NOT_FOUND                 ((NTSTATUS)0xC0000225)
#define STATUS_REVISION_MISMATCH         ((NTSTATUS)0xC0000059)
#define STATUS_DEVICE_ALREADY_ATTACHED   ((NTSTATUS)0xC0000038)

/* CTL_CODE for AppleAvdIoctl.h */
#define METHOD_BUFFERED    0u
#define FILE_READ_ACCESS   0x0001u
#define FILE_WRITE_ACCESS  0x0002u
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((uint32_t)(DeviceType) << 16) | ((uint32_t)(Access) << 14) | ((uint32_t)(Function) << 2) | (uint32_t)(Method))

#define FILE_DEVICE_SECURE_OPEN 0x00000100u

#define PAGE_READONLY        0x02u
#define PAGE_READWRITE       0x04u
#define PAGE_EXECUTE         0x10u
#define PAGE_EXECUTE_READ    0x20u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_NOCACHE         0x200u
#define PAGE_WRITECOMBINE    0x400u

#define MM_ANY_NODE_OK       0x80000000u

#define POOL_FLAG_NON_PAGED  0x00000040ULL
#define POOL_FLAG_PAGED      0x00000100ULL

#define NormalPagePriority   16u
#define MdlMappingNoExecute  0x40000000u
#define MDL_PAGES_LOCKED     0x0002u

typedef enum _MEMORY_CACHING_TYPE {
    MmNonCached = 0,
    MmCached = 1,
    MmWriteCombined = 2,
} MEMORY_CACHING_TYPE;

typedef union _LARGE_INTEGER {
    LONGLONG QuadPart;
} LARGE_INTEGER, PHYSICAL_ADDRESS;

typedef struct _GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} GUID;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    const WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;

#define DECLARE_CONST_UNICODE_STRING(_var, _str) \
    static const UNICODE_STRING _var = { (USHORT)(sizeof(_str) - sizeof(WCHAR)), (USHORT)sizeof(_str), (const WCHAR *)(_str) }

static inline void RtlInitUnicodeString(PUNICODE_STRING dst, PCWSTR src)
{
    size_t n = 0;
    if (src) { while (src[n] != 0) n++; }
    dst->Length = (USHORT)(n * sizeof(WCHAR));
    dst->MaximumLength = (USHORT)((n + 1) * sizeof(WCHAR));
    dst->Buffer = src;
}

#define RtlZeroMemory(dst, len) memset((dst), 0, (len))
#define RtlCopyMemory(dst, src, len) memcpy((dst), (src), (len))

/* Locks, events, timers, rundown */
typedef struct _FAST_MUTEX {
    int Held;
    int LockKind; /* 0 = ctx, 1 = HwLock, 2 = DartLock */
} FAST_MUTEX, *PFAST_MUTEX;

typedef struct _EX_RUNDOWN_REF {
    int Active;
    int Count;
} EX_RUNDOWN_REF, *PEX_RUNDOWN_REF;

typedef struct _KEVENT {
    int Set;
    int Type;
} KEVENT, *PKEVENT;

typedef struct _KTIMER {
    int Armed;
    LONGLONG Due;
} KTIMER, *PKTIMER;

typedef enum _EVENT_TYPE { NotificationEvent = 0, SynchronizationEvent = 1 } EVENT_TYPE;
typedef enum _TIMER_TYPE { NotificationTimer = 0, SynchronizationTimer = 1 } TIMER_TYPE;
typedef enum _KWAIT_REASON { Executive = 0 } KWAIT_REASON;
typedef enum _WAIT_TYPE { WaitAll = 0, WaitAny = 1 } WAIT_TYPE;

typedef struct _KTHREAD { int Dummy; } KTHREAD, *PKTHREAD;
typedef struct _EPROCESS {
    uint32_t Pid;
    int RefCount;
    NTSTATUS ExitStatus;
} EPROCESS, *PEPROCESS;

typedef struct _KAPC_STATE {
    PEPROCESS PrevProcess;
} KAPC_STATE, *PKAPC_STATE;

typedef struct _MDL {
    PVOID StartVa;
    ULONG ByteCount;
    ULONG MdlFlags;
    PVOID MappedUserVa;
    PEPROCESS MappedInProcess;
    ULONG MappedPriority;
    BOOLEAN OwnsPages;
    PFN_NUMBER Pfns[16384];
} MDL, *PMDL;

typedef struct _DEVICE_OBJECT {
    const char *Tag;
    int DaclSetCount;
    int LastDaclProtected;
    uint32_t LastAceCount;
    uint32_t LastAceSids[8][4]; /* [auth, subcnt, sub0, sub1] */
    ACCESS_MASK LastAceMasks[8];
} DEVICE_OBJECT, *PDEVICE_OBJECT;

typedef struct _DRIVER_OBJECT { int Dummy; } DRIVER_OBJECT, *PDRIVER_OBJECT;

/* Security types */
typedef struct _SID_IDENTIFIER_AUTHORITY {
    UCHAR Value[6];
} SID_IDENTIFIER_AUTHORITY;

#define SECURITY_NT_AUTHORITY { { 0, 0, 0, 0, 0, 5 } }
#define SECURITY_MAX_SID_SIZE 68u
#define SECURITY_LOCAL_SYSTEM_RID       0x00000012u
#define SECURITY_BUILTIN_DOMAIN_RID     0x00000020u
#define DOMAIN_ALIAS_RID_ADMINS         0x00000220u
#define SECURITY_AUTHENTICATED_USER_RID 0x0000000Bu

#define FILE_ALL_ACCESS       0x001F01FFu
#define FILE_GENERIC_READ     0x00120089u
#define FILE_GENERIC_WRITE    0x00120116u
#define WRITE_DAC             0x00040000u
#define DACL_SECURITY_INFORMATION 0x00000004u
#define ACL_REVISION          2u
#define SECURITY_DESCRIPTOR_REVISION 1u
#define SE_DACL_PROTECTED     0x1000u

typedef struct _SID {
    UCHAR Revision;
    UCHAR SubAuthorityCount;
    SID_IDENTIFIER_AUTHORITY IdentifierAuthority;
    ULONG SubAuthority[8];
} SID, *PSID;

typedef struct _ACCESS_ALLOWED_ACE {
    uint8_t AceType;
    uint8_t AceFlags;
    uint16_t AceSize;
    ACCESS_MASK Mask;
    ULONG SidStart;
} ACCESS_ALLOWED_ACE;

typedef struct _ACL {
    uint8_t AclRevision;
    uint8_t Sbz1;
    uint16_t AclSize;
    uint16_t AceCount;
    uint16_t Sbz2;
    /* Followed in our shim by captured ACE entries */
    uint32_t ShimSids[8][4];
    ACCESS_MASK ShimMasks[8];
} ACL, *PACL;

typedef struct _SECURITY_DESCRIPTOR {
    uint8_t Revision;
    uint8_t Sbz1;
    uint16_t Control;
    PACL Dacl;
} SECURITY_DESCRIPTOR, *PSECURITY_DESCRIPTOR;

typedef enum _SECURITY_IMPERSONATION_LEVEL {
    SecurityAnonymous = 0,
    SecurityIdentification = 1,
    SecurityImpersonation = 2,
    SecurityDelegation = 3
} SECURITY_IMPERSONATION_LEVEL;

typedef struct _ACCESS_TOKEN {
    BOOLEAN IsAdmin;
} ACCESS_TOKEN, *PACCESS_TOKEN;

typedef struct _SECURITY_SUBJECT_CONTEXT {
    PACCESS_TOKEN ClientToken;
    SECURITY_IMPERSONATION_LEVEL ImpersonationLevel;
    PACCESS_TOKEN PrimaryToken;
} SECURITY_SUBJECT_CONTEXT, *PSECURITY_SUBJECT_CONTEXT;

/* File I/O stubs (tunables) */
typedef struct _OBJECT_ATTRIBUTES {
    PCUNICODE_STRING ObjectName;
    ULONG Attributes;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;
#define OBJ_CASE_INSENSITIVE 0x40u
#define OBJ_KERNEL_HANDLE    0x200u
#define FILE_READ_DATA       0x0001u
#define SYNCHRONIZE          0x00100000u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define FILE_SHARE_READ      0x01u
#define FILE_OPEN            1u
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20u
#define FILE_NON_DIRECTORY_FILE 0x40u
#define THREAD_ALL_ACCESS    0x1FFFFFu
#define IO_NO_INCREMENT      0
#define DPFLTR_IHVDRIVER_ID  77u
#define DPFLTR_ERROR_LEVEL   0u
#define DPFLTR_WARNING_LEVEL 1u
#define DrvRtPoolNxOptIn     1u

#define InitializeObjectAttributes(p, n, a, r, s) do { (p)->ObjectName = (n); (p)->Attributes = (a); (void)(r); (void)(s); } while (0)

typedef struct _IO_STATUS_BLOCK {
    NTSTATUS Status;
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _FILE_STANDARD_INFORMATION {
    LARGE_INTEGER EndOfFile;
} FILE_STANDARD_INFORMATION;

typedef enum _FILE_INFORMATION_CLASS { FileStandardInformation = 5 } FILE_INFORMATION_CLASS;
typedef VOID (*PKSTART_ROUTINE)(PVOID StartContext);

/* SEH macros for host */
#define __try if (1)
#define __except(x) else if (0)
#define EXCEPTION_EXECUTE_HANDLER 1
static inline NTSTATUS GetExceptionCode(void) { return STATUS_ACCESS_DENIED; }

/* Interlocked */
static inline LONG InterlockedIncrement(volatile LONG *v) { return __sync_add_and_fetch(v, 1); }
static inline LONG InterlockedDecrement(volatile LONG *v) { return __sync_sub_and_fetch(v, 1); }
static inline LONG InterlockedCompareExchange(volatile LONG *dst, LONG exch, LONG comp)
{
    return __sync_val_compare_and_swap(dst, comp, exch);
}

static inline void KeMemoryBarrier(void) { __sync_synchronize(); }

/* Shim hooks implemented by AppleAvdKernelInteropTests.c */
ULONG ShimReadRegisterUlong(const volatile ULONG *Addr);
void ShimWriteRegisterUlong(volatile ULONG *Addr, ULONG Val);
#define READ_REGISTER_ULONG(a)     ShimReadRegisterUlong((a))
#define WRITE_REGISTER_ULONG(a, v) ShimWriteRegisterUlong((a), (v))

void ExInitializeDriverRuntime(ULONG Flags);
PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag);
void ExFreePoolWithTag(PVOID Ptr, ULONG Tag);

void ExInitializeFastMutex(PFAST_MUTEX M);
void ExAcquireFastMutex(PFAST_MUTEX M);
void ExReleaseFastMutex(PFAST_MUTEX M);

void ExInitializeRundownProtection(PEX_RUNDOWN_REF R);
void ExReInitializeRundownProtection(PEX_RUNDOWN_REF R);
BOOLEAN ExAcquireRundownProtection(PEX_RUNDOWN_REF R);
void ExReleaseRundownProtection(PEX_RUNDOWN_REF R);
void ExWaitForRundownProtectionRelease(PEX_RUNDOWN_REF R);

KIRQL KeGetCurrentIrql(void);
void KeStallExecutionProcessor(ULONG Us);
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, const LARGE_INTEGER *Interval);
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Freq);
ULONGLONG KeQueryInterruptTime(void);
void KeInitializeTimerEx(PKTIMER Timer, TIMER_TYPE Type);
BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PVOID Dpc);
BOOLEAN KeCancelTimer(PKTIMER Timer);
void KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State);
LONG KeSetEvent(PKEVENT Event, LONG Inc, BOOLEAN Wait);
NTSTATUS KeWaitForMultipleObjects(ULONG Count, PVOID Object[], WAIT_TYPE WaitType,
                                  KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                                  BOOLEAN Alertable, const LARGE_INTEGER *Timeout, PVOID WaitBlock);
NTSTATUS KeWaitForSingleObject(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                               BOOLEAN Alertable, const LARGE_INTEGER *Timeout);

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Size, ULONG Protect);
void MmUnmapIoSpace(PVOID Base, SIZE_T Size);
PVOID MmAllocateContiguousNodeMemory(SIZE_T Bytes, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High,
                                     PHYSICAL_ADDRESS Boundary, ULONG Protect, NODE_REQUIREMENT Node);
void MmFreeContiguousMemory(PVOID Base);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Base);
#define MM_ALLOCATE_FULLY_REQUIRED 0x04u
#define MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS 0x20u
#define MmGetMdlByteCount(m) ((m)->ByteCount)
#define MmGetMdlByteOffset(m) 0u
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High, PHYSICAL_ADDRESS Skip,
                             SIZE_T Bytes, MEMORY_CACHING_TYPE Cache, ULONG Flags);
void MmFreePagesFromMdl(PMDL Mdl);
void ExFreePool(PVOID Ptr);
PMDL IoAllocateMdl(PVOID Va, ULONG Length, BOOLEAN Secondary, BOOLEAN ChargeQuota, PVOID Irp);
void IoFreeMdl(PMDL Mdl);
void MmBuildMdlForNonPagedPool(PMDL Mdl);
static inline PPFN_NUMBER MmGetMdlPfnArray(PMDL Mdl) { return Mdl->Pfns; }
PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, KPROCESSOR_MODE Mode, MEMORY_CACHING_TYPE Cache,
                                   PVOID ReqAddr, ULONG BugCheck, ULONG Priority);
void MmUnmapLockedPages(PVOID Base, PMDL Mdl);

PEPROCESS PsGetCurrentProcess(void);
NTSTATUS PsGetProcessExitStatus(PEPROCESS Process);
void KeStackAttachProcess(PEPROCESS Process, PKAPC_STATE ApcState);
void KeUnstackDetachProcess(PKAPC_STATE ApcState);
void ObReferenceObject(PVOID Obj);
void ObDereferenceObject(PVOID Obj);

extern PVOID *PsThreadType;
NTSTATUS PsCreateSystemThread(HANDLE *ThreadHandle, ACCESS_MASK Access, PVOID ObjAttrs,
                              HANDLE ProcessHandle, PVOID ClientId,
                              PKSTART_ROUTINE StartRoutine, PVOID StartContext);
NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus);
NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK Access, PVOID ObjectType,
                                   KPROCESSOR_MODE Mode, PVOID *Object, PVOID HandleInfo);
NTSTATUS ObOpenObjectByPointer(PVOID Object, ULONG Attrs, PVOID AccessState, ACCESS_MASK Access,
                               PVOID ObjectType, KPROCESSOR_MODE Mode, HANDLE *Handle);
NTSTATUS ZwSetSecurityObject(HANDLE Handle, ULONG Info, PSECURITY_DESCRIPTOR Sd);
NTSTATUS ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, const LARGE_INTEGER *Timeout);
NTSTATUS ZwClose(HANDLE Handle);
NTSTATUS ZwCreateFile(HANDLE *FileHandle, ACCESS_MASK Access, POBJECT_ATTRIBUTES Oa,
                      PIO_STATUS_BLOCK Iosb, LARGE_INTEGER *AllocSize, ULONG FileAttrs,
                      ULONG ShareAccess, ULONG Disp, ULONG CreateOpts, PVOID Ea, ULONG EaLen);
NTSTATUS ZwQueryInformationFile(HANDLE Handle, PIO_STATUS_BLOCK Iosb, PVOID Info,
                                ULONG Length, FILE_INFORMATION_CLASS Class);
NTSTATUS ZwReadFile(HANDLE Handle, HANDLE Event, PVOID Apc, PVOID ApcCtx, PIO_STATUS_BLOCK Iosb,
                    PVOID Buffer, ULONG Length, LARGE_INTEGER *ByteOffset, PULONG Key);

NTSTATUS RtlInitializeSid(PSID Sid, const SID_IDENTIFIER_AUTHORITY *Auth, UCHAR SubCount);
PULONG RtlSubAuthoritySid(PSID Sid, ULONG SubIndex);
ULONG RtlLengthSid(PSID Sid);
NTSTATUS RtlCreateAcl(PACL Acl, ULONG AclLength, ULONG AclRevision);
NTSTATUS RtlAddAccessAllowedAce(PACL Acl, ULONG AceRevision, ACCESS_MASK Mask, PSID Sid);
NTSTATUS RtlCreateSecurityDescriptor(PSECURITY_DESCRIPTOR Sd, ULONG Rev);
NTSTATUS RtlSetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR Sd, BOOLEAN Present, PACL Dacl, BOOLEAN Defaulted);

void SeCaptureSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx);
void SeLockSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx);
void SeUnlockSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx);
void SeReleaseSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx);
BOOLEAN SeTokenIsAdmin(PACCESS_TOKEN Token);

ULONG DbgPrintEx(ULONG ComponentId, ULONG Level, const char *Format, ...);

#endif
