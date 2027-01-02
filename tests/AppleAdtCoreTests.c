/* SPDX-License-Identifier: MIT */
/* Host row: cc -std=c11 -Wall -Wextra -Werror tests/AppleAdtCoreTests.c */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../common/adt/AppleAdtCore.h"

struct tree {
    uint8_t bytes[2048];
    uint32_t length;
};

static void u32(struct tree *tree, uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i)
        tree->bytes[tree->length++] = (uint8_t)(value >> (i * 8));
}

static void node(struct tree *tree, uint32_t properties, uint32_t children)
{
    u32(tree, properties);
    u32(tree, children);
}

static void prop(struct tree *tree, const char *name, const void *data, uint32_t size)
{
    memcpy(tree->bytes + tree->length, name, strlen(name));
    tree->length += 32;
    u32(tree, size);
    memcpy(tree->bytes + tree->length, data, size);
    tree->length += (size + 3u) & ~3u;
}

static void chosen_node(struct tree *tree, uint32_t chosen)
{
    uint8_t chip[4] = {(uint8_t)chosen, (uint8_t)(chosen >> 8)};
    node(tree, 2, 0);
    prop(tree, "name", "chosen", sizeof("chosen"));
    prop(tree, "chip-id", chip, sizeof(chip));
}

static uint32_t detect(const char *arm_name, const char *property, const char *compat,
                       uint32_t compat_size, uint32_t chosen, int chosen_first,
                       int prefix)
{
    struct tree tree = {0};
    node(&tree, 1, chosen || prefix ? 2 : 1);
    prop(&tree, "name", "device-tree", sizeof("device-tree"));
    if (chosen && chosen_first)
        chosen_node(&tree, chosen);
    node(&tree, 2, 0);
    prop(&tree, "name", arm_name, (uint32_t)strlen(arm_name) + 1u);
    prop(&tree, property, compat, compat_size);
    const uint32_t prefix_length = tree.length;
    if ((chosen && !chosen_first) || prefix)
        chosen_node(&tree, chosen);
    return AppleAdtDetectChipId(tree.bytes, prefix ? prefix_length : tree.length);
}

static void prop_u32(struct tree *tree, const char *name, uint32_t value)
{
    uint8_t raw[4] = {
        (uint8_t)value, (uint8_t)(value >> 8),
        (uint8_t)(value >> 16), (uint8_t)(value >> 24),
    };
    prop(tree, name, raw, sizeof(raw));
}

static void verify_magsafe_hpm5_discovery(void)
{
    /* Case 1: T6030/J514s layout (nub-spmi-a0/hpm5 reg=0x06, port-type=0x11) */
    struct tree t1 = {0};
    node(&t1, 1, 2);
    prop(&t1, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t1, 0x6030u);
    node(&t1, 1, 1);
    prop(&t1, "name", "arm-io", sizeof("arm-io"));
    node(&t1, 1, 2);
    prop(&t1, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t1, 2, 0);
    prop(&t1, "name", "hpm0", sizeof("hpm0"));
    prop_u32(&t1, "reg", 0x0Cu);
    node(&t1, 3, 0);
    prop(&t1, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t1, "reg", 0x06u);
    prop_u32(&t1, "port-type", 0x11u);

    APPLE_ADT_USB_TOPOLOGY topo = {0};
    assert(AppleAdtQueryUsbTopology(t1.bytes, t1.length, &topo) == 1);
    assert(topo.HpmValidMask == 0x01u);
    assert(topo.HpmBus[0] == 0u && topo.HpmUsid[0] == 0x0Cu);
    assert(topo.MagSafeValid == 1u);
    assert(topo.MagSafeHpmBus == 0u && topo.MagSafeHpmUsid == 0x06u);

    /* Case 2: T8122/T8142/T8152 layout (nub-spmi-a0/hpm5 reg=0x08, port-type=0x11) */
    struct tree t2 = {0};
    node(&t2, 1, 2);
    prop(&t2, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t2, 0x8142u);
    node(&t2, 1, 1);
    prop(&t2, "name", "arm-io", sizeof("arm-io"));
    node(&t2, 1, 1);
    prop(&t2, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t2, 3, 0);
    prop(&t2, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t2, "port-type", 0x11u);
    prop_u32(&t2, "reg", 0x08u);

    assert(AppleAdtQueryUsbTopology(t2.bytes, t2.length, &topo) == 1);
    assert(topo.HpmValidMask == 0u);
    assert(topo.MagSafeValid == 1u);
    assert(topo.MagSafeHpmBus == 0u && topo.MagSafeHpmUsid == 0x08u);

    /* Case 3: non-MagSafe port-type on hpm5 must not enable MagSafeValid */
    struct tree t3 = {0};
    node(&t3, 1, 2);
    prop(&t3, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t3, 0x6030u);
    node(&t3, 1, 1);
    prop(&t3, "name", "arm-io", sizeof("arm-io"));
    node(&t3, 1, 1);
    prop(&t3, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t3, 3, 0);
    prop(&t3, "name", "hpm5", sizeof("hpm5"));
    prop_u32(&t3, "reg", 0x06u);
    prop_u32(&t3, "port-type", 0x02u);

    assert(AppleAdtQueryUsbTopology(t3.bytes, t3.length, &topo) == 1);
    assert(topo.MagSafeValid == 0u);

    /* Case 4: Desktop Mac without hpm5 leaves MagSafeValid=0, MagSafeHpmUsid=0xFF */
    struct tree t4 = {0};
    node(&t4, 1, 2);
    prop(&t4, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t4, 0x6031u);
    node(&t4, 1, 1);
    prop(&t4, "name", "arm-io", sizeof("arm-io"));
    node(&t4, 1, 1);
    prop(&t4, "name", "nub-spmi-a0", sizeof("nub-spmi-a0"));
    node(&t4, 2, 0);
    prop(&t4, "name", "hpm0", sizeof("hpm0"));
    prop_u32(&t4, "reg", 0x0Cu);

    assert(AppleAdtQueryUsbTopology(t4.bytes, t4.length, &topo) == 1);
    assert(topo.MagSafeValid == 0u && topo.MagSafeHpmUsid == 0xFFu);
    puts("ADT MagSafe 3 hpm5 discovery: 4/4 cases passed");
}

static void put_u64_le(uint8_t *dst, uint64_t value)
{
    for (unsigned int i = 0; i < 8; ++i)
        dst[i] = (uint8_t)(value >> (i * 8));
}

