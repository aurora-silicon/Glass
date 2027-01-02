# N1 Windows DART v2 fault-state admission

> [!NOTE]
> **Current status note (post-J813 bring-up & T8152 Gen3 expansion):**
> The DART v2 fault-admission sequence below landed and is hardware-verified on
> J813/J815 (`T8142`) and J714s (`T6050`). In addition,
> `drivers/AppleCentauriCommon/CentauriPlatformCore.c` has since been extended
> beyond the original `1.0 <= version < 3.0` ceiling described below: on Gen3
> targets (`CEN_CORE_PROFILE_GEN3` / `T8152`), `cen_core_init()` admits Gen3
> DART versions `0x300..0x3ff` (while retaining `0x100..0x2ff` on known Gen2
> targets `T8142`/`T6050`/`T6051`). The historical DART v2 failure model and
> replay evidence are preserved below.

## Failure model written before implementation

The physical N1 census reports `PARAMS3=0x2a2a0204` (42-bit PA/VA, v2.4),
`PARAMS4=0x11013` (19 streams), and inherited SID0 TCR/TTBR state. Windows
already rejects inherited translations, uses `0x8100` for v2 SID0 flushes, and
polls command busy both before and after each write. These behaviors stay intact.
Aura must establish the cold ownership contract before Windows can start.

