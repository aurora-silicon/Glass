# T6031 (M3 Max / J516c, G15C) macOS 27.2 (`26B123`) Failure Model

Written prior to implementing `core/agxw_g15_boot.{h,c}`, `core/agxw_g15_job.{h,c}`, and `AGXW_PROFILE_J516C` integration in `AppleAgxWddm`. Every item is grounded in observed J516c (`Mac15,9` / T6031) hardware/firmware ABI behavior (`RTKit-3514.41.1`), J516c ADT (`26B123`), public Linux `asahi` (`g15/*`, `g16/*`), and Mesa AGX.

---

## 1. Platform Admission, Resources & Interrupts

1. **Wrong Hardware ID or Legacy Fallback**: Accepting `AURA8171` as J516c (or vice versa) would map T8142 MMIO (`0x5_8000_0000`) on T6031 (`0x4_0800_0000`) and cause an immediate SError/bus fault.
   - *Mitigation*: `AppleAgxWddmUnified.c` *(formerly `AppleAgxWddmJ813.c`)* matches `ACPI\AURA8171` (J813, `AGXW_PROFILE_J813`) and `ACPI\AURA6031` (J516c, `AGXW_PROFILE_J516C`) separately, validates exact per-board MMIO bases/lengths and carveout sizes via `core/agxw_unified_resources.{h,c}` *(consolidated from `agxw_j516c_unified_resources()` in Wave 6A)* and `asi_direct_resources_validate_ex(&asi_dcp_board_j516c, ...)`, and refuses any mismatch between PDO HID and `AgxwDiagnosticHardwareProfile`.
2. **Unacked Level-Triggered DCP IRQ Storm (`IRQ 993`)**: `AppleDisplay` owns `dcp_mbox` in polled mode; exposing `IRQ 993` (`dcp_mbox recv-not-empty`) in `GPUF.asl` causes Windows to unmask AIC3 1032 and storm `AgxwInterruptRoutine` at DIRQL.
   - *Mitigation*: `GPUF.asl` (Mu commit `d99b090`) exposes ONLY `IRQ 992` (`AIC3 1246`, `agx_mbox recv-not-empty`). `AppleAgxWddmUnifiedGpu.c` *(formerly `AppleAgxWddmG17.c`)* sets `G17IrqWindows[AGXW_G17_ROLE_GFX]` to `gfx-asc` and leaves `G17IrqWindows[AGXW_G17_ROLE_GFX1] = NULL`, draining only role 0.
3. **Overlap Between iBoot GPU Carveouts and OS RAM**: Mapping any of the 7 iBoot regions (`gfx-handoff`, `gpu-region`, `gfx-shared-region`, `gfx-shared-l2-region`, `gfx-text 0x60000`, `gfx-data 0x12c000`, `gfx-data-shared-ro 0x8000`) if overlapping `MmGetPhysicalMemoryRanges()` corrupts Windows memory.
   - *Mitigation*: Both Mu (`AuraJ516cGpuDevice.c`) and KMD (`agxw_j516c_unified_resources`) independently prove 16 KiB alignment, pairwise disjointness, 42-bit DRAM bounds, exact firmware segment sizes, and zero overlap with OS RAM before mapping anything.
4. **Spurious T8142 PMC Floor Access**: Writing T8142 PMC voter addresses (`AGXW_G17_PMC_VOTERS_PA`) on T6031 touches unmapped/unrelated SoC registers.
   - *Mitigation*: `AgxwG17BootSession` disables `p->pmc_floor = 0` on `AGXW_PROFILE_J516C`.

## 2. Cold Admission, PMGR Power, Pre-RUN MMIO & PPL Handoff

