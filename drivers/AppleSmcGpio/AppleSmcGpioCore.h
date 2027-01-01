/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_GPIO_CORE_H
#define NTASI_APPLE_SMC_GPIO_CORE_H

/*
 * SMC GPIO pin/key policy core, host-testable seam.
 *
 * Models exactly the write path of the Asahi Linux SMC GPIO driver,
 * drivers/gpio/gpio-macsmc.c at linux-asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd:
 *
 *  - the pin namespace is 64 entries (MAX_GPIO, gpio-macsmc.c:17;
 *    gc.ngpio = MAX_GPIO, :279);
 *  - SMC pin `n` maps to key base | ASCII-hex(n): macsmc_gpio_key()
 *    (:92-95) is `base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset)`
 *    with lowercase hex digits, and the base key for "apple,smc-gpio"
 *    (:296) is _SMC_KEY("gP\0\0") (:254, :287) -- so pin 25 = "gP19" and
 *    pin 26 = "gP1a".  The "apple,smc-low-gpio" variant (:291/:300) uses
 *    base "gp" instead; T603x boards (J514s, J516c) wire their MTP resets
 *    there.  The base is never guessed: it is the board's own SMCG _DSD
 *    "ntasp,smc-gpio-key-format" ("gP%02x" or "gp%02x"), "gP" when the
 *    property is absent, and any other text is refused;
 *  - an output write is smc_write_u32(key, CMD_OUTPUT | value) with
 *    CMD_OUTPUT = 1 << 24 and value 0/1 (macsmc_gpio_set, :187-198;
 *    CMD_OUTPUT, :30).
 *
 * Policy, deliberately stricter than the Linux chip driver:
 *
 *  - Only the two published reset pins are servable. J414s uses other SMC
 *    GPIOs for unrelated power rails -- pin 22 is a PCIe port pwren
 *    (t602x-j414-j416.dtsi:101) -- and driving one by accident would cut
 *    power to live hardware. The consumer contract only ever publishes
 *    GpioIo connections for pin 25 (afe-reset) and pin 26 (stm-reset)
 *    (t602x-j414-j416.dtsi:125-126), so everything else is refused.
 *  - The algorithmic map can be cross-checked against a live-ADT
 *    function-* property key; a disagreement refuses the pin rather than
 *    trusting either source (drivers/AppleSmcGpio/README.md).
 *
 * No MMIO/UEFI/WDK dependencies: the KMDF miniport supplies the SMC write
 * itself.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* gpio-macsmc.c:17 (MAX_GPIO), :279 (gc.ngpio = MAX_GPIO). */
#define NTASI_SMCGPIO_TOTAL_PINS 64u

/* gpio-macsmc.c:30. */
#define NTASI_SMCGPIO_CMD_OUTPUT (UINT32_C(1) << 24)

/* t602x-j414-j416.dtsi:125-126 (J414s) and t8142-j813-j815.dtsi:285
 * (T8142 afe-reset; T8142 has no published stm-reset consumer). */
#define NTASI_SMCGPIO_PIN_AFE_RESET 25u
#define NTASI_SMCGPIO_PIN_STM_RESET 26u
#define NTASI_SMCGPIO_PIN_T8142_AFE_RESET 28u
/* J613 ADT: function-afe-reset = pKW4('gP08', 0x10000).  Its stm-reset
 * (gP18) has no consumer and stays refused. */
#define NTASI_SMCGPIO_PIN_J613_AFE_RESET 8u

#define NTASI_SMCGPIO_ALLOWED_MASK \
    ((UINT64_C(1) << NTASI_SMCGPIO_PIN_AFE_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_STM_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_T8142_AFE_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_J613_AFE_RESET))

enum ntasi_smcgpio_result {
    NTASI_SMCGPIO_OK = 0,
    NTASI_SMCGPIO_ERR_ARGUMENT = -1,
    NTASI_SMCGPIO_ERR_REFUSED = -2,
};

/* pin < NTASI_SMCGPIO_TOTAL_PINS. */
bool ntasi_smcgpio_pin_valid(uint32_t pin);

/* pin is one of the published reset pins. */
bool ntasi_smcgpio_pin_allowed(uint32_t pin);

/* pin is permitted under an explicit board allow-list mask. */
bool ntasi_smcgpio_pin_allowed_in_mask(uint32_t pin, uint64_t allowed_mask);

/*
 * The algorithmic "gP%02x" key for `pin`, as the same big-endian u32
 * encoding AppleSmcCore's key codec uses. Fails (ERR_ARGUMENT) for pins
 * outside the 64-entry namespace.
 */
int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key);

