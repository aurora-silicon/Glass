/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SPEAKER_SAFETY_CORE_H
#define NTASI_APPLE_SPEAKER_SAFETY_CORE_H

/*
 * Voice-coil thermal protection for the six TAS2764/SN012776 amplifiers in a
 * J414s, and the fail-closed supervisor that gates every audio output path in
 * this driver on it.
 *
 * ==========================================================================
 *                        WHY THIS FILE EXISTS
 * ==========================================================================
 * The amplifiers power on at MAXIMUM analog gain (CHNL_0 field 0x14 =
 * +21.0 dBV) with ZERO digital attenuation (DVC 0x00 = 0 dB).  The six 3.2 ohm
 * drivers are run close to their mechanical and thermal limits by design, and
 * the only hardware backstop is the amplifier's own Thermal Threshold 1, which
 * protects the *silicon*, not the voice coil.  Sustained output with no coil
 * thermal model can permanently destroy the speakers.
 *
 * Linux gets its protection from a userspace daemon, speakersafetyd, which
 * holds a lease the kernel makes it renew every 250 ms; if the daemon dies the
 * kernel re-clamps the digital volume to ALSA max 1 (register 0xc8, ~-100 dB).
 * Windows has no such daemon and no equivalent lease mechanism, so this file
 * moves the whole model *into the driver*.  That is strictly safer than the
 * Linux arrangement: there is no IPC, no user-mode scheduling dependency, and
 * no way for the protection to be "not installed".
 *
 * ==========================================================================
 *                            PROVENANCE
 * ==========================================================================
 * The thermal model, the hysteresis rule, the gain law and the J414s
 * coefficients are a clean reimplementation of AsahiLinux/speakersafetyd
 * (src/types.rs, src/main.rs and conf/apple/j314.conf; conf/apple/j414.conf is
 * a symlink whose entire content is the nine bytes "j314.conf", so J414 and
 * J314 share one configuration).  speakersafetyd is
 * "SPDX-License-Identifier: MIT, (C) 2022 The Asahi Linux Contributors", which
 * is compatible with this file; the reimplementation is in fixed point rather
 * than f32/f64 (see below) and replaces every `panic!()` with a latched trip.
 *
 * The J314/J414 coefficients themselves were reverse-engineered by the Asahi
 * project out of macOS's own CoreAudio DSP description for this chassis
 * (.../DSP/Strips/builtin_speaker_out_general.austrip, AU subtype 'spp3').
 * They are per-model, not per-unit.
 *
 * ==========================================================================
 *                       WHY FIXED POINT, NOT float
 * ==========================================================================
 * The model runs from a DPC at DISPATCH_LEVEL, where a Windows kernel driver
 * may not use the floating-point/NEON register file without bracketing every
 * use in KeSaveExtendedProcessorState().  Doing that around a safety loop that
 * must never fail is a worse trade than doing the arithmetic in integers.
 * Fixed point also makes the host tests bit-exact and reproducible.
 *
 * Everything is Q31.32 in an int64_t: value_fx = value * 2^32.  Products go
 * through a portable 64x64->128 multiply so a hot-speaker term such as
 * (50 W * 28.09 degC/W) cannot silently overflow.
 *
 * ==========================================================================
 *                     WHERE THE SENSE DATA COMES FROM
 * ==========================================================================
 * VERIFIED from the pinned live ADT capture of this machine
 * (sha256 93d96b4a...), node /arm-io/mca0/mca0a/audio-speaker:
 *
 *   compatible          = "audio-data,sn012776"
 *   reg[1]              = 6 channels                (the six amplifier inputs)
 *   reg[5] TX slot mask = 0x3f                      (slots 0..5, six amps)
 *   reg[6] RX slot mask = 0xfff                     (TWELVE sense channels)
 *   reg[7]              = 06 0c 18 10 -> 6 tx ch, 12 rx ch, 24 slots, 16-bit
 *   mca0a               carries `internal-bclk-loopback`
 *
 * Twelve sense channels return on MCA cluster 0 alone.  Six amplifiers each
 * report I and V; 6 * 2 == 12.  Combined with `internal-bclk-loopback` (the RX
 * side takes the TX bit clock, which is only meaningful when TX and RX are the
 * same physical bus) this is decisive: ALL SIX AMPLIFIERS ARE ON CLUSTER 0,
 * and cluster 1 is unrelated -- /arm-io/mca1/mca1a/audio-loopback is
 * "audio-data,audio-loopback", 2 channels, 48000 Hz, slot masks 0x3/0x3, no
 * bclk loopback.  See the note on ASSUMPTION_SENSE_LAYOUT below for what the
 * driver does about the residual risk anyway.
 *
 * Sample format is signed 16-bit, `channels` (12) interleaved per frame, which
 * is what speakersafetyd's `io_i16()` and is_scale/vs_scale imply.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ======================================================================== */
