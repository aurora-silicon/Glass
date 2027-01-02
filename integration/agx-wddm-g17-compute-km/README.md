# J813 G17 compute wiring: offline E2E (driver 0.19.20.0)

`drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md` section N lists how the
kernel-mode wiring of compute can fail; this suite proves the rows it can
offline. The pieces under test are production C:

- `core/agxw_agx3_job.c`: `agxw_g17_job_check_compute`,
  `agxw_g17_job_submit_compute`, the compute phases of
  `agxw_g17_job_service`, `agxw_g17_job_compute_evidence`, over the compute
  port `core/agxw_agx3_compute.c`.
- `core/agxw_agx3_refusal.c` and the DDI journal ring (`agxw_agx3_boot.c`).

`km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)* cannot build on a host; its routing
(`AgxwG17RenderSubmitLocked` from the header on, `AgxwG17rPublish`, the pending
queue of `AgxwG17rServiceSlotLocked`, `AgxwG17rNoteEvidence`,
`AgxwG17rNoteComputeRefusal`, `AgxwG17rNoteTib`) is mirrored call for call by
`km_*` in `e2e.c`.

```sh
python3 integration/agx-wddm-g17-compute-km/run.py --output build/g17-compute-km-e2e
```

It prints `PASS` or `FAIL` and writes `result.json`. Options: `--synthetic`
ignores the private bundle and the Linux output, `--no-mutants` skips step 3.

## The firmware model

The job suite's model (`integration/agx-wddm-g17-job/replay.c`) now runs queue
12 as `m5/live_boot.rs` drives it:

- A doorbell whose newest outer record names queue 12 is a compute doorbell.
  The model requires every earlier record consumed, nothing else in flight,
  and the record bytes of `agxw_g17_compute_outer_record`.
- Install: the five objects, read through TTBAT[0], must equal zero objects
  plus the port's install encoding for owner {0x1000650000, context 5,
  JOB_HIGH + 0x1c000} and the stream the test named; every leaf and both
  aliases are checked. Completion writes counters [1, 1, 1], queue 12's
  registration and scheduler pointer, the control header and bitmap, and
  consumes the record.
- Dispatch g: the objects must equal what the model accepted last plus
  `prepare_next_dispatch(g)` (g >= 2) and `publish_dispatch(g)`. The model
  reads the CDM base register and terminator from the descriptor and the
  words through TTBAT[5]; only the two admitted shapes may arrive. The
  launch's program VA selects the dispatch's effect (a fill, or a copy of the
  render target into a present buffer). Completion writes the counters, the
  scheduler record, the stamp through the descriptor's own +0xf40/+0xf50,
  unlinks the list, consumes the record and reports bit 12.
- Render's ring arithmetic shifts by the compute records consumed, so a
  render after a compute is checked at its real ring position.

The E2E clock is the 24 MHz counter advanced by the miniport's 2 ms poll.

## Boots and cases

| Boot | Cases |
|---|---|
| a, render-compute | compute before any render (refused, named); render; the fill and the WSI-copy-like shapes; compute, render, compute in fence order; TIB lines; barriers 0 and NONE; the 8-byte flush shapes |
| b, refusals | 92-byte streams (also with a render in flight); a link word; an indirect launch hiding a link; block type 4; a barrier with Returns; no terminator; an indirect launch; a stream in the driver range; unreadable words; profile, prior and payload-tail refusals; barriers 1 and 0xfffe; framing size; type 2; then a compute that runs |
| c, gates | session gate before the first render retired; queue 12's registration taken; an allocation refused then retried; the retired-graphics gate; one generation in flight across both types |
| d-h, lost | dispatch timeout (10 s); install timeout (1 s); install timeout without a counter (1000 calls); a recovery report; a dispatch that completes without its report after bit 12 was set (must not retire) |
| i-k, TDR (0.19.21.0, section N6) | dxgkrnl's reset at TdrDelay (2 s) with a dispatch outstanding and a render and a compute queued behind it, then the firmware finishing the dispatch after the reset; the reset 500 ms into the queue-12 install; the dispatch finishing right after the reset with DestroyDevice's wait (`AgxwG17rWaitIdleLocked`) running before the next poll |

The receipt keeps, per boot, `journal.bin`, `registry.txt`, `record.bin`,
the decoder's `journal.json`/`journal.txt` and `expect.txt`, plus
`present.rgba` (equal to the rendered image; with the private bundle, the
Linux J813 triangle `ce4e527e...0a13`). Thirteen mutants of the job core's
wiring must each fail their case.

The TDR boots (section N6) mirror `AgxwG17RenderTimeout`, the TDR branch of
`AgxwG17rServiceLocked`, `AgxwG17rDropOutstanding` (dropped fences are popped
without a report), `AgxwG17rWaitIdleLocked` and the A9 stall probe
(`AgxwG17rSyncOutstanding`, `AgxwG17rStallLocked`, over the production
`agxw_g17_stall_*` and `agxw_g17_job_stall_progress`). The decoder must find
both STALL lines compute-shaped, RESET and RESTART naming three outstanding
fences, and nothing after them but LOST.

## Not proven here

Queue 12 on firmware 25G76 (the model is built from the Linux code, not a
capture), the timing budgets, the cached alias the miniport reads the stream
words through, and the miniport itself (mirrored, not built).