The public Linux reference is `drivers/iommu/apple-dart.c` at
[`3a0da31bcc027d4b0a28b0501e649522c7a232f6`](https://github.com/aurora-silicon/linux/blob/3a0da31bcc027d4b0a28b0501e649522c7a232f6/drivers/iommu/apple-dart.c),
source SHA-256 `e9e4af75967b857d72e0bb7cb43a52a5b223af8b24fc6909e6aa890d0941afcd`.
Its v2 reset completion acknowledges stale exception bitmap words, orders and
reads back the acknowledgement, observes the v2.3 block summary, and conditionally
issues diagnostic unlock. Windows has none of that fault-state handling yet.

The bounded Windows adaptation must account for these failures:

- Never enter diagnostics or acknowledge anything for rejected board/profile,
  protected DART, inherited SID0 TCR/TTBR, invalid page/address widths, invalid
  version, or stream count outside 1..256. *(Historical v2 baseline: the
  original change kept the `1.0 <= version < 3.0` admission range; subsequent
  multi-SoC work in `CentauriPlatformCore.c` extended Gen3 `T8152` targets to
  admit `0x300 <= version < 0x400` while retaining `0x100..0x2ff` for
  `T8142`/`T6050`/`T6051`.)* Only versions >=2.2 have the v2
  exception/diagnostic sequence; only versions >=2.3 have the block-summary
  register.
- The exception register at `0x4000 + 4*i` is one bitmap word per 32 SIDs, not
  one register per SID. N1's 19 streams require only word 0. Never read outside
  `ceil(num_streams/32)` or outside the eight-word architectural maximum.
- The current Windows ownership contract grants the radios SID0 only. Capture
  and reject foreign or out-of-range pending bits before any acknowledgement.
  The Linux whole-controller reset may acknowledge all streams; this Windows
  change must not silently expand its ownership to reserved/PIODMA streams.
- For stale SID0 only, read its status and low/high fault address before W1C.
  Retain the initial bitmap and diagnostic snapshot in the core. A read failure
  must not erase the only diagnostic evidence or issue an unlock.
- W1C must acknowledge the observed SID0 bit only. Perform a host barrier and
  bounded bitmap readback before proceeding. A persistent bit, new foreign bit,
  failed write/barrier/readback, or a pending v2.3 block error stops admission.
  Do not acknowledge a block error with unknown ownership.
- Read `DIAG_LOCK` at `0x210`; bit 1 requests lock-on-error handling. Conditional
  `FLUSH_UNLOCK` is opcode 4 at bits 10:8, hence **0x400**, with no v2 flag.
  The v2 bit 15 is for `FLUSH_SID` only, hence ordinary SID0 flush remains
  **0x8100**. Neither command may be sent while the busy bit is set.
- Both unlock and flush retain the existing bounded pre/post busy polling.
  Failed unlock, stuck busy, or failed command I/O stops before table allocation
  or TTBR/TCR publication; no later firmware work may occur in that attempt.
- Run diagnostics only after the existing endpoint-quiescence callback succeeds,
  but before allocating/publishing Windows translation tables. Do not clear
  inherited translation registers, globally enable streams, unmask an interrupt
  without a Windows handler, retry a failed epoch, or grant DMA-drain success.

Pre-freeze ownership review found an additional failure mode: `FLUSH_UNLOCK` is
controller-global even when its command SID field is zero. A foreign stream may
be active without a pending exception. Before changing that path, extend the
replay for nonzero foreign TCR/TTBR, foreign register-read failure, and a stream
that changes between the initial census and unlock. Require every reported
stream's TCR/TTBR to be zero before the endpoint-quiescence callback or any
diagnostic write, then repeat the census immediately before conditional global
unlock. Preserve the first blocking stream's SID/TCR/TTBR in the core and reject
instead of clearing it. These readbacks complement, but cannot replace, Aura/Mu's
exclusive ownership and quiescence proof.

## Planned production replay and evidence

Extend the existing `tests/e2e/centauri-platform.py` endpoint replay before
changing the core. Its modeled device must enforce W1C semantics, record ordered
diagnostic reads/barriers/commands, reject writes while busy, and permit actual
Control boot and radio DMA only after the expected admission sequence. Cases
cover the physical v2.4 parameters, v2.2/v2.1 register boundaries, maximum/invalid
stream counts, foreign/invalid/sticky exception bits, block errors, and injected
I/O/barrier/command failures. Preserve the failing baseline and fixed source,
ASan/UBSan executable, JSONL transcript, and hashes. Rebuild and verify the actual
ARM64 package after the production engine replay passes; freeze it separately
from the previous package. This is offline evidence, not a Windows hardware run.

## Implemented sequence and evidence

`cen_core_init()` still rejects inherited SID0 TCR/TTBR and protection, then
requires every other reported stream's TCR/TTBR to be zero before the quiescence
callback. It repeats that census immediately before a global unlock. The first
blocking stream's SID/TCR/TTBR is retained without clearing it. After quiescence,
the new fault-admission helper captures the
version/count-bounded initial bitmap and SID0 fault details, acknowledges only
SID0, orders/readbacks the acknowledgement, and refuses residual bitmap/block
faults. `DIAG_LOCK` conditionally selects `0x400`; normal mapping/free/shutdown
flushes retain the version-selected `0x8100`. Both commands share the existing
100-poll, one-millisecond-delay bound. No other stream translation or interrupt
mask is written. The diagnostic snapshot lives in the provider's kernel context;
this change does not introduce a guest diagnostics IOCTL or runtime fault handler.

The initial production-engine baseline had 24 failures out of 57 scenarios;
the ownership-review extension exposed 16 failures in the first candidate's
64-scenario replay before the global-unlock guard was added. The final engine
passes all 64 under ASan/UBSan. Successful v2.4 stale-fault recovery then
executes the real Control firmware/ring state machine against the endpoint model,
performs radio DMA/map/free operations, and drains all 17 allocations at shutdown.
The transcript proves W1C -> barrier -> bitmap readback -> block/DIAG reads ->
`0x400` -> busy-clear before the first TTBR publication. Failure cases stop before
allocation/publication and retain the observed diagnostic state.

The existing 229-case bus resource replay and 19-check native build pipeline
also pass with the updated core. Two independent ARM64 builds remain identical.
The real WDK ARM64 `READ_REGISTER_ULONG` used by `ReadCore` emits `dsb sy` before
the register load; its compiled object disassembly confirms the completion
ordering needed by the acknowledgement readback. The native artifacts remain
unsigned and have not been installed or executed on Windows.

This is narrower than Linux's complete controller reset. Aura's ownership path
must establish the independently verified reset contract for all other streams.
Windows does not adopt or clear a foreign stream, infer quiescence from BME alone,
acknowledge a block-wide fault of unknown ownership, or treat this startup cleanup
as runtime recovery. A new runtime DART fault still requires a separate retained
diagnostic/quarantine path and a fresh authorized hardware epoch.
