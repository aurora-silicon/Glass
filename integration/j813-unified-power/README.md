# J813 unified owner: ending paths (M2, M1, M4)

Host workflow, offline. `run.py --out DIR` extracts the actual bodies listed
in its docstring from this tree, compiles them with `e2e.c` and the portable
cores (clang, ASan and UBSan, `APPLE_DISPLAY_DIRECT_SESSION=1`), and writes
`DIR/result.json`: the cases, the source checks that pin the mirrored preflight
lines and AGX3 boot dispatch, the mutants, the variants, and the sha256 of
every input. `--before-m1` records a tree before the M1 change (every case
outside M1 passes; the M1 cases' failures are listed).

Cases:

- `shutdown_d3_*` sends monitor D3 followed by adapter D3 through
  `AgxwSetPowerState`, `AgxwG17RenderSuspend` and `AgxwG17SessionSuspendLocked`.
  When boot observed a hardware-pinned GPX domain (`PMGR_GPX` ACTIVE while
  `PMGR_GFX` was PWRGATE, as on J813 and J704), a restart must confirm halt
  of both firmware CPUs and keep the mailbox powered with the interrupt
  handler in discard mode until platform reset. A final receive on a disarmed
  level interrupt can otherwise stall restart. When boot observed `PMGR_GPX`
  gated (the T6050 restart case), restart still requires a full power cut.
- The restart readback cases delay GFX1 beyond the first deadline, inject
  a prior fault that already issued STOP, and hold GFX1 running past both
  deadlines. They verify one STOP sequence per CPU, the bounded readback,
  synchronous reads only after confirmed halt, and final DMA quiescence.
  If halt remains unconfirmed or the render queue stays busy, a terminal
  restart on a retained-mailbox session still stops polling and keeps a live
  receiver in discard mode. It leaves power and firmware memory alone. A
  previously disarmed receiver on a lost GPU stays disarmed.
- The restart receive cases leave messages in both hardware FIFOs with no
  further interrupts. They run the driver's synchronized drain against
  modeled registers, including two busy responses and a closed callback
  boundary. A closed boundary must never lead to unsynchronized reads.
- Ordinary shutdown and Fast Startup must halt the ASCs, silence and drain
  both hardware FIFOs, disarm interrupts and then gate GFX. The workflow
  checks that a second power-off notification avoids mailbox MMIO and that
  only terminal shutdown poisons the queues.
- `sleep_d3_hibernate`, `warm_d3_none`, `shutdown_off_gpu_off_fails`: Hibernate
  powers GPU off without poisoning; warm runtime D3 (`PowerActionNone`)
  suspends render without halting ASC, disarming IRQs, or cutting `PMGR_GFX`;
  `ShutdownOff` GPU-off failure falls back cleanly to thermal stop + fail-stop
  poison without bugcheck or G14 touches.
- `shutdown_d3_owner_busy`, `shutdown_d3_render_busy`: busy 2 ms poll worker
  (deferred abandon) and stuck render work (2 s bounded drain timeout still
  stops thermal and completes fail-stop cleanly without cutting power mid-DMA).
- `monitor_off_on`, `monitor_off_on_control_no_external`: monitor D3 then D0
  routes through `asi_direct_external_panel_power` when external scanout is
  held and `asi_direct_owner_panel_power` otherwise, notifies G17 display-off,
  and promotes deferred presents per `AppleDisplayDirectOwnerPanelOn`.
- `boot157_unarmed_then_armed`, `boundary_armed_admission_refused`: armed-boot
  flow with real Remove and AddDevice.
- `same_context_restart_refused`: restart without Remove refused at preflight.
- `failed_start_remove_*`: arm consumed (SUCCESS or ARM_STUCK) and start failed
  at each later stage; Remove keeps the context, touches no hardware, pins once.
- `before_arm_remove_*`: StartMode FULL set but arm not consumed; Remove frees.
- `remove_after_success_unchanged`, `stop_stage1_busy_keeps_pin`, `a5_*`,
  `kept_*`: retained unified stop, A5 kept exits, post-remove dxgkrnl boundary,
  and `SetPowerState` on a kept context touching zero hardware.
- `handover_*`: a driver update without a restart
  (`drivers/AppleAgxWddm/FAILURE-MODES-live-update.md`). `handover_twice`: Stop
  and Remove leave the GPU firmware running with its interrupts, the next
  driver starts from the record, and the same again. `handover_worker_stuck`,
  `handover_hold_refused`, `handover_flip_busy`: no record, the firmware is
  stopped as without an update, and the next driver asks for a restart.
  `handover_report_*`: finished work that is not reported to Windows yet is
  waited for, 1 s at most, also after work that took long.
  `handover_start_refused` and `handover_*_fail(s)`: the next driver cannot
  start; it keeps what the interrupt routines still use. The record itself, the
  sessions and the job have their own tests in `common/display` and
  `drivers/AppleAgxWddm/tests`; here they are modelled.

Results are not kept in the tree; the receipt (`result.json` sha256) goes in
the note that cites the run.
