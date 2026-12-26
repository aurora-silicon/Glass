/* SPDX-License-Identifier: MIT */
#include "AppleCodecTree.h"
#include "AppleAdtCore.h"

/* One record of the PMGR's "devices", in the layout of chips that have no "ps-regs". */
#define DEVICE_BYTES            48u
#define DEVICE_VIRTUAL          0x10u   /* at 0: no switch of its own */
#define DEVICE_PARENT           4u
#define DEVICE_OFFSET           16u
#define DEVICE_BASE             18u     /* which window of the PMGR; only the first is known */
#define DEVICE_ID               26u
#define PMGR_WINDOW_ENTRY       16u
#define PMGR_CHAIN              8u

typedef struct _TREE_QUERY {
    const char *Name;
    const uint8_t *Registers;
    const uint8_t *PowerGates;
    const uint8_t *ClockGates;
    const uint8_t *Devices;
    uint32_t RegisterBytes;
    uint32_t PowerGateBytes;
    uint32_t ClockGateBytes;
    uint32_t DeviceBytes;
    uint32_t HasPsRegs;
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
} TREE_QUERY;

static int Visit(const char *const *Path, const uint32_t *PathLength, uint32_t Depth, const char *Property,
                 const uint8_t *Value, uint32_t Size, uint32_t RawSize, void *Context)
{
    TREE_QUERY *Query = (TREE_QUERY *)Context;

    (void)RawSize;
    if (Depth == 0u || !AppleAdtStrEq(Path[1], PathLength[1], "arm-io")) {
        return 1;
    }
    if (Depth == 1u && AppleAdtStrEq(Property, 32u, "ranges")) {
        Query->RangeCount = AppleAdtParseArmIoRanges(Value, Size, Query->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
    }
    if (Depth != 2u || !AppleAdtStrEq(Path[2], PathLength[2], Query->Name)) {
        return 1;
    }
    if (AppleAdtStrEq(Property, 32u, "reg")) {
        Query->Registers = Value;
        Query->RegisterBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "power-gates")) {
        Query->PowerGates = Value;
        Query->PowerGateBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "clock-gates")) {
        Query->ClockGates = Value;
        Query->ClockGateBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "devices")) {
        Query->Devices = Value;
        Query->DeviceBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "ps-regs")) {
        Query->HasPsRegs = 1u;
    }
    return 1;
}

static void Ask(const uint8_t *Tree, uint32_t Bytes, const char *Name, TREE_QUERY *Query)
{
    uint8_t *Raw = (uint8_t *)Query;
    uint32_t i;

    for (i = 0; i < sizeof(*Query); i++) {
        Raw[i] = 0u;
    }
    Query->Name = Name;
    (void)AppleAdtWalkProps(Tree, Bytes, Visit, Query);
}

/* AppleAdtTranslateArmIoAddr() gives an address it cannot translate back as it is; that is no address to map. */
static uint64_t Translate(const TREE_QUERY *Query, uint64_t Address, uint64_t Bytes)
{
    uint32_t i;

    for (i = 0; i < Query->RangeCount; i++) {
        const APPLE_ADT_ARMIO_RANGE *Range = &Query->Ranges[i];

        if (Address >= Range->BusAddr && Address - Range->BusAddr <= Range->Size &&
            Bytes <= Range->Size - (Address - Range->BusAddr)) {
            return Range->ParentAddr + (Address - Range->BusAddr);
        }
    }
    return 0ull;
}

uint64_t CodecTreeWindow(const CODEC_TREE_NODE *Node, uint32_t Number, uint64_t Bytes)
{
    return Number < Node->Windows && Bytes <= Node->Bytes[Number] ? Node->Address[Number] : 0ull;
}

int CodecTreeNode(const uint8_t *Tree, uint32_t Bytes, const char *Name, CODEC_TREE_NODE *Node)
{
    TREE_QUERY Query;
    const uint8_t *Gates;
    uint32_t GateBytes, i;

    Ask(Tree, Bytes, Name, &Query);
    Node->Windows = 0u;
    Node->Gates = 0u;
    if (Query.Registers == NULL) {
        return 0;
    }
    for (i = 0; i < Query.RegisterBytes / 16u && i < CODEC_TREE_WINDOWS; i++) {
        Node->Bytes[i] = AppleAdtRd64(Query.Registers + i * 16u + 8u);
        Node->Address[i] = Translate(&Query, AppleAdtRd64(Query.Registers + i * 16u), Node->Bytes[i]);
        Node->Windows++;
    }
    Gates = Query.PowerGates != NULL ? Query.PowerGates : Query.ClockGates;
    GateBytes = Query.PowerGates != NULL ? Query.PowerGateBytes : Query.ClockGateBytes;
    for (i = 0; Gates != NULL && i < GateBytes / 4u && i < CODEC_TREE_GATES; i++) {
        Node->Gate[i] = AppleAdtRd32(Gates + i * 4u);
        Node->Gates++;
    }
    return Node->Windows != 0u;
}

static uint32_t Read16(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8);
}

uint64_t CodecTreePower(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate)
{
    TREE_QUERY Query;
    uint64_t Base, Window;
    uint32_t Hop, i;

    Ask(Tree, Bytes, "pmgr", &Query);
    if (Query.Registers == NULL || Query.RegisterBytes < PMGR_WINDOW_ENTRY || Query.Devices == NULL ||
        Query.HasPsRegs) {
        return 0ull;
    }
    Window = AppleAdtRd64(Query.Registers + 8u);
    Base = Translate(&Query, AppleAdtRd64(Query.Registers), Window);
    for (Hop = 0; Base != 0ull && Gate != 0u && Hop < PMGR_CHAIN; Hop++) {
        const uint8_t *Device = NULL;

        for (i = 0; i < Query.DeviceBytes / DEVICE_BYTES && Device == NULL; i++) {
            if (Read16(Query.Devices + i * DEVICE_BYTES + DEVICE_ID) == Gate) {
                Device = Query.Devices + i * DEVICE_BYTES;
            }
        }
        if (Device == NULL) {
            return 0ull;
        }
        if ((Device[0] & DEVICE_VIRTUAL) == 0u) {
            const uint32_t Offset = Read16(Device + DEVICE_OFFSET);

            return Device[DEVICE_BASE] == 0u && (Offset & 3u) == 0u && Offset + 4ull <= Window ? Base + Offset : 0ull;
        }
        Gate = Read16(Device + DEVICE_PARENT);
    }
    return 0ull;
}
