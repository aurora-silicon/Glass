/* SPDX-License-Identifier: MIT */
/*
 * Failure-mode tests for P0-41 Centauri/N1 platform & PCIe unification:
 *   - FM-41.1: M6+ N1 chips (0x8162, 0x6060, 0x6052) and non-25G76 firmware
 *              profiles accepted; non-N1 Broadcom chips (0x8103, 0x6031),
 *              zero profile, zero board, and >0xff board rejected.
 *   - FM-41.2: Gen3 DART (0x300) accepted when CEN_CORE_PROFILE_GEN3 is set
 *              or on 0x8152 or M6+ SoCs; rejected on known Gen2-only 0x8142
 *              without CEN_CORE_PROFILE_GEN3; bogus DART versions (0x0ff,
 *              0x400) always rejected.
 *   - FM-41.3: Non-0x24/0x26 T8142 board-id (e.g. 0x28) accepted cleanly.
 *   - FM-41.4: Apple root-port DIDs 0x1000..0x10ff accepted even when
 *              p->t8152 == 0; non-106b VID or DID outside 0x1000..0x10ff
 *              rejected.
 *   - FM-41.5: Centauri BT PCI ID 106b:1181 accepted alongside 106b:1903 on
 *              function 2; wrong function IDs rejected.
 */
#include "../CentauriPlatformCore.h"
#include "../CentauriPcieCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int gFailures = 0;

static void
Check(int Condition, const char *Message)
{
    if (!Condition) {
        fprintf(stderr, "FAIL: %s\n", Message);
        gFailures++;
    }
}

/* ---- Minimal DART stub for cen_core_init() admission checks ---- */
struct dart_stub {
    uint32_t regs[0x20000 / 4];
    void *allocs[16];
    unsigned alloc_count;
    uint64_t next_pa;
    unsigned gen3_tlbi_calls;
};

static int
stub_alloc(void *ctx, size_t bytes, struct cen_memory *out)
{
    struct dart_stub *s = (struct dart_stub *)ctx;
    void *p;
    if (s->alloc_count >= 16u) {
        return -1;
    }
    p = aligned_alloc(CEN_CORE_PAGE, bytes);
    if (!p) {
        return -1;
    }
    s->allocs[s->alloc_count++] = p;
    out->va = p;
    out->pa = s->next_pa;
    s->next_pa += bytes + CEN_CORE_PAGE;
    out->size = bytes;
    out->token = p;
    return 0;
}

static void
stub_release(void *ctx, struct cen_memory *m)
{
    (void)ctx;
    free(m->token);
}

static int
stub_read32(void *ctx, enum cen_space space, unsigned fn, uint32_t off, uint32_t *val)
{
    struct dart_stub *s = (struct dart_stub *)ctx;
    (void)fn;
    if (space == CEN_DART && off < 0x20000u && (off & 3u) == 0u) {
        *val = s->regs[off / 4u];
        return 0;
    }
    *val = 0u;
    return 0;
}

static int
stub_write32(void *ctx, enum cen_space space, unsigned fn, uint32_t off, uint32_t val)
{
    struct dart_stub *s = (struct dart_stub *)ctx;
    (void)fn;
    if (space == CEN_DART) {
        if (off == CEN_DART_GEN3_TLBI_REG) {
            s->gen3_tlbi_calls++;
            return 0;
        }
        if (off < 0x20000u && (off & 3u) == 0u) {
            s->regs[off / 4u] = val;
            return 0;
        }
    }
    return 0;
}

static int stub_ok0(void *ctx) { (void)ctx; return 0; }
static void stub_delay(void *ctx, unsigned ms) { (void)ctx; (void)ms; }
static int stub_quiet(void *ctx, int fn) { (void)ctx; (void)fn; return 0; }
static int stub_prepare(void *ctx, unsigned fn, uint64_t a) { (void)ctx; (void)fn; (void)a; return 0; }
static int stub_auth(void *ctx, const void *fw, size_t n) { (void)ctx; (void)fw; (void)n; return 0; }

