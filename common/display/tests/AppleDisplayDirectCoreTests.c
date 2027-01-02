/* SPDX-License-Identifier: MIT */
/* Replay of the J813 read-only DCP probe against a scripted register file
 * and synthetic T8110 page tables. Cases follow DIRECT-PROBE-FAILURE-MODEL.md. */
#include "../AppleDisplayDirectCore.h"
#include "../../../drivers/AppleDart/AppleDartCore.h"
#include "../../../drivers/AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #expr);                                                 \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

#define ENTRIES 2048u
#define PAGE UINT64_C(0x4000)
#define MAX_TABLES 16u
#define FB_PA UINT64_C(0x103e1e40000)
#define FB_PAGES 1040u /* 2560 x 1664 x 4 bytes = 0x1040000 */
#define RAM_START UINT64_C(0x10003084000)
#define RAM_END UINT64_C(0x103dc600000)
#define TABLE_PA_BASE UINT64_C(0x800000000)

struct reg {
    enum asi_direct_role role;
    uint32_t offset;
    uint32_t value;
};

struct fake {
    const struct asi_dcp_board_config *board;
    struct reg regs[32];
    size_t reg_count;
    uint64_t tables[MAX_TABLES][ENTRIES];
    uint64_t table_pa[MAX_TABLES];
    size_t table_count;
    uint64_t fail_map_pa;
    enum asi_direct_role fail_role;
    uint32_t fail_offset;
    int fail_read;
    unsigned int reads, foreign_reads, maps, unmaps;
    uint64_t ram_error_pa;
    unsigned int ram_maps; /* tables mapped although they are OS RAM */
};

static struct fake *g;

static void set_reg(struct fake *f, enum asi_direct_role role, uint32_t offset,
                    uint32_t value)
{
    for (size_t i = 0; i < f->reg_count; ++i) {
        if (f->regs[i].role == role && f->regs[i].offset == offset) {
            f->regs[i].value = value;
            return;
        }
    }
    CHECK(f->reg_count < sizeof(f->regs) / sizeof(f->regs[0]));
    f->regs[f->reg_count++] = (struct reg){role, offset, value};
}

static int fake_read32(void *ctx, enum asi_direct_role role, uint32_t offset,
                       uint32_t *value)
{
    struct fake *f = ctx;
    f->reads++;
    if (!asi_direct_probe_offset_allowed_ex(f->board, role, offset))
        f->foreign_reads++;
    if (f->fail_read && role == f->fail_role && offset == f->fail_offset)
        return -1;
    for (size_t i = 0; i < f->reg_count; ++i) {
        if (f->regs[i].role == role && f->regs[i].offset == offset) {
            *value = f->regs[i].value;
            return 0;
        }
    }
    *value = 0;
    return 0;
}

static int fake_ram(void *ctx, uint64_t pa, uint64_t length);

static int fake_map(void *ctx, uint64_t pa, const uint64_t **cpu)
{
    struct fake *f = ctx;
    if (fake_ram(ctx, pa, PAGE) > 0)
        f->ram_maps++;
    if (pa == f->fail_map_pa)
        return -1;
    for (size_t i = 0; i < f->table_count; ++i) {
        if (f->table_pa[i] == pa) {
            f->maps++;
            *cpu = f->tables[i];
            return 0;
        }
    }
    return -1;
}

static void fake_unmap(void *ctx, const uint64_t *cpu, uint64_t pa)
{
    struct fake *f = ctx;
    (void)cpu;
    (void)pa;
    f->unmaps++;
}

static int fake_ram(void *ctx, uint64_t pa, uint64_t length)
{
    struct fake *f = ctx;
    if (pa == f->ram_error_pa)
        return -1; /* the OS could not answer */
    return pa < RAM_END && pa + length > RAM_START;
}

static uint64_t *new_table(struct fake *f, uint64_t *pa)
{
    CHECK(f->table_count < MAX_TABLES);
    f->table_pa[f->table_count] = TABLE_PA_BASE + f->table_count * PAGE;
    *pa = f->table_pa[f->table_count];
    memset(f->tables[f->table_count], 0, sizeof(f->tables[0]));
    return f->tables[f->table_count++];
}

static uint64_t *new_table_at(struct fake *f, uint64_t base_pa, uint64_t *pa)
{
    CHECK(f->table_count < MAX_TABLES);
    f->table_pa[f->table_count] = base_pa + f->table_count * PAGE;
    *pa = f->table_pa[f->table_count];
    memset(f->tables[f->table_count], 0, sizeof(f->tables[0]));
    return f->tables[f->table_count++];
}

static uint64_t pte(uint64_t pa)
{
    uint64_t value = 0;
    CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8110, pa, 0, &value) ==
          NTASI_DART_OK);
    return value;
}

static uint32_t ttbr(uint64_t root_pa)
{
    return (uint32_t)((root_pa >> 14) << 2) |
           NTASI_DART_T8110_HANDOFF_TTBR_VALID;
}

static uint32_t tcr_offset(uint32_t sid)
{
    return NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET + 4u * sid;
}

static uint32_t ttbr_offset(uint32_t sid)
{
    return NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET + 4u * sid;
}

static void dart_params(struct fake *f, enum asi_direct_role role,
                        uint32_t pa_width)
{
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET, 14u << 24);
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET,
            pa_width << 24);
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET, 64u);
}

/* The J813 as Linux describes it: DCP running, the boot framebuffer mapped
 * at the same IOVA for DCP (23) and scanout (0), a PIODMA run, DCP-private
 * runs, and one DCP run inside OS RAM. */
static void build_direct(struct fake *f)
{
    uint64_t root0_pa, root16_pa, root23_pa, a_pa, b_pa, c_pa, d_pa;
    uint64_t *root0, *root16, *root23, *a, *b, *c, *d;

    memset(f, 0, sizeof(*f));
    f->board = &asi_dcp_board_j813;
    f->fail_map_pa = UINT64_MAX;
    f->ram_error_pa = UINT64_MAX;
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_ASC_CPU_CONTROL, 0x10);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_ASC_CPU_STATUS, 0x1);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_MBOX_A2I_CONTROL, 1u << 17);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_MBOX_I2A_CONTROL, 1u << 17);
    dart_params(f, ASI_DIRECT_DISP0_DART, 42);
    dart_params(f, ASI_DIRECT_DCP_DART, 42);

    root0 = new_table(f, &root0_pa);
    a = new_table(f, &a_pa);
    root0[0] = pte(a_pa);
    for (uint32_t i = 0; i < FB_PAGES; ++i)
        a[i] = pte(FB_PA + i * PAGE);

    root16 = new_table(f, &root16_pa);
    b = new_table(f, &b_pa);
    root16[1] = pte(b_pa);
    for (uint32_t i = 5; i < 9; ++i)
        b[i] = pte(UINT64_C(0x10800000000) + (i - 5) * PAGE);

    root23 = new_table(f, &root23_pa);
    c = new_table(f, &c_pa);
    d = new_table(f, &d_pa);
    root23[0] = pte(c_pa);
    root23[3] = pte(d_pa);
    for (uint32_t i = 0; i < FB_PAGES; ++i)
        c[i] = pte(FB_PA + i * PAGE);
    /* Contiguous across a run boundary in IOVA but not in PA: two runs. */
    c[2000] = pte(UINT64_C(0x10900000000));
    c[2001] = pte(UINT64_C(0x10900004000));
    c[2002] = pte(UINT64_C(0x10900100000));
    d[7] = pte(UINT64_C(0x10010000000)); /* inside OS RAM */
    d[8] = pte(UINT64_C(0x10010004000));

    set_reg(f, ASI_DIRECT_DISP0_DART, tcr_offset(0), 1);
    set_reg(f, ASI_DIRECT_DISP0_DART, ttbr_offset(0), ttbr(root0_pa));
    set_reg(f, ASI_DIRECT_DISP0_DART, tcr_offset(16), 1);
    set_reg(f, ASI_DIRECT_DISP0_DART, ttbr_offset(16), ttbr(root16_pa));
    /* DCP bypasses DAPF while translating: measured on J414s, adoptable. */
    set_reg(f, ASI_DIRECT_DCP_DART, tcr_offset(23),
            NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
                NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF);
    set_reg(f, ASI_DIRECT_DCP_DART, ttbr_offset(23), ttbr(root23_pa));
}

static struct asi_direct_probe_io io_for(struct fake *f)
{
    struct asi_direct_probe_io io = {f, fake_read32, fake_map, fake_unmap,
                                   fake_ram};
    return io;
}

static struct asi_direct_probe_result result;

static void test_normal(void)
{
    struct asi_direct_probe_io io;
    uint8_t record[ASI_DIRECT_PROBE_RECORD_MAX];
    size_t n;

    build_direct(g);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(g->foreign_reads == 0 && g->ram_maps == 0);
    CHECK(g->maps == g->unmaps);
    CHECK(result.armed && result.registers_read && !result.runs_truncated);
    CHECK(result.asc_cpu_control & ASI_J813_ASC_CPU_CONTROL_RUN);
    CHECK(result.dart_params[1][1] == 42u << 24);
    for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        CHECK(result.streams[i].attach_status == 0);
        CHECK(result.streams[i].walked == 1);
        CHECK(result.streams[i].pa_width == 42);
    }
    CHECK(result.streams[0].run_count == 1);
    CHECK(result.streams[0].mapped_bytes == FB_PAGES * PAGE);
    CHECK(result.streams[1].run_count == 1);
    CHECK(result.streams[2].run_count == 4);
    CHECK(result.streams[2].os_ram_pages == 2);
    CHECK(result.streams[0].os_ram_pages == 0);
    CHECK(result.run_count == 6);
    CHECK(result.runs[1].iova ==
          ASI_J813_DVA_BASE + 1 * UINT64_C(2048) * PAGE + 5 * PAGE);
    CHECK(result.runs[1].length == 4 * PAGE);
    CHECK(result.runs[5].os_ram == 1 && result.runs[5].length == 2 * PAGE);
    CHECK(result.fb_status == ASI_DIRECT_OK);
    CHECK(result.fb_iova == ASI_J813_DVA_BASE);
    CHECK(result.fb_physical_address == FB_PA);
    CHECK(result.fb_length == FB_PAGES * PAGE);

    n = asi_direct_probe_serialize(&result, record, sizeof(record));
    CHECK(n == ASI_DIRECT_PROBE_HEADER_SIZE + 6 * ASI_DIRECT_PROBE_RUN_SIZE);
    CHECK(record[0] == 'J' && record[1] == '8' && record[2] == 'D' &&
          record[3] == 'P');
    CHECK(record[0x10] == 3);            /* armed | registers_read */
    CHECK(record[0x14] == 0x10);         /* CPU_CONTROL.RUN */
    CHECK(record[0x58 + 0x30 * 2 + 1] == 23);
    CHECK(record[0x58 + 0x30 * 2 + 0x28] == 2); /* os_ram_pages */
    CHECK(record[0xe8] == 6);
    CHECK(asi_direct_probe_serialize(&result, record, n - 1) == 0);

    /* Leave the record for the host decoder check. */
    {
        const char *path = getenv("J813_PROBE_RECORD_OUT");
        if (path) {
            FILE *file = fopen(path, "wb");
            CHECK(file != NULL);
            CHECK(fwrite(record, 1, n, file) == n);
            fclose(file);
        }
    }
}

