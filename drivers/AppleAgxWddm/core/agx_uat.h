/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_UAT_H
#define NTASI_AGX_UAT_H

/*
 * AGX GPU UAT ("Unified Address Translator") page-table contract, host-testable
 * seam. Ported from the MIT-licensed m1n1 driver
 * (repos/m1n1/proxyclient/m1n1/hw/uat.py, "uat.py" below) and cross-checked
 * against repos/m1n1/src/kboot_gpu.c ("kboot_gpu.c" below).
 *
 * UAT is a regular ARMv8-style page table shared between the gfx-asc firmware
 * and the AGX GPU hardware: "TTBR0/TTBR1 entries are placed at gpu-region-base,
 * one pair per context [...] the firmware automatically loads TTBR0/TTBR1 on
 * boot and whenever the context changes." (uat.py:1-8). It is NOT the Apple
 * DART IOMMU: DART is single-level per-stream with an MMIO TTBR
 * (src/apple-dart-core/apple_dart.h), while UAT is a 3-level ARMv8-style walk
 * with ownership/permission semantics and an in-memory TTBAT array instead of
 * MMIO TTBR registers (uat.py:248-270,298-301). This seam does not reuse or
 * depend on apple-dart-core.
 *
 * Geometry (uat.py:243-270):
 *   - 16 KiB pages (PAGE_BITS=14).
 *   - 64 contexts; context 0 = kernel/firmware, 1..63 = user VMs (ASID =
 *     context slot).
 *   - "L0" is a 2-entry TTBR0/TTBR1 select, at bit 39 on G13/G14 and bit 42 on
 *     G15+ (uat.py:243-246, `UAT_L0_OFF`). L1 is always at bit 36, with its
 *     width depending on L0: `L1_SIZE = 1 << (L0_OFF - L1_OFF)` (uat.py:257-258)
 *     -- 8 entries (3 bits) on G13/G14, 64 entries (6 bits) on G15+. L2 and L3
 *     are always 11-bit / 2048-entry levels at bits 25 and 14 respectively
 *     (uat.py:259-263,265-270).
 *
 * PTE bit layout, 64-bit (uat.py:60-71):
 *   bit 55      OS        owner: 1 = host OS, 0 = firmware
 *   bit 54      UXN       \ combined with AP and OS select GPU R/W and
 *   bit 53      PXN       / firmware EL1/GL1 R/W/X -- matrices at uat.py:86-116
 *   bits 47:14  OFFSET    physical page number (paddr >> 14)
 *   bit 11      nG        non-global (per-ASID TLB entry)
 *   bit 10      AF        access flag (always set on map, uat.py:361)
 *   bits 9:8    SH        shareability
 *   bits 7:6    AP        access permission
 *   bits 4:2    AttrIndex MAIR index: 0=Normal, 1=Device, 2=Shared, ... (uat.py:21-37)
 *   bit 1       TYPE      1 = table/page, 0 = block
 *   bit 0       VALID
 *
 * A plain PTE (uat.py `class PTE`, used for the L1/L2 table-pointer levels) is
 * valid() iff VALID==1 (uat.py:73-74). The leaf/L3 PTE (uat.py `class
 * Page_PTE`) is valid() iff VALID==1 AND TYPE==1 (uat.py:129-131) --
 * ntasi_agx_uat_pte_valid_page() models the latter, stricter, check.
 *
 * TTBR entry stored in the TTBAT, one {ttb0,ttb1} pair per context at
 * `gpu_region + ctx*16` (uat.py:40-58,298-301,369):
 *   bits 63:48 ASID   bits 47:1 BADDR (pa >> 1)   bit 0 VALID
 *   ttbr = pa | (asid << 48) | 1
 *
 * GENERATION UNKNOWNS: G17/T6050 names a "UATv2" with a GPTBAT and PPL/SKSM
 * protected ownership whose record layout is NOT established by uat.py or
 * kboot_gpu.c (our only two sources of truth for this seam). This header
 * models ONLY the G13/G14-verified layout plus m1n1's own G15+ L0-bit delta
 * (uat.py:243-246); it emits no G17-specific constant. See README.md.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Fixed geometry (uat.py:251-263) ---- */
