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

struct big_tree {
    uint8_t *bytes;
    uint32_t length;
    uint32_t capacity;
};

static void big_init(struct big_tree *t, uint32_t capacity)
{
    t->bytes = (uint8_t *)calloc(1u, capacity);
    assert(t->bytes != NULL);
    t->length = 0u;
    t->capacity = capacity;
}

static void big_free(struct big_tree *t)
{
    free(t->bytes);
    t->bytes = NULL;
    t->length = 0u;
    t->capacity = 0u;
}

static void big_u32(struct big_tree *t, uint32_t value)
{
    assert(t->capacity - t->length >= 4u);
    for (unsigned int i = 0u; i < 4u; ++i)
        t->bytes[t->length++] = (uint8_t)(value >> (i * 8u));
}

static void big_node(struct big_tree *t, uint32_t properties, uint32_t children)
{
    big_u32(t, properties);
    big_u32(t, children);
}

static void big_prop(struct big_tree *t, const char *name, const void *data, uint32_t size)
{
    uint32_t aligned = (size + 3u) & ~3u;
    assert(t->capacity - t->length >= 36u + aligned);
    memset(t->bytes + t->length, 0, 32u);
    memcpy(t->bytes + t->length, name, strlen(name));
    t->length += 32u;
    big_u32(t, size);
    if (size > 0u) {
        if (data != NULL)
            memcpy(t->bytes + t->length, data, size);
        else
            memset(t->bytes + t->length, 0xA5, size);
    }
    t->length += aligned;
}

static void big_prop_u32(struct big_tree *t, const char *name, uint32_t value)
{
    uint8_t raw[4] = {
        (uint8_t)value, (uint8_t)(value >> 8u),
        (uint8_t)(value >> 16u), (uint8_t)(value >> 24u),
    };
    big_prop(t, name, raw, sizeof(raw));
}

static void big_chosen(struct big_tree *t, uint32_t chip_id)
{
    big_node(t, 2u, 0u);
    big_prop(t, "name", "chosen", sizeof("chosen"));
    big_prop_u32(t, "chip-id", chip_id);
}

static void big_pad_node(struct big_tree *t, const char *node_name, uint32_t target_end)
{
    /* Node header (8) + "name" prop (36 + aligned name) + "blob" prop (36 + payload). */
    uint32_t name_len = (uint32_t)strlen(node_name) + 1u;
    uint32_t overhead = 8u + 36u + ((name_len + 3u) & ~3u) + 36u;
    assert(target_end >= t->length + overhead);
    uint32_t payload = target_end - t->length - overhead;
    assert((payload & 3u) == 0u);
    big_node(t, 2u, 0u);
    big_prop(t, "name", node_name, name_len);
    big_prop(t, "blob", NULL, payload);
    assert(t->length == target_end);
}

