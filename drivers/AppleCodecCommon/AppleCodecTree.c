/* SPDX-License-Identifier: MIT */
#include "AppleCodecTree.h"
#include "AppleAdtCore.h"

#define PMGR_DEVICE_BYTES       48u
#define PMGR_FLAG_VIRTUAL       0x10u
#define PMGR_PS_ENTRY_BYTES     12u
#define PMGR_REG_ENTRY_BYTES    16u
#define PMGR_MAX_DEPTH          16u
#define PMGR_DEFAULT_DIE_STRIDE 0x2000000000ull
#define PMGR_MAX_DIES           16u

typedef struct _NODE_QUERY {
    const char *Name;
    const uint8_t *Registers;
    const uint8_t *PowerGates;
    const uint8_t *ClockGates;
    const uint8_t *Compatible;
    const uint8_t *HardwareVersion;
    uint32_t RegisterBytes;
    uint32_t PowerGateBytes;
    uint32_t ClockGateBytes;
    uint32_t CompatibleBytes;
    uint32_t HardwareVersionBytes;
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
} NODE_QUERY;

typedef struct _PMGR_BANK_DATA {
    const uint8_t *Registers;
    const uint8_t *PsRegs;
    const uint8_t *PsGroups;
    const uint8_t *Devices;
    uint32_t RegisterBytes;
    uint32_t PsRegsBytes;
    uint32_t PsGroupsBytes;
    uint32_t DeviceBytes;
    uint32_t IsPmgr2Arch;
    uint32_t IsPmgr2;
    uint64_t DieStride;
} PMGR_BANK_DATA;

typedef struct _PMGR_QUERY {
    uint32_t RangeCount;
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t DieCount;
    PMGR_BANK_DATA Pmgr;
    PMGR_BANK_DATA PmgrChild;
} PMGR_QUERY;

static void ZeroMemoryBytes(void *Ptr, uint32_t Bytes)
{
    uint8_t *Raw = (uint8_t *)Ptr;
    uint32_t i;

    for (i = 0u; i < Bytes; i++) {
        Raw[i] = 0u;
    }
}

static uint16_t ReadLe16(const uint8_t *Bytes)
{
    return (uint16_t)((uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8));
}

/* AppleAdtTranslateArmIoAddr() gives an address it cannot translate back as it is; that is no address to map. */
static uint64_t TranslateRange(const APPLE_ADT_ARMIO_RANGE *Ranges, uint32_t RangeCount,
                               uint64_t Address, uint64_t Bytes)
{
    uint32_t i;

    if (Bytes == 0ull || Address > UINT64_MAX - Bytes) {
        return 0ull;
    }
    for (i = 0u; i < RangeCount; i++) {
        const APPLE_ADT_ARMIO_RANGE *Range = &Ranges[i];

        if (Range->Size == 0ull || Address < Range->BusAddr) {
            continue;
        }
        if (Address - Range->BusAddr <= Range->Size &&
            Bytes <= Range->Size - (Address - Range->BusAddr)) {
            uint64_t Offset = Address - Range->BusAddr;

            if (Range->ParentAddr > UINT64_MAX - Offset) {
                return 0ull;
            }
            return Range->ParentAddr + Offset;
        }
    }
    return 0ull;
}

static int VisitNode(const char *const *Path, const uint32_t *PathLength, uint32_t Depth, const char *Property,
                     const uint8_t *Value, uint32_t Size, uint32_t RawSize, void *Context)
{
    NODE_QUERY *Query = (NODE_QUERY *)Context;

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
    } else if (AppleAdtStrEq(Property, 32u, "compatible")) {
        Query->Compatible = Value;
        Query->CompatibleBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "hardware-version")) {
        Query->HardwareVersion = Value;
        Query->HardwareVersionBytes = Size;
    }
    return 1;
}

static void CopyFirstCompat(const uint8_t *Compat, uint32_t CompatBytes, char *Out, uint32_t OutMax)
{
    uint32_t i = 0u;

    if (Out == NULL || OutMax == 0u) {
        return;
    }
    Out[0] = '\0';
    if (Compat == NULL || CompatBytes == 0u) {
        return;
    }
    while (i < CompatBytes && i + 1u < OutMax && Compat[i] != 0u) {
        Out[i] = (char)Compat[i];
        i++;
    }
    Out[i] = '\0';
}