static void test_unsupported_streams(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    set_reg(g, ASI_DIRECT_DISP0_DART, tcr_offset(16),
            NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
                NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS);
    set_reg(g, ASI_DIRECT_DCP_DART, ttbr_offset(23), 0);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[1].attach_status ==
          NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR);
    CHECK(result.streams[1].tcr ==
          (NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
           NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS));
    CHECK(result.streams[1].walk_status == ASI_DIRECT_ERR_UNSUPPORTED);
    CHECK(result.streams[2].attach_status ==
          NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR);
    CHECK(result.streams[0].walked == 1);
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(g->foreign_reads == 0 && g->maps == g->unmaps);
}

static void test_bad_tables(void)
{
    struct asi_direct_probe_io io;

    /* PA beyond the DART's PA width: a corrupt or foreign table. */
    build_direct(g);
    dart_params(g, ASI_DIRECT_DISP0_DART, 36);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[0].walk_status == ASI_DIRECT_ERR_WIRE);
    CHECK(result.streams[0].walked == 0);
    CHECK(result.streams[2].walked == 1);
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(g->maps == g->unmaps);

    /* A table Windows cannot map. */
    build_direct(g);
    g->fail_map_pa = TABLE_PA_BASE + 6 * PAGE; /* DCP stream's second leaf */
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].walk_status == ASI_DIRECT_ERR_MAP);
    CHECK(result.streams[0].walked == 1 && result.streams[1].walked == 1);
    CHECK(g->maps == g->unmaps);
}

static void test_truncation(void)
{
    struct asi_direct_probe_io io;
    uint64_t *leaf = NULL;

    build_direct(g);
    /* 300 single-page DCP runs, every one inside OS RAM. */
    for (size_t i = 0; i < g->table_count; ++i)
        if (g->table_pa[i] == TABLE_PA_BASE + 6 * PAGE)
            leaf = g->tables[i];
    CHECK(leaf != NULL);
    for (uint32_t i = 100; i < 700; i += 2)
        leaf[i] = pte(UINT64_C(0x10020000000) + i * PAGE);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.runs_truncated);
    CHECK(result.run_count == ASI_DIRECT_PROBE_MAX_RUNS);
    CHECK(result.streams[2].run_count == 4 + 300);
    CHECK(result.streams[2].os_ram_pages == 2 + 300);
    /* The framebuffer was recorded before truncation but cannot be proven
     * unique. */
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(result.fb_iova == ASI_J813_DVA_BASE);
}

static void test_ram_query_error(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    g->ram_error_pa = UINT64_C(0x10900100000); /* DCP-private, not in RAM */
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].os_ram_pages == 3);
    CHECK(result.runs[4].os_ram == 1);
}

static void test_table_in_os_ram(void)
{
    struct asi_direct_probe_io io;
    unsigned int maps_before;

    /* Move the DCP stream's second leaf table into OS RAM. */
    build_direct(g);
    for (size_t i = 0; i < g->table_count; ++i)
        if (g->table_pa[i] == TABLE_PA_BASE + 6 * PAGE)
            g->table_pa[i] = UINT64_C(0x10030000000);
    g->tables[4][3] = pte(UINT64_C(0x10030000000)); /* root23[3] */
    io = io_for(g);
    maps_before = g->maps;
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].walk_status == ASI_DIRECT_ERR_TABLE_IN_OS_RAM);
    CHECK(g->maps > maps_before && g->maps == g->unmaps);
    CHECK(g->ram_maps == 0); /* the RAM table itself was never mapped */
}

static void test_register_error(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    g->fail_read = 1;
    g->fail_role = ASI_DIRECT_DISP_3;
    g->fail_offset = ASI_J813_MBOX_I2A_CONTROL;
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_ERR_IO);
    CHECK(result.status == ASI_DIRECT_ERR_IO && !result.registers_read);
    CHECK(g->reads == 4 && g->maps == 0);

    build_direct(g);
    g->fail_read = 1;
    g->fail_role = ASI_DIRECT_DCP_DART;
    g->fail_offset = ttbr_offset(23);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_ERR_IO);
    CHECK(g->maps == g->unmaps);
}

static void test_ambiguous_framebuffer(void)
{
    struct asi_direct_probe_io io;
    uint64_t *scanout_leaf = NULL, *dcp_leaf = NULL;

    build_direct(g);
    for (size_t i = 0; i < g->table_count; ++i) {
        if (g->table_pa[i] == TABLE_PA_BASE + 1 * PAGE)
            scanout_leaf = g->tables[i];
        if (g->table_pa[i] == TABLE_PA_BASE + 5 * PAGE)
            dcp_leaf = g->tables[i];
    }
    /* A second shared 8 MiB surface at the same IOVA in both streams. */
    for (uint32_t i = 1100; i < 1100 + 512; ++i) {
        scanout_leaf[i] = pte(UINT64_C(0x10500000000) + i * PAGE);
        dcp_leaf[i] = pte(UINT64_C(0x10500000000) + i * PAGE);
    }
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.fb_status == ASI_DIRECT_ERR_AMBIGUOUS);
    CHECK(result.fb_iova == 0 && result.fb_length == 0);
}

static void test_resources(void)
{
    struct asi_direct_range in[ASI_DIRECT_RESOURCE_COUNT + 1] = {
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DCP_DART_BASE, ASI_J813_DCP_DART_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP0_DART_BASE, ASI_J813_DISP0_DART_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {0, 0},
    };
    struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT];

    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_OK);
    CHECK(out[ASI_DIRECT_DISP_3].start == ASI_J813_DISP_3_BASE);
    CHECK(out[ASI_DIRECT_DCP_DART].length == ASI_J813_DCP_DART_LENGTH);
    CHECK(asi_direct_resources_validate(in, 7, 1, out) ==
          ASI_DIRECT_ERR_INTERRUPT);
    CHECK(asi_direct_resources_validate(in, 6, 0, out) == ASI_DIRECT_ERR_COUNT);
    in[7] = in[0];
    CHECK(asi_direct_resources_validate(in, 8, 0, out) == ASI_DIRECT_ERR_COUNT);
    in[6] = in[0]; /* duplicate replaces disp-2 */
    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_ERR_MEMORY);
    in[6] = (struct asi_direct_range){ASI_J813_DISP_2_BASE, 0x8000};
    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_ERR_MEMORY);
    /* The J414s set is never mistaken for J813. */
    {
        const struct asi_direct_range j414s[6] = {
            {0x388000000, 0x61c000}, {0x38930c000, 0x4000},
            {0x389304000, 0x4000},   {0x389320000, 0x4000},
            {0x389344000, 0x4000},   {0x389800000, 0x800000}};
        CHECK(asi_direct_resources_validate(j414s, 6, 0, out) ==
              ASI_DIRECT_ERR_COUNT);
    }
    CHECK(asi_direct_resources_validate(NULL, 7, 0, out) ==
          ASI_DIRECT_ERR_ARGUMENT);
}

static void test_allow_list(void)
{
    CHECK(asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                        ASI_J813_ASC_CPU_CONTROL));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                         ASI_J813_MAILBOX_OFFSET + 0x800));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                         ASI_J813_MAILBOX_OFFSET + 0x830));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3, 0));
    CHECK(asi_direct_probe_offset_allowed(ASI_DIRECT_DCP_DART, ttbr_offset(23)));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DCP_DART, ttbr_offset(5)));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP0_DART, 0x34));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_0, 0));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_4, 0x20000));
}

/* Every iBoot run the armed probe found on boot windows-n1-56
 * (display-j813-probe-01/hardware-result.json): IOVA, length. */
static const struct {
    uint64_t iova, length;
} boot56_runs[] = {
    {UINT64_C(0x10001e70000), 0x4000},     {UINT64_C(0x10001f34000), 0x3f70000},
    {UINT64_C(0x10001e74000), 0xc0000},    {UINT64_C(0x10001248000), 0xc00000},
    {UINT64_C(0x10005ea4000), 0x7dc000},   {UINT64_C(0x10006680000), 0xa44000},
    {UINT64_C(0x100070c4000), 0x20000},    {UINT64_C(0x100070e4000), 0x8000},
};

