/* SPDX-License-Identifier: MIT */
/*
 * Driver-side wiring for the voice-coil thermal protection.
 *
 * Read AppleMcaSpeakerSafety.h for the contract and AppleSpeakerSafetyCore.h
 * for the model.  This file deliberately contains no policy: it moves evidence
 * into the core and the core's verdict out to the hardware.
 */

#include "AppleMcaSpeakerSafety.h"

/*
 * The watchdog timer carries a back-pointer to the adapter in its own context.
 * The device context type is private to AppleMcaAudio.c, and reaching into it
 * from here would couple the safety module to that file's layout for no
 * benefit.
 */
typedef struct _NTASI_MCA_SAFETY_TIMER_CONTEXT {
    PNTASI_MCA_ADAPTER Adapter;
} NTASI_MCA_SAFETY_TIMER_CONTEXT, *PNTASI_MCA_SAFETY_TIMER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_MCA_SAFETY_TIMER_CONTEXT,
                                   AppleMcaSafetyTimerContext)

/*
 * Locking.  Every entry point takes Adapter->HwLock, because they all end up
 * doing I2C on the same two buses and the supervisor state must not be updated
 * from two places at once.  WdfSpinLock runs at DISPATCH_LEVEL, which is why
 * the model is fixed point (see AppleSpeakerSafetyCore.h).
 */

static PVOID AppleMcaSafetyBusFor(PNTASI_MCA_ADAPTER Adapter, UCHAR BusIndex)
{
    switch (BusIndex) {
    case 1: return Adapter->Mapped[NTASI_MCA_RES_I2C1];
    case 3: return Adapter->Mapped[NTASI_MCA_RES_I2C3];
    default: return NULL;
    }
}

/*
 * Monotonic 100 ns timebase for the lease.
 *
 * Interrupt time is used rather than system time because it cannot jump: a
 * clock adjustment must not be able to make a stale sense block look fresh.
 *
 * Its granularity is the clock tick (order 15 ms), not 100 ns, and that is
 * fine here.  The worst case it buys is noticing an expired lease about one
 * tick late, on top of the 250 ms lease and the 50 ms poll interval.  During
 * that whole window the amplifiers are sitting at the last DVC the thermal
 * model asked for -- which is a modelled, already-attenuated value, not full
 * scale -- so arriving 15 ms late at a decision that only ever makes them
 * quieter is not a hazard.  Do not "improve" this into a performance-counter
 * conversion without a reason; a timebase that needs arithmetic to be correct
 * is a worse foundation for a safety latch than one that does not.
 */
ULONG64 AppleMcaSafetyNow(VOID)
{
    return (ULONG64)KeQueryInterruptTime();
}

static NTSTATUS AppleMcaSafetyPullResetLow(PNTASI_MCA_ADAPTER Adapter)
{
    return AppleMcaSetSpeakerSdz(Adapter, FALSE);
}

static unsigned int AppleMcaSafetySpeakerCount(PNTASI_MCA_ADAPTER Adapter)
{
    if (!Adapter->SpeakerBoardVerified) {
        return 0u;
    }
    return Adapter->IsT8103 ? NTASI_TAS5770_J313_AMP_COUNT
                            : (unsigned int)AppleMcaTas2764AmpCount(Adapter);
}

/*
 * Program one amplifier's DVC.  Goes through ntasi_tas2764_audit_script() /
 * ntasi_tas5770_audit_script() like every other write in this driver, so a
 * value that would violate the -20 dB floor is refused on the wire.
 */