#define NTASI_AGX_UAT_PAGE_BITS 14u
#define NTASI_AGX_UAT_PAGE_SIZE (1u << NTASI_AGX_UAT_PAGE_BITS) /* 16 KiB */
#define NTASI_AGX_UAT_NUM_CONTEXTS 64u                          /* uat.py:249 */
#define NTASI_AGX_UAT_PPL_MAGIC 0x4b1d000000000002ull
#define NTASI_AGX_UAT_L1_BIT 36u                                /* uat.py:257 */
#define NTASI_AGX_UAT_L2_BIT 25u                                /* uat.py:259 */
#define NTASI_AGX_UAT_L3_BIT 14u                                /* uat.py:260 */
#define NTASI_AGX_UAT_LX_INDEX_BITS 11u                         /* uat.py:262 */

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive. Independent of
 * apple-dart-core's identically-named macro -- this seam does not include
 * apple_dart.h. */
#define NTASI_AGX_UAT_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* ---- PTE bit positions/masks (uat.py:60-71) ---- */
#define NTASI_AGX_UAT_PTE_VALID (1ull << 0)
#define NTASI_AGX_UAT_PTE_TYPE  (1ull << 1)
#define NTASI_AGX_UAT_PTE_AF    (1ull << 10)
#define NTASI_AGX_UAT_PTE_PXN   (1ull << 53)
#define NTASI_AGX_UAT_PTE_UXN   (1ull << 54)
#define NTASI_AGX_UAT_PTE_OS    (1ull << 55)
#define NTASI_AGX_UAT_OFFSET_MASK NTASI_AGX_UAT_GENMASK(47, 14)

/* ---- TTBR bit positions/masks (uat.py:40-58) ---- */
#define NTASI_AGX_UAT_TTBR_VALID (1ull << 0)
#define NTASI_AGX_UAT_TTBR_BADDR_MASK NTASI_AGX_UAT_GENMASK(47, 1)

/* TTBAT slot select (uat.py:298-301: off=0 -> TTBR0, off=1 -> TTBR1). */
enum ntasi_agx_uat_ttbr_which {
    NTASI_AGX_UAT_TTBR0 = 0,
    NTASI_AGX_UAT_TTBR1 = 1,
};

/* Effective-permission bit flags returned by ntasi_agx_uat_perm_gpu()/_fw().
 * NTASI_AGX_UAT_PERM_UNKNOWN is not a guess: uat.py itself marks the
 * OS=1,AP=0,UXN=1,PXN=0 firmware-permission entry as unresolved with the
 * literal string "-?" (uat.py:101) -- we surface that as a distinct sentinel
 * rather than picking R/W/X bits for it. */
#define NTASI_AGX_UAT_PERM_R (1u << 0)
#define NTASI_AGX_UAT_PERM_W (1u << 1)
#define NTASI_AGX_UAT_PERM_X (1u << 2)
#define NTASI_AGX_UAT_PERM_UNKNOWN (1u << 7)

enum ntasi_agx_uat_status {
    NTASI_AGX_UAT_OK = 0,
    NTASI_AGX_UAT_ERR_ARGUMENT = -1,
    NTASI_AGX_UAT_ERR_ALIGN = -2,    /* physical address not 16 KiB aligned */
    NTASI_AGX_UAT_ERR_RANGE = -3,    /* address/field does not fit its bits */
    NTASI_AGX_UAT_ERR_INVALID = -4,  /* VALID bit clear on decode */
    NTASI_AGX_UAT_ERR_UNMAPPED = -5, /* walk: a level's entry not valid */
    NTASI_AGX_UAT_ERR_READ = -6,     /* walk: caller's read callback failed */
    NTASI_AGX_UAT_ERR_WRITE = -7,    /* page-table writer callback failed */
    NTASI_AGX_UAT_ERR_ALLOC = -8,    /* page-table page allocation failed */
    NTASI_AGX_UAT_ERR_MAPPED = -9,   /* map: leaf already has a mapping */
    NTASI_AGX_UAT_ERR_CORRUPT = -10, /* valid non-table descriptor in walk */
};

