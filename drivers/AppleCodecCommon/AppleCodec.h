/* SPDX-License-Identifier: MIT */
/*
 * What the drivers of the small picture engines (JPEG, ProRes, scaler) share:
 * multi-bank PMGR power domains (with parent chains and split-page gates),
 * unified multi-generation DART (T8020 / T6000 / T8110 v1 & v2.2+/v2.4, failing
 * closed on Gen3), the driver's own DMA buffers, and caller-context copies.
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
#include "AppleDartCommon.h"

#define CODEC_PAGE_BYTES        0x4000u
#define CODEC_PAGE_SHIFT        14u
#define CODEC_MAX_BYTES         (256u * 1024u * 1024u)  /* of one buffer */
#define CODEC_LEAF_BYTES        0x2000000ull            /* what one leaf table maps (32 MiB) */
#define CODEC_LEAVES            (CODEC_MAX_BYTES / 0x2000000u)

#define CODEC_POWER_MAX_PAGES   (CODEC_TREE_POWER_CHAIN_MAX + 2u)

/* Device address windows: 4-level DART uses 1 TiB base; 2/3-level uses 256 MiB base. */
#define CODEC_WINDOW            0x10000000000ull
#define CODEC_WINDOW_LOW        0x10000000ull
#define CODEC_DEVICE_ADDRESS(n) (CODEC_WINDOW + 0x40ull * ((n) + 1u) * CODEC_LEAF_BYTES)

typedef struct _CODEC_POWER_PAGE {
    uint64_t Base;              /* 4 KiB page-aligned PA */
    PUCHAR Mapping;
} CODEC_POWER_PAGE;

typedef struct _CODEC_POWER_REG {
    PUCHAR Base;                /* mapped 4 KiB PMGR page */
    uint32_t Offset;            /* byte offset within page (< PAGE_SIZE) */
} CODEC_POWER_REG;

typedef struct _CODEC_BLOCK {
    CODEC_POWER_PAGE PowerPages[CODEC_POWER_MAX_PAGES];
    uint32_t PowerPageCount;
    CODEC_POWER_REG PowerReg;
    CODEC_POWER_REG SecondPowerReg;             /* Base == NULL if none */
    CODEC_POWER_REG Parents[CODEC_TREE_POWER_CHAIN_MAX];
    uint32_t ParentCount;

    PUCHAR Dart;
    uint32_t DartBytes;
    uint32_t DartVersion;
    uint64_t PhysicalLimit;
    uint64_t WindowBase;
    uint64_t SlotStride;
    struct apple_dart_hw_info DartInfo;
    struct apple_dart_io DartIo;
    FAST_MUTEX CommandLock;     /* the DART's command/stream registers, shared by the streams */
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
    CODEC_TABLE Root;           /* L0 table (4-level DART only; Entries == NULL on 2/3-level) */
    CODEC_TABLE Level1;         /* L1 table */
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

static __forceinline uint32_t CodecRead(PUCHAR Base, uint32_t Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

static __forceinline void CodecWrite(PUCHAR Base, uint32_t Offset, uint32_t Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value);
}

static __forceinline uint64_t CodecDeviceAddress(const CODEC_BLOCK *Block, uint32_t Slot)
{
    if (Block->WindowBase >= CODEC_WINDOW) {
        return Block->WindowBase + ((uint64_t)Slot + 1u) * Block->SlotStride;
    }
    return Block->WindowBase + (uint64_t)Slot * Block->SlotStride;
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

/* Tries candidate /arm-io engine and DART names in a single ADT mapping. */
NTSTATUS CodecPlaceFindFirst(const char *const *Engines, uint32_t EngineCount,
                             const char *const *Darts, uint32_t DartCount,
                             CODEC_TREE_NODE *Node, CODEC_PLACE *Place,
                             uint32_t *OutChipId);

/* Maps the block, turns it on and probes the DART. CodecBlockClose also takes a half-open block. */
NTSTATUS CodecBlockOpen(CODEC_BLOCK *Block, const CODEC_PLACE *Place, uint32_t Streams);
void CodecBlockClose(CODEC_BLOCK *Block);

NTSTATUS CodecPowerSet(CODEC_BLOCK *Block, uint32_t State);
NTSTATUS CodecPowerSetSecond(CODEC_BLOCK *Block, uint32_t State);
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

/* Applies a protected DACL granting SY/BA full access and AU/AC/LPAC (S-1-15-2-2) RW access. */
void CodecApplyLpacDeviceDacl(PDEVICE_OBJECT DevObj);

#endif
