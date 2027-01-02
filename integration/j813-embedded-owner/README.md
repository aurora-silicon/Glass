# Reversible embedded resource ownership

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> Captures the intermediate embedded J813 display owner and quiesce milestone
> (pre-live-update handover). On `unified-windows` HEAD, `AppleAgxWddm.sys`
> (`0.1.999.0`) ships unified display+render across M1–M6 with `AgxwHandoverVersion=4`
> zero-reboot live driver updates (see
> [`drivers/AppleAgxWddm/FAILURE-MODES-live-update.md`](../../drivers/AppleAgxWddm/FAILURE-MODES-live-update.md))
> and `integration/j813-unified-power/` host E2E coverage.

The unified resource preflight can fail before entering the J813 platform.
Successful RemoveEmbedded now releases that inventory claim after ordinary
cleanup, allowing a distinct device to claim the same normalized resources.

Claim states are free, inventory, platform-entered and removing. Start marks
platform-entered before calling the existing probe/session dispatcher. Removal
closes inventory admission first; each cleanup failure retains both claim and
storage for a removal retry. Only completed cleanup clears the exact pointer and
ranges before publishing free and destroying caller storage.

Platform-entered is deliberately retained even if the probe returns failure or
the owner service later stops. Removal returns DEVICE_BUSY before owner stop or
storage destruction. This is an explicit post-start cleanup limitation, not a
firmware retirement implementation. AgxwRemoveDevice must continue to propagate
RemoveEmbedded failures before freeing its adapter (the existing caller does).
No extra public API or shared device-layout change is needed.

## Verification

Run with the existing pinned project Python:

```
/path/to/aurora-silicon/aura/.venv/bin/python3 integration/j813-embedded-owner/run.py --out build/embedded-owner/e2e-new
/path/to/aurora-silicon/aura/.venv/bin/python3 integration/j813-unified-display/build.py --out build/embedded-owner/native-new
```

The actual-source workflow compiles the real resource validator, setter,
remove body and state helpers under ASan/UBSan. Its 59 checks cover release and
reclaim, all six modeled cleanup failure boundaries and successful retries,
foreign removal, Start-versus-remove admission and permanent post-entry refusal.
The pre-change baseline compiles and fails the release/reclaim assertion.
Windows cleanup services are modeled; no firmware, GPU or Windows qualification
is inferred. Native build compiles and links the complete ARM64 KMD and binds
400 observed compiler/source/header/library inputs.

The existing broader unified test extracts only the setter; when integrating,
its extraction must also include the new claim enum constants. This separate
workflow does not edit or replace that owner's in-progress test.

## Start/stop integration evidence

Mu 8c088cff already publishes opt-in AURA8171 with nine GPU and seven DCP
ranges, validates the six ADT memory carveouts and suppresses both legacy nodes.
No additional Mu field is justified by this lifecycle change.

The embedded platform dispatcher is not permanently closed: a valid one-shot
G/H/I session arm and successful OwnerStart set Handled=false, allowing the
existing OwnerActive branch to bypass the legacy G14 preparation and acquire
POST. Probe-only/unarmed/error paths remain closed. Failed POST acquisition is
not proof that the earlier DCP adoption was undone.

J813 OwnerStop keeps Run/DART/pages until reboot and skips inherited flip
restoration when an external surface is active. Generic
EnsureRetirementBarrierLocked returns success when the legacy takeover flag is
false; it therefore cannot prove J813 external-surface retirement. A later
graceful stop must replace external scanout with owned inherited backing,
observe its exact D590 completion while the owner still runs, then retire and
release external leases. This patch grants no such proof and no VSync claim.

## Follow-up: exact POST barrier and final stop

The follow-up quiesce change implements two distinct facts. Existing
LibraryBeginScanoutQuiesce now routes J813 to OwnerQuiesce, which closes mutation
admission and succeeds after one exact POST buffer0 D590 plus event drain. This
lets AgxwQuiesceDisplayFlip reach its existing retired-token unmap loop. It does
not stop the owner thread or release any external handle on the caller's behalf.

OwnerTryStop separately requires every token unmapped and the external session
hooks detached before disabling the old DOD flip state and stopping service.
StopDevice and StopDeviceAndReleasePostDisplayOwnership propagate BUSY while
that condition is incomplete. Read-only retirement queries, token Unmap,
service, existing completion delivery and callback unregistration remain live.
New maps, external presents, callback registration, DOD draws, surface attach,
brightness, panel power and burst mutation are closed under the owner mutex.

The one restore ID and generation persist across retries. Wrong/missing D590,
D593, rejected or uncertain A408 and failed DART invalidation preserve state;
no timeout becomes retirement. The final target is the permanently mapped POST
buffer0 even if the settled DOD front was buffer1. No second best-effort legacy
flip_disable RPC is needed. Forced final unload retains the old close-only
behavior and is not advertised as graceful retirement. The embedded global
claim still remains permanently retained after platform entry; full firmware
de-adoption/storage removal remains outside this follow-up.

```
/path/to/aurora-silicon/aura/.venv/bin/python3 integration/j813-embedded-owner/quiesce-run.py build/embedded-owner/quiesce-new
```

This executes six full-panel scenarios through the actual session/DART/protocol
cores and actual platform Quiesce/TryStop/delivery bodies, followed by the
existing full session/backend replay. Kernel locks/thread-stop and the GPU
lease owner are explicitly modeled. The healthy workflow observes the POST
barrier while a token is still held, refuses final stop, unmaps it, then stops.
The empty pending prior-restore case verifies the external hook survives until
the new POST restore is issued. Existing callback-thread replay uses the same
production bodies with only its modeled Run layout extended for Quiescing.
