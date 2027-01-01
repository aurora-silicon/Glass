/* SPDX-License-Identifier: MIT */
/*
 * Host E2E tests for AppleCodecTree.c + common/dart/AppleDartCommon.c covering
 * M1-M6 ADT layouts:
 *   - PMGR1 ps-regs with u8 IDs (T8103 M1) & multi-bank u16 IDs (T6000..T8132)
 *   - PMGR1 ps-groups with multi-bank 24-bit offsets (T6040..T6050 / T8142)
 *   - PMGR2 (T8152 M6) fail-closed protection (PSD IDs must not index pmgr-child/devices)
 *   - Empty 0-byte power-gates fallback to clock-gates & ancestor chain overflow fail-closed
 *   - Multi-die gate IDs (T6002/T6022/T6032 Ultra)
 *   - Split 4 KiB page / cross-bank second power gates (AppleScaler MSR + ASE)
 *   - Parent chain ordering & cycle/missing-parent safety
 *   - DART compatible classification & probe/fail-closed across t8020/t6000/t8110(36/40/42-bit VA)/gen3
 *   - Corrupt/truncated ADT fuzzing under ASan + UBSan
 */
#include "AppleCodecTree.h"
#include "AppleDartCommon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_Tree[16384];
static uint32_t g_Bytes;
static unsigned g_Bad;

static void Expect(const char *What, uint64_t Got, uint64_t Want)
{
    if (Got != Want) {
        g_Bad++;
        printf("BAD %s: 0x%llx, want 0x%llx\n", What, (unsigned long long)Got, (unsigned long long)Want);
    }
}

static void ExpectStr(const char *What, const char *Got, const char *Want)
{
    if (strcmp(Got, Want) != 0) {
        g_Bad++;
        printf("BAD %s: '%s', want '%s'\n", What, Got, Want);
    }
}

static void Put(const void *Data, uint32_t Bytes)
{
    memcpy(g_Tree + g_Bytes, Data, Bytes);
    g_Bytes += Bytes;
}

static void Node(uint32_t Properties, uint32_t Children)
{
    Put(&Properties, 4u);
    Put(&Children, 4u);
}

static void Property(const char *Name, const void *Data, uint32_t Bytes)
{
    char Field[32] = { 0 };

    strncpy(Field, Name, sizeof(Field) - 1u);
    Put(Field, (uint32_t)sizeof(Field));
    Put(&Bytes, 4u);
    Put(Data, Bytes);
    g_Bytes = (g_Bytes + 3u) & ~3u;
}

static void PutLe16(uint8_t *Dst, uint16_t Val)
{
    Dst[0] = (uint8_t)(Val & 0xffu);
    Dst[1] = (uint8_t)(Val >> 8);
}

static void PutLe32(uint8_t *Dst, uint32_t Val)
{
    Dst[0] = (uint8_t)(Val & 0xffu);
    Dst[1] = (uint8_t)((Val >> 8) & 0xffu);
    Dst[2] = (uint8_t)((Val >> 16) & 0xffu);
    Dst[3] = (uint8_t)(Val >> 24);
}

/* Build a 48-byte PMGR device entry for ps-groups (u16id). */
static void DevPsGroups(uint8_t *Rec, uint16_t Id, uint16_t Parent0, uint16_t Parent1,
                        uint8_t Group, uint32_t Offset24, uint8_t Flags)
{
    memset(Rec, 0, 48u);
    Rec[0] = Flags;
    PutLe16(Rec + 4u, Parent0);
    PutLe16(Rec + 6u, Parent1);
    PutLe32(Rec + 16u, ((uint32_t)Group << 24) | (Offset24 & 0xffffffu));
    PutLe16(Rec + 26u, Id);
}

