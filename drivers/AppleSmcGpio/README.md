# Apple SMC GPIO and Production SMC Transport Driver

ARM64 GpioClx client miniport and shipping production SMC transport owner for
Apple Silicon M1–M6 (`AppleSmcGpio.sys`, `ACPI\NTAS0052`, `DriverVer
01/01/2027,0.7.17.1`). It owns the single SMC RTKit mailbox (`\_SB.SMCG`),
exposes allow-listed SMC GPIOs through GpioClx, runs the autonomous thermal/fan
watchdog, participates in Aura's SoC sleep gate, and serves the shared SMC
diagnostic and bounded control interface (`GUID_DEVINTERFACE_APPLE_SMC`)
consumed by all other drivers via
[`common/smc/AppleSmcClient.h`](../../common/smc/AppleSmcClient.h).

## Hardware and SoC Support

- **HWID:** `ACPI\NTAS0052` (`\_SB.SMCG`), mutually exclusive with the optional
  read-only diagnostic driver [`AppleSmc`](../AppleSmc/README.md)
  (`ACPI\NTAS0032`).
- **M1–M5 (ASCWrap v4, 2-window `_CRS`):** ASC block (mailbox at `+0x8000`)
  and SRAM window (`AppleSmcGpioHw.c`).
- **M6 / `T8152` (J804 / J873, ASCWrap v8, 3-window `_CRS`):** ASC block, SRAM
  window, and separate post-office mailbox page (`+0x80`), validated strictly in
  `AppleSmcGpioHw.c`; unrecognized 3-window layouts fail closed.
- **Board-specific key families & fan/reset variants:**
  - Supports `"gP%02x"` (`apple,smc-gpio`, default) and `"gp%02x"`
    (`apple,smc-low-gpio`, e.g. T603x J514s/J516c) from `_DSD` property
    `"ntasp,smc-gpio-key-format"`.
  - Supports live-ADT `pcIO` AFE/STM reset and `FVer=2` lowercase fan mode keys
    (`F<n>md`) on `T6050` (M5 Pro) alongside legacy `F<n>Md` and `Ftst`
    system-mode fan unlock/relock on M1–M4 / M3 Max.

## Safety and Pin Ownership

The SMC GPIO namespace includes unrelated power rails. Every requested pin must
be authorized before any write occurs:

- Default allow-list covers known reset pins (`25`/`26` on J414s, `28` on
  T8142, `8` on J613), and boards may supply their AFE reset pin via `_DSD`
  `"ntasp,smc-gpio-pin-afe-reset"` (or optional `Parameters\ReleaseResetPinsAtStart`).
  All other pins are rejected.
- The miniport is mailbox-backed, runs at `PASSIVE_LEVEL`, connects no
  interrupt, uses bounded polling, and never stops the system SMC itself (Aura
  manages SMC sleep/wake during SoC sleep). Controller start remains non-fatal
  when the SMC session is unavailable so a failed reset path does not take down
  unrelated devices.

## Thermal Watchdog, Fan Control, and Charge Limiting

- **Autonomous kernel thermal watchdog:** Reads live die/fabric temperature
  sensors (excluding boot-latched peak keys), applies asymmetric EMA filtering
  and per-fan RPM slew-rate limiting across a quiet piecewise curve (68–98 °C
  across the firmware's live `[F<n>Mn, F<n>Mx]` envelope, releasing back to
  autonomous control after 20 s at ≤ 62 °C), unlocks/relocks `Ftst` when
  required, and enforces 3-sample ≥ 110 °C overheat shutdown protection.
- **SMC cool-down log monitoring:** When the Mac gets too hot, the SMC asks the
  system to sleep via OSLog lines (`H1`–`H6` in
  `../AppleSmc/AppleSmcSessionCore.h`). A request holds for 30 s from the last
  line; `APPLE_SMCGPIO_DIAG_GET_COOLDOWN` reports remaining milliseconds and
  total count so `AppleCpuFreqPep` (cluster cap ≤ state 2) and `AppleAgxWddm`
  (critical 3 W cap) throttle promptly. `CooldownRequests` in the driver key
  tracks total requests since start.
- **Charge limiting (`SET_CHARGE_LIMIT`):** Supports both modern `CHWA` (1-byte
  flag, fixed 80% vs 100%) and legacy `CHLS` (2-byte u16, 10–99% without
  toggling forced discharge), width-checked live via `GET_KEY_INFO`. The last
  applied limit is stored in `Parameters\ChargeLimitPercent` and re-applied
  after restarts when the SMC resets its limit.

## SoC Sleep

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
processors idle is covered only by that bound. Anything else, or a timer that
cannot be allocated, keeps the 2 s cadence. The decision is
`ntasi_smc_thermal_cadence` (T1 to T8 in `AppleSmcGpioCore.h`), host-tested;
the timer wiring is not.

## Replacing the Driver While Windows Runs

The SMC says HELLO once. After that it answers a new driver's start-up message
with nothing, so a driver installed over a running one had no session until the
next restart. Now it goes on with the running SMC: when no HELLO comes and the
SMC's processor was running before, its endpoints and powers are up already, and
only `SMC_INITIALIZE` is sent, which gives a new shared-memory address. Messages
meant for the driver before are dropped until then. A normal start of the
machine still gets its HELLO and is unchanged. The failure modes (A1 to A11) are
in `../AppleSmc/AppleSmcSessionCore.h`, host-tested against a simulated SMC.
Telemetry flag `0x1000` says that a session was taken over.