5. **Unpowered SGX Access (SError)**: Reading `SGX+0xd04000` (`ID_VERSION`) or `SGX+0xe01500` (`CORE_MASKS`) before powering `AFR` (`SGX+0xe80100`) and `GFX` (`SGX+0xe80110`) to `PS_ACTIVE (0xf)` and writing `SGX_START_POKE = 0x70001` to `SGX+0xd14000` triggers an SError or reads zeros.
   - *Mitigation*: Strictly power `AFR`, confirm `[7:4] == 0xf`, power `GFX`, confirm `[7:4] == 0xf`, write `0x70001` to `SGX+0xd14000`, then read identity (`family == 0x07`, `dies == 1`, `clusters == 4`, `cores_per_cluster == 10`, `total_cores > 0 && <= 40`).
6. **Non-Zero `pagetables` (`PTPB`) or Premature `root[2]`**: The 26B123 GPU firmware builds its own `L1[0]/L2[0]/L3` tables and writes `root[2] = (Gx2S & 0x3ffffffc000) | 0x403` during cold init. Dirty `pagetables` or host-patched `__DATA` causes firmware fault on boot.
   - *Mitigation*: Zero `pagetables` (`0x40000`), `shared_l2` (`0x4000`), `ttbs` (`0x4000`), and `handoff` (`0x4000`) before starting ASC. Never write `__TEXT` or `__DATA`. Write only `TTBAT[0] = (lower_root | 1, PTPB | 1)` and populate host-window L2/L3 entries inside `shared_l2` (`Gx2S`).
7. **PPL Handoff Magic & Inverted `+0x638` Status Byte**: Missing AP magic `0x4b1d000000000003` at `handoff+0x0` before `ASC RUN` stalls firmware handoff validation. Reading `+0x648` (G16G) instead of `+0x638` (G15C), or interpreting `0` as suspended instead of awake, misreads GPU power state and breaks TTBAT handoff locking.
   - *Mitigation*: Write `handoff+0x0 = 0x4b1d000000000003`, `cur_slot (+0x20) = 0xffffffff` before asserting `gfx-asc+0x44 |= 0x10`. Take the Peterson/PPL lock on `handoff` for every TTBAT mutation (`publish_context` / `replace_context`); check `handoff+0x638 == 0` for awake.
8. **Missing `GFXCAXI2AF` Enable**: Skipping RMW bit 0 of `SGX+0x1000104` and `SGX+0x1000108` before `ASC RUN` can block AXI2AF fabric transactions.
   - *Mitigation*: RMW `|= 1` on both registers before `ASC RUN`.

## 3. RTKit v12 27.2 Handshake, InitData & DevCtl

9. **RTKit v12 Buffer-Request Protocol Mismatch (`COPROC_PLACES_BUFFERS`)**: On 27.2, firmware sends no IOP power-state request on cold boot, strictly requires `HELLO_ACK(12, 12)`, sends an EP1 (`CRASHLOG`) `BUFFER_REQUEST` naming `__DATA_SHARED_RO` (`0xfffffc000018c000`, `0x8000`) which host must echo unchanged, and expects a host-allocated `0x8000` log buffer on EP1 encoded as `(0x9ULL << 52) | (8ULL << 44) | (log_va & 0xfffffffffffULL)`.
   - *Mitigation*: Implement exact RTKit v12 state machine matching the 27.2 firmware handshake. Any crashlog message or unexpected failure records `trace.failed_stage`, stops ASC, and retains all firmware-visible allocations until reboot.
10. **Wrong `ROOT` Magic or Zero `ROOT+0x2c`**: The 26B123 GPU firmware aborts InitData immediately unless `ROOT+0x00 == 0x0c8a836f049604b8` and `ROOT+0x2c != 0` (`ROOT+0x28 = 1ULL << 32`).
    - *Mitigation*: Encode exact 26B123 G15C root magic and 3-level UAT geometry descriptors at `ROOT+0x30..0x94`.