/* Build a 48-byte PMGR device entry for ps-regs (u16id or u8id). */
static void DevPsRegs(uint8_t *Rec, int UseU8, uint16_t Id, uint16_t Parent0, uint16_t Parent1,
                      uint8_t PsRegIdx, uint8_t AddrOff, uint8_t Flags)
{
    memset(Rec, 0, 48u);
    Rec[0] = Flags;
    if (UseU8) {
        Rec[3] = (uint8_t)Id;
        Rec[4] = (uint8_t)Parent0;
        Rec[5] = (uint8_t)Parent1;
    } else {
        PutLe16(Rec + 4u, Parent0);
        PutLe16(Rec + 6u, Parent1);
        PutLe16(Rec + 26u, Id);
    }
    Rec[10] = AddrOff;
    Rec[11] = PsRegIdx;
}

/* --------------------------------------------------- Test 1: T8142/T6050 ps-groups + multi-bank + split-page */

static void TestPsGroupsMultiBankAndSplitPage(void)
{
    const uint64_t Ranges[] = {
        0x80000000ull, 0x280000000ull, 0x80000000ull,
        0x100000000ull, 0x300000000ull, 0x200000000ull,
    };
    /* Two PMGR banks: bank 0 at 0x280700000 (0x40000), bank 1 at 0x288280000 (0x40000) */
    const uint64_t PmgrReg[] = {
        0x80700000ull, 0x40000ull,
        0x88280000ull, 0x40000ull,
    };
    /* ps-groups: group 0 -> bank 0 + 0x0, group 1 -> bank 1 + 0x10000 */
    const uint32_t PsGroups[] = {
        0u, 0x00000u, 0u,
        1u, 0x10000u, 0u,
    };
    const uint64_t AprReg[] = {
        0x191000000ull, 0x4000ull,
        0x190000000ull, 0x1000000ull,
        0x1910c0000ull, 0x4000ull,
        0x191070000ull, 0x4000ull,
    };
    const uint64_t DartReg[] = { 0x191020000ull, 0xc000ull };
    /* Scaler gates: Gate[0] = 0x14e on bank 0 (+0x12300, >64KiB offset!), Gate[1] = 0x50 on bank 1 (+0x10320)! */
    const uint32_t ScalerGates[] = { 0x14eu, 0x50u };
    const uint32_t ScalerHwVer = 23u;
    const uint32_t AprGates[] = { 0x14cu };
    const char AprCompat[] = "apr,l0";
    const char DartCompat[] = "dart,t8110";
    const char ScalerCompat[] = "scaler,t8101\0scaler,s5l8960x";
    uint8_t Devices[9][48];
    CODEC_TREE_NODE Found;
    CODEC_PLACE Place;
    uint64_t Chain[CODEC_TREE_POWER_CHAIN_MAX];
    uint32_t ChainCount;

    g_Bytes = 0u;
    /* 0x39 = fabric parent on bank 0 + 0x100 */
    DevPsGroups(Devices[0], 0x39u, 0u, 0u, 0u, 0x100u, 0u);
    /* 0x40 = SCODEC on bank 0 + 0x2a0, child of 0x39 */
    DevPsGroups(Devices[1], 0x40u, 0x39u, 0u, 0u, 0x2a0u, 0u);
    /* 0x14c = virtual APR wrapper -> parent 0x40 */
    DevPsGroups(Devices[2], 0x14cu, 0x40u, 0u, 0u, 0u, 0x10u);
    /* 0x14e = MSR on bank 0 + 0x12300 (>64 KiB, tests full 24-bit offset!), parent 0x39 */
    DevPsGroups(Devices[3], 0x14eu, 0x39u, 0u, 0u, 0x12300u, 0u);
    /* 0x50 = MSR_ASE_CORE on bank 1 (+0x10000 + 0x320 = 0x288290320, DIFFERENT bank & 4 KiB page!) */
    DevPsGroups(Devices[4], 0x50u, 0x14eu, 0u, 1u, 0x320u, 0u);
    /* Error cases */
    DevPsGroups(Devices[5], 0x61u, 0x61u, 0u, 0u, 0u, 0x10u);     /* self-cycle */
    DevPsGroups(Devices[6], 0x62u, 0u, 0u, 0u, 0x40000u, 0u);     /* out of bounds */
    DevPsGroups(Devices[7], 0x63u, 0x70u, 0u, 0u, 0u, 0x10u);     /* missing virtual parent */
    DevPsGroups(Devices[8], 0x64u, 0u, 0u, 5u, 0x10u, 0u);        /* bad ps-group index */

    Node(1u, 1u);
    Property("name", "device-tree", 12u);
    Node(2u, 4u);
    Property("name", "arm-io", 7u);
    Property("ranges", Ranges, (uint32_t)sizeof(Ranges));

    Node(4u, 0u);
    Property("name", "pmgr", 5u);
    Property("reg", PmgrReg, (uint32_t)sizeof(PmgrReg));
    Property("ps-groups", PsGroups, (uint32_t)sizeof(PsGroups));
    Property("devices", Devices, (uint32_t)sizeof(Devices));

    Node(4u, 0u);
    Property("name", "apr", 4u);
    Property("compatible", AprCompat, (uint32_t)sizeof(AprCompat));
    Property("reg", AprReg, (uint32_t)sizeof(AprReg));
    Property("clock-gates", AprGates, (uint32_t)sizeof(AprGates));

    Node(3u, 0u);
    Property("name", "dart-apr", 9u);
    Property("compatible", DartCompat, (uint32_t)sizeof(DartCompat));
    Property("reg", DartReg, (uint32_t)sizeof(DartReg));

    Node(5u, 0u);
    Property("name", "scaler0", 8u);
    Property("compatible", ScalerCompat, (uint32_t)sizeof(ScalerCompat));
    Property("hardware-version", &ScalerHwVer, 4u);
    Property("reg", AprReg, (uint32_t)sizeof(AprReg));
    Property("power-gates", ScalerGates, (uint32_t)sizeof(ScalerGates));

    Expect("apr node", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "apr", &Found), 1u);
    ExpectStr("apr compat", Found.Compatible, "apr,l0");
    Expect("apr power via virtual", CodecTreePower(g_Tree, g_Bytes, 0x14cu), 0x2807002a0ull);
    ChainCount = CodecTreePowerChain(g_Tree, g_Bytes, 0x14cu, Chain, CODEC_TREE_POWER_CHAIN_MAX);
    Expect("apr chain count", ChainCount, 2u);
    Expect("apr chain parent", Chain[0], 0x280700100ull);
    Expect("apr chain self", Chain[1], 0x2807002a0ull);

    /* Scaler: cross-bank + >64 KiB offset + split 4 KiB page! */
    Expect("scaler resolve place",
           (uint64_t)CodecTreeResolvePlace(g_Tree, g_Bytes, "scaler0", "dart-apr", &Found, &Place), 1u);
    Expect("scaler hwver", Found.HardwareVersion, 23u);
    Expect("scaler gate0 (>64KiB off)", Place.Power, 0x280712300ull);
    Expect("scaler gate1 (bank 1 split page!)", Place.SecondPower, 0x288290320ull);
    Expect("scaler parent count", Place.ParentCount, 1u);
    Expect("scaler parent0", Place.Parents[0], 0x280700100ull);
    Expect("scaler dart gen", Place.DartGen, (uint64_t)APPLE_DART_GEN_T8110);

    /* Fail-closed checks */
    Expect("cycle rejected", CodecTreePower(g_Tree, g_Bytes, 0x61u), 0ull);
    Expect("oob offset rejected", CodecTreePower(g_Tree, g_Bytes, 0x62u), 0ull);
    Expect("missing parent rejected", CodecTreePower(g_Tree, g_Bytes, 0x63u), 0ull);
    Expect("bad group rejected", CodecTreePower(g_Tree, g_Bytes, 0x64u), 0ull);

    /* Ancestor chain overflow must fail closed (apr 0x14c has 1 ancestor + self = 2; max=2 fits,
     * while scaler gate1 0x50 has 2 ancestors (0x39 -> 0x14e) + self = 3 so max=2 must fail). */
    Expect("chain overflow fails closed",
           (uint64_t)CodecTreePowerChain(g_Tree, g_Bytes, 0x50u, Chain, 2u), 0u);
    Expect("chain exact capacity succeeds",
           (uint64_t)CodecTreePowerChain(g_Tree, g_Bytes, 0x50u, Chain, 3u), 3u);
}

