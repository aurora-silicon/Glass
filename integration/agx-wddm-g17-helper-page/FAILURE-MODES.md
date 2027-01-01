# Failure modes: a draw without the shader helper page

Every shader stage starts in the first page of the shader code window (`AGXW_42BIT_USC_EXEC_BASE`).
All devices of a process share that page, but only the device that bound it keeps it resident. When
Windows takes the process's memory away (sleep, a suspended program, memory pressure) and gives it
back, it waits for the memory of the device that draws, not for the memory of its sibling. A draw can
therefore reach the driver while the page is not mapped. The GPU halts on it for everybody.

The driver holds such a command at the head of the queue until the page is back, for a bounded time
(`AgxwG17HelperPageHoldMs`, default 100 ms of polling, 0 = off). Past the bound it refuses the
command and breaks only that program's device, with the containment that already exists.

## What can go wrong

- **H1. The command still runs.** Any path that publishes without asking: the direct publish at
  submit (GPU idle, or behind this program's own work), the refill behind work in flight, the drain.
- **H2. A program that never had the page is held.** A client that does not use the window must run
  as before. Only a process one of whose commands ran with the page mapped can be held.
- **H3. A second device of the same process is not recognised.** The device that lost the page may
  be a new one that never drew. The question is asked for the process, not for the device. Two devices
  without a process are not siblings.
- **H4. The page cannot come back because of the hold.** The page-table update that restores it
  waits for the process's queued work, which waits for the page. An update that takes no valid entry
  away must pass while the head is held and nothing of the process runs. One that takes an entry
  away keeps waiting. "Takes" is more than "writes an invalid entry": a valid entry that names
  another table, a valid entry the update will refuse and write invalid, and a new entry whose table
  is in use at another level (the update empties it there first) take something away too. The last
  one also holds for a table that is itself new.
- **H5. The hold never ends.** Nothing polls while no work is in flight (the watchdog is 250 ms), or
  the clock restarts on each look. The hold asks for the fast poll, and its clock is per command.
  The same stall without a hold: submit queues the command for the page, but the drain would not
  hold it (the failure could not be confined to one program), so nobody polls. Submit asks for the
  same condition as the hold.
- **H6. The hold ends at once after a sleep.** The time asleep is not time the page had to come back.
  One look adds at most 10 ms to the clock.
- **H7. The end of the hold takes the GPU off.** When part of a frame already ran, refusing the rest
  has to finish the pages the frame draws into, and a refusal that cannot do that loses the adapter.
  So the rest is refused only when it can: everything of the frame that ran has provably retired and
  its pages still check out. Then only that program's device breaks, as for any other command.
  Otherwise the rest runs without the page, as before the hold existed. It also runs on the chips
  whose drain drops a broken program's queue, because the frame's pages would be dropped with it.
- **H8. Order.** Fences are reported in order, so no later command passes a held one. Every other
  program waits with it, which is why the bound is short.
- **H9. A stale hold.** The queue is dropped (loss, recovery, a device going away) while its head is
  held: the next command must start with a fresh clock, and the fast poll must stop.
- **H10. Other commands of a refused program.** They sit behind the refused one in the queue and
  must be refused too, not published.
- **H11. An update under queued work.** With H4's exception a table change can now meet queued
  commands of its own process. Two places take "queued" for "the firmware may run it" and turn the
  GPU off: a table change that uncovers a hole in the driver's own mappings, and an update that had
  to be dropped. While the head is held nothing of the process is with the firmware, so the first
  leaves it to the check before the next publication and the second breaks that program's device.
- **H12. The first command after a cold restart runs without the page.** Hibernation is when the page
  is most likely to be missing, and the GPU session that comes back has no job yet. The submit would
  open one and run the command at once. Such a command is queued and held like any other, and the
  drain opens the job with it once the page is back. The job is not opened earlier: one whose first
  command never ran cannot go to another program, so a refusal would stop the GPU for everybody. For
  the same reason the drain first asks what could still refuse the command after the open: its device
  and the pages it draws into, which may have moved while it waited. If the page stays away, no job is
  opened and the next program's command opens its own. A refused open breaks only its program. An open
  that loses the GPU is counted once and its fence is reported as failed.
- **H13. A program ends while its first command is held.** The wait for its queued work gave up at
  once when there was no job, and a device that does not drain takes the GPU off. Queued work now
  counts, with or without a job.

## The check

`python3 run.py --out DIR` compiles the driver's own functions, copied unchanged, against a small
queue, page-table and clock model, and runs a case for each of H1 to H13. It then plants an error in
the driver's code for each mode (H8 shares H1's) and requires that mode's own case to catch it.

It proves the driver's decisions, not that the page comes back on real Windows. Of `SubmitCommand` it
compiles only the statement that decides to hold: that the direct publish and the open ask it first
(H1, H12) is by reading. The open itself is a stand-in that succeeds, refuses or loses the GPU. On a real machine the
driver key shows the rest: `AgxwG17HelperHolds` counts holds, `AgxwG17HelperHoldLongestMs` is the
longest, `AgxwG17HelperHoldExpired` counts those that ended without the page.
Holds, none expired and no new GPU recovery is the pass.