static NTSTATUS AppleMcaSafetyWriteDvc(PNTASI_MCA_ADAPTER Adapter, unsigned int Index,
                                       UCHAR Dvc)
{
    PVOID bus;
    UCHAR payload[2];
    NTSTATUS status;

    if (Adapter->IsT8103) {
        const struct ntasi_tas5770_amp_desc *amp;
        struct ntasi_tas5770_write script[2];

        if (Index >= NTASI_TAS5770_J313_AMP_COUNT) {
            return STATUS_INVALID_PARAMETER;
        }
        amp = &ntasi_tas5770_j313_amps[Index];
        bus = AppleMcaSafetyBusFor(Adapter, amp->bus_index);
        if (bus == NULL) {
            return STATUS_DEVICE_NOT_READY;
        }
        script[0].page = 0;
        script[0].reg = NTASI_TAS5770_PAGE_SELECT_REG;
        script[0].value = 0;
        script[1].page = 0;
        script[1].reg = NTASI_TAS5770_REG_DVC;
        script[1].value = ntasi_tas5770_clamp_dvc(Dvc);
        if (ntasi_tas5770_audit_script(script, 2) != NTASI_TAS5770_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        payload[0] = NTASI_TAS5770_PAGE_SELECT_REG;
        payload[1] = 0;
        status = AppleMcaI2cWrite(bus, amp->i2c_addr, payload, 2);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        payload[0] = NTASI_TAS5770_REG_DVC;
        payload[1] = script[1].value;
        return AppleMcaI2cWrite(bus, amp->i2c_addr, payload, 2);
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);
        const struct ntasi_tas2764_amp_desc *amp;
        struct ntasi_tas2764_write script[2];

        if (Index >= ampCount) {
            return STATUS_INVALID_PARAMETER;
        }
        amp = &amps[Index];
        bus = AppleMcaSafetyBusFor(Adapter, amp->bus_index);
        if (bus == NULL) {
            return STATUS_DEVICE_NOT_READY;
        }

        script[0].page = 0;
        script[0].reg = NTASI_TAS2764_PAGE_SELECT_REG;
        script[0].value = 0;
        script[1].page = 0;
        script[1].reg = NTASI_TAS2764_REG_DVC;
        script[1].value = ntasi_tas2764_clamp_dvc(Dvc);

        if (ntasi_tas2764_audit_script(script, 2) != NTASI_TAS2764_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }

        payload[0] = NTASI_TAS2764_PAGE_SELECT_REG;
        payload[1] = 0;
        status = AppleMcaI2cWrite(bus, amp->i2c_addr, payload, 2);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        payload[0] = NTASI_TAS2764_REG_DVC;
        payload[1] = script[1].value;
        return AppleMcaI2cWrite(bus, amp->i2c_addr, payload, 2);
    }
}

/*
 * Non-recursive hardware emergency cutoff (caller holds HwLock).
 * NEVER calls AppleMcaSafetyApplyLocked or any I2C path so it is safe to
 * invoke from inside AppleMcaSafetyApplyLocked fault branches, sense-block
 * trips, watchdog trips, and panic paths without recursion or dead-bus I2C.
 * Passing Reason == 0 preserves an existing supervisor trip_mask/trip_speaker.
 */
static VOID AppleMcaSafetyHardCutoffLocked(PNTASI_MCA_ADAPTER Adapter,
                                           ULONG Reason,
                                           unsigned int Speaker)
{
    if (Reason != 0u) {
        ntasi_spksafe_supervisor_trip(&Adapter->Safety, Reason, Speaker);
    }
    ntasi_sgv2_on_hard_fault(&Adapter->Sgv2);
    AppleMcaDmaDisconnectRenderPortLocked(Adapter);
    Adapter->AmpGroupOff = NT_SUCCESS(AppleMcaSafetyPullResetLow(Adapter));
    Adapter->Telemetry.AmpsOutputActive = FALSE;
    Adapter->RenderPermitted = FALSE;
    Adapter->Telemetry.RenderPermitted = FALSE;
}