/* --------------------------------------------------- Test 1b: Empty 0-byte power-gates falls back to clock-gates */

static void TestEmptyPowerGatesFallback(void)
{
    const uint64_t Ranges[] = { 0x80000000ull, 0x280000000ull, 0x80000000ull };
    const uint64_t PmgrReg[] = { 0x80700000ull, 0x40000ull };
    const uint32_t PsGroups[] = { 0u, 0x00000u, 0u };
    const uint64_t EngReg[] = { 0x91000000ull, 0x4000ull };
    const uint64_t DartReg[] = { 0x91020000ull, 0xc000ull };
    const uint32_t ClockGate = 0x150u;
    const char DartCompat[] = "dart,t8110";
    uint8_t Devices[1][48];
    CODEC_TREE_NODE Found;
    CODEC_PLACE Place;

    g_Bytes = 0u;
    DevPsGroups(Devices[0], 0x150u, 0u, 0u, 0u, 0x2c0u, 0u);

    Node(1u, 1u);
    Property("name", "device-tree", 12u);
    Node(2u, 3u);
    Property("name", "arm-io", 7u);
    Property("ranges", Ranges, (uint32_t)sizeof(Ranges));

    Node(4u, 0u);
    Property("name", "pmgr", 5u);
    Property("reg", PmgrReg, (uint32_t)sizeof(PmgrReg));
    Property("ps-groups", PsGroups, (uint32_t)sizeof(PsGroups));
    Property("devices", Devices, (uint32_t)sizeof(Devices));

    Node(4u, 0u);
    Property("name", "apr", 4u);
    Property("reg", EngReg, (uint32_t)sizeof(EngReg));
    Property("power-gates", "", 0u);
    Property("clock-gates", &ClockGate, 4u);

    Node(3u, 0u);
    Property("name", "dart-apr", 9u);
    Property("compatible", DartCompat, (uint32_t)sizeof(DartCompat));
    Property("reg", DartReg, (uint32_t)sizeof(DartReg));

    Expect("empty power-gates fallback node",
           (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "apr", &Found), 1u);
    Expect("empty power-gates fallback gate count", Found.Gates, 1u);
    Expect("empty power-gates fallback gate0", Found.Gate[0], 0x150u);
    Expect("empty power-gates fallback resolve",
           (uint64_t)CodecTreeResolvePlace(g_Tree, g_Bytes, "apr", "dart-apr", &Found, &Place), 1u);
    Expect("empty power-gates fallback power", Place.Power, 0x2807002c0ull);
}