static void verify_usb_drd_dwc3_discovery(void)
{
    uint8_t ranges[24];
    uint8_t reg0[32], reg1[32], reg_small[16];
    put_u64_le(ranges + 0,  0x0ULL);
    put_u64_le(ranges + 8,  0x300000000ULL);
    put_u64_le(ranges + 16, 0x200000000ULL);

    /* Case 1: numbered /arm-io/usb-drd0 and /arm-io/usb-drd2 + too-small usb-drd1 */
    put_u64_le(reg0 + 0,  0x102280000ULL);
    put_u64_le(reg0 + 8,  0x10000ULL);
    put_u64_le(reg0 + 16, 0x102200000ULL);
    put_u64_le(reg0 + 24, 0x4000ULL);

    put_u64_le(reg_small + 0, 0x10A280000ULL);
    put_u64_le(reg_small + 8, 0x4000ULL); /* < 0xD000: must be rejected */

    put_u64_le(reg1 + 0,  0x112280000ULL);
    put_u64_le(reg1 + 8,  0x10000ULL);
    put_u64_le(reg1 + 16, 0x112200000ULL);
    put_u64_le(reg1 + 24, 0x4000ULL);

    struct tree t = {0};
    node(&t, 1, 2);
    prop(&t, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t, 0x6030u);
    node(&t, 2, 3);
    prop(&t, "name", "arm-io", sizeof("arm-io"));
    prop(&t, "ranges", ranges, sizeof(ranges));
    node(&t, 2, 0);
    prop(&t, "name", "usb-drd0", sizeof("usb-drd0"));
    prop(&t, "reg", reg0, sizeof(reg0));
    node(&t, 2, 0);
    prop(&t, "name", "usb-drd1", sizeof("usb-drd1"));
    prop(&t, "reg", reg_small, sizeof(reg_small));
    node(&t, 2, 0);
    prop(&t, "name", "usb-drd2", sizeof("usb-drd2"));
    prop(&t, "reg", reg1, sizeof(reg1));

    APPLE_ADT_USB_TOPOLOGY topo = {0};
    assert(AppleAdtQueryUsbTopology(t.bytes, t.length, &topo) == 1);
    assert(topo.DrdDwc3ValidMask == 0x05u);
    assert(topo.DrdDwc3Pa[0] == 0x402280000ULL);
    assert(topo.DrdDwc3Pa[1] == 0ULL);
    assert(topo.DrdDwc3Pa[2] == 0x412280000ULL);

    /* Case 2: unnumbered /arm-io/usb-drd falls back to port 0 */
    struct tree t2 = {0};
    node(&t2, 1, 2);
    prop(&t2, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t2, 0x8140u);
    node(&t2, 2, 1);
    prop(&t2, "name", "arm-io", sizeof("arm-io"));
    prop(&t2, "ranges", ranges, sizeof(ranges));
    node(&t2, 2, 0);
    prop(&t2, "name", "usb-drd", sizeof("usb-drd"));
    prop(&t2, "reg", reg0, sizeof(reg0));

    assert(AppleAdtQueryUsbTopology(t2.bytes, t2.length, &topo) == 1);
    assert(topo.DrdDwc3ValidMask == 0x01u);
    assert(topo.DrdDwc3Pa[0] == 0x402280000ULL);
    puts("ADT usb-drd DWC3 base discovery: 2/2 cases passed");
}

static void verify_t8152_ane_mmio_discovery(void)
{
    struct tree t = {0};
    uint8_t ranges[24];
    uint8_t ane_regs[48];
    uint8_t pmgr_reg[16];
    uint8_t pmgr_child_reg[16];

    /* /arm-io/ranges: bus 0x0 -> parent 0x300000000, size 0x200000000 */
    put_u64_le(ranges + 0, 0x0ULL);
    put_u64_le(ranges + 8, 0x300000000ULL);
    put_u64_le(ranges + 16, 0x200000000ULL);

    /* /arm-io/ane reg[0]=engine (+0x118000000 -> 0x418000000), reg[1]=unused,
     * reg[2]=postoffice (+0x16020000 -> 0x316020000, size 0x20000). */
    put_u64_le(ane_regs + 0, 0x118000000ULL);
    put_u64_le(ane_regs + 8, 0x01970000ULL);
    put_u64_le(ane_regs + 16, 0x119600000ULL);
    put_u64_le(ane_regs + 24, 0x00074000ULL);
    put_u64_le(ane_regs + 32, 0x016020000ULL);
    put_u64_le(ane_regs + 40, 0x00020000ULL);

    /* /arm-io/pmgr (pmgr2,t8152): reg[0]=+0x03A10000 -> 0x303A10000 */
    put_u64_le(pmgr_reg + 0, 0x003A10000ULL);
    put_u64_le(pmgr_reg + 8, 0x00010000ULL);

    /* /arm-io/pmgr-child: reg[0]=+0x00700000 -> 0x300700000, size 0x10000 */
    put_u64_le(pmgr_child_reg + 0, 0x000700000ULL);
    put_u64_le(pmgr_child_reg + 8, 0x00010000ULL);

    node(&t, 1, 2);
    prop(&t, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t, 0x8152u);
    node(&t, 3, 3);
    prop(&t, "name", "arm-io", sizeof("arm-io"));
    prop(&t, "compatible", "arm-io,t8152", sizeof("arm-io,t8152"));
    prop(&t, "ranges", ranges, sizeof(ranges));

    node(&t, 5, 0);
    prop(&t, "name", "ane", sizeof("ane"));
    prop(&t, "reg", ane_regs, sizeof(ane_regs));
    prop_u32(&t, "msgbox-mailbox-num", 12u);
    prop_u32(&t, "msgbox-using-postoffice", 1u);
    prop_u32(&t, "msgbox-using-alias", 1u);

    node(&t, 3, 0);
    prop(&t, "name", "pmgr", sizeof("pmgr"));
    prop(&t, "compatible", "pmgr2,t8152\0pmgr2,arch", sizeof("pmgr2,t8152\0pmgr2,arch"));
    prop(&t, "reg", pmgr_reg, sizeof(pmgr_reg));

    node(&t, 2, 0);
    prop(&t, "name", "pmgr-child", sizeof("pmgr-child"));
    prop(&t, "reg", pmgr_child_reg, sizeof(pmgr_child_reg));

    APPLE_ADT_ANE_MMIO_RESOURCES res = {0};
    assert(AppleAdtQueryAneMmioResources(t.bytes, t.length, &res) == 1);
    assert((res.ValidMask & APPLE_ADT_ANE_RES_ENGINE) != 0u);
    assert(res.EnginePa == 0x418000000ULL && res.EngineSize == 0x01970000ULL);
    assert((res.ValidMask & APPLE_ADT_ANE_RES_POSTMBOX) != 0u);
    assert(res.PostOfficeMboxPa == 0x316020C00ULL);
    assert((res.ValidMask & APPLE_ADT_ANE_RES_PSD) != 0u);
    assert(res.PsdPa == 0x303A10000ULL);
    assert((res.ValidMask & APPLE_ADT_ANE_RES_PMGR0) != 0u);
    assert(res.Pmgr0Pa == 0x300700000ULL);
    assert((res.ValidMask & APPLE_ADT_ANE_RES_PMGR_SUB) != 0u);
    assert(res.PmgrSubPa == 0x30070C000ULL);

    /* Shifted non-J804 T8152 ADT (non-alias bank, mailbox 15, shifted ranges). */
    struct tree t2 = {0};
    put_u64_le(ranges + 8, 0x310000000ULL);
    node(&t2, 1, 2);
    prop(&t2, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t2, 0x8152u);
    node(&t2, 3, 3);
    prop(&t2, "name", "arm-io", sizeof("arm-io"));
    prop(&t2, "compatible", "arm-io,t8152", sizeof("arm-io,t8152"));
    prop(&t2, "ranges", ranges, sizeof(ranges));

    node(&t2, 5, 0);
    prop(&t2, "name", "ane", sizeof("ane"));
    prop(&t2, "reg", ane_regs, sizeof(ane_regs));
    prop_u32(&t2, "msgbox-mailbox-num", 15u);
    prop_u32(&t2, "msgbox-using-postoffice", 1u);
    prop_u32(&t2, "msgbox-using-alias", 0u);

    node(&t2, 3, 0);
    prop(&t2, "name", "pmgr", sizeof("pmgr"));
    prop(&t2, "compatible", "pmgr2,arch", sizeof("pmgr2,arch"));
    prop(&t2, "reg", pmgr_reg, sizeof(pmgr_reg));

    node(&t2, 2, 0);
    prop(&t2, "name", "pmgr-child", sizeof("pmgr-child"));
    prop(&t2, "reg", pmgr_child_reg, sizeof(pmgr_child_reg));

    memset(&res, 0, sizeof(res));
    assert(AppleAdtQueryAneMmioResources(t2.bytes, t2.length, &res) == 1);
    assert(res.EnginePa == 0x428000000ULL);
    assert(res.PostOfficeMboxPa == 0x326030F00ULL);
    assert(res.PsdPa == 0x313A10000ULL);
    assert(res.Pmgr0Pa == 0x310700000ULL);
    assert(res.PmgrSubPa == 0x31070C000ULL);
    puts("ADT T8152 ANE MMIO discovery: 2/2 cases passed");
}

