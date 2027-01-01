# Automatic keyboard backlight on Windows: failure modes

Written before the code (repo AGENTS.md).

## Scope

User-mode automatic keyboard backlight controller for `AuroraControl` (matching
Linux `aurora-kbd-light` behaviour):
- Pure-C state machine (`KbdAutoLightCore.{c,h}`): ambient-light log-lux curve
  with hysteresis and smoothing, smooth fade, idle fade-off and instant wake,
  lid/display-off darkening, and manual override (F5/F6 or slider) with
  off-latch and 4x ambient-change release.
- Windows integration (`AuroraControl.c`): reads ambient lux via Windows Sensor
  API (`ISensorManager` / `SENSOR_TYPE_AMBIENT_LIGHT`) with short-lived
  `IOCTL_APPLE_AOP_SENSORS_GET_STATE` fallback, reads user idle time via
  `GetLastInputInfo()`, listens to `GUID_CONSOLE_DISPLAY_STATE` and
  `GUID_LIDSWITCH_STATE_CHANGE`, and drives `AppleKbdBacklight` via
  `IOCTL_APPLE_KBL_{GET,SET}_BRIGHTNESS` and `IOCTL_APPLE_KBL_ACTIVITY` without
  holding persistent device handles open.

The device's `MaxBrightness` comes from `IOCTL_APPLE_KBL_GET_BRIGHTNESS` (never
hardcoded in the core); ambient lux comes from the platform's ALS sensor.

## Failure modes

