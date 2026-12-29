/* SPDX-License-Identifier: MIT */
#include "agx_uat.h"

_Static_assert(
    (NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT &
     (NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT - 1u)) == 0u,
    "UAT walk-cache entry count must be a power of two");

#include <stddef.h>

/* uat.py:243-246:
 *   if Ver.check("G >= G15"): UAT_L0_OFF = 42
 *   else:                     UAT_L0_OFF = 39
 * `oas` is left 0 (not enforced) -- see agx_uat.h for why. */
const struct ntasi_agx_uat_params ntasi_agx_uat_params_g13g14 = {
    .l0_bit = 39,
    .oas = 0,
};

const struct ntasi_agx_uat_params ntasi_agx_uat_params_g15plus = {
    .l0_bit = 42,
    .oas = 0,
};

/* ---- Permission matrices, transcribed verbatim from uat.py:86-116 ----
 * Indexed [AP][(UXN<<1)|PXN], matching the Python `self.AP` / `(UXN<<1)|PXN`
 * indexing exactly. */
#define P_NONE 0u
#define P_R NTASI_AGX_UAT_PERM_R
#define P_W NTASI_AGX_UAT_PERM_W
#define P_RW (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W)
#define P_RX (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_X)
#define P_UNK NTASI_AGX_UAT_PERM_UNKNOWN

/* access_gpu(), uat.py:107-116 (the OS==0 "--" short-circuit is handled in
 * ntasi_agx_uat_perm_gpu() itself, matching uat.py:108-109). */
static const uint8_t agx_uat_perm_gpu_table[4][4] = {
    {P_NONE, P_R, P_W, P_RW},
    {P_NONE, P_NONE, P_NONE, P_R},
    {P_R, P_W, P_RW, P_NONE},
    {P_NONE, P_NONE, P_NONE, P_NONE},
};