static void test_arena(void)
{
    static uint64_t root[ASI_DIRECT_ROOT_ENTRIES];
    uint32_t busy = 0;
    uint32_t first = asi_direct_root_slot(ASI_J813_ARENA_BASE);
    uint32_t last = asi_direct_root_slot(ASI_J813_ARENA_BASE +
                                       ASI_J813_ARENA_LENGTH - 1);

    /* Same slot arithmetic as AppleDartHandoffCore's slot_for_iova. */
    CHECK(first == (uint32_t)((ASI_J813_ARENA_BASE >> 25) & 0x7ffu));
    CHECK(first == 4 && last == 11);
    CHECK(asi_direct_root_slot(ASI_J813_DVA_BASE - 1) == UINT32_MAX);
    CHECK(asi_direct_root_slot(ASI_J813_DVA_BASE + UINT64_C(64) * 1024 * 1024 *
                                                     1024) == UINT32_MAX);
    /* No run iBoot left in streams 0, 16 or 23 reaches the arena. */
    for (size_t i = 0; i < sizeof(boot56_runs) / sizeof(boot56_runs[0]); ++i) {
        uint64_t end = boot56_runs[i].iova + boot56_runs[i].length;
        CHECK(end <= ASI_J813_ARENA_BASE ||
              boot56_runs[i].iova >= ASI_J813_ARENA_BASE + ASI_J813_ARENA_LENGTH);
        CHECK(asi_direct_root_slot(end - 1) < first);
        root[asi_direct_root_slot(boot56_runs[i].iova)] = pte(TABLE_PA_BASE);
    }
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_OK);
    root[7] = pte(TABLE_PA_BASE + PAGE);
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_ERR_AMBIGUOUS &&
          busy == 7);
    root[7] = 0;
    root[11] = 1;
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_ERR_AMBIGUOUS &&
          busy == 11);
    root[11] = 0;
    root[12] = 1; /* just past the arena */
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_OK);
    CHECK(asi_direct_arena_check(NULL, &busy) == ASI_DIRECT_ERR_ARGUMENT);
}

static void test_null_board_fail_closed(void)
{
    struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT];
    static uint64_t root[ASI_DIRECT_ROOT_ENTRIES];
    uint32_t busy = 0u;
    struct asi_direct_probe_io io;
    struct asi_direct_probe_result probe;

    /* F2.1: NULL board must fail closed everywhere in _ex APIs, never silently
     * pretending an unidentified Mac is a J813. */
    CHECK(asi_direct_resources_validate_ex(
              NULL, asi_dcp_board_j813.windows, ASI_DIRECT_RESOURCE_COUNT, 0,
              out) == ASI_DIRECT_ERR_ARGUMENT);
    CHECK(asi_direct_root_slot_ex(NULL, ASI_J813_ARENA_BASE) == UINT32_MAX);
    memset(root, 0, sizeof(root));
    CHECK(asi_direct_arena_check_ex(NULL, root, &busy) ==
          ASI_DIRECT_ERR_ARGUMENT);
    CHECK(!asi_direct_probe_offset_allowed_ex(NULL, ASI_DIRECT_DISP_3,
                                              ASI_J813_ASC_CPU_CONTROL));
    CHECK(!asi_direct_probe_offset_allowed_ex(
        NULL, ASI_DIRECT_DCP_DART, ttbr_offset(ASI_J813_DCP_SID)));

    memset(&probe, 0x5a, sizeof(probe));
    asi_direct_probe_init_ex(NULL, &probe);
    CHECK(probe.status == ASI_DIRECT_ERR_ARGUMENT);
    CHECK(probe.fb_status == ASI_DIRECT_ERR_ARGUMENT);
    CHECK(probe.streams[2].sid == 0u &&
          probe.streams[2].attach_status == ASI_DIRECT_ERR_INCOMPLETE);

    build_direct(g);
    g->reads = 0u;
    io = io_for(g);
    CHECK(asi_direct_probe_collect_ex(NULL, &io, &probe) ==
          ASI_DIRECT_ERR_ARGUMENT);
    CHECK(probe.status == ASI_DIRECT_ERR_ARGUMENT && !probe.armed &&
          !probe.registers_read && g->reads == 0u);
}

/* ---- Minimal Apple Device Tree (ADT) wire builder for E2E synthesis tests ---- */

struct adt_builder {
    uint8_t data[8192];
    uint32_t len;
};

static void adt_put32(struct adt_builder *b, uint32_t v)
{
    CHECK(b->len + 4u <= sizeof(b->data));
    b->data[b->len + 0u] = (uint8_t)(v & 0xffu);
    b->data[b->len + 1u] = (uint8_t)((v >> 8) & 0xffu);
    b->data[b->len + 2u] = (uint8_t)((v >> 16) & 0xffu);
    b->data[b->len + 3u] = (uint8_t)((v >> 24) & 0xffu);
    b->len += 4u;
}

static void adt_patch32(struct adt_builder *b, uint32_t off, uint32_t v)
{
    b->data[off + 0u] = (uint8_t)(v & 0xffu);
    b->data[off + 1u] = (uint8_t)((v >> 8) & 0xffu);
    b->data[off + 2u] = (uint8_t)((v >> 16) & 0xffu);
    b->data[off + 3u] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t adt_begin_node(struct adt_builder *b, const char *name)
{
    uint32_t hdr = b->len;
    adt_put32(b, 0u); /* nProps */
    adt_put32(b, 0u); /* nChildren */
    /* First prop: "name" */
    {
        uint32_t name_len = (uint32_t)strlen(name) + 1u;
        uint32_t aligned = (name_len + 3u) & ~3u;
        CHECK(b->len + 36u + aligned <= sizeof(b->data));
        memset(b->data + b->len, 0, 32u);
        memcpy(b->data + b->len, "name", 4u);
        b->len += 32u;
        adt_put32(b, name_len);
        memset(b->data + b->len, 0, aligned);
        memcpy(b->data + b->len, name, name_len);
        b->len += aligned;
        adt_patch32(b, hdr, 1u);
    }
    return hdr;
}

static void adt_add_prop(struct adt_builder *b, uint32_t node_hdr,
                         const char *prop_name, const void *val, uint32_t size)
{
    uint32_t aligned = (size + 3u) & ~3u;
    uint32_t nprops = (uint32_t)b->data[node_hdr] |
                      ((uint32_t)b->data[node_hdr + 1u] << 8) |
                      ((uint32_t)b->data[node_hdr + 2u] << 16) |
                      ((uint32_t)b->data[node_hdr + 3u] << 24);
    size_t plen = strlen(prop_name);

    CHECK(plen < 32u && b->len + 36u + aligned <= sizeof(b->data));
    memset(b->data + b->len, 0, 32u);
    memcpy(b->data + b->len, prop_name, plen);
    b->len += 32u;
    adt_put32(b, size);
    if (aligned > 0u) {
        memset(b->data + b->len, 0, aligned);
        if (val != NULL && size > 0u)
            memcpy(b->data + b->len, val, size);
        b->len += aligned;
    }
    adt_patch32(b, node_hdr, nprops + 1u);
}

static void adt_add_u32(struct adt_builder *b, uint32_t node_hdr,
                        const char *prop_name, uint32_t v)
{
    uint8_t le[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 24)};
    adt_add_prop(b, node_hdr, prop_name, le, 4u);
}

static void adt_add_u64(struct adt_builder *b, uint32_t node_hdr,
                        const char *prop_name, uint64_t v)
{
    uint8_t le[8];
    for (unsigned i = 0; i < 8u; ++i)
        le[i] = (uint8_t)(v >> (8u * i));
    adt_add_prop(b, node_hdr, prop_name, le, 8u);
}

static void adt_set_children(struct adt_builder *b, uint32_t node_hdr,
                             uint32_t count)
{
    adt_patch32(b, node_hdr + 4u, count);
}

struct synth_adt_spec {
    uint32_t chip_id;
    uint64_t armio_parent_base;
    uint64_t disp0_reg0_bus;
    uint64_t disp0_reg0_len;
    const char *dcp_compat;
    uint64_t dcp_asc_bus;
    uint64_t dcp_msgbox_bus;
    uint64_t dcp_msgbox_len;
    uint32_t dcp_mbox_num;
    const char *dcp_using_po;
    const char *dcp_using_alias;
    const char *dart_dcp_compat;
    const char *dart_disp0_compat;
    uint8_t has_vm_base;
    uint64_t vm_base;
    uint8_t has_flush_by_dva;
    uint32_t flush_by_dva;
    uint32_t sid_dcp;
    uint32_t sid_scanout;
    uint32_t sid_piodma;
    bool omit_dcp;
    bool omit_disp0;
};