11. **IO-Map Slot Mismatches on T6031 (Data Abort / SError)**:
    - Using G16G slot 33 (`0xd58000` instead of T6031 `0xd50000` `CRE`), slot 37 (`0x8000` instead of `0x20000` `ScratchRam` with `0xc000` fallback retention at `+0x14000`), or leaving slot 40 (`0x4_08e0_0000` `DFenderMGPUCfg`) unmapped/RO causes an immediate firmware abort.
    - *Mitigation*: Map all 22 active T6031 slots (hardware-verified for T6031 G15C) with exact T6031 PAs, lengths, tags, and `MMIO_RW`/`MMIO_RO` UAT PTEs, leaving slot 13 (`ANE1`) and all 37 unused slots zeroed.
12. **`GLOBALS` (`0x1260`B) 4-Cluster Table Corruption**: Writing G16G's `(0xe0c, 250)` into G15C `GLOBALS` corrupts the 4-cluster calibration table (`+0xa15..+0x1215`)! Writing soft-fault at `+0xe2c` instead of `+0x1235` disables soft-faults.
    - *Mitigation*: Zero `+0xa05..+0x1215`; write exact G15C offsets (`+0x24=3000`, `+0x38=1`, `+0x74=1`, `+0x7c=116739`, selectors `[+0x8c,+0x90,+0x9c]=100`, `+0x7f0=1`, `+0x99c..+0x9dc` shifted `+4`, `+0x1235=3`).
13. **`POWER_PERFORMANCE` (`0x9c68`B) SError / NaN Abort**:
    - Leaving `+0x9c..+0xa8 == 0` causes an SError on first GPU power-up.
    - Leaving `+0xaa8 == 0` causes `fdiv` NaN and data abort.
    - Putting power-sampling words at G16G offsets instead of G15C `+0x408`-shifted offsets (`+0x2dec/+0x2df8/+0x2e00/+0x2fc4/+0x3018/+0x301c`) causes divide-by-zero in the power filter.
    - Setting non-zero `+0x2278/+0x2280` or `+0x4bb8/+0x4bc0` causes firmware to dereference unpopulated sensor tables.
    - *Mitigation*: Populate all verified G15C offsets; keep sensor masks and `aon_va (+0x9360)` zeroed.