int ntasi_agx_uat_user_protection(bool read, bool write,
                                  struct ntasi_agx_uat_prot *prot_out)
{
    if (prot_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;

    *prot_out = (struct ntasi_agx_uat_prot){
        .os = 1,
        .ap = 2,      /* Asahi pgtable.rs AP_GPU */
        .uxn = 0,
        .pxn = 0,
        .attridx = 2, /* PROT_GPU_SHARED_* uses MEMATTR_UNCACHED */
        .sh = 0,
        .ng = 1,
    };
    if (read && write)
        prot_out->uxn = 1; /* PROT_GPU_RW: AP_GPU, UXN=1, PXN=0 */
    else if (write)
        prot_out->pxn = 1; /* PROT_GPU_WO: AP_GPU, UXN=0, PXN=1 */
    return NTASI_AGX_UAT_OK; /* RO: AP_GPU, UXN=0, PXN=0 */
}

int ntasi_agx_uat_pte_encode(const struct ntasi_agx_uat_params *p, uint64_t paddr,
                              const struct ntasi_agx_uat_prot *prot, uint64_t *pte_out)
{
    if (p == NULL || prot == NULL || pte_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (prot->os > 1 || prot->uxn > 1 || prot->pxn > 1 || prot->ng > 1)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (prot->ap > 3 || prot->sh > 3)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (prot->attridx > 7)
        return NTASI_AGX_UAT_ERR_ARGUMENT;

    if ((paddr & (NTASI_AGX_UAT_PAGE_SIZE - 1)) != 0)
        return NTASI_AGX_UAT_ERR_ALIGN;

    /* OFFSET is bits 47:14 (uat.py:64): a 34-bit field, so no representable
     * physical address has any bit set at or above bit 48. */
    if ((paddr >> 48) != 0)
        return NTASI_AGX_UAT_ERR_RANGE;

    /* Optional stricter, caller-supplied bound: the chip's real OAS. 0 means
     * "not set" (see agx_uat.h) and is not enforced. */
    if (p->oas != 0 && p->oas < 64 && (paddr >> p->oas) != 0)
        return NTASI_AGX_UAT_ERR_RANGE;

    uint64_t pte = 0;
    pte |= (uint64_t)(prot->os & 1u) << 55;
    pte |= (uint64_t)(prot->uxn & 1u) << 54;
    pte |= (uint64_t)(prot->pxn & 1u) << 53;
    pte |= paddr & NTASI_AGX_UAT_OFFSET_MASK;
    pte |= (uint64_t)(prot->ng & 1u) << 11;
    pte |= NTASI_AGX_UAT_PTE_AF; /* always set on map, uat.py:361 */
    pte |= (uint64_t)(prot->sh & 3u) << 8;
    pte |= (uint64_t)(prot->ap & 3u) << 6;
    pte |= (uint64_t)(prot->attridx & 7u) << 2;
    pte |= NTASI_AGX_UAT_PTE_TYPE;
    pte |= NTASI_AGX_UAT_PTE_VALID;

    *pte_out = pte;
    return NTASI_AGX_UAT_OK;
}

int ntasi_agx_uat_pte_decode(const struct ntasi_agx_uat_params *p, uint64_t pte,
                              uint64_t *paddr_out, struct ntasi_agx_uat_prot *prot_out)
{
    if (p == NULL || paddr_out == NULL || prot_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if ((pte & NTASI_AGX_UAT_PTE_VALID) == 0) /* PTE.valid(): VALID==1, uat.py:73-74 */
        return NTASI_AGX_UAT_ERR_INVALID;

    *paddr_out = pte & NTASI_AGX_UAT_OFFSET_MASK;
    prot_out->os = (uint8_t)((pte >> 55) & 1u);
    prot_out->uxn = (uint8_t)((pte >> 54) & 1u);
    prot_out->pxn = (uint8_t)((pte >> 53) & 1u);
    prot_out->ng = (uint8_t)((pte >> 11) & 1u);
    prot_out->sh = (uint8_t)((pte >> 8) & 3u);
    prot_out->ap = (uint8_t)((pte >> 6) & 3u);
    prot_out->attridx = (uint8_t)((pte >> 2) & 7u);
    return NTASI_AGX_UAT_OK;
}

bool ntasi_agx_uat_pte_valid_page(uint64_t pte)
{
    /* Page_PTE.valid(): VALID==1 and TYPE==1, uat.py:129-131. */
    return (pte & NTASI_AGX_UAT_PTE_VALID) != 0 && (pte & NTASI_AGX_UAT_PTE_TYPE) != 0;
}

uint8_t ntasi_agx_uat_perm_gpu(uint64_t pte)
{
    if ((pte & NTASI_AGX_UAT_PTE_OS) == 0) /* uat.py:108-109 */
        return P_NONE;

    unsigned ap = (unsigned)((pte >> 6) & 3u);
    unsigned uxn = (unsigned)((pte >> 54) & 1u);
    unsigned pxn = (unsigned)((pte >> 53) & 1u);
    return agx_uat_perm_gpu_table[ap][(uxn << 1) | pxn];
}
uint64_t ntasi_agx_uat_ttbr_encode(uint64_t pa, uint16_t asid)
{
    uint64_t baddr = pa & NTASI_AGX_UAT_TTBR_BADDR_MASK;
    uint64_t asid_field = ((uint64_t)asid) << 48;
    return asid_field | baddr | NTASI_AGX_UAT_TTBR_VALID;
}

int ntasi_agx_uat_ttbr_decode(uint64_t ttbr, uint64_t *pa, uint16_t *asid)
{
    if (pa == NULL || asid == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if ((ttbr & NTASI_AGX_UAT_TTBR_VALID) == 0) /* TTBR.valid(): VALID==1, uat.py:45-46 */
        return NTASI_AGX_UAT_ERR_INVALID;

    *pa = ttbr & NTASI_AGX_UAT_TTBR_BADDR_MASK;
    *asid = (uint16_t)((ttbr >> 48) & 0xFFFFu);
    return NTASI_AGX_UAT_OK;
}

uint64_t ntasi_agx_uat_ttbat_off(uint32_t ctx, unsigned which)
{
    return (uint64_t)ctx * 16u + 8u * (uint64_t)(which & 1u);
}

unsigned ntasi_agx_uat_index(const struct ntasi_agx_uat_params *p, uint64_t va, unsigned level)
{
    if (p == NULL)
        return ~0u;

    switch (level) {
    case 1: {
        /* L1_SIZE = 1 << (L0_OFF - L1_OFF), uat.py:257-258. Guard the shift
         * amount so 1u << l1_bits is always well-defined. */
        if (p->l0_bit < NTASI_AGX_UAT_L1_BIT || p->l0_bit >= 64)
            return ~0u;
        unsigned l1_bits = (unsigned)(p->l0_bit - NTASI_AGX_UAT_L1_BIT);
        uint64_t l1_size = (uint64_t)1u << l1_bits;
        return (unsigned)((va >> NTASI_AGX_UAT_L1_BIT) & (l1_size - 1));
    }
    case 2:
        return (unsigned)((va >> NTASI_AGX_UAT_L2_BIT) &
                           ((1u << NTASI_AGX_UAT_LX_INDEX_BITS) - 1));
    case 3:
        return (unsigned)((va >> NTASI_AGX_UAT_L3_BIT) &
                           ((1u << NTASI_AGX_UAT_LX_INDEX_BITS) - 1));
    default:
        return ~0u;
    }
}

unsigned ntasi_agx_uat_ttbr_sel(const struct ntasi_agx_uat_params *p, uint64_t va)
{
    if (p == NULL || p->l0_bit >= 64)
        return ~0u;
    return (unsigned)((va >> p->l0_bit) & 1u);
}

static int agx_uat_table_base(const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                              uint64_t entry_pa, uint64_t *base_out)
{
    uint64_t pte;
    if (ops->read64(ctx, entry_pa, &pte) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if (pte == 0) {
        *base_out = 0;
        return NTASI_AGX_UAT_OK;
    }
    if ((pte & (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE)) !=
        (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE))
        return NTASI_AGX_UAT_ERR_CORRUPT;
    *base_out = pte & NTASI_AGX_UAT_OFFSET_MASK;
    return NTASI_AGX_UAT_OK;
}

static int agx_uat_table_empty(const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                               uint64_t base, unsigned count, bool *empty_out)
{
    for (unsigned i = 0; i < count; i++) {
        uint64_t value;
        if (ops->read64(ctx, base + (uint64_t)i * 8u, &value) != 0)
            return NTASI_AGX_UAT_ERR_READ;
        if (value != 0) {
            *empty_out = false;
            return NTASI_AGX_UAT_OK;
        }
    }
    *empty_out = true;
    return NTASI_AGX_UAT_OK;
}

static bool agx_uat_table_owned(const struct ntasi_agx_uat_pt_ops *ops,
                                void *ctx, uint64_t base)
{
    return ops->owns_page == NULL || ops->owns_page(ctx, base);
}

int ntasi_agx_uat_snapshot_path(const struct ntasi_agx_uat_params *p,
                                 const struct ntasi_agx_uat_pt_ops *ops,
                                 void *ctx, const uint64_t ttbr[2], uint64_t va,
                                 struct ntasi_agx_uat_path_snapshot *snapshot)
{
    uint64_t table_pa;
    uint16_t asid;
    unsigned sel;

    if (p == NULL || ops == NULL || ops->read64 == NULL || ttbr == NULL ||
        snapshot == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    snapshot->entry_count = 0;
    snapshot->reserved = 0;
    for (unsigned i = 0; i < 3; i++) {
        snapshot->entries[i].pa = 0;
        snapshot->entries[i].value = 0;
    }

    sel = ntasi_agx_uat_ttbr_sel(p, va);
    if (sel > 1 || ntasi_agx_uat_ttbr_decode(ttbr[sel], &table_pa, &asid) !=
                       NTASI_AGX_UAT_OK)
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    (void)asid;

    for (unsigned level = 1; level <= 3; level++) {
        unsigned index = ntasi_agx_uat_index(p, va, level);
        uint64_t entry_pa;
        uint64_t value;
        if (index == ~0u)
            return NTASI_AGX_UAT_ERR_ARGUMENT;
        entry_pa = table_pa + (uint64_t)index * sizeof(uint64_t);
        if (ops->read64(ctx, entry_pa, &value) != 0)
            return NTASI_AGX_UAT_ERR_READ;
        snapshot->entries[snapshot->entry_count].pa = entry_pa;
        snapshot->entries[snapshot->entry_count].value = value;
        snapshot->entry_count++;

        if (value == 0)
            return NTASI_AGX_UAT_OK;
        if ((value & (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE)) !=
            (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE))
            return NTASI_AGX_UAT_ERR_CORRUPT;
        if (level != 3)
            table_pa = value & NTASI_AGX_UAT_OFFSET_MASK;
    }
    return NTASI_AGX_UAT_OK;
}

int ntasi_agx_uat_restore_path(const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                                const struct ntasi_agx_uat_path_snapshot *snapshot)
{
    if (ops == NULL || ops->write64 == NULL || snapshot == NULL ||
        snapshot->entry_count > 3)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < snapshot->entry_count; i++) {
        if (ops->write64(ctx, snapshot->entries[i].pa,
                         snapshot->entries[i].value) != 0)
            return NTASI_AGX_UAT_ERR_WRITE;
    }
    return NTASI_AGX_UAT_OK;
}

int ntasi_agx_uat_map_page(const struct ntasi_agx_uat_params *p,
                           const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                           const uint64_t ttbr[2], uint64_t va, uint64_t pa,
                           const struct ntasi_agx_uat_prot *prot)
{
    uint64_t root;
    uint64_t l2 = 0;
    uint64_t l3 = 0;
    uint64_t l1_entry_pa;
    uint64_t l2_entry_pa;
    uint64_t leaf_pa;
    uint64_t leaf;
    unsigned sel;
    bool new_l2 = false;
    bool new_l3 = false;
    int rc;

    if (p == NULL || ops == NULL || ops->read64 == NULL || ops->write64 == NULL ||
        ops->alloc_page == NULL || ops->free_page == NULL || ttbr == NULL || prot == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if ((va | pa) & (NTASI_AGX_UAT_PAGE_SIZE - 1u))
        return NTASI_AGX_UAT_ERR_ALIGN;
    sel = ntasi_agx_uat_ttbr_sel(p, va);
    if (sel > 1 || ntasi_agx_uat_ttbr_decode(ttbr[sel], &root, &(uint16_t){0}) !=
                       NTASI_AGX_UAT_OK)
        return NTASI_AGX_UAT_ERR_UNMAPPED;

    l1_entry_pa = root + (uint64_t)ntasi_agx_uat_index(p, va, 1) * 8u;
    rc = agx_uat_table_base(ops, ctx, l1_entry_pa, &l2);
    if (rc != NTASI_AGX_UAT_OK)
        return rc;
    if (l2 == 0) {
        if (ops->alloc_page(ctx, 2, &l2) != 0)
            return NTASI_AGX_UAT_ERR_ALLOC;
        if ((l2 & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 || (l2 >> 48) != 0) {
            ops->free_page(ctx, l2);
            return NTASI_AGX_UAT_ERR_ALIGN;
        }
        if (ops->write64(ctx, l1_entry_pa,
                         l2 | NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID) != 0) {
            ops->free_page(ctx, l2);
            return NTASI_AGX_UAT_ERR_WRITE;
        }
        new_l2 = true;
    }

    l2_entry_pa = l2 + (uint64_t)ntasi_agx_uat_index(p, va, 2) * 8u;
    rc = agx_uat_table_base(ops, ctx, l2_entry_pa, &l3);
    if (rc != NTASI_AGX_UAT_OK)
        goto rollback;
    if (l3 == 0) {
        if (ops->alloc_page(ctx, 3, &l3) != 0) {
            rc = NTASI_AGX_UAT_ERR_ALLOC;
            goto rollback;
        }
        if ((l3 & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 || (l3 >> 48) != 0) {
            ops->free_page(ctx, l3);
            rc = NTASI_AGX_UAT_ERR_ALIGN;
            goto rollback;
        }
        if (ops->write64(ctx, l2_entry_pa,
                         l3 | NTASI_AGX_UAT_PTE_TYPE | NTASI_AGX_UAT_PTE_VALID) != 0) {
            ops->free_page(ctx, l3);
            rc = NTASI_AGX_UAT_ERR_WRITE;
            goto rollback;
        }
        new_l3 = true;
    }

    leaf_pa = l3 + (uint64_t)ntasi_agx_uat_index(p, va, 3) * 8u;
    if (ops->read64(ctx, leaf_pa, &leaf) != 0) {
        rc = NTASI_AGX_UAT_ERR_READ;
        goto rollback;
    }
    if (leaf != 0) {
        /* Idempotent re-map.  Honeykrisp's Win32 WSI present path can re-assert
         * an identical mapping for a page that is already mapped -- observed
         * as the read-only "RO shadow" bind of a swapchain image BO firing
         * twice (Mesa hk_AllocateMemory: agx_bo_bind at agx_rw_addr_to_ro).
         * Re-mapping the same PA with the same protection is a no-op: the
         * existing PTE is already correct and there is nothing to write or
         * roll back.  The comparison uses the encoder's own output so
         * "identical" is defined by the same code that wrote the PTE, not a
         * decoder that could drift; a genuine clash (same VA, different
         * PA/protection) still returns ERR_MAPPED.  The matching permissiveness
         * in agxkmd_binding_map covers the objtable layer.  The Linux Asahi KMD
         * never re-maps (its WSI exports a DMA-BUF instead of re-binding), so
         * this is specific to the Windows port. */
        uint64_t want;
        rc = ntasi_agx_uat_pte_encode(p, pa, prot, &want);
        if (rc == NTASI_AGX_UAT_OK && want == leaf)
            return NTASI_AGX_UAT_OK;
        rc = NTASI_AGX_UAT_ERR_MAPPED;
        goto rollback;
    }
    rc = ntasi_agx_uat_pte_encode(p, pa, prot, &leaf);
    if (rc != NTASI_AGX_UAT_OK)
        goto rollback;
    if (ops->write64(ctx, leaf_pa, leaf) != 0) {
        rc = NTASI_AGX_UAT_ERR_WRITE;
        goto rollback;
    }
    return NTASI_AGX_UAT_OK;

rollback:
    if (new_l3) {
        (void)ops->write64(ctx, l2_entry_pa, 0);
        ops->free_page(ctx, l3);
    }
    if (new_l2) {
        (void)ops->write64(ctx, l1_entry_pa, 0);
        ops->free_page(ctx, l2);
    }
    return rc;
}

int ntasi_agx_uat_unmap_page(const struct ntasi_agx_uat_params *p,
                             const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                             const uint64_t ttbr[2], uint64_t va)
{
    uint64_t root;
    uint64_t l2;
    uint64_t l3;
    uint64_t l1_entry_pa;
    uint64_t l2_entry_pa;
    uint64_t leaf_pa;
    uint64_t leaf;
    unsigned sel;
    bool empty;
    int rc;

    if (p == NULL || ops == NULL || ops->read64 == NULL || ops->write64 == NULL ||
        ops->free_page == NULL || ttbr == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (va & (NTASI_AGX_UAT_PAGE_SIZE - 1u))
        return NTASI_AGX_UAT_ERR_ALIGN;
    sel = ntasi_agx_uat_ttbr_sel(p, va);
    if (sel > 1 || ntasi_agx_uat_ttbr_decode(ttbr[sel], &root, &(uint16_t){0}) !=
                       NTASI_AGX_UAT_OK)
        return NTASI_AGX_UAT_ERR_UNMAPPED;

    l1_entry_pa = root + (uint64_t)ntasi_agx_uat_index(p, va, 1) * 8u;
    rc = agx_uat_table_base(ops, ctx, l1_entry_pa, &l2);
    if (rc != NTASI_AGX_UAT_OK || l2 == 0)
        return rc;
    l2_entry_pa = l2 + (uint64_t)ntasi_agx_uat_index(p, va, 2) * 8u;
    rc = agx_uat_table_base(ops, ctx, l2_entry_pa, &l3);
    if (rc != NTASI_AGX_UAT_OK || l3 == 0)
        return rc;
    leaf_pa = l3 + (uint64_t)ntasi_agx_uat_index(p, va, 3) * 8u;
    if (ops->read64(ctx, leaf_pa, &leaf) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if (leaf != 0 && ops->write64(ctx, leaf_pa, 0) != 0)
        return NTASI_AGX_UAT_ERR_WRITE;

    rc = agx_uat_table_empty(ops, ctx, l3, 1u << NTASI_AGX_UAT_LX_INDEX_BITS, &empty);
    if (rc != NTASI_AGX_UAT_OK || !empty)
        return rc;
    if (!agx_uat_table_owned(ops, ctx, l3))
        return NTASI_AGX_UAT_OK;
    if (ops->write64(ctx, l2_entry_pa, 0) != 0)
        return NTASI_AGX_UAT_ERR_WRITE;
    ops->free_page(ctx, l3);

    rc = agx_uat_table_empty(ops, ctx, l2, 1u << NTASI_AGX_UAT_LX_INDEX_BITS, &empty);
    if (rc != NTASI_AGX_UAT_OK || !empty)
        return rc;
    if (!agx_uat_table_owned(ops, ctx, l2))
        return NTASI_AGX_UAT_OK;
    if (ops->write64(ctx, l1_entry_pa, 0) != 0)
        return NTASI_AGX_UAT_ERR_WRITE;
    ops->free_page(ctx, l2);

    /* The root page belongs to the VM context and is never reclaimed by a
     * leaf unmap, even when its final L1 entry becomes empty. */
    return NTASI_AGX_UAT_OK;
}

/* Resolve the L3 table base for `va`: TTBAT -> L1 -> L2. This is the part that
 * is identical for every page inside one L3 window, and therefore the part the
 * walk cache exists to skip. */
/* The L1 -> L2 descent, shared by the TTBAT walker and the explicit-root
 * walker.  Identical reads and identical validation either way; only the
 * provenance of `l1_base` differs. */
static int ntasi_agx_uat_walk_l3_base_from_l1(
    const struct ntasi_agx_uat_params *p, ntasi_agx_read64_fn rd, void *ctx,
    uint64_t l1_base, uint64_t va, uint64_t *l3_base_out)
{
    unsigned idx1;
    unsigned idx2;
    uint64_t pte1 = 0;
    uint64_t pte2 = 0;

    if (l1_base == 0)
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    idx1 = ntasi_agx_uat_index(p, va, 1);
    if (idx1 == ~0u)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (rd(ctx, l1_base + (uint64_t)idx1 * 8u, &pte1) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if ((pte1 & NTASI_AGX_UAT_PTE_VALID) == 0)
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    idx2 = ntasi_agx_uat_index(p, va, 2);
    if (idx2 == ~0u)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (rd(ctx, (pte1 & NTASI_AGX_UAT_OFFSET_MASK) +
                    (uint64_t)idx2 * 8u, &pte2) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if ((pte2 & NTASI_AGX_UAT_PTE_VALID) == 0)
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    *l3_base_out = pte2 & NTASI_AGX_UAT_OFFSET_MASK;
    return NTASI_AGX_UAT_OK;
}

static int ntasi_agx_uat_walk_l3_base(const struct ntasi_agx_uat_params *p,
                                      ntasi_agx_read64_fn rd, void *ctx,
                                      uint64_t ttbat_base, uint32_t vm_ctx,
                                      uint64_t va, uint64_t *l3_base_out)
{
    unsigned sel = ntasi_agx_uat_ttbr_sel(p, va);
    uint64_t ttbr_addr;
    uint64_t ttbr_word = 0;
    uint64_t l1_base = 0;
    uint16_t asid_unused = 0;

    if (sel > 1)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    ttbr_addr = ttbat_base + ntasi_agx_uat_ttbat_off(vm_ctx, sel);
    if (rd(ctx, ttbr_addr, &ttbr_word) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if (ntasi_agx_uat_ttbr_decode(ttbr_word, &l1_base, &asid_unused) !=
        NTASI_AGX_UAT_OK)
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    return ntasi_agx_uat_walk_l3_base_from_l1(p, rd, ctx, l1_base, va,
                                              l3_base_out);
}

/* Shared tail of both walkers: read the L3 leaf and decode it. */
static int ntasi_agx_uat_walk_leaf(const struct ntasi_agx_uat_params *p,
                                   ntasi_agx_read64_fn rd, void *ctx,
                                   uint64_t l3_base, uint64_t va,
                                   uint64_t *pa_out, uint64_t *leaf_pte_out)
{
    unsigned idx3 = ntasi_agx_uat_index(p, va, 3);
    uint64_t pte3 = 0;

    if (idx3 == ~0u)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (rd(ctx, l3_base + (uint64_t)idx3 * 8u, &pte3) != 0)
        return NTASI_AGX_UAT_ERR_READ;
    if (!ntasi_agx_uat_pte_valid_page(pte3))
        return NTASI_AGX_UAT_ERR_UNMAPPED;
    *leaf_pte_out = pte3;
    *pa_out = (pte3 & NTASI_AGX_UAT_OFFSET_MASK) |
              (va & (NTASI_AGX_UAT_PAGE_SIZE - 1u));
    return NTASI_AGX_UAT_OK;
}

int ntasi_agx_uat_walk_cached(const struct ntasi_agx_uat_params *p,
                              ntasi_agx_read64_fn rd, void *ctx,
                              uint64_t ttbat_base, uint32_t vm_ctx,
                              uint64_t va, struct ntasi_agx_uat_walk_cache *cache,
                              uint64_t *pa_out, uint64_t *leaf_pte_out)
{
    struct ntasi_agx_uat_walk_cache_entry *entry;
    unsigned sel;
    uint64_t window;
    uint32_t slot;
    int rc;

    if (cache == NULL)
        return ntasi_agx_uat_walk(p, rd, ctx, ttbat_base, vm_ctx, va,
                                  pa_out, leaf_pte_out);
    if (p == NULL || rd == NULL || pa_out == NULL || leaf_pte_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    sel = ntasi_agx_uat_ttbr_sel(p, va);
    if (sel > 1)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    window = va >> NTASI_AGX_UAT_L2_BIT;
    slot = (uint32_t)(window ^ (ttbat_base >> NTASI_AGX_UAT_PAGE_BITS) ^
                      (uint64_t)vm_ctx ^ (uint64_t)sel) &
           (NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT - 1u);
    entry = &cache->entries[slot];
    if (entry->valid && entry->ttbat_base == ttbat_base &&
        entry->vm_ctx == vm_ctx && entry->sel == sel &&
        entry->window == window) {
        /* Hit: the L3 table is the same one, so only the leaf is unknown. */
        cache->hits++;
        return ntasi_agx_uat_walk_leaf(p, rd, ctx, entry->l3_base, va,
                                       pa_out, leaf_pte_out);
    }
    cache->misses++;
    entry->valid = 0;
    rc = ntasi_agx_uat_walk_l3_base(p, rd, ctx, ttbat_base, vm_ctx, va,
                                    &entry->l3_base);
    if (rc != NTASI_AGX_UAT_OK)
        return rc;
    entry->ttbat_base = ttbat_base;
    entry->vm_ctx = vm_ctx;
    entry->sel = sel;
    entry->window = window;
    entry->valid = 1;
    return ntasi_agx_uat_walk_leaf(p, rd, ctx, entry->l3_base, va,
                                   pa_out, leaf_pte_out);
}

int ntasi_agx_uat_walk_root(const struct ntasi_agx_uat_params *p,
                            ntasi_agx_read64_fn rd, void *ctx,
                            uint64_t root_l1_base, uint64_t va,
                            uint64_t *pa_out, uint64_t *leaf_pte_out)
{
    uint64_t l3_base = 0;
    int rc;

    if (p == NULL || rd == NULL || pa_out == NULL || leaf_pte_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    if (root_l1_base == 0 ||
        (root_l1_base & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    rc = ntasi_agx_uat_walk_l3_base_from_l1(p, rd, ctx, root_l1_base, va,
                                            &l3_base);
    if (rc != NTASI_AGX_UAT_OK)
        return rc;
    return ntasi_agx_uat_walk_leaf(p, rd, ctx, l3_base, va, pa_out,
                                   leaf_pte_out);
}

int ntasi_agx_uat_walk(const struct ntasi_agx_uat_params *p, ntasi_agx_read64_fn rd, void *ctx,
                       uint64_t ttbat_base, uint32_t vm_ctx, uint64_t va, uint64_t *pa_out,
                       uint64_t *leaf_pte_out)
{
    uint64_t l3_base = 0;
    int rc;

    if (p == NULL || rd == NULL || pa_out == NULL || leaf_pte_out == NULL)
        return NTASI_AGX_UAT_ERR_ARGUMENT;
    /* L0 TTBAT -> L1 -> L2 (uat.py:298-301,369, 73-74,393-403,429-433), then
     * the L3 leaf (Page_PTE.valid(): VALID && TYPE, uat.py:129-131). Split into
     * two helpers so the cached walker can skip the first part; this is the
     * same sequence of reads it always was. */
    rc = ntasi_agx_uat_walk_l3_base(p, rd, ctx, ttbat_base, vm_ctx, va,
                                    &l3_base);
    if (rc != NTASI_AGX_UAT_OK)
        return rc;
    return ntasi_agx_uat_walk_leaf(p, rd, ctx, l3_base, va, pa_out,
                                   leaf_pte_out);
}
