/* SPDX-License-Identifier: MIT */
/*
 * What the drivers of the small picture engines (JPEG, ProRes, scaler) share: one
 * power domain and one DART per block, the driver's own buffers that the
 * engines work on, and copying from and to programs.
 *
 * An engine only ever sees pages that belong to its driver. Nothing says that
 * these engines look into the CPU's caches, so the buffers are cleaned out of
 * them around every job.
 */
#ifndef APPLE_CODEC_H
#define APPLE_CODEC_H

#include <ntifs.h>
#include <stdint.h>

#include "AppleCodecPlane.h"
#include "AppleCodecTree.h"

#define CODEC_PAGE_BYTES        0x4000u
#define CODEC_PAGE_SHIFT        14u
#define CODEC_MAX_BYTES         (256u * 1024u * 1024u)  /* of one buffer */
#define CODEC_LEAF_BYTES        0x2000000ull            /* what one leaf table maps */
#define CODEC_LEAVES            (CODEC_MAX_BYTES / 0x2000000u)

/* Device addresses: buffer n of every stream, each with more room than it can need. */
#define CODEC_WINDOW            0x10000000000ull
#define CODEC_DEVICE_ADDRESS(n) (CODEC_WINDOW + 0x40ull * ((n) + 1u) * CODEC_LEAF_BYTES)

/* Where one block is. */
typedef struct _CODEC_PLACE {
    uint64_t Power;             /* PMGR page */
    uint32_t PowerOffset;       /* the switch of the engine's first gate */
    uint32_t SecondOffset;      /* that of its second gate on the same page, 0: none */
    uint32_t DartBytes;
    uint64_t Dart;
} CODEC_PLACE;

typedef struct _CODEC_BLOCK {
    PUCHAR Power;
    PUCHAR Dart;
    uint32_t PowerOffset;
    uint32_t DartBytes;
    uint32_t DartVersion;
    uint64_t PhysicalLimit;
    FAST_MUTEX CommandLock;     /* the DART's command register, shared by the streams */
} CODEC_BLOCK;

typedef struct _CODEC_TABLE {
    volatile uint64_t *Entries;
    uint64_t Physical;
} CODEC_TABLE;

/* The translation tables of one DART stream. */
typedef struct _CODEC_STREAM {
    CODEC_BLOCK *Block;
    uint32_t Number;
    uint32_t Also;              /* other streams that see the same, one bit each */
    CODEC_TABLE Root;
    CODEC_TABLE Level1;
} CODEC_STREAM;

typedef struct _CODEC_MEMORY {
    CODEC_STREAM *Stream;
    PMDL Mdl;
    PUCHAR Address;
    uint32_t Bytes;
    uint64_t Device;
    uint64_t Owner;             /* the handle whose picture it holds */
    CODEC_TABLE Leaf[CODEC_LEAVES];
} CODEC_MEMORY;

/* Measures and waits while an engine works. */
typedef struct _CODEC_CLOCK {
    PEX_TIMER Timer;
    LONGLONG Frequency;
    LONGLONG Start;
} CODEC_CLOCK;

typedef struct _CODEC_SLEEP {
    PCALLBACK_OBJECT Callback;
    PVOID Registration;
} CODEC_SLEEP;

static __forceinline uint32_t CodecRead(PUCHAR Base, uint32_t Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

static __forceinline void CodecWrite(PUCHAR Base, uint32_t Offset, uint32_t Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value);
}

void CodecSleep(uint32_t Microseconds);

NTSTATUS CodecClockCreate(CODEC_CLOCK *Clock);
void CodecClockDelete(CODEC_CLOCK *Clock);
void CodecClockStart(CODEC_CLOCK *Clock);
uint32_t CodecClockRead(const CODEC_CLOCK *Clock);      /* microseconds since the start */
void CodecClockPause(const CODEC_CLOCK *Clock);         /* before the next look at an engine */

uint32_t CodecChipId(void);                             /* 0: not an Apple Silicon Mac */
PUCHAR CodecMap(uint64_t Address, SIZE_T Bytes);        /* NULL also for address 0 */

