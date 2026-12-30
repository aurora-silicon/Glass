# J813 exact POST quiesce

Written before implementation after the pre-platform release freeze 9437bc8.
OwnerStop is not retirement. Generic legacy DCP quiesce cannot prove J813 D590.
An external lease may leave the DOD owner on back buffer1; the final replacement
must explicitly use its permanently mapped POST buffer0, not merely the current
surface copied at external acquisition.

Required sequence: close owner-side mutation admission; settle preceding DOD
work; retain the existing external callback/service owner; issue exactly one
NULL-handle restore with the owned POST target; require its exact increasing
swap ID and generation; drain the completion; let the GPU owner query retirement
and unmap each external token. BeginScanoutQuiesce reports the exact POST barrier
before token unmap, because the KMD only reaches its unmap loop after that
success. A separate final stop-ready check requires every token and external
hook gone before normal Stop closes the service thread. No timing or
VSync claim. The original retained Run/DART backing is not freed by this work.

Failures: pending prior present, delayed/wrong/missing D590, D593, A408 rejection
or uncertain transport, crashed/dirty/faulted session, nonzero outstanding token,
map/unmap invalidation failure, callback reentry, repeated stop, attempted new
map/present or DOD/power/brightness during closure, and a back-buffer-current
owner must never become false success or permit early backing release. Retain
the restore transaction across retries, never invent a new restore after an
uncertain first submission. A stopped owner without a prior quiesced proof is
not recoverable proof. New callback registration is refused after closure;
unregistration and existing callback delivery remain allowed.

The existing session/DART/A406/A408/D590 E2E supplies full-panel data and the
actual firmware protocol model. Add a narrow actual-source quiesce workflow to
that fixture before production code, and keep explicit modeled GPU lease/OS
boundaries. Preserve unknown/fault state artifacts. Native compile validates
the complete embedded KMD; no hardware or new broad test framework.

## Waiting for the restore

Written before the change. Windows asks for a stop once. The restore is a swap
like any other: its completion comes a frame or more after it was sent, and the
first live update on a J815 saw none after 44 ms. `AppleDisplayDirectOwnerQuiesce`
asked twice without a pause, said busy, and the stop had failed.

| # | Failure | Handling |
|---|---|---|
| Q1 | The completion is on its way when the stop asks. | One call waits for it: 1 ms steps, 1 s at most. |
| Q2 | A frame of the desktop is still on its way, so the restore cannot be sent yet. | The same call waits for that frame, sends the restore and waits for it. One restore, never a second. |
| Q3 | No completion ever comes. | Busy after the 1 s. Nothing is called restored, no frame may be unmapped, and a later call goes on with the same restore. |
| Q4 | Waiting cannot help: the restore was rejected, the path closed itself, the display crashed. | Refused at once, as before. |
| Q5 | The wait keeps the completion away. The service thread reads the display's messages; it needs the owner lock, and it writes a wanted record to the registry (177 ms measured) before it reads on. | The lock is free between two looks, and the record is wanted once, after the last look. |
| Q6 | Something new is shown during the wait. | Closed by the first look, as before. |