14. **`MAIN` (`0x2790`B) Core-Mask Clobber & DVFS Table Mismatch**:
    - Writing non-zero `MAIN+0x267c` or `MAIN+0x2684` (e.g. G16G's `8`) triggers firmware to overwrite `DFender+0x1500..+0x1508`, zeroing all 40 cores!
    - *Mitigation*: Leave `MAIN+0x267c = 0` and `MAIN+0x2684 = 0`. Populate exact live J516c 9-row GPU DVFS (4 clusters in lanes `0..3`), 7-row CS (`+0x1b64`, `0x148`B), and 7-row AFR (`+0x1cac`, `0x148`B) tables plus secondary Table-B (`+0x1df4`, `0x848`B).
15. **DevCtl Idle-Between-Doorbells Crash & Wrong `IMPORT_GLOBALS` Opcode**:
    - Sending `IMPORT_GLOBALS` and `START` behind two separate doorbells allows 26B123 to idle-power-off between them and crash on wake. Using `0x35` instead of `0x30` fails to run runtime re-imports properly.
    - *Mitigation*: Enqueue `0x30` (`IMPORT_GLOBALS`) + `0x0a` (`START`) into DevCtl slots 0 and 1, update `*[RUNTIME+0x18] = 2`, verify `FirmwareData+0x51b4 == 1`, ring ONE EP `0x21` DevCtl doorbell `0x0084000000000011ULL`, wait for `Control+0x14 == 1 && devctl.read == 2 && devctl.completion == 2`, then send `0x0083000000000010ULL`.

## 4. Client VM Layout & Multi-Process WDDM Isolation

16. **Conflict Between Mesa `g17p_vdm_alias_heap` and KMD Driver Range**:
    - On G15C (`agx_chip_native_agx3 == true`), Mesa allocates compact VDM aliases in `[0x10_0080_0000, 0x10_0200_0000)` and `[0x10_8000_0000, 0x11_0000_0000)`. Reserving J813's `[0x10_0040_0000, 0x18_0000_0000)` would reject every render batch!
    - *Mitigation*: `AGXW_PROFILE_J516C` defines TWO exact 32-MiB-aligned KMD driver ranges matching Linux `g15/hw.rs::client` and Mesa `agx_va_runtime_hole.h`:
      - Range 1 (`private_start..private_end`): `[0x10_0200_0000, 0x10_8000_0000)` (compact pass slots `0x10_0608_0000` & `PB_PAGE_LIST` `0x10_7400_0000`).
      - Range 2 (`private2_start..private2_end`): `[0x70_0000_0000, 0x71_0000_0000)` (`CLIENT_APERTURE`: USC/UMA pools, TPC, tilemap, CT, PB heap, work/preempt/aux buffers).
    - Both ranges are reserved per process via `DxgkCbReserveGpuVirtualAddressRange` in `AppleAgxWddmProcess.c`, skipped by `AppleAgxWddmPaging.c`, admitted by `AppleAgxWddmUnifiedRender.c` *(formerly `AppleAgxWddmG17Render.c`)* object checks, and excluded by `agxw_profile_user_range()`.

## 5. G15C 26B123 Work Execution, PB/UMA Lifetime & Fault Recovery

17. **Wrong Register Selector List or Cluster Count (`SEL` / `ComputeRegs`)**:
    - Emitting G16G's 66 TA / 82 FS / 24 Compute selectors on G15C hardware drops 13 G15 TA selectors and 2 G15 FS selectors and writes invalid G16-only registers.
    - Using 2-cluster `ComputeRegs` (`fresh = false`) faults the very first compute job on J516c.
    - *Mitigation*: Encode the exact V26B123 work container (`TA 0x940`, `FS 0xca0`, `Compute 0x2000`, `QueueInfo 0x24c0` with `header=0x80, class_c=+0x44, busy=+0x54, sched_ctx=+0x78`) populated with G15C's 72 TA, 79 FS, and 22 Compute hardware selectors (`tail=0x2980`, `ptc=0x6000400020`, `dupm=0x3c000000140`, `reg_1a0e9=0`, `fresh=true`).
18. **Premature Reuse or Scrubbing of Firmware-Owned PB/UMA Descriptors & Work Slots**:
    - Resetting `uma_manager_image` / `pb_manager_image` while firmware still holds internal counters, or freeing firmware-mapped DMA pages after a fault, causes silent corruption or host DMA corruption.
    - *Mitigation*: Retain every firmware-visible allocation until reboot. Serialize one render/compute generation at a time per shared job session (`agxw_g17_job` contract), prove full stamp + `qstate.DONE == qstate.WRITE` + `qinfo.busy == 0` retirement before handoff or reuse, preserve firmware-mutated UMA/PB descriptors across submits, and fault-stop the ASC cleanly on any timeout, firmware event type `0/4/8`, or crashlog.
19. **Missing `TLBI` / Memory Barriers Before Doorbell**:
    - Posting a `SubmitRecord` or updating `TTBAT[ctx]` without `dsb sy` and `TLBI ASIDE1OS` / `VMALLE1OS` causes stale GPU page-table walks or GMMU faults.
    - *Mitigation*: Issue `ops.barrier()` before advancing any ring write pointer or ringing EP `0x21` doorbell, and `ops.tlbi_asid()` / `ops.tlbi_all()` after every UAT/TTBAT update.
20. **Render Geometry Exceeding Fixed TPC / Tilemap Buffer Size**:
    - A render pass whose `tpc_bytes` or `tilemap_bytes` exceeds the allocated TPC (`16 MiB`) or Tilemap (`8 MiB`) slots would overrun into adjacent VA or fault.
    - *Mitigation*: Check `geo.tpc_bytes <= TPC_SIZE` (`16 MiB`) and `geo.tilemap_bytes <= TILEMAP_SIZE` (`8 MiB`) and `geo.width/height/layers/samples/utiles` before writing any descriptor; refuse cleanly with `AGXW_G17_JOB_ERR_TRANSLATE` without faulting the session.