/*
 * The multitouch reset mask for SET_MTP_RESET, from the board's own data:
 * the SMCG device's _DSD property "ntasp,smc-gpio-pin-afe-reset" (Mu
 * publishes it per board: 25 on J414s, 28 on J815, 8 on J613).  OK only for an
 * allow-listed pin in the 64-pin namespace; anything else is ERR_REFUSED and
 * leaves *mask 0, so a wrong or absent property never names a pin.
 */
int ntasi_smcgpio_mtp_reset_mask(uint32_t pin, uint64_t *mask);

/* Dynamic variant for boards whose ACPI _DSD "ntasp,smc-gpio-pin-afe-reset"
 * names any valid SMC GPIO pin (0..NTASI_SMCGPIO_TOTAL_PINS-1) outside the
 * static default mask. */
int ntasi_smcgpio_mtp_reset_mask_any(uint32_t pin, uint64_t *mask);

/*
 * The key family of a board's SMC GPIO pins: apple,smc-gpio ("gP%02x", the
 * default) or apple,smc-low-gpio ("gp%02x").
 */
enum ntasi_smcgpio_key_format {
    NTASI_SMCGPIO_KEY_FORMAT_GPIO = 0,
    NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO = 1,
};

/*
 * The SMCG _DSD "ntasp,smc-gpio-key-format" text to a key format: exactly
 * "gP%02x" or "gp%02x".  Anything else is ERR_REFUSED and leaves *format at
 * the default, so a garbled property never selects the other controller.
 */
int ntasi_smcgpio_key_format_parse(const char *text, uint32_t *format);

/* As ntasi_smcgpio_key_for_pin, in the given key format. */
int ntasi_smcgpio_key_for_pin_format(uint32_t pin, uint32_t format,
                                     uint32_t *key);

/* CMD_OUTPUT | value (macsmc_gpio_set, gpio-macsmc.c:187-198). */
uint32_t ntasi_smcgpio_output_command(bool level);

/*
 * Cross-check the algorithmic key against an independently sourced key
 * (the live ADT function-* property once hardware captures exist). True
 * only if both agree; any disagreement must refuse the pin.
 */
bool ntasi_smcgpio_key_crosscheck(uint32_t pin, uint32_t independent_key);

/* -- diagnostic-surface dispatch policy ----------------------------------- */

/*
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION, pinned numerically so this
 * decision is host-testable without the WDK.  AppleSmcGpio.c C_ASSERTs the
 * value against the real <gpio.h> macro, so the two cannot drift apart.
 */
#define NTASI_SMCGPIO_DIAG_IOCTL UINT32_C(0x480008)

/*
 * The diagnostic ABI exchange, byte for byte as AppleSmcBattery marshals
 * it (AppleSmcBatteryLink.c: ZwDeviceIoControlFile with sizeof each struct,
 * METHOD_BUFFERED).  AppleSmcGpio.c pins sizeof(APPLE_SMCGPIO_DIAG_IN/OUT)
 * to these, so a struct edit that changes the wire size breaks the build on
 * both sides of the seam.
 *
 * v3 (fan control) grew the input struct by the two fan fields; the v2
 * 16-byte input remains accepted for the v2 functions (the deployed battery
 * miniport sends it), which AppleSmcGpioDiagIo handles by zero-filling.
 * The output struct is unchanged.
 */
#define NTASI_SMCGPIO_DIAG_IN_SIZE 24u
#define NTASI_SMCGPIO_DIAG_OUT_SIZE 80u

/*
 * Whether the WDM DEVICE_CONTROL preprocess owns a request, or must pass it
 * down to GpioClx untouched.
 *
 * Measured on the live J414s (msgpioclx.sys 26100 ARM64): the class
 * extension routes NTASI_SMCGPIO_DIAG_IOCTL to
 * CLIENT_ControllerSpecificFunction only for resource-hub CONNECTION files
 * -- opens whose file name is the reshub L"%016I64x" connection id -- and
 * completes it with STATUS_INVALID_DEVICE_REQUEST on any other handle.  A
 * GUID_DEVINTERFACE_APPLE_SMC open resolves to the device object with an
 * EMPTY remaining file name, and that is the only handle AppleSmcBattery
 * can obtain (BAT0's _CRS is empty by design), so the preprocess owns
 * exactly: the diagnostic IOCTL, on a file, whose name is empty.
 * Everything else -- connection I/O, GpioClx's own IOCTLs, unknown codes,
 * file-less kernel IRPs -- belongs to GpioClx exactly as before.
 */
bool ntasi_smcgpio_diag_preprocess_owns(uint32_t ioctl_code,
                                        bool has_file_object,
                                        size_t file_name_bytes);

/* One planned SMC write. */
struct ntasi_smcgpio_op {
    uint8_t pin;
    bool level;
};