uint64_t CodecTreeWindow(const CODEC_TREE_NODE *Node, uint32_t Number, uint64_t Bytes)
{
    return Node != NULL && Number < Node->Windows && Bytes <= Node->Bytes[Number] ? Node->Address[Number] : 0ull;
}

int CodecTreeNode(const uint8_t *Tree, uint32_t Bytes, const char *Name, CODEC_TREE_NODE *Node)
{
    NODE_QUERY Query;
    const uint8_t *Gates;
    uint32_t GateBytes, i;

    if (Tree == NULL || Bytes == 0u || Name == NULL || Node == NULL) {
        return 0;
    }
    ZeroMemoryBytes(&Query, (uint32_t)sizeof(Query));
    ZeroMemoryBytes(Node, (uint32_t)sizeof(*Node));
    Query.Name = Name;
    (void)AppleAdtWalkProps(Tree, Bytes, VisitNode, &Query);
    if (Query.Registers == NULL) {
        return 0;
    }
    for (i = 0u; i < Query.RegisterBytes / PMGR_REG_ENTRY_BYTES && i < CODEC_TREE_WINDOWS; i++) {
        Node->Bytes[i] = AppleAdtRd64(Query.Registers + i * PMGR_REG_ENTRY_BYTES + 8u);
        Node->Address[i] = TranslateRange(Query.Ranges, Query.RangeCount,
                                          AppleAdtRd64(Query.Registers + i * PMGR_REG_ENTRY_BYTES),
                                          Node->Bytes[i]);
        Node->Windows++;
    }
    if (Query.PowerGates != NULL && Query.PowerGateBytes >= 4u) {
        Gates = Query.PowerGates;
        GateBytes = Query.PowerGateBytes;
    } else {
        Gates = Query.ClockGates;
        GateBytes = Query.ClockGateBytes;
    }
    for (i = 0u; Gates != NULL && i < GateBytes / 4u && i < CODEC_TREE_GATES; i++) {
        Node->Gate[i] = AppleAdtRd32(Gates + i * 4u);
        Node->Gates++;
    }
    if (Query.HardwareVersion != NULL && Query.HardwareVersionBytes >= 4u) {
        Node->HardwareVersion = AppleAdtRd32(Query.HardwareVersion);
    }
    if (Query.Compatible != NULL && Query.CompatibleBytes > 0u) {
        CopyFirstCompat(Query.Compatible, Query.CompatibleBytes, Node->Compatible, CODEC_TREE_COMPAT_MAX);
        Node->DartGen = (uint32_t)apple_dart_classify_compat_list(Query.Compatible, Query.CompatibleBytes);
    }
    return Node->Windows != 0u;
}

int CodecTreeFirstNode(const uint8_t *Tree, uint32_t Bytes, const char *const *Names, uint32_t NameCount,
                       CODEC_TREE_NODE *Node, uint32_t *MatchedIndex)
{
    uint32_t i;

    if (Names == NULL || NameCount == 0u || Node == NULL) {
        return 0;
    }
    for (i = 0u; i < NameCount; i++) {
        if (Names[i] != NULL && CodecTreeNode(Tree, Bytes, Names[i], Node)) {
            if (MatchedIndex != NULL) {
                *MatchedIndex = i;
            }
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------------- PMGR walker */

static void CollectPmgrProp(PMGR_BANK_DATA *Bank, const char *Property, const uint8_t *Value, uint32_t Size)
{
    if (AppleAdtStrEq(Property, 32u, "reg")) {
        Bank->Registers = Value;
        Bank->RegisterBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "ps-regs")) {
        Bank->PsRegs = Value;
        Bank->PsRegsBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "ps-groups")) {
        Bank->PsGroups = Value;
        Bank->PsGroupsBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "devices")) {
        Bank->Devices = Value;
        Bank->DeviceBytes = Size;
    } else if (AppleAdtStrEq(Property, 32u, "die-stride") && Size >= 8u) {
        Bank->DieStride = AppleAdtRd64(Value);
    } else if (AppleAdtStrEq(Property, 32u, "compatible")) {
        if (AppleAdtCompatListContains(Value, Size, "pmgr2,arch")) {
            Bank->IsPmgr2Arch = 1u;
        }
        if (AppleAdtCompatListHasPrefix(Value, Size, "pmgr2,")) {
            Bank->IsPmgr2 = 1u;
        }
    }
}

