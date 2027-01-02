/* SPDX-License-Identifier: MIT */
#ifndef CEN_PLATFORM_CORE_H
#define CEN_PLATFORM_CORE_H

#include <stddef.h>
#include <stdint.h>

#define CEN_CORE_PAGE 0x4000u
#define CEN_CORE_APERTURE 0x10000000u
#define CEN_CORE_SLOTS 96u
#define CEN_CORE_TABLE_BYTES (9u * CEN_CORE_PAGE)
#define CEN_CORE_PROFILE 0x32354776u
/* Optional capability bit OR'd into cen_config.profile when live ADT reports a
 * Gen3 DART/APCIE controller (dart,gen3 / apcie,gen3 / apcie,t8152). */
#define CEN_CORE_PROFILE_GEN3 0x80000000u
/* Sentinel offset in CEN_DART write32() for Gen3 DART TLB invalidation
 * (data = SID). Outside the 0x20000 DART MMIO window; never used on Gen2 DART. */
#define CEN_DART_GEN3_TLBI_REG 0x20000u

#ifndef APPLE_CENTAURI_COMMON_ADT_HELPERS_DEFINED
#define APPLE_CENTAURI_COMMON_ADT_HELPERS_DEFINED

typedef struct _APPLE_CENTAURI_ADT_WINDOWS {
    uint32_t Valid;
    uint32_t ChipId;
    uint32_t IsGen3Apcie;
    uint32_t HasLiveWindows;
    uint64_t Bases[6];
} APPLE_CENTAURI_ADT_WINDOWS;

static __inline int
AppleCentauriIsN1CapableChipId(uint32_t chipId)
{
    /* M5 base (T8142: J813/J815/J704), T8152 (J804) & future M6+ base SoCs,
     * and M5 Pro/Max (T6050/T6051: J714s/J716s/J714c/J716c) & future Pro/Max/Ultra.
     * Excludes M1-M4 Broadcom SoCs (0x8103, 0x8112, 0x8122, 0x8132, 0x6000..0x6041). */
    static const struct {
        uint32_t MinChipId;
        uint32_t MaxChipId;
    } kN1ChipRanges[] = {
        { 0x8142u, 0x8142u },
        { 0x8152u, 0x8fffu },
        { 0x6050u, 0x6fffu },
    };

    for (size_t i = 0u; i < sizeof(kN1ChipRanges) / sizeof(kN1ChipRanges[0]); ++i) {
        if (chipId >= kN1ChipRanges[i].MinChipId &&
            chipId <= kN1ChipRanges[i].MaxChipId)
            return 1;
    }
    return 0;
}

static __inline int
AppleCentauriValidateSixWindowGeometry(const uint64_t bases[6])
{
    static const uint32_t kSizes[6] = {
        0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x600000u
    };

    for (uint32_t i = 0u; i < 6u; ++i) {
        uint64_t alignMask = (i == 4u) ? 3ULL : 0xfffULL;
        if (bases[i] < UINT64_C(0x100000000))
            return 0;
        if ((bases[i] & alignMask) != 0ULL)
            return 0;
        if (bases[i] > UINT64_MAX - (uint64_t)kSizes[i])
            return 0;
    }

    for (uint32_t i = 0u; i < 6u; ++i) {
        uint64_t endI = bases[i] + (uint64_t)kSizes[i];
        for (uint32_t j = i + 1u; j < 6u; ++j) {
            uint64_t endJ = bases[j] + (uint64_t)kSizes[j];
            if (bases[i] < endJ && bases[j] < endI)
                return 0;
        }
    }
    return 1;
}

