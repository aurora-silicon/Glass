# G17 boot on a 1 GHz counter: failure list (before cases and code)

Written 2026-11-17 after boot 160. The armed start (0bba7fe, package 0.20.1.0)
was admitted, then the GPU boot stopped in its first stage: AgxwG17BootTrace
v3, stage 1 ADMIT, failed_stage 1, status -1, detail 0xC0F000003B9ACA00
(core/agxw_agx3_boot.c:699-701, counter_hz != 24 MHz). `km/AppleAgxWddmUnifiedGpu.c` *(formerly `km/AppleAgxWddmG17.c:1164`)*
read CNTFRQ_EL0 = 1,000,000,000.

The counter really runs at 1 GHz:
- The host's calibration (j813-windows-win05r1-host
  docs/windows-counter-timeouts.md) measured the architectural counter near
  1 GHz and the Apple alias near 24 MHz. The hypervisor reflects guest CNTPCT
  from the alias, scaled into CNTFRQ units.
- Boot 153's trace (the split driver reaching RUNNING) recorded the
  graph-build counter value 612,242,021,375: 612 s at 1 GHz, 7.1 h at 24 MHz.

## Failures

CR1. The admit refuses a real 1 GHz counter (boot 160). Required: accept a
     reported frequency that is a whole number of ticks per microsecond,
     1 to 1000 (1 MHz to 1 GHz, which covers 24 MHz and 1 GHz). Refuse
     anything else with the value in the detail, in the old detail form
     0xC0F0_0000_xxxx_xxxx.
CR2. Waits computed with 24 ticks/us on a 1 GHz counter: every boot wait
     would expire 41.7 times too early. Required: every deadline and every
     elapsed figure uses the admitted ticks per microsecond. Affected:
     core/agxw_agx3_boot.c:220 and :230; core/agxw_agx3_job.c:1547, :1557,
     :2347 and :2856.
CR3. Overflow in a deadline product. Deadlines are 32-bit microseconds (boot)
     and 32-bit milliseconds (compute). At 1000 ticks/us the largest products
     are below 2^42 and 2^52; the build asserts it.
CR4. CNTFRQ_EL0 disagrees with the counter the boot reads (ops.counter is
     CNTPCT, which the hypervisor reflects). Required: the KMD measures that
     counter against KeQueryPerformanceCounter over a 2 ms stall, before
     the boot. The admit refuses when the measured rate differs from the
     reported frequency by more than 5%, with both figures in the detail
     (0xC0F1, reported MHz, measured kHz).
     - Three attempts; the best is kept, so stolen time in one short window
       cannot refuse a good counter, while a real 41.7x mismatch fails all
       three.
     - Not measured (0) also refuses (0xC0F2).
     - Limit: QPC itself runs from CNTVCT and CNTFRQ, so the check proves
       that the counter the boot reads agrees with CNTFRQ. It cannot detect
       a CNTFRQ that lies about the whole machine; Windows' own timekeeping
       would show that.
CR5. The figures are lost after the start. Required: the reported frequency,
     the measured rate, ticks per microsecond and the check's code are
     recorded on every boot run as AgxwG17CounterCheck (REG_BINARY, driver key; not the older AgxwG17Clocks value,
     'G17K' v1, 40 bytes), beside AgxwG17BootTrace. The trace keeps its v3
     layout.
CR6. A firmware-facing time value changes. The only one is the graph
     build's boot_timestamp (core/agxw_agx3_graph.c:133-134): the raw ops.counter
     value, which was 1 GHz units on boot 153 when the firmware reached
     RUNNING. Required: unchanged. Check: the replay's messages to the
     firmware stay byte-identical to the pinned transcript at 24 MHz, and the
     same messages go out at 1 GHz.
CR7. A display wait reads the counter. It does not: J813sOps time is
     KeQueryInterruptTimePrecise/10 and the wall clock. The DCP's
     Config.clock_hz = 24,000,000 is the D408 reference-clock answer, a
     firmware-facing 24 MHz value that is unchanged.
CR8. The G14-only refusals (agxw_clock_calibrate_t6020, ESC GET_TIME) at
     1 GHz. They fail closed and are not on the no-producer path; unchanged.
CR9. A wait before the admit set the tick rate. None exists: the admit is
     the first stage. Required: with no admitted rate, a wait expires at
     once (fail closed) and elapsed reads 0; no division by zero.

## Diagnosability (driver reviewer)

DG1. A resource walk refusal says only "refused". Required: the walk reports
     its code and the raw figures (full lists, partial count, memory,
     private and other entries, the first offending index and type). The
     preflight writes them as AgxwJ813ResourceWalkV1 (REG_BINARY, 36 bytes)
     on every walk. V1 and V2 are unchanged: V2's no-arm image stays byte
     for byte.
DG2. A partial count without a cap. Required: the walk refuses a partial
     count above 64 (code 3) before reading descriptors.

## Cases (cases first)

agx-wddm-g17-boot (the actual boot core against the firmware model):
- the full happy path at 24 MHz (the pinned transcript) AND at 1 GHz,
  sending the same messages;
- boot 160's admit (counter_hz 1e9): it fails on 0bba7fe with detail
  0xC0F000003B9ACA00 and passes after;
- the wait expiries (an IOP that never answers) land at the same model
  wall time at 24 MHz and 1 GHz;
- measured 24 MHz against a reported 1 GHz: refused 0xC0F1;
- a frequency that is not a whole MHz: refused 0xC0F0.
mu-unified: AgxwJ813ResourceWalkV1 on the real and refused lists, and a list
of 65 entries refused at the cap.

Mutants: the old equality check (refuses 1 GHz); a deadline computed with the
24 MHz constant at 1 GHz.
