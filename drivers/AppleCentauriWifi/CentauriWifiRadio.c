/* SPDX-License-Identifier: MIT */
#define CEN_FILE_ID 2
#include "CentauriWifi.h"
#include <bcrypt.h>

/* These locations are inside the function-owned DMA window: 16 MiB, or 32 MiB
 * with W->Large. The interval [8 MiB,13 MiB) belongs exclusively to firmware
 * scratch memory. */
static const USHORT ControlSlots[5] = {0, 64, 192, 96, 192};
static const ULONG ControlBuffers[5] = {0, 0x600000, 0x640000, 0x6c0000, 0x700000};
C_ASSERT(WIFI_TX_DATA >= 0x800000 + 0x500000);
C_ASSERT(WIFI_TX_DATA + WIFI_TX_SLOTS * 2048u <= WIFI_EAPOL_DATA);
C_ASSERT(WIFI_EAPOL_DATA + WIFI_EAPOL_SLOTS * 2048u <= WIFI_RX_DATA);
C_ASSERT(WIFI_RX_DATA + (WIFI_RX_SLOTS - 1u) * 4096u <= 0x1000000u);
C_ASSERT(WIFI_CR207 + WIFI_RX_SLOTS * 32u <= 0x400000u);
C_ASSERT(WIFI_TR24 + WIFI_EAPOL_SLOTS * 32u <= WIFI_TR12);
C_ASSERT(WIFI_TR12 + WIFI_RX_SLOTS * 16u <= WIFI_TR25);
C_ASSERT(WIFI_TR25 + WIFI_TX_SLOTS * 32u <= WIFI_TR31);
C_ASSERT(WIFI_TR31 + WIFI_TR31_SLOTS * 32u <= 0x600000u);
C_ASSERT(WIFI_CR207 + WIFI_RX_SLOTS_LARGE * 32u <= WIFI_CR210);
C_ASSERT(WIFI_CR210 + WIFI_RX_SLOTS_LARGE * 32u <= WIFI_CR194);
C_ASSERT(WIFI_CR194 + WIFI_AWDL_SLOTS * 32u <= WIFI_CR195);
C_ASSERT(WIFI_CR195 + WIFI_AWDL_SLOTS * 32u <= 0x400000u);
C_ASSERT(WIFI_TR12 + WIFI_RX_SLOTS_LARGE * 32u <= WIFI_TR25);
C_ASSERT(WIFI_RX_DATA_LARGE >= WIFI_RX_DATA + (WIFI_RX_SLOTS - 1u) * 4096u);
C_ASSERT(WIFI_RX_DATA_LARGE + (WIFI_RX_SLOTS_LARGE - 1u) * 4096u <= WIFI_WINDOW_LARGE);