static void verify_large_adt_sdxc_dart(void)
{
    APPLE_ADT_SDXC_DART_INFO info;
    uint8_t ranges[24];
    uint8_t dart_reg[16];

    /*
     * Case 1 (Glass#302): J616c / T6041 live ADT is 0x9c4c0 bytes
     * (devtree_size = 0xA0000). Place dart-apcie1 past 0x98000 and pad the
     * serialized tree to exact 0x9c4c0 bytes.
     */
    {
        uint32_t map_bytes = AppleAdtMapBytesForChip(0x6041u);
        uint32_t cap = map_bytes > 0xA0000u ? map_bytes : 0xA0000u;
        struct big_tree t;
        big_init(&t, cap);

        put_u64_le(ranges + 0, 0x0ULL);
        put_u64_le(ranges + 8, 0x400000000ULL);
        put_u64_le(ranges + 16, 0x200000000ULL);
        put_u64_le(dart_reg + 0, 0x11000000ULL);
        put_u64_le(dart_reg + 8, 0x4000ULL);

        big_node(&t, 1u, 2u);
        big_prop(&t, "name", "device-tree", sizeof("device-tree"));
        big_chosen(&t, 0x6041u);

        big_node(&t, 3u, 4u);
        big_prop(&t, "name", "arm-io", sizeof("arm-io"));
        big_prop(&t, "compatible", "arm-io,t6041", sizeof("arm-io,t6041"));
        big_prop(&t, "ranges", ranges, sizeof(ranges));

        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "apcie0", sizeof("apcie0"));
        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        big_prop_u32(&t, "iommu-parent", 0x99u);

        /* Push dart-apcie1 past the old 0x98000 boundary. */
        big_pad_node(&t, "pad-before-dart", 0x98100u);

        big_node(&t, 4u, 1u);
        big_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        big_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        big_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        big_prop_u32(&t, "AAPL,phandle", 0x98u);
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        big_prop_u32(&t, "AAPL,phandle", 0x99u);

        /* Finish serialized tree at exact 0x9c4c0 bytes (J616c measurement). */
        big_pad_node(&t, "pad-tail", 0x9c4c0u);

        /* Negative control: truncated 0x98000 window and 4-byte-short 0x9c4bc fail closed. */
        assert(AppleAdtQuerySdxcDart(t.bytes, 0x98000u, &info) == 0);
        assert(info.Found == 0u && info.DartPa == 0ULL);
        assert(AppleAdtQuerySdxcDart(t.bytes, 0x9c4bcu, &info) == 0);
        assert(info.Found == 0u && info.DartPa == 0ULL);

        /* Exact serialized size and devtree_size (0xA0000) succeed. */
        assert(AppleAdtQuerySdxcDart(t.bytes, 0x9c4c0u, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 1u && info.DartPa == 0x411000000ULL && info.DartSize == 0x4000ULL);
        assert(AppleAdtQuerySdxcDart(t.bytes, 0xA0000u, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 1u && info.DartPa == 0x411000000ULL && info.DartSize == 0x4000ULL);

        /* Chip-selected window for T6041 (0x6041) MUST succeed. */
        assert(map_bytes >= 0xA0000u);
        assert(AppleAdtQuerySdxcDart(t.bytes, map_bytes, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 1u && info.DartPa == 0x411000000ULL && info.DartSize == 0x4000ULL);

        big_free(&t);
    }

    /*
     * Case 2 (Glass#302 real J616c node ordering): dart-apcie1 sits early
     * (before 0x98000), while trailing sibling nodes extend to 0x9c4c0.
     * AppleAdtWalkProps() fails at the end of a 0x98000 mapping even though
     * dart-apcie1 was already visited; AppleAdtMapBytesForChip(0x6041) must cover it.
     */
    {
        uint32_t map_bytes = AppleAdtMapBytesForChip(0x6041u);
        uint32_t cap = map_bytes > 0xA0000u ? map_bytes : 0xA0000u;
        struct big_tree t;
        big_init(&t, cap);

        put_u64_le(ranges + 0, 0x0ULL);
        put_u64_le(ranges + 8, 0x400000000ULL);
        put_u64_le(ranges + 16, 0x200000000ULL);
        put_u64_le(dart_reg + 0, 0x11000000ULL);
        put_u64_le(dart_reg + 8, 0x4000ULL);

        big_node(&t, 1u, 2u);
        big_prop(&t, "name", "device-tree", sizeof("device-tree"));
        big_chosen(&t, 0x6041u);

        big_node(&t, 3u, 3u);
        big_prop(&t, "name", "arm-io", sizeof("arm-io"));
        big_prop(&t, "compatible", "arm-io,t6041", sizeof("arm-io,t6041"));
        big_prop(&t, "ranges", ranges, sizeof(ranges));

        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "apcie0", sizeof("apcie0"));
        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        big_prop_u32(&t, "iommu-parent", 0x99u);

        big_node(&t, 4u, 1u);
        big_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        big_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        big_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        big_prop_u32(&t, "AAPL,phandle", 0x98u);
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        big_prop_u32(&t, "AAPL,phandle", 0x99u);

        /* Trailing nodes extend tree to exact 0x9c4c0 bytes. */
        big_pad_node(&t, "pad-tail-nodes", 0x9c4c0u);

        assert(AppleAdtQuerySdxcDart(t.bytes, 0x98000u, &info) == 0);
        assert(info.Found == 0u);
        assert(AppleAdtQuerySdxcDart(t.bytes, map_bytes, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 1u && info.DartPa == 0x411000000ULL && info.DartSize == 0x4000ULL);

        big_free(&t);
    }

    /*
     * Case 3 (T6050 / K114s & J716c): live ADT reaches 0xBC000..0xC0000 bytes,
     * exceeding the old 0xB8000 APPLE_ADT_MAP_BYTES_T6050 window.
     */
    {
        uint32_t map_bytes = AppleAdtMapBytesForChip(0x6050u);
        uint32_t cap = map_bytes > 0xC0000u ? map_bytes : 0xC0000u;
        struct big_tree t;
        big_init(&t, cap);

        put_u64_le(ranges + 0, 0x0ULL);
        put_u64_le(ranges + 8, 0x400000000ULL);
        put_u64_le(ranges + 16, 0x200000000ULL);
        put_u64_le(dart_reg + 0, 0x15000000ULL);
        put_u64_le(dart_reg + 8, 0x4000ULL);

        big_node(&t, 1u, 2u);
        big_prop(&t, "name", "device-tree", sizeof("device-tree"));
        big_chosen(&t, 0x6050u);

        big_node(&t, 3u, 4u);
        big_prop(&t, "name", "arm-io", sizeof("arm-io"));
        big_prop(&t, "compatible", "arm-io,t6050", sizeof("arm-io,t6050"));
        big_prop(&t, "ranges", ranges, sizeof(ranges));

        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "apcie0", sizeof("apcie0"));
        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "pci-bridge1", sizeof("pci-bridge1"));
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        big_prop_u32(&t, "iommu-parent", 0x77u);

        big_pad_node(&t, "pad-before-dart", 0xB8100u);

        big_node(&t, 4u, 1u);
        big_prop(&t, "name", "dart-apcie1", sizeof("dart-apcie1"));
        big_prop(&t, "compatible", "dart,t8110", sizeof("dart,t8110"));
        big_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        big_prop_u32(&t, "AAPL,phandle", 0x76u);
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "mapper-apcie1", sizeof("mapper-apcie1"));
        big_prop_u32(&t, "AAPL,phandle", 0x77u);

        big_pad_node(&t, "pad-tail", 0xBC000u);

        assert(AppleAdtQuerySdxcDart(t.bytes, 0xB8000u, &info) == 0);
        assert(map_bytes >= 0xC0000u);
        assert(AppleAdtQuerySdxcDart(t.bytes, map_bytes, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 1u && info.DartPa == 0x415000000ULL);

        big_free(&t);
    }

    /*
     * Case 4 (T8152 / J873 & J804): live ADT is 0xB8000 (J873) to ~0xC0000
     * (J804), exceeding the old 0x98000 window for 0x8152.
     */
    {
        uint32_t map_bytes = AppleAdtMapBytesForChip(0x8152u);
        uint32_t cap = map_bytes > 0xC0000u ? map_bytes : 0xC0000u;
        struct big_tree t;
        big_init(&t, cap);

        put_u64_le(ranges + 0, 0x0ULL);
        put_u64_le(ranges + 8, 0x300000000ULL);
        put_u64_le(ranges + 16, 0x200000000ULL);
        put_u64_le(dart_reg + 0, 0x90000000ULL);
        put_u64_le(dart_reg + 8, 0x8000ULL);

        big_node(&t, 1u, 2u);
        big_prop(&t, "name", "device-tree", sizeof("device-tree"));
        big_chosen(&t, 0x8152u);

        big_node(&t, 3u, 4u);
        big_prop(&t, "name", "arm-io", sizeof("arm-io"));
        big_prop(&t, "compatible", "arm-io,t8152", sizeof("arm-io,t8152"));
        big_prop(&t, "ranges", ranges, sizeof(ranges));

        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "apcie0", sizeof("apcie0"));
        big_node(&t, 1u, 1u);
        big_prop(&t, "name", "pci-bridge2", sizeof("pci-bridge2"));
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "pcie-sdreader", sizeof("pcie-sdreader"));
        big_prop_u32(&t, "iommu-parent", 0xa2u);

        big_pad_node(&t, "pad-before-dart", 0x98100u);

        big_node(&t, 4u, 1u);
        big_prop(&t, "name", "dart-apcie2", sizeof("dart-apcie2"));
        big_prop(&t, "compatible", "dart,t8152", sizeof("dart,t8152"));
        big_prop(&t, "reg", dart_reg, sizeof(dart_reg));
        big_prop_u32(&t, "AAPL,phandle", 0xa1u);
        big_node(&t, 2u, 0u);
        big_prop(&t, "name", "mapper-apcie2", sizeof("mapper-apcie2"));
        big_prop_u32(&t, "AAPL,phandle", 0xa2u);

        big_pad_node(&t, "pad-tail", 0xB8000u);

        assert(AppleAdtQuerySdxcDart(t.bytes, 0x98000u, &info) == 0);
        assert(map_bytes >= 0xC0000u);
        assert(AppleAdtQuerySdxcDart(t.bytes, map_bytes, &info) == 1);
        assert(info.Found == 1u && info.IsT8110 == 0u && info.DartPa == 0x390000000ULL);

        big_free(&t);
    }

    puts("ADT large-tree SDXC DART discovery (T6041/T6050/T8152): 4/4 cases passed");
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
    static const char t6051[] = "arm-io,t6051";
    static const char t6051_extra[] = "arm-io,t6051-extra";
    static const char longer[] = "arm-io,t8112-extra";
    static const char unknown[] = "arm-io,unknown";
    assert(detect("arm-io", "compatible", list, sizeof(list), 0, 0, 0) == 0x8112);
    assert(detect("arm-io", "compatible", both, sizeof(both), 0, 0, 0) == 0x8142);
    assert(detect("arm-io", "compatible", t8152, sizeof(t8152), 0, 0, 0) == 0x8152);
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

    /* The whole tree has to fit in the window a driver maps, or the walk fails at its end. */
    assert(AppleAdtMapBytesForChip(0x8142u) >= 0x7c290u);
    assert(AppleAdtMapBytesForChip(0x6041u) >= 0xA0000u); /* J616c live ADT: 0x9c4c0, devtree_size 0xA0000 */
    assert(AppleAdtMapBytesForChip(0x6050u) >= 0xC0000u); /* K114s 0xBC000 / J716c 0xC0000 */
    assert(AppleAdtMapBytesForChip(0x8152u) >= 0xC0000u); /* J873 0xB8000 / J804 ~0xC0000 */
    verify_magsafe_hpm5_discovery();
    verify_t8152_ane_mmio_discovery();
    verify_sdxc_dart_discovery();
    verify_large_adt_sdxc_dart();
    verify_walk_bounds_and_negative_controls();

    static const uint32_t kAllKnownChips[] = {
        0x8103u, 0x8112u, 0x8122u, 0x8132u, 0x8140u, 0x8142u, 0x8152u,
        0x6000u, 0x6001u, 0x6002u, 0x6020u, 0x6021u, 0x6022u,
        0x6030u, 0x6031u, 0x6032u, 0x6034u, 0x6040u, 0x6041u,
        0x6050u, 0x6051u,
    };
    for (size_t i = 0u; i < sizeof(kAllKnownChips) / sizeof(kAllKnownChips[0]); ++i) {
        uint32_t sz = AppleAdtMapBytesForChip(kAllKnownChips[i]);
        assert(sz >= APPLE_ADT_PROBE_BYTES);
        assert((sz & 0x3FFFu) == 0u); /* 16 KiB aligned */
    }
    assert(AppleAdtMapBytesForChip(0x8103u) == APPLE_ADT_MAP_BYTES_M1);
    assert(AppleAdtMapBytesForChip(0x8112u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8122u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x8140u) == APPLE_ADT_MAP_BYTES_DEFAULT);
    assert(AppleAdtMapBytesForChip(0x6000u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6001u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6020u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6021u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6030u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6031u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6034u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8132u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6040u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x6041u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8142u) == APPLE_ADT_MAP_BYTES_LARGE);
    assert(AppleAdtMapBytesForChip(0x8142u) > 0x7C290u);
    assert(AppleAdtMapBytesForChip(0x6002u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x6022u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x6032u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x8152u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x6050u) == APPLE_ADT_MAP_BYTES_T6050);
    assert(AppleAdtMapBytesForChip(0x6051u) == APPLE_ADT_MAP_BYTES_T6050);
    puts("ADT map size selection: all 21 SoCs + unknown fallback passed");
}
