# A new driver package while Windows runs: failure modes

Written before the code (repo AGENTS.md).

## What happens today

`pnputil /add-driver AppleAgxWddm.inf /install` answers "installed", rc 0. In
truth Windows stops the running device and starts the new driver at once. The
GPU and display firmware can be started once per boot
(`AgxwClaimStartDeviceMarker`), so the new driver refuses with
`STATUS_PNP_REBOOT_REQUIRED`. The screen stays black until a restart. Two of
these installs also ended in bugcheck 0x7E, an access violation in a system
thread, 2 s and 20 s after the device was removed.

## Two changes

- **A. Keep running.** An adapter that has started answers no when the PnP
  manager asks to remove or stop it. Windows then leaves the running driver
  alone and reports that a restart is needed (rc 3010). The new driver starts
  at the next boot. Since the driver can hand its running firmware to the next
  one ([FAILURE-MODES-live-update.md](FAILURE-MODES-live-update.md)), it answers
  no only when that hand-over is not possible; A then holds as written here.
- **B. Closed boundary.** After `RemoveDevice` dxgkrnl's device handle is no
  longer valid, but a kept context lives on until the restart. Its last step is
  to close `AgxwSynchronizeDxgkInterrupt` and `DxgkCbQueueDpc` for good.

| # | What goes wrong | What prevents it | Proof |
|---|---|---|---|
| L1 | Restart, shutdown, sleep or hibernation is blocked by A | they send no query-remove or query-stop; every other request goes to dxgkrnl untouched | E2E: restart, deep sleep |
| L2 | The answer also hits the monitor, whose device object belongs to the same driver object | only the stack that stands on our own PDO is refused | E2E: the monitor device can be switched off and on |
| L3 | A device that failed to start can no longer be removed or repaired | refused only between a successful start and the stop | code |
| L4 | Windows removes the device without asking (surprise removal) | goes to dxgkrnl as before; B covers what is left | code |
| L5 | The request is completed twice or lost | refused: status set, completed once, same status returned; otherwise only dxgkrnl touches it | E2E: install twice in one boot |
| L6 | The replaced dispatch entry is overwritten or used too early | set after `DxgkInitialize` returned success; no device exists before that | E2E |
| L7 | New programs load the new Direct3D library while the old kernel driver runs | the private interface carries its version; the GPU check runs in a new process right after the install | E2E |
| L8 | A callback is inside dxgkrnl when B closes | B takes the mutex every such call holds | code |
| L9 | B closes while the stop still needs the callbacks | it is the last step of `RemoveDevice`, after the threads and timers have ended | code |
| L10 | A late caller spins because it retries a refused call | only `STATUS_DEVICE_BUSY` is retried; B answers `STATUS_DEVICE_REMOVED` | code |
| L11 | A second package is installed before the restart | same answer again, or a hand-over if that package allows one; the last one installed starts at the next boot | E2E |
| L12 | The new driver does not start at the next boot | the marker key is volatile; the service already points to the new file | E2E |
| L13 | After a removal without asking (L4), or a stop through `StopDeviceAndReleasePostDisplayOwnership`, the driver still counts the adapter as running and refuses for a device that is gone | every stop and remove path forgets this adapter's PDO, and only its own | code |
| L14 | A DPC passed the check just before B closed and is about to call dxgkrnl | B closes first, then waits until every running and queued DPC has ended; a later one finds it closed | code |
