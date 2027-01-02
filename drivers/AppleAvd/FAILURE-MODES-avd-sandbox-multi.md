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

### FM-SM3 — Unbounded Handles, DMA Memory OOM, and `FreeSpans` IOVA Leakage
- **Failure:**
  1. Unbounded `CreateFile` calls exhaust non-paged pool (~18.5 KiB per `AVD_HANDLE_CTX`).
  2. A single sandboxed tab can allocate up to `256 * 64 MiB = 16 GiB` of non-paged memory and exhaust the entire ~1 GiB CM3 DART IOVA window, OOMing the OS or starving other tabs.
  3. Under multi-tab interleaved alloc/free fragmentation, `AVD_MAX_IOVA_SPANS = 512` overflows and `AvdIovaFreeLocked` silently drops freed IOVA spans, permanently leaking DART address space.
- **Required behavior:**
  - Cap open handles at `AVD_MAX_OPEN_HANDLES = 256` (atomic increment/decrement, decremented synchronously in `EvtFileCleanup` with `EvtFileClose` fallback) and lazily allocate per-handle `AVD_USER_BUF[256]` arrays on first `IOCTL_AVD_ALLOC_BUF` so idle pre-opened D3D11/D3D12 desktop handles do not consume 22 KiB of NonPagedPool each.
  - Cap per-handle DMA memory at `AVD_MAX_DMA_BYTES_PER_HANDLE = 256 MiB`, global DMA memory at `AVD_MAX_DMA_BYTES_GLOBAL = 768 MiB`, and global live user DMA buffers at `AVD_MAX_BUFS_GLOBAL = 1024`.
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

### FM-SM7 — HVCI Non-Executable Memory & CPU Stall Compliance
- **Failure:**
  1. `MmMapLockedPagesSpecifyCache` in `AvdAllocUserBuf` omits `MdlMappingNoExecute`.
  2. `MmAllocateContiguousMemorySpecifyCache` lacks an explicit `Protect` argument (can produce RWX kernel mappings under HVCI Code Integrity checks).
  3. `AvdQfwStreamWordsLocked` spins with `KeStallExecutionProcessor(20)` for up to 1 full second at `APC_LEVEL` when CM3 stalls, starving a CPU core.
  4. `TimeoutMs` ceiling of 10 s lets a hostile tab stall all concurrent clients for 10 s.
- **Required behavior:**
  - Pass `NormalPagePriority | MdlMappingNoExecute` to `MmMapLockedPagesSpecifyCache`.
  - Replace all `MmAllocateContiguousMemorySpecifyCache` calls with `MmAllocateContiguousNodeMemory(..., PAGE_READWRITE [| PAGE_NOCACHE], MM_ANY_NODE_OK)` and free with `MmFreeContiguousMemory`.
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