/*
 * Translate a GpioClx masked write (SetMask = drive high, ClearMask =
 * drive low) into an ordered list of per-pin SMC writes. Fails closed
 * (ERR_REFUSED) if the masks overlap, name a pin that is not currently
 * connected, or name a pin outside the allow-list; a refused plan emits
 * no operations at all. Ops are emitted in ascending pin order, and for a
 * given pin the level is unambiguous.
 */
int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
                                  struct ntasi_smcgpio_op *ops,
                                  size_t capacity,
                                  size_t *count);

int ntasi_smcgpio_plan_mask_write_allowed(uint64_t set_mask,
                                          uint64_t clear_mask,
                                          uint64_t connected_mask,
                                          uint64_t allowed_mask,
                                          struct ntasi_smcgpio_op *ops,
                                          size_t capacity,
                                          size_t *count);

/* -- battery charge-limit planning ---------------------------------------- *
 *
 * Provenance: Linux drivers/power/supply/macsmc-power.c (AsahiLinux/linux
 * `asahi` branch).  Two firmware mechanisms exist; macsmc-power.c detects them
 * by key presence and prefers CHWA over CHLS (macsmc-power.c:956-960):
 *
 *  - CHWA ("Optimised Battery Charging", modern firmware -- the expected
 *    mechanism on J414s / M2 Pro): a one-byte boolean flag.  Enabled (=1) caps
 *    charging at a FIXED ~80% end threshold; disabled (=0) charges to 100%.
 *    There is no settable percentage -- the only two effective end thresholds
 *    are 80 and 100.  macsmc-power.c writes it as
 *    apple_smc_write_flag(CHWA, end_threshold <= 95) (macsmc-power.c:626-627,
 *    CHWA_PROP_WRITE_THRESHOLD = 95) and reads it back as flag ? 80 : 100
 *    (macsmc-power.c:585).
 *
 *  - CHLS (older firmware): a two-byte u16 whose low byte is the end-threshold
 *    percent and whose 0x100 bit is CHLS_FORCE_DISCHARGE: drain the battery
 *    down to the limit even on the charger.  macsmc-power.c writes
 *    (current & 0x100) | clamp(percent, [10,99]) for a limit, or 0 for no
 *    limit, and reads back (vu16 & 0xff), treating < 10 or >= 100 as 100 /
 *    no-limit.  A limit alone only stops the charging.
 *
 * The app-facing contract is a single percent in [0,100] (0 or 100 == no
 * limit / charge to full).  This core maps that percent onto whichever
 * mechanism the firmware exposes and reports back the EFFECTIVE end threshold
 * the SMC will actually enforce (for CHWA that is 80 or 100, never the raw
 * request -- the firmware has no finer control).  The driver supplies each
 * key's firmware-declared width from a live GET_KEY_INFO probe; a present key
 * whose width is not the one its mechanism has always had is refused
 * (ERR_WIDTH), the same fail-closed doctrine the fan path states -- a key whose
 * size changed is a key whose meaning we no longer know.
 *
 * The SMC can lose the limit over a restart, so every system sets its
 * own again.  The driver keeps the last limit set through it in
 * Parameters\ChargeLimitPercent and puts it back once per session start.
 *
 * Ways this goes wrong:
 *   CL-1  a new limit switches the forced discharge on, and the battery is
 *         drained on the charger: the bit is only ever carried over, and
 *         "no limit" clears it;
 *   CL-2  the current CHLS value cannot be read: nothing is written, because
 *         the bit to carry over is unknown;
 *   CL-3  nobody ever set a limit in Windows, or the last choice was "no
 *         limit": a start must not write anything;
 *   CL-4  the firmware still has a limit at the start (set by another system,
 *         or kept over a warm restart): it stays as it is;
 *   CL-5  the stored value is damaged (0, above 99, below the minimum): it is
 *         ignored, never clamped into a limit nobody chose;
 *   CL-6  the SMC does not answer at the start: a few more tries with later
 *         calls, then none until the next start;
 *   CL-7  the user sets a limit before the old one is back: the new one wins;
 *   CL-8  the limit is in force but could not be stored: the call succeeds,
 *         and the status is left in the driver key.
 */

/* macsmc-power.c:60-64. */
#define NTASI_SMC_CHWA_FIXED_END_THRESHOLD 80u
#define NTASI_SMC_CHWA_PROP_WRITE_THRESHOLD 95u
#define NTASI_SMC_CHLS_MIN_END_THRESHOLD 10u
#define NTASI_SMC_CHLS_FORCE_DISCHARGE 0x100u
/* The effective end threshold that means "no limit / charge to full". */
#define NTASI_SMC_CHARGE_NO_LIMIT_PERCENT 100u
/* Firmware-declared widths each key must have: CHWA is a 1-byte flag, CHLS a
 * 2-byte u16 (macsmc.h apple_smc_read_flag -> read_u8; apple_smc_read_u16). */