static int
RunDartInit(uint32_t chip, uint32_t board, uint32_t profile, uint32_t dartVer,
            unsigned *tlbiCallsOut)
{
    struct dart_stub *s = (struct dart_stub *)calloc(1u, sizeof(*s));
    struct cen_core *c = (struct cen_core *)calloc(1u, sizeof(*c));
    struct cen_host host = {
        s, stub_alloc, stub_release, stub_read32, stub_write32,
        stub_ok0, stub_delay, stub_quiet, stub_prepare, stub_ok0, stub_auth,
        NULL
    };
    struct cen_config cfg = {
        chip, board, profile, { 0x100u, 0x101u, 0x102u }, 0u, 0x20000000u, 0u
    };
    int rc;

    s->next_pa = UINT64_C(0x10000000000);
    s->regs[0] = 14u << 24;
    s->regs[8 / 4] = (42u << 24) | (40u << 16) | dartVer;
    s->regs[12 / 4] = 19u;

    rc = cen_core_init(c, &host, &cfg);
    if (tlbiCallsOut != NULL) {
        *tlbiCallsOut = s->gen3_tlbi_calls;
    }
    if (rc == CEN_OK) {
        (void)cen_core_shutdown(c);
    } else {
        for (unsigned i = 0u; i < s->alloc_count; ++i) {
            free(s->allocs[i]);
        }
    }
    free(c);
    free(s);
    return rc;
}

static void
TestPlatformCoreUnification(void)
{
    unsigned tlbi = 0u;

    /* FM-41.1 + FM-41.2: M6+ SoCs (0x8162, 0x6060) with new profile & Gen3/Gen2 DART */
    Check(RunDartInit(0x8162u, 0x22u, 0x32364131u | CEN_CORE_PROFILE_GEN3, 0x300u, &tlbi) == CEN_OK &&
              tlbi >= 1u,
          "M6 0x8162 with new profile + CEN_CORE_PROFILE_GEN3 + Gen3 DART 0x300 accepted");
    Check(RunDartInit(0x6060u, 0x30u, 0x32364131u, 0x204u, &tlbi) == CEN_OK && tlbi == 0u,
          "M6 Pro 0x6060 with Gen2 DART 0x204 accepted");
    Check(RunDartInit(0x6060u, 0x30u, 0x32364131u, 0x300u, &tlbi) == CEN_OK && tlbi >= 1u,
          "M6 Pro 0x6060 with Gen3 DART 0x300 accepted");

    /* FM-41.3: Non-0x24/0x26 T8142 board-id accepted */
    Check(RunDartInit(0x8142u, 0x28u, CEN_CORE_PROFILE, 0x204u, &tlbi) == CEN_OK,
          "T8142 non-0x24/0x26 board 0x28 accepted");

    /* FM-41.2: Known Gen2-only T8142 without GEN3 flag rejects 0x300; bogus DART rejected */
    Check(RunDartInit(0x8142u, 0x24u, CEN_CORE_PROFILE, 0x300u, &tlbi) == CEN_IDENTITY,
          "T8142 without GEN3 flag rejects DART 0x300");
    Check(RunDartInit(0x8162u, 0x22u, CEN_CORE_PROFILE, 0x0ffu, &tlbi) == CEN_IDENTITY,
          "DART version 0x0ff rejected");
    Check(RunDartInit(0x8162u, 0x22u, CEN_CORE_PROFILE | CEN_CORE_PROFILE_GEN3, 0x400u, &tlbi) == CEN_IDENTITY,
          "DART version 0x400 rejected");

    /* FM-41.1: Non-N1 Broadcom chips & zero profile / invalid boards rejected */
    Check(RunDartInit(0x8103u, 0x24u, CEN_CORE_PROFILE, 0x204u, &tlbi) == CEN_IDENTITY,
          "M1 Broadcom 0x8103 rejected");
    Check(RunDartInit(0x6031u, 0x22u, CEN_CORE_PROFILE, 0x204u, &tlbi) == CEN_IDENTITY,
          "M3 Max Broadcom 0x6031 rejected");
    Check(RunDartInit(0x8142u, 0x24u, 0u, 0x204u, &tlbi) == CEN_IDENTITY,
          "zero firmware profile rejected");
    Check(RunDartInit(0x8142u, 0u, CEN_CORE_PROFILE, 0x204u, &tlbi) == CEN_IDENTITY,
          "zero board-id rejected");
    Check(RunDartInit(0x8142u, 0x100u, CEN_CORE_PROFILE, 0x204u, &tlbi) == CEN_IDENTITY,
          "board-id > 0xff rejected");
}