static void verify_sdxc_dart_discovery(void)
{
    APPLE_ADT_SDXC_DART_INFO info;
    uint8_t ranges[24];
    uint8_t dart_reg[16];

    /* Case 1: J414s/J516c layout: /arm-io/apcie0/pci-bridge1/pcie-sdreader ->
     * iommu-parent=0x72 -> /arm-io/dart-apcie1/mapper-apcie1, identity range
     * 0x580000000 -> 0x580000000 (size 0x80000000), dart,t8110 at 0x595000000. */
    struct tree t1 = {0};
    put_u64_le(ranges + 0, 0x580000000ULL);
    put_u64_le(ranges + 8, 0x580000000ULL);
    put_u64_le(ranges + 16, 0x80000000ULL);
    put_u64_le(dart_reg + 0, 0x595000000ULL);
    put_u64_le(dart_reg + 8, 0x4000ULL);

    node(&t1, 1, 2);
    prop(&t1, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t1, 0x6031u);
    node(&t1, 2, 3);
    prop(&t1, "name", "arm-io", sizeof("arm-io"));
    prop(&t1, "ranges", ranges, sizeof(ranges));

    /* Distractor dart-apcie0 (Wi-Fi/BT) must not be selected. */
    uint8_t dart0_reg[16];
    put_u64_le(dart0_reg + 0, 0x594000000ULL);
    put_u64_le(dart0_reg + 8, 0x4000ULL);
    node(&t1, 4, 1);
    prop(&t1, "name", "dart-apcie0", sizeof("dart-apcie0"));
    prop(&t1, "compatible", "dart,t8110", sizeof("dart,t8110"));
    prop(&t1, "reg", dart0_reg, sizeof(dart0_reg));
    prop_u32(&t1, "AAPL,phandle", 0x6bu);
    node(&t1, 2, 0);
    prop(&t1, "name", "mapper-apcie0", sizeof("mapper-apcie0"));
    prop_u32(&t1, "AAPL,phandle", 0x6cu);

    /* Real dart-apcie1 (SDXC). */
    node(&t1, 4, 1);
    prop(&t1, "name", "dart-apcie1", sizeof("dart-apcie1"));
    prop(&t1, "compatible", "dart,t8110", sizeof("dart,t8110"));
    prop(&t1, "reg", dart_reg, sizeof(dart_reg));
    prop_u32(&t1, "AAPL,phandle", 0x71u);
    node(&t1, 2, 0);
    prop(&t1, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
    prop_u32(&t1, "AAPL,phandle", 0x72u);

    /* apcie0/pci-bridge1/pcie-sdreader referencing mapper 0x72. */
    node(&t1, 1, 1);
    prop(&t1, "name", "apcie0", sizeof("apcie0"));
    node(&t1, 1, 1);
    prop(&t1, "name", "pci-bridge1", sizeof("pci-bridge1"));
    node(&t1, 2, 0);
    prop(&t1, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
    prop_u32(&t1, "iommu-parent", 0x72u);

    assert(AppleAdtQuerySdxcDart(t1.bytes, t1.length, &info) == 1);
    assert(info.Found == 1u);
    assert(info.IsT8110 == 1u);
    assert(info.DartPa == 0x595000000ULL);
    assert(info.DartSize == 0x4000ULL);

    /* Case 2: J616c/T6041 layout: shifted /arm-io/ranges (0x0 -> 0x400000000),
     * dart-apcie1 reg[0] = 0x11000000 -> PA 0x411000000 (must never map 0x595000000). */
    struct tree t2 = {0};
    put_u64_le(ranges + 0, 0x0ULL);
    put_u64_le(ranges + 8, 0x400000000ULL);
    put_u64_le(ranges + 16, 0x200000000ULL);
    put_u64_le(dart_reg + 0, 0x11000000ULL);
    put_u64_le(dart_reg + 8, 0x4000ULL);

    node(&t2, 1, 2);
    prop(&t2, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t2, 0x6041u);
    node(&t2, 2, 2);
    prop(&t2, "name", "arm-io", sizeof("arm-io"));
    prop(&t2, "ranges", ranges, sizeof(ranges));

    node(&t2, 1, 1);
    prop(&t2, "name", "apcie0", sizeof("apcie0"));
    node(&t2, 1, 1);
    prop(&t2, "name", "pci-bridge1", sizeof("pci-bridge1"));
    node(&t2, 2, 0);
    prop(&t2, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
    prop_u32(&t2, "iommu-parent", 0x99u);

    node(&t2, 4, 1);
    prop(&t2, "name", "dart-apcie1", sizeof("dart-apcie1"));
    prop(&t2, "compatible", "dart,t8110", sizeof("dart,t8110"));
    prop(&t2, "reg", dart_reg, sizeof(dart_reg));
    prop_u32(&t2, "AAPL,phandle", 0x98u);
    node(&t2, 2, 0);
    prop(&t2, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
    prop_u32(&t2, "AAPL,phandle", 0x99u);

    assert(AppleAdtQuerySdxcDart(t2.bytes, t2.length, &info) == 1);
    assert(info.Found == 1u);
    assert(info.IsT8110 == 1u);
    assert(info.DartPa == 0x411000000ULL);
    assert(info.DartSize == 0x4000ULL);

    /* Case 3: J804/M6 Gen3 DART (dart,t8152): Found=1 but IsT8110=0 so the
     * T8110 bypass code never writes incompatible registers. */
    struct tree t3 = {0};
    put_u64_le(ranges + 0, 0x0ULL);
    put_u64_le(ranges + 8, 0x300000000ULL);
    put_u64_le(ranges + 16, 0x200000000ULL);
    put_u64_le(dart_reg + 0, 0x90000000ULL);
    put_u64_le(dart_reg + 8, 0x8000ULL);

    node(&t3, 1, 2);
    prop(&t3, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t3, 0x8152u);
    node(&t3, 2, 2);
    prop(&t3, "name", "arm-io", sizeof("arm-io"));
    prop(&t3, "ranges", ranges, sizeof(ranges));

    node(&t3, 1, 1);
    prop(&t3, "name", "apcie0", sizeof("apcie0"));
    node(&t3, 1, 1);
    prop(&t3, "name", "pci-bridge2", sizeof("pci-bridge2"));
    node(&t3, 2, 0);
    prop(&t3, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
    prop_u32(&t3, "iommu-parent", 0xa2u);

    node(&t3, 4, 1);
    prop(&t3, "name", "dart-apcie2", sizeof("dart-apcie2"));
    prop(&t3, "compatible", "dart,t8152", sizeof("dart,t8152"));
    prop(&t3, "reg", dart_reg, sizeof(dart_reg));
    prop_u32(&t3, "AAPL,phandle", 0xa1u);
    node(&t3, 2, 0);
    prop(&t3, "name", "mapper-apcie2", sizeof("mapper-apcie2"));
    prop_u32(&t3, "AAPL,phandle", 0xa2u);

    assert(AppleAdtQuerySdxcDart(t3.bytes, t3.length, &info) == 1);
    assert(info.Found == 1u);
    assert(info.IsT8110 == 0u);
    assert(info.DartPa == 0x390000000ULL);

    /* Case 4: Board without pcie-sdreader (only Wi-Fi dart-apcie0) fails closed. */
    struct tree t4 = {0};
    node(&t4, 1, 2);
    prop(&t4, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t4, 0x6041u);
    node(&t4, 2, 1);
    prop(&t4, "name", "arm-io", sizeof("arm-io"));
    prop(&t4, "ranges", ranges, sizeof(ranges));
    node(&t4, 4, 0);
    prop(&t4, "name", "dart-apcie0", sizeof("dart-apcie0"));
    prop(&t4, "compatible", "dart,t8110", sizeof("dart,t8110"));
    prop(&t4, "reg", dart_reg, sizeof(dart_reg));
    prop_u32(&t4, "AAPL,phandle", 0x10u);

    assert(AppleAdtQuerySdxcDart(t4.bytes, t4.length, &info) == 0);
    assert(info.Found == 0u && info.DartPa == 0ULL);

    /* Case 5: Direct phandle to dart-apcie node + unaligned reg rejected. */
    struct tree t5 = {0};
    put_u64_le(dart_reg + 0, 0x11001000ULL); /* not 16 KiB aligned */
    put_u64_le(dart_reg + 8, 0x4000ULL);
    node(&t5, 1, 2);
    prop(&t5, "name", "device-tree", sizeof("device-tree"));
    chosen_node(&t5, 0x6041u);
    node(&t5, 2, 2);
    prop(&t5, "name", "arm-io", sizeof("arm-io"));
    prop(&t5, "ranges", ranges, sizeof(ranges));
    node(&t5, 1, 1);
    prop(&t5, "name", "apcie0", sizeof("apcie0"));
    node(&t5, 1, 1);
    prop(&t5, "name", "pci-bridge1", sizeof("pci-bridge1"));
    node(&t5, 2, 0);
    prop(&t5, "name", "sdxc", sizeof("sdxc"));
    prop_u32(&t5, "iommu-parent", 0x55u);
    node(&t5, 4, 0);
    prop(&t5, "name", "dart-apcie1", sizeof("dart-apcie1"));
    prop(&t5, "compatible", "dart,t8110", sizeof("dart,t8110"));
    prop(&t5, "reg", dart_reg, sizeof(dart_reg));
    prop_u32(&t5, "AAPL,phandle", 0x55u);

    assert(AppleAdtQuerySdxcDart(t5.bytes, t5.length, &info) == 0);
    assert(info.Found == 0u && info.DartPa == 0ULL);

    puts("ADT SDXC DART discovery: 5/5 cases passed");
}

/*
 * Failure modes verified for Glass#302 (large T6041/T6050/T6051 ADTs & walker bounds):
 *   FM-302-1: T6041 (M4 Max / J616c) live ADT requires 0x9c4c0 bytes (0xA0000 aligned).
 *             The old 0x98000 APPLE_ADT_MAP_BYTES_LARGE window truncated late nodes.
 *   FM-302-2: Large synthetic 0x9c4c0+ ADTs for T6041 (0x6041), T6050 (0x6050), and
 *             T6051 (0x6051) with dart-apcie1 placed past 0x98000 must resolve cleanly
 *             within AppleAdtMapBytesForChip(chipId) while staying <= 0xB8000 EL2 max.
 *   FM-302-3: Unrelated trailing subtree truncation after an intact pcie-sdreader and
 *             dart-apcie1 must succeed via early-stop, whereas truncation inside
 *             pcie-sdreader, dart-apcie1, or mapper-apcie1 must fail closed with zero
 *             out-of-bounds reads (verified under ASan/UBSan).
 */
struct dyn_tree {
    uint8_t *bytes;
    uint32_t length;
    uint32_t cap;
};

static void dyn_u32(struct dyn_tree *t, uint32_t value)
{
    assert(t->length + 4u <= t->cap);
    for (unsigned int i = 0; i < 4; ++i)
        t->bytes[t->length++] = (uint8_t)(value >> (i * 8));
}

static void dyn_node(struct dyn_tree *t, uint32_t props, uint32_t children)
{
    dyn_u32(t, props);
    dyn_u32(t, children);
}

static void dyn_prop(struct dyn_tree *t, const char *name, const void *data, uint32_t size)
{
    uint32_t aligned = (size + 3u) & ~3u;
    assert(t->length + 36u + aligned <= t->cap);
    memset(t->bytes + t->length, 0, 32u);
    memcpy(t->bytes + t->length, name, strlen(name));
    t->length += 32u;
    dyn_u32(t, size);
    if (size > 0u) {
        if (data != NULL)
            memcpy(t->bytes + t->length, data, size);
        else
            memset(t->bytes + t->length, 0, size);
    }
    if (aligned > size)
        memset(t->bytes + t->length + size, 0, aligned - size);
    t->length += aligned;
}

static void dyn_prop_u32(struct dyn_tree *t, const char *name, uint32_t value)
{
    uint8_t raw[4] = {
        (uint8_t)value, (uint8_t)(value >> 8),
        (uint8_t)(value >> 16), (uint8_t)(value >> 24),
    };
    dyn_prop(t, name, raw, sizeof(raw));
}

static void verify_large_adt_sdxc_dart_and_truncation(void)
{
    static const uint32_t kLargeChips[] = { 0x6041u, 0x6050u, 0x6051u };
    const uint32_t kCap = APPLE_ADT_MAP_BYTES_EL2_MAX;
    uint8_t *buf = (uint8_t *)calloc(1u, kCap);
    uint8_t ranges[24];
    uint8_t dart_reg[16];
    APPLE_ADT_SDXC_DART_INFO info;

    assert(buf != NULL);
    put_u64_le(ranges + 0, 0x0ULL);
    put_u64_le(ranges + 8, 0x400000000ULL);
    put_u64_le(ranges + 16, 0x200000000ULL);
    put_u64_le(dart_reg + 0, 0x11000000ULL);
    put_u64_le(dart_reg + 8, 0x4000ULL);

    /*
     * Case 1 (FM-302-1 & FM-302-2): Synthetic >= 0x9c4c0 byte ADT for T6041,
     * T6050, and T6051 where dart-apcie1 lies beyond the old 0x98000 window.
     */
    for (size_t i = 0; i < sizeof(kLargeChips) / sizeof(kLargeChips[0]); ++i) {
        uint32_t chip = kLargeChips[i];
        uint32_t chip_map = AppleAdtMapBytesForChip(chip);
        struct dyn_tree t = { buf, 0u, kCap };
        uint32_t ep_off, dart_off, mapper_off;

        memset(buf, 0, kCap);
        assert(chip_map >= 0xA0000u);
        assert(chip_map <= APPLE_ADT_MAP_BYTES_EL2_MAX);

        /* root: /chosen + /arm-io + /product (trailing sibling after arm-io) */
        dyn_node(&t, 1u, 3u);
        dyn_prop(&t, "name", "device-tree", sizeof("device-tree"));

        /* /chosen */
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "chosen", sizeof("chosen"));
        dyn_prop_u32(&t, "chip-id", chip);

        /* /arm-io: pad0 (pushes dart past 0x98000), apcie0, dart-apcie1, pad_tail */
        dyn_node(&t, 2u, 4u);
        dyn_prop(&t, "name", "arm-io", sizeof("arm-io"));
        dyn_prop(&t, "ranges", ranges, sizeof(ranges));

        /* Large filler sibling (~0x98400 bytes) placing SDXC + DART past 0x98000. */
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "pad-before-sdxc", sizeof("pad-before-sdxc"));
        dyn_prop(&t, "blob", NULL, 0x98400u);

        /* /arm-io/apcie0/pci-bridge1/pcie-sdreader */
        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "apcie0", sizeof("apcie0"));
        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        ep_off = t.length;
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        dyn_prop_u32(&t, "iommu-parent", 0x99u);

        /* /arm-io/dart-apcie1/mapper-apcie1 past 0x98000 */
        dart_off = t.length;
        assert(dart_off > 0x98000u);
        dyn_node(&t, 4u, 1u);
        dyn_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        dyn_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        dyn_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        dyn_prop_u32(&t, "AAPL,phandle", 0x98u);
        mapper_off = t.length;
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        dyn_prop_u32(&t, "AAPL,phandle", 0x99u);

        /* Trailing sibling inside /arm-io + trailing /product pushing total >= 0x9c4c0 */
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "pad-after-dart", sizeof("pad-after-dart"));
        dyn_prop(&t, "blob", NULL, 0x3800u);

        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "product", sizeof("product"));
        dyn_prop(&t, "blob", NULL, 0x1000u);

        assert(t.length >= 0x9c4c0u);
        assert(t.length <= chip_map);

        /* Exact chip map window (and exact tree length) must find dart-apcie1 cleanly. */
        assert(AppleAdtQuerySdxcDart(buf, chip_map, &info) == 1);
        assert(info.Found == 1u);
        assert(info.IsT8110 == 1u);
        assert(info.IommuPhandle == 0x99u);
        assert(info.DartPa == 0x411000000ULL);
        assert(info.DartSize == 0x4000ULL);

        assert(AppleAdtQuerySdxcDart(buf, t.length, &info) == 1);
        assert(info.DartPa == 0x411000000ULL);

        /* Old 0x98000 window fails closed with zero OOB reads (dart lies past 0x98000). */
        assert(AppleAdtQuerySdxcDart(buf, 0x98000u, &info) == 0);
        assert(info.Found == 0u && info.DartPa == 0ULL);

        /* Truncation inside pcie-sdreader, dart-apcie1, or mapper-apcie1 fails closed. */
        assert(AppleAdtQuerySdxcDart(buf, ep_off + 16u, &info) == 0);
        assert(info.Found == 0u);
        assert(AppleAdtQuerySdxcDart(buf, dart_off + 16u, &info) == 0);
        assert(info.Found == 0u);
        assert(AppleAdtQuerySdxcDart(buf, mapper_off + 16u, &info) == 0);
        assert(info.Found == 0u);
    }

    /*
     * Case 2 (FM-302-3): Intact pcie-sdreader + dart-apcie1 early in the tree,
     * followed by a valid next sibling (triggering clean commit + early-stop)
     * and an unrelated trailing subtree truncated past the mapped prefix.
     */
    {
        struct dyn_tree t = { buf, 0u, kCap };
        uint32_t after_sentinel_off;

        memset(buf, 0, kCap);
        dyn_node(&t, 1u, 3u);
        dyn_prop(&t, "name", "device-tree", sizeof("device-tree"));
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "chosen", sizeof("chosen"));
        dyn_prop_u32(&t, "chip-id", 0x6041u);

        dyn_node(&t, 2u, 3u);
        dyn_prop(&t, "name", "arm-io", sizeof("arm-io"));
        dyn_prop(&t, "ranges", ranges, sizeof(ranges));

        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "apcie0", sizeof("apcie0"));
        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        dyn_prop_u32(&t, "iommu-parent", 0x99u);

        dyn_node(&t, 4u, 1u);
        dyn_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        dyn_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        dyn_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        dyn_prop_u32(&t, "AAPL,phandle", 0x98u);
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        dyn_prop_u32(&t, "AAPL,phandle", 0x99u);

        /* Intact sibling after dart-apcie1 commits the match cleanly. */
        dyn_node(&t, 1u, 0u);
        dyn_prop(&t, "name", "usb-drd0", sizeof("usb-drd0"));
        after_sentinel_off = t.length;

        /* Large trailing /product node that gets truncated mid-blob at 0x98000. */
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "product", sizeof("product"));
        dyn_prop(&t, "blob", NULL, 0x9c4c0u);

        /* Exact-sized heap copy truncated at 0x98000 so ASan catches any OOB read. */
        uint8_t *trunc = (uint8_t *)malloc(0x98000u);
        assert(trunc != NULL);
        assert(after_sentinel_off < 0x98000u);
        memcpy(trunc, buf, 0x98000u);
        assert(AppleAdtQuerySdxcDart(trunc, 0x98000u, &info) == 1);
        assert(info.Found == 1u);
        assert(info.IsT8110 == 1u);
        assert(info.DartPa == 0x411000000ULL);
        assert(info.DartSize == 0x4000ULL);
        free(trunc);
    }

    /*
     * Case 3 (FM-302-3): dart-apcie1 is the LAST child of /arm-io, committed
     * when entering the next depth-1 sibling (/product), followed by truncation.
     */
    {
        struct dyn_tree t = { buf, 0u, kCap };
        uint32_t trunc_len;

        memset(buf, 0, kCap);
        dyn_node(&t, 1u, 4u);
        dyn_prop(&t, "name", "device-tree", sizeof("device-tree"));
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "chosen", sizeof("chosen"));
        dyn_prop_u32(&t, "chip-id", 0x6041u);

        dyn_node(&t, 2u, 2u);
        dyn_prop(&t, "name", "arm-io", sizeof("arm-io"));
        dyn_prop(&t, "ranges", ranges, sizeof(ranges));

        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "apcie0", sizeof("apcie0"));
        dyn_node(&t, 1u, 1u);
        dyn_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        dyn_prop_u32(&t, "iommu-parent", 0x99u);

        dyn_node(&t, 4u, 1u);
        dyn_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        dyn_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        dyn_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        dyn_prop_u32(&t, "AAPL,phandle", 0x98u);
        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        dyn_prop_u32(&t, "AAPL,phandle", 0x99u);

        /* Depth-1 sibling commits dart-apcie1 cleanly before truncated trailing node. */
        dyn_node(&t, 1u, 0u);
        dyn_prop(&t, "name", "product", sizeof("product"));
        trunc_len = t.length + 12u;

        dyn_node(&t, 2u, 0u);
        dyn_prop(&t, "name", "defaults", sizeof("defaults"));
        dyn_prop(&t, "blob", NULL, 0x2000u);

        uint8_t *trunc = (uint8_t *)malloc(trunc_len);
        assert(trunc != NULL);
        memcpy(trunc, buf, trunc_len);
        assert(AppleAdtQuerySdxcDart(trunc, trunc_len, &info) == 1);
        assert(info.Found == 1u && info.DartPa == 0x411000000ULL);
        free(trunc);
    }

    free(buf);
    puts("ADT large T6041/T6050/T6051 SDXC DART & truncation bounds: PASS");
}