/* Locked: caller holds HwLock. */
VOID AppleMcaSafetyApplyLocked(PNTASI_MCA_ADAPTER Adapter)
{
    unsigned int count = AppleMcaSafetySpeakerCount(Adapter);
    ULONG64 now = AppleMcaSafetyNow();
    unsigned int i;

    if (!Adapter->HardwareReady || !Adapter->SpeakerBoardVerified || count == 0u) {
        Adapter->Telemetry.RenderPermitted = FALSE;
        return;
    }
    if (Adapter->AmpGroupOff) {
        AppleMcaDmaDisconnectRenderPortLocked(Adapter);
        Adapter->Telemetry.AmpsOutputActive = FALSE;
        Adapter->RenderPermitted = FALSE;
        Adapter->Telemetry.RenderPermitted = FALSE;
        return;
    }

    if (Adapter->IsT8103) {
        /*
         * J313 (T8103) uses speakerguardd v2 lease interlock + ATSP thermal
         * limiting + hardware -20 dB DVC clamp while output is active.
         * Push locked DVC whenever tripped, lease-expired, or not audible.
         */
        BOOLEAN audible_now = (BOOLEAN)(
            !Adapter->Safety.tripped && !Adapter->Sgv2.hard_fault &&
            Adapter->SpeakerAudibleOptIn &&
            (!Adapter->SpeakerguardRequired ||
             ntasi_sgv2_audible_permitted(&Adapter->Sgv2, now)));
        if (Adapter->Safety.tripped || Adapter->Sgv2.hard_fault ||
            !Adapter->Telemetry.AmpsOutputActive || !audible_now) {
            for (i = 0; i < count; i++) {
                UCHAR want = NTASI_TAS5770_DVC_LOCKED;

                if (((Adapter->Telemetry.AmpProbeMask >> i) & 1u) == 0u) {
                    continue;
                }
                if (want == Adapter->SafetyProgrammedDvc[i]) {
                    continue;
                }
                if (NT_SUCCESS(AppleMcaSafetyWriteDvc(Adapter, i, want))) {
                    Adapter->SafetyProgrammedDvc[i] = want;
                    Adapter->Telemetry.AmpDvcReadback[i] = want;
                } else {
                    Adapter->SafetyProgrammedDvc[i] = 0xFF;
                    AppleMcaSafetyHardCutoffLocked(Adapter,
                                                   NTASI_SPKSAFE_TRIP_INTERNAL, i);
                    return;
                }
            }
        }
        Adapter->Telemetry.RenderPermitted = (BOOLEAN)(
            Adapter->SpeakerBoardVerified && Adapter->RenderPermitted &&
            Adapter->Atsp.initialised && !Adapter->Safety.tripped &&
            !Adapter->Sgv2.hard_fault &&
            (!Adapter->SpeakerguardRequired ||
             ntasi_sgv2_render_lease_valid(&Adapter->Sgv2, now)));
        return;
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);
        BOOLEAN sgv2_lease_ok = (BOOLEAN)(
            !Adapter->SpeakerguardRequired ||
            ntasi_sgv2_render_lease_valid(&Adapter->Sgv2, now));
        BOOLEAN sgv2_audible_ok = (BOOLEAN)(
            Adapter->SpeakerAudibleOptIn &&
            (!Adapter->SpeakerguardRequired ||
             ntasi_sgv2_audible_permitted(&Adapter->Sgv2, now)));
        BOOLEAN audible_now = (BOOLEAN)(
            Adapter->RenderPermitted && !Adapter->Safety.tripped &&
            !Adapter->Sgv2.hard_fault &&
            ntasi_spksafe_render_permitted(&Adapter->Safety, now) &&
            sgv2_audible_ok);

        if (amps == NULL || ampCount == 0u) {
            Adapter->Telemetry.RenderPermitted = FALSE;
            return;
        }

        for (i = 0; i < ampCount; i++) {
            const struct ntasi_tas2764_amp_desc *amp = &amps[i];
            unsigned int slot = amp->tdm_slot;
            UCHAR want;

            if (((Adapter->Telemetry.AmpProbeMask >> i) & 1u) == 0u) {
                continue;
            }
            if (slot >= Adapter->Safety.speaker_count ||
                slot >= NTASI_SPKSAFE_SPEAKER_COUNT) {
                Adapter->SafetyProgrammedDvc[i] = 0xFF;
                AppleMcaSafetyHardCutoffLocked(Adapter,
                                               NTASI_SPKSAFE_TRIP_INTERNAL, i);
                return;
            }
            if (Adapter->Safety.tripped || Adapter->Sgv2.hard_fault) {
                want = (UCHAR)NTASI_TAS2764_DVC_CHIP_MAX;
            } else if (!Adapter->Telemetry.AmpsOutputActive || !audible_now) {
                want = (UCHAR)NTASI_TAS2764_DVC_LOCKED;
            } else {
                UCHAR sup_dvc = ntasi_spksafe_supervisor_dvc(&Adapter->Safety, slot);
                UCHAR ceil_dvc = Adapter->SpeakerguardRequired
                                     ? ntasi_tas2764_dvc_for_ceiling(
                                           Adapter->Sgv2.granted_ceiling_cdb)
                                     : (UCHAR)NTASI_TAS2764_DVC_FLOOR;
                want = (sup_dvc > ceil_dvc) ? sup_dvc : ceil_dvc;
            }

            if (want == Adapter->SafetyProgrammedDvc[i]) {
                continue;
            }
            if (NT_SUCCESS(AppleMcaSafetyWriteDvc(Adapter, i, want))) {
                PVOID bus = AppleMcaSafetyBusFor(Adapter, amp->bus_index);
                UCHAR readback = 0;

                Adapter->SafetyProgrammedDvc[i] = want;
                if (bus != NULL &&
                    NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                                  NTASI_TAS2764_REG_DVC,
                                                  &readback))) {
                    Adapter->Telemetry.AmpDvcReadback[i] = readback;
                }
            } else {
                /*
                 * We could not make the amplifier quieter.  That is the one failure
                 * this driver cannot shrug off, so drop the shared shutdown line,
                 * disconnect TX pins, latch Sgv2 hard fault, and stop touching I2C.
                 */
                Adapter->SafetyProgrammedDvc[i] = 0xFF;
                AppleMcaSafetyHardCutoffLocked(Adapter,
                                               NTASI_SPKSAFE_TRIP_INTERNAL, slot);
                return;
            }
        }
        Adapter->Telemetry.RenderPermitted = (BOOLEAN)(
            Adapter->SpeakerBoardVerified && Adapter->RenderPermitted &&
            !Adapter->Safety.tripped && !Adapter->Sgv2.hard_fault &&
            ntasi_spksafe_render_permitted(&Adapter->Safety, now) &&
            sgv2_lease_ok);
    }
}