static int VisitPmgr(const char *const *Path, const uint32_t *PathLength, uint32_t Depth, const char *Property,
                     const uint8_t *Value, uint32_t Size, uint32_t RawSize, void *Context)
{
    PMGR_QUERY *Query = (PMGR_QUERY *)Context;

    (void)RawSize;
    if (Depth == 0u || !AppleAdtStrEq(Path[1], PathLength[1], "arm-io")) {
        return 1;
    }
    if (Depth == 1u) {
        if (AppleAdtStrEq(Property, 32u, "ranges")) {
            Query->RangeCount = AppleAdtParseArmIoRanges(Value, Size, Query->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
        } else if (AppleAdtStrEq(Property, 32u, "die-count") && Size >= 4u) {
            Query->DieCount = AppleAdtRd32(Value);
        }
        return 1;
    }
    if (Depth != 2u) {
        return 1;
    }
    if (AppleAdtStrEq(Path[2], PathLength[2], "pmgr")) {
        CollectPmgrProp(&Query->Pmgr, Property, Value, Size);
    } else if (AppleAdtStrEq(Path[2], PathLength[2], "pmgr-child")) {
        CollectPmgrProp(&Query->PmgrChild, Property, Value, Size);
    }
    return 1;
}

typedef struct _PMGR_RESOLVED {
    const APPLE_ADT_ARMIO_RANGE *Ranges;
    uint32_t RangeCount;
    const PMGR_BANK_DATA *Bank;
    uint32_t RegCount;
    uint32_t DevCount;
    uint32_t PsCount;
    const uint8_t *PsTable;
    uint32_t UsePsGroups;
    uint32_t UseU8Id;
    uint32_t DieCount;
    uint64_t DieStride;
} PMGR_RESOLVED;

static int PmgrPrepare(const PMGR_QUERY *Query, PMGR_RESOLVED *Out)
{
    const PMGR_BANK_DATA *Bank = &Query->Pmgr;

    ZeroMemoryBytes(Out, (uint32_t)sizeof(*Out));
    /*
     * Fail closed on PMGR2 (M6 / T8152): peripheral power-gates / clock-gates
     * carry PMGR2 PSD service IDs (0..169), NOT /arm-io/pmgr-child/devices[]
     * IDs. Indexing pmgr-child/devices[] with a PSD ID resolves unrelated
     * domains (e.g. DRAM channels). Return 0 until true PMGR2 PSD resolution
     * and the PSD power protocol are wired.
     */
    if (Query->Pmgr.IsPmgr2Arch || Query->Pmgr.IsPmgr2 ||
        Query->PmgrChild.IsPmgr2Arch || Query->PmgrChild.IsPmgr2) {
        return 0;
    }
    if (Bank->Registers == NULL || Bank->RegisterBytes < PMGR_REG_ENTRY_BYTES ||
        Bank->Devices == NULL || Bank->DeviceBytes < PMGR_DEVICE_BYTES) {
        return 0;
    }
    if (Bank->PsRegs != NULL && Bank->PsRegsBytes >= PMGR_PS_ENTRY_BYTES) {
        Out->PsTable = Bank->PsRegs;
        Out->PsCount = Bank->PsRegsBytes / PMGR_PS_ENTRY_BYTES;
        Out->UsePsGroups = 0u;
    } else if (Bank->PsGroups != NULL && Bank->PsGroupsBytes >= PMGR_PS_ENTRY_BYTES) {
        Out->PsTable = Bank->PsGroups;
        Out->PsCount = Bank->PsGroupsBytes / PMGR_PS_ENTRY_BYTES;
        Out->UsePsGroups = 1u;
    } else {
        return 0;
    }

    Out->Ranges = Query->Ranges;
    Out->RangeCount = Query->RangeCount;
    Out->Bank = Bank;
    Out->RegCount = Bank->RegisterBytes / PMGR_REG_ENTRY_BYTES;
    Out->DevCount = Bank->DeviceBytes / PMGR_DEVICE_BYTES;
    if (Out->DevCount >= 2u) {
        Out->UseU8Id = (Bank->Devices[3u] != Bank->Devices[PMGR_DEVICE_BYTES + 3u]) ? 1u : 0u;
    } else if (Out->DevCount == 1u) {
        Out->UseU8Id = (ReadLe16(Bank->Devices + 26u) == 0u && Bank->Devices[3u] != 0u) ? 1u : 0u;
    }
    Out->DieCount = (Query->DieCount >= 1u && Query->DieCount <= PMGR_MAX_DIES) ? Query->DieCount : 1u;
    Out->DieStride = Query->Pmgr.DieStride != 0ull ? Query->Pmgr.DieStride
                     : (Bank->DieStride != 0ull ? Bank->DieStride : PMGR_DEFAULT_DIE_STRIDE);
    return 1;
}

static uint16_t PmgrDevId(const PMGR_RESOLVED *Pmgr, const uint8_t *Dev)
{
    return Pmgr->UseU8Id ? (uint16_t)Dev[3u] : ReadLe16(Dev + 26u);
}

static void PmgrDevParents(const PMGR_RESOLVED *Pmgr, const uint8_t *Dev, uint16_t Parents[2])
{
    if (Pmgr->UseU8Id) {
        Parents[0] = (uint16_t)Dev[4u];
        Parents[1] = (uint16_t)Dev[5u];
    } else {
        Parents[0] = ReadLe16(Dev + 4u);
        Parents[1] = ReadLe16(Dev + 6u);
    }
}

static int PmgrDevIsVirtual(const PMGR_RESOLVED *Pmgr, const uint8_t *Dev)
{
    (void)Pmgr;
    return (Dev[0u] & PMGR_FLAG_VIRTUAL) != 0u ? 1 : 0;
}

static const uint8_t *PmgrFindDevice(const PMGR_RESOLVED *Pmgr, uint16_t Id)
{
    uint32_t i;

    if (Id == 0u) {
        return NULL;
    }
    for (i = 0u; i < Pmgr->DevCount; i++) {
        const uint8_t *Dev = Pmgr->Bank->Devices + i * PMGR_DEVICE_BYTES;

        if (PmgrDevId(Pmgr, Dev) == Id) {
            return Dev;
        }
    }
    return NULL;
}

static uint64_t PmgrResolveDevAddr(const PMGR_RESOLVED *Pmgr, uint32_t Die, const uint8_t *Dev)
{
    uint32_t PsIdx, RegIdx, RegOff;
    uint64_t TotalOff, Bus, Window, Base, DieOff;

    if (Die >= Pmgr->DieCount || PmgrDevIsVirtual(Pmgr, Dev)) {
        return 0ull;
    }
    if (Pmgr->UsePsGroups) {
        const uint32_t Gw = AppleAdtRd32(Dev + 16u);
        const uint32_t DevOff = Gw & 0x00ffffffu;

        PsIdx = Gw >> 24;
        if (PsIdx >= Pmgr->PsCount) {
            return 0ull;
        }
        RegIdx = AppleAdtRd32(Pmgr->PsTable + PsIdx * PMGR_PS_ENTRY_BYTES);
        RegOff = AppleAdtRd32(Pmgr->PsTable + PsIdx * PMGR_PS_ENTRY_BYTES + 4u);
        TotalOff = (uint64_t)RegOff + (uint64_t)DevOff;
    } else {
        const uint32_t AddrOff = (uint32_t)Dev[10u];

        PsIdx = (uint32_t)Dev[11u];
        if (PsIdx >= Pmgr->PsCount) {
            return 0ull;
        }
        RegIdx = AppleAdtRd32(Pmgr->PsTable + PsIdx * PMGR_PS_ENTRY_BYTES);
        RegOff = AppleAdtRd32(Pmgr->PsTable + PsIdx * PMGR_PS_ENTRY_BYTES + 4u);
        TotalOff = (uint64_t)RegOff + ((uint64_t)AddrOff << 3);
    }

    if (RegIdx >= Pmgr->RegCount || (TotalOff & 3ull) != 0ull) {
        return 0ull;
    }
    Bus = AppleAdtRd64(Pmgr->Bank->Registers + RegIdx * PMGR_REG_ENTRY_BYTES);
    Window = AppleAdtRd64(Pmgr->Bank->Registers + RegIdx * PMGR_REG_ENTRY_BYTES + 8u);
    if (Window < 4ull || TotalOff > Window - 4ull) {
        return 0ull;
    }
    Base = TranslateRange(Pmgr->Ranges, Pmgr->RangeCount, Bus, Window);
    if (Base == 0ull || Base > UINT64_MAX - TotalOff) {
        return 0ull;
    }
    DieOff = (uint64_t)Die * Pmgr->DieStride;
    if (Die != 0u && (DieOff / Die != Pmgr->DieStride || Base + TotalOff > UINT64_MAX - DieOff)) {
        return 0ull;
    }
    return Base + TotalOff + DieOff;
}

static int IdVisited(const uint16_t *Visited, uint32_t Count, uint16_t Id)
{
    uint32_t i;

    for (i = 0u; i < Count; i++) {
        if (Visited[i] == Id) {
            return 1;
        }
    }
    return 0;
}

/* Follows virtual wrappers through parent[0] to the gate's own real hardware device. */
static const uint8_t *PmgrResolveTargetDevice(const PMGR_RESOLVED *Pmgr, uint16_t StartId)
{
    uint16_t Visited[PMGR_MAX_DEPTH];
    uint32_t Hop;
    uint16_t Cur = StartId;

    for (Hop = 0u; Cur != 0u && Hop < PMGR_MAX_DEPTH; Hop++) {
        const uint8_t *Dev;
        uint16_t Parents[2];

        if (IdVisited(Visited, Hop, Cur)) {
            return NULL;
        }
        Visited[Hop] = Cur;
        Dev = PmgrFindDevice(Pmgr, Cur);
        if (Dev == NULL) {
            return NULL;
        }
        if (!PmgrDevIsVirtual(Pmgr, Dev)) {
            return Dev;
        }
        PmgrDevParents(Pmgr, Dev, Parents);
        Cur = Parents[0];
    }
    return NULL;
}

static int AppendUniqueAddr(uint64_t *Out, uint32_t *Count, uint32_t Max, uint64_t Addr)
{
    uint32_t i;

    if (Addr == 0ull) {
        return 0;
    }
    for (i = 0u; i < *Count; i++) {
        if (Out[i] == Addr) {
            return 1;
        }
    }
    if (*Count >= Max) {
        return 0;
    }
    Out[(*Count)++] = Addr;
    return 1;
}

static int CollectAncestors(const PMGR_RESOLVED *Pmgr, uint32_t Die, uint16_t Id,
                            uint16_t *Stack, uint32_t Depth, uint64_t *Out,
                            uint32_t *Count, uint32_t Max)
{
    const uint8_t *Dev;
    uint16_t Parents[2];
    uint32_t i;

    if (Id == 0u) {
        return 1;
    }
    if (Depth >= PMGR_MAX_DEPTH || IdVisited(Stack, Depth, Id)) {
        return 0;
    }
    Dev = PmgrFindDevice(Pmgr, Id);
    if (Dev == NULL) {
        /* Unlisted higher ancestors exist in real Apple ADTs; ignore above the target. */
        return 1;
    }
    Stack[Depth] = Id;
    PmgrDevParents(Pmgr, Dev, Parents);
    for (i = 0u; i < 2u; i++) {
        if (Parents[i] != 0u) {
            if (!CollectAncestors(Pmgr, Die, Parents[i], Stack, Depth + 1u, Out, Count, Max)) {
                return 0;
            }
        }
    }
    if (!PmgrDevIsVirtual(Pmgr, Dev)) {
        uint64_t Addr = PmgrResolveDevAddr(Pmgr, Die, Dev);

        if (Addr == 0ull || !AppendUniqueAddr(Out, Count, Max, Addr)) {
            return 0;
        }
    }
    return 1;
}

uint32_t CodecTreePowerChain(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate,
                             uint64_t *OutAddresses, uint32_t MaxAddresses)
{
    PMGR_QUERY Query;
    PMGR_RESOLVED Pmgr;
    const uint8_t *Target;
    uint64_t TargetAddr;
    uint16_t Parents[2];
    uint16_t Stack[PMGR_MAX_DEPTH];
    uint32_t Die, Id, Count = 0u, i;

    if (Tree == NULL || Bytes == 0u || OutAddresses == NULL || MaxAddresses == 0u) {
        return 0u;
    }
    Die = (Gate >> 28) & 0xfu;
    Id = Gate & 0xffffu;
    if (Id == 0u) {
        return 0u;
    }
    ZeroMemoryBytes(&Query, (uint32_t)sizeof(Query));
    (void)AppleAdtWalkProps(Tree, Bytes, VisitPmgr, &Query);
    if (!PmgrPrepare(&Query, &Pmgr) || Die >= Pmgr.DieCount) {
        return 0u;
    }
    Target = PmgrResolveTargetDevice(&Pmgr, (uint16_t)Id);
    if (Target == NULL) {
        return 0u;
    }
    TargetAddr = PmgrResolveDevAddr(&Pmgr, Die, Target);
    if (TargetAddr == 0ull) {
        return 0u;
    }

    if (MaxAddresses > 1u) {
        Stack[0] = PmgrDevId(&Pmgr, Target);
        PmgrDevParents(&Pmgr, Target, Parents);
        for (i = 0u; i < 2u; i++) {
            if (Parents[i] != 0u) {
                if (!CollectAncestors(&Pmgr, Die, Parents[i], Stack, 1u, OutAddresses,
                                      &Count, MaxAddresses - 1u)) {
                    return 0u;
                }
            }
        }
        /* Ensure TargetAddr is not duplicated before being appended last. */
        for (i = 0u; i < Count; i++) {
            if (OutAddresses[i] == TargetAddr) {
                uint32_t j;

                for (j = i; j + 1u < Count; j++) {
                    OutAddresses[j] = OutAddresses[j + 1u];
                }
                Count--;
                break;
            }
        }
    }
    OutAddresses[Count++] = TargetAddr;
    return Count;
}

uint64_t CodecTreePower(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate)
{
    uint64_t Addr = 0ull;

    return CodecTreePowerChain(Tree, Bytes, Gate, &Addr, 1u) == 1u ? Addr : 0ull;
}

int CodecTreeResolvePlace(const uint8_t *Tree, uint32_t Bytes, const char *Engine, const char *Dart,
                          CODEC_TREE_NODE *Node, CODEC_PLACE *Place)
{
    CODEC_TREE_NODE DartNode;
    uint64_t Chain[CODEC_TREE_POWER_CHAIN_MAX];
    uint32_t Count, i;

    if (Tree == NULL || Bytes == 0u || Engine == NULL || Dart == NULL || Node == NULL || Place == NULL) {
        return 0;
    }
    ZeroMemoryBytes(Place, (uint32_t)sizeof(*Place));
    if (!CodecTreeNode(Tree, Bytes, Engine, Node) || !CodecTreeNode(Tree, Bytes, Dart, &DartNode) ||
        Node->Gates == 0u) {
        return 0;
    }
    if (DartNode.Address[0] == 0ull ||
        DartNode.Bytes[0] < CODEC_TREE_DART_MIN_BYTES ||
        DartNode.Bytes[0] > CODEC_TREE_DART_MAX_BYTES) {
        return 0;
    }
    if (DartNode.DartGen == (uint32_t)APPLE_DART_GEN_UNKNOWN ||
        DartNode.DartGen == (uint32_t)APPLE_DART_GEN_CONFLICT) {
        return 0;
    }

    Count = CodecTreePowerChain(Tree, Bytes, Node->Gate[0], Chain, CODEC_TREE_POWER_CHAIN_MAX);
    if (Count == 0u) {
        return 0;
    }
    Place->Power = Chain[Count - 1u];
    for (i = 0u; i + 1u < Count; i++) {
        if (!AppendUniqueAddr(Place->Parents, &Place->ParentCount, CODEC_TREE_POWER_CHAIN_MAX, Chain[i])) {
            return 0;
        }
    }

    if (Node->Gates > 1u) {
        uint64_t Chain2[CODEC_TREE_POWER_CHAIN_MAX];
        uint32_t Count2 = CodecTreePowerChain(Tree, Bytes, Node->Gate[1], Chain2, CODEC_TREE_POWER_CHAIN_MAX);

        if (Count2 > 0u) {
            Place->SecondPower = Chain2[Count2 - 1u];
            for (i = 0u; i + 1u < Count2; i++) {
                if (Chain2[i] != Place->Power && Chain2[i] != Place->SecondPower) {
                    if (!AppendUniqueAddr(Place->Parents, &Place->ParentCount,
                                          CODEC_TREE_POWER_CHAIN_MAX, Chain2[i])) {
                        return 0;
                    }
                }
            }
        }
    }

    Place->DartGen = DartNode.DartGen;
    Place->Dart = DartNode.Address[0];
    Place->DartBytes = (uint32_t)DartNode.Bytes[0];
    return 1;
}
