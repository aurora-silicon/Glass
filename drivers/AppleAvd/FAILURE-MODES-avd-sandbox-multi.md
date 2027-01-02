# AppleAvd Sandbox DACL, Multi-Client Isolation, HVCI, and Idle-Wakeup Failure Modes

Failure-mode specification written prior to implementing hardening fixes and E2E/host verification tests for `drivers/AppleAvd/AppleAvd.c` and `drivers/AppleAvd/tools/avd-test.c`.

Scope: production hardening of `AppleAvd.sys` for sandboxed Windows browsers (Microsoft Edge / Chromium LPAC GPU process), UWP / Windows Store Media Player (AppContainer), Media Foundation (`AuroraVideoDecMft.dll`), PnP live updates without reboot, and concurrent multi-tab hardware video decode across M3–M6 (preserving Wave 6B live-ADT `AppleAvdAdtCore.h` and `Glass#330` T8110 v2 `DartHasCtcFlush`).

## Enumerated Failure Modes

### FM-SM1 — Sandbox DACL Gaps & Unprivileged `IOCTL_AVD_RESET` DoS / T6041 Brick
- **Failure:**
  1. If `\Device\AppleAvd` (FDO or PDO) omits `S-1-15-2-1` (AppContainer / `AC`) or `S-1-15-2-2` (Low Privilege AppContainer / `LPAC`) with `FILE_GENERIC_READ | FILE_GENERIC_WRITE`, Edge/Chromium GPU sandboxes and UWP apps fail `CreateFile` with `ERROR_ACCESS_DENIED`.
  2. Calling `AvdApplyLpacDeviceDacl(NULL)` dereferences a NULL `PDEVICE_OBJECT`.
  3. Any unprivileged user, AppContainer, or LPAC browser tab can issue `IOCTL_AVD_RESET`, tearing down shared AVD hardware out from under active decode tabs — and on `APPLE_AVD_QUIRK_NO_RECOVERY_RESET` silicon (T6041 M4 Max), permanently parking DART and breaking decode until reboot.
  4. Checking caller privilege inside `AvdEvtIoDeviceControl` (a KMDF parallel passive queue that may dispatch on a SYSTEM worker thread) would falsely see `LocalSystem` instead of the caller's token.
- **Required behavior:**
  - Protected DACL on both FDO and PDO grants `SY`/`BA` `FILE_ALL_ACCESS` and `AU`/`AC (S-1-15-2-1)`/`LPAC (S-1-15-2-2)` `FILE_GENERIC_READ | FILE_GENERIC_WRITE`, with NULL guard in `AvdApplyLpacDeviceDacl`.
  - `IOCTL_AVD_RESET` authorization runs in `AvdEvtIoInCallerContext` (guaranteed caller thread context at `PASSIVE_LEVEL`): non-`KernelMode` callers must pass `SeTokenIsAdmin` with impersonation level `>= SecurityImpersonation`, else `STATUS_ACCESS_DENIED`.
  - Under `HwLock -> DartLock`, `IOCTL_AVD_RESET` returns `STATUS_DEVICE_BUSY` whenever any *other* handle owns active DMA buffers (`g_Avd.TotalUserDmaBufs > callerBufs` for the current `HwGen`), protecting active decode clients while still allowing admin reset when desktop D3D11/D3D12 processes (`dwm.exe`, `Explorer.exe`, etc.) hold idle 0-buffer pre-opened handles.

### FM-SM2 — Missing PnP Device Interface (`GUID_DEVINTERFACE_APPLE_AVD`) for Live Updates
- **Failure:**
  - `AppleAvd.sys` only exposes `\DosDevices\AppleAvd` (`\\.\AppleAvd`) and registers no KMDF device interface, preventing user-mode Media Foundation clients (`AuroraVideoDecMft.dll`) from using `CM_Register_Notification(CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE)` for PnP arrival/re-open after live driver updates without reboot.
- **Required behavior:**
  - Register `GUID_DEVINTERFACE_APPLE_AVD` (`{a8b4f310-6e2d-4c89-9f41-72b3e5d0c194}`) via `WdfDeviceCreateDeviceInterface` in `AvdEvtDeviceAdd` while preserving `\\.\AppleAvd` symbolic link compatibility and inheriting the FDO/PDO LPAC DACL.

