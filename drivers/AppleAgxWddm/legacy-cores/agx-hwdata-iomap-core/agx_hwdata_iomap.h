/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_HWDATA_IOMAP_H
#define NTASI_AGX_HWDATA_IOMAP_H

/*
 * AGXHWDataB.io_mappings for T602x / G14X, built at runtime.
 *
 * ---------------------------------------------------------------------------
 * WHY THIS EXISTS
 * ---------------------------------------------------------------------------
 * AppleAgxGpu currently treats the three firmware "hardware data" structures
 * -- HwDataA, HwDataB and Globals -- as OPAQUE PRE-BUILT BLOBS that some
 * earlier boot stage is expected to have produced and handed over in DRAM:
 *
 *     cores/agx-initdata-core/agx_initdata.h:44
 *         "builder consumes m1n1/Asahi-generated HwDataA/HwDataB/Globals
 *          blobs rather than [building them]"
 *     cores/agx-initdata-core/agx_initdata.h:800
 *         "(HwDataA, HwDataB, Globals) remain opaque here and must be
 *          supplied as the [caller's buffers]"
 *
 * That design is what forces `_CRS` resources 5, 6 and 7 (hw_data_a,
 * hw_data_b, globals) to exist at all, and those three resources are exactly
 * why firmware refuses to publish NTAS0023. From the Mu decision record
 * (AcpiPlatformDxe/AcpiPlatform.c:551-558):
 *
 *     "in Asahi these three are not preboot carveouts at all. HwDataA/
 *      HwDataB/Globals are AGX initdata structures the GPU driver builds
 *      itself at runtime from the ADT power/perf tables; m1n1 only forwards
 *      those tables and never allocates a region. If AppleAgxGpu built them
 *      the same way, resources 5-7 would not need to exist and NTAS0023
 *      could be published today from resources 0-4 alone."
 *
 * This core is the first, fully-verifiable step of building them that way.
 * It supplies the one part of HwDataB that is pure per-SoC constant data:
 * the `io_mappings` array.
 *
 * ---------------------------------------------------------------------------
 * PROVENANCE  (all VERIFIED, read directly from the local m1n1 checkout)
 * ---------------------------------------------------------------------------
 * Reference: the sibling m1n1 fork (MIT), which implements the same
 * G13/G14/G14X firmware contract Asahi's drm/asahi implements.
 *
 *   - The 25-entry T602x table, verbatim:
 *       proxyclient/m1n1/agx/initdata.py:97-125  (`chip_id in (0x6020,
 *       0x6021, 0x6022)` branch of `build_iomappings`)
 *   - The per-entry wire ABI:
 *       proxyclient/m1n1/fw/agx/initdata.py:1013-1032  (`class IOMapping`)
 *         phys_addr u64 / virt_addr u64 / size u32 / range_size u32 /
 *         readwrite u64   -- 32 bytes, little-endian
 *   - The array length, which is firmware-version dependent:
 *       proxyclient/m1n1/fw/agx/initdata.py:1067-1070
 *         V <  V13_0B4              -> 0x14 entries
 *         V13_0B4 <= V < V13_3      -> 0x17 entries
 *         V13_3   <= V < V13_5B4    -> 0x18 entries
 *         V >= V13_5B4              -> 0x19 entries   <-- J414s pins 13.5
 *   - The page-alignment rule applied to every mapped range:
 *       proxyclient/m1n1/agx/initdata.py:10-14  (`iomap()` inner helper)
 *         off  = phys & 0x3fff
 *         map(phys - off, size + off)   at 16 KiB granularity
 *         virt_addr reported to firmware = allocated_va + off
 *   - That T6020 is G14X at all:
 *       proxyclient/m1n1/constructutils.py:805 (ladder ["G13","G14","G14X"])
 *       proxyclient/m1n1/constructutils.py:886 (soc_generation "H14" plus
 *       chip_id < 0x8000  =>  G14X)
 *
 * The `mcc_cnt` multiplier on the MCache entry is per-die-count and is the
 * only chip-id-dependent value in the table (initdata.py:98).
 *
 * ---------------------------------------------------------------------------
 * WHERE THE TABLE DELIBERATELY DEPARTS FROM m1n1's PYTHON  (2026-08-06)
 * ---------------------------------------------------------------------------
 * The Asahi Linux driver -- the implementation that actually boots this
 * firmware on J414s hardware -- disagrees with m1n1's proxyclient python in
 * two places, and this table follows Asahi for both
 * (linux-asahi drivers/gpu/drm/asahi/hw/t602x.rs:9-45, gpu.rs:942-1000):
 *
 *   1. Slot 7 (AnalogTempSensorControllerRegs) is CHIP-CONDITIONAL:
 *      t602x.rs:18-21 matches on chip_id and uses 0x28e460000 for 0x6020,
 *      0x28e478000 only for 0x6021/0x6022. m1n1's python uses 0x28e478000
 *      unconditionally; its t602x branch has no per-chip case and predates
 *      the Asahi special-case.
 *
 *   2. Slot 11 (MCache) is BANKED, not contiguous: Asahi's IOMapping is
 *      {base 0x200000000, count = mcc_cnt, size 0xd8000, stride 0x1000000}
 *      -- mcc_cnt separate physical banks 16 MiB apart, mapped to CONSECUTIVE
 *      GPU VAs. m1n1's python maps one contiguous physical run of
 *      mcc_cnt * 0xd8000 bytes from 0x200000000, which points every bank
 *      after the first at the wrong physical registers. The WIRE ENTRY is
 *      identical either way (phys 0x200000000, total mcc_cnt * 0xd8000,
 *      element 0xd8000); only the physical backing of the VA range differs.
 *      `bank_count`/`bank_stride` below express the Asahi layout.
 *
 * ---------------------------------------------------------------------------
 * WHAT THIS CORE DOES NOT DO
 * ---------------------------------------------------------------------------
 * It does not allocate GPU virtual addresses and it does not touch the UAT.
 * `virt_addr` is deliberately left zero: only the driver owns the UAT and its
 * IO allocator. The caller walks the returned table, maps each present entry
 * through the UAT as Device memory, and writes the resulting VA back. See
 * `ntasi_agx_iomap_map_request()` for the exact alignment arithmetic that
 * mapping step must reproduce.
 *
 * Everything here is pure C11 with no OS headers, host-compilable and
 * host-tested, per the established cores/ pattern.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wire layout of one AGX firmware IO mapping (m1n1 fw/agx/initdata.py:1019). */