static void build_synth_adt(struct adt_builder *b, const struct synth_adt_spec *s)
{
    uint32_t root, chosen, armio, disp0, dcp, dart_dcp, mapper_dcp;
    uint32_t dart_disp0, mapper_disp0, mapper_piodma;
    uint8_t range[24];
    uint8_t disp0_reg[16];
    uint8_t dcp_regs[48];
    uint32_t armio_children = 0u;

    memset(b, 0, sizeof(*b));
    root = adt_begin_node(b, "device-tree");
    adt_set_children(b, root, 2u);

    chosen = adt_begin_node(b, "chosen");
    adt_add_u32(b, chosen, "chip-id", s->chip_id);

    armio = adt_begin_node(b, "arm-io");
    memset(range, 0, sizeof(range));
    for (unsigned i = 0; i < 8u; ++i) {
        range[8u + i] = (uint8_t)(s->armio_parent_base >> (8u * i));
        range[16u + i] = (uint8_t)(UINT64_C(0x200000000) >> (8u * i));
    }
    adt_add_prop(b, armio, "ranges", range, sizeof(range));

    if (!s->omit_disp0) {
        armio_children++;
        disp0 = adt_begin_node(b, "disp0");
        for (unsigned i = 0; i < 8u; ++i) {
            disp0_reg[i] = (uint8_t)(s->disp0_reg0_bus >> (8u * i));
            disp0_reg[8u + i] = (uint8_t)(s->disp0_reg0_len >> (8u * i));
        }
        adt_add_prop(b, disp0, "reg", disp0_reg, sizeof(disp0_reg));
    }

    if (!s->omit_dcp) {
        uint32_t dcp_reg_bytes = s->dcp_msgbox_len != 0u ? 48u : 16u;
        armio_children++;
        dcp = adt_begin_node(b, "dcp");
        if (s->dcp_compat != NULL)
            adt_add_prop(b, dcp, "compatible", s->dcp_compat,
                         (uint32_t)strlen(s->dcp_compat) + 1u);
        memset(dcp_regs, 0, sizeof(dcp_regs));
        for (unsigned i = 0; i < 8u; ++i) {
            dcp_regs[0u + i] = (uint8_t)(s->dcp_asc_bus >> (8u * i));
            dcp_regs[8u + i] = (uint8_t)(UINT64_C(0x4000) >> (8u * i));
            dcp_regs[32u + i] = (uint8_t)(s->dcp_msgbox_bus >> (8u * i));
            dcp_regs[40u + i] = (uint8_t)(s->dcp_msgbox_len >> (8u * i));
        }
        adt_add_prop(b, dcp, "reg", dcp_regs, dcp_reg_bytes);
        if (s->dcp_msgbox_len != 0u) {
            adt_add_u32(b, dcp, "msgbox-mailbox-num", s->dcp_mbox_num);
            if (s->dcp_using_po != NULL)
                adt_add_prop(b, dcp, "msgbox-using-postoffice", s->dcp_using_po,
                             (uint32_t)strlen(s->dcp_using_po) + 1u);
            if (s->dcp_using_alias != NULL)
                adt_add_prop(b, dcp, "msgbox-using-alias", s->dcp_using_alias,
                             (uint32_t)strlen(s->dcp_using_alias) + 1u);
        }
    }

    armio_children++;
    dart_dcp = adt_begin_node(b, "dart-dcp");
    if (s->dart_dcp_compat != NULL)
        adt_add_prop(b, dart_dcp, "compatible", s->dart_dcp_compat,
                     (uint32_t)strlen(s->dart_dcp_compat) + 1u);
    if (s->has_vm_base)
        adt_add_u64(b, dart_dcp, "vm-base", s->vm_base);
    if (s->has_flush_by_dva)
        adt_add_u32(b, dart_dcp, "flush-by-dva", s->flush_by_dva);
    adt_set_children(b, dart_dcp, 1u);
    mapper_dcp = adt_begin_node(b, "mapper-dcp");
    adt_add_u32(b, mapper_dcp, "reg", s->sid_dcp);

    armio_children++;
    dart_disp0 = adt_begin_node(b, "dart-disp0");
    if (s->dart_disp0_compat != NULL)
        adt_add_prop(b, dart_disp0, "compatible", s->dart_disp0_compat,
                     (uint32_t)strlen(s->dart_disp0_compat) + 1u);
    if (s->has_flush_by_dva)
        adt_add_u32(b, dart_disp0, "flush-by-dva", s->flush_by_dva);
    adt_set_children(b, dart_disp0, 2u);
    mapper_disp0 = adt_begin_node(b, "mapper-disp0");
    adt_add_u32(b, mapper_disp0, "reg", s->sid_scanout);
    mapper_piodma = adt_begin_node(b, "mapper-disp0-piodma");
    adt_add_u32(b, mapper_piodma, "reg", s->sid_piodma);

    adt_set_children(b, armio, armio_children);
}

static void make_soc_windows(struct asi_direct_range w[ASI_DIRECT_RESOURCE_COUNT],
                             uint64_t disp0_base, uint64_t disp0_len,
                             uint64_t disp1_base, uint64_t disp0_dart_base,
                             uint64_t dcp_dart_base, uint64_t disp2_base,
                             uint64_t disp3_base, uint64_t disp3_len,
                             uint64_t disp4_base, uint64_t disp4_len)
{
    w[ASI_DIRECT_DISP_0] = (struct asi_direct_range){disp0_base, disp0_len};
    w[ASI_DIRECT_DISP_1] = (struct asi_direct_range){disp1_base, 0x4000u};
    w[ASI_DIRECT_DISP0_DART] =
        (struct asi_direct_range){disp0_dart_base, 0x4000u};
    w[ASI_DIRECT_DCP_DART] = (struct asi_direct_range){dcp_dart_base, 0x4000u};
    w[ASI_DIRECT_DISP_2] = (struct asi_direct_range){disp2_base, 0x4000u};
    w[ASI_DIRECT_DISP_3] = (struct asi_direct_range){disp3_base, disp3_len};
    w[ASI_DIRECT_DISP_4] = (struct asi_direct_range){disp4_base, disp4_len};
}