### FM-SM3 — Unbounded Handles, DMA Memory OOM, 4K/Multi-Tab Quota Exhaustion, and `FreeSpans` IOVA Leakage
- **Failure:**
  1. Unbounded `CreateFile` calls exhaust non-paged pool (~18.5 KiB per `AVD_HANDLE_CTX`).
  2. A single sandboxed tab without a cap can allocate up to `256 * 64 MiB = 16 GiB` of non-paged memory and exhaust the DART IOVA window, OOMing the OS or starving other tabs.
  3. Conversely, an overly tight `256 MiB` per-handle cap exhausts DMA quota at ~9–10 4K 8-bit NV12 DPB slots (producing black frames during 4K playback/seek) or just 5 4K 10-bit P010 slots (~260 MiB), and starves Chromium/Edge LPAC GPU processes that multiplex all concurrent video tabs over a single pre-opened handle.
  4. Under multi-tab interleaved alloc/free fragmentation, `AVD_MAX_IOVA_SPANS = 512` overflows and `AvdIovaFreeLocked` silently drops freed IOVA spans, permanently leaking DART address space.
- **Required behavior:**
  - Cap open handles at `AVD_MAX_OPEN_HANDLES = 256` (atomic increment/decrement, decremented synchronously in `EvtFileCleanup` with `EvtFileClose` fallback) and lazily allocate per-handle `AVD_USER_BUF[256]` arrays on first `IOCTL_AVD_ALLOC_BUF` so idle pre-opened D3D11/D3D12 desktop handles do not consume 22 KiB of NonPagedPool each. Keep `APPLE_AVD_MAX_BUFS_PER_HANDLE = 256u` in `AppleAvdIoctl.h` for ABI stability (sufficient for 10+ concurrent decode streams on one LPAC handle).
  - Cap per-handle DMA memory at `AVD_MAX_DMA_BYTES_PER_HANDLE = 1024 MiB` (1 GiB, accommodating a full 16-slot 4K 10-bit P010 DPB + scratch/slice buffers or multiple concurrent tabs on a shared LPAC handle), global DMA memory at `AVD_MAX_DMA_BYTES_GLOBAL = 2048 MiB` (2 GiB), and global live user DMA buffers at `AVD_MAX_BUFS_GLOBAL = 1024`.
  - Set `AVD_MAX_IOVA_SPANS = 2048` (`> AVD_MAX_BUFS_GLOBAL + 2`), making IOVA free-span overflow mathematically impossible; reserve quotas atomically and roll back completely on every allocation error path.

### FM-SM4 — DMA Use-After-Free & Cross-Tab IOVA Recycling During Active Decode
- **Failure:**
  - `IOCTL_AVD_FREE_BUF` and `AvdEvtFileCleanup` call `AvdDartUnmapLocked` + `AvdIovaFreeLocked` + free physical pages under `DartLock` without synchronizing with `HwLock` (held by `IOCTL_AVD_SUBMIT`).
  - Freeing a buffer (or an abrupt tab crash) while a decode is actively running causes AVD hardware to DMA into freed physical pages or into an IOVA already recycled to another browser tab.
- **Required behavior:**
  - Detach buffers under `ctx->Lock` (after unmapping `UserVa` in caller context), release `ctx->Lock`, then acquire `HwLock -> DartLock` to guarantee any in-flight hardware decode has completed before unmapping DART PTEs, returning the IOVA, and freeing physical memory.
  - Never wake an idle-powered-off decoder during buffer free (do not call `AvdEnsureResumedLocked` or `AvdTouchLocked`).
  - Preserve strict deadlock-free lock order: `ctx->Lock -> DartLock` (alloc only) and `HwLock -> DartLock` (`ctx->Lock` and `HwLock` are never nested).

### FM-SM5 — `UserVa` Mapping Hazards: `ALLOC_BUF` vs `EvtFileCleanup` Race, Cross-Process Abuse, Non-UserMode Calls
- **Failure:**
  1. Without a `ctx->Closing` flag, a concurrent `IOCTL_AVD_ALLOC_BUF` can map a new `UserVa` after `AvdEvtFileCleanup` has finished, causing `AvdEvtFileClose` to skip `MmUnmapLockedPages` and free the MDL/pages while mapped (`BUGCHECK 0x76`/`0xCB`/`0x1A`).
  2. Calling `MmUnmapLockedPages` from a different process (duplicated handle) corrupts the wrong process's address space (`BUGCHECK 0x1A`).
  3. `IOCTL_AVD_ALLOC_BUF` / `IOCTL_AVD_FREE_BUF` fail to reject `KernelMode` requests before mapping `UserMode` VAs.
  4. `IOCTL_AVD_SUBMIT` can execute against a handle already marked `Closing`.