static ULONG ControlTr(ULONG Ring) { return 0x400000 + (Ring - 1) * 0x20000; }
static VOID WifiPostControl(WIFI_DEVICE *W, USHORT Ring, USHORT Slot) {
    UCHAR *d = W->Bus.Window.Va + ControlTr(Ring) + Slot * 16;
    ULONG offset = ControlBuffers[Ring] + Slot * 2048;
    RtlZeroMemory(d, 16); RtlZeroMemory(W->Bus.Window.Va + offset, 2048);
    CenPut32(d, 1u | (2048u << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + offset);
    CenPut16(d + 12, (USHORT)(Slot + 1));
}
static NTSTATUS WifiControlPair(WIFI_DEVICE *W, USHORT Id) {
    UCHAR cr[0x2c] = {0}, tr[0x34] = {0}; NTSTATUS status;
    cr[0] = 2; CenPut16(cr + 4, Id); CenPut16(cr + 6, Id);
    CenPut64(cr + 8, W->Bus.Window.DeviceAddress + 0x100000 + (Id - 1) * 0x20000);
    CenPut16(cr + 0x10, 1024); CenPut16(cr + 0x12, 0xffff);
    status = CenMessage(&W->Bus, cr, sizeof(cr)); if (!NT_SUCCESS(status)) return status;
    tr[0] = 1; CenPut16(tr + 4, Id); CenPut16(tr + 6, Id);
    CenPut64(tr + 8, W->Bus.Window.DeviceAddress + ControlTr(Id));
    CenPut64(tr + 0x10, MAXUINT64); CenPut16(tr + 0x18, ControlSlots[Id]);
    CenPut16(tr + 0x1a, Id); CenPut16(tr + 0x1c, Id);
    CenPut16(tr + 0x1e, 0x40); CenPut16(tr + 0x24, 2);
    return CenMessage(&W->Bus, tr, sizeof(tr));
}

static NTSTATUS WifiDataRing(WIFI_DEVICE *W, BOOLEAN Transfer, USHORT Id,
    USHORT Vector, ULONG Offset, USHORT Slots, USHORT Completion, USHORT Doorbell, USHORT Irq) {
    UCHAR m[0x34 + 10] = {0};
    BOOLEAN awdl = !Transfer && (Id == 18 || Id == 78 || Id == 79);
    ULONG i1 = Transfer ? 1 : 0, i2 = Transfer ? 3 : 2;
    if (W->Bus.Window.Va && Offset + (ULONG)Slots * 32 <= W->Bus.Window.Length) {
        RtlZeroMemory(W->Bus.Window.Va + Offset, Slots * 32);
    }
    if (W->Bus.Context.Va) {
        USHORT c1 = (i1 == 0 || i1 == 2) ? W->Bus.CrCount : W->Bus.TrCount;
        USHORT c2 = (i2 == 0 || i2 == 2) ? W->Bus.CrCount : W->Bus.TrCount;
        if (Vector < c1) *(volatile USHORT *)(W->Bus.Context.Va + W->Bus.Index[i1] + Vector * 2) = 0;
        if (Vector < c2) *(volatile USHORT *)(W->Bus.Context.Va + W->Bus.Index[i2] + Vector * 2) = 0;
        KeMemoryBarrier();
    }
    m[0] = Transfer ? 1 : 2; m[2] = Transfer && Id == 12 ? 0 : 4;
    CenPut16(m + 4, Id); CenPut16(m + 6, Vector);
    CenPut64(m + 8, W->Bus.Window.DeviceAddress + Offset);
    if (Transfer) {
        CenPut64(m + 0x10, MAXUINT64); CenPut16(m + 0x18, Slots);
        CenPut16(m + 0x1a, Completion); CenPut16(m + 0x1c, Doorbell);
        CenPut16(m + 0x1e, Id == 12 ? 0x220 : 0);
        CenPut32(m + 0x20, 16); CenPut16(m + 0x24, Irq);
        if (Id == 31) { /* clientdata: version 0, interface, priority, kind; any peer */
            m[0x34 + 1] = WIFI_IF_AWDL; m[0x34 + 2] = 6; m[0x34 + 3] = 3; RtlFillMemory(m + 0x34 + 4, 6, 0xff);
        }
    } else {
        CenPut16(m + 0x10, Slots); CenPut16(m + 0x12, Completion);
        CenPut16(m + 0x14, Doorbell); CenPut32(m + 0x18, awdl ? 0 : 1);
        CenPut16(m + 0x1c, Irq);
        if (awdl) m[0x2c + 1] = WIFI_IF_AWDL; /* clientdata: version 0, then the interface */
    }
    /* Ten-byte WLAN clientdata extension is mandatory even when all zero.
     * Normal TR25 uses this neutral configuration, not the broadcast probe. */
    return CenMessage(&W->Bus, m, (USHORT)((Transfer ? 0x34 : 0x2c) + 10));
}
VOID WifiDataPostRxSlot(WIFI_DEVICE *W, USHORT Slot, USHORT Cookie) {
    UCHAR *d = W->Bus.Window.Va + WIFI_TR12 + Slot * 16;
    RtlZeroMemory(d, 16); CenPut32(d, 1u | (4096u << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + WifiRxData(W) + (ULONG)(Cookie - 1u) * 4096u);
    CenPut16(d + 12, Cookie);
}
/* Settle newly opened ring while servicing pollers to avoid starvation. */
static NTSTATUS WifiRingSettle(WIFI_DEVICE *W) {
    UINT64 deadline = CenNow() + 100;
    while (CenNow() < deadline) {
        if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
        (VOID)WifiPoll(W);
        CenDelay(10);
    }
    return CenHealthy(&W->Bus) ? STATUS_SUCCESS : W->Bus.LastError;
}
static NTSTATUS WifiAwdlAsk(WIFI_DEVICE *W);
static NTSTATUS WifiDataStart(WIFI_DEVICE *W) {
    USHORT i, slots; NTSTATUS s;
    /* The layout is fixed for this start. Without the larger window there is no
     * room for the second interface, and the station starts as it always did. */
    W->Large = (W->Tune.Awdl || W->Tune.RxLarge) && W->Bus.Window.Length >= WIFI_WINDOW_LARGE;
    W->RxFillMost = W->RxFillHalf = W->RxFillFull = 0;
    W->AwdlRings = FALSE; W->AwdlAnswer = WifiAwdlNotAsked; W->AwdlPeers = 0;
    W->AwdlState = WifiAwdlOff; W->AwdlTr31Open = FALSE;
    slots = (USHORT)WifiRxSlots(W);
    W->StartStep = 41; s = WifiDataRing(W, FALSE, 76, 192, WIFI_CR192, 2048, 0xffff, 18, 3);
    if (NT_SUCCESS(s)) s = WifiRingSettle(W);
    if (NT_SUCCESS(s)) { W->StartStep = 42; s = WifiDataRing(W, TRUE, 24, 24, WIFI_TR24, WIFI_EAPOL_SLOTS, 76, 18, 3); }
    if (NT_SUCCESS(s)) s = WifiRingSettle(W);
    if (NT_SUCCESS(s)) { W->StartStep = 43; s = WifiDataRing(W, FALSE, 15, 207, WIFI_CR207, slots, 12, 11, 8); }
    if (NT_SUCCESS(s)) s = WifiRingSettle(W);
    if (NT_SUCCESS(s)) { W->StartStep = 44; s = WifiDataRing(W, TRUE, 12, 12, WIFI_TR12, slots, 12, 11, 8); }
    if (NT_SUCCESS(s)) s = WifiRingSettle(W);
    if (!NT_SUCCESS(s)) return s;
    for (i = 0; i < slots - 1u; ++i) WifiDataPostRxSlot(W, i, (USHORT)(i + 1u));
    CenPublish(&W->Bus, 3, 12, (USHORT)(slots - 1u)); CenDoorbell(&W->Bus, 0x1050, 1);
    CenDelay(100);
    if (W->Large && W->Tune.Awdl) {
        W->StartStep = 48; s = WifiAwdlAsk(W);
        if (!NT_SUCCESS(s)) return s;
    }
    if (W->AwdlPeers) {
        /* 18: frames of the second interface, in buffers of TR12. 78: its
         * transmit completions. 79: other events. */
        W->StartStep = 45; s = WifiDataRing(W, FALSE, 18, 210, WIFI_CR210, slots, 12, 11, 8);
        if (NT_SUCCESS(s)) s = WifiRingSettle(W);
        if (NT_SUCCESS(s)) { W->StartStep = 46; s = WifiDataRing(W, FALSE, 78, 194, WIFI_CR194, WIFI_AWDL_SLOTS, 0xffff, 18, 4); }
        if (NT_SUCCESS(s)) s = WifiRingSettle(W);
        if (NT_SUCCESS(s)) { W->StartStep = 47; s = WifiDataRing(W, FALSE, 79, 195, WIFI_CR195, WIFI_AWDL_SLOTS, 0xffff, 18, 7); }
        if (NT_SUCCESS(s)) s = WifiRingSettle(W);
        if (!NT_SUCCESS(s)) return s;
        W->AwdlRings = TRUE;
    }
    /* One read-only AciGetPrivacyConfig, so the first hardware boot reports
     * whether this firmware answers 0x31 or 0x70031. It changes no state. A
     * refused or unanswered probe does not fail the start; only a session
     * fault during it does, and that is reported as the start's own failure
     * instead of DataReady on a faulted session. */
    (VOID)WifiPrivacyProbe(W);
    if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
    W->DataReady = TRUE; return STATUS_SUCCESS;
}

/* WIFI_TUNE.FirmwareHandshake: WiFiCx 1.0 has no way to say "the driver does
 * WPA3", so a CCMP network that Windows could not join as WPA2-Personal, but the
 * firmware can, is shown to Windows as WPA2-Personal. Rewrites the RSN element
 * of a validated beacon in place; the new body is never longer than the old one
 * and everything behind it moves up. Returns the new frame size. The driver's
 * own CEN_WIFI_BSS keeps what the network really offers. */
static ULONG WifiPresentPsk(UCHAR *Frame, ULONG Size) {
    static const UCHAR body[20] = {1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
    ULONG pos, old, size;
    for (pos = 36; pos + 2 <= Size; pos += Frame[pos + 1] + 2u) {
        old = Frame[pos + 1];
        if (old > Size - pos - 2u) break;
        if (Frame[pos] != 48 || old < 18u) continue;
        size = old < sizeof(body) ? 18u : (ULONG)sizeof(body);
        RtlCopyMemory(Frame + pos + 2, body, size);
        RtlMoveMemory(Frame + pos + 2 + size, Frame + pos + 2 + old, Size - pos - 2u - old);
        Frame[pos + 1] = (UCHAR)size;
        Size -= old - size;
    }
    return Size;
}

static BOOLEAN WifiNameIn(const CEN_SCAN_SSID *Names, ULONG Count, const UCHAR *Ssid, UCHAR Length) {
    ULONG i;
    for (i = 0; i < Count; ++i)
        if (Names[i].Length == Length && RtlCompareMemory(Names[i].Ssid, Ssid, Length) == Length) return TRUE;
    return FALSE;
}
static VOID WifiNameSet(CEN_SCAN_SSID *Name, const CEN_WIFI_BSS *B) {
    Name->Length = B->SsidLength; RtlCopyMemory(Name->Ssid, B->Ssid, B->SsidLength);
}
BOOLEAN WifiSaeOnlyBss(const CEN_WIFI_BSS *B) {
    return !B->Wpa2Ccmp && (B->Flags & (CEN_BSS_AKM_SAE | CEN_BSS_AKM_PSK256)) == CEN_BSS_AKM_SAE;
}
BOOLEAN WifiSaeOnlyName(const WIFI_DEVICE *W, const UCHAR *Ssid, UCHAR Length) {
    ULONG i;
    if (WifiNameIn(W->SaeJoined, min(W->SaeJoinedCount, CEN_SAE_JOINED_LIMIT), Ssid, Length) ||
        WifiNameIn(W->SaeOnly, W->SaeOnlyCount, Ssid, Length)) return TRUE;
    /* With SaeOnly full, at least as long as the last beacons are remembered. */
    for (i = 0; i < W->KnownCount; ++i)
        if (WifiSaeOnlyBss(&W->Known[i]) && W->Known[i].SsidLength == Length &&
            RtlCompareMemory(W->Known[i].Ssid, Ssid, Length) == Length) return TRUE;
    return FALSE;
}
VOID WifiSaeOnlyJoined(WIFI_DEVICE *W, const CEN_WIFI_BSS *B) {
    if (WifiNameIn(W->SaeJoined, min(W->SaeJoinedCount, CEN_SAE_JOINED_LIMIT), B->Ssid, B->SsidLength)) return;
    WifiNameSet(&W->SaeJoined[W->SaeJoinedCount++ % CEN_SAE_JOINED_LIMIT], B);
}

/* Parse only bounded beacon IEs, never the vendor frame-length field that
 * includes a stripped FCS on the measured firmware. */
static VOID WifiBeacon(WIFI_DEVICE *W, const UCHAR *Payload, ULONG Size) {
    CEN_WIFI_BSS bss; const UCHAR *frame, *ie; ULONG frameSize, pos, i;
    BOOLEAN psk = FALSE, ccmp = FALSE, rsn = FALSE, wpa = FALSE, named = FALSE, freqBandValid = FALSE;
    UCHAR akm = 0, phy = 0;
    USHORT freqMhz;
    CEN_SCAN_BSS *record; LARGE_INTEGER now;
    if (!WifiScanActive(W)) return;
    if (Size < 0x60 + 36 || Size - 0x60 > CEN_SCAN_FRAME_MAX) goto invalid;
    frame = Payload + 0x60; frameSize = Size - 0x60;
    if ((CenGet16(frame) & 0xff) != 0x80 && (CenGet16(frame) & 0xff) != 0x50) goto invalid;
    if ((CenGet16(frame) & 0xc700) || (frame[16] & 1)) goto invalid;
    RtlZeroMemory(&bss, sizeof(bss)); RtlCopyMemory(bss.Bssid, frame + 16, 6);
    bss.Rssi = (CHAR)Payload[0x16] > (CHAR)Payload[0x17] ? (CHAR)Payload[0x16] : (CHAR)Payload[0x17];
    /* Ring-4 96-byte RX metadata carries the exact center frequency in MHz at
     * Payload[0x12..0x13]. 6 GHz beacons omit IE 3/61 and reuse channel numbers
     * 1..233, so decoding band and channel here avoids 2.4/5/6 GHz collisions. */
    freqMhz = CenGet16(Payload + 0x12);
    if (freqMhz >= 2412u && freqMhz <= 2484u) {
        bss.Band = 0u;
        bss.Channel = (freqMhz == 2484u) ? 14u : (UCHAR)((freqMhz - 2407u) / 5u);
        freqBandValid = TRUE;
    } else if (freqMhz >= 5180u && freqMhz <= 5945u) {
        bss.Band = 1u;
        bss.Channel = (UCHAR)((freqMhz - 5000u) / 5u);
        freqBandValid = TRUE;
    } else if (freqMhz >= 5955u && freqMhz <= 7115u) {
        bss.Band = 2u;
        bss.Channel = (UCHAR)((freqMhz - 5950u) / 5u);
        freqBandValid = TRUE;
    }
    if (bss.Band == 2u && !W->Tune.FirmwareHandshake) return;
    for (pos = 36; pos + 2 <= frameSize;) {
        ULONG size = frame[pos + 1]; ie = frame + pos + 2;
        if (size > frameSize - pos - 2) goto invalid;
        if (frame[pos] == 48) rsn = TRUE;
        if (frame[pos] == 221 && size >= 4 && CenGet32(ie) == 0x01f25000u) wpa = TRUE;
        if (frame[pos] == 0 && size <= 32) {
            bss.SsidLength = (UCHAR)size; RtlCopyMemory(bss.Ssid, ie, size);
            for (i = 0; i < size; ++i) if (ie[i]) named = TRUE;
        } else if ((frame[pos] == 3 || frame[pos] == 61) && size && !freqBandValid) bss.Channel = ie[0];
        else if (frame[pos] == 45) phy |= CEN_BSS_PHY_HT;
        else if (frame[pos] == 191) phy |= CEN_BSS_PHY_VHT;
        else if (frame[pos] == 255 && size && ie[0] == 35) phy |= CEN_BSS_PHY_HE;
        else if (frame[pos] == 255 && size && ie[0] == 108) phy |= CEN_BSS_PHY_EHT;
        else if (frame[pos] == 201 && W->Tune.FirmwareHandshake && size >= 4u) {
            /* IEEE 802.11-2020 9.4.2.170 Reduced Neighbor Report (RNR): record
             * any advertised 6 GHz co-located AP channels (op classes 131..137)
             * so tri-band scans dwell full 105 ms on active 6 GHz channels
             * without blowing Windows' 4000 ms WDI_TASK_SCAN budget. */
            ULONG rp = 0;
            while (rp + 4u <= size) {
                USHORT hdr = CenGet16(ie + rp);
                ULONG cnt = ((hdr >> 4) & 0x0fu) + 1u;
                ULONG len = (hdr >> 8) & 0xffu;
                UCHAR opClass = ie[rp + 2u];
                UCHAR rch = ie[rp + 3u];
                ULONG step = 4u + cnt * len;
                if (step > size - rp) break;
                if (opClass >= 131u && opClass <= 137u && rch >= 1u && rch <= 233u) {
                    BOOLEAN seen = FALSE;
                    for (ULONG k = 0; k < W->Rnr6GhzCount; ++k)
                        if (W->Rnr6GhzChannels[k] == rch) { seen = TRUE; break; }
                    if (!seen && W->Rnr6GhzCount < RTL_NUMBER_OF(W->Rnr6GhzChannels))
                        W->Rnr6GhzChannels[W->Rnr6GhzCount++] = rch;
                }
                rp += step;
            }
        }
        else if (frame[pos] == 48 && size >= 8 && CenGet16(ie) == 1) {
            ULONG n, q = 8, grp = CenGet32(ie + 2); USHORT count = CenGet16(ie + 6);
            /* Group cipher CCMP-128 (or GCMP-128/256 on 6 GHz), then pairwise
             * and AKM lists. */
            if ((grp != 0x04ac0f00u && !(W->Tune.FirmwareHandshake && (grp == 0x08ac0f00u || grp == 0x09ac0f00u))) ||
                count > (size - q) / 4) goto next;
            for (n = 0; n < count; ++n, q += 4) {
                ULONG p = CenGet32(ie + q);
                if (p == 0x04ac0f00u || (W->Tune.FirmwareHandshake && (p == 0x08ac0f00u || p == 0x09ac0f00u)))
                    ccmp = TRUE;
            }
            if (size - q < 2) goto next;
            count = CenGet16(ie + q); q += 2;
            if (count > (size - q) / 4) goto next;
            for (n = 0; n < count; ++n, q += 4) {
                ULONG suite = CenGet32(ie + q);
                if (suite == 0x02ac0f00u) psk = TRUE;
                else if (suite == 0x01ac0f00u) akm |= CEN_BSS_AKM_8021X;
                else if (suite == 0x08ac0f00u) akm |= CEN_BSS_AKM_SAE;
                else if (suite == 0x06ac0f00u) akm |= CEN_BSS_AKM_PSK256;
            }
            if (size - q >= 2) bss.RsnCapabilities = CenGet16(ie + q);
        }
next:
        pos += size + 2;
    }
    if (pos != frameSize || !bss.Channel) goto invalid;
    if (!W->CountryPinned && frameSize > 36u) {
        char ieCountry[2];
        if (AppleWifiParseCountryIe(frame + 36u, frameSize - 36u, ieCountry))
            AppleWifiCountryVotesAdd(&W->CountryVotes, bss.Bssid, ieCountry);
    }
    if (!freqBandValid) bss.Band = bss.Channel <= 14 ? 0 : 1;
    bss.Wpa2Ccmp = psk && ccmp;
    /* VHT elements in a 2.4 GHz beacon are vendor extensions, not 11ac. */
    if (!bss.Band) phy &= (UCHAR)~CEN_BSS_PHY_VHT;
    bss.Flags = (UCHAR)((ccmp ? akm : 0u) | phy);
    /* Open only when nothing in the frame asks for protection: a WEP network
     * has the Privacy bit and neither element. */
    if (!(CenGet16(frame + 34) & 0x10u) && !rsn && !wpa) bss.Flags |= CEN_BSS_OPEN;
    /* Before the scan table, which may be full. */
    if (W->Tune.FirmwareHandshake && named && WifiSaeOnlyBss(&bss) && W->SaeOnlyCount < CEN_SAE_ONLY_LIMIT &&
        !WifiNameIn(W->SaeOnly, W->SaeOnlyCount, bss.Ssid, bss.SsidLength))
        WifiNameSet(&W->SaeOnly[W->SaeOnlyCount++], &bss);
    for (i = 0; i < W->Scan.Count; ++i)
        if (RtlCompareMemory(W->Scan.Entries[i].Bssid, bss.Bssid, 6) == 6) break;
    /* A hidden network names itself only in the probe response. Its next
     * beacon must not take that name away again within the same scan. */
    if (i < W->Scan.Count && !named && W->ScanState.Entries[i].ProbeResponse &&
        W->Scan.Entries[i].SsidLength && W->Scan.Entries[i].Ssid[0]) return;
    if (i == CEN_BSS_LIMIT) { ++W->ScanState.DroppedEntries; return; }
    W->Scan.Entries[i] = bss; if (i == W->Scan.Count) ++W->Scan.Count;
    record = &W->ScanState.Entries[i]; record->Bss = bss;
    record->MonotonicMs = CenNow(); KeQuerySystemTime(&now);
    record->SystemTime = (ULONGLONG)now.QuadPart;
    record->Revision = ++W->ScanState.Revision;
    record->FrameLength = frameSize;
    record->ProbeResponse = (CenGet16(frame) & 0xff) == 0x50;
    RtlCopyMemory(record->Frame, frame, frameSize);
    if (W->Tune.FirmwareHandshake &&
        (bss.Wpa2Ccmp ? (bss.RsnCapabilities & 0x40u) != 0
                      : (bss.Flags & (CEN_BSS_AKM_SAE | CEN_BSS_AKM_PSK256)) != 0))
        record->FrameLength = WifiPresentPsk(record->Frame, frameSize);
    for (i = 0; i < W->KnownCount; ++i)
        if (RtlCompareMemory(W->Known[i].Bssid, bss.Bssid, 6) == 6) break;
    if (i == CEN_BSS_LIMIT) i = W->ScanState.Revision % CEN_BSS_LIMIT;
    else if (i == W->KnownCount) ++W->KnownCount;
    if (i < W->KnownCount && !named && W->Known[i].SsidLength && W->Known[i].Ssid[0] &&
        RtlCompareMemory(W->Known[i].Bssid, bss.Bssid, 6) == 6) return;
    W->Known[i] = bss;
    return;
invalid:
    ++W->ScanState.InvalidFrames;
}

/* A pending keyless join is associated: open the gate to EAPOL here, in the
 * control drain, so a message 1 that the data drain reaches later in this same
 * poll pass is queued instead of dropped (control is drained before data).
 * RxHold keeps it from Windows until the association result is indicated. */
static VOID WifiPortAssociated(WIFI_DEVICE *W) {
    UINT64 now = CenNow();
    ULONG preRx = W->Gate.EapolRx, preLen = W->Gate.EapolRxLength;
    UINT64 preTime = W->Gate.FirstEapolRxTime;
    RtlZeroMemory(&W->Gate, FIELD_OFFSET(WIFI_PORT_DIAG, Associations));
    W->Gate.EapolRx = preRx; W->Gate.EapolRxLength = preLen;
    W->Gate.FirstEapolRxTime = preTime;
    W->Gate.AssocTime = now; ++W->Gate.Associations;
    W->Join.AssocTime = now;
    W->Connected = TRUE;
    InterlockedExchange(&W->RxHold, 1);
    InterlockedExchange(&W->Port, CenPortEapolOnly);
}
/* The action frame of this protocol At bytes into Payload, or NULL. */
static const UCHAR *WifiAwdlAction(const UCHAR *Payload, ULONG Size, ULONG At) {
    static const UCHAR marks[5] = {0x7f, 0x00, 0x17, 0xf2, 0x08};
    static const UCHAR none[6] = {0};
    const UCHAR *f;
    if (At > Size || Size - At < WIFI_AWDL_ACTION) return NULL;
    f = Payload + At;
    if ((f[0] & 0xfcu) != 0xd0u || !RtlEqualMemory(f + 24, marks, sizeof(marks))) return NULL;
    return (f[10] & 1u) || RtlEqualMemory(f + 10, none, 6) ? NULL : f;
}
/* A management frame of the second interface, only counted: this Mac's own come
 * back too, and whoever reads them must drop those first. Payload starts with a
 * header that names its length in bytes 2 and 3; 96 bytes when that leads nowhere.
 * Noted without the address: size, kind << 16, and << 24: 1 readable, 2 from the
 * interface's address, 4 from the station's, 8 not where the header says. The kind
 * of an unreadable one is the first byte behind the header, 0xff without one. */
static VOID WifiAwdlFrame(WIFI_DEVICE *W, const UCHAR *Payload, ULONG Size) {
    ULONG at = Size >= 4 ? CenGet16(Payload + 2) : Size, flags = 0, kind, foreign = 0;
    const UCHAR *f = WifiAwdlAction(Payload, Size, at);
    kind = at < Size ? Payload[at] : 0xffu;
    if (!f && (f = WifiAwdlAction(Payload, Size, WIFI_AWDL_HEADER)) != NULL) flags = 8;
    ++W->AwdlFrames;
    if (f) {
        kind = f[30]; flags |= 1;
        if (RtlEqualMemory(f + 10, W->Awdl.Address, 6)) flags |= 2;
        if (RtlEqualMemory(f + 10, W->Address, 6)) flags |= 4;
        if (flags & 6) ++W->AwdlOwn;
        else { ++W->AwdlForeign; foreign = 1; }
    }
    if (W->AwdlNoted[foreign] < WIFI_AWDL_NOTES)
        W->AwdlNotes[foreign][W->AwdlNoted[foreign]++] = Size | (kind << 16) | (flags << 24);
}
static NTSTATUS WifiControlDrain(WIFI_DEVICE *W) {
    USHORT ring, vector; BOOLEAN posted = FALSE;
    for (ring = 2; ring <= 4; ++ring) {
        ULONG budget = ControlSlots[ring] - 1;
        while (budget--) {
            USHORT slot = W->RxNext[ring], length, status;
            UCHAR *d = W->Bus.Window.Va + ControlTr(ring) + slot * 16;
            UCHAR *p = W->Bus.Window.Va + ControlBuffers[ring] + slot * 2048;
            ULONG command;
            if (!(*(volatile UCHAR *)(d + 15) & 4)) break;
            KeMemoryBarrier(); length = CenGet16(p + 0x10);
            /* Linux refills a malformed control reply and continues. */
            if (length < 24 || length > 2048) { InterlockedIncrement((volatile LONG *)&W->RxDropped); goto refill; }
            command = CenGet32(p + 0x14) & ~(1u << 30); status = CenGet16(p + 0xe);
            /* Same numbers, another interface: not the station's link, scan or
             * join. Replies are matched by command and sequence instead. */
            if (p[0xd] == WIFI_IF_AWDL && (ring == 4 || (command & 0x80000000u))) {
                if (ring == 4) WifiAwdlFrame(W, p + 24, length - 24);
                else if (command == 0x8000001cu) { ++W->AwdlSyncs; if (length > 28) W->AwdlSync = p[28]; }
                else if (command == 0x8000001du) ++W->AwdlElections;
                else if (command == 0x8000002cu) ++W->AwdlPeerEvents;
                else ++W->AwdlOtherEvents;
                goto refill;
            }
            if (ring != 4) {
                ULONG e = W->EventNext++ % RTL_NUMBER_OF(W->Events);
                W->Events[e].Command = command; W->Events[e].Status = status;
                W->Events[e].Size = length; W->Events[e].Time = (ULONG)CenNow();
            }
            if (ring == 4) WifiBeacon(W, p + 24, length - 24);
            else if (command & 0x80000000u) {
                switch (command) {
                case 0x80000030: ++W->ChannelsSeen; break;
                case 0x80000005:
                    ++W->ScansDone;
                    if (WifiScanActive(W) && status) W->ScanState.TerminalStatus = status;
                    break;
                case 0x80000000:
                    W->ConnectDone = TRUE; W->ConnectStatus = status;
                    /* A failing connect-complete ends the association even after
                     * the gate opened; WifiCxTick then indicates disassociation. */
                    if (status && W->Port != CenPortClosed) {
                        if (W->Connected) WifiLink(W, FALSE);
                        WifiPortClose(W);
                    } else if (!status && W->JoinPending && W->Port == CenPortClosed) {
                        WifiPortAssociated(W); /* status 0 without an association event */
                    }
                    break;
                case 0x80000001:
                    if (W->JoinPending && W->AssociationEvents - W->Join.AssocBase < RTL_NUMBER_OF(W->Join.AssocStatus))
                        W->Join.AssocStatus[W->AssociationEvents - W->Join.AssocBase] = status;
                    W->AssociationStatus = status; ++W->AssociationEvents;
                    W->AssociationTime = CenNow();
                    /* A nonzero status is interim; the join keeps waiting. So
                     * does a firmware-run handshake, which only starts here and
                     * ends with a status-0 connect-complete. */
                    if (!status && W->JoinPending && !W->JoinKeyed && W->Port == CenPortClosed) WifiPortAssociated(W);
                    break;
                case 0x80000003: case 0x80000004:
                    /* Linux disconnect_reason_decode(): the first payload byte of
                     * a full-size event is the peer's reason, 0 = local. */
                    W->DisconnectReason = command == 0x80000003u && length >= 31 ? p[24] : 0;
                    W->DisconnectLocal = command == 0x80000003u && length >= 31 && !p[24];
                    ++W->DisconnectEvents;
                    W->DisconnectDone = TRUE; W->UsedSession = FALSE; WifiLink(W, FALSE);
                    WifiPortClose(W); break;
                default: break;
                }
            } else {
                W->ReplyValid = TRUE; W->ReplySequence = CenGet16(p + 0x12);
                W->ReplyCommand = command; W->ReplyStatus = status;
                /* WifiCommandRun capture: keep this one reply's payload (status
                 * and statistics only; no command that carries keys arms it). */
                if (W->CaptureArmed && command == W->CaptureCommand && W->ReplySequence == W->CaptureSequence) {
                    ULONG n = (ULONG)length - 24u;
                    if (n > sizeof(W->Capture)) n = sizeof(W->Capture);
                    RtlCopyMemory(W->Capture, p + 24, n);
                    W->CaptureLength = n; W->CaptureArmed = FALSE;
                }
                /* Preserve the expected scan ACK across unrelated replies in
                 * this drain. A failing duplicate cannot erase an error. */
                CEN_SCAN_STATE *s = &W->ScanState;
                if (((s->Phase == CenScanStartAck && command == 65551) ||
                     (s->Phase == CenScanStopAck && command == 65537)) &&
                    W->ReplySequence == s->Sequence) {
                    s->AckValid = TRUE;
                    if (status) s->AckStatus = status;
                }
            }
refill:
            W->RxNext[ring] = (USHORT)((slot + 1) % ControlSlots[ring]);
            WifiPostControl(W, ring, W->RxPost[ring]);
            W->RxPost[ring] = (USHORT)((W->RxPost[ring] + 1) % ControlSlots[ring]);
            CenPublish(&W->Bus, 3, ring, W->RxPost[ring]); posted = TRUE;
        }
    }
    /* Linux completions() acknowledges main CR vector 0 and control vectors
     * 1-4 on every drain: index[2][v] = index[0][v]. */
    CenPublish(&W->Bus, 2, 0, CenIndex(&W->Bus, 0, 0));
    for (vector = 1; vector <= 4; ++vector) {
        USHORT head = CenIndex(&W->Bus, 0, vector);
        if (head >= 1024) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        CenPublish(&W->Bus, 2, vector, head);
    }
    /* Linux rings the control doorbell only after reposting a control RX
     * slot; the firmware's Alpha doorbells are rate-limited. */
    if (posted) CenDoorbell(&W->Bus, 0x1004, 1);
    return STATUS_SUCCESS;
}
static NTSTATUS WifiCommandStartOn(WIFI_DEVICE *W, UCHAR Interface, ULONG Id, const VOID *Payload, USHORT Size,
                                   USHORT *Sequence) {
    USHORT slot = W->CommandHead, next = (USHORT)((slot + 1) % 64), sequence;
    UCHAR *p, *d;
    if (Size > 2024 || (Size && !Payload)) return STATUS_INVALID_PARAMETER;
    if (CenIndex(&W->Bus, 1, 1) >= 64) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    if (next == CenIndex(&W->Bus, 1, 1)) return STATUS_DEVICE_BUSY;
    sequence = ++W->Sequence;
    p = W->Bus.Window.Va + ControlBuffers[1] + slot * 2048;
    d = W->Bus.Window.Va + ControlTr(1) + slot * 16;
    RtlZeroMemory(p, 2048); RtlZeroMemory(d, 16);
    p[0xd] = Interface;
    CenPut16(p + 0x10, (USHORT)(Size + 24)); CenPut16(p + 0x12, sequence); CenPut32(p + 0x14, Id);
    if (Size) RtlCopyMemory(p + 24, Payload, Size);
    CenPut32(d, 1u | ((Size + 24u) << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + ControlBuffers[1] + slot * 2048);
    CenPut16(d + 12, (USHORT)(slot + 1));
    W->ReplyValid = FALSE; W->CommandHead = next;
    CenPublish(&W->Bus, 3, 1, next); CenDoorbell(&W->Bus, 0x1004, 1);
    *Sequence = sequence;
    return STATUS_SUCCESS;
}
static NTSTATUS WifiCommandStart(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, USHORT Size, USHORT *Sequence) {
    return WifiCommandStartOn(W, 0, Id, Payload, Size, Sequence);
}
VOID WifiCommandScrub(WIFI_DEVICE *W) {
    if (W->Bus.Window.Va) RtlSecureZeroMemory(W->Bus.Window.Va + ControlBuffers[1], ControlSlots[1] * 2048u);
}
/* Probe is set only for a read-only command that carries no payload the
 * session depends on (WifiPrivacyProbe): if the firmware fetched the command
 * and never answered, that is STATUS_IO_TIMEOUT without a session fault, so an
 * opcode this firmware ignores cannot take the session down. A late reply is
 * harmless: replies are matched by command and sequence. */
static NTSTATUS WifiCommandRunOn(WIFI_DEVICE *W, UCHAR Interface, ULONG Id, const VOID *Payload, USHORT Size,
                                 BOOLEAN Probe, BOOLEAN Capture) {
    USHORT sequence; NTSTATUS status; UINT64 deadline;
    W->CaptureArmed = FALSE; W->CaptureLength = 0;
    status = WifiCommandStartOn(W, Interface, Id, Payload, Size, &sequence);
    if (!NT_SUCCESS(status)) return status;
    /* Replies are drained only by WifiPoll below, under this same lock, so
     * arming after the doorbell cannot miss the reply. */
    if (Capture) { W->CaptureCommand = Id; W->CaptureSequence = sequence; W->CaptureArmed = TRUE; }
    deadline = CenNow() + 1500;
    do {
        if (!CenHealthy(&W->Bus)) { W->CaptureArmed = FALSE; return W->Bus.LastError; }
        status = WifiPoll(W); if (!NT_SUCCESS(status)) { W->CaptureArmed = FALSE; return status; }
        if (W->ReplyValid && W->ReplyCommand == Id && W->ReplySequence == sequence) {
            W->CaptureArmed = FALSE;
            return W->ReplyStatus ? STATUS_DEVICE_PROTOCOL_ERROR : STATUS_SUCCESS;
        }
        CenDelay(1);
    } while (CenNow() < deadline);
    W->CaptureArmed = FALSE;
    if (Probe && CenHealthy(&W->Bus) && CenIndex(&W->Bus, 1, 1) == W->CommandHead) return STATUS_IO_TIMEOUT;
    /* An ambiguous timeout poisons this session; no slot or credential buffer
     * may be reused until the platform owner has stopped DMA. */
    return CenFault(&W->Bus, STATUS_IO_TIMEOUT);
}
static NTSTATUS WifiCommandRun(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, USHORT Size, BOOLEAN Probe,
                               BOOLEAN Capture) {
    return WifiCommandRunOn(W, 0, Id, Payload, Size, Probe, Capture);
}
static NTSTATUS WifiCommandWait(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, USHORT Size, BOOLEAN Probe) {
    return WifiCommandRun(W, Id, Payload, Size, Probe, FALSE);
}
static NTSTATUS WifiCommand(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, USHORT Size) {
    return WifiCommandWait(W, Id, Payload, Size, FALSE);
}

VOID WifiDataDoorbell(WIFI_DEVICE *W, ULONG Which, BOOLEAN Force) {
    /* The 100 ns clock is read only when coalescing is configured: the default
     * path is exactly the previous build's immediate doorbell. */
    ULONG64 now = W->Tune.DoorbellMinUs ? KeQueryInterruptTime() : 0;
    Which &= 1u;
    if (Force || !W->Tune.DoorbellMinUs || now - W->DoorbellLast[Which] >= (ULONG64)W->Tune.DoorbellMinUs * 10u) {
        CenDoorbell(&W->Bus, Which ? 0x1050u : 0x1030u, 1);
        W->DoorbellLast[Which] = now; W->DoorbellPending[Which] = FALSE; ++W->DoorbellsRung;
    } else {
        W->DoorbellPending[Which] = TRUE; ++W->DoorbellsDeferred;
    }
}
/* DataLock held: ring every deferred data doorbell now. The data timer calls
 * this on each pass, so a deferred doorbell waits at most one timer period. */
VOID WifiDataDoorbellFlush(WIFI_DEVICE *W) {
    ULONG i;
    for (i = 0; i < 2; ++i)
        if (W->DoorbellPending[i] && !W->Bus.Faulted) WifiDataDoorbell(W, i, TRUE);
}
/* DataLock held: ring any deferred data doorbell whose DoorbellMinUs interval
 * has elapsed, preserving true rate-limiting from the 250 us DataTimer. */
VOID WifiDataDoorbellFlushDue(WIFI_DEVICE *W) {
    ULONG i;
    for (i = 0; i < 2; ++i)
        if (W->DoorbellPending[i] && !W->Bus.Faulted) WifiDataDoorbell(W, i, FALSE);
}
BOOLEAN WifiRxLocate(const WIFI_DEVICE *W, const UCHAR *Packet, ULONG Length, ULONG Footer,
                     ULONG *Offset, ULONG *Size) {
    ULONG padding = (Footer >> 12) & 15u;
    if (Length > 4096u || Length < padding + 14u) return FALSE;
    *Size = Length - padding;
    if (!(Footer & (1u << 24))) { *Offset = padding; return TRUE; }
    if (!W->Tune.RxExtendedPrefix) return FALSE;
    *Offset = CenGet16(Packet + 2);
    return *Offset <= 4096u && *Size <= 4096u - *Offset;
}
BOOLEAN WifiDataHasRx(WIFI_DEVICE *W) {
    return W->DataReady && !W->Bus.Faulted && W->Bus.Context.Va &&
        CenRawIndex(&W->Bus, 0, 207) != CenRawIndex(&W->Bus, 2, 207);
}
BOOLEAN WifiDataHasTxDone(WIFI_DEVICE *W) {
    return (W->NormalTxOpened || W->EapolTxOutstanding) && !W->Bus.Faulted && W->Bus.Context.Va &&
        CenRawIndex(&W->Bus, 0, 192) != CenRawIndex(&W->Bus, 2, 192);
}
/* When the controlled port is Open with RxActive and RxHold clear,
 * WifiAdvanceRx drains CR207 directly into NetRxQueue (single copy, no 64-slot
 * FIFO bottleneck). Otherwise (pre-key EAPOL, RxHold, closed port, or stopped
 * RX queue), WifiDataDrain takes it into W->Rx / gate counters. */
BOOLEAN WifiDataPollOwnsRx(WIFI_DEVICE *W) { return W->Port != CenPortOpen || W->RxHold || !W->RxActive; }
/* What WifiControlDrain would take: the done flag of the next slot. */
BOOLEAN WifiControlPending(WIFI_DEVICE *W) {
    USHORT ring;
    if (W->Bus.Faulted || !W->Bus.Window.Va) return FALSE;
    for (ring = 2; ring <= 4; ++ring)
        if (*(volatile UCHAR *)(W->Bus.Window.Va + ControlTr(ring) + W->RxNext[ring] * 16 + 15) & 4) return TRUE;
    return FALSE;
}
/* Must be called with W->DataLock held (DISPATCH_LEVEL-safe). */
NTSTATUS WifiDataTxCompleteLocked(WIFI_DEVICE *W, BOOLEAN *Doorbell) {
    USHORT head, tail;
    ULONG budget;
    BOOLEAN completed = FALSE;
    if (!W->NormalTxOpened && !W->EapolTxOutstanding) return STATUS_SUCCESS;
    head = CenIndex(&W->Bus, 0, 192); tail = CenIndex(&W->Bus, 2, 192);
    if (head >= 2048 || tail >= 2048) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    budget = 512;
    while (tail != head && budget--) {
        UCHAR *d = W->Bus.Window.Va + WIFI_CR192 + tail * 32;
        USHORT ring = (USHORT)(CenGet32(d) >> 16);
        if (ring == 25 || ring == 24) {
            BOOLEAN eapol = ring == 24;
            BOOLEAN *busy = eapol ? W->EapolTxBusy : W->TxBusy;
            ULONG slots = eapol ? WIFI_EAPOL_SLOTS : WIFI_TX_SLOTS;
            USHORT cookie = CenGet16(d + 4), wireCount = CenGet16(d + 9), count;
            UCHAR flags = d[1];
            BOOLEAN counted = ((flags & 1u) != 0u) || ((flags & 0x0eu) == 8u);
            ULONG first, i;
            /* Linux t6050 data_tx_completion_span: counted completions carry an
             * explicit count; uncounted ones carry wire_count == 0 for 1 frame. */
            if (!cookie || cookie > slots || (counted != (wireCount != 0u)) || wireCount >= slots) {
                if (eapol) ++W->Gate.EapolTxBad;
                else {
                    ++W->TxFailed;
                    ++W->TxFlagsHist[3];
                    W->TxLastBad[0] = CenGet32(d);
                    W->TxLastBad[1] = CenGet32(d + 4);
                    W->TxLastBad[2] = CenGet32(d + 8);
                    W->TxLastBad[3] = CenGet32(d + 12);
                }
                goto bad;
            }
            count = counted ? wireCount : 1u;
            first = (cookie + slots - count) % slots;
            for (i = 0; i < count; ++i) if (!busy[(first + i) % slots]) break;
            if (i != count) {
                if (eapol) ++W->Gate.EapolTxBad;
                else {
                    ++W->TxFailed;
                    ++W->TxFlagsHist[3];
                    W->TxLastBad[0] = CenGet32(d);
                    W->TxLastBad[1] = CenGet32(d + 4);
                    W->TxLastBad[2] = CenGet32(d + 8);
                    W->TxLastBad[3] = CenGet32(d + 12);
                }
                goto bad;
            }
            if (eapol) {
                if (!W->Gate.FirstEapolTxDoneTime) W->Gate.FirstEapolTxDoneTime = CenNow();
                W->Gate.EapolTxStatus = d[12];
                for (i = 0; i < count; ++i) {
                    busy[(first + i) % slots] = FALSE; --W->EapolTxOutstanding; ++W->Gate.EapolTxCompleted;
                    if (d[12] != 0 && d[12] != 0x83) ++W->Gate.EapolTxFailed;
                }
            } else {
                if (!W->FirstTxDoneTime) { W->FirstTxDoneTime = CenNow(); W->FirstTxStatus = d[12]; }
                if (flags & 1u) ++W->TxFlagsHist[0];
                else if ((flags & 0x0eu) == 8u) ++W->TxFlagsHist[1];
                else ++W->TxFlagsHist[2];
                if (count > 1u) ++W->TxCoalesced;
                if (count > W->TxMaxCompCount) W->TxMaxCompCount = count;
                if (d[12] == 0u) W->TxSt0 += count;
                else if (d[12] == 0x83u) W->TxSt83 += count;
                else { W->TxStOther += count; W->TxLastOtherSt = d[12]; }
                for (i = 0; i < count; ++i) {
                    busy[(first + i) % slots] = FALSE; ++W->TxCompleted;
                    if (d[12] != 0 && d[12] != 0x83) ++W->TxFailed;
                }
            }
        } /* Linux advances past completions for other rings. */
        goto next;
bad:
        ++W->TxBadSkipped;
next:
        tail = (USHORT)((tail + 1) % 2048); completed = TRUE;
    }
    if (completed) {
        CenPublish(&W->Bus, 2, 192, tail); *Doorbell = TRUE;
        (void)InterlockedCompareExchange(&W->TxBlocked, WIFI_TX_ROOM, WIFI_TX_FULL);
    }
    return STATUS_SUCCESS;
}
BOOLEAN WifiDataTxComplete(WIFI_DEVICE *W) {
    KIRQL irql;
    BOOLEAN doorbell = FALSE;
    if (!W->DataReady || W->Bus.Faulted) return FALSE;
    WifiDataLockAcquire(W, &irql);
    if (W->DataReady && !W->Bus.Faulted) {
        (VOID)WifiDataTxCompleteLocked(W, &doorbell);
        if (doorbell) WifiDataDoorbell(W, 0, FALSE);
    }
    WifiDataLockRelease(W, irql);
    return doorbell;
}
/* Head and tail of ring 18 (210), 78 (194) or 79 (195). FALSE: one of them is
 * outside the ring. Nothing the station does depends on these rings, so that is
 * no fault: the ring is left alone for as long as it lasts. */
static BOOLEAN WifiAwdlIndices(WIFI_DEVICE *W, USHORT Vector, USHORT *Head, USHORT *Tail) {
    USHORT slots = Vector == 210 ? (USHORT)WifiRxSlots(W) : (USHORT)WIFI_AWDL_SLOTS;
    *Head = CenRawIndex(&W->Bus, 0, Vector); *Tail = CenRawIndex(&W->Bus, 2, Vector);
    return *Head < slots && *Tail < slots;
}
BOOLEAN WifiDataHasAwdl(WIFI_DEVICE *W) {
    USHORT h, t;
    if (!W->DataReady || !W->AwdlRings || W->Bus.Faulted || !W->Bus.Context.Va) return FALSE;
    return (WifiAwdlIndices(W, 210, &h, &t) && h != t) ||
           (WifiAwdlIndices(W, 194, &h, &t) && h != t) ||
           (WifiAwdlIndices(W, 195, &h, &t) && h != t);
}
/* DataLock held. Nothing uses the second interface yet, so its rings are only
 * emptied: the buffers of ring 18 go back to TR12, which the station shares. */
static NTSTATUS WifiAwdlDrain(WIFI_DEVICE *W) {
    USHORT ring, head, tail, slots = (USHORT)WifiRxSlots(W), post = CenIndex(&W->Bus, 3, 12);
    BOOLEAN posted = FALSE, taken = FALSE;
    if (post >= slots) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR); /* the station's own ring */
    if (!WifiAwdlIndices(W, 210, &head, &tail)) { ++W->AwdlBadIndex; head = tail; }
    while (tail != head) {
        const UCHAR *d = W->Bus.Window.Va + WIFI_CR210 + tail * 32;
        USHORT cookie = CenGet16(d + 4), next = (USHORT)((post + 1u) % slots);
        BOOLEAN known = (CenGet32(d) >> 16) == 12 && cookie && cookie < slots;
        if (known) {
            if (next == CenIndex(&W->Bus, 1, 12)) break; /* the firmware still owns that place */
            WifiDataPostRxSlot(W, post, cookie); post = next; posted = TRUE;
        }
        if (!known || CenGet16(d + 6) > 4096 || CenGet32(d + 8)) ++W->AwdlRxBad; else ++W->AwdlRx;
        tail = (USHORT)((tail + 1u) % slots); taken = TRUE;
    }
    if (taken) CenPublish(&W->Bus, 2, 210, tail);
    if (posted) CenPublish(&W->Bus, 3, 12, post);
    if (taken) WifiDataDoorbell(W, 1, TRUE);
    for (ring = 194; ring <= 195; ++ring) {
        if (!WifiAwdlIndices(W, ring, &head, &tail)) { ++W->AwdlBadIndex; continue; }
        if (head == tail) continue;
        *(ring == 194 ? &W->AwdlTxDone : &W->AwdlEvents) += (head + WIFI_AWDL_SLOTS - tail) % WIFI_AWDL_SLOTS;
        CenPublish(&W->Bus, 2, ring, head);
    }
    return STATUS_SUCCESS;
}
static NTSTATUS WifiDataDrain(WIFI_DEVICE *W) {
    USHORT head, tail, post, post25, slots; ULONG budget, processed = 0;
    BOOLEAN txDoorbell = FALSE, txPosted = FALSE, eapolPosted = FALSE;
    NTSTATUS status = STATUS_SUCCESS;
    KIRQL irql;
    if (!W->DataReady) return STATUS_SUCCESS;
    WifiDataLockAcquire(W, &irql);
    if (!W->DataReady || W->Bus.Faulted) {
        status = W->Bus.Faulted ? W->Bus.LastError : STATUS_SUCCESS;
        goto out;
    }
    WifiDataDoorbellFlush(W);
    slots = (USHORT)WifiRxSlots(W);
    if (W->AwdlRings) {
        status = WifiAwdlDrain(W);
        if (!NT_SUCCESS(status)) goto out;
    }
    if (WifiDataPollOwnsRx(W)) {
        head = CenIndex(&W->Bus, 0, 207); tail = CenIndex(&W->Bus, 2, 207); post = CenIndex(&W->Bus, 3, 12);
        if (head >= slots || tail >= slots || post >= slots) {
            status = CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            goto out;
        }
        WifiRxFill(W, head, tail);
        budget = slots - 1u;
        while (tail != head && budget--) {
            UCHAR *d = W->Bus.Window.Va + WIFI_CR207 + tail * 32;
            USHORT cookie = CenGet16(d + 4), length = CenGet16(d + 6);
            USHORT next = (USHORT)((post + 1u) % slots);
            ULONG footer = CenGet32(d + 12), padding = (footer >> 12) & 15, offset = 0, size = 0;
            UCHAR *packet;
            if ((CenGet32(d) >> 16) != 12 || !cookie || cookie >= slots || length > 4096 || CenGet32(d + 8)) {
                InterlockedIncrement((volatile LONG *)&W->RxDropped); ++W->RxBad; /* Linux data_rx_bad */
                if (!W->Tune.RxBadSkip) break;
                /* Linux: return a known buffer to TR12 and move past the entry. */
                if ((CenGet32(d) >> 16) == 12 && cookie && cookie < slots) {
                    if (next == CenIndex(&W->Bus, 1, 12)) break;
                    WifiDataPostRxSlot(W, post, cookie); post = next;
                }
                ++W->RxBadSkipped; tail = (USHORT)((tail + 1u) % slots); ++processed;
                continue;
            }
            if (next == CenIndex(&W->Bus, 1, 12)) break;
            if (WIFI_RX_INTERFACE(footer) == WIFI_IF_AWDL) goto repost; /* only the buffer is shared */
            if (!W->RxCompletions++) W->FirstRxTime = CenNow();
            W->LastRxTime = CenNow();
            packet = W->Bus.Window.Va + WifiRxData(W) + (ULONG)(cookie - 1u) * 4096u;
            if (WifiRxLocate(W, packet, length, footer, &offset, &size)) {
                LONG port = W->Port;
                BOOLEAN eapol = WifiIsEapol(packet + offset, size), queued = FALSE;
                if (footer & (1u << 24)) ++W->RxPrefixFrames;
                if (port == CenPortClosed && !(W->JoinPending && eapol)) { if (eapol) ++W->Gate.EapolRxClosed; }
                else if (port == CenPortEapolOnly && (!eapol || W->LocalEapol.Active)) ++W->Gate.GateRxDropped;
                else if (CenFifoPush(&W->Rx, packet + offset, size)) { /* Queued for NetAdapterCx. */
                    queued = TRUE;
                    if (eapol) {
                        if (!W->Gate.EapolRx++) W->Gate.FirstEapolRxTime = CenNow();
                        W->Gate.EapolRxLength = size;
                    }
                } else if (eapol) ++W->Gate.EapolRxFull;
                if (!queued) InterlockedIncrement((volatile LONG *)&W->RxDropped);
            } else {
                /* Footer bit 24 frames that were not decoded are dropped with a reason. */
                if ((footer & (1u << 24)) && length >= padding + 14) {
                    if (WifiIsEapol(packet + padding, length - padding)) ++W->Gate.EapolRxFooter;
                    else ++W->Gate.OtherRxFooter;
                }
                InterlockedIncrement((volatile LONG *)&W->RxDropped);
            }
repost:
            WifiDataPostRxSlot(W, post, cookie); post = next; tail = (USHORT)((tail + 1u) % slots); ++processed;
        }
        /* Linux drain_data_rx writes the indices and rings 0x1050 only when it
         * consumed completions; never on idle polls. */
        if (processed) {
            CenPublish(&W->Bus, 2, 207, tail); CenPublish(&W->Bus, 3, 12, post);
            WifiDataDoorbell(W, 1, TRUE);
        }
    }
    status = WifiDataTxCompleteLocked(W, &txDoorbell);
    if (!NT_SUCCESS(status)) goto out;
    if (W->Port == CenPortClosed || W->Stopping || !W->TxActive) {
        if (txDoorbell) WifiDataDoorbell(W, 0, TRUE);
        goto out;
    }
    /* The transmit FIFO carries pre-key EAPOL (M2/M4 -> TR24) and any fallback
     * frames. Steady-state Open data posts directly to TR25 in WifiAdvanceTx. */
    post = CenIndex(&W->Bus, 3, 24); post25 = W->NormalTxOpened ? CenIndex(&W->Bus, 3, 25) : 0;
    if (post >= WIFI_EAPOL_SLOTS || post25 >= WIFI_TX_SLOTS) {
        status = CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        goto out;
    }
    budget = WIFI_TX_SLOTS - 1u;
    while (budget--) {
        BOOLEAN eapol;
        if (!CenFifoPeek(&W->Tx, &W->Scratch)) break;
        if (W->Scratch.Length < 14 || W->Scratch.Length > 2048) {
            CenFifoPop(&W->Tx); ++W->TxFailed; continue;
        }
        eapol = WifiIsEapol(W->Scratch.Bytes, W->Scratch.Length);
        if (eapol && W->LocalEapol.Active && W->Port == CenPortEapolOnly) {
            WifiLocalEapolOnTx(W, W->Scratch.Bytes, W->Scratch.Length);
            CenFifoPop(&W->Tx);
            continue;
        }
        if (eapol && !(W->Port == CenPortOpen && W->NormalTxOpened)) {
            USHORT next = (USHORT)((post + 1u) % WIFI_EAPOL_SLOTS), consumed = CenIndex(&W->Bus, 1, 24);
            ULONG offset = WIFI_EAPOL_DATA + (ULONG)post * 2048u;
            UCHAR *d = W->Bus.Window.Va + WIFI_TR24 + (ULONG)post * 32u;
            if (consumed >= WIFI_EAPOL_SLOTS) { status = CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR); goto out; }
            if (W->EapolTxBusy[post] || next == consumed) break;
            RtlCopyMemory(W->Bus.Window.Va + offset, W->Scratch.Bytes, W->Scratch.Length);
            RtlZeroMemory(d, 32); CenPut32(d, 3u | (W->Scratch.Length << 8));
            CenPut64(d + 4, W->Bus.Window.DeviceAddress + offset); CenPut16(d + 12, (USHORT)(post + 1u));
            CenPut64(d + 16, (6ULL << 27) | (4ULL << 15)); CenPut64(d + 24, 2000000);
            W->EapolTxBusy[post] = TRUE; W->EapolTxLength[post] = (USHORT)W->Scratch.Length;
            ++W->EapolTxOutstanding; ++W->Gate.EapolTxPosted; W->Gate.EapolTxLength = W->Scratch.Length;
            CenFifoPop(&W->Tx); post = next; eapolPosted = TRUE;
        } else if (W->Port == CenPortOpen && W->NormalTxOpened) {
            USHORT next = (USHORT)((post25 + 1u) % WIFI_TX_SLOTS), consumed = CenIndex(&W->Bus, 1, 25);
            ULONG offset = WIFI_TX_DATA + (ULONG)post25 * 2048u;
            UCHAR *d = W->Bus.Window.Va + WIFI_TR25 + (ULONG)post25 * 32u;
            if (consumed >= WIFI_TX_SLOTS) { status = CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR); goto out; }
            if (W->TxBusy[post25] || next == consumed) break;
            RtlCopyMemory(W->Bus.Window.Va + offset, W->Scratch.Bytes, W->Scratch.Length);
            RtlZeroMemory(d, 32); CenPut32(d, 3u | (W->Scratch.Length << 8));
            CenPut64(d + 4, W->Bus.Window.DeviceAddress + offset); CenPut16(d + 12, (USHORT)(post25 + 1u));
            CenPut64(d + 16, ((ULONG64)(W->TxTid & 7u) << 27) | (W->TxMetaFlags & ~(7ULL << 27))); CenPut64(d + 24, 2000000);
            W->TxBusy[post25] = TRUE; W->TxLength[post25] = (USHORT)W->Scratch.Length;
            if (!W->FirstTxTime) W->FirstTxTime = CenNow();
            ++W->TxSubmitted; CenFifoPop(&W->Tx); post25 = next; txPosted = TRUE;
        } else {
            /* Accepted while Open, then the gate closed under it (the close
             * clears the FIFO, so only a racing push lands here). */
            CenFifoPop(&W->Tx); ++W->Gate.TxStale;
        }
    }
    if (eapolPosted) { CenPublish(&W->Bus, 3, 24, post); txDoorbell = TRUE; }
    if (txPosted) { CenPublish(&W->Bus, 3, 25, post25); txDoorbell = TRUE; }
    /* One TX doorbell per pass, only when TX was posted or completed (Linux);
     * TR24 and TR25 share the ringdb-data-tx doorbell. */
    if (txDoorbell) WifiDataDoorbell(W, 0, TRUE);
out:
    WifiDataLockRelease(W, irql);
    return status;
}
NTSTATUS WifiPoll(WIFI_DEVICE *W) {
    NTSTATUS status;
    if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
    status = WifiControlDrain(W);
    return NT_SUCCESS(status) ? WifiDataDrain(W) : status;
}

/* On the second interface 1, 2 and 3 set its address, start and stop it; 8 (its
 * start values) and 12 (parameters of its running) exist only there. */
#define CEN_CMD_AWDL_ADDRESS 1u
#define CEN_CMD_AWDL_START 2u
#define CEN_CMD_AWDL_STOP 3u
#define CEN_CMD_AWDL_DEFAULTS 8u
#define CEN_CMD_AWDL_SET 12u
#define CEN_CMD_SET_COUNTRY 9u
#define CEN_CMD_GET_COUNTRY 10u
#define CEN_CMD_GET_CHANNEL_LIST 19u
#define CEN_CMD_GET_PRIVACY_CONFIG 0x00000031u
#define CEN_CMD_GET_PRIVACY_CONFIG_GROUP7 0x00070031u
#define CEN_CMD_RX_CLASSIFIER_MGMT 0x00000033u
#define CEN_CMD_SET_MASTER_KEY 0x00030000u
/* From the Linux reference (centauri_wifi.c), all read-only or link policy:
 * 20 interface/link status (TLV 268: RSSI, center channel, band, width/primary),
 * 0x20016 firmware roam and background scans off (sent after every join),
 * 0xb0001 statistics (bit 1 + TLV 363 scope 2: chip station counters 0xf901). */
#define CEN_CMD_LINK_STATUS 0x00000014u
#define CEN_CMD_ROAM_SCAN_OFF 0x00020016u
#define CEN_CMD_STATISTICS 0x000b0001u

VOID WifiScanRefreshChannels(WIFI_DEVICE *W) {
    const char *alpha2 = W->CountryValid ? (const char *)W->Country : NULL;
    ULONG n = (ULONG)AppleWifiCountryBuildBandPlan(
        alpha2, 0, W->ScanChannels, APPLE_WIFI_MAX_SCAN_CHANNELS);
    if (W->Tune.FirmwareHandshake && n < APPLE_WIFI_MAX_SCAN_CHANNELS) {
        n += (ULONG)AppleWifiCountryBuild6GhzBandPlan(
            0, W->ScanChannels + n, APPLE_WIFI_MAX_SCAN_CHANNELS - n);
    }
    W->ScanChannelCount = n;
    W->ScanChannelsFromFw = FALSE;
}

/* Query firmware command 19 (getChannelList) in probe+capture mode, matching
 * Linux t6050/centauri_wifi.c firmware_report(19). Keeps the country-aware
 * fallback plan if this firmware build ignores or refuses command 19.
 * For 6 GHz (band 2) under FirmwareHandshake, keep the 15 PSC channels
 * (5, 21, ..., 229) so full tri-band scans finish inside Windows' 4 s budget. */
static VOID WifiQueryChannelList(WIFI_DEVICE *W) {
    struct apple_wifi_reg_channel parsed[APPLE_WIFI_MAX_SCAN_CHANNELS];
    UCHAR reqAll = 1u;
    NTSTATUS status;
    size_t n, i;
    ULONG out = 0;
    if (!CenHealthy(&W->Bus)) return;
    status = W->ChannelListStatus =
        WifiCommandRun(W, CEN_CMD_GET_CHANNEL_LIST, &reqAll, 1u, TRUE, TRUE);
    if (!NT_SUCCESS(status) && CenHealthy(&W->Bus)) {
        status = W->ChannelListStatus =
            WifiCommandRun(W, CEN_CMD_GET_CHANNEL_LIST, NULL, 0, TRUE, TRUE);
    }
    if (NT_SUCCESS(status)) {
        n = AppleWifiCentauriParseChannelList(W->Capture, W->CaptureLength,
                                              W->Tune.FirmwareHandshake ? 1 : 0,
                                              parsed, APPLE_WIFI_MAX_SCAN_CHANNELS);
        for (i = 0; i < n && out < APPLE_WIFI_MAX_SCAN_CHANNELS; ++i) {
            if (parsed[i].band == APPLE_WIFI_REG_BAND_6GHZ) {
                UCHAR ch = parsed[i].channel;
                if (ch < 5u || ((ch - 5u) % 16u) != 0u) continue;
                /* 6 GHz beacons arrive every 102.4 ms on APs without FILS; keep
                 * passive dwell enabled (RNR + PSC rotation caps 6 GHz channels
                 * per scan so total tri-band time stays well under 4000 ms). */
                parsed[i].flags |= APPLE_WIFI_CHAN_PASSIVE;
            }
            W->ScanChannels[out++] = parsed[i];
        }
        if (out > 0u) {
            W->ScanChannelCount = out;
            W->ScanChannelsFromFw = TRUE;
            return;
        }
    }
    WifiScanRefreshChannels(W);
}

NTSTATUS WifiCountryApply(WIFI_DEVICE *W, const char Alpha2[2],
                          enum apple_wifi_country_source Source) {
    UCHAR payload[3];
    NTSTATUS status;
    if (!W || !AppleWifiCountryIsValid(Alpha2)) return STATUS_INVALID_PARAMETER;
    if (!W->Ready || !CenHealthy(&W->Bus)) return STATUS_DEVICE_NOT_READY;
    payload[0] = (UCHAR)Alpha2[0];
    payload[1] = (UCHAR)Alpha2[1];
    payload[2] = 1u;
    status = W->CountryStatus = WifiCommand(W, CEN_CMD_SET_COUNTRY, payload, sizeof(payload));
    if (NT_SUCCESS(status)) {
        RtlCopyMemory(W->Country, payload, sizeof(payload));
        W->CountryValid = TRUE;
        W->CountrySource = Source;
        if (CenHealthy(&W->Bus))
            WifiQueryChannelList(W);
    }
    return status;
}

#define CEN_CMD_POWER_SAVE 7u /* setPowerSaveMode, one byte: CEN_PS_MODE_* */
static const UCHAR PowerSaveOn = CEN_PS_MODE_SAVE;
static const UCHAR HostAwake[3] = {0, 0, 0}; /* hostWakeup host power state 0 */
/* configureTxDataCtrlPacketProfile: command 52, TLV 340 (0x154) length 10. */
static const UCHAR TxControlProfile[14] = {0x54, 1, 10, 0, 0, 8, 0, 0, 0xff, 0xff, 0xff, 0xff, 1, 1};
/* Linux fw_version_read(): the command 0 reply is an 8-byte header and a
 * printable version string. Informational only. */
static VOID WifiFirmwareVersion(WIFI_DEVICE *W) {
    ULONG i, n = 0;
    RtlZeroMemory(W->FirmwareVersion, sizeof(W->FirmwareVersion));
    for (i = 8; i < W->CaptureLength && W->Capture[i] && n < sizeof(W->FirmwareVersion) - 1u; ++i) {
        UCHAR c = W->Capture[i];
        if (c < 0x20 || c > 0x7e || (!n && c == ' ')) continue;
        W->FirmwareVersion[n++] = (CHAR)c;
    }
    while (n && W->FirmwareVersion[n - 1] == ' ') W->FirmwareVersion[--n] = 0;
}
/* Probe mode: a firmware that does not answer cannot fault the session. One
 * that does not, or that refuses three times in a row, is left alone until the
 * next link. */
VOID WifiPowerSaveRun(WIFI_DEVICE *W) {
    while (W->PsFailed < WIFI_PS_FAILED_LIMIT && CenHealthy(&W->Bus)) {
        uint32_t next; /* not needed: the poll asks again */
        UCHAR mode; KIRQL irql;
        WifiDataLockAcquire(W, &irql);
        mode = CenPsAsk(&W->Ps, CenNow(), &next);
        WifiDataLockRelease(W, irql);
        if (mode == CEN_PS_MODE_NONE) break;
        W->PowerStatus = WifiCommandWait(W, CEN_CMD_POWER_SAVE, &mode, 1, TRUE);
        WifiDataLockAcquire(W, &irql);
        CenPsDone(&W->Ps, CenNow(), NT_SUCCESS(W->PowerStatus));
        WifiDataLockRelease(W, irql);
        if (NT_SUCCESS(W->PowerStatus)) W->PsFailed = 0;
        else W->PsFailed = W->PowerStatus == STATUS_IO_TIMEOUT ? WIFI_PS_FAILED_LIMIT : W->PsFailed + 1u;
    }
}
NTSTATUS WifiRadioStart(WIFI_DEVICE *W) {
    UCHAR start[27] = {0, 0x0b, 0, 0, 0};
    USHORT ring, slot; NTSTATUS s;
    W->Scan.Version = CEN_WIFI_ABI;
    for (ring = 1; ring <= 4; ++ring) {
        W->StartStep = 10u + ring; s = WifiControlPair(W, ring); if (!NT_SUCCESS(s)) return s;
        if (ring > 1) {
            for (slot = 0; slot + 1 < ControlSlots[ring]; ++slot) WifiPostControl(W, ring, slot);
            W->RxPost[ring] = (USHORT)(ControlSlots[ring] - 1);
            CenPublish(&W->Bus, 3, ring, W->RxPost[ring]);
        }
    }
    CenDoorbell(&W->Bus, 0x1004, 1); CenDelay(400);
    W->StartStep = 30; s = WifiCommandRun(W, 0, NULL, 0, FALSE, TRUE);
    if (NT_SUCCESS(s)) WifiFirmwareVersion(W);
    if (NT_SUCCESS(s)) { W->StartStep = 31; s = WifiCommand(W, 1, W->Address, 6); }
    /* With WIFI_TUNE.FirmwareHandshake the rule stays: the firmware needs the
     * EAPOL-Key frames itself. There is no known way to set it again later, so
     * the choice is made here, once per device start. */
    if (NT_SUCCESS(s) && !W->Tune.FirmwareHandshake) {
        /* Disable the firmware's built-in STA RXC L2 rule 0 (EtherType 0x888E
         * -> UMAC) before AciStartInterface starts netif 0, so incoming
         * EAPOL-Key frames reach host CR 207 for the Windows supplicant.
         * TLV 345 (len 8, ifIdx=0, l2_count=0x00FF) clears rule 0 first and
         * then returns status 0x187 (391) at the table-size bound check
         * without re-enabling rule 0 or modifying the RXC partition table. */
        UCHAR rxc[12] = {0};
        NTSTATUS rxcStatus;
        CenPut16(rxc + 0, 345u);
        CenPut16(rxc + 2, 8u);
        rxc[4] = 0;
        CenPut16(rxc + 5, 0x00ffu);
        W->StartStep = 315;
        rxcStatus = WifiCommand(W, CEN_CMD_RX_CLASSIFIER_MGMT, rxc, sizeof(rxc));
        if (W->Bus.Faulted) s = rxcStatus;
        else if (!NT_SUCCESS(rxcStatus) &&
                 !(rxcStatus == STATUS_DEVICE_PROTOCOL_ERROR && W->ReplyStatus == 0x187u))
            s = rxcStatus;
    }
    if (W->StartTlv != 0u) {
        CenPut16(start + 5, W->StartTlv); CenPut16(start + 7, 18);
        for (slot = 0; slot < 3; ++slot) RtlCopyMemory(start + 9 + slot * 6, W->Address, 6);
    }
    if (NT_SUCCESS(s)) {
        W->StartStep = 32;
        s = WifiCommand(W, 2, start, W->StartTlv != 0u ? (USHORT)sizeof(start) : 5u);
    }
    /* Linux: `ip link set wlan0 up` makes cfg80211 send setPowerSaveMode (7)
     * mode 0 before the data rings open; power save is turned off (mode 3)
     * only after them. Recorded, fatal only if the session faulted. */
    if (NT_SUCCESS(s)) {
        CenDelay(1000);
        W->StartStep = 39; W->PowerOnStatus = WifiCommand(W, CEN_CMD_POWER_SAVE, &PowerSaveOn, 1);
        W->PowerOnReply = W->ReplyValid ? (ULONG)W->ReplyStatus : MAXULONG;
        if (W->Bus.Faulted) s = W->PowerOnStatus;
    }
    if (NT_SUCCESS(s)) { W->StartStep = 40; s = WifiDataStart(W); }
    /* Linux radio_start sends only commands 0-2; setCountryCode (9) comes
     * later from the regulatory notifier, which only logs its result (sent
     * here and again after the connect result, see WifiConnect). */
    /* Linux qualified setup ran `iw dev wlan0 set power_save off`
     * (setPowerSaveMode (7) mode 3) after the four data probes; cfg80211 had
     * sent mode 0 at ifup by default. Here WIFI_TUNE.PowerSave decides.
     * Those runs also sent hostWakeup (6) and the TX defaults (43 lifetimes
     * 2000000 us per AC, 52 control profile) before connecting. Results are
     * recorded, fatal only if the session faulted. */
    if (NT_SUCCESS(s)) {
        KIRQL irql;
        W->StartStep = 49; W->PsFailed = 0; W->PsStart = CenNow();
        WifiDataLockAcquire(W, &irql);
        CenPsInit(&W->Ps); (void)CenPsAllow(&W->Ps, W->PsStart, W->Tune.PowerSave != 0);
        WifiDataLockRelease(W, irql);
        WifiPowerSaveRun(W);
        W->PowerStartStatus = W->PowerStatus;
        W->PowerStartReply = W->ReplyValid ? (ULONG)W->ReplyStatus : MAXULONG;
        if (W->Bus.Faulted) s = W->PowerStatus;
    }
    if (NT_SUCCESS(s)) {
        W->StartStep = 50;
        if (W->CountryValid) {
            W->CountryStatus = WifiCommand(W, CEN_CMD_SET_COUNTRY, W->Country, sizeof(W->Country));
            if (W->Bus.Faulted) s = W->CountryStatus;
        } else {
            /* No WifiCountry or Windows Geo resolved: probe firmware's active
             * country via command 10 (getCountryCode, Linux centauri_wifi.c). */
            char fwCountry[2];
            W->CountryGetStatus = WifiCommandRun(W, CEN_CMD_GET_COUNTRY, NULL, 0, TRUE, TRUE);
            if (W->Bus.Faulted) {
                s = W->CountryGetStatus;
            } else if (NT_SUCCESS(W->CountryGetStatus) && W->CaptureLength >= 3u &&
                       AppleWifiCountryParseBytes(W->Capture, 3u, fwCountry)) {
                W->Country[0] = (UCHAR)fwCountry[0];
                W->Country[1] = (UCHAR)fwCountry[1];
                W->Country[2] = 1u;
                W->CountryValid = TRUE;
                W->CountrySource = APPLE_WIFI_COUNTRY_SRC_FIRMWARE;
            }
        }
        if (NT_SUCCESS(s) && CenHealthy(&W->Bus)) {
            WifiQueryChannelList(W);
            if (W->Bus.Faulted) s = W->Bus.LastError;
        }
    }
    if (NT_SUCCESS(s)) {
        W->StartStep = 51; W->HostStatus = WifiCommand(W, 6, HostAwake, sizeof(HostAwake));
        if (W->Bus.Faulted) s = W->HostStatus;
    }
    if (NT_SUCCESS(s)) {
        UCHAR lifetime[20] = {0}; ULONG k;
        for (k = 0; k < 4; ++k) CenPut32(lifetime + 4 + 4 * k, 2000000);
        W->StartStep = 52; W->LifetimeStatus = WifiCommand(W, 43, lifetime, sizeof(lifetime));
        if (W->Bus.Faulted) s = W->LifetimeStatus;
    }
    if (NT_SUCCESS(s)) {
        W->StartStep = 53; W->ProfileStatus = WifiCommand(W, 52, TxControlProfile, sizeof(TxControlProfile));
        if (W->Bus.Faulted) s = W->ProfileStatus;
    }
    if (NT_SUCCESS(s)) W->StartStep = 0;
    return s;
}
BOOLEAN WifiScanActive(const WIFI_DEVICE *W) {
    return W->ScanState.Phase != CenScanIdle && W->ScanState.Phase != CenScanDone;
}
static NTSTATUS WifiScanFinish(WIFI_DEVICE *W, NTSTATUS Status, BOOLEAN Ambiguous) {
    if (Ambiguous) Status = CenFault(&W->Bus, Status);
    if (NT_SUCCESS(Status) && W->ScanState.DroppedEntries) Status = STATUS_BUFFER_OVERFLOW;
    W->ScanState.Status = Status; W->ScanState.Phase = CenScanDone;
    W->DirectedCount = 0; W->ScanPassive = FALSE;
    return Status;
}
static BOOLEAN WifiTlv(UCHAR *Buffer, USHORT *Used, USHORT Tag, const VOID *Value, USHORT Length) {
    if (*Used > 1024 || Length > 1024u - *Used || 1024u - *Used - Length < 4) return FALSE;
    CenPut16(Buffer + *Used, Tag); CenPut16(Buffer + *Used + 2, Length);
    RtlCopyMemory(Buffer + *Used + 4, Value, Length); *Used = (USHORT)(*Used + 4 + Length);
    return TRUE;
}
/* The join's RSN element, MLD TLV, and profile-27 TLV-0x104 scan layout follow
 * the firmware build, not the chip: Rev 92 and later (the macOS 27 N1 images,
 * e.g. J815's Rev 92.4.10) use the 14-byte TLV 376 join and profile-27 channel
 * list scan (Linux t6050/centauri_wifi.c scan_profile27()); earlier images
 * (25G76, J813 bring-up) use the legacy 18-byte RSN join and 3-chunk scan.
 * T8152 only ever ran the later ones. */
#define WIFI_JOIN_V2_MIN_REVISION (92u << 16)
static BOOLEAN WifiJoinV2(const WIFI_DEVICE *W) {
    return W->Bus.Platform.ChipId == 0x8152u ||
           CEN_PLATFORM_FIRMWARE_REVISION(&W->Bus.Platform) >= WIFI_JOIN_V2_MIN_REVISION;
}
NTSTATUS WifiScanConfigure(WIFI_DEVICE *W, const CEN_SCAN_SSID *Ssids, ULONG Count, BOOLEAN Passive) {
    ULONG i;
    if (WifiScanActive(W)) return STATUS_DEVICE_BUSY;
    if (Count > CEN_SCAN_SSID_MAX || (Count && !Ssids)) return STATUS_NOT_SUPPORTED;
    for (i = 0; i < Count; ++i) if (!Ssids[i].Length || Ssids[i].Length > 32) return STATUS_INVALID_PARAMETER;
    if (!W->ScanChannelCount) WifiScanRefreshChannels(W);
    if ((Count || Passive) && !(WifiJoinV2(W) && W->ScanChannelCount)) return STATUS_NOT_SUPPORTED;
    for (i = 0; i < Count; ++i) W->Directed[i] = Ssids[i];
    W->DirectedCount = (UCHAR)Count; W->ScanPassive = Passive;
    return STATUS_SUCCESS;
}
static NTSTATUS WifiScanChunk(WIFI_DEVICE *W) {
    /* Active dwell 20 ms on 2.4/5 GHz non-DFS and passive dwell 105 ms on
     * 5 GHz DFS and RNR/PSC 6 GHz channels (covers 102.4 ms beacons). With RNR-
     * guided 6 GHz selection (~4-6 6 GHz channels/scan), full tri-band scans
     * finish in ~2.9-3.2 s, safely inside Windows' 4000 ms budget. */
    UCHAR scan[320] = {1, 0, 0, 0x80, 0, 2, 0, 0x10, 20, 0, 20, 0, 105, 0};
    CEN_SCAN_STATE *s = &W->ScanState; NTSTATUS status; ULONGLONG now = CenNow();
    USHORT used = 14;
    if (W->Connected) {
        /* Shorter dwell when associated so manual/roam scans minimize stalls. */
        scan[8] = 20;
        scan[10] = 20;
        scan[12] = 60;
    }
    scan[0] = (UCHAR)(s->Chunk + 1);
    s->ChunkChannels = 8u;
    if (WifiJoinV2(W) && W->ActiveScanChannelCount > 0u) {
        /* Profile-27 N1 firmware (T8152 and T8142 Rev 92+) takes TLV 0x104
         * (channel list, up to 13 entries/chunk) and TLV 0x165 (OCE flags).
         * Byte 2 of each TLV 0x104 entry carries band bits 0-1 plus firmware
         * CHANNEL_PASSIVE (bit 4) / CHANNEL_RADAR (bit 6), matching Linux
         * t6050/centauri_wifi.c scan_profile27(). */
        static const UCHAR oce[5] = {0, 0, 1, 0, 0};
        UCHAR list[1 + 4 * 13] = {0};
        ULONG total = W->ActiveScanChannelCount;
        ULONG first = s->NextChannel;
        ULONG n = first < total ? total - first : 0u;
        ULONG i;
        if (n > 13u) n = 13u;
        if (n == 0u) return WifiScanFinish(W, STATUS_SUCCESS, FALSE);
        s->NextChannel = first + n;
        list[0] = (UCHAR)n;
        for (i = 0; i < n; ++i) {
            const struct apple_wifi_reg_channel *ch = &W->ActiveScanChannels[first + i];
            list[1 + 4 * i] = ch->channel;
            list[2 + 4 * i] = (UCHAR)((ch->band & 3u) |
                (ch->flags & (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR)) |
                (W->ScanPassive ? APPLE_WIFI_CHAN_PASSIVE : 0u));
        }
        s->ChunkChannels = n;
        if (!WifiTlv(scan, &used, 0x104u, list, (USHORT)(1 + 4 * n)) ||
            !WifiTlv(scan, &used, 0x165u, oce, sizeof(oce)))
            return WifiScanFinish(W, STATUS_BUFFER_OVERFLOW, FALSE);
        /* Directed probes, as Linux: byte 2 set and one TLV 258 {5, len, ssid}
         * per name. Hidden networks answer only these. */
        for (i = 0; i < W->DirectedCount && i < CEN_SCAN_SSID_MAX; ++i) {
            UCHAR name[34];
            name[0] = 5; name[1] = W->Directed[i].Length;
            RtlCopyMemory(name + 2, W->Directed[i].Ssid, W->Directed[i].Length);
            if (!WifiTlv(scan, &used, 258u, name, (USHORT)(2u + name[1])))
                return WifiScanFinish(W, STATUS_BUFFER_OVERFLOW, FALSE);
            scan[2] = 1;
        }
    }
    s->ChannelsBase = W->ChannelsSeen; s->DoneBase = W->ScansDone;
    s->AckValid = FALSE; s->AckStatus = s->TerminalStatus = 0;
    status = WifiCommandStart(W, 65551, scan, used, &s->Sequence);
    if (!NT_SUCCESS(status)) return WifiScanFinish(W, status, FALSE);
    s->CommandDeadline = now + 1500; s->ChunkDeadline = now + 8000;
    s->Phase = CenScanStartAck; return STATUS_PENDING;
}
static NTSTATUS WifiScanStart(WIFI_DEVICE *W, ULONG BudgetMs) {
    if (!W->Ready || W->Stopping || (W->UsedSession && !W->Connected))
        return STATUS_INVALID_DEVICE_STATE;
    if (!BudgetMs || BudgetMs > CEN_SCAN_BUDGET_MS) return STATUS_INVALID_PARAMETER;
    /* While the second interface runs a scan does not complete, and misses
     * channels 1 and 11. WifiAwdlRun starts it again when the scan has ended. */
    WifiAwdlStop(W);
    if (!CenHealthy(&W->Bus))
        return NT_SUCCESS(W->Bus.LastError) ? STATUS_DEVICE_NOT_READY : W->Bus.LastError;
    if (!W->ScanChannelCount) WifiScanRefreshChannels(W);
    AppleWifiCountryVotesReset(&W->CountryVotes);
    RtlZeroMemory(&W->ScanState, sizeof(W->ScanState));
    W->Scan.Version = CEN_WIFI_ABI; W->Scan.Count = 0;
    /* Build per-scan channel list: all 2.4 + 5 GHz channels, plus up to 6
     * 6 GHz channels prioritizing RNR-discovered co-located AP channels and
     * rotating remaining PSC channels so every scan stays under 4000 ms. */
    {
        ULONG i, k, out = 0u, n6 = 0u, pscStart = 0u, pscCount = 0u;
        const ULONG max6 = (BudgetMs <= 5000u) ? 5u : 15u;
        for (i = 0; i < W->ScanChannelCount && out < APPLE_WIFI_MAX_SCAN_CHANNELS; ++i) {
            if (W->ScanChannels[i].band != APPLE_WIFI_REG_BAND_6GHZ) {
                W->ActiveScanChannels[out++] = W->ScanChannels[i];
            } else {
                if (!pscCount) pscStart = i;
                ++pscCount;
            }
        }
        if (W->Tune.FirmwareHandshake) {
            for (k = 0; k < W->Rnr6GhzCount && n6 < max6 && out < APPLE_WIFI_MAX_SCAN_CHANNELS; ++k) {
                struct apple_wifi_reg_channel ch = {0};
                ch.channel = W->Rnr6GhzChannels[k];
                ch.band = APPLE_WIFI_REG_BAND_6GHZ;
                ch.flags = APPLE_WIFI_CHAN_PASSIVE;
                ch.center_mhz = AppleWifiChannelCenterMhz(APPLE_WIFI_REG_BAND_6GHZ, ch.channel);
                if (ch.center_mhz) { W->ActiveScanChannels[out++] = ch; ++n6; }
            }
            if (pscCount) {
                ULONG added = 0u;
                for (k = 0; k < pscCount && n6 < max6 && out < APPLE_WIFI_MAX_SCAN_CHANNELS; ++k) {
                    const struct apple_wifi_reg_channel *cand =
                        &W->ScanChannels[pscStart + ((W->PscScanCursor + k) % pscCount)];
                    BOOLEAN dup = FALSE;
                    for (i = out - n6; i < out; ++i)
                        if (W->ActiveScanChannels[i].channel == cand->channel) { dup = TRUE; break; }
                    if (dup) continue;
                    W->ActiveScanChannels[out] = *cand;
                    W->ActiveScanChannels[out].flags |= APPLE_WIFI_CHAN_PASSIVE;
                    ++out; ++n6; ++added;
                }
                W->PscScanCursor = (W->PscScanCursor + (added ? added : 1u)) % pscCount;
            }
        }
        W->ActiveScanChannelCount = out;
    }
    W->ScanState.ChunkCount = (WifiJoinV2(W) && W->ActiveScanChannelCount > 0u)
        ? ((W->ActiveScanChannelCount + 12u) / 13u)
        : 3u;
    if (!W->ScanState.ChunkCount) W->ScanState.ChunkCount = 1u;
    W->ScanState.OverallDeadline = CenNow() + BudgetMs;
    W->ScanState.Status = STATUS_PENDING;
    return WifiScanChunk(W);
}
NTSTATUS WifiScanBegin(WIFI_DEVICE *W, ULONG BudgetMs) {
    NTSTATUS status;
    if (WifiScanActive(W)) return STATUS_DEVICE_BUSY;
    status = WifiScanStart(W, BudgetMs);
    /* A refused start must not leave its names for an unrelated later scan. */
    if (status != STATUS_PENDING) { W->DirectedCount = 0; W->ScanPassive = FALSE; }
    return status;
}
VOID WifiScanCancel(WIFI_DEVICE *W) {
    if (WifiScanActive(W) && !W->ScanState.Cancelled) {
        W->ScanState.Cancelled = TRUE; W->ScanState.CancelStatus = STATUS_CANCELLED;
    }
}
VOID WifiScanBindWindows(WIFI_DEVICE *W, USHORT PortId, ULONG TransactionId) {
    W->ScanState.PortId = PortId; W->ScanState.TransactionId = TransactionId;
}
static NTSTATUS WifiScanChunkDone(WIFI_DEVICE *W) {
    CEN_SCAN_STATE *s = &W->ScanState;
    ULONG limit = s->ChunkCount ? s->ChunkCount : 3u;
    if (s->Cancelled) return WifiScanFinish(W, s->CancelStatus, FALSE);
    if (++s->Chunk >= limit) return WifiScanFinish(W, STATUS_SUCCESS, FALSE);
    return WifiScanChunk(W);
}
NTSTATUS WifiScanStep(WIFI_DEVICE *W) {
    CEN_SCAN_STATE *s = &W->ScanState; ULONGLONG now = CenNow(); NTSTATUS status;
    UCHAR id;
    if (!WifiScanActive(W)) return s->Status;
    if (!CenHealthy(&W->Bus)) return WifiScanFinish(W,
        NT_SUCCESS(W->Bus.LastError) ? STATUS_DEVICE_NOT_READY : W->Bus.LastError, FALSE);
    if (W->Stopping) WifiScanCancel(W);
    if (!s->Cancelled && (now >= s->OverallDeadline || now >= s->ChunkDeadline)) {
        s->Cancelled = TRUE; s->CancelStatus = STATUS_IO_TIMEOUT;
    }
    if (s->Phase == CenScanStartAck || s->Phase == CenScanStopAck) {
        if (s->AckValid) {
            if (s->Phase == CenScanStopAck && s->AckStatus == 342u)
                return WifiScanChunkDone(W);
            if (s->AckStatus) return WifiScanFinish(W, STATUS_DEVICE_PROTOCOL_ERROR, TRUE);
            s->Phase = s->Phase == CenScanStartAck ? CenScanRunning : CenScanStopping;
        } else {
            if (now >= s->CommandDeadline) return WifiScanFinish(W, STATUS_IO_TIMEOUT, TRUE);
            return STATUS_PENDING;
        }
    }
    if (W->ScansDone != s->DoneBase) {
        if (s->TerminalStatus || W->ScansDone - s->DoneBase != 1)
            return WifiScanFinish(W, STATUS_DEVICE_PROTOCOL_ERROR, TRUE);
        return WifiScanChunkDone(W);
    }
    if (s->Phase == CenScanStopping) {
        if (now >= s->CommandDeadline) return WifiScanFinish(W, STATUS_IO_TIMEOUT, TRUE);
        return STATUS_PENDING;
    }
    if (s->Cancelled ||
        W->ChannelsSeen - s->ChannelsBase >=
            (s->ChunkChannels ? s->ChunkChannels : (WifiJoinV2(W) ? 13u : 8u))) {
        s->AckValid = FALSE; s->AckStatus = 0;
        /* Profile-27 firmware stops the scan whose id it is given (Linux). */
        id = (UCHAR)(s->Chunk + 1);
        status = WifiCommandStart(W, 65537, WifiJoinV2(W) ? &id : NULL, WifiJoinV2(W) ? 1 : 0, &s->Sequence);
        if (!NT_SUCCESS(status)) return WifiScanFinish(W, status, TRUE);
        s->CommandDeadline = now + 1500; s->Phase = CenScanStopAck;
    }
    return STATUS_PENDING;
}
/* Compatibility adapter for the existing synchronous IOCTL. The scan engine
 * itself never waits; a future WiFiCx owner drives Begin/Step from its worker.
 * This wrapper services cancellation while waiting. Its IOCTL owner holds
 * Bus.Lock for the whole call, preventing timer queue notifications, so it
 * must not scan an already-connected adapter. */
NTSTATUS WifiScan(WIFI_DEVICE *W, WDFREQUEST Request) {
    if (W->Connected) return STATUS_INVALID_DEVICE_STATE;
    NTSTATUS status = WifiScanConfigure(W, NULL, 0, FALSE);
    if (NT_SUCCESS(status)) status = WifiScanBegin(W, CEN_SCAN_BUDGET_MS);
    while (status == STATUS_PENDING) {
        if (Request && WdfRequestIsCanceled(Request)) WifiScanCancel(W);
        status = WifiPoll(W);
        if (!NT_SUCCESS(status)) return WifiScanFinish(W, status, FALSE);
        status = WifiScanStep(W);
        if (status == STATUS_PENDING) CenDelay(1);
    }
    return status;
}
C_ASSERT(CEN_WIFI_RSN_MAX >= 20); /* WifiConnect's 20-byte RSN body fits W->JoinRsn */
/* Firmware-run join (R->Credential, WIFI_TUNE.FirmwareHandshake): the same
 * request with the key management and secret filled in, as Linux
 * centauri_wifi.c sends it. The firmware runs SAE or the 4-way handshake and
 * installs and renews the keys itself, so the association event only marks the
 * start of it and a status-0 connect-complete is the one success. */
#define CEN_FW_AUTH_SAE 3u
#define CEN_FW_AKM_PSK 4u
#define CEN_FW_AKM_PSK256 6u
#define CEN_FW_AKM_SAE 8u
/* The strongest key management that the BSS offers and the secret can serve
 * (Linux connect_akm order); SAE needs management frame protection. 0: none. */
static UCHAR WifiKeyedAkm(const CEN_WIFI_BSS *Bss, const CEN_WIFI_CREDENTIAL *C) {
    if ((Bss->Flags & CEN_BSS_AKM_SAE) && (Bss->RsnCapabilities & 0x80u) && C->PasswordLength &&
        C->PasswordLength <= CEN_WIFI_PASSWORD_MAX)
        return CEN_FW_AKM_SAE;
    if (!C->HavePmk) return 0;
    return (Bss->Flags & CEN_BSS_AKM_PSK256) ? CEN_FW_AKM_PSK256 : Bss->Wpa2Ccmp ? CEN_FW_AKM_PSK : 0;
}
/* Keyless join (spec 3.2). The request is the measured keyed layout with the
 * key fields left empty: u16 0x4a = 0, 0x4c..0x6b zero, and no TLV 313. The
 * firmware therefore runs no handshake; Windows' supplicant does, over the
 * EAPOL gate. Result rule, with the association counter snapshotted before
 * the command: a new status-0 association event (or a status-0 connect-
 * complete) is success; a nonzero association status is recorded and the wait
 * continues; a nonzero connect-complete, a disconnect event or a nonzero reply
 * is failure without fault; stop or a WiFiCx abort is cancellation, and an
 * abort also withdraws the join with WifiDisconnect; the 15 s deadline
 * withdraws it the same way and returns STATUS_IO_TIMEOUT. */
/* WifiJoinV2() defined above before WifiScanChunk(). */
NTSTATUS WifiConnect(WIFI_DEVICE *W, const CEN_WIFI_JOIN *R) {
    UCHAR payload[1024] = {0};
    UCHAR rsn[26] = {1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0,0,0,0,15,172,6};
    USHORT rsnLen = 18;
    UCHAR ssid[35], timeouts[20], mld[14], joinMode = W->JoinMode, pmf = 0;
    static const ULONG durations[] = {260, 6000, 2000, 15000, 300};
    CEN_WIFI_BSS *bss = NULL;
    USHORT used = 130, slot; ULONG i; UINT64 deadline; NTSTATUS status;
    UCHAR password[2 + CEN_WIFI_PASSWORD_MAX], akm = 0;
    BOOLEAN timedOut = FALSE, withdrawn = FALSE, open, built;
    if (!R || !R->SsidLength || R->SsidLength > 32) return STATUS_INVALID_PARAMETER;
    if (!W->Ready || !W->DataReady || W->Connected || W->UsedSession || WifiScanActive(W))
        return STATUS_INVALID_DEVICE_STATE;
    for (i = 0; i < W->Scan.Count; ++i) {
        CEN_WIFI_BSS *b = &W->Scan.Entries[i];
        if (RtlCompareMemory(b->Bssid, R->Bssid, 6) == 6 && b->SsidLength == R->SsidLength &&
            RtlCompareMemory(b->Ssid, R->Ssid, R->SsidLength) == R->SsidLength) { bss = b; break; }
    }
    if (!bss) {
        for (i = 0; i < W->KnownCount; ++i) {
            CEN_WIFI_BSS *b = &W->Known[i];
            if (RtlCompareMemory(b->Bssid, R->Bssid, 6) == 6 && b->SsidLength == R->SsidLength &&
                RtlCompareMemory(b->Ssid, R->Ssid, R->SsidLength) == R->SsidLength) { bss = b; break; }
        }
    }
    if (!bss || bss->Band > (W->Tune.FirmwareHandshake ? 2u : 1u)) return STATUS_NOT_SUPPORTED;
    /* An open join is only ever made when asked for by name and only to a
     * network that advertises no protection at all: a protected network can
     * never be joined, or its controlled port opened, without a key. */
    open = R->Akm == CEN_JOIN_AKM_OPEN;
    if (R->Credential) {
        /* Never without the mode: the firmware would not see the handshake. */
        if (!W->Tune.FirmwareHandshake || R->Akm != CEN_JOIN_AKM_PSK) return STATUS_INVALID_PARAMETER;
        akm = WifiKeyedAkm(bss, R->Credential);
        if (W->FwAkmOverride == 4u && R->Credential->HavePmk && bss->Wpa2Ccmp) akm = CEN_FW_AKM_PSK;
        W->Credential.FirmwareAkm = akm;
        if (!akm) return STATUS_NOT_SUPPORTED;
    } else if (W->Tune.FirmwareHandshake && !open) {
        return STATUS_INVALID_PARAMETER; /* and Windows would not see it either */
    } else if (open ? !(bss->Flags & CEN_BSS_OPEN)
             : R->Akm == CEN_JOIN_AKM_8021X ? (!W->Tune.Enterprise || !(bss->Flags & CEN_BSS_AKM_8021X))
                                            : (R->Akm != CEN_JOIN_AKM_PSK || !bss->Wpa2Ccmp))
        return STATUS_NOT_SUPPORTED;
    payload[0] = 1; RtlCopyMemory(payload + 1, R->Bssid, 6);
    payload[7] = bss->Channel; payload[8] = bss->Band;
    /* Firmware AKM: 4 is measured for PSK (Linux CONNECT_AKM_PSK). The 802.1X
     * code is not in any reference; it is a registry value so it can be
     * bisected on hardware. The firmware never sees EAPOL either way (RXC rule
     * 0 is off): Windows runs EAP and the 4-way handshake. */
    payload[0x47] = open ? 0u : R->Akm == CEN_JOIN_AKM_8021X ? (UCHAR)W->Tune.EnterpriseFwAkm : 4u;
    if (akm) payload[0x47] = akm;
    if (akm == CEN_FW_AKM_SAE && W->FwAkmOverride != 8u) payload[0x46] = CEN_FW_AUTH_SAE;
    CenPut16(payload + 0x48, open ? 0 : 4);
    /* RSN element AKM suite (00-0f-ac:2 PSK or 00-0f-ac:1 802.1X). */
    rsn[17] = R->Akm == CEN_JOIN_AKM_8021X ? 1u : 2u;
    /* Firmware pre-connect checks key_len != 0 before skipping PBKDF2 (0x4a=0
     * without TLV 313 fails with 0x137 and wedges pending_cmd at 0x20000).
     * Pass length 32 with 32 zero placeholder bytes; RXC L2 rule 0 is disabled
     * so UMAC never receives EAPOL and Windows runs the 4-way handshake. An
     * open join has AKM 0, so there is no PBKDF2 to skip and no key field. */
    CenPut16(payload + 0x4a, open || akm == CEN_FW_AKM_SAE ? 0 : 32);
    if (akm && akm != CEN_FW_AKM_SAE) RtlCopyMemory(payload + 0x4c, R->Credential->Pmk, 32);
    for (i = 0; i < RTL_NUMBER_OF(durations); ++i) CenPut32(timeouts + i * 4, durations[i]);
    ssid[0] = 1; ssid[1] = 4; ssid[2] = R->SsidLength;
    RtlCopyMemory(ssid + 3, R->Ssid, R->SsidLength);
    /* On Rev 92+ firmware (WifiJoinV2), firmware does not copy TLV 48 verbatim into the
     * over-the-air Association Request; it rebuilds a 22-byte RSN IE body with
     * capabilities = 0x000c | (beacon_caps & 0x0080) and a 2-byte PMKID Count
     * (0x0000). Match those exact bytes in TLV 48 and W->JoinRsn so the RSNE
     * Windows echoes in EAPOL-Key M2 matches the Association Request byte for
     * byte. On 0x8142 and older silicon, keep the 18-byte RSNE. */
    if (akm) {
        /* This station's own element: the one key management it uses and its
         * management frame protection, required for SAE and when the AP
         * requires it. On Rev 92+ (WifiJoinV2), include PMKID count = 0 and
         * BIP-CMAC-128 group management cipher (26 bytes) whenever MFPR is set. */
        rsn[17] = akm == CEN_FW_AKM_SAE ? 8u : akm == CEN_FW_AKM_PSK256 ? 6u : 2u;
        if (WifiJoinV2(W)) {
            BOOLEAN mfpr = (akm == CEN_FW_AKM_SAE) || ((bss->RsnCapabilities & 0x40u) != 0u);
            BOOLEAN mfpc = mfpr || (akm == CEN_FW_AKM_PSK256) || ((bss->RsnCapabilities & 0x80u) != 0u);
            rsn[18] = (UCHAR)(0x0cu | (mfpc ? 0x80u : 0u) | (mfpr ? 0x40u : 0u));
            rsn[19] = 0; rsn[20] = 0; rsn[21] = 0;
            rsnLen = mfpr ? 26u : 22u;
            /* TLV 316 is the security-profile bitmask observed on the Rev 92+
             * join wire protocol: 0x01 PSK, 0x02 WPA2/WPA3 transition,
             * 0x04 SAE, 0x40 6 GHz SAE. Passing 0x44 for 6 GHz SAE or 0x06
             * for 2.4/5 GHz SAE enables SAE H2E derivation; 0x00 leaves
             * precomputed-PMK PSK wildcarded for transition-mode APs without
             * triggering SAE derivation. */
            pmf = (akm == CEN_FW_AKM_SAE) ? (bss->Band == 2u ? 0x44u : 0x06u) : 0x00u;
        } else {
            rsn[18] = (UCHAR)(bss->RsnCapabilities & 0xc0u);
            rsnLen = 20;
            pmf = (akm == CEN_FW_AKM_SAE) ? 0x06u : 0x00u;
        }
    } else if (WifiJoinV2(W)) {
        rsn[18] = (UCHAR)(0x0cu | (bss->RsnCapabilities & 0x80u));
        rsn[19] = 0;
        rsn[20] = 0;
        rsn[21] = 0;
        rsnLen = 22;
        pmf = 0;
    } else {
        rsnLen = 18;
        pmf = 0;
    }
    RtlFillMemory(mld, sizeof(mld), 0xff); mld[0] = 1; mld[1] = 0; mld[2] = 1; mld[11] = 3;
    mld[12] = 0; mld[13] = 0;
    built = WifiTlv(payload, &used, 304, &joinMode, 1) &&
        WifiTlv(payload, &used, 0xf913, timeouts, sizeof(timeouts)) &&
        WifiTlv(payload, &used, 342, ssid, (USHORT)(3 + R->SsidLength)) &&
        (open || WifiTlv(payload, &used, 48, rsn, rsnLen));
    if (built && akm == CEN_FW_AKM_SAE) {
        CenPut16(password, R->Credential->PasswordLength);
        RtlCopyMemory(password + 2, R->Credential->Password, R->Credential->PasswordLength);
        built = WifiTlv(payload, &used, 313, password, (USHORT)(2 + R->Credential->PasswordLength));
        RtlSecureZeroMemory(password, sizeof(password));
    }
    built = built && (open || WifiTlv(payload, &used, 316, &pmf, 1)) &&
        WifiTlv(payload, &used, 376, mld, WifiJoinV2(W) ? 14u : 12u);
    if (!built) {
        RtlSecureZeroMemory(payload, sizeof(payload));
        return STATUS_BUFFER_OVERFLOW;
    }
    /* The association request indicated to Windows carries these exact bytes
     * as its RSN element body (CentauriWifiCx.cpp). A firmware-run join gets
     * the WPA2-Personal body of the network Windows believes it joined. */
    if (open) rsnLen = 0;
    if (akm) { rsn[17] = 2; rsnLen = 18; }
    RtlCopyMemory(W->JoinRsn, rsn, rsnLen); W->JoinRsnLength = rsnLen; W->JoinAkm = R->Akm;
    /* While the second interface runs the firmware refuses a join on a 2.4 GHz
     * channel outside its sequence. It starts again with the station's channel. */
    if (!bss->Band) WifiAwdlStop(W);
    W->DisconnectReason = 0; W->DisconnectLocal = FALSE;
    W->LinkTxMode = 0; W->LinkTxPowerDbm = 0;
    /* Every connect starts with the gate Closed and both queues empty, so no
     * frame from an earlier association leaks into this one. */
    WifiPortClose(W);
    RtlCopyMemory(W->JoinBssid, R->Bssid, 6);
    RtlZeroMemory(&W->Join, sizeof(W->Join));
    W->Join.ReplyStatus = MAXULONG; W->Join.AssocBase = W->AssociationEvents;
    W->Join.DisconnectBase = W->DisconnectEvents;
    W->UsedSession = TRUE;
    W->ConnectDone = FALSE; W->DisconnectDone = FALSE; slot = W->CommandHead;
    /* Hold RX frames queued during JoinPending (e.g., an early EAPOL-Key M1
     * arriving on CR207 before the Association control event) until WiFiCx
     * indicates the association result. */
    InterlockedExchange(&W->RxHold, 1);
    W->JoinKeyed = akm != 0; /* after WifiPortClose above, which clears it */
    if (akm) W->KeyEverInstalled = TRUE; /* before the secret is on the bus */
    W->JoinPending = TRUE; W->Join.CommandTime = CenNow();
    status = WifiCommand(W, 131072, payload, used);
    RtlSecureZeroMemory(payload, sizeof(payload));
    if (W->ReplyValid && W->ReplyCommand == 131072) W->Join.ReplyStatus = W->ReplyStatus;
    deadline = CenNow() + 15000;
    while (NT_SUCCESS(status)) {
        /* Failures first: a status-0 association followed by a failing
         * connect-complete in the same pass is a failure (the drain already
         * closed the gate). */
        if ((W->ConnectDone && W->ConnectStatus) || W->DisconnectDone) { status = STATUS_NETWORK_UNREACHABLE; break; }
        if (W->Port != CenPortClosed) break; /* associated (or keyed): gate is EapolOnly */
        if (W->Stopping || InterlockedCompareExchange(&W->JoinCancel, 0, 0)) { status = STATUS_CANCELLED; break; }
        if (CenNow() >= deadline) { timedOut = TRUE; break; }
        status = WifiPoll(W); CenDelay(1);
    }
    W->JoinPending = FALSE;
    /* Reachable but silent: cancel instead of faulting, so Windows' retries do
     * not consume bus restarts. WifiDisconnect faults only if unacknowledged.
     * A join that Windows cancelled is still running in the firmware and is
     * withdrawn the same way, so the next connect starts from an idle
     * firmware. A device stop is not: its own path quiesces the firmware. */
    if (timedOut || (status == STATUS_CANCELLED && !W->Stopping)) {
        (void)WifiDisconnect(W); withdrawn = TRUE;
        if (timedOut) status = STATUS_IO_TIMEOUT;
    } else if (!NT_SUCCESS(status) && !W->Stopping && !W->DisconnectDone && W->ConnectDone && W->ConnectStatus) {
        /* Let firmware finish tearing down the failed join so an immediate
         * retry against the next BSS does not hit 0x14d (connect busy). */
        UINT64 settle = CenNow() + 200;
        while (!W->DisconnectDone && CenHealthy(&W->Bus) && CenNow() < settle) {
            if (!NT_SUCCESS(WifiPoll(W))) break;
            CenDelay(5);
        }
        if (!W->DisconnectDone && CenHealthy(&W->Bus)) {
            (void)WifiDisconnect(W); withdrawn = TRUE;
        }
    }
    if (!W->Bus.Faulted && CenIndex(&W->Bus, 1, 1) == W->CommandHead)
        RtlSecureZeroMemory(W->Bus.Window.Va + ControlBuffers[1] + slot * 2048, 2048);
    /* Post-association setCountryCode (9) and setPowerSaveMode (7) are
     * deferred to WifiPortOpen so no control commands contend with the
     * EapolOnly 4-way handshake window on 0x8152. */
    if (NT_SUCCESS(status)) {
        W->ConnectEventTime = CenNow();
    }
    if (!NT_SUCCESS(status)) {
        if (W->Connected) WifiLink(W, FALSE);
        WifiPortClose(W);
    }
    /* WifiDisconnect already decided UsedSession/Ready for a withdrawn join. */
    if (!NT_SUCCESS(status) && !withdrawn && CenHealthy(&W->Bus) && CenIndex(&W->Bus, 1, 1) == W->CommandHead)
        W->UsedSession = FALSE;
    W->SettleDropped = W->RxDropped; W->SettleExec = CenRaw(&W->Bus, W->Bus.ExecRegister);
    if (NT_SUCCESS(status)) { W->LinkUpTime = CenNow(); WifiLink(W, TRUE); }
    W->Join.Status = status;
    return status;
}
VOID WifiPortClose(WIFI_DEVICE *W) {
    KIRQL irql;
    LONG was;
    WifiDataLockAcquire(W, &irql);
    was = InterlockedExchange(&W->Port, CenPortClosed);
    InterlockedExchange(&W->RxHold, 0);
    W->JoinKeyed = FALSE;
    WifiLocalEapolResetLocked(W);
    RtlZeroMemory(W->JoinBssid, sizeof(W->JoinBssid));
    (void)CenPsLink(&W->Ps, CenNow(), FALSE);
    /* Discard any unread RX completions in CR207 and return their cookies to
     * TR12 so frames from a closed session cannot leak into a new association. */
    if (W->DataReady && !W->Bus.Faulted && W->Bus.Window.Va && W->Bus.Context.Va) {
        USHORT head = CenIndex(&W->Bus, 0, 207), tail = CenIndex(&W->Bus, 2, 207), post = CenIndex(&W->Bus, 3, 12);
        USHORT slots = (USHORT)WifiRxSlots(W);
        ULONG budget = slots - 1u, flushed = 0;
        if (head < slots && tail < slots && post < slots) {
            while (tail != head && budget--) {
                UCHAR *d = W->Bus.Window.Va + WIFI_CR207 + tail * 32;
                USHORT cookie = CenGet16(d + 4), next = (USHORT)((post + 1u) % slots);
                if ((CenGet32(d) >> 16) != 12 || !cookie || cookie >= slots) break;
                if (next == CenIndex(&W->Bus, 1, 12)) break;
                WifiDataPostRxSlot(W, post, cookie);
                post = next; tail = (USHORT)((tail + 1u) % slots); ++flushed;
            }
            if (flushed) {
                CenPublish(&W->Bus, 2, 207, tail); CenPublish(&W->Bus, 3, 12, post);
                WifiDataDoorbell(W, 1, TRUE);
            }
        }
    }
    CenFifoClear(&W->Tx); CenFifoClear(&W->Rx);
    WifiDataLockRelease(W, irql);
    if (was != CenPortClosed) { ++W->Gate.Closes; W->PortDirty = TRUE; }
}
/* AciSetMasterKey (0x30000), 88-byte message (24-byte header + 64-byte payload):
 *  +0x00..0x05: AP BSSID (6 bytes)
 *  +0x06:       key_type (1 = pairwise PTK, 2 = group GTK)
 *  +0x07:       key_index (0 for pairwise, 1..3 for group)
 *  +0x08..0x09: u16 key_op = 5 (direct unicast/multicast key install; firmware
 *               applies the connection's negotiated cipher, CCMP-128 = 4)
 *  +0x0a..0x0b: u16 key_len (16 for CCMP-128)
 *  +0x0c..0x1b: 16-byte raw key bytes */
#define CEN_SET_KEY_PAYLOAD 0x40u
#define CEN_SET_KEY_TYPE_PAIRWISE 1u
#define CEN_SET_KEY_TYPE_GROUP 2u
#define CEN_SET_KEY_OP_DIRECT 5u
#define CEN_SET_KEY_KEY_OFFSET 0x0cu
/* The only writer of CenPortOpen. Opening needs this association's pairwise
 * key installed in firmware: AciSetMasterKey (op 5) programs hardware CCMP
 * tables and enables TR25 hardware encryption on the peer. Order is pairwise
 * key installed (WifiKeyInstall), TR25 opened and settled, then Open. A group
 * key alone never opens the controlled port. A firmware-run join (JoinKeyed)
 * gets here only after the firmware reported its own handshake complete, keys
 * installed. The one join without a key is the explicit open-system one, which
 * WifiConnect accepts only for a network that advertises no protection. */
NTSTATUS WifiPortOpen(WIFI_DEVICE *W) {
    NTSTATUS status = STATUS_SUCCESS;
    KIRQL irql;
    if (W->Port != CenPortEapolOnly ||
        (!W->Gate.PairwiseInstalled && !W->JoinKeyed && W->JoinAkm != CEN_JOIN_AKM_OPEN))
        return STATUS_INVALID_DEVICE_STATE;
    if (!W->NormalTxOpened) {
        W->Tr25Tried = TRUE;
        status = W->Tr25Status = WifiDataRing(W, TRUE, 25, 25, WIFI_TR25, WIFI_TX_SLOTS, 76, 18, 3);
        if (NT_SUCCESS(status)) {
            W->Tr25OpenTime = CenNow(); W->NormalTxOpened = TRUE; status = WifiRingSettle(W);
        }
    }
    if (!NT_SUCCESS(status)) return status;
    /* The settle time above polls the firmware: a link that ended meanwhile
     * closed the port, and that must stay so. */
    if (W->Port != CenPortEapolOnly) return STATUS_NETWORK_UNREACHABLE;
    if (W->JoinKeyed) ++W->Credential.PortOpens;
    W->HostAuthorized = TRUE;
    W->Gate.HostAuthStatus = STATUS_SUCCESS;
    WifiDataLockAcquire(W, &irql);
    InterlockedExchange(&W->Port, CenPortOpen);
    (void)CenPsLink(&W->Ps, CenNow(), TRUE);
    WifiDataLockRelease(W, irql);
    W->PortDirty = TRUE; W->PsFailed = 0;
    /* Re-apply regulatory country and the power-save mode once the controlled port
     * is open (post 4-way handshake), matching Linux wifi_regulatory without
     * disturbing EAPOL-Key exchange. Non-fatal unless the bus faulted. */
    if (CenHealthy(&W->Bus)) {
        if (W->CountryValid) {
            W->Join.CountrySent = TRUE;
            W->Join.CountryStatus = W->CountryStatus2 =
                WifiCommand(W, CEN_CMD_SET_COUNTRY, W->Country, sizeof(W->Country));
        }
        WifiPowerSaveRun(W);
        W->PowerOpenStatus = W->PowerStatus;
        W->PowerOpenReply = W->ReplyValid ? (ULONG)W->ReplyStatus : MAXULONG;
    }
    /* Linux connect_worker sends 0x20016 after every successful join unless
     * roam_scan=1: without it the firmware runs its own roam/background scans
     * and leaves the channel for seconds at a time (72% ping loss measured on
     * Linux). Probe mode: a firmware that ignores it cannot fault the session. */
    W->RoamScanStatus = (NTSTATUS)MAXULONG;
    if (W->Tune.RoamScanOff && CenHealthy(&W->Bus))
        W->RoamScanStatus = WifiCommandWait(W, CEN_CMD_ROAM_SCAN_OFF, NULL, 0, TRUE);
    W->LinkStatsNext = CenNow() + 1000;
    W->PerfRecordNext = 0;
    return STATUS_SUCCESS;
}
/* TLV walk over a captured reply payload: the value of Tag, or NULL. */
static const UCHAR *WifiFindTlv(const UCHAR *Payload, ULONG Size, USHORT Tag, ULONG *Length) {
    ULONG pos = 0;
    while (pos + 4u <= Size) {
        USHORT tag = CenGet16(Payload + pos), length = CenGet16(Payload + pos + 2);
        if (length > Size - pos - 4u) break;
        if (tag == Tag) { *Length = length; return Payload + pos + 4; }
        pos += 4u + length;
    }
    return NULL;
}
/* Does this firmware have the second interface? Its start values name the number
 * of peers it can have. A firmware without it refuses the question, leaves that
 * number out or does not answer, and must not be shown the interface's rings.
 * Only a fault of the session fails the start. */
static NTSTATUS WifiAwdlAsk(WIFI_DEVICE *W) {
    NTSTATUS s = WifiCommandRunOn(W, WIFI_IF_AWDL, CEN_CMD_AWDL_DEFAULTS, NULL, 0, TRUE, TRUE);
    if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
    W->AwdlAnswer = NT_SUCCESS(s) ? WifiAwdlAnswered : s == STATUS_IO_TIMEOUT ? WifiAwdlSilent : WifiAwdlRefused;
    if (!NT_SUCCESS(s)) return STATUS_SUCCESS;
    CenAwdlDefaults(&W->Awdl, W->Capture, W->CaptureLength);
    W->AwdlPeers = W->Awdl.Peers;
    return STATUS_SUCCESS;
}
/* Commands of the second interface. None of them may cost the station its
 * session: a refusal is counted, and after silence (STATUS_IO_TIMEOUT) the
 * interface is given up. With a fault nothing here matters any more. */
static NTSTATUS WifiAwdlCommand(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, ULONG Size) {
    NTSTATUS s = WifiCommandRunOn(W, WIFI_IF_AWDL, Id, Payload, (USHORT)Size, TRUE, FALSE);
    if (!NT_SUCCESS(s)) W->AwdlStatus = s;
    if (s == STATUS_DEVICE_PROTOCOL_ERROR) ++W->AwdlRefused;
    return s;
}
static NTSTATUS WifiAwdlSet(WIFI_DEVICE *W, const CEN_AWDL *Awdl, unsigned What) {
    UCHAR payload[CEN_AWDL_ROOM];
    ULONG size = CenAwdlBuild(Awdl, What, payload);
    return WifiAwdlCommand(W, CEN_CMD_AWDL_SET, payload, size);
}
/* State: WifiAwdlOff, or WifiAwdlGivenUp until the next start of the device. */
static VOID WifiAwdlEnd(WIFI_DEVICE *W, UCHAR State) {
    static const UCHAR close[4] = {3, 0, 31, 0}, stop[5] = {0};
    W->AwdlState = State;
    if (!CenHealthy(&W->Bus)) return;
    if (W->AwdlTr31Open && !NT_SUCCESS(CenMessage(&W->Bus, close, sizeof(close)))) return;
    W->AwdlTr31Open = FALSE;
    if (WifiAwdlCommand(W, CEN_CMD_AWDL_STOP, stop, sizeof(stop)) == STATUS_IO_TIMEOUT) W->AwdlState = WifiAwdlGivenUp;
}
VOID WifiAwdlStop(WIFI_DEVICE *W) {
    if (W->AwdlState == WifiAwdlRuns) WifiAwdlEnd(W, WifiAwdlOff);
}
/* A random local address, kept until the next start of the device. */
static BOOLEAN WifiAwdlAddress(WIFI_DEVICE *W) {
    UCHAR *a = W->Awdl.Address; NTSTATUS s;
    if (a[0]) return TRUE;
    s = BCryptGenRandom(NULL, a, sizeof(W->Awdl.Address), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!NT_SUCCESS(s)) { W->AwdlStatus = s; a[0] = 0; return FALSE; }
    a[0] = (UCHAR)((a[0] & ~1u) | 2u);
    if (RtlEqualMemory(a, W->Address, 6)) a[5] ^= 1;
    return TRUE;
}
/* The rest of a start goes on after a refusal: the refresh sends it all again. */
static NTSTATUS WifiAwdlStart(WIFI_DEVICE *W) {
    static const unsigned sets[] = {CenAwdlSequence, CenAwdlConstant, CenAwdlFrames};
    UCHAR payload[CEN_AWDL_ROOM];
    NTSTATUS s; ULONG i;
    W->AwdlState = WifiAwdlGivenUp;
    if (!WifiAwdlAddress(W)) return STATUS_SUCCESS;
    W->AwdlTouched = TRUE;
    s = WifiAwdlCommand(W, CEN_CMD_AWDL_ADDRESS, W->Awdl.Address, sizeof(W->Awdl.Address));
    if (!NT_SUCCESS(s)) return STATUS_SUCCESS;
    i = CenAwdlBuild(&W->Awdl, CenAwdlStart, payload);
    s = WifiAwdlCommand(W, CEN_CMD_AWDL_START, payload, i);
    if (!NT_SUCCESS(s)) return s; /* silence: it may run all the same */
    s = WifiDataRing(W, TRUE, 31, 31, WIFI_TR31, WIFI_TR31_SLOTS, 78, 18, 4);
    if (!NT_SUCCESS(s)) return s;
    W->AwdlTr31Open = TRUE; W->AwdlState = WifiAwdlRuns; ++W->AwdlStarts;
    s = WifiRingSettle(W);
    for (i = 0; i < RTL_NUMBER_OF(sets) && CenHealthy(&W->Bus) && s != STATUS_IO_TIMEOUT; ++i)
        s = WifiAwdlSet(W, &W->Awdl, sets[i]);
    W->AwdlNext = CenNow() + CEN_AWDL_REFRESH_MS;
    return s;
}
static NTSTATUS WifiAwdlRefresh(WIFI_DEVICE *W) {
    static const unsigned sets[] = {CenAwdlElection, CenAwdlPeriods, CenAwdlFrames, CenAwdlConstant};
    NTSTATUS s = STATUS_SUCCESS; ULONG i;
    W->AwdlNext = CenNow() + CEN_AWDL_REFRESH_MS;
    ++W->AwdlRounds;
    for (i = 0; i < RTL_NUMBER_OF(sets) && CenHealthy(&W->Bus) && s != STATUS_IO_TIMEOUT; ++i)
        s = WifiAwdlSet(W, &W->Awdl, sets[i]);
    return s;
}
VOID WifiAwdlRun(WIFI_DEVICE *W) {
    /* The access point's own channel switch is not seen here. */
    UCHAR station = W->Connected ? W->Cx.Channel : 0;
    NTSTATUS s = STATUS_SUCCESS;
    if (W->Tune.Awdl != 2 || !W->AwdlRings || W->AwdlState == WifiAwdlGivenUp || !CenHealthy(&W->Bus)) return;
    RtlCopyMemory(W->Awdl.Country, W->CountryValid ? (const VOID *)W->Country : (const VOID *)"US", 2);
    if (W->AwdlState == WifiAwdlOff) {
        W->AwdlStation = station; (void)CenAwdlFollow(&W->Awdl, station);
        s = WifiAwdlStart(W);
    } else if (station != W->AwdlStation) {
        CEN_AWDL next = W->Awdl;
        W->AwdlStation = station; /* a refused change is not tried again */
        if (CenAwdlFollow(&next, station)) {
            s = WifiAwdlSet(W, &next, CenAwdlSequence);
            if (NT_SUCCESS(s)) W->Awdl = next;
        }
    }
    if (s != STATUS_IO_TIMEOUT && W->AwdlState == WifiAwdlRuns && CenNow() >= W->AwdlNext) s = WifiAwdlRefresh(W);
    if (s == STATUS_IO_TIMEOUT) WifiAwdlEnd(W, WifiAwdlGivenUp);
}
/* Statistics bit 29, TLV 363 scope 1 (Linux query_tx_info/tx_power_rate_read):
 * ten 28- or 32-byte records {power qdBm, preamble, mcs, nss-1, bw, gi, flags}
 * of which the first five are this link's; the highest preamble class wins. */
static NTSTATUS WifiTxRateQuery(WIFI_DEVICE *W) {
    static const UCHAR mode[13] = {0, 1, 2, 3, 4, 5, 5, 5, 5, 4, 4, 6, 6};
    UCHAR stats[22] = {0}, slice = W->LinkBand ? 2 : 1;
    NTSTATUS status;
    CenPut32(stats, 1u << 29); stats[8] = 1; CenPut16(stats + 9, 363); CenPut16(stats + 11, 9); stats[21] = 1;
    for (;;) {
        const UCHAR *v; ULONG length = 0, i, k;
        stats[13] = slice;
        status = WifiCommandRun(W, CEN_CMD_STATISTICS, stats, sizeof(stats), TRUE, TRUE);
        if (status == STATUS_IO_TIMEOUT || !CenHealthy(&W->Bus)) return status;
        if (NT_SUCCESS(status) && (v = WifiFindTlv(W->Capture, W->CaptureLength, 0xf920u, &length)) != NULL &&
            (length == 280 || length == 320)) {
            UCHAR best = 0, mcs = 0, nss = 0; CHAR power = 0;
            ULONG stride = length / 10u;
            BOOLEAN rev92 = (stride == 32u) && WifiJoinV2(W);
            for (i = 0; i < 5; ++i) {
                const UCHAR *r = v + i * stride;
                UCHAR any = 0, m, pwrByte, preByte, rate, streams, bwByte;
                for (k = 0; k < stride; ++k) any |= r[k];
                if (!any) continue;
                if (rev92) {
                    pwrByte = r[14];
                    preByte = r[17];
                    rate    = r[20];
                    streams = (UCHAR)(r[21] + 1u);
                    bwByte  = r[24];
                } else {
                    pwrByte = r[0];
                    preByte = r[1];
                    rate    = r[2];
                    streams = (UCHAR)(r[3] + 1u);
                    bwByte  = r[4];
                }
                if (pwrByte && pwrByte < 128 && !power) power = (CHAR)(pwrByte / 4);
                if (preByte >= RTL_NUMBER_OF(mode) || (m = mode[preByte]) < 3 || m <= best || bwByte > 3) continue;
                if (m == 3 && rate > 7 && rate <= 31) { streams = (UCHAR)(rate / 8 + 1); rate &= 7; }
                if (!streams || streams > 4 || rate > (m == 3 ? 7 : m == 6 ? 13 : 11)) continue;
                best = m; mcs = rate; nss = streams;
            }
            if (power) W->LinkTxPowerDbm = power;
            if (best) { W->LinkTxMode = best; W->LinkTxMcs = mcs; W->LinkTxNss = nss; }
            if (best || power) return STATUS_SUCCESS;
        }
        if (slice == 1) return status;
        slice = 1;
    }
}
NTSTATUS WifiLinkStatsQuery(WIFI_DEVICE *W) {
    /* Width/primary code (TLV 268 byte 18) -> primary offset from the center
     * channel, as Linux link_channel_decode. */
    static const signed char primaryOffset[15] = {0, 2, -2, 6, 2, -2, -6, 14, 10, 6, 2, -2, -6, -10, -14};
    UCHAR stats[22] = {0};
    const UCHAR *v; ULONG length = 0;
    NTSTATUS status;
    if (W->LinkStatsOff || !W->Ready || !CenHealthy(&W->Bus)) return STATUS_DEVICE_NOT_READY;
    ++W->LinkStatsQueries;
    status = W->LinkStatusStatus = WifiCommandRun(W, CEN_CMD_LINK_STATUS, NULL, 0, TRUE, TRUE);
    /* The status reply has 8 fixed bytes before its TLVs. */
    if (NT_SUCCESS(status) && W->CaptureLength > 8 &&
        (v = WifiFindTlv(W->Capture + 8, W->CaptureLength - 8, 268, &length)) != NULL && length >= 115) {
        UCHAR center = v[16], bw = v[18];
        if ((CHAR)v[1] < 0) W->LinkRssi = (CHAR)v[1];
        if (center && bw < RTL_NUMBER_OF(primaryOffset) && (v[17] & 3u) <= 2u) {
            LONG primary = (LONG)center + primaryOffset[bw];
            if (primary > 0 && primary <= 233) {
                W->LinkChannel = (UCHAR)primary; W->LinkBand = (UCHAR)(v[17] & 3u);
                W->LinkBandwidthMhz = bw == 0 ? 20u : bw <= 2 ? 40u : bw <= 6 ? 80u : 160u;
            }
        }
    }
    if (status == STATUS_IO_TIMEOUT || !CenHealthy(&W->Bus)) goto fail;
    /* Statistics bit 1 (chip counters), TLV 363 length 9, scope 2. */
    CenPut32(stats, 2); stats[8] = 1; CenPut16(stats + 9, 363); CenPut16(stats + 11, 9); stats[21] = 2;
    status = W->LinkRateStatus = WifiCommandRun(W, CEN_CMD_STATISTICS, stats, sizeof(stats), TRUE, TRUE);
    if (NT_SUCCESS(status) && (v = WifiFindTlv(W->Capture, W->CaptureLength, 0xf901u, &length)) != NULL) {
        ULONG tx = length >= 0x28 ? CenGet32(v + 0x24) : 0, rx = length >= 0xb4 ? CenGet32(v + 0xb0) : 0;
        if (tx >= 1000 && tx <= 6500000) W->LinkTxKbps = tx;
        if (rx >= 1000 && rx <= 6500000) W->LinkRxKbps = rx;
        if (W->LinkTxKbps || W->LinkRxKbps) W->LinkStatsValid = TRUE;
    }
    if (status == STATUS_IO_TIMEOUT || !CenHealthy(&W->Bus)) goto fail;
    if (!NT_SUCCESS(W->LinkStatusStatus) && !NT_SUCCESS(status) && ++W->LinkStatsFailures >= 3) W->LinkStatsOff = TRUE;
    /* The rate is a refinement: losing it must not cost the link status. */
    if (!W->LinkTxRateOff && WifiTxRateQuery(W) == STATUS_IO_TIMEOUT) W->LinkTxRateOff = TRUE;
    return status;
fail:
    /* A firmware that fetched a query and never answered: stop asking for the
     * rest of this start rather than stall the control path every period. */
    ++W->LinkStatsFailures; W->LinkStatsOff = TRUE;
    return status;
}
/* AciGetPrivacyConfig, read-only: no key, no state change, no firmware write.
 * reports which this firmware answers. A nonzero firmware reply comes back as
 * STATUS_DEVICE_PROTOCOL_ERROR and a fetched-but-unanswered command as
 * STATUS_IO_TIMEOUT without a fault (WifiCommandWait, Probe); the retry keys
 * on either. Worst case is two 1.5 s waits at start. Bus.Lock held. */
NTSTATUS WifiPrivacyProbe(WIFI_DEVICE *W) {
    ULONG command = CEN_CMD_GET_PRIVACY_CONFIG;
    NTSTATUS status = WifiCommandWait(W, command, NULL, 0, TRUE);
    if (!NT_SUCCESS(status)) command = 0;
    if ((status == STATUS_DEVICE_PROTOCOL_ERROR || status == STATUS_IO_TIMEOUT) && CenHealthy(&W->Bus)) {
        /* The firmware refused or ignored the id; ask the prefixed form. */
        status = WifiCommandWait(W, CEN_CMD_GET_PRIVACY_CONFIG_GROUP7, NULL, 0, TRUE);
        if (NT_SUCCESS(status)) command = CEN_CMD_GET_PRIVACY_CONFIG_GROUP7; /* else neither id answered */
    }
    W->Gate.PrivacyCommand = command; W->Gate.PrivacyStatus = status;
    W->PortDirty = TRUE;
    return status;
}
/* AciSetMasterKey (0x30000), Bus.Lock held. The message carries the key, so it
 * is built in a stack buffer that is scrubbed before returning whatever the
 * result, and the copy in the DMA command slot is scrubbed once the firmware
 * has fetched it; nothing here logs or keeps a byte of it, and the caller
 * scrubs its own descriptor copy. KeyEverInstalled is set before the first key
 * byte is written: once a key byte is on the bus, this start must never capture
 * firmware memory, even if the command then fails. */
NTSTATUS WifiKeyInstall(WIFI_DEVICE *W, const CEN_WDI_KEY_DESC *Key) {
    UCHAR payload[CEN_SET_KEY_PAYLOAD];
    const UCHAR *bssid;
    USHORT slot;
    NTSTATUS status;
    if (!Key || !Key->KeyPresent || Key->Length != 16 || (!Key->Pairwise && !Key->Group))
        return STATUS_INVALID_PARAMETER;
    if (!W->Ready || W->Port == CenPortClosed) return STATUS_INVALID_DEVICE_STATE;
    /* Before installing the pairwise key while EapolOnly, flush any queued or
     * in-flight pre-key EAPOL frame (such as 4-way handshake M4) onto TR24 so
     * it transmits plaintext before hardware encryption turns on. */
    if (Key->Pairwise && W->Port == CenPortEapolOnly) {
        UINT64 flushDeadline = CenNow() + 100;
        while (CenHealthy(&W->Bus) &&
               ((W->TxActive && CenFifoPeek(&W->Tx, &W->Scratch)) || W->EapolTxOutstanding) &&
               CenNow() < flushDeadline) {
            if (!NT_SUCCESS(WifiPoll(W))) break;
            if ((W->TxActive && CenFifoPeek(&W->Tx, &W->Scratch)) || W->EapolTxOutstanding) CenDelay(1);
        }
        if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
        if (W->Port == CenPortClosed) return STATUS_INVALID_DEVICE_STATE;
    }
    bssid = (Key->Pairwise && Key->PeerPresent) ? Key->Peer : W->JoinBssid;
    RtlZeroMemory(payload, sizeof(payload));
    RtlCopyMemory(payload + 0x00, bssid, 6);
    payload[0x06] = Key->Pairwise ? CEN_SET_KEY_TYPE_PAIRWISE : CEN_SET_KEY_TYPE_GROUP;
    payload[0x07] = Key->Pairwise ? 0u : (UCHAR)Key->Index;
    CenPut16(payload + 0x08, CEN_SET_KEY_OP_DIRECT);
    CenPut16(payload + 0x0a, (USHORT)Key->Length);
    RtlCopyMemory(payload + CEN_SET_KEY_KEY_OFFSET, Key->Key, Key->Length);
    W->KeyEverInstalled = TRUE;
    slot = W->CommandHead;
    status = WifiCommand(W, CEN_CMD_SET_MASTER_KEY, payload, sizeof(payload));
    RtlSecureZeroMemory(payload, sizeof(payload));
    /* WifiCommandStart copied the message, key included, into this command's
     * slot of the DMA window. Zero that copy once the firmware has fetched the
     * command (the rule WifiConnect uses for its slot). After an ambiguous
     * completion the slot still belongs to the device and is left alone. */
    if (!W->Bus.Faulted && CenIndex(&W->Bus, 1, 1) == W->CommandHead)
        RtlSecureZeroMemory(W->Bus.Window.Va + ControlBuffers[1] + slot * 2048, 2048);
    W->Gate.KeyStatus = status;
    if (NT_SUCCESS(status)) { ++W->Gate.KeyInstalled; if (Key->Pairwise) ++W->Gate.PairwiseInstalled; }
    W->PortDirty = TRUE;
    return status;
}
NTSTATUS WifiDisconnect(WIFI_DEVICE *W) {
    UCHAR payload[16] = {0};
    UINT64 deadline;
    NTSTATUS status;
    if (WifiScanActive(W)) return STATUS_DEVICE_BUSY;
    WifiLink(W, FALSE); WifiPortClose(W);
    W->DisconnectDone = FALSE;
    CenPut16(payload, 3); /* Deauthentication: station is leaving. */
    CenPut16(payload + 8, 328); CenPut16(payload + 10, 4);
    status = WifiCommand(W, 131073, payload, sizeof(payload));
    if (status == STATUS_DEVICE_PROTOCOL_ERROR && W->ReplyStatus == 326) {
        status = STATUS_SUCCESS;
    } else if (NT_SUCCESS(status)) {
        deadline = CenNow() + 100;
        while (!W->DisconnectDone && CenHealthy(&W->Bus) && CenNow() < deadline) {
            if (!NT_SUCCESS(WifiPoll(W))) break;
            CenDelay(1);
        }
    }
    if (NT_SUCCESS(status) && CenHealthy(&W->Bus))
        W->UsedSession = FALSE;
    else
        W->Ready = FALSE;
    return status;
}