static void test_dynamic_multisoc_synthesis(void)
{
    static const struct asi_dcp_board_config *const verified[7] = {
        &asi_dcp_board_j813,  &asi_dcp_board_j516c, &asi_dcp_board_j514s,
        &asi_dcp_board_j313,  &asi_dcp_board_j804,  &asi_dcp_board_j713,
        &asi_dcp_board_j614s,
    };
    struct adt_builder adt;
    struct asi_dcp_dynamic_hints hints;
    struct asi_dcp_board_config synth;
    struct asi_direct_range w[ASI_DIRECT_RESOURCE_COUNT];

    /* F1.1: All 7 verified static boards remain byte-for-byte identical in both
     * asi_dcp_board_detect_from_windows and asi_dcp_board_synthesize_from_windows. */
    for (size_t i = 0; i < sizeof(verified) / sizeof(verified[0]); ++i) {
        CHECK(asi_dcp_board_detect_from_windows(
                  verified[i]->windows, ASI_DIRECT_RESOURCE_COUNT) ==
              verified[i]);
        CHECK(asi_dcp_board_synthesize_from_windows(
            verified[i]->windows, ASI_DIRECT_RESOURCE_COUNT, NULL, &synth));
        CHECK(memcmp(&synth, verified[i], sizeof(synth)) == 0);
    }

    /* M1 Pro (T6000) via live ADT + _CRS, including 42-bit T6000 PTE probe walk! */
    {
        struct synth_adt_spec spec = {
            .chip_id = 0x6000u,
            .armio_parent_base = UINT64_C(0x200000000),
            .disp0_reg0_bus = UINT64_C(0x18a000000),
            .disp0_reg0_len = UINT64_C(0x4000000),
            .dcp_compat = "iop,ascwrap-v4",
            .dcp_asc_bus = UINT64_C(0x18bc00000),
            .dart_dcp_compat = "dart,t6000",
            .dart_disp0_compat = "dart,t6000",
            .sid_dcp = 0u,
            .sid_scanout = 0u,
            .sid_piodma = 4u,
        };
        make_soc_windows(w, UINT64_C(0x38a000000), UINT64_C(0x61c000),
                         UINT64_C(0x38b320000), UINT64_C(0x38b304000),
                         UINT64_C(0x38b30c000), UINT64_C(0x38b344000),
                         UINT64_C(0x38b800000), UINT64_C(0x800000),
                         UINT64_C(0x28e3d0000), UINT64_C(0x4000));
        CHECK(asi_dcp_board_detect_from_windows(w, ASI_DIRECT_RESOURCE_COUNT) ==
              NULL);
        build_synth_adt(&adt, &spec);
        CHECK(asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        CHECK(hints.chip_id == 0x6000u && hints.gpu_gen == 13u &&
              hints.dart_kind == ASI_DCP_DART_T6000 && hints.has_asc_pa &&
              hints.asc_pa == UINT64_C(0x38bc00000));
        CHECK(asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        CHECK(synth.board_id == ASI_DCP_BOARD_DYNAMIC &&
              synth.dart_t8020 == 1u && synth.dart_t6000 == 1u &&
              synth.dart_gen3 == 0u && synth.require_range_inv == 0u &&
              synth.asc_offset == 0x400000u &&
              synth.mailbox_offset == 0x408000u && synth.sid_dcp == 0u &&
              synth.sid_piodma == 4u && synth.sid_scanout == 0u &&
              synth.dva_base == 0u && synth.arena_base == UINT64_C(0xc0000000) &&
              synth.d411_regs[0].length == UINT64_C(0x4000000));

        /* End-to-end T6000 probe walk with REAL 42-bit L1/L2 DART tables AND
         * framebuffer at >= 0x100_0000_0000 (1 TiB, bit 40 set). */
        {
            uint64_t r0_pa, r4_pa, rd_pa, l0_pa, l4_pa, ld_pa;
            uint64_t *r0, *r4, *rd, *l0, *l4, *ld;
            uint64_t t6000_pte = 0u;
            const uint64_t t6000_table_base = UINT64_C(0x103f0000000);
            const uint64_t t6000_fb_pa = UINT64_C(0x103e0000000);
            const uint32_t t6000_fb_pages = 512u; /* 8 MiB */
            struct asi_direct_probe_io io;

            memset(g, 0, sizeof(*g));
            g->board = &synth;
            g->fail_map_pa = UINT64_MAX;
            g->ram_error_pa = UINT64_MAX;
            set_reg(g, ASI_DIRECT_DISP_3, synth.asc_offset + 0x44u, 0x10u);
            set_reg(g, ASI_DIRECT_DISP_3, synth.asc_offset + 0x48u, 0x1u);
            set_reg(g, ASI_DIRECT_DISP_3, synth.mailbox_offset + 0x110u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP_3, synth.mailbox_offset + 0x114u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);

            r0 = new_table_at(g, t6000_table_base, &r0_pa);
            l0 = new_table_at(g, t6000_table_base, &l0_pa);
            CHECK((r0_pa >> 36) != 0u && (l0_pa >> 36) != 0u);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, l0_pa, 0,
                                        &t6000_pte) == NTASI_DART_OK);
            r0[1] = t6000_pte;
            for (uint32_t i = 0; i < t6000_fb_pages; ++i)
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000,
                                            t6000_fb_pa + i * PAGE, 0,
                                            &l0[i]) == NTASI_DART_OK);

            r4 = new_table_at(g, t6000_table_base, &r4_pa);
            l4 = new_table_at(g, t6000_table_base, &l4_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, l4_pa, 0,
                                        &t6000_pte) == NTASI_DART_OK);
            r4[2] = t6000_pte;
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000,
                                        UINT64_C(0x10400000000), 0, &l4[0]) ==
                  NTASI_DART_OK);

            rd = new_table_at(g, t6000_table_base, &rd_pa);
            ld = new_table_at(g, t6000_table_base, &ld_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, ld_pa, 0,
                                        &t6000_pte) == NTASI_DART_OK);
            rd[1] = t6000_pte;
            for (uint32_t i = 0; i < t6000_fb_pages; ++i)
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t6000,
                                            t6000_fb_pa + i * PAGE, 0,
                                            &ld[i]) == NTASI_DART_OK);

            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r0_pa >> 12));
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET + 16u * 4u,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r4_pa >> 12));
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(rd_pa >> 12));

            io = io_for(g);
            CHECK(asi_direct_probe_collect_ex(&synth, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(g->foreign_reads == 0u && g->maps == g->unmaps);
            for (size_t sidx = 0; sidx < ASI_DIRECT_PROBE_STREAMS; ++sidx) {
                CHECK(result.streams[sidx].attach_status ==
                      NTASI_DART_T8110_HANDOFF_MMIO_OK);
                CHECK(result.streams[sidx].pa_width == 42u);
                CHECK(result.streams[sidx].root_physical >=
                      UINT64_C(0x10000000000));
                CHECK(result.streams[sidx].walked == 1u);
            }
            CHECK(result.fb_status == ASI_DIRECT_OK &&
                  result.fb_physical_address == t6000_fb_pa &&
                  result.fb_length == (uint64_t)t6000_fb_pages * PAGE);

            /* Verify T8020 vs T6000 TTBR root PA-width boundaries directly:
             * - T8020 rejects >= 64 GiB (1 TiB root fails with ERR_RANGE).
             * - T6000 accepts 1 TiB and 42-bit max 0x3fffffc000, rejects 4 TiB. */
            {
                struct asi_dcp_board_config t8020_only = synth;
                struct asi_direct_probe_result t8020_res;

                /* With dart_t6000 cleared, the same >= 1 TiB root must fail attach. */
                t8020_only.dart_t6000 = 0u;
                g->board = &t8020_only;
                CHECK(asi_direct_probe_collect_ex(&t8020_only, &io, &t8020_res) ==
                      ASI_DIRECT_OK);
                CHECK(t8020_res.streams[0].attach_status ==
                      NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE);

                /* Boundary check on 42-bit max (0x3fffffc000) vs 4 TiB (0x40000000000). */
                g->board = &synth;
                set_reg(g, ASI_DIRECT_DISP0_DART,
                        NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                        NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                            (uint32_t)(UINT64_C(0x3fffffc000) >> 12));
                CHECK(asi_direct_probe_collect_ex(&synth, &io, &t8020_res) ==
                      ASI_DIRECT_OK);
                CHECK(t8020_res.streams[0].attach_status ==
                          NTASI_DART_T8110_HANDOFF_MMIO_OK &&
                      t8020_res.streams[0].pa_width == 42u &&
                      t8020_res.streams[0].root_physical ==
                          UINT64_C(0x3fffffc000));
                set_reg(g, ASI_DIRECT_DISP0_DART,
                        NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                        NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                            (uint32_t)(UINT64_C(0x40000000000) >> 12));
                CHECK(asi_direct_probe_collect_ex(&synth, &io, &t8020_res) ==
                      ASI_DIRECT_OK);
                CHECK(t8020_res.streams[0].attach_status ==
                      NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE);
            }
        }
    }

    /* M2 (T8112) via live ADT: vm-base 0x800000000, T8110 DART, SIDs 5/4/0. */
    {
        struct synth_adt_spec spec = {
            .chip_id = 0x8112u,
            .armio_parent_base = UINT64_C(0x200000000),
            .disp0_reg0_bus = UINT64_C(0x30000000),
            .disp0_reg0_len = UINT64_C(0x61c000),
            .dcp_compat = "iop,ascwrap-v4",
            .dcp_asc_bus = UINT64_C(0x31c00000),
            .dart_dcp_compat = "dart,t8110",
            .dart_disp0_compat = "dart,t8110",
            .has_vm_base = 1u,
            .vm_base = UINT64_C(0x800000000),
            .sid_dcp = 5u,
            .sid_scanout = 0u,
            .sid_piodma = 4u,
        };
        make_soc_windows(w, UINT64_C(0x230000000), UINT64_C(0x61c000),
                         UINT64_C(0x231320000), UINT64_C(0x231304000),
                         UINT64_C(0x23130c000), UINT64_C(0x231344000),
                         UINT64_C(0x231800000), UINT64_C(0x800000),
                         UINT64_C(0x23b3d0000), UINT64_C(0x4000));
        build_synth_adt(&adt, &spec);
        CHECK(asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        CHECK(asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        CHECK(synth.board_id == ASI_DCP_BOARD_DYNAMIC &&
              synth.dart_t8020 == 0u && synth.dart_t6000 == 0u &&
              synth.dart_gen3 == 0u && synth.asc_offset == 0x400000u &&
              synth.mailbox_offset == 0x408000u && synth.sid_dcp == 5u &&
              synth.sid_piodma == 4u && synth.dva_base == UINT64_C(0x800000000) &&
              synth.arena_base == UINT64_C(0x810000000));
    }

    /* M2 Pro (T6020), M3 base (T8122), A18 Pro (T8140), M5 Pro/Max (T6050/6051). */
    {
        static const struct {
            uint32_t chip_id;
            uint32_t expected_asc;
            uint32_t expected_mbox;
            uint8_t expected_sid_dcp;
            uint8_t expected_sid_piodma;
            uint8_t expected_range_inv;
            uint32_t expected_primary_slot;
        } socs[] = {
            {0x6020u, 0x400000u, 0x408000u, 5u, 4u, 0u, 0u},
            {0x6021u, 0x400000u, 0x408000u, 5u, 4u, 0u, 0u},
            {0x6022u, 0x400000u, 0x408000u, 5u, 4u, 0u, 0u},
            {0x8122u, 0x400000u, 0x408000u, 5u, 4u, 0u, 0u},
            {0x8140u, 0x600000u, 0x608000u, 23u, 16u, 1u, 2u},
            {0x6050u, 0x600000u, 0x608000u, 23u, 16u, 1u, 2u},
            {0x6051u, 0x600000u, 0x608000u, 23u, 16u, 1u, 2u},
        };
        make_soc_windows(w, UINT64_C(0x480000000), UINT64_C(0x690000),
                         UINT64_C(0x481320000), UINT64_C(0x481304000),
                         UINT64_C(0x48130c000), UINT64_C(0x481344000),
                         UINT64_C(0x482800000), UINT64_C(0x800000),
                         UINT64_C(0x504800000), UINT64_C(0xbc000));
        for (size_t i = 0; i < sizeof(socs) / sizeof(socs[0]); ++i) {
            memset(&hints, 0, sizeof(hints));
            hints.chip_id = socs[i].chip_id;
            CHECK(asi_dcp_board_synthesize_from_windows(
                w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
            CHECK(synth.board_id == ASI_DCP_BOARD_DYNAMIC &&
                  synth.asc_offset == socs[i].expected_asc &&
                  synth.mailbox_offset == socs[i].expected_mbox &&
                  synth.sid_dcp == socs[i].expected_sid_dcp &&
                  synth.sid_piodma == socs[i].expected_sid_piodma &&
                  synth.require_range_inv == socs[i].expected_range_inv &&
                  synth.primary_slot == socs[i].expected_primary_slot &&
                  synth.dva_base == UINT64_C(0x10000000000) &&
                  synth.arena_base == UINT64_C(0x10010000000));
            /* Live-update handover resolution for dynamic SoCs (T6050/T6051/T8140):
             * asi_dcp_board_lookup() returns NULL for DYNAMIC, while
             * asi_dcp_board_resolve_handover() adopts the validated dynamic family
             * and rejects cross-board or NULL handovers. */
            CHECK(asi_dcp_board_lookup(ASI_DCP_BOARD_DYNAMIC) == NULL);
            CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_DYNAMIC, &synth) ==
                  &synth);
            CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_DYNAMIC,
                                                 &asi_dcp_board_j813) == NULL);
            CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_J813, &synth) ==
                  NULL);
            CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_DYNAMIC, NULL) ==
                  NULL);
            CHECK(asi_dcp_board_resolve_handover(999u, &synth) == NULL);
        }
        /* Verified static sibling handover (J815 on J813 family) stays intact;
         * mismatched windows (J516c on J813 family) fail closed. */
        CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_J815,
                                             &asi_dcp_board_j813) ==
              &asi_dcp_board_j815);
        CHECK(asi_dcp_board_resolve_handover(ASI_DCP_BOARD_J516C,
                                             &asi_dcp_board_j813) == NULL);
    }

    /* M6+ shifted SKU (T8152): live ADT Gen3 DART + ASCWrap v8 post-office. */
    {
        struct synth_adt_spec spec = {
            .chip_id = 0x8152u,
            .armio_parent_base = UINT64_C(0x200000000),
            .disp0_reg0_bus = UINT64_C(0x94000000),
            .disp0_reg0_len = UINT64_C(0xd14000),
            .dcp_compat = "iop,ascwrap-v8",
            .dcp_asc_bus = UINT64_C(0x96e00000),
            .dcp_msgbox_bus = UINT64_C(0x126020000),
            .dcp_msgbox_len = UINT64_C(0x20000),
            .dcp_mbox_num = 5u,
            .dcp_using_po = "true",
            .dcp_using_alias = "true",
            .dart_dcp_compat = "dart,gen3",
            .dart_disp0_compat = "dart,gen3",
            .has_vm_base = 1u,
            .vm_base = UINT64_C(0x10000000000),
            .sid_dcp = 23u,
            .sid_scanout = 0u,
            .sid_piodma = 16u,
        };
        make_soc_windows(w, UINT64_C(0x294000000), UINT64_C(0xd14000),
                         UINT64_C(0x296240000), UINT64_C(0x296300000),
                         UINT64_C(0x296340000), UINT64_C(0x2963ac000),
                         UINT64_C(0x296800000), UINT64_C(0x7f4000),
                         UINT64_C(0x312800000), UINT64_C(0x1d4000));
        build_synth_adt(&adt, &spec);
        CHECK(asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        CHECK(asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        CHECK(synth.board_id == ASI_DCP_BOARD_DYNAMIC &&
              synth.dart_gen3 == 1u && synth.dart_t8020 == 0u &&
              synth.asc_v8_postoffice == 1u && synth.asc_offset == 0x600000u &&
              synth.mailbox_offset == 0u &&
              synth.postoffice_mbox_pa == UINT64_C(0x326020500) &&
              synth.postoffice_mbox_length == 0x80u);

        /* Non-alias bank adds +0x10000; non-postoffice aperture adds +0x80. */
        spec.dcp_using_po = "false";
        spec.dcp_using_alias = "false";
        build_synth_adt(&adt, &spec);
        CHECK(asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        CHECK(hints.postoffice_mbox_pa == UINT64_C(0x326030580));
    }

    /* Negative fail-closed gates (F1.2..F1.7). */
    {
        struct synth_adt_spec spec = {
            .chip_id = 0x6032u, /* T6032 M3 Ultra explicitly refused */
            .armio_parent_base = UINT64_C(0x200000000),
            .disp0_reg0_bus = UINT64_C(0x84000000),
            .disp0_reg0_len = UINT64_C(0x690000),
            .dcp_compat = "iop,ascwrap-v4",
            .dcp_asc_bus = UINT64_C(0x86c00000),
            .dart_dcp_compat = "dart,t8110",
            .dart_disp0_compat = "dart,t8110",
            .sid_dcp = 5u,
            .sid_scanout = 0u,
            .sid_piodma = 4u,
        };
        make_soc_windows(w, UINT64_C(0x480000000), UINT64_C(0x690000),
                         UINT64_C(0x481320000), UINT64_C(0x481304000),
                         UINT64_C(0x48130c000), UINT64_C(0x481344000),
                         UINT64_C(0x482800000), UINT64_C(0x800000),
                         UINT64_C(0x504800000), UINT64_C(0xbc000));

        /* T6032 refused in ADT and direct hints. */
        build_synth_adt(&adt, &spec);
        CHECK(!asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        memset(&hints, 0, sizeof(hints));
        hints.chip_id = 0x6032u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));

        /* Missing required ADT nodes refused. */
        spec.chip_id = 0x6020u;
        spec.omit_dcp = true;
        build_synth_adt(&adt, &spec);
        CHECK(!asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        spec.omit_dcp = false;
        spec.omit_disp0 = true;
        build_synth_adt(&adt, &spec);
        CHECK(!asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        spec.omit_disp0 = false;

        /* Disagreeing DART compatibles between dart-dcp and dart-disp0 refused. */
        spec.dart_disp0_compat = "dart,t8020";
        build_synth_adt(&adt, &spec);
        CHECK(!asi_dcp_dynamic_hints_from_adt(adt.data, adt.len, &hints));
        spec.dart_disp0_compat = "dart,t8110";

        /* Truncated ADT refused. */
        build_synth_adt(&adt, &spec);
        CHECK(!asi_dcp_dynamic_hints_from_adt(adt.data, adt.len / 2u, &hints));
        CHECK(!asi_dcp_dynamic_hints_from_adt(NULL, adt.len, &hints));

        /* NULL hints for unknown windows refused. */
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, NULL, &synth));

        /* Gen 13 without chip_id or dart_kind refused (T8020 vs T6000 ambiguity). */
        memset(&hints, 0, sizeof(hints));
        hints.gpu_gen = 13u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));

        /* Unknown generation / conflicting chip_id vs gpu_gen refused. */
        hints.gpu_gen = 0u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        hints.chip_id = 0x6020u;
        hints.gpu_gen = 17u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));

        /* Gen 18+ without valid post-office mailbox refused. */
        memset(&hints, 0, sizeof(hints));
        hints.chip_id = 0x8152u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));

        /* Truncated disp-3 refused. */
        memset(&hints, 0, sizeof(hints));
        hints.chip_id = 0x6050u;
        w[ASI_DIRECT_DISP_3].length = UINT64_C(0x608000);
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        w[ASI_DIRECT_DISP_3].length = UINT64_C(0x800000);

        /* Overlapping, unaligned, zero-length, or oversized _CRS windows refused. */
        w[ASI_DIRECT_DISP_1].start = w[ASI_DIRECT_DISP_0].start + 0x4000u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        w[ASI_DIRECT_DISP_1].start = UINT64_C(0x481320000);
        w[ASI_DIRECT_DISP_2].start += 0x1000u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        w[ASI_DIRECT_DISP_2].start -= 0x1000u;
        w[ASI_DIRECT_DISP_4].length = 0u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        w[ASI_DIRECT_DISP_4].length = UINT64_C(0xbc000);

        /* Invalid SID (> 15 on T6000) and duplicate scanout/piodma SID refused. */
        memset(&hints, 0, sizeof(hints));
        hints.chip_id = 0x6000u;
        hints.has_sid_dcp = 1u;
        hints.sid_dcp = 16u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
        hints.sid_dcp = 0u;
        hints.has_sid_scanout = 1u;
        hints.sid_scanout = 4u;
        hints.has_sid_piodma = 1u;
        hints.sid_piodma = 4u;
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));

        /* Misaligned dva_base refused. */
        memset(&hints, 0, sizeof(hints));
        hints.chip_id = 0x6020u;
        hints.has_dva_base = 1u;
        hints.dva_base = UINT64_C(0x10000004000);
        CHECK(!asi_dcp_board_synthesize_from_windows(
            w, ASI_DIRECT_RESOURCE_COUNT, &hints, &synth));
    }
}