static void verify_gpu_profile_selection(void)
{
    /* FM-ADT1: T6051 (M5 Max: j714c/j716c/j775c) via /chosen/chip-id = 0x6051 -> 19u (AGXW_PROFILE_T6050_C) */
    {
        struct tree t = {0};
        APPLE_ADT_GPU_IDENTITY id;
        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x6051u);
        node(&t, 2, 1);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        prop(&t, "compatible", "arm-io,t6051", sizeof("arm-io,t6051"));
        node(&t, 1, 0);
        prop(&t, "name", "sgx", sizeof("sgx"));

        assert(AppleAdtQueryGpuIdentity(t.bytes, t.length, &id) == 1);
        assert(id.ChipId == 0x6051u);
        assert(AppleAdtSelectAgxwProfileId(&id) == 19u);
    }

    /* FM-ADT2: T6051 detected only via /arm-io/compatible ("arm-io,t6051") with no /chosen/chip-id */
    {
        struct tree t = {0};
        APPLE_ADT_GPU_IDENTITY id;
        node(&t, 1, 1);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        node(&t, 2, 1);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        prop(&t, "compatible", "arm-io,t6051", sizeof("arm-io,t6051"));
        node(&t, 1, 0);
        prop(&t, "name", "sgx", sizeof("sgx"));

        assert(AppleAdtQueryGpuIdentity(t.bytes, t.length, &id) == 1);
        assert(id.ChipId == 0x6051u);
        assert(AppleAdtSelectAgxwProfileId(&id) == 19u);
    }

    /* FM-ADT3: T6051 with gpu,t6051c / perf-state-table-count = 4 */
    {
        struct tree t = {0};
        APPLE_ADT_GPU_IDENTITY id;
        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x6051u);
        node(&t, 2, 1);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        prop(&t, "compatible", "arm-io,t6051", sizeof("arm-io,t6051"));
        node(&t, 3, 0);
        prop(&t, "name", "sgx", sizeof("sgx"));
        prop(&t, "compatible", "gpu,t6051c", sizeof("gpu,t6051c"));
        prop_u32(&t, "perf-state-table-count", 4u);

        assert(AppleAdtQueryGpuIdentity(t.bytes, t.length, &id) == 1);
        assert(id.ChipId == 0x6051u);
        assert(id.T6050Variant == (uint32_t)'C');
        assert(AppleAdtSelectAgxwProfileId(&id) == 19u);
    }

    /* FM-ADT4: T6050 S/C/D, T8142 J813/J704, T6032 refusal, and NULL/unknown */
    {
        APPLE_ADT_GPU_IDENTITY id;
        memset(&id, 0, sizeof(id));
        id.ChipId = 0x6050u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 18u);
        id.T6050Variant = (uint32_t)'C';
        assert(AppleAdtSelectAgxwProfileId(&id) == 19u);
        id.T6050Variant = (uint32_t)'D';
        assert(AppleAdtSelectAgxwProfileId(&id) == 20u);

        memset(&id, 0, sizeof(id));
        id.ChipId = 0x6051u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 19u);

        memset(&id, 0, sizeof(id));
        id.ChipId = 0x8142u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 1u);
        id.BoardIdValid = 1u;
        id.BoardId = 0x22u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 17u);

        memset(&id, 0, sizeof(id));
        id.ChipId = 0x6032u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 0u);
        id.ChipId = 0x9999u;
        assert(AppleAdtSelectAgxwProfileId(&id) == 0u);
        assert(AppleAdtSelectAgxwProfileId(NULL) == 0u);
    }
    puts("ADT GPU profile selection (incl. T6051 M5 Max): 4/4 cases passed");
}

