/* SPDX-License-Identifier: MIT */
/* Just enough of the kernel for ApplePowerBudget.c on a host. main.c has the functions. */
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
typedef union { LONGLONG QuadPart; } PHYSICAL_ADDRESS;
typedef struct FILE_ *PFILE_OBJECT;
typedef struct DEVICE_ *PDEVICE_OBJECT;

#define TRUE 1
#define FALSE 0
#define MAXULONG 0xffffffffu
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5)
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120)
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define PAGE_READONLY 2u
#define PAGE_NOCACHE 0x200u
#define CTL_CODE(a, b, c, d) (((a) << 16) | ((d) << 14) | ((b) << 2) | (c))
#define METHOD_BUFFERED 0u
#define FILE_READ_ACCESS 1u
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)

static inline size_t
RtlCompareMemory(const void *A, const void *B, size_t N)
{
    size_t i = 0;
    while (i < N && ((const uint8_t *)A)[i] == ((const uint8_t *)B)[i]) i++;
    return i;
}

ULONG64 Now(void);
ULONG64 TicksPerSecond(void);
ULONGLONG KeQueryInterruptTime(void);
ULONG READ_REGISTER_ULONG(volatile ULONG *Register);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, size_t Bytes, ULONG Protect);
VOID MmUnmapIoSpace(PVOID Va, size_t Bytes);