/* --------------------------------------------------- Test 2: M1 T8103 ps-regs + u8id + dart,t8020 */

static void TestM1PsRegsU8IdAndT8020Dart(void)
{
    const uint64_t Ranges[] = { 0x0ull, 0x200000000ull, 0x100000000ull };
    const uint64_t PmgrReg[] = {
        0x3b700000ull, 0x8c000ull,
        0x3d280000ull, 0x74000ull,
    };
    const uint32_t PsRegs[] = {
        0u, 0x80000u, 0u,   /* idx 0: bank 0 + 0x80000 */
        1u, 0x04000u, 0u,   /* idx 1: bank 1 + 0x04000 */
    };
    const uint64_t JpegReg[] = { 0x65000000ull, 0x4000ull };
    const uint64_t DartReg[] = { 0x65004000ull, 0x4000ull };
    const uint32_t JpegGates[] = { 0x42u };
    const char DartCompat[] = "dart,t8020";
    uint8_t Devices[3][48];
    CODEC_TREE_NODE Found;
    CODEC_PLACE Place;

    g_Bytes = 0u;
    /* u8id: id1=0x10 (parent fabric on bank 0 + 0x80000 + 2*8 = 0x23b780010) */
    DevPsRegs(Devices[0], 1, 0x10u, 0u, 0u, 0u, 2u, 0u);
    /* u8id: id1=0x42 (JPG on bank 1 + 0x04000 + 5*8 = 0x23d284028), parent 0x10 */
    DevPsRegs(Devices[1], 1, 0x42u, 0x10u, 0u, 1u, 5u, 0u);
    /* u8id: id1=0x43 (virtual child of 0x42) */
    DevPsRegs(Devices[2], 1, 0x43u, 0x42u, 0u, 0u, 0u, 0x10u);

    Node(1u, 1u);
    Property("name", "device-tree", 12u);
    Node(2u, 3u);
    Property("name", "arm-io", 7u);
    Property("ranges", Ranges, (uint32_t)sizeof(Ranges));

    Node(4u, 0u);
    Property("name", "pmgr", 5u);
    Property("reg", PmgrReg, (uint32_t)sizeof(PmgrReg));
    Property("ps-regs", PsRegs, (uint32_t)sizeof(PsRegs));
    Property("devices", Devices, (uint32_t)sizeof(Devices));

    Node(3u, 0u);
    Property("name", "jpeg0", 6u);
    Property("reg", JpegReg, (uint32_t)sizeof(JpegReg));
    Property("power-gates", JpegGates, (uint32_t)sizeof(JpegGates));

    Node(3u, 0u);
    Property("name", "dart-jpeg0", 11u);
    Property("compatible", DartCompat, (uint32_t)sizeof(DartCompat));
    Property("reg", DartReg, (uint32_t)sizeof(DartReg));

    Expect("M1 u8id jpeg0 resolve",
           (uint64_t)CodecTreeResolvePlace(g_Tree, g_Bytes, "jpeg0", "dart-jpeg0", &Found, &Place), 1u);
    Expect("M1 u8id gate0", Place.Power, 0x23d284028ull);
    Expect("M1 u8id parent count", Place.ParentCount, 1u);
    Expect("M1 u8id parent0", Place.Parents[0], 0x23b780010ull);
    Expect("M1 dart,t8020 gen", Place.DartGen, (uint64_t)APPLE_DART_GEN_T8020);
    Expect("M1 u8id virtual child", CodecTreePower(g_Tree, g_Bytes, 0x43u), 0x23d284028ull);
}