/* ---- Minimal PCIe stub for root-port DID range and BT PCI ID 106b:1181 ---- */
struct pcie_stub {
    uint32_t cfg[4][1024];
    uint32_t pad;
};

static int
pcie_rd(void *ctx, enum cen_pcie_space s, unsigned f, uint32_t off, unsigned w, uint32_t *out)
{
    struct pcie_stub *m = (struct pcie_stub *)ctx;
    uint32_t v = 0u;
    if (s == CEN_ECAM) {
        v = m->cfg[f][off / 4u];
        if (f < 3u && off == 0x10u && v == 0xffffffffu) {
            v = 0xffff0004u;
        }
    } else if (s == CEN_PAD) {
        v = m->pad;
    }
    *out = (w == 2u) ? ((v >> ((off & 2u) * 8u)) & 0xffffu) : v;
    return 0;
}

static int
pcie_wr(void *ctx, enum cen_pcie_space s, unsigned f, uint32_t off, unsigned w, uint32_t v)
{
    struct pcie_stub *m = (struct pcie_stub *)ctx;
    if (s == CEN_ECAM) {
        uint32_t *r = &m->cfg[f][off / 4u];
        if (w == 2u) {
            unsigned sh = (off & 2u) * 8u;
            *r = (*r & ~(0xffffu << sh)) | (v << sh);
        } else {
            *r = v;
        }
    } else if (s == CEN_PAD) {
        m->pad = v;
    }
    return 0;
}

static void pcie_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static void
InitPcieStub(struct pcie_stub *m, uint32_t rootId, uint32_t btId)
{
    memset(m, 0, sizeof(*m));
    m->pad = 3u;
    m->cfg[3][0] = rootId;
    m->cfg[3][0x34 / 4] = 0x80u;
    m->cfg[3][0x80 / 4] = 0x10u;
    m->cfg[3][0x90 / 4] = 0x00100000u;
    m->cfg[3][0x18 / 4] = 0x00010100u;

    m->cfg[0][0] = 0x1900106bu;
    m->cfg[1][0] = 0x1902106bu;
    m->cfg[2][0] = btId;
    for (unsigned f = 0u; f < 3u; ++f) {
        m->cfg[f][0x10 / 4] = 0x80000004u + f * 0x200000u;
        m->cfg[f][0x34 / 4] = 0x40u;
        m->cfg[f][0x40 / 4] = 0x8001u;
        m->cfg[f][0x80 / 4] = 0xa010u;
        m->cfg[f][0x84 / 4] = 0x10000000u;
        m->cfg[f][0xa0 / 4] = 0x00800005u;
    }
}