#define NTASI_SMC_CHWA_KEY_SIZE 1u
#define NTASI_SMC_CHLS_KEY_SIZE 2u

enum ntasi_smc_charge_method {
    NTASI_SMC_CHARGE_METHOD_NONE = 0,
    NTASI_SMC_CHARGE_METHOD_CHWA = 1, /* modern one-byte flag */
    NTASI_SMC_CHARGE_METHOD_CHLS = 2, /* legacy two-byte u16 */
};

enum ntasi_smc_charge_result {
    NTASI_SMC_CHARGE_OK = 0,
    NTASI_SMC_CHARGE_ERR_ARGUMENT = -1,    /* out == NULL, or percent > 100 */
    NTASI_SMC_CHARGE_ERR_UNSUPPORTED = -2, /* neither CHWA nor CHLS present */
    NTASI_SMC_CHARGE_ERR_WIDTH = -3,       /* present key has a surprise width */
};

struct ntasi_smc_charge_plan {
    enum ntasi_smc_charge_method method;
    /*
     * Exactly one of chwa_value / chls_value is meaningful, per `method`.
     * Both are little-endian on the wire (macsmc.h's apple_smc_write_* pass
     * the value's raw native bytes and ARM64 is little-endian), which is the
     * same byte order AppleSmcHwWriteSmall serialises.
     */
    uint8_t chwa_value;  /* CHWA: 0 or 1 */
    uint16_t chls_value; /* CHLS: 0, or percent with the old 0x100 bit */
    uint8_t write_size;  /* 1 for CHWA, 2 for CHLS */
    /* The effective end threshold the SMC will enforce, echoed to the app. */
    uint32_t applied_percent;
};

/*
 * Map an app-requested charge-limit percent (0..100; 0 or 100 == no limit) to
 * the firmware's charge-limit key + value.  chwa_present/chls_present and their
 * sizes come from the driver's live GET_KEY_INFO probe.  Fails closed:
 * ERR_UNSUPPORTED if neither key exists, ERR_WIDTH if the present key's width
 * is not the one its mechanism requires, ERR_ARGUMENT for out == NULL or a
 * percent > 100.  chls_now is the value CHLS holds now (CL-1); it does not
 * matter for CHWA.
 */
int ntasi_smc_plan_charge_limit(uint32_t percent,
                                bool chwa_present, uint8_t chwa_size,
                                bool chls_present, uint8_t chls_size,
                                uint16_t chls_now,
                                struct ntasi_smc_charge_plan *out);

/* The end threshold a key's value stands for: 10..99, or 100 for no limit. */
uint32_t ntasi_smc_charge_limit_read(uint32_t method, uint16_t value);

/* CL-3..CL-5: whether a session start puts the stored limit back. */
bool ntasi_smc_charge_limit_owed(uint32_t stored, uint32_t in_force);

/* -- autonomous kernel thermal fan curve (pure integer, host-testable) ---- *
 *
 * Calibrated for active-cooled Apple Silicon MacBook Pros (especially dual-fan
 * M3 Max J516c where SMC firmware keeps fc0T at Mn=1350 RPM without macOS
 * thermalmonitord, and Tf*6 keys are boot-latched peak holds).
 *
 * Every temperature is in tenths of a degree Celsius (deci-C: 720 = 72.0 C)
 * and every fan command is normalized to permille [0..1000] of each fan's live
 * [F<n>Mn, F<n>Mx] envelope so single-fan (J804) and dual-fan (J414s, J516c)
 * boards scale identically with zero floating-point arithmetic in kernel mode.
 */
#define NTASI_SMC_FAN_START_DECIC           680
#define NTASI_SMC_FAN_RELEASE_DECIC         620
#define NTASI_SMC_FAN_EMERGENCY_DECIC       950
#define NTASI_SMC_FAN_FULL_DECIC            980
#define NTASI_SMC_FAN_OVERRIDE_DECIC        980
#define NTASI_SMC_FAN_OVERRIDE_SMOOTH_DECIC 960
#define NTASI_SMC_FAN_SHUTDOWN_DECIC       1100
#define NTASI_SMC_FAN_RELEASE_HOLD_MS    20000u
#define NTASI_SMC_FAN_SLEW_UP_RPM_PER_SEC       200u
#define NTASI_SMC_FAN_SLEW_UP_EMERG_RPM_PER_SEC 1000u
#define NTASI_SMC_FAN_SLEW_DOWN_RPM_PER_SEC     100u
#define NTASI_SMC_FAN_DEADBAND_RPM              75u

struct ntasi_smc_fan_curve_state {
    bool initialized;
    bool active;
    int32_t smoothed_decic;
    uint32_t cool_hold_ms;
};

struct ntasi_smc_fan_curve_output {
    bool active;
    bool emergency;
    bool override_user;
    int32_t smoothed_decic;
    uint32_t permille; /* 0..1000 of [Mn, Mx] when active; 0 when inactive */
};

