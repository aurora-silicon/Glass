# J813 G17 generation ring: offline E2E (driver 0.19.21.0)

`drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md` section O lists how the
generation ring can fail. Until 0.19.20.0 a job kept one record per render
generation in `generations[64]` and refused the 65th submit. Since one graph
exists per boot, every device and process of a boot shared those 64. Now
generation g's record is slot `(g - 1) % 64`, and generations run to
0xffffff as in Linux. This suite proves the rows that can be proven offline.

The pieces under test are production C:

- `core/agxw_agx3_job.c`: the ring itself (`begin_generation`, `inflight`,
  `agxw_g17_job_generation_record`), the submit and hand-off gates without
  the record cap, and the firmware-side rings it already ported from Linux
  (SKSM slot `g & 255`, pointer items modulo 0x500, the outer ring of 256);
- `core/agxw_agx3_compute.c`: queue 12's same rings;
- `core/agxw_agx3_sksm.c`: `agxw_g17_graphics_pointer_head`;
- `core/agxw_agx3_refusal.c` and the DDI journal.

The miniport (`km/AppleAgxWddmUnifiedRender.c`, formerly `km/AppleAgxWddmG17Render.c`) is mirrored by the compute-km
E2E's `km_*`. That file is included whole, so routing, refusal evidence, TIB
lines, the TDR path and the stall probe are the same code in both suites. The
firmware model is the job suite's. Its pointer heads now wrap at 0x500, the
ring length the KMD gives the firmware; before, the model could not see a
wrap.

```sh
python3 integration/agx-wddm-g17-ring/run.py --output build/g17-ring-e2e
```

It prints `PASS` or `FAIL`, the receipt path and the receipt's sha256.
`--synthetic` ignores the private bundle and the Linux output.
`--no-mutants` skips step 3.

## Boots and cases

| Boot | Case | What |
|---|---|---|
| a | `ring_long_mixed` | 700 render generations (tib 0 and 4 alternating every 50) and 467 computes (fill and WSI-copy shapes). The record ring wraps 10 times and the outer ring about 7. Render and queue 12 pass SKSM slot reuse (256) and the pointer-ring wrap (427). A tib-8 render refusal at 200 and a 92-byte compute refusal at 300 leave the ring byte-identical. Every record is checked when its generation retires, every compute leaves the render record before it untouched, and every TIB line names its generation and that record's tib. |
| b | `ring_fault_after_wrap` | A recovery report at render generation 131: slot 2 holds 131 with ERR_FIRMWARE, and the window is 68..131. |
| c | `ring_tdr_across_wrap` | Generation 129 (the second reuse of slot 0) hangs. The TDR comes at 2 s. Slot 0 holds 129 unfinished (no done counter) and nothing of 65. Nothing is reported or published after the reset. |
| d | `ring_handoff_after_wrap` | Device A draws 70 generations and is destroyed. The job is hand-off ready, scrubbed and rebound to device B, which continues the numbering and the slots to 140. |
| e | `ring_generation_cap` | A white-box fast-forward of the job and the model to retired generation 0xfffffc. Three generations run, the last with stamp 0xffffff00 in slot 62, and the next submit is refused cleanly (no doorbell, no record, no fault). |

Each boot keeps `journal.bin`, `registry.txt` (with `AgxwG17JobGenerations`
as `AgxwG17PersistJob` writes it: `generation_count` records from slot 0),
`record.bin`, `generations.bin`, the decoder's `journal.json`/`journal.txt`
and `expect.txt`. The decoder must find the window ordered by generation,
the slot rule `(g - 1) % 64` held by every record, the unfinished and failed
generations, and every TIB line in the window matching its record.

Ten mutants (the record cap kept in submit and in `handoff_ready`, the
in-flight slot taken from the count, a reused slot not cleared, the lookup
trusting the slot alone, the count not capped, the 24-bit limit removed, the
render and compute SKSM first-use checks applied past 256, the pointer head
not wrapped) must each fail their case. The 0.19.20.0 job core (865ba7d)
must fail the long case at generation 65.

## Not proven here

The firmware rings on hardware past generation 64 (no boot on either OS has
done it). Behaviour at the 24-bit limit beyond the clean refusal. The
miniport itself (it is mirrored, not built). The cap boot's fast-forward is
a model of 16 million generations, not a run of them.