/*
 * Per-generation parameters. `l0_bit` selects the TTBR0/TTBR1 split bit and
 * (via L1_SIZE = 1 << (l0_bit - 36)) the L1 fan-out (uat.py:243-246,257-258).
 * `oas` is the chip's reported physical-address-space width. It is NOT
 * established by uat.py or kboot_gpu.c (our sources of truth for this seam) --
 * the canonical structs below leave it 0, meaning "not enforced"; encode still
 * always rejects a physical address that cannot fit the PTE's fixed 34-bit
 * OFFSET field (bits 47:14, uat.py:64). Callers with a real ADT/initdata OAS
 * may build their own params with `oas` set for a stricter, chip-accurate
 * bound.
 */
struct ntasi_agx_uat_params {
    uint8_t l0_bit; /* 39 (G13/G14) or 42 (G15+; uat.py:243-246) */
    uint8_t oas;    /* physical address bits; 0 = not enforced */
};

/* G13/G14: UAT_L0_OFF=39 (uat.py:243-246, `else` branch). VERIFIED. */
extern const struct ntasi_agx_uat_params ntasi_agx_uat_params_g13g14;
/* G15+: UAT_L0_OFF=42 (uat.py:243-244, `Ver.check("G >= G15")` branch).
 * VERIFIED as modeled by m1n1; G17/T6050's UATv2 may add fields beyond this
 * (UNKNOWN -- see README.md). */
extern const struct ntasi_agx_uat_params ntasi_agx_uat_params_g15plus;

/* PTE protection bits, generation-independent (uat.py:60-71). */
struct ntasi_agx_uat_prot {
    uint8_t os;      /* 0 or 1 */
    uint8_t ap;      /* 0..3 */
    uint8_t uxn;     /* 0 or 1 */
    uint8_t pxn;     /* 0 or 1 */
    uint8_t attridx; /* 0..7 (MemoryAttr, uat.py:21-37) */
    uint8_t sh;      /* 0..3 */
    uint8_t ng;      /* 0 or 1 */
};

/*
 * Canonical user-VM protection class used by Linux Asahi and AppleAgxGpu.
 * AGX's AP/UXN/PXN fields form a combined GPU/firmware permission matrix;
 * they are not the conventional ARM execute-never controls their names might
 * suggest. User mappings are host-owned, ASID-local, Shared/uncached memory
 * (AttrIndex 2), and deliberately inaccessible to firmware. A caller that
 * asks for neither read nor write retains Asahi's read-only default.
 */
int ntasi_agx_uat_user_protection(bool read, bool write,
                                  struct ntasi_agx_uat_prot *prot_out);

/* Current Linux Asahi mmu.rs firmware-shared layouts. These are plain
 * volatile fields here; the OS wrapper supplies atomic ordering. There are
 * 65 flush slots (contexts 0..64 inclusive) even though the TTBAT has 64
 * context pairs. */
struct ntasi_agx_uat_flush_info {
    volatile uint64_t state;
    volatile uint64_t addr;
    volatile uint64_t size;
};

struct ntasi_agx_uat_handoff {
    volatile uint64_t magic_ap;
    volatile uint64_t magic_fw;
    volatile uint8_t lock_ap;
    volatile uint8_t lock_fw;
    uint8_t pad0[2];
    volatile uint32_t turn;
    volatile uint32_t cur_slot;
    uint8_t pad1[4];
    struct ntasi_agx_uat_flush_info flush[NTASI_AGX_UAT_NUM_CONTEXTS + 1u];
    volatile uint8_t unk2;
    uint8_t pad2[7];
    volatile uint64_t unk3;
};