/* Reject negative, +Inf, and NaN IEEE-754 binary32 bit patterns. */
bool ntasi_smc_fan_target_bits_valid(uint32_t bits);

/* Decode 4-byte SMC thermal pressure (mTPL): handles both big-endian and
 * little-endian si32 encodings (small 0..16 pressure levels), matching
 * AppleSmcSensors. Returns 0 for NULL input. */
uint32_t ntasi_smc_decode_thermal_pressure(const uint8_t bytes[4]);

/* Reset the fan curve filter and hysteresis state. */
void ntasi_smc_fan_curve_init(struct ntasi_smc_fan_curve_state *state);

/* Evaluate the piecewise temperature-to-permille curve (0..1000). */
uint32_t ntasi_smc_fan_curve_permille(int32_t temp_decic);

/* Advance the asymmetric EMA filter, hysteresis, and release-hold timer. */
void ntasi_smc_fan_curve_update(struct ntasi_smc_fan_curve_state *state,
                                int32_t raw_decic,
                                uint32_t dt_ms,
                                struct ntasi_smc_fan_curve_output *out);

/* Slew-rate limit a fan RPM transition within [min_rpm, max_rpm]. */
uint32_t ntasi_smc_fan_slew_rpm(uint32_t current_rpm,
                                uint32_t target_rpm,
                                uint32_t min_rpm,
                                uint32_t max_rpm,
                                uint32_t dt_ms,
                                bool emergency);

/*
 * The SoC's sleep and this driver's SMC session.
 *
 * During Modern Standby Aura may sleep the whole SoC (its winsleep=5).  The SMC is never stopped:
 * Aura sends the SMC's last stop and its wake half itself, on this driver's session (the buffer
 * the SMC gave it at SMC_INITIALIZE), as Linux's macsmc does for T8142: MBSE = slpw, pmVC = 0x101,
 * MBSE = slpa, then on the way back MBSE = waka, 15 ms, pmVC = 0x100.  Aura takes the buffer only
 * from this driver (AURASTBY op 7, through the PEP's gate: a driver makes no HVC of its own), and
 * its answer, the op 7 word, says what the last sleep left for the driver to finish.
 *
 * Failure modes, each answered below by the number:
 *
 *  W1. Aura sleeps the SoC while a command of this driver is under way: its answer would be taken
 *      by Aura, or Aura's by it.  The SMC role votes "down" only between commands: every hold of
 *      the driver's SMC lock starts by clearing the vote and ends by giving it again, and every
 *      command runs under the lock.  The session polls with a busy stall, so a command in flight
 *      keeps its vCPU running and no whole freeze can happen during it.
 *  W2. A command timed out and its answer is still owed: it may come during Aura's stop and be
 *      taken for one of Aura's.  No vote while the session owes an answer
 *      (ntasi_smc_session_answer_owed()); the late answer, when it comes, clears it, and so does
 *      a session boot.
 *  W3. Aura has no buffer, or one that is stale (the session booted again and the SMC gave a new
 *      one).  Every session boot registers its buffer again before the vote; an answer without
 *      ACCEPTED (an Aura without op 7 answers 0) means no vote at all.  The driver going away
 *      registers 0, so Aura refuses the sleep (its SMC_NO_BUFFER) rather than use a buffer nobody
 *      watches.
 *  W4. A sleep happened: the driver does not know of it until its next look.  Every lock hold
 *      starts with the gate's member check, which reads the SoC generation; a change means a
 *      sleep, and the driver reads the op 7 word again (registering the same buffer) before any
 *      command.  A cold look while the session is down is kept until a hold has one.
 *  W5. The word is latched, never acknowledged: read again it says the same thing.  The driver
 *      acts on it only when its sleep count (wakes) differs from the one it last handled, and
 *      keeps that count in a driver static, which a session restart does not clear.  Equality,
 *      not order: Aura's count starts again after a hibernation.  wakes = 0 means no sleep yet:
 *      nothing to do.
 *  W6. LATE: an answer Aura gave up on may still come and match one of this session's ids.  The
 *      driver boots its session again (a new SMC_INITIALIZE, a new buffer) and registers that.
 *      A registration that follows a session boot has satisfied LATE already, so it never
 *      restarts: one restart per sleep at most, whatever the restart's own registration reads.
 *      The restart is recorded before it is tried; a failed boot leaves the session down, and the
 *      next boot (ensure-session) registers as any other.
 *  W7. Not LATE: Aura's ids ran on from 0; this session's next id may then equal one of Aura's
 *      answers' still in the SMC.  The driver continues from the word's next id (0..15).  Not
 *      after a session boot, which starts its own count.
 *  W8. WARNED (slpw out, waka not) or PMVC (pmVC = 0x101 out, 0x100 not): every later SMC
 *      command may fail or the SMC may stay in its sleep state.  The driver sends MBSE = waka,
 *      waits 15 ms, then pmVC = 0x100, as Linux's resume does, on its own session, after the
 *      restart or the id (W6, W7).  A notice is recorded only once it succeeded.
 *  W9. A notice keeps failing.  At most NTASI_SMC_WAKE_TRIES failures per sleep; then the driver
 *      gives up on that sleep, is stuck, and never votes again until it loads again: the SoC then
 *      never sleeps (fail-closed).
 * W10. Anything owed (W6, W7, W8) and not yet done: no vote, so no second sleep starts before
 *      the first one's wake is finished.
 * W11. The driver loads again (update, crash) between a sleep and its handling: the static is
 *      gone, and the first word read is acted on.  The registration then follows a session boot
 *      (W6, W7 hold); only waka and pmVC = 0x100 may be sent a second time, both notices Linux
 *      sends on every resume.
 * W12. No gate (no PEP, an Aura without the SoC sleep) or a gate of another version: no HVC is
 *      made, nothing is registered, the driver runs as before.
 * W13. The gate binds after the session booted, or the session is down when the driver looks:
 *      the driver registers at the first hold that has both, and asks op 7 once per boot (an Aura
 *      without op 7 answers 0 every time; asking at every hold would be an HVC per command).
 * W14. The restart's boot fails: the session stays down, and the driver registers 0 so Aura holds
 *      no dead session's buffer; no vote.  The restart is not tried again for that sleep, nothing
 *      owed is sent without a session, and the next boot registers as fresh.
 * W15. The session boots again inside a hold, after that hold's sync (ensure-session after a
 *      crash): the registration describes the old buffer.  No vote while a registration is owed;
 *      the release registers first.
 * W16. The driver's release decides in one place, so every path that boots (start, ensure-session,
 *      the restart) ends the same way: register if owed, then vote only if may_vote says so.
 *
 * Pure state, no locking: the driver calls everything below under its SMC lock.
 */