- **Required behavior:**
  - Bind `ctx->OwnerProcess` (`ObReferenceObject(PsGetCurrentProcess())`) at `EvtDeviceFileCreate` and release at `EvtFileClose`.
  - Reject `WdfRequestGetRequestorMode(Request) != UserMode` and `PsGetCurrentProcess() != ctx->OwnerProcess` with `STATUS_ACCESS_DENIED` on `ALLOC_BUF` and `FREE_BUF`.
  - Set `ctx->Closing = TRUE` under `ctx->Lock` in `EvtFileCleanup`; reject new `ALLOC_BUF` and `SUBMIT` with `STATUS_FILE_CLOSED`, AND re-check `ctx->Closing` under `g_Avd.HwLock` inside `IOCTL_AVD_SUBMIT` (closing parallel-dispatch TOCTOU between pre-lock check and `HwLock` acquisition, while `AvdDrainHandleBufs` acquires/releases `HwLock` even for 0-buffer handles).
  - Perform `MmUnmapLockedPages` under `ctx->Lock` when `PsGetCurrentProcess() == MappedProcess` so zero user mappings can survive `IRP_MJ_CLEANUP`; if a duplicated handle closes last in another process while `MappedProcess` is still alive (`PsGetProcessExitStatus == STATUS_PENDING`), attach via `KeStackAttachProcess` at `PASSIVE_LEVEL` to unmap cleanly.

### FM-SM6 — Cross-Generation DART / IOVA Corruption Across PnP Live-Update (`ReleaseHardware` -> `PrepareHardware`)
- **Failure:**
  - If a handle holding buffers from hardware generation `G` closes after `ReleaseHardware` + `PrepareHardware` established generation `G+1`, `AvdFreeUserBuf` unmaps and frees IOVAs in generation `G+1`'s DART and corrupts `G+1`'s quota counters.
- **Required behavior:**
  - Track monotonic `HwGen` on `AVD_DEVICE_STATE` (incremented on every `PrepareHardware`, preserved across `AvdResetHwFields`) and stamp `Buf->HwGen` at allocation.
  - Only unmap DART, return IOVA, and decrement global DMA counters when `HardwareActive && Buf->HwGen == Dev->HwGen`.

### FM-SM7 — HVCI Non-Executable Memory, Large-DMA Startup Latency, & CPU Stall Compliance
- **Failure:**
  1. `MmMapLockedPagesSpecifyCache` in `AvdAllocUserBuf` omits `MdlMappingNoExecute`.
  2. `MmAllocateContiguousMemorySpecifyCache` lacks an explicit `Protect` argument (can produce RWX kernel mappings under HVCI Code Integrity checks).
  3. Allocating large (`>= 1 MiB`) user DMA buffers solely via `MmAllocateContiguousNodeMemory` can spend multiple frame intervals scanning physical memory for a single contiguous run at decoder startup; conversely, mapping an `MmAllocatePagesForMdlEx` MDL without verifying 16 KiB PFN alignment and 4-consecutive-4 KiB-page runs per DART page would silently corrupt DART mappings, or freeing it with `IoFreeMdl` would leak its physical pages.
  4. `AvdQfwStreamWordsLocked` spins with `KeStallExecutionProcessor(20)` for up to 1 full second at `APC_LEVEL` when CM3 stalls, starving a CPU core.
  5. `TimeoutMs` ceiling of 10 s lets a hostile tab stall all concurrent clients for 10 s.
