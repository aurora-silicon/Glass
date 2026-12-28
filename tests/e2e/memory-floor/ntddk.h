/* SPDX-License-Identifier: MIT */
/* Just enough of the kernel for AppleMemoryFloor.c on a host. main.c has the functions. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef void VOID, *PVOID, *HANDLE;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN, *PBOOLEAN, KIRQL;
typedef int32_t LONG, NTSTATUS;
typedef uint32_t ULONG, *PULONG;
typedef int64_t LONG64, LONGLONG;
typedef uint64_t ULONG64, ULONGLONG;
typedef const uint16_t *PCWSTR;
typedef union { LONGLONG QuadPart; } PHYSICAL_ADDRESS;
typedef struct { PCWSTR Buffer; } UNICODE_STRING;
typedef struct { int x; } OBJECT_ATTRIBUTES;
typedef struct { int Held; } KSPIN_LOCK;
typedef struct { ULONG TitleIndex, Type, DataLength; UCHAR Data[1]; } KEY_VALUE_PARTIAL_INFORMATION,
    *PKEY_VALUE_PARTIAL_INFORMATION;
typedef struct EX_TIMER_ *PEX_TIMER;
typedef struct CALLBACK_ *PCALLBACK_OBJECT;
typedef struct { LONGLONG NoWakeTolerance; } EXT_SET_PARAMETERS;
typedef void (*EXT_CALLBACK_FN)(PEX_TIMER, PVOID);
typedef void (*CALLBACK_FN)(PVOID, PVOID, PVOID);

#define TRUE 1
#define FALSE 0
#define UNALIGNED
#define MAXULONG 0xffffffffu
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034)
#define DECLSPEC_CACHEALIGN __attribute__((aligned(128)))
#define _Function_class_(x)
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define REG_DWORD 4u
#define PAGE_READWRITE 4u
#define PAGE_NOCACHE 0x200u
#define OBJ_CASE_INSENSITIVE 0u
#define OBJ_PERMANENT 0u
#define OBJ_KERNEL_HANDLE 0u
#define EX_TIMER_NO_WAKE 8u
#define EX_TIMER_UNLIMITED_TOLERANCE ((LONGLONG)-1)
#define KeyValuePartialInformation 2
#define CTL_CODE(a, b, c, d) (((a) << 16) | ((d) << 14) | ((b) << 2) | (c))
#define METHOD_BUFFERED 0u
#define FILE_READ_ACCESS 1u
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlInitUnicodeString(u, s) ((u)->Buffer = (PCWSTR)(s))
#define InitializeObjectAttributes(o, n, a, r, s) ((void)(o), (void)(n))
#define ExInitializeSetTimerParameters(p) ((p)->NoWakeTolerance = 0)
#define ReadNoFence(p) (*(p))
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define ReadNoFence64(p) (*(p))
#define WriteNoFence64(p, v) (*(p) = (v))

ULONG64 Now(void);
ULONG64 TicksPerSecond(void);
ULONG READ_REGISTER_ULONG(volatile ULONG *Register);
VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, size_t Bytes, ULONG Protect);
VOID KeInitializeSpinLock(KSPIN_LOCK *Lock);
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *Irql);
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL Irql);
PEX_TIMER ExAllocateTimer(EXT_CALLBACK_FN Callback, PVOID Context, ULONG Attributes);
BOOLEAN ExSetTimer(PEX_TIMER Timer, LONGLONG Due, LONGLONG Period, EXT_SET_PARAMETERS *Parameters);
BOOLEAN ExCancelTimer(PEX_TIMER Timer, PVOID Parameters);
NTSTATUS ExCreateCallback(PCALLBACK_OBJECT *Callback, OBJECT_ATTRIBUTES *Oa, BOOLEAN Create, BOOLEAN Multiple);
PVOID ExRegisterCallback(PCALLBACK_OBJECT Callback, CALLBACK_FN Function, PVOID Context);
NTSTATUS ZwQueryValueKey(HANDLE Key, UNICODE_STRING *Name, int Class, PVOID Info, ULONG Bytes, PULONG Got);
NTSTATUS ZwDeleteValueKey(HANDLE Key, UNICODE_STRING *Name);
NTSTATUS ZwFlushKey(HANDLE Key);