int main(void)
{
    static struct fake f;
    uint16_t endian = 1;

    CHECK(*(uint8_t *)&endian == 1);
    g = &f;
    test_resources();
    test_allow_list();
    test_arena();
    test_null_board_fail_closed();
    test_dynamic_multisoc_synthesis();
    test_normal();
    test_unsupported_streams();
    test_bad_tables();
    test_truncation();
    test_ram_query_error();
    test_table_in_os_ram();
    test_register_error();
    test_ambiguous_framebuffer();
    {
        const struct asi_dcp_board_config *j815 =
            asi_dcp_board_lookup(ASI_DCP_BOARD_J815);
        CHECK(j815 != NULL);
        CHECK(j815->board_id == ASI_DCP_BOARD_J815);
        CHECK(j815->panel_width == 2880u && j815->panel_height == 1864u &&
              j815->panel_stride == 11520u && j815->panel_width_mm == 326u &&
              j815->panel_height_mm == 211u);
        /* J815 iBoot maps the DCP stream up to 0x10008224000, inside
         * J813's arena slot 4: the J815 arena must start above it. */
        {
            static uint64_t root[ASI_DIRECT_ROOT_ENTRIES];
            uint32_t busy = 0u;
            CHECK(j815->arena_base >= UINT64_C(0x10008224000));
            root[asi_direct_root_slot_ex(j815, UINT64_C(0x1000821c000))] = 1u;
            CHECK(asi_direct_arena_check_ex(&asi_dcp_board_j813, root, &busy) ==
                      ASI_DIRECT_ERR_AMBIGUOUS &&
                  busy == 4u);
            CHECK(asi_direct_arena_check_ex(j815, root, &busy) == ASI_DIRECT_OK);
        }
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(17039360)) ==
              &asi_dcp_board_j813);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(21479424)) ==
              &asi_dcp_board_j815);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(0x03f70000)) ==
              &asi_dcp_board_j813);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(0x04fa8000)) ==
              &asi_dcp_board_j815);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j516c,
                                                  UINT64_C(32000000)) ==
              &asi_dcp_board_j516c);
    }
    /* J313 (MacBookAir10,1, T8103, macOS 27.2.1 26B131) + T8020 DART contract */
    {
        const struct asi_dcp_board_config *j313 =
            asi_dcp_board_lookup(ASI_DCP_BOARD_J313);
        const struct asi_direct_range j313_in[ASI_DIRECT_RESOURCE_COUNT] = {
            {ASI_J313_DISP_4_BASE, ASI_J313_DISP_4_LENGTH},
            {ASI_J313_DISP_0_BASE, ASI_J313_DISP_0_LENGTH},
            {ASI_J313_DCP_DART_BASE, ASI_J313_DCP_DART_LENGTH},
            {ASI_J313_DISP_1_BASE, ASI_J313_DISP_1_LENGTH},
            {ASI_J313_DISP0_DART_BASE, ASI_J313_DISP0_DART_LENGTH},
            {ASI_J313_DISP_3_BASE, ASI_J313_DISP_3_LENGTH},
            {ASI_J313_DISP_2_BASE, ASI_J313_DISP_2_LENGTH},
        };
        struct asi_direct_range j313_out[ASI_DIRECT_RESOURCE_COUNT];
        static uint64_t j313_root[ASI_DIRECT_ROOT_ENTRIES];
        uint32_t busy = 0u;

        CHECK(j313 == &asi_dcp_board_j313);
        CHECK(j313->board_id == ASI_DCP_BOARD_J313 &&
              j313->proto == ASI_DCP_PROTO_V27_2 && j313->dart_t8020 == 1u &&
              j313->require_range_inv == 0u);
        CHECK(j313->sid_dcp == 0u && j313->sid_piodma == 4u &&
              j313->sid_scanout == 0u);
        CHECK(j313->dva_base == 0u && j313->arena_base == UINT64_C(0xc0000000) &&
              j313->arena_length == UINT64_C(0x10000000));
        CHECK(j313->d411_reg_count == 7u &&
              j313->d411_regs[0].start == UINT64_C(0x230000000) &&
              j313->d411_regs[0].length == UINT64_C(0x3e8000) &&
              j313->d411_regs[5].start == UINT64_C(0x23b738000) &&
              j313->d411_regs[5].length == UINT64_C(0x1000) &&
              j313->d411_regs[6].start == UINT64_C(0x23bc3c000) &&
              j313->d411_regs[6].length == UINT64_C(0x1000));
        CHECK(j313->bw_scratch_addr == UINT64_C(0x23b738014) &&
              j313->bw_doorbell_addr == 0u);
        CHECK(j313->clock_count == 2u &&
              j313->clocks_hz[0] == UINT64_C(533333328) &&
              j313->clocks_hz[1] == 0u);
        CHECK(j313->primary_slot == 0u && j313->cursor_slot == 1u);
        CHECK(j313->panel_width == 2560u && j313->panel_height == 1600u &&
              j313->panel_stride == 10240u && j313->panel_width_mm == 286u &&
              j313->panel_height_mm == 179u && j313->panel_max_nits == 420u &&
              j313->panel_peak_nits == 420u &&
              j313->preferred_refresh_hz == 60u);
        CHECK(asi_dcp_board_detect_from_windows(j313_in,
                                                ASI_DIRECT_RESOURCE_COUNT) ==
              &asi_dcp_board_j313);
        CHECK(asi_direct_resources_validate_ex(j313, j313_in,
                                               ASI_DIRECT_RESOURCE_COUNT, 0,
                                               j313_out) == ASI_DIRECT_OK);
        CHECK(j313_out[ASI_DIRECT_DISP_3].start == ASI_J313_DISP_3_BASE &&
              j313_out[ASI_DIRECT_DISP0_DART].start ==
                  ASI_J313_DISP0_DART_BASE &&
              j313_out[ASI_DIRECT_DCP_DART].start == ASI_J313_DCP_DART_BASE);
        CHECK(asi_dcp_board_refine_from_fb_length(j313, UINT64_C(16384000)) ==
              j313);

        /* T8020 probe offset allow-list rejects T8110 registers and accepts T8020 */
        CHECK(asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                 0x400044u));
        CHECK(asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                 0x408114u));
        CHECK(!asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                  0x600044u));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET + 16u * 4u));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 1u));

        /* 32-bit T8020 root slot & arena checks */
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0xc0000000)) == 96u);
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0xcfffffff)) == 103u);
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0x100000000)) ==
              UINT32_MAX);
        memset(j313_root, 0, sizeof(j313_root));
        j313_root[0] = 1u;
        j313_root[15] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
              ASI_DIRECT_OK);
        j313_root[96] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
                  ASI_DIRECT_ERR_AMBIGUOUS &&
              busy == 96u);
        j313_root[96] = 0u;
        j313_root[103] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
                  ASI_DIRECT_ERR_AMBIGUOUS &&
              busy == 103u);

        /* Synthetic T8020 probe replay: sid_dcp==0 and sid_scanout==0 on separate
         * DARTs, T8020 PTE format (PA in bits 39:14, 36-bit PA), garbage past
         * entry 127 ignored. */
        {
            uint64_t r0_pa, r4_pa, rd_pa, l0_pa, l4_pa, ld_pa;
            uint64_t *r0, *r4, *rd, *l0, *l4, *ld;
            uint64_t t8020_pte = 0;
            const uint64_t j313_fb_pa = UINT64_C(0x880000000);
            const uint32_t j313_fb_pages = 1000u; /* 2560x1600x4 = 0xfa0000 */
            struct asi_direct_probe_io io;

            memset(g, 0, sizeof(*g));
            g->board = j313;
            g->fail_map_pa = UINT64_MAX;
            g->ram_error_pa = UINT64_MAX;
            set_reg(g, ASI_DIRECT_DISP_3, j313->asc_offset + 0x44u, 0x10u);
            set_reg(g, ASI_DIRECT_DISP_3, j313->asc_offset + 0x48u, 0x1u);
            set_reg(g, ASI_DIRECT_DISP_3, j313->mailbox_offset + 0x110u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP_3, j313->mailbox_offset + 0x114u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET, 1u);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET, 1u);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);

            r0 = new_table(g, &r0_pa);
            l0 = new_table(g, &l0_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, l0_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            r0[1] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            /* Non-zero garbage past 4 GiB (entry 128) must be ignored by T8020 walk */
            r0[128] = UINT64_C(0xdeadbeef00000001);
            for (uint32_t i = 0; i < j313_fb_pages; ++i) {
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                            j313_fb_pa + i * PAGE, 0,
                                            &l0[i]) == NTASI_DART_OK);
            }

            r4 = new_table(g, &r4_pa);
            l4 = new_table(g, &l4_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, l4_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            r4[2] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                        UINT64_C(0x890000000), 0, &l4[0]) ==
                  NTASI_DART_OK);

            rd = new_table(g, &rd_pa);
            ld = new_table(g, &ld_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, ld_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            rd[1] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            for (uint32_t i = 0; i < j313_fb_pages; ++i) {
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                            j313_fb_pa + i * PAGE, 0,
                                            &ld[i]) == NTASI_DART_OK);
            }

            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r0_pa >> 12));
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET + 16u * 4u,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r4_pa >> 12));
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE |
                        NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DAPF);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(rd_pa >> 12));

            io = io_for(g);
            CHECK(asi_direct_probe_collect_ex(j313, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(g->foreign_reads == 0 && g->maps == g->unmaps);
            CHECK(result.streams[0].dart_role == ASI_DIRECT_DISP0_DART &&
                  result.streams[0].sid == 0u &&
                  result.streams[0].attach_status == 0 &&
                  result.streams[0].walked == 1u &&
                  result.streams[0].pa_width == 36u &&
                  result.streams[0].root_physical == r0_pa);
            CHECK(result.streams[1].dart_role == ASI_DIRECT_DISP0_DART &&
                  result.streams[1].sid == 4u &&
                  result.streams[1].attach_status == 0 &&
                  result.streams[1].walked == 1u &&
                  result.streams[1].root_physical == r4_pa);
            CHECK(result.streams[2].dart_role == ASI_DIRECT_DCP_DART &&
                  result.streams[2].sid == 0u &&
                  result.streams[2].attach_status == 0 &&
                  result.streams[2].walked == 1u &&
                  result.streams[2].root_physical == rd_pa);
            CHECK(result.fb_status == ASI_DIRECT_OK &&
                  result.fb_iova == UINT64_C(0x2000000) &&
                  result.fb_physical_address == j313_fb_pa &&
                  result.fb_length == (uint64_t)j313_fb_pages * PAGE);

            /* T8020 attach negative gates: BYPASS_DART, unaligned TTBR, busy */
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE |
                        NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DART);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID | 0x1u); /* 4 KiB only */
            CHECK(asi_direct_probe_collect_ex(j313, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(result.streams[1].attach_status ==
                  NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR);
            CHECK(result.streams[2].attach_status ==
                  NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE);
        }

        /* M4 family (T8132 J713/J715/J604 and T6040/T6041 J614s/J616s/J614c/J616c)
         * resource contract, lookup, detection, and framebuffer refinement. */
        {
            const struct asi_dcp_board_config *j713 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J713);
            const struct asi_dcp_board_config *j715 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J715);
            const struct asi_dcp_board_config *j604 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J604);
            const struct asi_dcp_board_config *j614s =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J614S);
            const struct asi_dcp_board_config *j616s =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J616S);
            const struct asi_dcp_board_config *j614c =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J614C);
            const struct asi_dcp_board_config *j616c =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J616C);
            struct asi_direct_range norm[ASI_DIRECT_RESOURCE_COUNT];

            CHECK(j713 == &asi_dcp_board_j713 && j715 == &asi_dcp_board_j715 &&
                  j604 == &asi_dcp_board_j604 && j614s == &asi_dcp_board_j614s &&
                  j616s == &asi_dcp_board_j616s && j614c == &asi_dcp_board_j614c &&
                  j616c == &asi_dcp_board_j616c);
            CHECK(asi_dcp_board_detect_from_windows(
                      j713->windows, ASI_DIRECT_RESOURCE_COUNT) == j713);
            CHECK(asi_dcp_board_detect_from_windows(
                      j616s->windows, ASI_DIRECT_RESOURCE_COUNT) == j614s);
            CHECK(asi_direct_resources_validate_ex(
                      j713, j713->windows, ASI_DIRECT_RESOURCE_COUNT, 0,
                      norm) == ASI_DIRECT_OK);
            CHECK(asi_direct_resources_validate_ex(
                      j616s, j616s->windows, ASI_DIRECT_RESOURCE_COUNT, 0,
                      norm) == ASI_DIRECT_OK);
            /* T604x _CRS disp-0 is disjoint from disp-1 while D411 keeps full 0x4000000. */
            CHECK(j616s->windows[ASI_DIRECT_DISP_0].start +
                      j616s->windows[ASI_DIRECT_DISP_0].length <=
                  j616s->windows[ASI_DIRECT_DISP_1].start);
            CHECK(j616s->d411_regs[0].length == ASI_T604X_DISP_0_D411_LENGTH);
            CHECK(j616s->bw_scratch_addr == ASI_T604X_BW_SCRATCH_BASE);
            /* FB-length refinement within shared window families. */
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j713->panel_stride * j713->panel_height) == j713);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j715->panel_stride * j715->panel_height) == j715);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j604->panel_stride * j604->panel_height) == j604);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614s, (uint64_t)j614s->panel_stride * j614s->panel_height) == j614s);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614s, (uint64_t)j616s->panel_stride * j616s->panel_height) == j616s);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614c, (uint64_t)j616c->panel_stride * j616c->panel_height) == j616c);
        }

        /* Unified DCP mailbox resolution from _CRS windows across all known
         * families + dynamic M1-M5 derivation + fail-closed invalid cases. */
        {
            uint64_t mbox_pa = 0u;
            uint32_t mbox_len = 0u;
            uint8_t postoffice = 0xffu;
            struct asi_direct_range synthetic[ASI_DIRECT_RESOURCE_COUNT];

            /* Known boards resolve exact mailbox without depending on gpu_gen. */
            CHECK(asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j516c.windows, ASI_DIRECT_RESOURCE_COUNT,
                      0u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(mbox_pa == ASI_J516C_DISP_3_BASE + ASI_J516C_MAILBOX_OFFSET);
            CHECK(mbox_len == 0x4000u && postoffice == 0u);

            CHECK(asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j813.windows, ASI_DIRECT_RESOURCE_COUNT,
                      0u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(mbox_pa == ASI_J813_DISP_3_BASE + ASI_J813_MAILBOX_OFFSET);
            CHECK(mbox_len == 0x4000u && postoffice == 0u);

            /* Post-office boards (e.g. J804 / Gen 18+) MUST NOT fall back to a
             * hardcoded postoffice_mbox_pa when only the 7 display windows are
             * given: the caller must thread the _CRS post-office window as [7]. */
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j804.windows, ASI_DIRECT_RESOURCE_COUNT,
                      0u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j804.windows, ASI_DIRECT_RESOURCE_COUNT,
                      18u, &mbox_pa, &mbox_len, &postoffice));

            {
                struct asi_direct_range po_windows[ASI_DIRECT_RESOURCE_COUNT + 1u];

                memcpy(po_windows, asi_dcp_board_j804.windows,
                       sizeof(asi_dcp_board_j804.windows));
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = ASI_J804_POSTOFFICE_MBOX_BASE;
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = ASI_J804_POSTOFFICE_MBOX_LENGTH;
                CHECK(asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          0u, &mbox_pa, &mbox_len, &postoffice));
                CHECK(mbox_pa == ASI_J804_POSTOFFICE_MBOX_BASE);
                CHECK(mbox_len == ASI_J804_POSTOFFICE_MBOX_LENGTH && postoffice == 1u);

                /* Shifted _CRS post-office PA overrides static J804 address. */
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = UINT64_C(0x326020500);
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x80u;
                CHECK(asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          0u, &mbox_pa, &mbox_len, &postoffice));
                CHECK(mbox_pa == UINT64_C(0x326020500) && mbox_len == 0x80u &&
                      postoffice == 1u);

                /* Shifted unknown Gen 18+ board with _CRS post-office window. */
                memset(po_windows, 0, sizeof(po_windows));
                po_windows[ASI_DIRECT_DISP_3].start = UINT64_C(0x390000000);
                po_windows[ASI_DIRECT_DISP_3].length = UINT64_C(0x800000);
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = UINT64_C(0x326020600);
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x80u;
                CHECK(asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          18u, &mbox_pa, &mbox_len, &postoffice));
                CHECK(mbox_pa == UINT64_C(0x326020600) && mbox_len == 0x80u &&
                      postoffice == 1u);

                /* Negative guards: misaligned, undersized, oversized, zero, or
                 * non-postoffice board passing an 8th window must fail closed. */
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = UINT64_C(0x326020640);
                CHECK(!asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          18u, &mbox_pa, &mbox_len, &postoffice));
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = UINT64_C(0x326020600);
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x40u;
                CHECK(!asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          18u, &mbox_pa, &mbox_len, &postoffice));
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x8000u;
                CHECK(!asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          18u, &mbox_pa, &mbox_len, &postoffice));
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = 0u;
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x80u;
                CHECK(!asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          18u, &mbox_pa, &mbox_len, &postoffice));
                memcpy(po_windows, asi_dcp_board_j516c.windows,
                       sizeof(asi_dcp_board_j516c.windows));
                po_windows[ASI_DIRECT_RESOURCE_COUNT].start = UINT64_C(0x326020600);
                po_windows[ASI_DIRECT_RESOURCE_COUNT].length = 0x80u;
                CHECK(!asi_dcp_resolve_mailbox_from_windows(
                          po_windows, ASI_DIRECT_RESOURCE_COUNT + 1u,
                          15u, &mbox_pa, &mbox_len, &postoffice));
            }

            CHECK(asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j614s.windows, ASI_DIRECT_RESOURCE_COUNT,
                      0u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(mbox_pa == ASI_T604X_DISP_3_BASE + ASI_T604X_MAILBOX_OFFSET);
            CHECK(mbox_len == 0x4000u && postoffice == 0u);

            /* Unknown SoC windows (e.g. M1 Pro T6000 / M2 Pro T6020 / M5 Pro T6050):
             * derive strictly from _CRS disp-3, never falling back to J813 PA. */
            memset(synthetic, 0, sizeof(synthetic));
            synthetic[ASI_DIRECT_DISP_3].start = UINT64_C(0x38b800000);
            synthetic[ASI_DIRECT_DISP_3].length = UINT64_C(0x800000);
            CHECK(asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      13u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(mbox_pa == UINT64_C(0x38bc08000) && mbox_len == 0x4000u &&
                  postoffice == 0u);

            synthetic[ASI_DIRECT_DISP_3].start = UINT64_C(0x482800000);
            synthetic[ASI_DIRECT_DISP_3].length = UINT64_C(0x800000);
            CHECK(asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      17u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(mbox_pa == UINT64_C(0x482e08000) && mbox_len == 0x4000u &&
                  postoffice == 0u);

            /* Fail closed: Gen 18+ unknown windows, unknown gpu_gen, truncated
             * disp-3, zero disp-3, overflow, wrong count, or NULL pointers. */
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      18u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      0u, &mbox_pa, &mbox_len, &postoffice));
            synthetic[ASI_DIRECT_DISP_3].length = UINT64_C(0x608000);
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      17u, &mbox_pa, &mbox_len, &postoffice));
            synthetic[ASI_DIRECT_DISP_3].start = 0u;
            synthetic[ASI_DIRECT_DISP_3].length = UINT64_C(0x800000);
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      15u, &mbox_pa, &mbox_len, &postoffice));
            synthetic[ASI_DIRECT_DISP_3].start = UINT64_MAX - 0x1000u;
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      synthetic, ASI_DIRECT_RESOURCE_COUNT,
                      15u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      NULL, ASI_DIRECT_RESOURCE_COUNT,
                      15u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j516c.windows, ASI_DIRECT_RESOURCE_COUNT - 1u,
                      15u, &mbox_pa, &mbox_len, &postoffice));
            CHECK(!asi_dcp_resolve_mailbox_from_windows(
                      asi_dcp_board_j516c.windows, ASI_DIRECT_RESOURCE_COUNT,
                      15u, NULL, &mbox_len, &postoffice));
        }

        /* J714s (T6050) 4-level (3-table) T8110 DART handoff replay. */
        {
            const struct asi_dcp_board_config *j714s = &asi_dcp_board_j714s;
            uint64_t l0_0_pa, l1_0_pa, l2_0_pa;
            uint64_t l0_16_pa, l1_16_pa, l2_16_pa;
            uint64_t l0_23_pa, l1_23_pa, l2_23_pa;
            uint64_t *l0_0, *l1_0, *l2_0;
            uint64_t *l0_16, *l1_16, *l2_16;
            uint64_t *l0_23, *l1_23, *l2_23;
            const uint32_t j714s_fb_pages = 1449u; /* ~23.7 MiB >= 8 MiB */
            const uint64_t j714s_fb_pa = UINT64_C(0x105d310c000);
            const uint32_t top_idx = (uint32_t)(j714s->dva_base >> 36);
            struct asi_direct_probe_io io;

            CHECK(j714s->dart_four_level == 1u && top_idx == 16u);
            memset(g, 0, sizeof(*g));
            g->board = j714s;
            g->fail_map_pa = UINT64_MAX;
            g->ram_error_pa = UINT64_MAX;
            set_reg(g, ASI_DIRECT_DISP_3, j714s->asc_offset + 0x44u, 0x10u);
            set_reg(g, ASI_DIRECT_DISP_3, j714s->asc_offset + 0x48u, 0xecu);
            set_reg(g, ASI_DIRECT_DISP_3, j714s->mailbox_offset + 0x110u,
                    0x0002ee01u);
            set_reg(g, ASI_DIRECT_DISP_3, j714s->mailbox_offset + 0x114u,
                    0x0002aa01u);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET, 0x7e323010u);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET, 0x2a2a0204u);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET, 0x00021020u);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET, 0x1e313020u);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET, 0x2a2a0204u);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET, 0x00010020u);

            l0_0 = new_table(g, &l0_0_pa);
            l1_0 = new_table(g, &l1_0_pa);
            l2_0 = new_table(g, &l2_0_pa);
            l0_0[top_idx] = pte(l1_0_pa);
            l1_0[1] = pte(l2_0_pa);
            for (uint32_t i = 0; i < j714s_fb_pages; ++i)
                l2_0[i] = pte(j714s_fb_pa + (uint64_t)i * PAGE);

            l0_16 = new_table(g, &l0_16_pa);
            l1_16 = new_table(g, &l1_16_pa);
            l2_16 = new_table(g, &l2_16_pa);
            l0_16[top_idx] = pte(l1_16_pa);
            l1_16[0] = pte(l2_16_pa);
            l2_16[0] = pte(UINT64_C(0x890000000));

            l0_23 = new_table(g, &l0_23_pa);
            l1_23 = new_table(g, &l1_23_pa);
            l2_23 = new_table(g, &l2_23_pa);
            l0_23[top_idx] = pte(l1_23_pa);
            l1_23[1] = pte(l2_23_pa);
            for (uint32_t i = 0; i < j714s_fb_pages; ++i)
                l2_23[i] = pte(j714s_fb_pa + (uint64_t)i * PAGE);

            set_reg(g, ASI_DIRECT_DISP0_DART, tcr_offset(0), 0x9u);
            set_reg(g, ASI_DIRECT_DISP0_DART, ttbr_offset(0), ttbr(l0_0_pa));
            set_reg(g, ASI_DIRECT_DISP0_DART, tcr_offset(16), 0x9u);
            set_reg(g, ASI_DIRECT_DISP0_DART, ttbr_offset(16), ttbr(l0_16_pa));
            set_reg(g, ASI_DIRECT_DCP_DART, tcr_offset(23), 0x9u);
            set_reg(g, ASI_DIRECT_DCP_DART, ttbr_offset(23), ttbr(l0_23_pa));

            io = io_for(g);
            CHECK(asi_direct_probe_collect_ex(j714s, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(g->foreign_reads == 0 && g->maps == g->unmaps);
            CHECK(result.streams[0].attach_status == 0 &&
                  result.streams[0].walked == 1u &&
                  result.streams[0].root_physical == l1_0_pa);
            CHECK(result.streams[1].attach_status == 0 &&
                  result.streams[1].walked == 1u &&
                  result.streams[1].root_physical == l1_16_pa);
            CHECK(result.streams[2].attach_status == 0 &&
                  result.streams[2].walked == 1u &&
                  result.streams[2].root_physical == l1_23_pa);
            CHECK(result.fb_status == ASI_DIRECT_OK &&
                  result.fb_iova == ASI_J714S_DVA_BASE +
                                        UINT64_C(0x2000000) &&
                  result.fb_physical_address == j714s_fb_pa &&
                  result.fb_length == (uint64_t)j714s_fb_pages * PAGE);
        }
    }
    puts("apple-display-j813: resource contract and read-only probe replay "
         "passed");
    return 0;
}
