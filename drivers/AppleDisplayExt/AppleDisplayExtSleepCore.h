/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DISPLAY_EXT_SLEEP_CORE_H
#define NTASI_APPLE_DISPLAY_EXT_SLEEP_CORE_H

/*
 * The external display ports' side of a SoC sleep in Modern Standby: the owner of the "dcpext0"
 * and "dcpext1" roles of the gate (include/AppleSocSleepGate.h). One engine of AppleDisplayExt
 * owns one role. While the console display is off and nothing is attached to its port, the engine
 * holds: its worker stops touching the coprocessor (no boot, no mailbox, no DART), keeps the
 * session as it is, and votes. Aura lowers the DISPEXT power words at the commit, as Linux's
 * sleep_display_off does, and restores them at the wake before the guest runs.
 *
 * This is Linux's behaviour on T8142 without s2r_untested: dcp_external_sleep_vetoed refuses the
 * sleep while a display is attached or the firmware is busy, and nothing restarts the dcpext
 * firmware after a real sleep, so the port stays dead until a reboot. Here too: a firmware that
 * lost power is not restarted (it boots once per power cycle, and the DART is a handoff from the
 * boot loader that a power cycle may have dropped). A port that slept but kept power comes back as
 * it was.
 *
 * Failure modes, each answered below or in the wiring (AppleDisplayExt.c) by the number:
 *
 * D1.  A display is attached, or a link is up. Linux refuses the sleep then; so does the engine:
 *      no hold while AppleTypeC reports DP on the port, while the firmware was told of a sink, or
 *      while the AV audio link is open, prepared or running. The role stays up.
 * D2.  AppleTypeC does not answer. Nothing attached cannot be told from nothing known: no hold.
 *      While held, an unanswered query is not a reason to leave (D5 needs a positive reason).
 * D3.  The firmware is mid-boot or mid-call. The worker is the only one that boots, pumps and
 *      holds, under the engine lock, so between two of its rounds nothing is in flight. A boot that
 *      got as far as RTKit but not to DPTX ready is still "busy" (Linux: the firmware is starting):
 *      no hold.
 * D4.  A firmware that is dead (boot failed, crashed, lost in an earlier sleep). It runs nothing of
 *      ours, so the engine holds and votes: a dead port must not keep the SoC awake forever.
 * D5.  Something needs the port while it is held: the console comes on, a sink appears, AppleDpAudio
 *      asks for power, the knob goes off. The engine leaves the hold (D6) before anything else.
 * D6.  The way back. Starting comes first (the gate says whether the SoC slept), then the CPU_CONTROL
 *      RUN bit, read only after Aura restored the power words. RUN set: the firmware kept running,
 *      the session goes on. RUN clear: the firmware lost power; nothing is sent to it (every call
 *      would time out) and the engine is marked dead until a reboot or hibernation (Linux parity).
 *      The gate's "cold" is telemetry: the RUN bit decides.
 * D7.  The engine never booted its firmware (still retrying the map or the first boot). Nothing of
 *      ours runs, so it holds and votes like D4, and on the way back the boot goes on as at load:
 *      no RUN read (the registers may not even be mapped).
 * D8.  Which role. The role is the ADT dcpext slot the engine drives, and only if that slot is its
 *      own (slot == port): on a SoC with one dcpext every port shares slot 0, and two owners for
 *      one role are undefined (gate 17). A slot not known yet (the map has not run) has no role,
 *      so no vote, and the gate stays shut (gate 2).
 * D9.  The D0 exit (hibernate, shutdown) while held. The park stops the worker first, then leaves
 *      the hold itself (no other owner runs then), then drops the session as before.
 * D10. Twice in a row. A hold while held, or a release while not held, does nothing.
 * D11. A Mac whose Aura never sleeps the SoC, or a user who does not want it. On only where Aura
 *      is set up for it, or as the driver parameter DcpExtSocSleep says (gate failure mode 30).
 *      Off: no engine holds and the roles never vote, so the SoC never sleeps: as before.
 * D12. The AV audio side. A held engine has no sink, so AppleDpAudio has nothing to play; its power
 *      hold request still ends the hold (D5) and keeps the next hold back for that round.
 *
 * Pure: no allocation, no locks, no I/O. The caller holds the engine lock around every call.
 */

#include <stdbool.h>
#include <stdint.h>

/* What the engine's firmware is doing, from the worker's point of view. D3, D4, D7. */
enum ntasi_dext_fw {
    NTASI_DEXT_FW_NONE = 0, /* D7: never booted by us */
    NTASI_DEXT_FW_READY,    /* booted, DPTX ready, no link */
    NTASI_DEXT_FW_BUSY,     /* D3: between the RTKit boot and DPTX ready, or a link is up */
    NTASI_DEXT_FW_DEAD,     /* D4 */
};

/* Why the engine does not hold now; NONE: it should. */
enum ntasi_dext_veto {
    NTASI_DEXT_VETO_NONE = 0,
    NTASI_DEXT_VETO_OFF,          /* D11, D8: no knob or no role */
    NTASI_DEXT_VETO_CONSOLE_ON,
    NTASI_DEXT_VETO_WAKE_ASKED,   /* D12 */
    NTASI_DEXT_VETO_SINK_UNKNOWN, /* D2 */
    NTASI_DEXT_VETO_SINK,         /* D1 */
    NTASI_DEXT_VETO_LINK,         /* D1 */
    NTASI_DEXT_VETO_AUDIO,        /* D1 */
    NTASI_DEXT_VETO_BUSY,         /* D3 */
    NTASI_DEXT_VETO_HELD,         /* D10 */
};