Every driver that keeps a handle to this one has to let go of it, or Windows
refuses the replacement; [`common/smc/AppleSmcClient.h`](../../common/smc/AppleSmcClient.h)
does that via `AppleDeviceHandle.h` PnP target-device notifications. While the
driver is away, calls return `STATUS_DEVICE_NOT_READY`, and clients reopen on
their next poll.

## Interfaces and Control Surface

- **GpioClx output surface:** Serves `GpioIo` pin writes for allow-listed reset
  lines (such as MTP `afe-reset` / `stm-reset`).
- **Diagnostic & bounded control surface (`APPLE_SMC_DIAG_IOCTL = 0x00480008`):**
  Exposed on `GUID_DEVINTERFACE_APPLE_SMC` (canonical wire protocol v2/v3 in
  [`common/smc/AppleSmcDiagProtocol.h`](../../common/smc/AppleSmcDiagProtocol.h),
  re-exported by `AppleSmcGpioIoctl.h`). Served ahead of GpioClx by a WDM
  `IRP_MJ_DEVICE_CONTROL` preprocess on empty-filename device-interface handles
  (since `msgpioclx` routes `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` only for
  resource-hub connection handles); all connection handles and GpioClx IOCTLs
  pass down to GpioClx untouched. Telemetry records registration (flag `0x800`)
  and `diag_preprocess_served`.

  | Function ID | Constant | Direction / Policy |
  | --- | --- | --- |
  | `1` | `APPLE_SMCGPIO_DIAG_GET_STATUS` | Read session status, shmem address, notifications, connected pin mask |
  | `2` | `APPLE_SMCGPIO_DIAG_READ_KEY` | Read 1..32 bytes from an SMC key |
  | `3` | `APPLE_SMCGPIO_DIAG_GET_KEY_INFO` | Query firmware-declared key width, 4CC type, and flags |
  | `4` | `APPLE_SMCGPIO_DIAG_SET_FAN_TARGET` | Write fan target RPM (v3; clamped to live `[Mn, Mx]` of firmware-enumerated fan `< FNum`) |
  | `5` | `APPLE_SMCGPIO_DIAG_SET_FAN_AUTO` | Restore autonomous fan curve (v3) |
  | `6` | `APPLE_SMCGPIO_DIAG_GET_KEY_BY_INDEX` | Walk SMC key directory by index (v3) |
  | `7` | `APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT` | Set battery charge limit 0..100% via `CHWA`/`CHLS` and persist (v3) |
  | `8` | `APPLE_SMCGPIO_DIAG_SET_MTP_RESET` | Assert/release board `_DSD` MTP AFE reset pin (v3; caller cannot pick arbitrary pins) |
  | `9` | `APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER` | Enable/disable/query live-ADT `dp2hdmi-gpio0` PCON & HDMI +5 V rails (v3) |
  | `10` | `APPLE_SMCGPIO_DIAG_SET_POWER_MODE` | Send `zETM` automatic/low-power mode notice for `AppleCpuFreqPep` (v3) |
  | `11` | `APPLE_SMCGPIO_DIAG_GET_COOLDOWN` | Query remaining ms and count of SMC thermal cool-down requests (v3) |

- **Internal N1 wireless reset (`IOCTL_INTERNAL_APPLE_SMC_N1_RESET`, function
  `0x941`):** Kernel-mode-only `IRP_MJ_INTERNAL_DEVICE_CONTROL` preprocess
  (empty filename, zero-length buffers, `PASSIVE_LEVEL`), pulsing the board's
  N1 wireless reset key for `AppleCentauri*` without exposing raw key writes.

Versioned telemetry (`AppleSmcGpioTelemetry.h`) records session result,
shared-memory address, key-read counters, first successful key, and milestones.

## Layout

- `AppleSmcGpio.c`, `.h`, `.inx`: GpioClx/KMDF integration, WDM preprocesses,
  thermal watchdog, SoC sleep, and SMC diagnostic/control handlers.
- `AppleSmcGpioCore.c`, `.h`: portable pin policy, SMC key encoding, preprocess
  ownership, charge-limit planner, thermal cadence, and SoC sleep decisions.
- `AppleSmcGpioHw.c`, `.h`: 2-window (ASCWrap v4) and 3-window (T8152/M6
  ASCWrap v8) KMDF MMIO binding (uses `../AppleSmc/AppleSmcCore.c`,
  `../AppleSmc/AppleSmcSessionCore.c`, `../AppleRtkit/AppleAscCore.c`,
  `../AppleRtkit/AppleRtkitCore.c`, and `common/acpi/agx_dsd.c`).
- `AppleSmcGpioIoctl.h`: re-exports `common/smc/AppleSmcDiagProtocol.h` and
  defines `IOCTL_INTERNAL_APPLE_SMC_N1_RESET`.
- `AppleSmcGpioTelemetry.h`, `.layout.json`: persisted start/runtime evidence.
- `tools/charge-limit.c`: Win32 CLI utility to inspect/set battery charge limit.
- `tests/`: core, telemetry, and session host tests (`run-host-tests.sh`).

## Build and Test

```sh
sh drivers/AppleSmcGpio/tests/run-host-tests.sh
sh common/smc/tests/run-host-tests.sh
drivers/AppleSmcGpio/build-macos.sh
tools/driver package smc-gpio
tools/driver verify smc-gpio
```

Code is MIT; the pin protocol is reimplemented from Asahi's `gpio-macsmc`.
