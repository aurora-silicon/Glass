/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_IOCTL_H_
#define APPLE_PMP_IOCTL_H_

#include <stdint.h>

/* {c94a6e71-41b3-4f82-9e55-8a31d7f04b12} */
#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_PMP,
            0xc94a6e71, 0x41b3, 0x4f82,
            0x9e, 0x55, 0x8a, 0x31, 0xd7, 0xf0, 0x4b, 0x12);
#endif

#define APPLE_PMP_DEVICE_TYPE 0x8A50u

#ifdef CTL_CODE
#define IOCTL_APPLE_PMP_QUERY_STATUS \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_AGX_HANDSHAKE \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_SET_GPU_BUSY \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* For a caller that asks every few milliseconds: three report words, nothing written, never waits.
 * STATUS_DEVICE_BUSY: ask again. STATUS_DEVICE_POWERED_OFF: the PMP is about to stop or stopped. */
#define IOCTL_APPLE_PMP_QUERY_FAST_DIE \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* The PMP's own die temperatures. Nothing is written. STATUS_DEVICE_BUSY: ask again. */
#define IOCTL_APPLE_PMP_QUERY_TEMPS \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_PMC_CTL \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#else
#define IOCTL_APPLE_PMP_QUERY_STATUS       0x8A502000u
#define IOCTL_APPLE_PMP_AGX_HANDSHAKE      0x8A502004u
#define IOCTL_APPLE_PMP_SET_GPU_BUSY       0x8A502008u
#define IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE 0x8A50200Cu
#define IOCTL_APPLE_PMP_QUERY_FAST_DIE     0x8A502010u
#define IOCTL_APPLE_PMP_QUERY_TEMPS        0x8A502014u
#define IOCTL_APPLE_PMP_PMC_CTL            0x8A502018u
#endif

#define APPLE_PMP_FLOOR_OVERRIDE_AUTO  0u
#define APPLE_PMP_FLOOR_OVERRIDE_RAISE 1u
#define APPLE_PMP_FLOOR_OVERRIDE_DROP  2u

#pragma pack(push, 1)

typedef struct _APPLE_PMP_STATUS_OUT {
    uint32_t Version;
    uint32_t ChipId;
    uint32_t BoardId;
    uint32_t DramVendorId;
    uint32_t Running;
    uint32_t Ready;
    uint32_t Crashed;
    uint32_t Retired;
    uint32_t RtkitBootStep;
    int32_t  RtkitBootStatus;
    int32_t  LastError;
    uint32_t RpcCount;
    uint32_t MallocLive;
    uint32_t MallocBytes;
    uint32_t IoregCount;
    uint32_t AgxSupported;
    uint32_t AgxEnabled;
    uint32_t AgxBit;
    uint32_t AgxId;
    uint32_t FloorSupported;
    uint32_t FloorRaised;
    uint32_t FloorFaulted;
    uint32_t FloorOverride;
    uint32_t FloorClass21;
    uint32_t FloorClass25;
    uint32_t FloorConfirmCount;
    uint32_t GpuBusy;
    uint32_t DartFaultReg;
    uint64_t DartFaultAddr;
    uint64_t PmpStatusWord;
    uint64_t DvfsState0;
    uint64_t PsReqWord;
    uint64_t PsAckWord;
    uint64_t FloorDesiredWord;
    uint64_t FastDieCe[3];
} APPLE_PMP_STATUS_OUT, *PAPPLE_PMP_STATUS_OUT;

#define APPLE_PMP_FAST_DIE_VERSION 1u

typedef struct _APPLE_PMP_FAST_DIE_OUT {
    uint32_t Version;   /* APPLE_PMP_FAST_DIE_VERSION */
    uint32_t Valid;     /* 1: the PMP runs and this SoC has an effort. 0: the rest says nothing */
    uint32_t Effort;    /* One byte per CPU cluster, first cluster lowest: 0 no limit .. 255 lowest */
    uint32_t Reserved;
    uint64_t Stamp;     /* When the PMP published it, in 24 MHz ticks of its own clock. 0: never */
} APPLE_PMP_FAST_DIE_OUT, *PAPPLE_PMP_FAST_DIE_OUT;