#define NTASI_AGX_IOMAP_WIRE_SIZE 32u

/* Largest array any supported firmware version asks for (0x19). */
#define NTASI_AGX_IOMAP_MAX_ENTRIES 25u

/* 16 KiB is the AGX/UAT page size (m1n1 agx/__init__.py PAGE_SIZE = 0x4000). */
#define NTASI_AGX_IOMAP_PAGE_SIZE 0x4000ull

/*
 * The kernel-half GPU VA window the driver must allocate io_mappings VAs
 * from. VERIFIED against Asahi gpu.rs:131:
 *     const IOVA_KERN_MMIO_RANGE: Range<u64> =
 *         0xffffffaf00000000..0xffffffb000000000;
 * Asahi's allocator is a plain bump pointer from the range start
 * (gpu.rs:634-641, next_mmio_iova starts at IOVA_KERN_MMIO_RANGE.start).
 */
#define NTASI_AGX_IOMAP_IOVA_MMIO_START UINT64_C(0xffffffaf00000000)
#define NTASI_AGX_IOMAP_IOVA_MMIO_END   UINT64_C(0xffffffb000000000)

/*
 * SGX SRAM, the second field this feature owns. VERIFIED against Asahi
 * hw/t602x.rs:145-146 (sram_base: Some(0x404d60000), sram_size:
 * Some(0x20000)) and gpu.rs:584-603: for firmware V >= 13.0B4 the driver
 * maps it -- with the firmware-shared UNCACHED protection, NOT the Device
 * MMIO one -- at a VA from the same MMIO window, and stores that VA in
 * HwDataB.sgx_sram_ptr.
 */
#define NTASI_AGX_IOMAP_T602X_SRAM_BASE UINT64_C(0x404d60000)
#define NTASI_AGX_IOMAP_T602X_SRAM_SIZE UINT64_C(0x20000)