static __inline int
AppleCentauriValidateCrsWindows(
    const uint64_t *crsBases,
    const uint32_t *crsLens,
    uint32_t memCount,
    const APPLE_CENTAURI_ADT_WINDOWS *adt,
    uint64_t outWindowBases[6],
    uint32_t *outChipId,
    uint32_t *outDefaultBoardId,
    uint32_t *outIsT8152)
{
    static const uint32_t kSizes[6] = {
        0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x600000u
    };
    typedef struct _CENTAURI_BASELINE_BOARD {
        uint32_t ChipId;
        uint32_t DefaultBoardId;
        uint32_t IsT8152;
        uint64_t Bases[6];
        uint64_t PadRangeStart;
        uint64_t PadRangeEnd;
    } CENTAURI_BASELINE_BOARD;
    static const CENTAURI_BASELINE_BOARD kBaselines[3] = {
        { 0x8142u, 0x24u, 0u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x488000000), UINT64_C(0x488028000),
            UINT64_C(0x48f010000), UINT64_C(0x39a000300), UINT64_C(0xb80000000) },
          0ULL, 0ULL },
        { 0x8152u, 0x22u, 1u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x388000000), UINT64_C(0x388028000),
            UINT64_C(0x38f010000), 0ULL, UINT64_C(0xb80000000) },
          UINT64_C(0x31a000000), UINT64_C(0x31a044000) },
        { 0x6050u, 0x22u, 0u,
          { UINT64_C(0x1cb0000000), UINT64_C(0x410000000), UINT64_C(0x410028000),
            UINT64_C(0x417010000), 0ULL, UINT64_C(0xb80000000) },
          UINT64_C(0x29c000000), UINT64_C(0x29c044000) },
    };

    uint64_t slotBases[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t seen = 0u;

    if (!crsBases || !crsLens || !outWindowBases || !outChipId ||
        !outDefaultBoardId || !outIsT8152 || memCount != 6u)
        return 0;

    for (uint32_t i = 0u; i < 6u; ++i) {
        int matched = 0;
        for (uint32_t j = 0u; j < 6u; ++j) {
            if (crsLens[i] == kSizes[j]) {
                if ((seen & (1u << j)) != 0u)
                    return 0;
                seen |= (1u << j);
                slotBases[j] = crsBases[i];
                matched = 1;
                break;
            }
        }
        if (!matched)
            return 0;
    }

    if (seen != 0x3fu || !AppleCentauriValidateSixWindowGeometry(slotBases))
        return 0;

    uint32_t adtDefaultBoardId = 0x22u;
    if (adt != NULL && adt->Valid != 0u) {
        for (uint32_t p = 0u; p < 3u; ++p) {
            if (kBaselines[p].ChipId == adt->ChipId) {
                adtDefaultBoardId = kBaselines[p].DefaultBoardId;
                break;
            }
        }
    }

    /* 1. Live-ADT full 6-window authority: exact match required, accepts any
     *    Apple Silicon N1 Mac dynamically and rejects spoofed _CRS bases. */
    if (adt != NULL && adt->Valid != 0u && adt->HasLiveWindows != 0u) {
        if (!AppleCentauriIsN1CapableChipId(adt->ChipId))
            return 0;
        for (uint32_t j = 0u; j < 6u; ++j) {
            if (slotBases[j] != adt->Bases[j])
                return 0;
        }
        for (uint32_t j = 0u; j < 6u; ++j)
            outWindowBases[j] = slotBases[j];
        *outChipId = adt->ChipId;
        *outIsT8152 = (adt->IsGen3Apcie != 0u || adt->ChipId == 0x8152u) ? 1u : 0u;
        *outDefaultBoardId = adtDefaultBoardId;
        return 1;
    }

    /* 2. Exact baseline preservation for J813/J815/J704, J804, and J714s/T6050
     *    when full live-ADT window discovery is unavailable. */
    for (uint32_t p = 0u; p < 3u; ++p) {
        int match = 1;
        for (uint32_t j = 0u; j < 6u; ++j) {
            int ok = (j == 4u && kBaselines[p].PadRangeEnd != 0ULL)
                         ? (slotBases[4] >= kBaselines[p].PadRangeStart &&
                            slotBases[4] < kBaselines[p].PadRangeEnd)
                         : (slotBases[j] == kBaselines[p].Bases[j]);
            if (!ok) {
                match = 0;
                break;
            }
        }
        if (match) {
            uint32_t chip = kBaselines[p].ChipId;
            if (adt != NULL && adt->Valid != 0u) {
                if (!AppleCentauriIsN1CapableChipId(adt->ChipId))
                    return 0;
                if (chip == 0x6050u && adt->ChipId == 0x6051u)
                    chip = 0x6051u;
            }
            for (uint32_t j = 0u; j < 6u; ++j)
                outWindowBases[j] = slotBases[j];
            *outChipId = chip;
            *outIsT8152 = kBaselines[p].IsT8152;
            *outDefaultBoardId = kBaselines[p].DefaultBoardId;
            return 1;
        }
    }

    /* 3. Chip-only live-ADT structural fallback for any N1-capable SoC whose
     *    _CRS passed all 6-window structural/alignment/non-overlap checks. */
    if (adt != NULL && adt->Valid != 0u &&
        AppleCentauriIsN1CapableChipId(adt->ChipId)) {
        for (uint32_t j = 0u; j < 6u; ++j)
            outWindowBases[j] = slotBases[j];
        *outChipId = adt->ChipId;
        *outIsT8152 = (adt->IsGen3Apcie != 0u || adt->ChipId == 0x8152u) ? 1u : 0u;
        *outDefaultBoardId = adtDefaultBoardId;
        return 1;
    }

    return 0;
}

/* Validate a live ADT /chosen/board-id for N1 firmware admission (fail closed
 * when missing/0 or out of the 8-bit board-id range instead of guessing). */
static __inline int
AppleCentauriResolveLiveBoardId(uint32_t adtBoardId, uint32_t *outBoardId)
{
    if (outBoardId == NULL)
        return 0;
    if (adtBoardId == 0u || adtBoardId > 0xffu) {
        *outBoardId = 0u;
        return 0;
    }
    *outBoardId = adtBoardId;
    return 1;
}

#endif /* APPLE_CENTAURI_COMMON_ADT_HELPERS_DEFINED */