static void put_u32_le(uint8_t *dst, uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i)
        dst[i] = (uint8_t)(value >> (i * 8));
}

static void verify_n1_reset_discovery(void)
{
    APPLE_ADT_N1_RESET_INFO info;
    uint8_t pkw4[16];
    uint8_t pkw8[20];

    /* Case 1: T8142 (J813/J815) pKW4('gP13', 0x00800000) under /arm-io/apcie/pci-bridge0 */
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x42u);
        put_u32_le(pkw4 + 4, 0x704b5734u); /* 'pKW4' */
        put_u32_le(pkw4 + 8, 0x67503133u); /* 'gP13' */
        put_u32_le(pkw4 + 12, 0x00800000u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8142u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x42u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 1);
        assert(info.Valid == 1u && info.Is64 == 0u);
        assert(info.Provider == 0x42u && info.Key == 0x67503133u);
        assert(info.Lo == 0x00800000u && info.Hi == 0u);
    }

    /* Case 2: T6050/T6051 non-J813 key pKW4('gP19', 0x01000000) under /arm-io/apcie0/pci-bridge0 */
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x77u);
        put_u32_le(pkw4 + 4, 0x704b5734u); /* 'pKW4' */
        put_u32_le(pkw4 + 8, 0x67503139u); /* 'gP19' */
        put_u32_le(pkw4 + 12, 0x01000000u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x6050u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie0", sizeof("apcie0"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x77u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 1);
        assert(info.Valid == 1u && info.Is64 == 0u);
        assert(info.Provider == 0x77u && info.Key == 0x67503139u);
        assert(info.Lo == 0x01000000u && info.Hi == 0u);
    }

    /* Case 3: T8152 (M6) pKW8('pcIO', 0x00800000, 0x00130000) under /arm-io/apcie/pci-bridge0 */
    {
        struct tree t = {0};
        put_u32_le(pkw8 + 0, 0x91u);
        put_u32_le(pkw8 + 4, 0x704b5738u); /* 'pKW8' */
        put_u32_le(pkw8 + 8, 0x7063494fu); /* 'pcIO' */
        put_u32_le(pkw8 + 12, 0x00800000u);
        put_u32_le(pkw8 + 16, 0x00130000u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8152u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw8, sizeof(pkw8));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x91u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 1);
        assert(info.Valid == 1u && info.Is64 == 1u);
        assert(info.Provider == 0x91u && info.Key == 0x7063494fu);
        assert(info.Lo == 0x00800000u && info.Hi == 0x00130000u);
    }

    /* Case 4: Phandle mismatch (non-smc-pmu provider) fails closed */
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x99u);
        put_u32_le(pkw4 + 4, 0x704b5734u);
        put_u32_le(pkw4 + 8, 0x67503133u);
        put_u32_le(pkw4 + 12, 0x00800000u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8142u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x42u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 0);
        assert(info.Valid == 0u);
    }

    /* Case 5: GPIO fourcc / bad Lo bit 0 / non-printable key / missing function-reset fail closed */
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x42u);
        put_u32_le(pkw4 + 4, 0x4750494fu); /* 'GPIO' */
        put_u32_le(pkw4 + 8, 192u);
        put_u32_le(pkw4 + 12, 0u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8142u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x42u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 0);
        assert(info.Valid == 0u);
    }
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x42u);
        put_u32_le(pkw4 + 4, 0x704b5734u);
        put_u32_le(pkw4 + 8, 0x67503133u);
        put_u32_le(pkw4 + 12, 0x00800001u); /* bit 0 already set -> cannot pulse 0->1 */

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8142u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x42u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 0);
        assert(info.Valid == 0u);
    }
    {
        struct tree t = {0};
        put_u32_le(pkw4 + 0, 0x42u);
        put_u32_le(pkw4 + 4, 0x704b5734u);
        put_u32_le(pkw4 + 8, 0x00503133u); /* NUL byte in key */
        put_u32_le(pkw4 + 12, 0x00800000u);

        node(&t, 1, 2);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        chosen_node(&t, 0x8142u);
        node(&t, 1, 2);
        prop(&t, "name", "arm-io", sizeof("arm-io"));
        node(&t, 1, 1);
        prop(&t, "name", "apcie", sizeof("apcie"));
        node(&t, 2, 0);
        prop(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        prop(&t, "function-reset", pkw4, sizeof(pkw4));
        node(&t, 1, 1);
        prop(&t, "name", "smc", sizeof("smc"));
        node(&t, 1, 1);
        prop(&t, "name", "iop-smc-nub", sizeof("iop-smc-nub"));
        node(&t, 2, 0);
        prop(&t, "name", "smc-pmu", sizeof("smc-pmu"));
        prop_u32(&t, "AAPL,phandle", 0x42u);

        assert(AppleAdtQueryN1Reset(t.bytes, t.length, &info) == 0);
        assert(info.Valid == 0u);
        assert(AppleAdtQueryN1Reset(NULL, 128u, &info) == 0);
        assert(AppleAdtQueryN1Reset(t.bytes, 4u, &info) == 0);
        assert(AppleAdtQueryN1Reset(t.bytes, t.length, NULL) == 0);
    }

    puts("ADT dynamic N1 function-reset discovery: 7/7 cases passed");
}