static void
TestPcieCoreUnification(void)
{
    struct pcie_stub m;
    struct cen_pcie p;
    struct cen_pcie_io io = { &m, pcie_rd, pcie_wr, pcie_delay, NULL, NULL };

    /* FM-41.4: Non-0x100c Apple root port DIDs accepted even when t8152 == 0 */
    const uint32_t goodRoots[] = { 0x1000106bu, 0x100b106bu, 0x100c106bu, 0x100d106bu, 0x10ff106bu };
    for (size_t i = 0u; i < sizeof(goodRoots) / sizeof(goodRoots[0]); ++i) {
        memset(&p, 0, sizeof(p));
        p.t8152 = 0u;
        InitPcieStub(&m, goodRoots[i], 0x1903106bu);
        Check(cen_pcie_init(&p, &io) == 0, "Apple root port DID in 0x1000..0x10ff accepted with t8152=0");
    }

    /* Bad root port VID/DID rejected */
    const uint32_t badRoots[] = { 0x0fff106bu, 0x1100106bu, 0x100c14e4u, 0x00000000u };
    for (size_t i = 0u; i < sizeof(badRoots) / sizeof(badRoots[0]); ++i) {
        memset(&p, 0, sizeof(p));
        p.t8152 = 0u;
        InitPcieStub(&m, badRoots[i], 0x1903106bu);
        Check(cen_pcie_init(&p, &io) != 0, "invalid root port VID/DID rejected");
    }

    /* FM-41.5: BT PCI ID 106b:1181 accepted alongside 106b:1903 in cold & prepare */
    memset(&p, 0, sizeof(p));
    InitPcieStub(&m, 0x100d106bu, 0x1181106bu);
    Check(cen_pcie_init(&p, &io) == 0, "init succeeds with root 106b:100d and BT 106b:1181");
    Check(cen_pcie_cold(&p) == 0, "cen_pcie_cold accepts BT 106b:1181");
    Check(cen_pcie_prepare(&p, 2u, 0x20000800u) == 0, "cen_pcie_prepare accepts BT 106b:1181");

    /* Wrong BT PCI ID rejected */
    memset(&p, 0, sizeof(p));
    InitPcieStub(&m, 0x100c106bu, 0x1904106bu);
    Check(cen_pcie_init(&p, &io) == 0, "init Control ok before BT check");
    Check(cen_pcie_cold(&p) != 0, "cen_pcie_cold rejects bogus BT DID 106b:1904");
    Check(cen_pcie_prepare(&p, 2u, 0x20000800u) != 0, "cen_pcie_prepare rejects bogus BT DID 106b:1904");
}

static void
TestLiveBoardIdFailClosed(void)
{
    uint32_t outBoard = 0x5au;

    /* Valid live ADT board-ids across N1 Macs:
     * J813=0x24, J815=0x26, J804=0x22, J873g=0x24, J714s=0x08, J716c=0x0e,
     * K114s=0x14, K116s=0x16, plus boundary values 0x01 and 0xff. */
    const uint32_t validBoards[] = { 0x01u, 0x08u, 0x0eu, 0x14u, 0x16u, 0x22u, 0x24u, 0x26u, 0xffu };
    for (size_t i = 0u; i < sizeof(validBoards) / sizeof(validBoards[0]); ++i) {
        outBoard = 0u;
        Check(AppleCentauriResolveLiveBoardId(validBoards[i], &outBoard) == 1 &&
                  outBoard == validBoards[i],
              "valid live ADT board-id accepted verbatim");
    }

    /* Missing (0), out-of-range (>0xff), and NULL out-pointer MUST fail closed! */
    const uint32_t invalidBoards[] = { 0x00u, 0x100u, 0x813u, 0xffffu, 0xffffffffu };
    for (size_t i = 0u; i < sizeof(invalidBoards) / sizeof(invalidBoards[0]); ++i) {
        outBoard = 0x5au;
        Check(AppleCentauriResolveLiveBoardId(invalidBoards[i], &outBoard) == 0 &&
                  outBoard == 0u,
              "missing or out-of-range live ADT board-id fails closed");
    }
    Check(AppleCentauriResolveLiveBoardId(0x24u, NULL) == 0,
          "NULL outBoardId fails closed");
}

int
main(void)
{
    TestPlatformCoreUnification();
    TestPcieCoreUnification();
    TestLiveBoardIdFailClosed();
    if (gFailures != 0) {
        fprintf(stderr, "CentauriUnificationTests: %d failure(s)\n", gFailures);
        return 1;
    }
    printf("CentauriUnificationTests: all P0-41 + fail-closed checks passed\n");
    return 0;
}