/* --------------------------------------------------- Test 3: Multi-die Ultra ps-regs + dart,t6000 */

static void TestUltraMultiDieAndT6000Dart(void)
{
    const uint64_t Ranges[] = { 0x0ull, 0x200000000ull, 0x4000000000ull };
    const uint64_t PmgrReg[] = { 0x8e080000ull, 0x80000ull };
    const uint32_t PsRegs[] = { 0u, 0x00000u, 0u };
    const uint32_t DieCount = 2u;
    const uint64_t DieStride = 0x2000000000ull;
    const uint64_t JpegReg[] = { 0x2209000000ull, 0x8000ull };
    const uint64_t DartReg[] = { 0x2209004000ull, 0x4000ull };
    const uint32_t Die1Gate = (1u << 28) | 0x1d0u;
    const uint32_t BadDieGate = (2u << 28) | 0x1d0u;
    const char DartCompat[] = "dart,t6000";
    uint8_t Devices[2][48];
    CODEC_TREE_NODE Found;
    CODEC_PLACE Place;

    g_Bytes = 0u;
    DevPsRegs(Devices[0], 0, 0x100u, 0u, 0u, 0u, 4u, 0u);
    DevPsRegs(Devices[1], 0, 0x1d0u, 0x100u, 0u, 0u, 0x20u, 0u);

    Node(1u, 1u);
    Property("name", "device-tree", 12u);
    Node(3u, 3u);
    Property("name", "arm-io", 7u);
    Property("ranges", Ranges, (uint32_t)sizeof(Ranges));
    Property("die-count", &DieCount, 4u);

    Node(5u, 0u);
    Property("name", "pmgr", 5u);
    Property("reg", PmgrReg, (uint32_t)sizeof(PmgrReg));
    Property("ps-regs", PsRegs, (uint32_t)sizeof(PsRegs));
    Property("devices", Devices, (uint32_t)sizeof(Devices));
    Property("die-stride", &DieStride, 8u);

    Node(3u, 0u);
    Property("name", "jpeg2", 6u);
    Property("reg", JpegReg, (uint32_t)sizeof(JpegReg));
    Property("power-gates", &Die1Gate, 4u);

    Node(3u, 0u);
    Property("name", "dart-jpeg2", 11u);
    Property("compatible", DartCompat, (uint32_t)sizeof(DartCompat));
    Property("reg", DartReg, (uint32_t)sizeof(DartReg));

    Expect("Ultra die1 resolve",
           (uint64_t)CodecTreeResolvePlace(g_Tree, g_Bytes, "jpeg2", "dart-jpeg2", &Found, &Place), 1u);
    Expect("Ultra die1 gate0", Place.Power, 0x28e080100ull + DieStride);
    Expect("Ultra die1 parent0", Place.Parents[0], 0x28e080020ull + DieStride);
    Expect("Ultra dart,t6000 gen", Place.DartGen, (uint64_t)APPLE_DART_GEN_T6000);
    Expect("Ultra out-of-range die rejected", CodecTreePower(g_Tree, g_Bytes, BadDieGate), 0ull);
}