enum cen_result {
    CEN_OK = 0, CEN_ARGUMENT = -1, CEN_STATE = -2, CEN_IDENTITY = -3,
    CEN_IO = -4, CEN_TIMEOUT = -5, CEN_MEMORY = -6, CEN_FIRMWARE = -7,
    CEN_PROTOCOL = -8, CEN_QUARANTINED = -9, CEN_CAPACITY = -10
};
enum cen_space { CEN_BAR, CEN_PCI, CEN_DART };
enum cen_phase { CEN_NEW, CEN_DOMAIN, CEN_BOOTING, CEN_READY, CEN_FAILED, CEN_STOPPED };

struct cen_memory { void *va; uint64_t pa; size_t size; void *token; };
struct cen_dma { void *va; uint64_t iova; size_t size; uint64_t token; };
struct cen_config {
    uint32_t chip, board, profile; /* J813: 0x8142/0x24; J804: 0x8152/0x22 */
    uint16_t rid[3]; /* verified 0x100, 0x101, 0x102 */
    uint16_t sid;    /* verified shared SID 0 */
    uint64_t iova_base;
    /* The loaded image's own "Rev a.b.c" string as a << 16 | b << 8 | c; 0 = none found. */
    uint32_t fw_rev;
};

/* Callbacks return zero on success. The caller serializes EVERY core call.
 * allocate supplies contiguous, coherent/noncached, zeroable physical memory
 * with both VA and PA aligned to 16 KiB and exactly the requested byte count;
 * it supplies no IOVA and retains no allocation on error.
 * read/write access owned translated resources.
 * quiet(-1) drains ALL three functions; quiet(1/2) drains only that radio.
 * Success means DMA can no longer complete, not merely that BME was cleared.
 * prepare verifies PCI identity, programs the supplied MSI mailbox and enables
 * that function. cycle performs the measured root-port transition while all
 * provider allocations stay pinned. authenticate must check the full image
 * against the exact permitted firmware identity, not just an FTAB signature.
 * The input firmware must remain immutable throughout cen_core_boot.
 */
struct cen_host {
    void *context;
    int (*allocate)(void *, size_t, struct cen_memory *);
    void (*release)(void *, struct cen_memory *);
    int (*read32)(void *, enum cen_space, unsigned, uint32_t, uint32_t *);
    int (*write32)(void *, enum cen_space, unsigned, uint32_t, uint32_t);
    int (*barrier)(void *);
    void (*delay_ms)(void *, unsigned);
    int (*quiet)(void *, int);
    int (*prepare)(void *, unsigned, uint64_t);
    int (*cycle)(void *);
    int (*authenticate)(void *, const void *, size_t);
    /* Optional monotonic microseconds for wall-clock wait bounds. */
    uint64_t (*now_us)(void *);
};
struct cen_slot {
    struct cen_memory memory;
    uint64_t token;
    uint32_t page, pages;
    unsigned owner;
};
struct cen_core {
    struct cen_host host;
    struct cen_config config;
    enum cen_phase phase;
    int error, installed, standby_clamped;
    uint32_t boot_step;
    uint32_t tlb_command;
    /* Initial v2 fault state, retained even when admission fails. Bitmap words
     * cover the hardware stream count; only SID0 is owned by this provider. */
    uint32_t dart_version, dart_streams, exception_bitmap[8];
    uint32_t exception_status, block_error, diagnostic_lock;
    uint32_t inherited_sid, inherited_tcr, inherited_ttbr;
    uint64_t exception_address;
    uint64_t serial;
    unsigned acquired, used, quiet;
    struct cen_memory tables;
    struct cen_memory rejected;
    /* Secondary FTAB buffer handed to the firmware, and its "cras" region:
     * where the firmware writes its crash record (diagnostics only). */
    struct cen_dma secondary;
    uint32_t crash_offset, crash_length; /* Invalid allocator result: never free an uncertain alias. */
    struct cen_slot slots[CEN_CORE_SLOTS];
    uint8_t pages[CEN_CORE_APERTURE / CEN_CORE_PAGE / 8u];
};

/* Zero-initialize a new object. It is single-epoch and cannot be reinitialized. */
int cen_core_init(struct cen_core *, const struct cen_host *, const struct cen_config *);
int cen_core_boot(struct cen_core *, const void *firmware, size_t size);
int cen_core_acquire(struct cen_core *, unsigned function);
int cen_core_allocate(struct cen_core *, unsigned function, size_t size, struct cen_dma *);
int cen_core_quiesce(struct cen_core *, unsigned function);
int cen_core_free(struct cen_core *, unsigned function, uint64_t token);
int cen_core_release(struct cen_core *, unsigned function);
int cen_core_standby_quiesce(struct cen_core *);
int cen_core_shutdown(struct cen_core *);
/* Owner stop after every consumer device was removed: drop leases whose
 * consumers could not release them (failed quiescence keeps DMA quarantined).
 * Only valid immediately before cen_core_shutdown, whose whole-device quiet
 * stops that DMA before any page is released; returns the leases dropped. */
unsigned cen_core_abandon_leases(struct cen_core *);
/* The firmware crash region while the secondary buffer is live: CEN_OK with
 * a pointer and length, CEN_STATE otherwise (no region, not booted, stopped). */
int cen_core_crash(struct cen_core *, const uint8_t **, size_t *);

#endif