/*  Q31.32 fixed point                                                      */
/* ======================================================================== */

typedef int64_t ntasi_fx_t;

#define NTASI_FX_FRAC_BITS 32
#define NTASI_FX_ONE ((ntasi_fx_t)1 << NTASI_FX_FRAC_BITS)
#define NTASI_FX_MAX ((ntasi_fx_t)INT64_MAX)
#define NTASI_FX_MIN ((ntasi_fx_t)INT64_MIN)

/* Saturating (a * b) >> 32 via a portable 64x64->128 intermediate. */
ntasi_fx_t ntasi_fx_mul(ntasi_fx_t a, ntasi_fx_t b);

/* Saturating (a << 32) / b.  Returns 0 for b == 0 (callers reject that
 * earlier; returning 0 here keeps the arithmetic total). */
ntasi_fx_t ntasi_fx_div(ntasi_fx_t a, ntasi_fx_t b);

/* Exact conversions to and from thousandths.  These are how every constant in
 * this file is written, so the source stays readable and diffable. */
ntasi_fx_t ntasi_fx_from_milli(int64_t milli);
int64_t ntasi_fx_to_milli(ntasi_fx_t v);

ntasi_fx_t ntasi_fx_from_int(int64_t v);

/*
 * log10 for positive arguments, +-0.0005 or better over [1e-6, 1e6].
 * Returns 0 for v <= 0; callers must reject that case themselves.
 * Only the initialisation path needs it.
 */
ntasi_fx_t ntasi_fx_log10(ntasi_fx_t v);

/* ======================================================================== */
/*  Per-machine model constants                                             */
/* ======================================================================== */

/*
 * speakersafetyd [Globals] for apple/j314.conf, which is what J414s uses.
 * VERIFIED against conf/apple/j314.conf.
 */
struct ntasi_spksafe_globals {
    int32_t t_ambient_mdeg;    /* 50 000    -- 50.0 degC assumed ambient   */
    int32_t t_hysteresis_mdeg; /*  5 000    -- 5.0 degC                    */
    int32_t t_window_mdeg;     /* 20 000    -- 20.0 degC ramp-down window  */
    uint32_t channels;         /* 12        -- interleaved sense channels  */
    uint32_t period;           /* 4096      -- frames per model block      */
    uint32_t visense_pcm;      /* 2         -- Asahi's sense FE index      */
};

extern const struct ntasi_spksafe_globals ntasi_spksafe_j414s_globals;

enum ntasi_spksafe_speaker_index {
    NTASI_SPKSAFE_LEFT_WOOFER_1 = 0,
    NTASI_SPKSAFE_RIGHT_WOOFER_1 = 1,
    NTASI_SPKSAFE_LEFT_TWEETER = 2,
    NTASI_SPKSAFE_RIGHT_TWEETER = 3,
    NTASI_SPKSAFE_LEFT_WOOFER_2 = 4,
    NTASI_SPKSAFE_RIGHT_WOOFER_2 = 5,
};

#define NTASI_SPKSAFE_SPEAKER_COUNT 6u
#define NTASI_SPKSAFE_GROUP_COUNT 2u

/*
 * One [Speaker/...] section.  Every field is an integer in thousandths of the
 * unit named in the comment, so the constants below can be read straight off
 * conf/apple/j314.conf without a decimal-point transcription hazard.
 */