/* --------------------------------------------------- Test 4: M6 T8152 pmgr2,arch -> fail closed + dart,gen3 */

static void TestM6PmgrChildAndGen3Dart(void)
{
    const uint64_t Ranges[] = { 0x0ull, 0x200000000ull, 0x200000000ull };
    const uint64_t ChildReg[] = { 0x100700000ull, 0xd0000ull };
    const uint32_t PsGroups[] = { 0u, 0x00000u, 0u };
    const uint64_t JpegReg[] = { 0x1a5000000ull, 0x4000ull };
    const uint64_t DartReg[] = { 0x1a5020000ull, 0xc000ull };
    const uint32_t Gate = 48u;
    const char PmgrArchCompat[] = "pmgr2,arch";
    const char PmgrChildCompat[] = "pmgr2,t8152";
    const char DartCompat[] = "dart,gen3";
    uint8_t Devices[2][48];
    uint64_t Chain[CODEC_TREE_POWER_CHAIN_MAX];
    CODEC_TREE_NODE Found, DartNode;
    CODEC_PLACE Place;

    g_Bytes = 0u;
    /* Simulated pmgr-child/devices entry sharing numeric ID 48 (unrelated domain such as DCS6). */
    DevPsGroups(Devices[0], 48u, 0u, 0u, 0u, 0x0a20u, 0x10u);
    DevPsGroups(Devices[1], 83u, 48u, 0u, 0u, 0u, 0x10u);

    Node(1u, 1u);
    Property("name", "device-tree", 12u);
    Node(2u, 4u);
    Property("name", "arm-io", 7u);
    Property("ranges", Ranges, (uint32_t)sizeof(Ranges));

    Node(2u, 0u);
    Property("name", "pmgr", 5u);
    Property("compatible", PmgrArchCompat, (uint32_t)sizeof(PmgrArchCompat));

    Node(5u, 0u);
    Property("name", "pmgr-child", 11u);
    Property("compatible", PmgrChildCompat, (uint32_t)sizeof(PmgrChildCompat));
    Property("reg", ChildReg, (uint32_t)sizeof(ChildReg));
    Property("ps-groups", PsGroups, (uint32_t)sizeof(PsGroups));
    Property("devices", Devices, (uint32_t)sizeof(Devices));

    Node(3u, 0u);
    Property("name", "jpeg0", 6u);
    Property("reg", JpegReg, (uint32_t)sizeof(JpegReg));
    Property("power-gates", &Gate, 4u);

    Node(3u, 0u);
    Property("name", "dart-jpeg", 10u);
    Property("compatible", DartCompat, (uint32_t)sizeof(DartCompat));
    Property("reg", DartReg, (uint32_t)sizeof(DartReg));

    /* Node parsing still reads jpeg0 and classifies dart,gen3 as APPLE_DART_GEN_GEN3. */
    Expect("M6 jpeg0 node parsed", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "jpeg0", &Found), 1u);
    Expect("M6 jpeg0 psd gate id", Found.Gate[0], 48u);
    Expect("M6 dart-jpeg node parsed", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "dart-jpeg", &DartNode), 1u);
    Expect("M6 dart,gen3 classified", DartNode.DartGen, (uint64_t)APPLE_DART_GEN_GEN3);

    /* PMGR2 power resolution MUST fail closed rather than indexing pmgr-child/devices with PSD IDs! */
    Expect("M6 pmgr2 power fails closed", CodecTreePower(g_Tree, g_Bytes, 48u), 0ull);
    Expect("M6 pmgr2 chain fails closed",
           (uint64_t)CodecTreePowerChain(g_Tree, g_Bytes, 48u, Chain, CODEC_TREE_POWER_CHAIN_MAX), 0u);
    Expect("M6 pmgr2 resolve place fails closed",
           (uint64_t)CodecTreeResolvePlace(g_Tree, g_Bytes, "jpeg0", "dart-jpeg", &Found, &Place), 0u);
}