static int noop_cb(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    (void)path;
    (void)pathLen;
    (void)depth;
    (void)propName;
    (void)propVal;
    (void)propSize;
    (void)propRawSize;
    (void)userCtx;
    return 1;
}

static void verify_walk_bounds_and_negative_controls(void)
{
    uint8_t small[256];
    memset(small, 0, sizeof(small));

    /* NULL / undersized / NULL callback rejected cleanly. */
    assert(AppleAdtWalkProps(NULL, 64u, noop_cb, NULL) == 0);
    assert(AppleAdtWalkProps(small, 0u, noop_cb, NULL) == 0);
    assert(AppleAdtWalkProps(small, 7u, noop_cb, NULL) == 0);
    assert(AppleAdtWalkProps(small, 64u, NULL, NULL) == 0);

    /* Excessive nProps (> 512) and nChildren (> 512) rejected cleanly. */
    {
        struct tree t = {0};
        node(&t, 513u, 0u);
        assert(AppleAdtWalkProps(t.bytes, sizeof(t.bytes), noop_cb, NULL) == 0);

        memset(&t, 0, sizeof(t));
        node(&t, 1u, 513u);
        prop(&t, "name", "device-tree", sizeof("device-tree"));
        assert(AppleAdtWalkProps(t.bytes, sizeof(t.bytes), noop_cb, NULL) == 0);
    }

    /* Non-device-tree root node rejected. */
    {
        struct tree t = {0};
        node(&t, 1u, 0u);
        prop(&t, "name", "not-root", sizeof("not-root"));
        assert(AppleAdtWalkProps(t.bytes, t.length, noop_cb, NULL) == 0);
    }

    /* Excessive nesting depth (>= APPLE_ADT_MAX_DEPTH) rejected cleanly. */
    {
        struct tree t = {0};
        for (uint32_t d = 0u; d <= APPLE_ADT_MAX_DEPTH; ++d) {
            node(&t, 1u, d < APPLE_ADT_MAX_DEPTH ? 1u : 0u);
            prop(&t, "name", d == 0u ? "device-tree" : "n",
                 d == 0u ? (uint32_t)sizeof("device-tree") : 2u);
        }
        assert(AppleAdtWalkProps(t.bytes, t.length, noop_cb, NULL) == 0);
    }

    /*
     * Crafted property length 0x7fffffff / 0xffffffff (pAligned = 0x80000000)
     * with both small and near-UINT32_MAX buffer size bounds must fail closed
     * without 32-bit addition wraparound or OOB reads.
     */
    {
        struct tree t = {0};
        node(&t, 1u, 0u);
        memcpy(t.bytes + t.length, "name", 4u);
        t.length += 32u;
        u32(&t, 0x7fffffffu);
        assert(AppleAdtWalkProps(t.bytes, t.length, noop_cb, NULL) == 0);
        assert(AppleAdtWalkProps(t.bytes, 0x80000010u, noop_cb, NULL) == 0);

        /* High bit 31 set (0xffffffff -> masked to 0x7fffffff, pAligned = 0x80000000). */
        t.length -= 4u;
        u32(&t, 0xffffffffu);
        assert(AppleAdtWalkProps(t.bytes, t.length, noop_cb, NULL) == 0);
        assert(AppleAdtWalkProps(t.bytes, 0x80000010u, noop_cb, NULL) == 0);
    }

    /* Unknown chips fall back to APPLE_ADT_MAP_BYTES_DEFAULT. */
    assert(AppleAdtMapBytesForChip(0u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x1234u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0xFFFFu) == APPLE_ADT_MAP_BYTES_DEFAULT);

    puts("ADT walker bounds & negative controls: PASS");
}

