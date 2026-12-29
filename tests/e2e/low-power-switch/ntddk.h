/* SPDX-License-Identifier: MIT */
/* Just enough of the kernel for AppleLowPowerSwitch.c on a host. main.c has the functions. */
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, BOOLEAN;
typedef int32_t LONG, NTSTATUS;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t ULONGLONG;
typedef intptr_t LONG_PTR;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef const GUID *LPCGUID;
typedef struct DEVICE_ *PDEVICE_OBJECT;
typedef struct { const wchar_t *Buffer; } UNICODE_STRING;
typedef struct { pthread_mutex_t Lock; pthread_cond_t Set; bool Signaled; } KEVENT;
typedef enum { NotificationEvent, SynchronizationEvent } EVENT_TYPE;
enum { Executive, KernelMode };

/* wdm.h, Windows 11 24H2 */
typedef enum {
    PoEffectivePowerModeBatterySaver,
    PoEffectivePowerModeBetterBattery,
    PoEffectivePowerModeBalanced,
    PoEffectivePowerModeHighPerformance,
    PoEffectivePowerModeMaxPerformance,
    PoEffectivePowerModeGameMode,
    PoEffectivePowerModeMixedReality
} PO_EFFECTIVE_POWER_MODE;
#define PO_EFFECTIVE_POWER_MODE_V1 1u
typedef struct EPM_ *PO_EPM_HANDLE;
typedef VOID (*PPO_EFFECTIVE_POWER_MODE_CALLBACK)(PO_EFFECTIVE_POWER_MODE Mode, VOID *Context);
typedef NTSTATUS (*PPOWER_SETTING_CALLBACK)(LPCGUID Setting, PVOID Value, ULONG Length, PVOID Context);

#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001)
#define IO_NO_INCREMENT 0
#define CTL_CODE(a, b, c, d) (((a) << 16) | ((d) << 14) | ((b) << 2) | (c))
#define METHOD_BUFFERED 0u
#define FILE_READ_ACCESS 1u
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, v, c) __sync_val_compare_and_swap((p), (c), (v))
#define RtlInitUnicodeString(s, t) ((s)->Buffer = (t))

static inline size_t
RtlCompareMemory(const void *A, const void *B, size_t N)
{
    size_t i = 0;
    while (i < N && ((const uint8_t *)A)[i] == ((const uint8_t *)B)[i]) i++;
    return i;
}

VOID KeInitializeEvent(KEVENT *Event, EVENT_TYPE Type, BOOLEAN State);
LONG KeSetEvent(KEVENT *Event, LONG Increment, BOOLEAN Wait);
NTSTATUS KeWaitForSingleObject(KEVENT *Event, int Reason, int Mode, BOOLEAN Alertable, PVOID Timeout);
PVOID MmGetSystemRoutineAddress(UNICODE_STRING *Name);
NTSTATUS PoRegisterPowerSettingCallback(PDEVICE_OBJECT Device, LPCGUID Setting, PPOWER_SETTING_CALLBACK Callback,
                                        PVOID Context, PVOID *Handle);