struct ntasi_spksafe_speaker_cfg {
    const char *name;
    uint32_t group;              /* 0 == tweeters, 1 == woofers            */
    int32_t tr_coil_mdeg_per_w;  /* thermal resistance, coil    [mdegC/W]  */
    int32_t tr_magnet_mdeg_per_w;/* thermal resistance, magnet  [mdegC/W]  */
    int32_t tau_coil_ms;         /* coil time constant          [ms]       */
    int32_t tau_magnet_ms;       /* magnet time constant        [ms]       */
    int32_t t_limit_mdeg;        /* 140 000 == 140.0 degC                  */
    int32_t t_headroom_mdeg;     /*  10 000 ==  10.0 degC                  */
    int32_t z_nominal_mohm;      /*   3 200 ==   3.2 ohm                   */
    int32_t is_scale_milli;      /*   3 750 -> full scale ==  3.75 A       */
    int32_t vs_scale_milli;      /*  14 000 -> full scale == 14.0 V        */
    uint8_t is_chan;             /* index into the interleaved frame       */
    uint8_t vs_chan;
};

extern const struct ntasi_spksafe_speaker_cfg
    ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_SPEAKER_COUNT];

/* The 16" MacBook Pro's speakers: same slots and scales, different drivers. */
extern const struct ntasi_spksafe_speaker_cfg
    ntasi_spksafe_j316_speakers[NTASI_SPKSAFE_SPEAKER_COUNT];

/*
 * The analog gain the amplifiers are pinned to.  This is macaudio_j314_cfg's
 * .amp_gain == 15, i.e. +18.5 dBV, and it is the ceiling
 * NTASI_TAS2764_AMP_GAIN_MAX already enforces in AppleTas2764Core.  The model
 * needs it in dBV to work out the peak electrical power a full-scale signal
 * can dissipate.
 */
#define NTASI_SPKSAFE_AMP_GAIN_MDBV 18500

/* ======================================================================== */
/*  Per-speaker model state                                                 */
/* ======================================================================== */

struct ntasi_spksafe_speaker_state {
    ntasi_fx_t t_coil;        /* degC */
    ntasi_fx_t t_magnet;      /* degC */
    ntasi_fx_t t_coil_hyst;   /* degC, one-sided decay-limited peak hold */
    ntasi_fx_t t_magnet_hyst;
    ntasi_fx_t min_gain_db;   /* <= 0; the reduction at full limit       */
    ntasi_fx_t gain_db;       /* <= 0; the reduction this block asks for */
    ntasi_fx_t last_power_w;  /* mean electrical power over the block    */
    ntasi_fx_t last_abs_i_a;  /* mean |current| over the block           */
    ntasi_fx_t last_abs_v_v;  /* mean |voltage| over the block           */
    uint32_t   quiet_blocks;  /* consecutive DRIVEN blocks with no current */
    uint64_t   blocks;        /* blocks modelled since init              */
    /*
     * Set the first time this speaker's current sense reported real current.
     * This is the difference between "the sense TRANSPORT works" (blocks are
     * arriving, which is all arming proves) and "the sense SENSORS work"
     * (a current was actually measured).  Nothing may read an armed supervisor
     * as evidence of the latter: with the amplifiers in SHUTDOWN and I/V sense
     * powered down, a perfectly healthy system delivers nothing but zeros.
     */
    bool       sense_ever_live;
    bool       initialised;
};

enum ntasi_spksafe_status {
    NTASI_SPKSAFE_OK = 0,
    NTASI_SPKSAFE_ERR_ARGUMENT = -1,
    /* Modelled coil or magnet temperature exceeded t_limit + t_headroom.
     * speakersafetyd panics here and lets the kernel re-clamp; we trip. */
    NTASI_SPKSAFE_ERR_OVER_LIMIT = -2,
    /* Mean electrical power came out meaningfully negative, which cannot
     * happen with correctly wired I/V sense.  Treated as "the sense stream is
     * lying to us", which is indistinguishable from having no protection. */
    NTASI_SPKSAFE_ERR_BAD_SENSE = -3,
};

/*
 * Initialise one speaker's model state.
 *
 * `assume_hot` selects the starting temperature.  speakersafetyd uses a
 * /run flag file to tell a cold boot (start at t_limit - t_window - 1, i.e.
 * cool) from a daemon restart (start at t_limit, i.e. worst case).  Windows
 * cannot prove a cold boot -- a Windows session can follow a macOS session
 * that was playing loudly seconds earlier, and there is no persistent,
 * trustworthy record of it -- so the driver always passes true and pays a few
 * minutes of extra attenuation after load.  The cool start exists only so the
 * host tests can exercise the ramp.
 */