| # | What goes wrong | What prevents it | Proof |
|---|---|---|---|
| K1 | Invalid thresholds (`full_lux <= 0`, `full_lux >= on_lux`, `on_lux > off_lux`, `min_pct > max_pct`, `max_pct > 100`, `idle_pct > 100`, `max_brightness == 0`) cause `log10(<=0)`, divide-by-zero, or out-of-range PWM values | `kbd_auto_config_valid()` rejects invalid thresholds; `kbd_auto_init()` requires valid config and `max_brightness > 0`, and clamps every output to `[0, max_brightness]` | Host test: invalid configs rejected; `max_brightness` of 1, 16, 255, and 4095 all stay in bounds |
| K2 | Non-finite or negative lux (`NaN`, `+Inf`, `-Inf`, `< 0`) poisons the exponential moving average `log_lux` permanently | `kbd_auto_step()` ignores any sample with `!isfinite(lux) || lux < 0.0`, keeping the last valid `log_lux` (or waiting if none yet) | Host test: `NaN`, `-1.0`, `+Inf` before and after valid lux never corrupt `log_lux` or output |
| K3 | Negative tick delta (`dt < 0`), zero `dt`, or a large jump across sleep/hibernation distorts smoothing or dark/idle timers | Clamp `dt` to `[0.0, KBD_AUTO_MAX_DT_S]` for smoothing; treat explicit `resumed` or `dt > KBD_AUTO_RESUME_GAP_S` as user activity and reset `dark_elapsed_s` | Host test: negative `dt`, zero `dt`, and 3600 s sleep jump |
| K4 | Ambient light hovering near the on/off threshold strobes the keyboard backlight on and off | Asymmetric hysteresis (`on_lux = 60`, `off_lux = 120`), 2 s exponential smoothing in `log10(lux + 0.01)`, and proportional deadband (`3` on `max = 255`) for non-zero transitions | Host test: lux oscillating between 55 and 115 stays lit once on and stays off once off; small jitter emits zero writes |
| K5 | User presses F5/F6 or drags the AuroraControl slider and auto-light overwrites their choice on the next tick | External change (`cur != written`) or `kbd_auto_manual_set()` enters `HOLD` at the user's level until ambient light changes by `HOLD_RATIO` (4x lux), or `OFF_LATCH` if set to 0 | Host test: external F5/F6 up/down and slider changes hold across 2x lux change and release after >4x lux change |
| K6 | User turns backlight off manually (F5 to 0 or Off button), then room darkens, display wakes, or user types, and backlight turns back on | `off_latch` is never cleared by lux swings, idle wake, or display/lid wake; only cleared when user sets brightness > 0 (F6 or slider) or toggles auto mode | Host test: `off_latch` survives dark room, 10x lux swing, idle cycle, and display off/on |
| K7 | Fade snaps abruptly, overshoots, or gets stuck when the target changes mid-fade | Per-tick step `max(1, max_brightness * fade_tick_ms / fade_ms)` clamped to `target`; core sets `want_fast_tick = true` while fading and smoothly redirects if `target` changes mid-fade | Host test: full fade up/down step count, mid-fade target reversal, `max_brightness = 1` and `255` |
| K8 | Idle fade-off triggers while typing on an external USB/BT keyboard or fails to wake on the first key/touch | Uses system-wide `GetLastInputInfo()` idle duration; crossing `idle_s` fades smoothly to `idle_pct`; any drop in `idle_ms` wakes immediately | Host test: active input keeps light on; idle past `idle_s` fades to `idle_pct`; first input wakes back to auto/held level |
| K9 | Kernel `AppleKbdBacklight.sys` `IdleOffSeconds` (30 s) hard-snaps PWM to 0 before user-mode starts fading, causing a visible 0 -> N flash on the first fade step, or snaps off during external-keyboard typing | Core requests throttled `need_kernel_keepalive` (every 10 s) only while active, lit (`written > 0`), and `!dark && !dimmed`; stops immediately when `dimmed`, `dark`, or app exits so kernel's 30 s timer stays as a safety backstop | Host test: `need_kernel_keepalive` set only while active and lit, never while `dimmed`, `dark`, or off |
| K10 | Ambient lux fluctuates while idle-dimmed to 0 and sends `SET_BRIGHTNESS`, waking kernel `Idle` and flashing the keyboard back on | While `dimmed`, `target` is capped at `idle_level`; once `written == target`, `write_needed` and `need_kernel_keepalive` stay `false` regardless of lux swings | Host test: lux swinging 5 -> 20 -> 1 lx while dimmed emits zero writes and zero keepalives |
| K11 | Lid closes or display turns off and keyboard stays lit, or wake forgets the user's held level | `lid_closed` darkens immediately; `display_off` for `>= 1.0 s` darkens; `dark` overrides output to 0 without dropping `hold` or `off_latch`; leaving `dark` restores auto or held level and counts as activity | Host test: brief <1 s display blank ignored, >=1 s darkens, lid close darkens immediately, wake restores held level |
| K12 | Backlight IOCTL write fails transiently (e.g. during live driver update or power transition), desyncing `written` or spinning at 40 ms | Core only advances `written` on `kbd_auto_commit_write(true)`; `kbd_auto_commit_write(false)` leaves `written` unchanged and clears `want_fast_tick` so retries run at the normal 250 ms cadence | Host test: failed writes preserve `written`, clear `want_fast_tick`, and complete fade once writes recover |
| K13 | Startup before the first valid ALS reading turns off the driver's boot brightness | While `has_lux == false`, auto mode leaves `written = cur` untouched (no spurious write to 0), while still respecting `dark`, `off_latch`, and `idle` | Host test: startup with `has_lux = false` keeps boot brightness; first valid reading then fades smoothly |
| K14 | Background polling holds an open `HANDLE` to `AppleKbdBacklight` or `AppleAopSensors`, blocking `pnputil` live driver updates (rc 3010, Event 225) | Windows layer caches only the device interface path string and opens/IOCTLs/closes per call (zero persistent handles); `ISensorManager` reads ALS via `SensrSvc` without opening `AppleAopSensors`; cached path clears on error to rebind after restart | Code inspection + E2E live-update test (`pnputil` rc 0 with `AuroraControl` running) |
| K15 | User disables Auto mode in `AuroraControl`, yet auto-light keeps changing brightness | `kbd_auto_set_enabled(false)` stops all writes (`write_needed = false`, `want_fast_tick = false`, `need_kernel_keepalive = false`) while keeping `log_lux` fresh for UI display; re-enabling clears stale `off_latch`/`hold` | Host test: disable mid-fade halts writes immediately; re-enable resumes cleanly |
| K16 | `GetLastInputInfo()` 32-bit tick counter wraps around every 49.7 days (`UINT32_MAX` ms) | `kbd_auto_elapsed_ms_u32(now_ms, last_ms)` uses unsigned 32-bit modular subtraction `(uint32_t)(now_ms - last_ms)` | Host test: wrap across `0xFFFFFFFFu -> 0x00000000u` |
| K17 | The program keeps an idle Mac busy: at the idle level it asked the backlight driver ten times and the sensor four times a second | At rest at the idle level a tick only looks at `GetLastInputInfo()`; a full step runs once a second, and at once after input, a display or lid change, or a button. The room light is read once a second, and not at all with the display or lid off, or with automatic control off and the window hidden | Code inspection; CPU time of the process in the Windows run |
| K18 | The sensor is read less often than the controller steps, so each reading counts only for the last 40 ms step of a fade and the smoothing takes many times longer | The core adds up the time since the last valid reading and smooths with that, at most `KBD_AUTO_MAX_DT_S` | Host test: one reading after 25 steps of 40 ms gives the same as one step of 1 s; a bad reading takes no time away |
| K19 | The program is closed while the light is dimmed for idle or dark, and the keyboard stays dark afterwards | `kbd_auto_release_level()` names the level to put back; `WM_DESTROY` writes it. A light the user switched off stays off | Host test: idle, held level, switched off, disabled |
| K20 | A COM call lets a second timer message in while a step runs, so the state is stepped twice with one commit | `gKblInTick` refuses the inner step | Code inspection |