/* Reads /arm-io/<Engine> and /arm-io/<Dart> of this Mac's device tree. */
NTSTATUS CodecPlaceFind(const char *Engine, const char *Dart, CODEC_TREE_NODE *Node, CODEC_PLACE *Place);

/* Maps the block, turns it on and checks the DART. CodecBlockClose also takes a half-open block. */
NTSTATUS CodecBlockOpen(CODEC_BLOCK *Block, const CODEC_PLACE *Place, uint32_t Streams);
void CodecBlockClose(CODEC_BLOCK *Block);

NTSTATUS CodecPowerSet(CODEC_BLOCK *Block, uint32_t State);
NTSTATUS CodecPowerSetAt(CODEC_BLOCK *Block, uint32_t Offset, uint32_t State); /* another domain on the page */
NTSTATUS CodecPowerReset(CODEC_BLOCK *Block);           /* the engines lose everything, power stays on */

/* After power on: every stream in Mask off, then StreamLoad for each, then on again. */
NTSTATUS CodecDartStart(CODEC_BLOCK *Block, uint32_t Mask);
uint32_t CodecStreamMask(const CODEC_STREAM *Stream);
void CodecStreamLoad(const CODEC_STREAM *Stream);
void CodecDartEnable(CODEC_BLOCK *Block, uint32_t Mask);
void CodecDartStop(CODEC_BLOCK *Block, uint32_t Mask);
void CodecStreamCut(const CODEC_STREAM *Stream);        /* an engine that cannot be stopped */
uint32_t CodecStreamFault(const CODEC_STREAM *Stream);  /* reads and clears it; 0: none */

NTSTATUS CodecStreamCreate(CODEC_STREAM *Stream, CODEC_BLOCK *Block, uint32_t Number);
void CodecStreamDestroy(CODEC_STREAM *Stream);

/* Makes the buffer at least Bytes long; the content is lost if it grows. Power is on, the engine idle. */
NTSTATUS CodecMemoryGrow(CODEC_MEMORY *Memory, uint32_t Bytes);
/* Grow, without another program's picture in it. */
NTSTATUS CodecMemoryPrepare(CODEC_MEMORY *Memory, uint32_t Bytes, uint64_t Owner);
void CodecMemoryFree(CODEC_MEMORY *Memory, BOOLEAN Powered);
void CodecMemoryDestroy(CODEC_MEMORY *Memory);          /* also its tables; power is off */

/*
 * After the CPU wrote something an engine will read: puts it into memory.
 * After an engine wrote something the CPU will read: forgets what the caches
 * had there. A new or cleared buffer has nothing in them that could still be
 * written over an engine's work.
 */
void CodecMemorySync(const CODEC_MEMORY *Memory, uint32_t Offset, uint32_t Bytes);

/* Program memory is touched here only, in the program's own thread. Strides may be 0 for one row. */
NTSTATUS CodecFromProgram(PUCHAR Target, uint32_t TargetStride, uint64_t Source, uint32_t SourceStride,
                          uint32_t Bytes, uint32_t Rows);
NTSTATUS CodecToProgram(uint64_t Target, uint32_t TargetStride, const UCHAR *Source, uint32_t SourceStride,
                        uint32_t Bytes, uint32_t Rows);

/* A device that programs, also those in a sandbox, may open. */
NTSTATUS CodecDeviceCreate(PDRIVER_OBJECT Driver, PCWSTR Name, PCWSTR Link, ULONG Type, const GUID *Class,
                           PDEVICE_OBJECT *Device);
void CodecDeviceDelete(PCWSTR Link, PDEVICE_OBJECT Device);

/* Changed(TRUE) before the Mac sleeps or goes off, Changed(FALSE) when it is back. */
typedef void CODEC_SLEEP_CHANGED(BOOLEAN Sleeping);
NTSTATUS CodecSleepRegister(CODEC_SLEEP *Sleep, CODEC_SLEEP_CHANGED *Changed);
void CodecSleepUnregister(CODEC_SLEEP *Sleep);

#endif