enum ntasi_spksafe_status
ntasi_spksafe_speaker_init(struct ntasi_spksafe_speaker_state *state,
                           const struct ntasi_spksafe_speaker_cfg *cfg,
                           const struct ntasi_spksafe_globals *g,
                           int32_t amp_gain_mdbv, bool assume_hot);

/*
 * Run the model over one block of interleaved sense frames and produce this
 * speaker's requested gain reduction in dB (<= 0).
 *
 * `frames` holds `frame_count * g->channels` int16 samples.  Per sample:
 *
 *   v = frames[f*ch + vs_chan] / 32768 * vs_scale        [volts]
 *   i = frames[f*ch + is_chan] / 32768 * is_scale        [amps]
 *   p = v * i                                            [watts]
 *
 *   t_coil   <- t_coil   + a_coil   * ((t_magnet + p*tr_coil)   - t_coil)
 *   t_magnet <- t_magnet + a_magnet * ((t_ambient + p*tr_magnet) - t_magnet)
 *
 * with a = step / (tau + step) and step = 1 / sample_rate.  Then a one-sided
 * hysteresis hold, and
 *
 *   temp      = max(t_coil_hyst, t_magnet_hyst)
 *   reduction = max(0, (temp - (t_limit - t_window)) / t_window)
 *   gain      = min_gain * reduction        (0 when reduction is 0)
 *
 * On NTASI_SPKSAFE_ERR_* the caller MUST trip the supervisor; `*out_gain_db`
 * is set to min_gain_db on error so a caller that ignores the return value
 * still gets the most conservative answer rather than silence-as-nominal.
 */
enum ntasi_spksafe_status
ntasi_spksafe_run_block(struct ntasi_spksafe_speaker_state *state,
                        const struct ntasi_spksafe_speaker_cfg *cfg,
                        const struct ntasi_spksafe_globals *g,
                        const int16_t *frames, size_t frame_count,
                        uint32_t sample_rate, ntasi_fx_t *out_gain_db);

/*
 * Advance the model over a gap with no audio.
 *
 * speakersafetyd solves the two-pole system analytically here.  We instead run
 * the same one-pole recurrence with p == 0 and a single large step.  For a
 * one-pole that is provably conservative: the exact decay factor is
 * 1 - exp(-dt/tau) and ours is dt/(dt+tau), which is smaller for every
 * dt > 0, so the model always believes the speaker is HOTTER than it is.
 * Erring hot costs volume; erring cool costs speakers.
 */
void ntasi_spksafe_idle(struct ntasi_spksafe_speaker_state *state,
                        const struct ntasi_spksafe_speaker_cfg *cfg,
                        const struct ntasi_spksafe_globals *g,
                        uint64_t elapsed_us);

/*
 * Convert a gain reduction in dB into a TAS2764 DVC register value, starting
 * from `base_dvc` (the resting attenuation the driver would otherwise use).
 * DVC counts 0.5 dB of attenuation per step, so a -3 dB reduction adds 6.
 *
 * The result is passed through ntasi_tas2764_clamp_dvc()'s bounds by the
 * caller; this function never returns something quieter than the chip maximum
 * or louder than `base_dvc`.
 */
uint8_t ntasi_spksafe_gain_to_dvc(ntasi_fx_t gain_db, uint8_t base_dvc);

/* ======================================================================== */
/*  The fail-closed supervisor                                              */
/* ======================================================================== */

/*
 * Everything above is arithmetic.  This is the part that decides whether a
 * single sample is allowed to leave the SoC.
 *
 * The supervisor is a latch.  It starts closed, it can only be opened by
 * evidence, and any of a long list of conditions closes it again permanently
 * until the driver tears the whole amplifier chain down and rebuilds it.
 */

