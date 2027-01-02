# Refusal evidence for G17 render submits: failure modes

Written before the code (repo AGENTS.md). Driver 0.19.18.0. Scope: the J813
G17 render adapter's command check, `agxw_g17_job_submit` (item 75) and the
first command of `agxw_g17_job_open` (item 81), in `core/agxw_agx3_job.c`, and
their km wiring in `km/AppleAgxWddmUnifiedRender.c` *(formerly
`km/AppleAgxWddmG17Render.c`)*.

## Why

Boot 107 (J813, M5/G17): Honeykrisp's first render submit was refused with
`JOB_SUBMIT / JOB_SUBMIT_REFUSED / ERR_TRANSLATE`, and the reason was lost:

- `agxw_g17_job_submit` translates the M5 payload (`translate_to` →
  `agxw_g17_translate_render`), then compares width, height, layers,
  `utile_config` and `tib_blocks` with the retained job.
- It then restores `trace.failed_stage/status/detail` on purpose ("a refusal
  leaves no trace", item 75).
- The journal line carries only `generation << 32 | fence`.

This build adds evidence. It does not change what the translator or the job
accepts, and it leaves the trace's "no trace" behaviour as it is.

## What is added

1. **The check's evidence, a separate copy.** `struct agxw_g17_job_refusal`
   (`job->refusal`) holds:
   - the result;
   - the translator's status;
   - the translator's detail: the step that refused, the `covers()` calls it
     made, and the refused range;
   - the job's own USC check;
   - which of the five parameters mismatched, with all five retained and
     command values.

   Every submit clears it, and only a command check fills it. The trace is
   saved and restored exactly as before. Nothing in the job core reads
   `refusal`.
2. **The translator's detail out-parameter.** `agxw_g17_translate_render_detail`
   runs `agxw_g17_translate_render` unchanged, with `space->covers` wrapped
   to count calls and keep the refused query. It derives the step from the
   status, because each step's statuses are disjoint.
   - `core/agxw_agx3_translate.c` only gains lines: no existing line, check or
     order changes, and the translate suite's mutants still find their
     anchors.
   - With a NULL detail it is `agxw_g17_translate_render` itself.
   - "Which field" is named outside the translator, by
     `core/agxw_agx3_refusal.c`, from the status, the step, the refused range
     and the payload. The persisted bytes and the replay tool are the ground
     truth.
3. **A new journal reason, `REFUSAL` (41).** It follows the existing
   `JOB_SUBMIT_REFUSED` line, which is unchanged, or a
   `JOB_OPEN / JOB_OPEN_FAILED` line whose cause is the command check. Layout:

   - **status**: the translator's status (0 when it accepted).
   - **where**:

     | Bits | Field |
     |---|---|
     | [3:0] | step: 1 parse, 2 prior, 3 admit, 4 depth, 5 command, 6 accepted |
     | [6:4] | first mismatching parameter: 1 width, 2 height, 3 layers, 4 utile_config, 5 tib_blocks |
     | [11:7] | mismatch mask |
     | [12] | job USC check refused |
     | [13] | detail is the refused `covers()` range |
     | [14] | this refusal is the persisted record |
     | [15] | the record is truncated |
     | [27:16] | field: payload byte offset; 0xfff = none, offsets ≥ 0xffe saturate to 0xffe |
     | [31:28] | the boot's refusal count, saturating at 15 |

   - **detail**:
     - for a mismatch: retained value [31:0] | command value [63:32], each
       saturating at 32 bits;
     - for a range: address [47:0] | size [61:48] (saturating) | access [63:62];
     - otherwise: the field's value.
4. **The first refused command of the boot, persisted.** `AgxwG17RefusalRecord`
   is a REG_BINARY, `struct agxw_g17_refusal_record` (magic 'G17F', v2, 4368
   bytes). It holds:
   - only on opt-in, the raw command bytes the KMD received (8-byte
     `cmd_header` + payload), capped at 4096 (L2: the driver-key REG_DWORD
     `AgxwG17PersistRefusedPayload` nonzero; `flags` bit 1 says they are
     there);
   - always, their full length and the SHA-256 of all of them
     (`agxw_g17_sha256`, the in-kernel implementation the bundle check
     already uses);
   - the evidence above;
   - the job generation, fence, VM slot, TTBAT context, context id, the
     device's A12 ordinal and hand-off state, the process's per-boot ordinal
     (never its handle, K1), its owner PID, and the interrupt time (100 ns
     since boot).

   `AgxwG17RefusalCount` (REG_DWORD) counts every command-check refusal of
   the boot. It is written as 0 at G17 render start. The START journal
   line's detail bit 63 records whether the payload switch was on.
5. **Decoder.** `decode-ddi-journal.py` gains the line and, with
   `--registry`, the record.
6. **Replay tool.** `integration/agx-wddm-g17-refusal/replay-refusal.py` (C
   core in `replay-refusal.c`) takes the record as:
   - hex;
   - base64;
   - `reg query` output;
   - a `.reg` export;
   - the harness's `registry.txt`;
   - a raw file.

   It runs the production job check (`agxw_g17_job_check_command`: the same
   `translate_to` and five comparisons the submit runs) against the
   recorded retained parameters. It rebuilds the record with the production
   filler and compares byte for byte.
7. **Refused fence.** Not in 0.19.18.0 (section R).

## Failure modes

Each row gives what goes wrong, what prevents it, and the case that proves it.
Cases prefixed `e2e:` are in `integration/agx-wddm-g17-refusal`: the
production job core against the job suite's firmware model, plus the
production refusal core. Cases prefixed `paging:` are in
`integration/agx-wddm-g17-paging`, the production miniport under QEMU TCG (none in this build).

### C. Capture

| # | Failure | Prevention | Case |
|---|---|---|---|
| C1 | **Payload larger than the cap.** A command above 4096 bytes would overrun the record or the registry value. | The filler copies `min(bytes, 4096)`, sets `flags.truncated`, and keeps the full length and the SHA-256 of all bytes. The replay tool refuses to claim a reproduction of a truncated record and exits 3. In km the case cannot happen: `AgxwG17RenderSubmitLocked` refuses `header.size > AGXW_G17R_PAYLOAD_MAX` (1024) at `CMD_HEADER` before any job runs. A `_Static_assert(8 + AGXW_G17R_PAYLOAD_MAX <= AGXW_G17_REFUSAL_BYTES)` in `AppleAgxWddmUnifiedRender.c` *(formerly `AppleAgxWddmG17Render.c`)* makes raising the payload limit past the cap a build error. | `e2e: over_cap` (core), WDK build (assert) |
| C2 | **Refusal storm.** Every refusal rewrites the record, so the first cause is lost, or the journal ring fills with REFUSAL lines. | The ledger (`agxw_g17_refusal_account`, under DeviceLock) fills the record once per boot. Later refusals only count. The REFUSAL line is journaled for the first 8 refusals, then only at powers of two. The existing `JOB_SUBMIT_REFUSED` line is unchanged: one per refusal, urgent, as before 0.19.18.0. | `e2e: second_refusal`, `e2e: storm` |
| C3 | **Evidence from another submit.** A refusal for state (ERR_STATE, ERR_BUSY) would be reported with an older check's evidence. | `agxw_g17_job_submit` clears `refusal` on entry. Only the command check sets `refusal.status`, and km records evidence only when it is set. | `e2e: state_refusal_no_evidence` |
| C4 | **"No trace" changed.** The evidence path writes `trace.*` or job state. | The trace is saved and restored around the check exactly as before. `refusal` is a separate member that only the check writes. The cases compare the trace and every generation counter before and after. | `e2e: refused_translator`, `e2e: refused_mismatch` |
| C5 | **Acceptance changed.** The detail plumbing changes what the translator or the job accepts. | No check is edited: `agxw_agx3_translate.c` only gains lines, and `translate_covers` (which the VA suite extracts verbatim) is unchanged. The shim only forwards `covers()`. The replay's oracle is a job field that only `agxw_g17_job_check_command` sets, for its own call; production never sets it. The translate suite (equality with the Rust, mutants), the VA suite and the job suite with its mutants must still pass. | `translate`, `job` suites; `e2e: accepted` |
| C6 | **Header lost on the queued path.** Submits queued behind a running generation keep only the payload, so the record could not hold the bytes received. | `AGXW_G17R_PENDING_SUBMIT` keeps the 8-byte header and the context id. `AgxwG17rPublish` takes the header for both the direct and the queued path. | review; WDK build (not reachable offline, X2) |
| C7 | **Open-time refusal lost.** If the boot's first client is the one refused, its first command is translated at `agxw_g17_job_open`, so a JOB_SUBMIT-only record would miss it. | Open's translate fills `refusal` too. km records site 2 (JOB_OPEN) after a `JOB_OPEN_FAILED` whose job `refusal.status` is set. Replay of a site-2 record runs the check with no retained comparison, as open does. | `e2e: open_refused` |

### P. Persistence

| # | Failure | Prevention | Case |
|---|---|---|---|
| P1 | **Lock and IRQL.** The refusal runs under DeviceLock (a push lock inside a critical region, PASSIVE), and on the queued path inside the 2 ms service. A registry write there is illegal: no APCs, lock order. | Under DeviceLock km only fills the in-memory record (nonpaged, inside `AGXW_G17R_STATE`) and sets interlocked flags. `AgxwG17RenderFlushJournal` writes it. That function runs only at PASSIVE, single owner (`FlushOwner`), with no driver lock. It is called after DeviceLock is released at the end of SubmitCommandVirtual and of the service, and from the deferred work item when `AgxwG17rRecord` found APCs disabled. This is the 0.19.17.0 / job-persist pattern. | paging: `no registry write with DeviceLock held` (existing global check); review |
| P2 | **Torn record.** The writer reads the record while a later refusal changes it. | The record is written once, under DeviceLock, before `KeMemoryBarrier` and the interlocked `RefusalRecordPending`. It is never written again in that boot. The count is a separate interlocked value. | `e2e: second_refusal` (record bytes unchanged) |
| P3 | **Registry write fails.** Key open or `ZwSetValueKey` fails. | The record write's status is returned. On failure, `RefusalRecordPending` is re-armed for the next flush, up to 4 attempts. The attempt number is stored in the record (`persist_attempts`). Driver behaviour never depends on the write. The count is rewritten whenever it changed. | review; Probe.c returns the status (not injectable offline, X3) |
| P4 | **Bugcheck right after.** The refusal leads to a 0x119, and `ZwSetValueKey` alone stays in the lazy hive cache. | The record write is followed by `ZwFlushKey`. It runs before the journal block in the same `FlushJournal` pass, synchronously, before SubmitCommandVirtual returns to dxgkrnl. The count is written before the journal and covered by the journal's urgent flush, because REFUSAL and `JOB_SUBMIT_REFUSED` are non-OK reasons. This is the same discipline as the first-failure paging record. | review (X1) |
| P5 | **Stale record from an earlier boot.** Registry values outlive the boot. | `AgxwG17RefusalCount` is written as 0 by G17 render start's first flush. A record with count 0 is from an earlier boot, and the decoder says so. The record also carries its interrupt time (since boot). | `e2e: accepted` (fresh boot: count 0, no record); decoder `stale` flag |

### L. Leaks

| # | Failure | Prevention | Case |
|---|---|---|---|
| L1 | **Uninitialised kernel memory** in the record: padding, or the tail past the captured bytes. | The filler zeroes the whole record first. It copies exactly `command_bytes` (≤ cap) from the buffer the KMD validated: Cmdbuf with `8 + header.size == CmdbufSize`, or the pending slot's `Bytes`. Never the 64 KiB scratch or a slot's stale tail. Every struct field is explicitly sized, and `C_ASSERT`s fix the layout. | `e2e: over_cap`, `e2e: refused_mismatch` (tail bytes zero) |
| L2 | **Another process's data.** The driver key is readable by local users, so a persisted command would expose one process's render state and GPU VA layout. | The bytes are the submitting client's own drm_asahi render command (flags, GPU VAs, dimensions, clear values, program offsets); the KMD reads no client memory to build it. They are kept **only on opt-in**: the driver-key REG_DWORD `AgxwG17PersistRefusedPayload` nonzero, read at G17 render start, which bring-up arm scripts set. Without it the record holds the status, detail, mismatch, sizes and SHA-256, and no command bytes. The START journal line (detail bit 63) says which it was. The replay tool exits 4 on a record without bytes. | `e2e: payload_off`, the other `e2e` boots (on) |

### D. Decoder and replay

| # | Failure | Prevention | Case |
|---|---|---|---|
| D1 | **The decoder misreads** the line or the record. | The decoder checks magic, version and size, recomputes the SHA-256 over the captured bytes when not truncated, and names the field from a table of drm_asahi render offsets. The E2E compares its JSON with what the harness wrote. A corrupted record is reported unreadable and the journal still decodes. | `e2e: decoder` |
| D2 | **The replay disagrees with the hardware** because the VM's mappings are not in the record. | The translator's only non-payload input is `covers()`. The record keeps every query the check made (`covers_calls`) and the refused one. The replay's oracle answers 1 to every query except the recorded refused one, and the rebuilt record must match byte for byte, including the call count. DeviceLock keeps the VM fixed during one check, so the same query cannot have answered 1 earlier in it. | `e2e: refused_translator` (range refusal), `e2e: replay_tamper` |
| D3 | **A replay that cannot fail.** | A record with one payload byte flipped fails the SHA-256 (exit 2). A record with one evidence field changed fails the byte comparison (exit 1). | `e2e: replay_corrupt`, `e2e: replay_tamper` |

### R. Refused fence: removed from 0.19.18.0

Microsoft's DxgkDdiSubmitCommandVirtual page: on `STATUS_INVALID_PARAMETER`,
dxgkrnl treats SubmissionFenceId as completed after all earlier packets
finish, and the driver should advance its last-completed fence to it. The
KMD still never does: `LastCompletedFence` changes only at the terminal
report in `Completion.c`. A later DMA_PREEMPTED acknowledgement can
therefore report a value below a refused fence (inferred 0x119 risk).

A direct advance at the shared refusal return (commit 95d6f80) was reverted.
Its gate (no G17 fence outstanding, CPU-completed FIFO empty) was weaker
than `AgxwPreemptCanAcknowledge`'s quiescence:

- It did not cover accepted-but-unpublished submissions
  (`AcceptedSubmissionCount`, the fence-dependency pump that enqueues
  immediate fences later), `SubmissionPublicationInFlight`, or the
  preempt-admission references.
- It ran after DeviceLock was released, so the check and the
  compare-exchange were not atomic with any producer.

`LastCompletedFence` could then pass a fence still in flight. A preemption
acknowledgement would then retire it early, and dxgkrnl could free memory
the GPU still uses. Reporting N through DMA_COMPLETED instead is no fix:
dxgkrnl has already retired N, so that report is itself an invalid fence
(A8).

The design for the proper fix, a silent entry in the ordered CPU-completion
queue, is in the side note `j813-g17-refused-fence-completion-design.md`.

### K. Kernel pointers (security review, 0.19.18.0)

| # | Failure | Prevention | Case |
|---|---|---|---|
| K1 | **A kernel pointer persisted or journaled.** The driver key is readable beyond SYSTEM; a pointer or handle there leaks KASLR and pool layout. | The refusal record keeps the process's per-boot ordinal (`AgxwProcessOrdinalLocked`: its CreateProcess order) and its owner PID, never the handle. The same sweep covers every persisted and journaled value (the report lists each field changed or kept): the 0.19.17.0 shadow telemetry now keeps the allocation's CreateGeneration and the process ordinal, under new value names; the paging-diagnostics `AgxwVaLastDmaPtr`, `AgxwVaLastCompanionCtx` and `AgxwVaLastGlobalCtx` are no longer written; diagnostic fields that held a context, device, process or allocation pointer (`AgxwPagingDiagnostics`, which QueryAdapterInfo also returns to user mode, and `AgxwSetAddressTrace`) keep their layout and are written as 0 (`AGXW_DIAG_NO_POINTER`). GPU VAs, physical addresses and PFNs, sizes, offsets, statuses, fence ids, ids and PIDs stay. | `paging: no_kernel_pointer_persisted` scans every registry value and the journal the production miniport wrote for every process, device, context and allocation it handed out, the adapter and the paging DMA buffer (a 64-bit word at any aligned offset, a Low/High pair, a lone DWORD equal to a low word). Run against a mutant that restores the shadow process handle and the DMA pointer, it fails on both. `e2e: no_kernel_pointer` scans every record and journal of the six boots for the harness's pointers. |

## Not provable offline

- **X1.** That `ZwFlushKey` actually lands the hive before a real 0x119. This
  is the same assumption as the 0.19.17.0 paging record.
- **X2.** The km wiring itself: the journal line from `AgxwG17rPublish`, the
  queued path's header, and the Probe.c writer. No offline harness runs the
  km render glue with a live job. The paging harness's G17 session has no
  firmware, so its submits stop before a job opens. The ledger, the filler,
  the line encoding and the record are production core functions run by the
  E2E. km only calls them and moves flags. It is verified by the WDK builds
  (with and without the bring-up define) and by review.
- **X3.** Registry failure injection (P3). The paging harness's registry
  always succeeds.
