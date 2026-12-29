# J813 smoothness telemetry and guarded arm: failure model

Written before implementing AppleDisplay 0.8.6.0. This build measures dispatch
  and persistence latency; it does not alter the 40 ms deadline or service period.

The coordinator approved one scheduling fix after evidence review: successful
ordinary flips no longer request a registry write/flush on the next service
round. The existing 10-second periodic write remains. Failure modes of this
change: copy failure returns OK (so inspect Drawn as well as status); front-buffer
fallback/degraded operation must still request persistence; power, brightness,
crash and teardown persistence must remain intact. Passive registry reads may
lag by 10 seconds. The read-only COLLECT operation persists under the owner lock
and returns a sequence also stored in the owner record. The caller must compare
both to reject a stale service write that raced collection; it never treats a
failed collection as a fresh record. Collection does not wake or present.

- A total histogram may omit timeouts, overflow its last bucket, or double count
  a wait. Record every entered wait once in 1 ms buckets, with >=40 ms in bucket
  40, and retain the independent timeout counter. Histogram sum must equal waits.
- A frame completion ring may be flooded by brightness callbacks, order wrapped
  entries incorrectly, or imply firmware send time. Keep only successful D590
  callbacks, serialize oldest first, and label times as host dispatch times.
- Nested servicing may mislabel a dispatch. Save and restore dispatch origin.
- A nominal refresh threshold may be mistaken for the minimum panel rate. Label
  16667 us as nominal 60 Hz only; no minimum/idle refresh rate is established.
- Independent timing maxima may imply false correlation. At the largest service
  interval save that interval's prior processing and record-write durations,
  current scheduler lateness and current lock wait. Preserve timestamps and
  counters; do not infer hardware response latency from these measurements.
- Record extension may overwrite existing fields or break historic decoding.
  Bump the owner version and length; keep the entire v6 layout unchanged. Use
  its reserved 12 bytes per snapshot for sid16; old versions remain decodable.
- Extra register reads may fault or clear fault evidence. Use the already mapped
  display DART's PIODMA sid16 record and only read; retain existing all-or-error result.
- A live collect may reject a legitimate in-flight flip or pass a failed run.
  Require submitted-completed in {0,1}, equal in-flight, waits=completed,
  zero failures/timeouts/copy failures, and increasing completed against prior.
  Require exact equality only when the caller explicitly asks for settled state.
- Burst diagnostics may accidentally remain usable. Compile the escape out in
  this build; normal range-only invalidation behavior remains intact.
- A guard may arm a powered-off display or use stale caller-provided state. Read
  the console display state in the arm process immediately before the arm;
  permit only 1/on or 2/dimmed and fail closed on errors or 0/off. Never wake.
- A partial timeout change may be reported as success or lose restoration data.
  Read/save all four values and the active power scheme before writing, check
  every powercfg exit code and every readback, restore on arm failure, and keep
  the saved record until complete restoration is verified.
- A package may silently use an old decoder or arm script. Include hashes and
  versioned decoder/guard scripts in its manifest and preserve the old package.

Validation: existing host checks, compile with the pinned WDK, record decoding
of archived boot 113 collects and synthetic corrupt/live/settled records, then
hardware E2E collected by the coordinator. Host checks do not prove smoothness.
No existing unit test is removed: hardware E2E does not yet cover their distinct
failure injection paths, especially timeout, DART mapping and crash handling.