/* AURASTBY op 7's answer, as Aura's hv_s2r_smc_word() packs it. */
#define NTASI_SMC_WAKE_WORD_WAKES 0xffffffffull
#define NTASI_SMC_WAKE_WORD_LATE (1ull << 32)
#define NTASI_SMC_WAKE_WORD_WARNED (1ull << 33)
#define NTASI_SMC_WAKE_WORD_PMVC (1ull << 34)
#define NTASI_SMC_WAKE_WORD_NEXT_ID_SHIFT 43u
#define NTASI_SMC_WAKE_WORD_ACCEPTED (1ull << 63)

/* W8: the keys and values of Linux's macsmc T8142 resume. */
#define NTASI_SMC_KEY_MBSE 0x4d425345u  /* "MBSE" */
#define NTASI_SMC_MBSE_WAKA 0x77616b61u /* "waka" */
#define NTASI_SMC_KEY_PMVC 0x706d5643u  /* "pmVC" */
#define NTASI_SMC_PMVC_WAKE 0x100u
#define NTASI_SMC_WAKE_PMVC_DELAY_MS 15u

#define NTASI_SMC_WAKE_TRIES 3u /* W9 */

enum ntasi_smc_wake_action {
    NTASI_SMC_WAKE_NONE = 0,
    NTASI_SMC_WAKE_RESTART, /* W6: boot the session again, then register */
    NTASI_SMC_WAKE_NEXT_ID, /* W7: set the session's next id to next_id */
    NTASI_SMC_WAKE_WAKA,    /* W8: write MBSE = waka */
    NTASI_SMC_WAKE_PMVC,    /* W8: wait 15 ms after a waka, write pmVC = 0x100 */
};

struct ntasi_smc_wake {
    uint32_t wakes;     /* W5: the sleep last handled (or being handled) */
    bool known;         /* W5, W11: some word was read since the driver loaded */
    bool registered;    /* W3: Aura accepted the buffer */
    bool restart;       /* W6, owed */
    bool next_id_owed;  /* W7, owed */
    uint8_t next_id;    /* W7 */
    bool waka;          /* W8, owed */
    bool pmvc;          /* W8, owed */
    uint32_t failures;  /* W9: for this sleep */
    bool stuck;         /* W9 */
    bool ask;           /* W13: register at the next hold */
    bool fresh;         /* W6, W7: the session booted since it last registered */
};

/* W12: a driver static starts zeroed; this is the same. */
void ntasi_smc_wake_init(struct ntasi_smc_wake *w);

/*
 * W3, W5, W6, W7, W11: the op 7 answer at a registration.  @fresh: the session booted since it
 * last registered.
 */
void ntasi_smc_wake_word(struct ntasi_smc_wake *w, uint64_t word, bool fresh);