struct ntasi_agx_uat_slot_ttbs {
    volatile uint64_t ttb0;
    volatile uint64_t ttb1;
};

_Static_assert(sizeof(struct ntasi_agx_uat_flush_info) == 24, "UAT flush info layout");
_Static_assert(offsetof(struct ntasi_agx_uat_handoff, flush) == 32, "UAT handoff flush offset");
_Static_assert(offsetof(struct ntasi_agx_uat_handoff, unk3) == 1600, "UAT handoff unk3 offset");
_Static_assert(sizeof(struct ntasi_agx_uat_handoff) == 1608, "UAT handoff layout");
_Static_assert(sizeof(struct ntasi_agx_uat_slot_ttbs) == 16, "UAT TTBAT slot layout");

/*
 * Encode a leaf/table PTE. Always sets AF=1 and TYPE=1,VALID=1 (m1n1's own
 * default map flags force these unconditionally, uat.py:361; a `Page_PTE` and
 * a table-pointer `PTE` share this exact 64-bit layout, uat.py:60-134).
 * Rejects (rather than truncating) a `paddr` that is not 16 KiB aligned or
 * cannot fit the fixed 34-bit OFFSET field (bits 47:14); additionally rejects
 * against `p->oas` when the caller has set it nonzero. Rejects any `prot`
 * field wider than its bit position allows.
 */
int ntasi_agx_uat_pte_encode(const struct ntasi_agx_uat_params *p, uint64_t paddr,
                              const struct ntasi_agx_uat_prot *prot, uint64_t *pte_out);

/* Recover paddr + protection bits from a PTE with VALID set (uat.py:73-74).
 * Does not require TYPE==1 -- use ntasi_agx_uat_pte_valid_page() first if the
 * stricter leaf-page validity (uat.py:129-131) is what the caller needs. */
int ntasi_agx_uat_pte_decode(const struct ntasi_agx_uat_params *p, uint64_t pte,
                              uint64_t *paddr_out, struct ntasi_agx_uat_prot *prot_out);

/* VALID && TYPE -- Page_PTE.valid() (uat.py:129-131), the leaf/L3 validity
 * gate used by ntasi_agx_uat_walk(). */
bool ntasi_agx_uat_pte_valid_page(uint64_t pte);

/* Effective permissions -- the uat.py:86-116 (`access_fw`, `access_gpu`)
 * matrices, transcribed verbatim as R/W/X bit flags (see
 * NTASI_AGX_UAT_PERM_* above, including the UNKNOWN sentinel for uat.py's own
 * "-?" entry at uat.py:101). Both read OS/AP/UXN/PXN straight out of `pte`. */
uint8_t ntasi_agx_uat_perm_gpu(uint64_t pte);           /* uat.py:107-116 */
   /* uat.py:86-105 */

/*
 * TTBR/TTBAT. ttbr_encode/ttbat_off return their value directly (no status --
 * this matches the fixed signatures below): ttbr_encode masks `pa` to the
 * BADDR field width (bits 47:1) rather than rejecting, and ttbat_off masks
 * `which` to 1 bit; callers needing rejection semantics should validate
 * before calling, as ntasi_agx_uat_pte_encode does.
 */
uint64_t ntasi_agx_uat_ttbr_encode(uint64_t pa, uint16_t asid); /* |VALID; uat.py:40-58 */
int ntasi_agx_uat_ttbr_decode(uint64_t ttbr, uint64_t *pa, uint16_t *asid);
uint64_t ntasi_agx_uat_ttbat_off(uint32_t ctx, unsigned which); /* ctx*16+8*which */

/*
 * VA -> level-index math (uat.py:248-270). `level` is 1..3 (L1/L2/L3); use
 * ntasi_agx_uat_ttbr_sel() for the L0 TTBR0/TTBR1 select. Both return
 * `(unsigned)~0u` on an argument that would make the shift undefined (NULL
 * `p`, `p->l0_bit` outside [36,63], or an out-of-range `level`) -- a
 * deliberately unreachable index value, since every real index fits in 11
 * bits.
 */