/* Trip reasons.  A bitmask so a report can carry every reason that fired. */
#define NTASI_SPKSAFE_TRIP_NOT_ARMED        0x00000001u
#define NTASI_SPKSAFE_TRIP_LEASE_EXPIRED    0x00000002u /* no sense block in time */
#define NTASI_SPKSAFE_TRIP_OVER_LIMIT       0x00000004u /* modelled coil/magnet   */
#define NTASI_SPKSAFE_TRIP_BAD_SENSE        0x00000008u /* negative mean power    */
#define NTASI_SPKSAFE_TRIP_SENSE_DEAD       0x00000010u /* driven but no current  */
#define NTASI_SPKSAFE_TRIP_AMP_FAULT        0x00000020u /* INT_LTCH0 fault bit    */
#define NTASI_SPKSAFE_TRIP_DIE_TEMP         0x00000040u /* amp die temperature    */
#define NTASI_SPKSAFE_TRIP_RATE_UNKNOWN     0x00000080u /* sample rate not usable */
#define NTASI_SPKSAFE_TRIP_INTERNAL         0x00000100u /* an invariant broke     */
#define NTASI_SPKSAFE_TRIP_EXPLICIT         0x00000200u /* the driver asked       */

/*
 * How long the supervisor will tolerate not being fed a sense block before it
 * closes.  Mirrors macaudio.c's SPEAKER_LOCK_TIMEOUT (250 ms), which is the
 * number Asahi chose for exactly this job.
 */
#define NTASI_SPKSAFE_LEASE_MS 250u

/*
 * Independent of the thermal model: the amplifier's own die temperature, read
 * over I2C from TAS2764 register 0/0x56 (degC == raw - 93).  This is not the
 * voice coil and is not a substitute for the model; it is a second, cheaper
 * tripwire that does not depend on the sense stream being wired correctly at
 * all.  ASSUMED, deliberately conservative: the part's own OTE fault is the
 * authoritative silicon limit and we stop well below it.
 */
#define NTASI_SPKSAFE_DIE_TEMP_TRIP_C 100

/*
 * Sense-plausibility.  If the driver says the output is active and a speaker's
 * mean |current| stays below this for this many consecutive blocks, the sense
 * path is not reporting that speaker, the thermal model for it is running on
 * zeros, and it therefore has NO protection.  Trip.
 *
 * This is the mitigation for ASSUMPTION_SENSE_LAYOUT: the live ADT says all
 * twelve sense channels come back on cluster 0, but if that reading were wrong
 * the failure mode would be silent -- six speakers modelled as stone cold
 * forever.  Requiring the sense stream to prove itself converts a silent
 * fail-open into a loud fail-closed.
 *
 * The discriminator is "driven but silent", NOT "silent".  A block in which
 * both V and I are near zero is genuine digital silence and must not trip --
 * playing a quiet passage is not a fault.  A block in which V is clearly
 * present and I is not means the current sense for that speaker is not
 * reporting, which is the dangerous case.  Getting this wrong in either
 * direction is bad: trip on silence and the driver is useless; fail to trip on
 * a dead ammeter and the model runs on zeros while the coil heats.
 */
#define NTASI_SPKSAFE_SENSE_FLOOR_MA 5      /* 5 mA mean |i|            */
#define NTASI_SPKSAFE_DRIVEN_FLOOR_MV 100   /* 0.1 V mean |v| == driven */
#define NTASI_SPKSAFE_SENSE_DEAD_BLOCKS 12u /* ~1 s at 4096/48000       */

/*
 * ==========================================================================
 *                          THE AUTHORISATION GATE
 * ==========================================================================
 * This is the single switch that decides whether this machine is allowed to
 * make an audible sound, and it is 0 in every shipped build.
 *
 * While it is 0, ntasi_spksafe_supervisor_init() forces the resting
 * attenuation to NTASI_TAS2764_DVC_LOCKED (0xc8, about -100 dB) no matter what
 * the caller passes, so **no combination of ACPI properties, registry values,
 * IOCTLs or driver state can produce audible output.**  The thermal model
 * still runs, still trips, and still reports; it simply cannot be asked for a
 * value that would be heard.  That is deliberate: the user has not authorised
 * a listening test, and "write-only in code" must be enforced by the code, not
 * by everyone remembering.
 *
 * Setting this to 1 only *permits* the resting attenuation to fall as far as
 * NTASI_TAS2764_DVC_FLOOR (-20 dB).  Every other gate still applies: the ACPI
 * opt-in, the registry opt-in, an armed and untripped supervisor, and a live
 * I/V sense lease.  It is the authorisation step, not the enable step.
 *
 * Before anyone changes it, drivers/AppleMcaAudio/SPEAKER_SAFETY.md section 7 lists what
 * has to be true first.  A host test asserts the shipped default is 0.
 */