VOID AppleMcaSafetyPollAmps(PNTASI_MCA_ADAPTER Adapter)
{
    unsigned int i;

    if (!Adapter->HardwareReady || !Adapter->SpeakerBoardVerified ||
        Adapter->AmpGroupOff) {
        return;
    }

    if (Adapter->IsT8103) {
        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
            PVOID bus = AppleMcaSafetyBusFor(Adapter, amp->bus_index);
            unsigned int slot = amp->tdm_slot;
            UCHAR latched = 0;
            UCHAR temp = 0;

            if (bus == NULL || ((Adapter->Telemetry.AmpProbeMask >> i) & 1u) == 0u) {
                continue;
            }
            if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                              NTASI_TAS5770_REG_INT_LTCH0, &latched))) {
                Adapter->Telemetry.AmpLatchedFault[i] = latched;
                /* Only trip on hard electrical/thermal faults (OT bit 0, OC bit 1);
                 * ignore power-on TDM clock-detect bit 2 (0x04). */
                if ((latched & 0x03u) != 0u) {
                    ntasi_spksafe_supervisor_on_amp_fault(&Adapter->Safety, slot,
                                                          (uint8_t)(latched & 0x03u));
                }
            }
            if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                              NTASI_TAS5770_REG_TEMP_MSB, &temp))) {
                Adapter->Telemetry.AmpTemp[i] = temp;
                if (temp != 0u) {
                    ntasi_spksafe_supervisor_on_die_temp(&Adapter->Safety, slot, temp);
                }
            }
        }
        return;
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

        if (amps == NULL || ampCount == 0u) {
            return;
        }

        for (i = 0; i < ampCount; i++) {
            const struct ntasi_tas2764_amp_desc *amp = &amps[i];
            PVOID bus = AppleMcaSafetyBusFor(Adapter, amp->bus_index);
            unsigned int slot = amp->tdm_slot;
            UCHAR latched = 0;
            UCHAR temp = 0;

            if (bus == NULL) {
                continue;
            }
            if (((Adapter->Telemetry.AmpProbeMask >> i) & 1u) == 0u) {
                continue;
            }
            if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                              NTASI_TAS2764_REG_INT_LTCH0, &latched))) {
                Adapter->Telemetry.AmpLatchedFault[i] = latched;
                ntasi_spksafe_supervisor_on_amp_fault(&Adapter->Safety, slot, latched);
            }
            if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                              NTASI_TAS2764_REG_TEMP, &temp))) {
                Adapter->Telemetry.AmpTemp[i] = temp;
                ntasi_spksafe_supervisor_on_die_temp(&Adapter->Safety, slot, temp);
            }
        }
    }
}