/* --------------------------------------------------- Test 5: Shared AppleDartCommon Gen3 fail-closed */

typedef struct _FAKE_DART {
    uint32_t Params1, Params2, Params3, Params4;
    uint32_t Writes;
    uint32_t LastWriteOff;
} FAKE_DART;

static int FakeRead32(void *Ctx, uint32_t Off, uint32_t *Val)
{
    FAKE_DART *d = (FAKE_DART *)Ctx;
    switch (Off) {
    case APPLE_DART_REG_PARAMS1: *Val = d->Params1; return 0;
    case APPLE_DART_REG_PARAMS2: *Val = d->Params2; return 0;
    case APPLE_DART_T8110_REG_PARAMS3: *Val = d->Params3; return 0;
    case APPLE_DART_T8110_REG_PARAMS4: *Val = d->Params4; return 0;
    default: *Val = 0u; return 0;
    }
}

static int FakeWrite32(void *Ctx, uint32_t Off, uint32_t Val)
{
    FAKE_DART *d = (FAKE_DART *)Ctx;
    (void)Val;
    d->Writes++;
    d->LastWriteOff = Off;
    return 0;
}

static int FakeBarrier(void *Ctx)
{
    (void)Ctx;
    return 0;
}

static void TestDartCommonGenerationsAndGen3FailClosed(void)
{
    struct apple_dart_hw_info Info;
    FAKE_DART Fake;
    struct apple_dart_io Io = { &Fake, FakeRead32, FakeWrite32, FakeBarrier, NULL, NULL };

    /* dart,t8020 16 KiB */
    memset(&Fake, 0, sizeof(Fake));
    Fake.Params1 = 14u << 24;
    Expect("probe t8020", (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T8020, 0x4000u, &Info) == APPLE_DART_OK), 1u);
    Expect("t8020 pa_width", Info.pa_width, 36u);
    Expect("t8020 four_level", (uint64_t)Info.four_level, 0u);

    /* dart,t6000 16 KiB */
    Expect("probe t6000", (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T6000, 0x4000u, &Info) == APPLE_DART_OK), 1u);
    Expect("t6000 pa_width", Info.pa_width, 42u);

    /* dart,t8110 v1 3-level (va=36) & v2.4 4-level (va=42) */
    Fake.Params3 = (36u << 24) | (36u << 16) | 0x0100u;
    Fake.Params4 = 16u;
    Expect("probe t8110 v1 3-level",
           (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T8110, 0x4000u, &Info) == APPLE_DART_OK), 1u);
    Expect("t8110 3-level", (uint64_t)Info.four_level, 0u);
    Expect("t8110 v1 tlbi", (uint64_t)Info.has_v2_tlbi, 0u);

    /* dart,t8110 4-level with va_width == 40: 1 TiB window (1<<40) is out of VA range,
     * so codec window selection must fall back to low 256 MiB window (l0_idx == 0). */
    {
        struct apple_dart_iova_walk Walk;
        uint32_t Slot;

        Fake.Params3 = (42u << 24) | (40u << 16) | 0x0202u;
        Fake.Params4 = 32u;
        Expect("probe t8110 4-level va40",
               (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T8110, 0xc000u, &Info) == APPLE_DART_OK), 1u);
        Expect("t8110 va40 four_level", (uint64_t)Info.four_level, 1u);
        Expect("t8110 va40 va_width", Info.va_width, 40u);
        Expect("t8110 va40 rejects 1TiB window",
               (uint64_t)(apple_dart_iova_indices(&Info, 0x10000000000ull, &Walk) == APPLE_DART_ERR_RANGE), 1u);
        for (Slot = 0u; Slot < 3u; Slot++) {
            uint64_t LowIova = 0x10000000ull + (uint64_t)Slot * 0x10000000ull;
            Expect("t8110 va40 accepts low window slot",
                   (uint64_t)(apple_dart_iova_indices(&Info, LowIova, &Walk) == APPLE_DART_OK), 1u);
            Expect("t8110 va40 low window l0_idx==0", Walk.l0_idx, 0u);
            Expect("t8110 va40 low window table_levels==3", Walk.table_levels, 3u);
        }
    }

    Fake.Params3 = (42u << 24) | (42u << 16) | 0x0204u;
    Fake.Params4 = 64u;
    Expect("probe t8110 v2.4 4-level",
           (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T8110, 0xc000u, &Info) == APPLE_DART_OK), 1u);
    Expect("t8110 4-level", (uint64_t)Info.four_level, 1u);
    Expect("t8110 v2 tlbi", (uint64_t)Info.has_v2_tlbi, 1u);

    /* dart,gen3: must fail closed on TLBI with NULL gen3_tlbi and perform ZERO MMIO writes! */
    Fake.Params3 = (42u << 24) | (42u << 16) | 0x0300u;
    Fake.Params4 = 64u;
    Expect("probe gen3",
           (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_GEN3, 0xc000u, &Info) == APPLE_DART_OK), 1u);
    Expect("gen3 tlbi fails closed",
           (uint64_t)(apple_dart_tlb_flush_sid(&Info, &Io, 0u, 100u, NULL) == APPLE_DART_ERR_UNSUPPORTED), 1u);
    Expect("gen3 zero legacy writes", Fake.Writes, 0u);

    /* Mismatched t8110 compat on Gen3 hardware must fail closed at probe */
    Expect("t8110 compat rejects gen3 hw",
           (uint64_t)(apple_dart_probe_hw(&Io, APPLE_DART_GEN_T8110, 0xc000u, &Info) == APPLE_DART_ERR_PARAMS), 1u);
}