#ifndef NTASI_SPKSAFE_OUTPUT_AUTHORISED
#define NTASI_SPKSAFE_OUTPUT_AUTHORISED 0
#endif

/*
 * Default resting DVC for supervisor initialisation: NTASI_TAS2764_DVC_LOCKED
 * (~-100 dB) in shipped builds where NTASI_SPKSAFE_OUTPUT_AUTHORISED == 0, or
 * NTASI_TAS2764_DVC_FLOOR (-20 dB) when explicitly authorised at build time.
 */
uint8_t ntasi_spksafe_default_base_dvc(void);

enum ntasi_spksafe_verdict {
    /* Output is not permitted.  All six amps must be at the locked DVC and in
     * MUTE or SHUTDOWN.  This is the power-on state and the trip state. */
    NTASI_SPKSAFE_VERDICT_MUTED = 0,
    /* Output permitted with no thermal reduction. */
    NTASI_SPKSAFE_VERDICT_NOMINAL = 1,
    /* Output permitted, but the DVC values from
     * ntasi_spksafe_supervisor_dvc() must be programmed first. */
    NTASI_SPKSAFE_VERDICT_LIMITED = 2,
};

struct ntasi_spksafe_supervisor {
    struct ntasi_spksafe_globals g;
    struct ntasi_spksafe_speaker_state speakers[NTASI_SPKSAFE_SPEAKER_COUNT];
    const struct ntasi_spksafe_speaker_cfg *cfg;
    unsigned int speaker_count;                    /* active speakers (1..6) */

    uint8_t base_dvc;                              /* resting attenuation   */
    uint8_t dvc[NTASI_SPKSAFE_SPEAKER_COUNT];      /* what to program now   */
    ntasi_fx_t group_gain_db[NTASI_SPKSAFE_GROUP_COUNT];

    bool armed;
    bool tripped;
    bool output_active;      /* driver asserts this while a stream runs */
    uint32_t trip_mask;
    unsigned int trip_speaker;   /* first speaker that caused a trip, or ~0 */

    uint64_t now_100ns;
    uint64_t last_block_100ns;
    uint64_t blocks_seen;
    bool have_block;
};

/*
 * Initialise the supervisor for `speaker_count` speakers (1..NTASI_SPKSAFE_SPEAKER_COUNT)
 * matching `g->channels == speaker_count * 2`.  Fails closed (tripped) if
 * `speaker_count` or `g->channels` is invalid or inconsistent.
 */
void ntasi_spksafe_supervisor_init_n(struct ntasi_spksafe_supervisor *sup,
                                     const struct ntasi_spksafe_globals *g,
                                     const struct ntasi_spksafe_speaker_cfg *cfg,
                                     unsigned int speaker_count,
                                     uint8_t base_dvc, bool assume_hot,
                                     uint64_t now_100ns);

/*
 * Initialise the supervisor for 6 speakers (J414s/J316s default).  Post-condition,
 * asserted by a host test: armed == false, tripped == false, verdict == MUTED,
 * and every entry of `dvc` is the locked resting value.  A driver that forgets
 * to call anything else can still not make a sound.
 */
void ntasi_spksafe_supervisor_init(struct ntasi_spksafe_supervisor *sup,
                                   const struct ntasi_spksafe_globals *g,
                                   const struct ntasi_spksafe_speaker_cfg *cfg,
                                   uint8_t base_dvc, bool assume_hot,
                                   uint64_t now_100ns);

/*
 * Arm the supervisor.  Refused (and the supervisor trips) unless the caller
 * has already proved that the sense stream is live: `sense_blocks_seen` is the
 * number of blocks the caller has pushed through
 * ntasi_spksafe_supervisor_on_sense_block() *before* enabling output, and it
 * must be at least NTASI_SPKSAFE_ARM_MIN_BLOCKS.  This forces the ordering
 * "sense capture first, output second" that everything else depends on.
 */