unsigned ntasi_agx_uat_index(const struct ntasi_agx_uat_params *p, uint64_t va, unsigned level);
unsigned ntasi_agx_uat_ttbr_sel(const struct ntasi_agx_uat_params *p, uint64_t va); /* 0 or 1 */

/* Caller-supplied physical-memory reader for ntasi_agx_uat_walk(): read one
 * little-endian u64 at physical address `pa`. Returns 0 on success. */
typedef int (*ntasi_agx_read64_fn)(void *ctx, uint64_t pa, uint64_t *out);

/*
 * Walk cache for scanning a contiguous VA range.
 *
 * ntasi_agx_uat_walk() costs four physical reads per page: TTBAT, L1, L2 and
 * the L3 leaf. Every page inside one L3 table repeats the first three for no
 * reason -- an L3 table covers everything sharing `va >> NTASI_AGX_UAT_L2_BIT`.
 * A read-set sync that walks ~9,900 pages a submit therefore issues ~39,600
 * reads where ~9,900 plus a handful would do.
 *
 * Zero-initialise before the first call and pass the same cache for every page
 * of the scan. Its bounded direct-mapped entries cache only L3 table bases and
 * the exact context/TTBAT/window each base is valid for, so a hit still reads
 * the real leaf entry and nothing about the result is inferred. A colliding
 * context, TTBAT base, or L3 window replaces that one entry. The cache holds no
 * reference to memory that could be freed under it; callers must still hold
 * whatever lock keeps the tables stable, the same as for the uncached walk.
 */
#define NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT 16u

struct ntasi_agx_uat_walk_cache_entry {
    uint64_t ttbat_base;
    uint64_t l3_base;
    uint64_t window;   /* va >> NTASI_AGX_UAT_L2_BIT for the cached L3 table */
    uint32_t vm_ctx;
    unsigned sel;
    int valid;
};

struct ntasi_agx_uat_walk_cache {
    struct ntasi_agx_uat_walk_cache_entry
        entries[NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT];
    uint64_t hits;
    uint64_t misses;
};

/* Same contract and return codes as ntasi_agx_uat_walk(), plus the cache.
 * Passing cache == NULL is legal and behaves exactly like the uncached walk. */
int ntasi_agx_uat_walk_cached(const struct ntasi_agx_uat_params *p,
                              ntasi_agx_read64_fn rd, void *ctx,
                              uint64_t ttbat_base, uint32_t vm_ctx,
                              uint64_t va, struct ntasi_agx_uat_walk_cache *cache,
                              uint64_t *pa_out, uint64_t *leaf_pte_out);

/* Mutable page-table backend. alloc_page must return a zeroed, physically
 * 16-KiB-aligned page. free_page is called only for pages allocated through
 * this interface and only after their parent descriptor has been cleared. */
typedef int (*ntasi_agx_write64_fn)(void *ctx, uint64_t pa, uint64_t value);
typedef int (*ntasi_agx_alloc_pt_page_fn)(void *ctx, unsigned level, uint64_t *pa_out);
typedef void (*ntasi_agx_free_pt_page_fn)(void *ctx, uint64_t pa);
typedef bool (*ntasi_agx_owns_pt_page_fn)(void *ctx, uint64_t pa);

struct ntasi_agx_uat_pt_ops {
    ntasi_agx_read64_fn read64;
    ntasi_agx_write64_fn write64;
    ntasi_agx_alloc_pt_page_fn alloc_page;
    ntasi_agx_free_pt_page_fn free_page;
    /* Optional for trees shared with an external page-table owner. NULL
     * retains the original contract that every lower-level page is owned by
     * this backend. A false result preserves the borrowed table itself. */
    ntasi_agx_owns_pt_page_fn owns_page;
};