#define APPLE_PMP_TEMPS_VERSION   1u
#define APPLE_PMP_TEMPS_OUT_MAX   32u

typedef struct _APPLE_PMP_TEMP {
    char     Name[8];   /* The ADT's name of the sensor, 0-terminated: Tp: P-core, Te: E-core, Ta: die */
    int32_t  MilliC;
    uint32_t Valid;     /* 0: the firmware does not use this sensor, MilliC says nothing */
} APPLE_PMP_TEMP, *PAPPLE_PMP_TEMP;

typedef struct _APPLE_PMP_TEMPS_OUT {
    uint32_t       Version;         /* APPLE_PMP_TEMPS_VERSION */
    uint32_t       Count;           /* Entries in Sensor. 0: no sensors here, or not found yet */
    uint32_t       Hottest;         /* Index of the hottest valid sensor, >= Count: none is valid */
    int32_t        HottestMilliC;
    APPLE_PMP_TEMP Sensor[APPLE_PMP_TEMPS_OUT_MAX];
} APPLE_PMP_TEMPS_OUT, *PAPPLE_PMP_TEMPS_OUT;

typedef struct _APPLE_PMP_AGX_HANDSHAKE_IN {
    uint32_t Enable;
    uint32_t Flags;
} APPLE_PMP_AGX_HANDSHAKE_IN, *PAPPLE_PMP_AGX_HANDSHAKE_IN;

typedef struct _APPLE_PMP_AGX_HANDSHAKE_OUT {
    int32_t  Result;
    uint32_t AgxBit;
    uint32_t AgxId;
    uint32_t Reserved;
    uint64_t PsReqWord;
    uint64_t PsAckWord;
    uint64_t PmpStatusWord;
} APPLE_PMP_AGX_HANDSHAKE_OUT, *PAPPLE_PMP_AGX_HANDSHAKE_OUT;

typedef struct _APPLE_PMP_GPU_BUSY_IN {
    uint32_t Busy;
    uint32_t Reserved;
} APPLE_PMP_GPU_BUSY_IN, *PAPPLE_PMP_GPU_BUSY_IN;

typedef struct _APPLE_PMP_FLOOR_OVERRIDE_IN {
    uint32_t Mode;    /* APPLE_PMP_FLOOR_OVERRIDE_* */
    uint32_t Class21; /* Optional override when non-zero */
    uint32_t Class25; /* Optional override when non-zero */
    uint32_t Reserved;
} APPLE_PMP_FLOOR_OVERRIDE_IN, *PAPPLE_PMP_FLOOR_OVERRIDE_IN;

#define APPLE_PMP_PMC_OP_QUERY   0u
#define APPLE_PMP_PMC_OP_RAISE   1u
#define APPLE_PMP_PMC_OP_RESTORE 2u

typedef struct _APPLE_PMP_PMC_CTL_IN {
    uint32_t Op;        /* APPLE_PMP_PMC_OP_* */
    uint32_t Agent;     /* 0=PMP, 1=CLPC, 2=GFX, 3=AP, 4=PMP1 */
    uint32_t RailMask;  /* bit0=DCS, bit1=SOC, bit2=DISP, bit3=DISP2 */
    uint32_t FloorWord; /* 4-bit nibble per rail (bits 3:0=DCS, 7:4=SOC, 11:8=DISP, 15:12=DISP2) */
} APPLE_PMP_PMC_CTL_IN, *PAPPLE_PMP_PMC_CTL_IN;

typedef struct _APPLE_PMP_PMC_CTL_OUT {
    uint32_t Mapped;
    uint32_t Raised;
    int32_t  Result;
    uint32_t Reserved;
    uint32_t Floor[5];
    uint32_t State[5];
    uint32_t Enable[4];
} APPLE_PMP_PMC_CTL_OUT, *PAPPLE_PMP_PMC_CTL_OUT;

#pragma pack(pop)

#endif /* APPLE_PMP_IOCTL_H_ */