/* W3: the driver registered 0 (it goes away or its session is down). */
void ntasi_smc_wake_unregistered(struct ntasi_smc_wake *w);

/* W6..W8: the next thing owed, in order; NONE when nothing is (or the driver is stuck). */
enum ntasi_smc_wake_action ntasi_smc_wake_next(const struct ntasi_smc_wake *w);

/* W6..W9: what came of the action ntasi_smc_wake_next() gave.  A restart is recorded whatever
 * @ok says (it is recorded before it is tried, W6). */
void ntasi_smc_wake_done(struct ntasi_smc_wake *w, enum ntasi_smc_wake_action action, bool ok);

/* W1, W2, W3, W9, W10, W15: may the SMC role say "down" now. */
bool ntasi_smc_wake_may_vote(const struct ntasi_smc_wake *w, bool session_up, bool answer_owed);

/* W3, W13: the driver booted its session (start, ensure-session): register it at the next hold. */
void ntasi_smc_wake_booted(struct ntasi_smc_wake *w);

/* W13: the gate was bound: register at the next hold. */
void ntasi_smc_wake_ask(struct ntasi_smc_wake *w);

/* What a lock hold needs of the driver; all called under its SMC lock. */
struct ntasi_smc_wake_ops {
    /* The gate's op 7: registers @pa (0: none), returns Aura's word. */
    uint64_t (*smc_buffer)(void *ctx, uint64_t pa);
    /* The session's buffer, 0 while it is down. */
    uint64_t (*shmem)(void *ctx);
    /* W6: stop the session and boot it again; true when it is up. */
    bool (*boot)(void *ctx);
    /* W7 */
    bool (*set_next_id)(void *ctx, uint8_t id);
    /* W8 */
    bool (*write_u32)(void *ctx, uint32_t key, uint32_t value);
    void (*delay_ms)(void *ctx, uint32_t ms);
};

/*
 * W4, W6..W9, W13, W14: first in every hold of the driver's SMC lock, after the gate's member check.
 * @cold: that check says the SoC slept since the vote.  Registers when it must, then does what is
 * owed, in order, until something fails (tried again at the next hold).
 */
void ntasi_smc_wake_sync(struct ntasi_smc_wake *w, const struct ntasi_smc_wake_ops *ops, void *ctx,
                         bool cold);

/*
 * W15, W16: last in every hold of the driver's SMC lock: registers if that is owed, then says
 * whether the role may vote "down".
 */
bool ntasi_smc_wake_release(struct ntasi_smc_wake *w, const struct ntasi_smc_wake_ops *ops, void *ctx,
                            bool session_up, bool answer_owed);

/*
 * The thermal watchdog's cadence.  It polls the SMC's sensors every 2 s (1 s when hot), and a
 * Windows timer 2 s away is a guest timer 2 s away: Aura sleeps the SoC only with the nearest one
 * at least 10 s out (its alarm minimum), so the watchdog alone would keep the SoC up for good.
 * While Windows stands by and nothing is warm, the wait's timer may instead be a no-wake one with
 * a tolerance of NTASI_SMC_THERMAL_NO_WAKE_MS.  Windows documents the tolerance as applying only
 * while the processor is in a low-power state (whether one idle core is enough is not known), so
 * an awake system is expected, not proven, to keep the 2 s cadence.  The safety rests on two
 * things only: the tolerance is given only when the last poll was cool, and no poll is more than
 * about 30 s after the one before.  The GPU, the display or charging can warm the machine while
 * the processors are idle; the bound covers that.  Ways this can go wrong:
 *
 * T1. Not provably cool: no curve sensor answered, the poll is hot, the hotspot is at the fan's
 *     start line or above, or a critical streak is counting.  Today's cadence, no tolerance.
 * T2. The driver moves a fan (its curve is active): the fan needs every poll.  No tolerance.
 * T3. No standby: no gate, no epoch, or the SMC role cannot vote (not registered with Aura, or
 *     stuck), so no SoC sleep can come of it.  Today's cadence exactly: a set without the PEP's
 *     gate, as deployed now, behaves as before.
 * T4. A poll comes later while the machine works.  The due time never moves: only the no-wake
 *     tolerance is added, and it is bounded (T5).
 * T5. The no-wake timer never fires (a Windows that defers it past its tolerance, or a failed
 *     set).  The driver's wait also ends on its own timeout at due + tolerance + 1 s.
 * T6. A long gap feeds the fan curve a long step: dt is clamped to 10 s already.
 * T7. The driver stops: the wait also ends on the stop event, and the timer is deleted, waiting
 *     for its callback, before the thread ends.
 * T8. The timer object cannot be allocated: no tolerance, today's cadence.
 */