- **Required behavior:**
  - Pass `NormalPagePriority | MdlMappingNoExecute` to `MmMapLockedPagesSpecifyCache`.
  - Replace all `MmAllocateContiguousMemorySpecifyCache` calls with `MmAllocateContiguousNodeMemory(..., PAGE_READWRITE [| PAGE_NOCACHE], MM_ANY_NODE_OK)` and free with `MmFreeContiguousMemory`.
  - In `AvdAllocUserBuf` (PR #474), for rounded allocations `>= 1 MiB` (`1024ULL * 1024ULL`), first request zeroed 16 KiB-aligned DART pages within `[0, paLimit - 1]` via `MmAllocatePagesForMdlEx(..., SkipBytes = AVD_DART_PAGE_SIZE, ..., MmCached, MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED)` (`MdlOwnsPages = TRUE`). Validate zero MDL byte offset, exact byte count, 16 KiB alignment, and 4 consecutive 4 KiB PFNs per DART page in `AvdMapUserMdl` before programming DART PTEs, and release MDL-owned pages via `MmFreePagesFromMdl` + `ExFreePool` in `AvdFreeUserBufHardware`. Fall back to `MmAllocateContiguousNodeMemory(..., PAGE_READWRITE, MM_ANY_NODE_OK)` (also used for `< 1 MiB` buffers) and then to individual 16 KiB-aligned NX chunks if `MmAllocatePagesForMdlEx` returns `NULL`.
  - In `AvdQfwStreamWordsLocked`, stall only for the first 3 ms then yield via `AvdDelayUs(200u)` against a 1000 ms QPC deadline.
  - Clamp `TimeoutMs` max to `5000u` in both CM3 and Kopsia submit paths.

### FM-SM8 — Idle Power-Off & Rapid 30/60 FPS Recovery / Failed-Decoder Livelock
- **Failure:**
  1. After a failed `AvdResetAndRebootLocked` on a non-`NO_RECOVERY_RESET` SoC, `Ready == FALSE` while `ColdSuspended == FALSE` and `DomainOn == TRUE`. Continuous 30/60 fps submits skip `AvdEnsureResumedLocked` (because `!ColdSuspended`), fail `Ready == FALSE`, and call `AvdTouchLocked` — deferring idle power-off indefinitely and wedging the decoder forever.
  2. A wedged `MBOX0` returns `STATUS_DEVICE_BUSY` without resetting CM3, permanently stalling all clients.
  3. `IOCTL_AVD_ALLOC_BUF` does not explicitly guard against `g_Avd.Suspended` before checking `Ready`.
- **Required behavior:**
  - Track `PermanentPark` exclusively for `APPLE_AVD_QUIRK_NO_RECOVERY_RESET` (`AVD-F9` fail-closed on T6041); `AvdEnsureResumedLocked` returns `STATUS_IO_DEVICE_ERROR` without touching PMGR while `PermanentPark` is set.
  - Clear `Dev->Powered = FALSE` under `DartLock` immediately before `AvdPmgrResetSafe` and restore `Dev->Powered = TRUE` under `DartLock` only after `AvdPmgrPowerOn` succeeds, preventing both concurrent `IOCTL_AVD_ALLOC_BUF` DART MMIO during reset and `AvdPowerDownLocked` Mbox/DART MMIO SErrors when `AvdPmgrResetSafe` or `AvdPmgrPowerOn` fails.
  - On non-`NO_RECOVERY_RESET` recovery failure, immediately call `AvdPowerDownLocked` so the failed decoder powers off and sets `ColdSuspended = TRUE` for a clean cold start on the next request.
  - Only call `AvdTouchLocked` when `g_Avd.DomainOn` is TRUE.
  - Recover wedged `MBOX0` via `AvdResetAndRebootLocked` (reporting diagnostics in `AVD_SUBMIT_OUT`).
  - Preserve idle-off invariance: `IOCTL_AVD_GET_CAPS`, `IOCTL_AVD_ALLOC_BUF`, and `IOCTL_AVD_FREE_BUF` never wake an idle-powered-off decoder (`Ready == TRUE && ColdSuspended == TRUE`).

### FM-SM9 — T8110 v2.2+ DART Fault Ack & `DIAG_LOCK` -> `FLUSH_UNLOCK` Multi-Tab Fault Isolation
- **Failure:**
  - On T8110 v2.2+ (`0x0202 <= DartVersion < 0x0300`), `AvdDartCaptureFault` returns early on legacy `AVD_DART_ERROR` or after clearing only the first faulting SID's status register without clearing remaining pending SIDs, without W1C-clearing `AVD_DART_V2_EXCEPTION0` (`0x4000`), without bounds-checking `Dev->Profile->DartSize`, and without unconditionally checking `DIAG_LOCK` (`0x210`) -> issuing `FLUSH_UNLOCK` (`0x400` on `TLB_CMD` without bit 15) even when `pending == 0`. `AvdResetAndRebootLocked` likewise omitted W1C-clearing `AVD_DART_V2_EXCEPTION0`. A fault from one browser tab can leave the DART locked or leak stale fault status into another tab's decode.
- **Required behavior:**
  - Bounds-check all v2 fault registers against `Dev->Profile->DartSize`; never early-return on `AVD_DART_ERROR` before clearing all pending v2 SID status registers and W1C-clearing `AVD_DART_V2_EXCEPTION0` (in both `AvdDartCaptureFault` and `AvdResetAndRebootLocked`); unconditionally invoke `AvdDartUnlockLocked` on T8110 v2.2+ (`0x400u` without bit 15 when `DIAG_LOCK` bit 1 is set) while preserving `DartHasCtcFlush` (`0x600`) in `AvdDartFlushTlbLocked`.

### FM-SM10 — DART IOVA Arena Under-Sizing vs Global Quota & L0/L1/L2 VA-Width Bounds
- **Failure:**
  1. Built-in ADT profile descriptors default `IovaSize` to `0x3FE00000` (1022 MiB). After carving out `AVD_INST_FIFO_BYTES` (12 MiB), only 1010 MiB remains in `FreeSpans`, silently capping even a single handle below `AVD_MAX_DMA_BYTES_PER_HANDLE` (1024 MiB) and capping the device at <50% of `AVD_MAX_DMA_BYTES_GLOBAL` (2048 MiB) — plus triggering premature fragmentation exhaustion across multi-tab alloc/free churn.
  2. `AvdDartGetLeafTableLocked` checks only `l0Idx != 0` in 3-level mode and masks `(Iova >> 36) & 0x7ffu` in 4-level mode without checking `Iova < (1ULL << Dev->DartVaWidth)` or 16 KiB alignment; on a 32-bit `DartVaWidth` DART or an out-of-range IOVA, it can populate L1/L2 entries beyond hardware VA width or wrap L0 indices.
  3. `AvdIovaFreeLocked` checks only `Iova < Dev->Profile->IovaBase` without upper-bound validation against the active arena `[IovaBase, IovaBase + IovaArenaSize)`.
- **Required behavior:**
  - Size the active DART IOVA arena in `AppleAvd.c` to at least `AVD_MIN_IOVA_ARENA_SIZE = 0xFFE00000ULL` (4094 MiB: `[1 MiB, 4 GiB - 1 MiB)` on CM3 SoCs `T8122`/`T603x`/`T604x`/`T8142`/`T6050`, and `[1 TiB + 1 MiB, 1 TiB + 4 GiB - 1 MiB)` on M6 `T8152`), clamped to `(1ULL << Dev->DartVaWidth) - IovaBase` and failing closed (`STATUS_DEVICE_CONFIGURATION_ERROR`) if the hardware VA window cannot hold at least `AVD_INST_FIFO_BYTES + AVD_MAX_DMA_BYTES_GLOBAL`.
  - Dynamically allocate up to 128 32 MiB L2 leaf tables (`l1Idx = 0..127` out of 2048 L1 entries, `l0Idx = 16` on 4-level `T8152`) on demand via `AvdDartAllocTableLocked` with zero fixed L2 table cap overflow.
  - Enforce 16 KiB alignment and `Iova < (1ULL << Dev->DartVaWidth)` in `AvdDartGetLeafTableLocked`, and upper-bound validate `Iova`/`Size` against `Dev->IovaArenaSize` in `AvdIovaFreeLocked`.

### FM-SM11 — M6 (`T8152` `dart,gen3`) 42-Bit PA PTE Encoder Mismatch & Out-of-Range PA Truncation
- **Failure:**
  1. `AvdDartMapPagesLocked` and `AvdDartMapContigLocked` hardcode `ntasi_dart_pte_encode(&ntasi_dart_params_t8110, ...)` even when `Dev->DartVersion >= 0x0300u` (M6 `dart,gen3`). `ntasi_dart_params_t8110` uses `GENMASK(39, 10)` (44-bit PA), whereas `ntasi_dart_params_gen3` uses `GENMASK(37, 10)` (42-bit PA); encoding with `t8110` on Gen3 permits physical addresses `>= 1ULL << 42` to corrupt Gen3 PTE bits `[39:38]` instead of failing closed.
  2. Neither mapping function explicitly checks `phys < Dev->DartPaLimit` and `phys + AVD_DART_PAGE_SIZE <= Dev->DartPaLimit` (nor `PhysBase + offset` wraparound) before encoding/writing leaf PTEs, and page-table allocations (`AvdDartInit`, `AvdDartAllocTableLocked`) do not verify returned physical addresses fit within `Dev->DartPaLimit` (allowing silent truncation on 36–41-bit PA DARTs as well as >=42-bit PAs).
  3. Partial errors partway through a multi-page map must cleanly unmap all earlier pages and flush the DART TLB so no half-mapped DMA buffers leak.
- **Required behavior:**
  - Select `(Dev->DartVersion >= 0x0300u) ? &ntasi_dart_params_gen3 : &ntasi_dart_params_t8110` in both `AvdDartMapPagesLocked` and `AvdDartMapContigLocked`.
  - Explicitly verify `phys < Dev->DartPaLimit` and `phys + AVD_DART_PAGE_SIZE <= Dev->DartPaLimit` (overflow-safe) before encoding/writing any leaf PTE or committing any DART table, failing closed with `STATUS_INSUFFICIENT_RESOURCES` (rolling back any earlier mapped pages and flushing TLB) when out of range or when `ntasi_dart_pte_encode` returns `NTASI_DART_ERR_RANGE`.