int main(void)
{
    static const char list[] = "other\0arm-io,t8112";
    static const char both[] = "arm-io,t8112\0arm-io,t8142";
    static const char t8152[] = "arm-io,t8152";
    static const char t6052[] = "arm-io,t6052";
    static const char t6051[] = "arm-io,t6051";
    static const char t6051_extra[] = "arm-io,t6051-extra";
    static const char longer[] = "arm-io,t8112-extra";
    static const char unknown[] = "arm-io,unknown";
    assert(detect("arm-io", "compatible", list, sizeof(list), 0, 0, 0) == 0x8112);
    assert(detect("arm-io", "compatible", both, sizeof(both), 0, 0, 0) == 0x8142);
    assert(detect("arm-io", "compatible", t8152, sizeof(t8152), 0, 0, 0) == 0x8152);
    assert(detect("arm-io", "compatible", t6052, sizeof(t6052), 0, 0, 0) == 0x6052);
    assert(detect("arm-io", "compatible", t6051, sizeof(t6051), 0, 0, 0) == 0x6051);
    assert(detect("arm-io", "compatible", t6051_extra, sizeof(t6051_extra), 0, 0, 0) == 0);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0x8103, 1, 0) == 0x8103);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0x8103, 0, 0) == 0x8103);
    assert(detect("arm-io", "compatible", list, sizeof(list), 1, 0, 0) == 0x8112);
    assert(detect("arm-io", "compatible", unknown, sizeof(unknown), 0, 0, 0) == 0);
    assert(detect("arm-io", "compatible", list, sizeof(list), 0, 0, 1) == 0x8112);
    assert(detect("arm-io", "compatible", longer, sizeof(longer), 0, 0, 0) == 0);
    assert(detect("arm-io", "name-extra", list, sizeof(list), 0, 0, 0) == 0);
    assert(detect("other", "compatible", list, sizeof(list), 0, 0, 0) == 0);
    puts("ADT chip detection: 13/13 cases passed");

    /* The whole tree has to fit in the window a driver maps, or the walk fails at its end. J815: 0x7c290. */
    assert(AppleAdtMapBytesForChip(0x8142u) >= 0x7c290u);
    verify_magsafe_hpm5_discovery();
    verify_usb_drd_dwc3_discovery();
    verify_t8152_ane_mmio_discovery();
    verify_sdxc_dart_discovery();
    verify_large_adt_sdxc_dart_and_truncation();
    verify_gpu_profile_selection();
    verify_n1_reset_discovery();
    verify_walk_bounds_and_negative_controls();
    assert(AppleAdtMapBytesForChip(0x8103u) == APPLE_ADT_MAP_BYTES_M1);
    assert(AppleAdtMapBytesForChip(0x6000u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x6001u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8112u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x6020u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x6021u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8122u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8140u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8132u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6030u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6031u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6034u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6040u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6041u) == APPLE_ADT_MAP_BYTES_LARGE);
    /* Real J616c (T6041 M4 Max) live ADT needs 0x9c4c0 bytes (0xA0000 devtree_size). */
    assert(APPLE_ADT_MAP_BYTES_LARGE == 0xB0000u);
    assert(AppleAdtMapBytesForChip(0x6041u) >= 0xA0000u);
    assert(AppleAdtMapBytesForChip(0x6041u) > 0x9c4c0u);
    assert(AppleAdtMapBytesForChip(0x8142u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8142u) > 0x7C290u);
    /* Real J873 (T8152 M6) live ADT is 0xB48D4 bytes: needs full 0xB8000 EL2 window. */
    assert(AppleAdtMapBytesForChip(0x8152u) == APPLE_ADT_MAP_BYTES_EL2_MAX);
    assert(AppleAdtMapBytesForChip(0x8152u) >= 0xB48D4u);
    assert(AppleAdtMapBytesForChip(0x6050u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x6051u) == APPLE_ADT_MAP_BYTES_T6050);
    /* P0-27: Dual-die Ultra SoCs get full Aura-backed EL2 window (0xB8000),
     * never silently truncated to 0x7C000 and never exceeding ADT_EL2_WINDOW_SIZE. */
    {
        static const uint32_t kUltraChips[] = { 0x6002u, 0x6022u, 0x6032u, 0x6052u };
        static const uint32_t kAllChips[] = {
            0x8103u, 0x6000u, 0x6001u, 0x6002u,
            0x8112u, 0x6020u, 0x6021u, 0x6022u,
            0x8122u, 0x6030u, 0x6031u, 0x6034u, 0x6032u,
            0x8132u, 0x6040u, 0x6041u,
            0x8140u, 0x8142u, 0x6050u, 0x6051u, 0x6052u,
            0x8152u, 0x0000u, 0xFFFFu,
        };
        for (size_t i = 0; i < sizeof(kUltraChips) / sizeof(kUltraChips[0]); ++i) {
            uint32_t bytes = AppleAdtMapBytesForChip(kUltraChips[i]);
            assert(bytes == APPLE_ADT_MAP_BYTES_ULTRA);
            assert(bytes > APPLE_ADT_MAP_BYTES_LARGE);
            assert(bytes <= APPLE_ADT_MAP_BYTES_EL2_MAX);
        }
        for (size_t i = 0; i < sizeof(kAllChips) / sizeof(kAllChips[0]); ++i) {
            uint32_t bytes = AppleAdtMapBytesForChip(kAllChips[i]);
            assert(bytes >= APPLE_ADT_MAP_BYTES_M1);
            assert(bytes <= APPLE_ADT_MAP_BYTES_EL2_MAX);
            assert((bytes & 0x3FFFu) == 0u);
        }
    }
    /* Dynamic Aura EL2 ADT window query validation (AURAFBCT op 3/4, P0-27). */
    {
        uint64_t pa = 0ULL;
        uint32_t sz = 0u;

        /* Capability bit checks: reject 0, SMCCC -1, missing VALID, missing BIT(6), reserved bits. */
        assert(!AppleAdtAuraCapsHaveAdtInfo(0ULL));
        assert(!AppleAdtAuraCapsHaveAdtInfo(UINT64_MAX));
        assert(!AppleAdtAuraCapsHaveAdtInfo(HV_AURA_CAP_ADT_INFO));
        assert(!AppleAdtAuraCapsHaveAdtInfo(APPLE_ADT_AURA_CAP_VALID));
        assert(!AppleAdtAuraCapsHaveAdtInfo(
            APPLE_ADT_AURA_CAP_VALID | (UINT64_C(1) << 32) | HV_AURA_CAP_ADT_INFO));
        assert(AppleAdtAuraCapsHaveAdtInfo(
            APPLE_ADT_AURA_CAP_VALID | HV_AURA_CAP_ADT_INFO));

        /* Valid 42-bit compact tree (padded window > exact adt_size): returns exact adt_size. */
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT,
            0x64000ULL,
            0xB8000ULL,
            3ULL /* 42-bit PARange */,
            &pa, &sz) == 1);
        assert(pa == APPLE_ADT_AURA_EL2_PA_42BIT);
        assert(sz == 0x64000u);

        /* Valid 36-bit M1/M2 tree. */
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_36BIT,
            0x60000ULL,
            0xB8000ULL,
            1ULL /* 36-bit PARange */,
            &pa, &sz) == 1);
        assert(pa == APPLE_ADT_AURA_EL2_PA_36BIT);
        assert(sz == 0x60000u);

        /* Valid oversized future/Ultra ADT > 0xB8000 (1 MiB): accepted cleanly up to 2 MiB. */
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT,
            0x100000ULL,
            0x100000ULL,
            3ULL,
            &pa, &sz) == 1);
        assert(pa == APPLE_ADT_AURA_EL2_PA_42BIT);
        assert(sz == 0x100000u);

        /* Unmapped response (VALID without bit 0), SMCCC -1, reserved bits. */
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID, 0ULL, 0ULL, 0ULL, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            UINT64_MAX, APPLE_ADT_AURA_EL2_PA_42BIT, 0x60000ULL, 0xB8000ULL, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | (UINT64_C(1) << 40) | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT, 0x60000ULL, 0xB8000ULL, 3ULL, &pa, &sz) == 0);

        /* Reject bad alignment, out-of-PARange PA, zero/oversized/inconsistent sizes. */
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT + 0x1000ULL, 0x60000ULL, 0xB8000ULL, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT, 0x60000ULL, 0xB8000ULL, 1ULL /* 36-bit PARange */, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT, 0ULL, 0xB8000ULL, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT, 0x204000ULL, 0x204000ULL, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            APPLE_ADT_AURA_EL2_PA_42BIT, 0xC0000ULL, 0xB8000ULL /* window < size */, 3ULL, &pa, &sz) == 0);
        assert(AppleAdtValidateAuraQueryResult(
            APPLE_ADT_AURA_CAP_VALID | 1ULL,
            (UINT64_C(1) << 36) - 0x4000ULL, 0x8000ULL, 0x8000ULL, 1ULL /* overflows PARange */, &pa, &sz) == 0);
        assert(pa == 0ULL && sz == 0u);
    }
    puts("ADT map size selection (incl. Ultra SoCs, EL2 ceiling & Aura QUERY_ADT): passed");
}