/*
 * HwDataB (G14X, firmware 13.5) blob geometry.
 *
 * DERIVED, NOT MEASURED, until the AXGT v7 telemetry probe confirms it on a
 * live blob -- see AppleAgxGpuTelemetry.h "READING THE HWDATA-B LAYOUT
 * PROBE". Derivation, from the #[repr(C)] structs the m1n1 Rust builder
 * (the code that GENERATED the blob) lays the bytes out with
 * (m1n1 rust/src/gpu/raw.rs:584-660, all integer wrappers #[repr(C,
 * packed(1))] per types.rs:13-14, so there is no hidden padding):
 *
 *   V >= V13_0B4, so unk_0/unk_10 are absent:
 *     0x000 unk_8                u64   = 0x14_00000000   (initdata.rs:433)
 *     0x008 unk_18               u64   = 0xffc00000      (initdata.rs:436)
 *     0x010 unk_20               u64   = 0
 *     0x018 unk_28               u64   = 0
 *     0x020 unk_30               u64   = IOVA_UNK_PAGE = 0x7f_ffff_8000
 *     0x028 timestamp_area_base  u64   = 0xffffffae10000000
 *     0x030 pad_40               0x20 bytes of zero
 *     0x050 yuv_matrices         0x3f*3*4*2 = 0x5e8 bytes -- builder says
 *           "TODO: yuv matrices" (initdata.rs:444) so ALL ZERO in the blob
 *     0x638 pad_1c8              8 bytes of zero
 *     0x640 io_mappings          25 * 32 = 0x320 bytes    <-- this feature
 *     0x960 sgx_sram_ptr         u64                      <-- this feature
 *     0x968 chip_id              u32   = cfg.chip_id (initdata.rs:445);
 *           0x6020 on J414s. The one nonzero anchor DIRECTLY adjacent to
 *           the bytes this feature writes: if 0x6020 is measured at 0x968,
 *           io_mappings+sgx_sram_ptr end exactly there and 0x640 is right.
 *     0x9a8 base_clock_khz       u32   = 24000 (initdata.rs:454, 24 MHz)
 *     0x9ac power_sample_period  u32   = 8     (initdata.rs:455, hw cfg)
 */
#define NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE 0x1884u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_QW0_OFF 0x000u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_QW8_OFF 0x008u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_TS_BASE_OFF 0x028u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_ZERO_PREFIX_OFF 0x030u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF 0x640u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF 0x960u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF 0x968u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_BASE_CLOCK_KHZ_OFF 0x9a8u
#define NTASI_AGX_HWDATA_B_G14X_V13_5_POWER_PERIOD_OFF 0x9acu

enum ntasi_agx_iomap_status {
    NTASI_AGX_IOMAP_OK = 0,
    NTASI_AGX_IOMAP_ERR_ARGUMENT,      /* NULL out pointer, zero capacity   */
    NTASI_AGX_IOMAP_ERR_CHIP,          /* chip id not in the verified set   */
    NTASI_AGX_IOMAP_ERR_FIRMWARE,      /* firmware version not supported    */
    NTASI_AGX_IOMAP_ERR_CAPACITY,      /* caller buffer too small           */
    NTASI_AGX_IOMAP_ERR_BLOB_LENGTH,   /* HwDataB shorter than the layout   */
    NTASI_AGX_IOMAP_ERR_BLOB_ANCHOR,   /* chip_id at +0x968 is not the one
                                        * expected: the derived offsets do
                                        * NOT describe this blob. Nothing
                                        * may be written.                   */
    NTASI_AGX_IOMAP_ERR_BLOB_NOT_EMPTY,/* [0x640,0x968) already has nonzero
                                        * bytes: someone else filled it, or
                                        * the layout is wrong.              */
};

/*
 * One entry. `present` false means firmware expects an all-zero slot -- the
 * slot still occupies its index in the array and must be emitted.
 *
 * `bank_count`/`bank_stride` describe the PHYSICAL layout only (Asahi
 * IOMapping count/stride): `bank_count` regions of `range_size` bytes,
 * `bank_stride` apart, starting at `phys_addr`, mapped to CONSECUTIVE GPU
 * VAs. bank_count is 1 (stride 0) for every entry except MCache. The wire
 * entry firmware sees never carries the stride.
 */
struct ntasi_agx_iomap_entry {
    uint64_t phys_addr;
    uint64_t virt_addr;   /* always 0 from this core; driver fills it in */
    uint32_t size;
    uint32_t range_size;  /* == size, except MCache where it is one bank */
    uint64_t readwrite;   /* 1 = RW, 0 = RO (m1n1 _MAPTYPE)             */
    uint32_t bank_count;  /* physical banks backing the VA range, >= 1  */
    uint64_t bank_stride; /* physical distance between banks, 0 if 1    */
    bool present;
    const char *name;     /* static string, diagnostics only            */
};

/*
 * How many io_mappings entries the given firmware version wants.
 * Returns 0 and NTASI_AGX_IOMAP_ERR_FIRMWARE for versions outside the
 * verified matrix. `beta` distinguishes 13.5b4 from 13.5 release only where
 * m1n1 does; pass false when unknown, which selects the conservative bucket.
 */

