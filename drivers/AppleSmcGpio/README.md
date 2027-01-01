# Apple SMC GPIO driver

ARM64 GpioClx client miniport for GPIOs exposed through the Apple SMC
(`ACPI\NTAS0052`). It also publishes the read-only Apple SMC interface consumed
by the battery driver.

## Status

- Portable pin/key mapping and allow-list policy are host-tested.
- The driver cross-builds, signs, packages, and verifies.
- The current J414s pin policy permits only the AFE and STM reset lines used by
  MTP. Hardware acceptance of this miniport remains pending.

## Safety and ownership

The SMC GPIO namespace includes unrelated power rails. A target-specific
allow-list must authorize every requested pin before any write occurs. Pins
25 and 26 map to `gP19` and `gP1a` (apple,smc-gpio); all other pins outside the
allow-list are rejected. A board whose resets sit on apple,smc-low-gpio says so
in the SMCG `_DSD` (`"ntasp,smc-gpio-key-format", "gp%02x"`, J514s), and the
driver then writes `gp19`/`gp1a`; without that property, or with any other
value, it keeps `gP`.

The miniport is mailbox-backed and operates at PASSIVE_LEVEL. It never stops
the system SMC itself (Aura does that for a SoC sleep, see below), connects no interrupt, and uses bounded polling. Controller
start remains non-fatal when the SMC session is unavailable so a failed reset
path disables only the affected MTP function rather than the keyboard.

## SoC sleep

The driver owns the `smc` role of the SoC sleep gate
(`include/AppleSocSleepGate.h`). Between two holds of its SMC lock no
command runs, so it votes the role down when a hold ends and takes the vote
back first thing in the next hold. It never votes when the session is
down, when a command's answer is still owed, or while something from the
last sleep is unfinished.

Aura's SoC sleep stops and wakes the SMC on this driver's session, so the
driver registers the session buffer with Aura (AURASTBY op 7, through the
PEP). The first hold after a sleep reads Aura's word again and does what it
owes, as Linux's resume does: it restarts the session if a command was
answered late, or else continues from Aura's message id, then writes
`MBSE = waka`, waits 15 ms and writes `pmVC = 0x100`. Each of these
notices is tried at most three times per sleep; after that the role never
votes again, and the SoC stays awake until the driver loads again.
Stopping the controller takes the buffer back (op 7 with 0). The decisions
are pure state in `AppleSmcGpioCore.c` (W1 to W16) and are host-tested; the
driver wiring (D1 to D8 in `AppleSmcGpio.c`) is not.

The driver key's `AppleSmcGpioWake*` DWORDs show the last op 7 word, the
op 7 and restart counts, and the wake state. They are rewritten when one of
them changes.

The thermal watchdog polls every 2 s (1 s when hot). Aura refuses a SoC
sleep while a timer is due in under 10 s, so in standby the poll's timer
is a no-wake one when everything is cool: the last read worked, nothing is
hot, the hotspot is under the fan's start line, no critical streak, the
driver moves no fan, a standby epoch is open and the SMC role can vote.
Windows documents the tolerance (28 s) as applying only while the
processor is in a low-power state, so an awake system should still poll
every 2 s; that is expected, not measured. A plain timeout at 31 s bounds
it either way, and heat from the GPU, display or charging while the
processors idle is covered only by that bound. Anything else, or a timer that cannot be allocated, keeps the 2 s
cadence. The decision is `ntasi_smc_thermal_cadence` (T1 to T8 in
`AppleSmcGpioCore.h`), host-tested; the timer wiring is not.

When the Mac gets too hot, the SMC asks the system to sleep, and its log is
the only place it says so. It asks again and then cuts the power. The session
core reads the log lines (H1 to H6 in `AppleSmcSessionCore.h`), and a request
holds for 30 s from the last line. `GET_COOLDOWN` says how long it still
holds: meanwhile AppleCpuFreqPep keeps every cluster at state 2 or below, and
AppleAgxWddm runs at its critical level with a 3 W limit. The driver key's
`CooldownRequests` counts the requests since the driver started.

## Replacing the driver while Windows runs

The SMC says HELLO once. After that it answers a new driver's start-up message
with nothing, so a driver installed over a running one had no session until the
next restart. Now it goes on with the running SMC: when no HELLO comes and the
SMC's processor was running before, its endpoints and powers are up already, and
only `SMC_INITIALIZE` is sent, which gives a new shared-memory address. Messages
meant for the driver before are dropped until then. A normal start of the
machine still gets its HELLO and is unchanged. The failure modes (A1 to A11) are
in `../AppleSmc/AppleSmcSessionCore.h`, host-tested against a simulated SMC.
Telemetry flag 0x1000 says that a session was taken over.

Every driver that keeps a handle to this one has to let go of it, or Windows
refuses the replacement; `common/smc/AppleSmcClient.h` does that. While the
driver is away nobody can reach the SMC. The clients try again on their next
poll.

## Interfaces and diagnostics

The GpioClx surface supports the output operations required by MTP. The
controller-specific diagnostic surface supports status and key reads only; it
contains no write verb. `GUID_DEVINTERFACE_APPLE_SMC` lets other devnodes read
keys without claiming the SMC resources a second time.

On interface handles the diagnostic surface is served by a WDM
`IRP_MJ_DEVICE_CONTROL` preprocess on the miniport's own FDO, not by
GpioClx: the class extension (measured, msgpioclx 26100 ARM64) routes the
diagnostic IOCTL to `CLIENT_ControllerSpecificFunction` only for
resource-hub connection handles and refuses it on device-interface handles
with `STATUS_INVALID_DEVICE_REQUEST` -- and a connection handle is exactly
what `BAT0` (empty `_CRS` by design) can never obtain. The preprocess owns
only that one refused shape of request; connection-handle dispatch and all
GPIO I/O pass down to GpioClx unchanged. Telemetry records both the
registration (flag 0x800) and every call served this way
(`diag_preprocess_served`).

Versioned telemetry records the actual session result, shared-memory address,
key-read counters, first successful key, and success marker. A started devnode
alone does not prove the SMC handshake succeeded.

## Layout

- `AppleSmcGpio.c`, `.h`, `.inx`: GpioClx/KMDF integration and SMC interface.
- `AppleSmcGpioCore.c`, `.h`: portable pin policy and SMC key encoding.
- `AppleSmcGpioIoctl.h`: read-only diagnostic contract.
- `AppleSmcGpioTelemetry.h`, `.layout.json`: persisted start evidence.
- `tests/`: policy, telemetry, and package contracts.

## Build and test

```sh
drivers/AppleSmcGpio/tests/run-host-tests.sh
drivers/AppleSmcGpio/build-macos.sh
tools/driver package smc-gpio
tools/driver verify smc-gpio
```

Code is MIT; the pin protocol is reimplemented from Asahi's `gpio-macsmc`.