static VOID AppleMcaSafetyTimerFunc(WDFTIMER Timer)
{
    PNTASI_MCA_SAFETY_TIMER_CONTEXT tc = AppleMcaSafetyTimerContext(Timer);
    PNTASI_MCA_ADAPTER adapter = (tc != NULL) ? tc->Adapter : NULL;
    BOOLEAN was_tripped;
    BOOLEAN audio_active;
    ULONG64 now;

    if (adapter == NULL ||
        InterlockedCompareExchange(&adapter->SafetyStopping, 0, 0) != 0) {
        return;
    }

    WdfSpinLockAcquire(adapter->HwLock);
    if (!adapter->HardwareReady) {
        WdfSpinLockRelease(adapter->HwLock);
        return;
    }
    audio_active = (BOOLEAN)(adapter->AcxRenderStreamRunning ||
                             adapter->Render.Running ||
                             adapter->Safety.output_active);
    if (!audio_active &&
        InterlockedCompareExchange(&adapter->DisplayOff, 0, 0) != 0) {
        /* Silent and display off: pause the watchdog without re-arming so
         * Modern Standby takes zero I2C/timer wakeups while speakers are mute. */
        WdfSpinLockRelease(adapter->HwLock);
        return;
    }
    was_tripped = adapter->Safety.tripped;
    now = AppleMcaSafetyNow();

    AppleMcaSafetyPollAmps(adapter);

    /* Unified speakerguardd v2 lease watchdog across BOTH T8103 (TAS5770L) and
     * SN012776 Macs: whenever the lease lapses or audible output is not
     * permitted, disconnect the TX port and mute the amplifiers immediately. */
    (VOID)ntasi_sgv2_tick(&adapter->Sgv2, now);
    if ((adapter->IsT8103 || adapter->SpeakerguardRequired) &&
        !ntasi_sgv2_audible_permitted(&adapter->Sgv2, now)) {
        (VOID)AppleMcaAmpMuteLocked(adapter);
        AppleMcaDmaDisconnectRenderPortLocked(adapter);
    }

    if (adapter->IsT8103) {
        if (adapter->Atsp.initialised && !adapter->AcxRenderStreamRunning) {
            if (adapter->LastAtspIdle100ns != 0u && now > adapter->LastAtspIdle100ns) {
                ULONG64 elapsed_us = (now - adapter->LastAtspIdle100ns) / 10ull;
                if (elapsed_us > 0u) {
                    ntasi_atsp_idle(&adapter->Atsp, elapsed_us);
                }
            }
            adapter->LastAtspIdle100ns = now;
        } else {
            adapter->LastAtspIdle100ns = now;
        }
    } else {
        (VOID)ntasi_spksafe_supervisor_tick(&adapter->Safety, now);
    }
    AppleMcaSafetyApplyLocked(adapter);

    if (adapter->Safety.tripped &&
        (!was_tripped || !adapter->AmpGroupOff || !adapter->Sgv2.hard_fault)) {
        /*
         * Guarantee hardware cutoff whenever tripped (including trips that
         * originated asynchronously in AppleMcaSafetySubmitSenseBlock):
         * latch Sgv2 hard fault, disconnect TX port, pull shared SDZ LOW,
         * and clear RenderPermitted / AmpsOutputActive without overwriting
         * the supervisor's trip_mask/trip_speaker.
         */
        AppleMcaSafetyPanicLocked(adapter, 0u);
    }
    audio_active = (BOOLEAN)(adapter->AcxRenderStreamRunning ||
                             adapter->Render.Running ||
                             adapter->Safety.output_active);
    WdfSpinLockRelease(adapter->HwLock);

    if (InterlockedCompareExchange(&adapter->SafetyStopping, 0, 0) == 0) {
        if (audio_active) {
            (VOID)WdfTimerStart(Timer,
                                WDF_REL_TIMEOUT_IN_MS(NTASI_MCA_SAFETY_TIMER_MS));
        } else if (InterlockedCompareExchange(&adapter->DisplayOff, 0, 0) == 0) {
            (VOID)WdfTimerStart(Timer,
                                WDF_REL_TIMEOUT_IN_MS(NTASI_MCA_SAFETY_IDLE_TIMER_MS));
        }
    }
}

VOID AppleMcaSafetyKickTimer(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->SafetyTimer == NULL)
        return;
    if (InterlockedCompareExchange(&Adapter->SafetyStopping, 0, 0) != 0)
        return;
    (VOID)WdfTimerStart(Adapter->SafetyTimer,
                        WDF_REL_TIMEOUT_IN_MS(NTASI_MCA_SAFETY_TIMER_MS));
}