/*
 * Build the table for `chip_id` (0x6020 / 0x6021 / 0x6022) into `out`.
 *
 * `capacity` must be at least the count reported by
 * ntasi_agx_iomap_entry_count() for the same firmware version; on success
 * `*out_count` is set to that count and entries [0, *out_count) are written.
 *
 * Fails closed: any unrecognised chip id or firmware version writes nothing.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_build(
    uint32_t chip_id, uint32_t fw_major, uint32_t fw_minor,
    struct ntasi_agx_iomap_entry *out, size_t capacity, uint32_t *out_count);

/*
 * The page-aligned mapping request for one entry, reproducing m1n1's
 * `iomap()` arithmetic exactly.
 *
 *   *out_map_phys = phys & ~0x3fff
 *   *out_map_size = size + (phys & 0x3fff), rounded up to a 16 KiB multiple
 *   *out_va_offset = phys & 0x3fff
 *
 * After mapping `*out_map_size` bytes at `*out_map_phys` to some VA `base`,
 * the value firmware must be given is `base + *out_va_offset`.
 *
 * Returns NTASI_AGX_IOMAP_ERR_ARGUMENT for an absent entry or NULL outputs.
 *
 * NOTE ON m1n1 PARITY: m1n1 allocates `size + 0x4000 + off` bytes of VA and
 * maps `size + off`. The extra page is slack in its own allocator, not part
 * of the mapping, so it is not reproduced here; the mapped length is
 * identical.
 */

/*
 * Per-bank mapping request. For bank_count == 1 entries, bank 0 is exactly
 * ntasi_agx_iomap_map_request(). For banked entries (MCache), bank i is the
 * page-aligned request for physical bank i, and `*out_va_offset` is the
 * offset FROM THE ENTRY'S VA BASE at which this bank's mapping must land --
 * i * range_size, so the banks are VA-consecutive (Asahi gpu.rs:965-983).
 *
 * Banked entries must be page-aligned in base and bank size; a banked entry
 * that is not is refused (Asahi gpu.rs:959 asserts the same).
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_bank_request(
    const struct ntasi_agx_iomap_entry *entry, uint32_t bank,
    uint64_t *out_map_phys, uint64_t *out_map_size, uint64_t *out_va_offset);

/*
 * Total GPU VA the entry consumes: the sum of its banks' page-rounded
 * mapped lengths. This is what a bump allocator must reserve per entry.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_va_span(
    const struct ntasi_agx_iomap_entry *entry, uint64_t *out_span);

/*
 * MEASURE the copied HwDataB blob before anything writes to it.
 *
 * Verifies, in order:
 *   - blob_len >= NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE      (ERR_BLOB_LENGTH)
 *   - u32 at +0x968 == expected_chip_id                   (ERR_BLOB_ANCHOR)
 *   - every byte in [0x640, 0x968) is zero                (ERR_BLOB_NOT_EMPTY)
 *
 * The anchor check is what converts the DERIVED offsets above into a
 * runtime MEASUREMENT: chip_id is written by the blob's builder
 * (m1n1 initdata.rs:445) at the field immediately after sgx_sram_ptr, so
 * finding the expected value there proves io_mappings+sgx_sram_ptr end at
 * +0x968 in THIS blob, not merely in the struct this header was derived
 * from. Outputs are always written when the pointers are non-NULL, even on
 * failure, so telemetry can carry the observed values.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_precheck(
    const void *blob, size_t blob_len, uint32_t expected_chip_id,
    uint32_t *out_observed_chip_id, uint32_t *out_nonzero_bytes);

/*
 * Serialize all NTASI_AGX_IOMAP_MAX_ENTRIES slots into the blob at +0x640,
 * little-endian, 32 bytes per slot (phys u64, virt u64, total u32, element
 * u32, readwrite u64). `count` must be exactly NTASI_AGX_IOMAP_MAX_ENTRIES:
 * the +0x640/+0x960 offsets are the V13.5 layout, whose array length IS
 * 0x19 -- a different count belongs to a different layout. Every present
 * entry must have virt_addr filled in (nonzero); absent slots are emitted
 * as 32 zero bytes. Refuses (ERR_ARGUMENT) otherwise, writing nothing.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_write(
    void *blob, size_t blob_len,
    const struct ntasi_agx_iomap_entry *entries, uint32_t count);

/* Store `va` into HwDataB.sgx_sram_ptr at +0x960, little-endian. */
enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_write_sram_ptr(
    void *blob, size_t blob_len, uint64_t va);

/* Human-readable status, for logs. Never NULL. */

#endif /* NTASI_AGX_HWDATA_IOMAP_H */