/* Raw descriptor-path journal used to make a caller's multi-page operation
 * transactional. snapshot_path records the current L1/L2/L3 entries until a
 * zero descriptor ends the walk; restore_path writes them back root-to-leaf.
 * The caller must defer freeing any table page referenced by a snapshot until
 * commit or rollback has completed. */
struct ntasi_agx_uat_path_entry {
    uint64_t pa;
    uint64_t value;
};

struct ntasi_agx_uat_path_snapshot {
    uint32_t entry_count;
    uint32_t reserved;
    struct ntasi_agx_uat_path_entry entries[3];
};

int ntasi_agx_uat_snapshot_path(const struct ntasi_agx_uat_params *p,
                                 const struct ntasi_agx_uat_pt_ops *ops,
                                 void *ctx, const uint64_t ttbr[2], uint64_t va,
                                 struct ntasi_agx_uat_path_snapshot *snapshot);
int ntasi_agx_uat_restore_path(const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                                const struct ntasi_agx_uat_path_snapshot *snapshot);

/* Map/unmap exactly one 16-KiB leaf in an existing TTBR pair. These mutate
 * page-table memory only; the caller must perform the architecture-specific
 * barrier/TLBI and firmware handoff protocol before reporting completion.
 * map_page allocates L2/L3 tables on demand and rolls new tables back on any
 * failure. unmap_page is idempotent for an absent leaf, reclaims empty owned
 * L3/L2 tables even when the leaf was already cleared, and preserves empty
 * borrowed tables when owns_page reports false. */
int ntasi_agx_uat_map_page(const struct ntasi_agx_uat_params *p,
                           const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                           const uint64_t ttbr[2], uint64_t va, uint64_t pa,
                           const struct ntasi_agx_uat_prot *prot);
int ntasi_agx_uat_unmap_page(const struct ntasi_agx_uat_params *p,
                             const struct ntasi_agx_uat_pt_ops *ops, void *ctx,
                             const uint64_t ttbr[2], uint64_t va);

/*
 * Pure walk over a caller-supplied page-table image, mirroring uat.py's
 * `iotranslate`/`ioperm` loop (uat.py:413-459,461-471): read the TTBR for
 * `va`'s L0 half out of the TTBAT at `ttbat_base + vm_ctx*16`, then follow
 * L1 -> L2 -> L3, validating each level with the same rule uat.py uses for
 * that level's PTE class (VALID-only for L1/L2, VALID&&TYPE for the L3 leaf).
 * Returns NTASI_AGX_UAT_ERR_UNMAPPED at the first invalid entry,
 * NTASI_AGX_UAT_ERR_READ if `rd` fails, else NTASI_AGX_UAT_OK with *pa_out set
 * to the translated physical address (leaf page base | page offset) and
 * *leaf_pte_out set to the raw L3 PTE.
 */
int ntasi_agx_uat_walk(const struct ntasi_agx_uat_params *p, ntasi_agx_read64_fn rd, void *ctx,
                       uint64_t ttbat_base, uint32_t vm_ctx, uint64_t va, uint64_t *pa_out,
                       uint64_t *leaf_pte_out);

/*
 * Same walk, but starting from an explicit L1 (root) table physical address
 * instead of reading the TTBR for `va`'s half out of the TTBAT.  Callers that
 * hold a page-table root directly -- a paging context that owns page tables but
 * has no TTBAT/VM-context slot -- use this; the L1 -> L2 -> L3 descent and every
 * validation rule are byte-for-byte the ones ntasi_agx_uat_walk() applies.
 * `root_l1_base` must be page-aligned and nonzero.
 */
int ntasi_agx_uat_walk_root(const struct ntasi_agx_uat_params *p,
                            ntasi_agx_read64_fn rd, void *ctx,
                            uint64_t root_l1_base, uint64_t va,
                            uint64_t *pa_out, uint64_t *leaf_pte_out);

#endif