enum ntasi_dext_wake {
    NTASI_DEXT_WAKE_NONE = 0, /* D10: was not held */
    NTASI_DEXT_WAKE_WARM,     /* D6: RUN set */
    NTASI_DEXT_WAKE_LOST,     /* D6: RUN clear; the engine is dead from now on */
    NTASI_DEXT_WAKE_DEAD,     /* D4: was dead, still is */
    NTASI_DEXT_WAKE_FRESH,    /* D7: never booted; the boot goes on as at load */
};

struct ntasi_dext_sleep_inputs {
    bool enabled;       /* D11 knob and D8 role */
    bool console_off;
    bool wake_asked;    /* D12 */
    bool sink_known;    /* D2: AppleTypeC answered this round */
    bool sink_present;  /* D1: DP on the port */
    bool link_asserted; /* D1 */
    bool audio_busy;    /* D1 */
    enum ntasi_dext_fw fw;
};

struct ntasi_dext_sleep {
    bool held;
    enum ntasi_dext_fw held_fw; /* what the firmware was when the hold began */

    uint32_t holds;    /* holds entered */
    uint32_t warm;     /* D6 */
    uint32_t lost;     /* D6 */
    uint32_t cold;     /* the gate said the SoC slept */
    uint32_t last_veto;
};

/* D1-D4, D7, D10-D12: why not hold now (NONE: hold). Records it in last_veto. */
enum ntasi_dext_veto ntasi_dext_sleep_veto(struct ntasi_dext_sleep *s,
                                           const struct ntasi_dext_sleep_inputs *in);

/* D2, D5: whether a held engine must leave the hold now. */
bool ntasi_dext_sleep_must_release(const struct ntasi_dext_sleep *s,
                                   const struct ntasi_dext_sleep_inputs *in);

/* D10: enter the hold; the caller then calls AppleSocSleepMemberStopped. false: already held. */
bool ntasi_dext_sleep_hold(struct ntasi_dext_sleep *s, enum ntasi_dext_fw fw);

/*
 * D6, D7, D10: leave the hold, after AppleSocSleepMemberStarting (cold is what it returned) and,
 * for a firmware that was READY, the RUN bit read after it. run is ignored otherwise.
 */
enum ntasi_dext_wake ntasi_dext_sleep_release(struct ntasi_dext_sleep *s, bool cold, bool run);

/* D6: whether the way back needs the RUN bit (only a firmware that was READY). */
bool ntasi_dext_sleep_needs_run(const struct ntasi_dext_sleep *s);

/*
 * D3, D4, D7: the firmware class from the engine's flags. dead: boot failed, error, or lost in a
 * sleep. rtkit_up: the RTKit boot got through. dptx_ready: the state is exactly DPTX ready.
 */
enum ntasi_dext_fw ntasi_dext_sleep_fw_class(bool dead, bool boot_tried, bool rtkit_up,
                                             bool dptx_ready);

/* D8: the role offset from dcpext0 (0 or 1), or -1 for no role. */
int ntasi_dext_sleep_role(uint32_t port, bool slot_known, uint32_t slot);

/*
 * Built-in HDMI (dp2hdmi) reports ModeFourCc == 'HDMI' and gates DpConn on the
 * live HDMI HPD GPIO. On Apple CD321x/ACE3 Type-C ports, DATA_STATUS bit 8
 * (DpConn) is set whenever a hub or dock enters DP Alt-Mode even with no
 * monitor plugged in; bit 15 (CD321X_DATA_STATUS_HPD_LEVEL) reports live sink
 * HPD (matching Linux tipd cd321x-dp.h). Bit 14 (HPD_IRQ) is a pulse, not an
 * unplug.
 */
#define NTASI_DEXT_MODE_FOURCC_HDMI   0x494D4448u
#define NTASI_DEXT_ACE_DATA_HPD_LEVEL (1u << 15)

bool ntasi_dext_port_has_dp_sink(uint32_t present, uint32_t dp_conn,
                                 uint32_t mode_fourcc, uint32_t ace_data_status);

/*
 * Debounce a low Type-C HPD level while streaming: AppleTypeC refreshes its
 * snapshot every 250 ms (PollTicks), so only distinct PollTicks count toward
 * the 3-tick threshold (~0.5-0.75 s). Present == 0 or DpConn == 0 tears down
 * immediately (Present == 2 is a proxy-shared port whose ATCPHY supports DP
 * Alt Mode while leaving USB2/PIPE untouched for Aura).
 */
struct ntasi_dext_unplug {
    bool     has_tick;
    uint32_t last_tick;
    uint32_t misses;
};

void ntasi_dext_unplug_reset(struct ntasi_dext_unplug *u);
bool ntasi_dext_unplug_should_teardown(struct ntasi_dext_unplug *u, uint32_t poll_ticks,
                                       uint32_t present, uint32_t dp_conn,
                                       uint32_t mode_fourcc, uint32_t ace_data_status);

#endif /* NTASI_APPLE_DISPLAY_EXT_SLEEP_CORE_H */