/* --------------------------------------------------- Test 6: Corrupt/truncated ADT fuzzing */

static void TestFuzz(void)
{
    CODEC_TREE_NODE Found;
    CODEC_PLACE Place;
    uint32_t i, k;

    TestPsGroupsMultiBankAndSplitPage();
    srand(1);
    for (i = 0u; i < 20000u; i++) {
        const uint32_t Bytes = (i & 3u) ? g_Bytes : (uint32_t)rand() % g_Bytes;
        uint8_t *Copy = (uint8_t *)malloc(Bytes + 1u);

        if (Copy == NULL) {
            g_Bad++;
            return;
        }
        memcpy(Copy, g_Tree, Bytes);
        for (k = 0u; Bytes != 0u && k < 1u + i % 9u; k++) {
            Copy[(uint32_t)rand() % Bytes] = (uint8_t)rand();
        }
        (void)CodecTreeNode(Copy, Bytes, "apr", &Found);
        (void)CodecTreePower(Copy, Bytes, 0x14cu);
        (void)CodecTreeResolvePlace(Copy, Bytes, "scaler0", "dart-apr", &Found, &Place);
        free(Copy);
    }
}

int main(void)
{
    TestPsGroupsMultiBankAndSplitPage();
    TestEmptyPowerGatesFallback();
    TestM1PsRegsU8IdAndT8020Dart();
    TestUltraMultiDieAndT6000Dart();
    TestM6PmgrChildAndGen3Dart();
    TestDartCommonGenerationsAndGen3FailClosed();
    TestFuzz();
    printf("%s, %u wrong\n", g_Bad ? "FAIL" : "PASS", g_Bad);
    return g_Bad != 0u;
}