#define NTASI_SMC_THERMAL_POLL_MS     2000u
#define NTASI_SMC_THERMAL_HOT_POLL_MS 1000u
#define NTASI_SMC_THERMAL_NO_WAKE_MS  28000u /* T5: at most 30 s between polls */

struct ntasi_smc_thermal_poll {
    bool read_ok;             /* T1: a curve sensor answered */
    bool hot;                 /* T1 */
    int32_t hotspot_decic;    /* T1 */
    uint32_t critical_streak; /* T1 */
    bool fan_manual;          /* T2 */
    bool epoch;               /* T3: the gate is bound and a standby epoch is on */
    bool role_up;             /* T3: registered with Aura and not stuck */
};

struct ntasi_smc_thermal_cadence {
    uint32_t due_ms;
    uint32_t no_wake_ms; /* 0: an ordinary wait */
};

/* T1..T4; NULL: today's cadence. */
struct ntasi_smc_thermal_cadence ntasi_smc_thermal_cadence(const struct ntasi_smc_thermal_poll *p);

/*
 * The SMC's request to cool down (AppleSmcSessionCore.h H1..H6) holds for 30 s, as in Linux, and
 * from the last one when it asks again.  The CPU and GPU drivers ask for what is left of it
 * (GET_COOLDOWN).  @now_ms: interrupt time, which goes on through a sleep.
 */
#define NTASI_SMC_COOLDOWN_HOLD_MS 30000u

struct ntasi_smc_cooldown {
    uint64_t until_ms; /* 0: no request yet */
    uint32_t requests;
};

/* True when no earlier request was still holding. */
bool ntasi_smc_cooldown_request(struct ntasi_smc_cooldown *c, uint64_t now_ms);
uint32_t ntasi_smc_cooldown_ms_left(const struct ntasi_smc_cooldown *c, uint64_t now_ms);

/* -- _CRS MMIO window classification (ASCWrap-v4 vs ASCWrap-v8) ----------- *
 *
 * Classifies translated ACPI memory descriptors by shape:
 *  - 2 valid pairwise-disjoint windows -> legacy ASCWrap-v4 (mailbox at
 *    window[0] + 0x8000), EXCEPT the known T8152 2-window tuple which fails
 *    closed so T8152 never touches +0x8000 without its separate mailbox page.
 *  - 3 valid pairwise-disjoint windows -> ASCWrap-v8 post-office (mailbox at
 *    window[2] + 0x80), for T8152 and any future ASCWrap-v8 SoC regardless of
 *    exact physical base addresses.
 */
#define NTASI_SMC_MAILBOX_OFFSET        0x8000u
#define NTASI_SMC_POSTOFFICE_OFFSET     0x80u
#define NTASI_SMC_ASC_WINDOW_MIN        (NTASI_SMC_MAILBOX_OFFSET + 0x4000u)
#define NTASI_SMC_SRAM_WINDOW_MIN       0x1000u
#define NTASI_SMC_POSTOFFICE_WINDOW_MIN 0x1000u

#define NTASI_SMC_T8152_ASC_BASE        UINT64_C(0x30C600000)
#define NTASI_SMC_T8152_ASC_LENGTH      0x74000u
#define NTASI_SMC_T8152_SRAM_BASE       UINT64_C(0x30DE00000)
#define NTASI_SMC_T8152_SRAM_LENGTH     0x120000u
#define NTASI_SMC_T8152_MBOX_BASE       UINT64_C(0x30C710000)
#define NTASI_SMC_T8152_MBOX_LENGTH     0x4000u

enum ntasi_smc_mmio_variant {
    NTASI_SMC_MMIO_VARIANT_ASCWRAP_V4 = 0,
    NTASI_SMC_MMIO_VARIANT_ASCWRAP_V8 = 1,
};

enum ntasi_smc_mmio_result {
    NTASI_SMC_MMIO_OK = 0,
    NTASI_SMC_MMIO_ERR_ARGUMENT = -1,
    NTASI_SMC_MMIO_ERR_COUNT = -2,
    NTASI_SMC_MMIO_ERR_BASE_ZERO = -3,
    NTASI_SMC_MMIO_ERR_SIZE = -4,
    NTASI_SMC_MMIO_ERR_OVERFLOW = -5,
    NTASI_SMC_MMIO_ERR_OVERLAP = -6,
    NTASI_SMC_MMIO_ERR_MISSING_POSTOFFICE = -7,
};

struct ntasi_smc_mmio_window {
    uint64_t base;
    uint64_t length;
};

struct ntasi_smc_mmio_layout {
    enum ntasi_smc_mmio_variant variant;
    bool postoffice;
    uint32_t mailbox_window_index;
    uint32_t mailbox_offset;
};

int ntasi_smc_classify_mmio_windows(
    const struct ntasi_smc_mmio_window *windows,
    size_t window_count,
    struct ntasi_smc_mmio_layout *out);

#endif