static BOOLEAN AppleMcaSafetyBuildBoardConfig(PNTASI_MCA_ADAPTER Adapter,
                                              unsigned int *OutSpeakerCount)
{
    const struct ntasi_spksafe_speaker_cfg *wooferTpl;
    const struct ntasi_spksafe_speaker_cfg *tweeterTpl;
    unsigned int i;

    *OutSpeakerCount = 0u;
    RtlZeroMemory(&Adapter->SafetyGlobals, sizeof(Adapter->SafetyGlobals));
    RtlZeroMemory(Adapter->SafetySpeakers, sizeof(Adapter->SafetySpeakers));

    if (!Adapter->SpeakerBoardVerified) {
        return FALSE;
    }

    Adapter->SafetyGlobals = ntasi_spksafe_j414s_globals;

    if (Adapter->IsT8103) {
        wooferTpl = &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1];
        Adapter->SafetyGlobals.channels = NTASI_TAS5770_J313_AMP_COUNT * 2u;
        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *a = &ntasi_tas5770_j313_amps[i];
            unsigned int slot = a->tdm_slot;

            if (slot >= NTASI_TAS5770_J313_AMP_COUNT) {
                return FALSE;
            }
            Adapter->SafetySpeakers[slot] = *wooferTpl;
            Adapter->SafetySpeakers[slot].name = a->name;
            Adapter->SafetySpeakers[slot].group = 1u;
            Adapter->SafetySpeakers[slot].is_chan = (uint8_t)(a->imon_slot / 2u);
            Adapter->SafetySpeakers[slot].vs_chan = (uint8_t)(a->vmon_slot / 2u);
        }
        *OutSpeakerCount = NTASI_TAS5770_J313_AMP_COUNT;
        return TRUE;
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);
        BOOLEAN is16 = (BOOLEAN)(Adapter->BoardValid &&
                                 ntasi_mca_dsp_profile_for_board(Adapter->Board) ==
                                     NTASI_MCA_DSP_PROFILE_J316);
        ULONG slotMask = 0u;

        if (amps == NULL || ampCount == 0u || ampCount > NTASI_SPKSAFE_SPEAKER_COUNT) {
            return FALSE;
        }

        wooferTpl = is16 ? &ntasi_spksafe_j316_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1]
                         : &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_WOOFER_1];
        tweeterTpl = is16 ? &ntasi_spksafe_j316_speakers[NTASI_SPKSAFE_LEFT_TWEETER]
                          : &ntasi_spksafe_j414s_speakers[NTASI_SPKSAFE_LEFT_TWEETER];

        Adapter->SafetyGlobals.channels = ampCount * 2u;
        for (i = 0; i < ampCount; i++) {
            const struct ntasi_tas2764_amp_desc *a = &amps[i];
            unsigned int slot = a->tdm_slot;
            const struct ntasi_spksafe_speaker_cfg *tpl;

            if (slot >= ampCount || (slotMask & (1u << slot)) != 0u ||
                (a->imon_slot % 2u) != 0u || (a->vmon_slot % 2u) != 0u ||
                (a->imon_slot / 2u) >= ampCount * 2u ||
                (a->vmon_slot / 2u) >= ampCount * 2u) {
                return FALSE;
            }
            slotMask |= (1u << slot);
            tpl = (a->kind == NTASI_TAS2764_TWEETER) ? tweeterTpl : wooferTpl;
            Adapter->SafetySpeakers[slot] = *tpl;
            Adapter->SafetySpeakers[slot].name = a->name;
            Adapter->SafetySpeakers[slot].group =
                (a->kind == NTASI_TAS2764_TWEETER) ? 0u : 1u;
            Adapter->SafetySpeakers[slot].is_chan = (uint8_t)(a->imon_slot / 2u);
            Adapter->SafetySpeakers[slot].vs_chan = (uint8_t)(a->vmon_slot / 2u);
        }
        if (slotMask != ((1u << ampCount) - 1u)) {
            return FALSE;
        }
        *OutSpeakerCount = (unsigned int)ampCount;
        return TRUE;
    }
}

NTSTATUS AppleMcaSafetyStart(PNTASI_MCA_ADAPTER Adapter)
{
    WDF_TIMER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    PNTASI_MCA_SAFETY_TIMER_CONTEXT tc;
    unsigned int speakerCount = 0u;
    BOOLEAN boardCfgOk;
    NTSTATUS status;
    unsigned int i;

    WdfSpinLockAcquire(Adapter->HwLock);
    boardCfgOk = AppleMcaSafetyBuildBoardConfig(Adapter, &speakerCount);
    /*
     * assume_hot == TRUE, always.  See AppleSpeakerSafetyCore.h: Windows
     * cannot prove the speakers are cold, and a Windows boot can follow a
     * macOS session that was playing loudly.
     *
     * Parameterised by actual board ampCount so 4-amp / 1-amp boards never
     * run a 12-channel model over a smaller sense buffer, and unrecognised
     * boards fail closed (tripped, speaker_count == 0).
     */
    ntasi_spksafe_supervisor_init_n(&Adapter->Safety,
                                    boardCfgOk ? &Adapter->SafetyGlobals : NULL,
                                    boardCfgOk ? Adapter->SafetySpeakers : NULL,
                                    boardCfgOk ? speakerCount : 0u,
                                    ntasi_spksafe_default_base_dvc(),
                                    TRUE,
                                    AppleMcaSafetyNow());
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        Adapter->SafetyProgrammedDvc[i] = 0xFF; /* unknown: force a write */
    }
    Adapter->Telemetry.RenderPermitted = FALSE;
    WdfSpinLockRelease(Adapter->HwLock);

    InterlockedExchange(&Adapter->SafetyStopping, 0);
    if (Adapter->SafetyTimer != NULL) {
        /* ReleaseHardware stops the watchdog without freeing the timer. */
        if (InterlockedCompareExchange(&Adapter->DisplayOff, 0, 0) == 0) {
            (VOID)WdfTimerStart(Adapter->SafetyTimer,
                                WDF_REL_TIMEOUT_IN_MS(NTASI_MCA_SAFETY_TIMER_MS));
        }
        return STATUS_SUCCESS;
    }

    /* One-shot self-rearming timer: 50 ms while audio plays, 500 ms idle with
     * display on, and paused (0 Hz) while silent with display off. */
    WDF_TIMER_CONFIG_INIT(&config, AppleMcaSafetyTimerFunc);
    config.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            NTASI_MCA_SAFETY_TIMER_CONTEXT);
    attributes.ParentObject = Adapter->Device;

    status = WdfTimerCreate(&config, &attributes, &Adapter->SafetyTimer);
    if (!NT_SUCCESS(status)) {
        /* No watchdog means no protection means no sound, ever. */
        Adapter->SafetyTimer = NULL;
        AppleMcaSafetyPanic(Adapter, NTASI_SPKSAFE_TRIP_INTERNAL);
        return status;
    }
    tc = AppleMcaSafetyTimerContext(Adapter->SafetyTimer);
    if (tc == NULL) {
        Adapter->SafetyTimer = NULL;
        AppleMcaSafetyPanic(Adapter, NTASI_SPKSAFE_TRIP_INTERNAL);
        return STATUS_UNSUCCESSFUL;
    }
    tc->Adapter = Adapter;

    if (InterlockedCompareExchange(&Adapter->DisplayOff, 0, 0) == 0) {
        (VOID)WdfTimerStart(Adapter->SafetyTimer,
                            WDF_REL_TIMEOUT_IN_MS(NTASI_MCA_SAFETY_TIMER_MS));
    }
    return STATUS_SUCCESS;
}