#define NTASI_SPKSAFE_ARM_MIN_BLOCKS 4u
bool ntasi_spksafe_supervisor_arm(struct ntasi_spksafe_supervisor *sup,
                                  uint64_t now_100ns);

/* Latch the supervisor closed.  Idempotent; accumulates reasons. */
void ntasi_spksafe_supervisor_trip(struct ntasi_spksafe_supervisor *sup,
                                   uint32_t reason, unsigned int speaker);

/* Tell the supervisor whether an output stream is running.  Enabling output
 * while not armed is itself a trip. */
void ntasi_spksafe_supervisor_set_output_active(struct ntasi_spksafe_supervisor *sup,
                                                bool active, uint64_t now_100ns);

/*
 * Feed one block of interleaved I/V sense frames.  Runs the model for all six
 * speakers, takes the per-group minimum gain (speakersafetyd's link_gains),
 * refreshes the lease, and updates `dvc`.
 */
enum ntasi_spksafe_verdict
ntasi_spksafe_supervisor_on_sense_block(struct ntasi_spksafe_supervisor *sup,
                                        uint64_t now_100ns,
                                        const int16_t *frames, size_t frame_count,
                                        uint32_t sample_rate);

/*
 * Called from a timer independent of the audio path.  This is the watchdog:
 * if the lease has expired while output is active, it trips.  It must be
 * scheduled more often than NTASI_SPKSAFE_LEASE_MS.
 */
enum ntasi_spksafe_verdict
ntasi_spksafe_supervisor_tick(struct ntasi_spksafe_supervisor *sup,
                              uint64_t now_100ns);

/* Latched fault bits read from TAS2764 INT_LTCH0 (page 0, 0x49).  Any set bit
 * in the fault positions trips; bit 3 ("limiter active") is informational. */
void ntasi_spksafe_supervisor_on_amp_fault(struct ntasi_spksafe_supervisor *sup,
                                           unsigned int speaker, uint8_t int_ltch0);

/* Raw TAS2764 TEMP register (page 0, 0x56).  raw == 0 means "no reading",
 * which is not a fault (the ADC is off in software shutdown). */
void ntasi_spksafe_supervisor_on_die_temp(struct ntasi_spksafe_supervisor *sup,
                                          unsigned int speaker, uint8_t raw);

/* The current verdict, without side effects. */
enum ntasi_spksafe_verdict
ntasi_spksafe_supervisor_verdict(const struct ntasi_spksafe_supervisor *sup);

/*
 * THE render gate.  Returns true only when armed, untripped, the lease is
 * fresh, and the model is happy.  Every output path in this driver must call
 * this and must re-check it every block; there is no cached "we were allowed
 * earlier" state.
 */
bool ntasi_spksafe_render_permitted(const struct ntasi_spksafe_supervisor *sup,
                                    uint64_t now_100ns);

/* The DVC register value to program for one speaker right now. */
uint8_t ntasi_spksafe_supervisor_dvc(const struct ntasi_spksafe_supervisor *sup,
                                     unsigned int speaker);

/*
 * True only when EVERY speaker's current sense has, at some point, reported
 * real current.
 *
 * This is deliberately NOT part of the render gate, because it cannot be:
 * current only flows once something is driven, so requiring it before output
 * would be circular.  It exists so that nothing can mistake an armed
 * supervisor for a proven one.  Arming proves that sense blocks are arriving;
 * with the amplifiers in SHUTDOWN and I/V sense powered down, a completely
 * healthy machine delivers nothing but zeros, and the model would be running
 * on those zeros.
 *
 * Any report shown to a human -- telemetry, IOCTL, log line -- must surface
 * this separately from "armed", and drivers/AppleMcaAudio/SPEAKER_SAFETY.md section 7
 * makes proving it a precondition for authorising output.
 */
bool ntasi_spksafe_sense_proven(const struct ntasi_spksafe_supervisor *sup);

/* Human-readable first trip reason, or NULL when not tripped. */
const char *ntasi_spksafe_trip_reason_name(uint32_t trip_mask);

#endif /* NTASI_APPLE_SPEAKER_SAFETY_CORE_H */