VOID AppleMcaSafetyStop(PNTASI_MCA_ADAPTER Adapter)
{
    InterlockedExchange(&Adapter->SafetyStopping, 1);
    if (Adapter->SafetyTimer != NULL) {
        (VOID)WdfTimerStop(Adapter->SafetyTimer, TRUE);
    }

    WdfSpinLockAcquire(Adapter->HwLock);
    ntasi_sgv2_on_resume(&Adapter->Sgv2);
    Adapter->Safety.armed = FALSE;
    ntasi_spksafe_supervisor_set_output_active(&Adapter->Safety, false,
                                               AppleMcaSafetyNow());
    Adapter->RenderPermitted = FALSE;
    Adapter->Telemetry.RenderPermitted = FALSE;
    if (Adapter->HardwareReady) {
        (VOID)AppleMcaAmpMuteLocked(Adapter);
        AppleMcaDmaDisconnectRenderPortLocked(Adapter);
        AppleMcaSafetyApplyLocked(Adapter);
        (VOID)AppleMcaSafetyPullResetLow(Adapter);
    }
    WdfSpinLockRelease(Adapter->HwLock);
}

VOID AppleMcaSafetySubmitSenseBlock(PNTASI_MCA_ADAPTER Adapter,
                                    const SHORT *Frames, ULONG FrameCount,
                                    ULONG Channels, ULONG SampleRate)
{
    BOOLEAN was_tripped;

    WdfSpinLockAcquire(Adapter->HwLock);
    was_tripped = (BOOLEAN)Adapter->Safety.tripped;
    if (Channels == 0u ||
        Channels != Adapter->Safety.g.channels ||
        Adapter->Safety.speaker_count == 0u ||
        Channels != Adapter->Safety.speaker_count * 2u) {
        AppleMcaSafetyPanicLocked(Adapter, NTASI_SPKSAFE_TRIP_BAD_SENSE);
        WdfSpinLockRelease(Adapter->HwLock);
        return;
    }
    (VOID)ntasi_spksafe_supervisor_on_sense_block(&Adapter->Safety,
                                                  AppleMcaSafetyNow(),
                                                  (const int16_t *)Frames,
                                                  (size_t)FrameCount, SampleRate);
    AppleMcaSafetyApplyLocked(Adapter);
    if (Adapter->Safety.tripped &&
        (!was_tripped || !Adapter->AmpGroupOff || !Adapter->Sgv2.hard_fault)) {
        AppleMcaSafetyPanicLocked(Adapter, 0u);
    }
    WdfSpinLockRelease(Adapter->HwLock);
}

BOOLEAN AppleMcaSafetyArm(PNTASI_MCA_ADAPTER Adapter)
{
    BOOLEAN ok;

    WdfSpinLockAcquire(Adapter->HwLock);
    ok = (BOOLEAN)ntasi_spksafe_supervisor_arm(&Adapter->Safety, AppleMcaSafetyNow());
    AppleMcaSafetyApplyLocked(Adapter);
    WdfSpinLockRelease(Adapter->HwLock);
    return ok;
}

VOID AppleMcaSafetySetOutputActive(PNTASI_MCA_ADAPTER Adapter, BOOLEAN Active)
{
    if (Adapter->IsT8103) {
        return;
    }
    WdfSpinLockAcquire(Adapter->HwLock);
    ntasi_spksafe_supervisor_set_output_active(&Adapter->Safety, (bool)Active,
                                               AppleMcaSafetyNow());
    AppleMcaSafetyApplyLocked(Adapter);
    WdfSpinLockRelease(Adapter->HwLock);
    if (Active) {
        AppleMcaSafetyKickTimer(Adapter);
    }
}

BOOLEAN AppleMcaSafetyTransportPermitted(PNTASI_MCA_ADAPTER Adapter)
{
    BOOLEAN ok;
    ULONG64 now;

    WdfSpinLockAcquire(Adapter->HwLock);
    now = AppleMcaSafetyNow();
    ok = (BOOLEAN)(Adapter->SpeakerBoardVerified &&
                   Adapter->RenderPermitted &&
                   Adapter->HardwareReady &&
                   !Adapter->Sgv2.hard_fault &&
                   (Adapter->IsT8103
                        ? (Adapter->Atsp.initialised && !Adapter->Safety.tripped)
                        : ntasi_spksafe_render_permitted(&Adapter->Safety, now)));
    WdfSpinLockRelease(Adapter->HwLock);
    return ok;
}

BOOLEAN AppleMcaSafetyRenderPermitted(PNTASI_MCA_ADAPTER Adapter)
{
    BOOLEAN ok;
    ULONG64 now;

    WdfSpinLockAcquire(Adapter->HwLock);
    now = AppleMcaSafetyNow();
    /*
     * Unified fail-closed render gate for both T8103 and SN012776 Macs:
     *   - verified live ADT board identity;
     *   - ACPI _DSD + registry render opt-ins;
     *   - hardware ready and no latched hard fault;
     *   - thermal supervisor (or ATSP on T8103);
     *   - active speakerguardd v2 lease whenever SpeakerguardRequired is set.
     */
    ok = (BOOLEAN)(Adapter->SpeakerBoardVerified &&
                   Adapter->RenderPermitted &&
                   Adapter->HardwareReady &&
                   !Adapter->Sgv2.hard_fault &&
                   (Adapter->IsT8103
                        ? (Adapter->Atsp.initialised && !Adapter->Safety.tripped)
                        : ntasi_spksafe_render_permitted(&Adapter->Safety, now)) &&
                   (!Adapter->SpeakerguardRequired ||
                    ntasi_sgv2_render_lease_valid(&Adapter->Sgv2, now)));
    WdfSpinLockRelease(Adapter->HwLock);
    return ok;
}

VOID AppleMcaSafetyPanicLocked(PNTASI_MCA_ADAPTER Adapter, ULONG Reason)
{
    /*
     * Non-recursive hard cutoff: never calls back into AppleMcaSafetyApplyLocked
     * (so callers inside ApplyLocked / SubmitSenseBlock / TimerFunc cannot
     * recurse or hammer I2C after SDZ is pulled LOW).
     */
    AppleMcaSafetyHardCutoffLocked(Adapter, Reason, ~0u);
}

VOID AppleMcaSafetyPanic(PNTASI_MCA_ADAPTER Adapter, ULONG Reason)
{
    WdfSpinLockAcquire(Adapter->HwLock);
    AppleMcaSafetyPanicLocked(Adapter, Reason);
    WdfSpinLockRelease(Adapter->HwLock);
}

VOID AppleMcaSafetyReport(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_SAFETY_REPORT Out)
{
    unsigned int i;

    RtlZeroMemory(Out, sizeof(*Out));
    WdfSpinLockAcquire(Adapter->HwLock);
    Out->Verdict = (ULONG)ntasi_spksafe_supervisor_verdict(&Adapter->Safety);
    Out->TripMask = Adapter->Safety.trip_mask;
    Out->TripSpeaker = Adapter->Safety.trip_speaker;
    Out->Armed = (BOOLEAN)Adapter->Safety.armed;
    Out->Tripped = (BOOLEAN)Adapter->Safety.tripped;
    Out->OutputActive = (BOOLEAN)Adapter->Safety.output_active;
    Out->BlocksSeen = Adapter->Safety.blocks_seen;
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        Out->Dvc[i] = ntasi_spksafe_supervisor_dvc(&Adapter->Safety, i);
        if (i < Adapter->Safety.speaker_count) {
            const struct ntasi_spksafe_speaker_state *s = &Adapter->Safety.speakers[i];

            Out->CoilMilliDegC[i] = (LONG)ntasi_fx_to_milli(s->t_coil);
            Out->MagnetMilliDegC[i] = (LONG)ntasi_fx_to_milli(s->t_magnet);
            Out->GainMilliDb[i] = (LONG)ntasi_fx_to_milli(s->gain_db);
            Out->PowerMilliW[i] = (LONG)ntasi_fx_to_milli(s->last_power_w);
        }
    }
    WdfSpinLockRelease(Adapter->HwLock);
}
