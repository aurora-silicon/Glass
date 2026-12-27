#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# Machine-checked J414s (M2 Pro / T6020) audio + microphone + camera topology,
# asserted against the *live* Apple Device Tree captured from the target Mac.
#
# WHY THIS EXISTS
# ---------------
# drivers/AppleMcaAudio/README.md and drivers/AppleIsp/README.md were derived
# entirely from Asahi's hand-written Linux DT.  That is good evidence, but it is
# second-hand: Asahi's DT is a human transcription of Apple's ADT, and this
# project has been burned repeatedly by trusting transcriptions (see
# the source-level contract "Verify struct offsets, not headers").
#
# This script reads an existing capture with m1n1's ADT module. It does
# not access the hardware.
#
# Usage:
#   AURORA_ADT_PATH=path/to/adt.bin tools/verify-j414s-av-adt.py \
#     [--section audio|mic|isp|all]
#
# IMPORTANT: m1n1's ADTNode.walk_tree() silently yields only part of the tree
# (the source-level contract "m1n1 walk_tree is broken").  This script hand-rolls
# recursion over `._children` instead.

import argparse
import os
from pathlib import Path
import struct
import sys

def default_proxyclient() -> Path:
    configured = os.environ.get("AURORA_M1N1_PROXYCLIENT")
    if configured:
        return Path(configured).expanduser()
    return Path(__file__).resolve().parents[2] / "m1n1" / "proxyclient"

# ---------------------------------------------------------------------------
# Constants this file asserts.  Each carries the Asahi source it is being
# cross-checked against, so a mismatch tells you which side moved.
# ---------------------------------------------------------------------------

# t602x-die0.dtsi / t602x-dieX.dtsi
MCA_CLUSTER_BASE = 0x39B600000
MCA_SWITCH_BASE = 0x39B500000
MCA_CLUSTER_STRIDE = 0x4000
MCA_SWITCH_STRIDE = 0x8000
ADMAC_SIO_BASE = 0x39B400000
NCO_BASE = 0x28E03C000
NCO_SIZE = 0x14000
NCO_CHANNEL_STRIDE = 0x4000
PMGR_EAST_BASE = 0x290280000
I2C_BASE = {1: 0x39B044000, 2: 0x39B048000, 3: 0x39B04C000}
I2C_IRQ = {1: 1220, 2: 1221, 3: 1222}

# The clock-mux window m1n1 src/clk.c:26 reads as `reg` index 2 of
# /arm-io/mca-switch.  drivers/AppleMcaAudio/README.md section 3 said this address
# was unknown and must not be guessed.  It is now known.
MCA_CLK_MUX_BASE = 0x28E03807C
MCA_CLK_MUX_SIZE = 0x18

# AOP / internal microphone array
AOP_ASC_BASE = 0x2A6400000
AOP_SRAM_BASE = 0x2A6C00000
AOP_ADMAC_BASE = 0x2A6980000
AOP_DART_BASE = 0x2A6808000
AOP_ADMAC_IRQ = 631
AOP_DART_IRQ = 628
AOP_ADMAC_IRQ_DEST_INDEX = 2  # apple-admac.c REG_CHAN_INT{STATUS,MASK} idx
ALC_ADMAC_CHANNEL = 1  # Asahi: dmas = <&aop_admac 1>; odd => RX

# ISP / camera
ISP_COPROC_BASE = 0x384000000
ISP_AIC_IRQ = 569
ISP_PLATFORM_ID = 7  # t602x-j414-j416.dtsi:147 apple,platform-id = <7>
ISP_DART_VM_SIZE = 0xA0000000  # apple,dart-vm-size
DART_PAGE_SIZE = 0x4000  # page_shift 14

DRAM_BASE = 0x10000000000
DART_T8110 = "dart,t8110"


class Checker:
    def __init__(self):
        self.passed = 0
        self.failed = []

    def eq(self, label, got, want):
        if got == want:
            self.passed += 1
        else:
            g = hex(got) if isinstance(got, int) else repr(got)
            w = hex(want) if isinstance(want, int) else repr(want)
            self.failed.append("%s: got %s, expected %s" % (label, g, w))

    def true(self, label, cond, detail=""):
        if cond:
            self.passed += 1
        else:
            self.failed.append("%s%s" % (label, (": " + detail) if detail else ""))


def child(node, name):
    for c in node._children:
        if c.name == name:
            return c
    raise KeyError("ADT node %r has no child %r" % (node.name, name))


def path(adt, p):
    n = adt
    for part in p.strip("/").split("/")[1:]:
        n = child(n, part)
    return n


def has(node, name):
    return any(c.name == name for c in node._children)


def has_prop(node, name):
    return name in node._properties


def prop(node, name, default=None):
    return node._properties.get(name, default)


def compat(node):
    c = prop(node, "compatible")
    if c is None:
        return []
    return list(c)


def fourcc(value):
    """ADT stores FourCC identifiers as 4 raw bytes or as a str."""
    if isinstance(value, (bytes, bytearray)):
        return value.decode("ascii", "replace")
    return str(value)


# ---------------------------------------------------------------------------
# Section: speaker / headphone-jack path (MCA + ADMAC + NCO + I2C)
# ---------------------------------------------------------------------------


def check_audio(adt, ck):
    armio = path(adt, "/device-tree/arm-io")

    # --- /arm-io/mca-switch: the node m1n1 clk_set_mca_muxes() looks up ------
    sw = child(armio, "mca-switch")
    ck.true("mca-switch compatible", "mca-switch,t602x" in compat(sw), str(compat(sw)))
    ck.eq("mca-switch numClusters", int(prop(sw, "numClusters")), 4)
    ck.eq("mca-switch reg[0] base", sw.get_reg(0)[0], MCA_CLUSTER_BASE)
    ck.eq("mca-switch reg[0] size", sw.get_reg(0)[1], 0x10000)
    ck.eq("mca-switch reg[1] base", sw.get_reg(1)[0], MCA_SWITCH_BASE)
    ck.eq("mca-switch reg[1] size", sw.get_reg(1)[1], 0x20000)

    # THE resolved open item.  m1n1 src/clk.c:26 uses `reg` INDEX 2 -- not
    # get_reg(0), which drivers/AppleMcaAudio/README.md section 3 wrongly suggested.
    ck.eq("mca-switch clk-mux window base (m1n1 clk.c reg idx 2)",
          sw.get_reg(2)[0], MCA_CLK_MUX_BASE)
    ck.eq("mca-switch clk-mux window size", sw.get_reg(2)[1], MCA_CLK_MUX_SIZE)

    # m1n1 writes CLK_MUX to every 4-byte word of that window.  The doc inferred
    # "order of 5 words" from NUM_NCOS; the ADT says 6.  Assert the inference
    # bound so a recapture that changes it is caught.
    nmux = MCA_CLK_MUX_SIZE // 4
    ck.eq("mca-switch clk-mux register count", nmux, 6)
    ck.true("clk-mux count >= NUM_NCOS(5)", nmux >= 5, "%d" % nmux)

    # --- MCA clusters --------------------------------------------------------
    # Asahi computes nclusters from the reg size as 4.  The ADT agrees on the
    # count but only INSTANTIATES three cluster nodes -- there is no mca3.
    present = [c.name for c in armio._children if c.name.startswith("mca")
               and c.name != "mca-switch"]
    ck.eq("instantiated MCA cluster nodes", sorted(present), ["mca0", "mca1", "mca2"])
    ck.true("no mca3 node on J414s", not has(armio, "mca3"))

    for idx, irq in ((0, 1211), (1, 1212), (2, 1213)):
        n = child(armio, "mca%d" % idx)
        ck.true("mca%d compatible" % idx,
                "mcaCluster,t602x" in compat(n), str(compat(n)))
        ck.eq("mca%d cluster reg base" % idx, n.get_reg(0)[0],
              MCA_CLUSTER_BASE + idx * MCA_CLUSTER_STRIDE)
        ck.eq("mca%d cluster reg size" % idx, n.get_reg(0)[1], MCA_CLUSTER_STRIDE)
        ck.eq("mca%d AIC line" % idx, int(list(prop(n, "interrupts"))[0]), irq)
        # These two windows independently confirm Asahi mca.c's
        # REG_DMA_ADAPTER_A(cl) = 0x8000*cl and _B(cl) = 0x8000*cl + 0x4000.
        ck.eq("mca%d DMA_ADAPTER_A window" % idx, n.get_reg(1)[0],
              MCA_SWITCH_BASE + idx * MCA_SWITCH_STRIDE)
        ck.eq("mca%d DMA_ADAPTER_B window" % idx, n.get_reg(2)[0],
              MCA_SWITCH_BASE + idx * MCA_SWITCH_STRIDE + 0x4000)
        ck.true("mca%d AIC line is above the GIC carrier's 1019 limit" % idx,
                irq > 1019, "%d" % irq)

    # --- What each cluster is actually wired to (Apple's own routing) --------
    # This is where the live ADT and Asahi's DT appeared to disagree: Asahi puts
    # the speakers on clusters 0 AND 1 (dai-link@0 cpu = <&mca 0>, <&mca 1>),
    # while Apple puts all six amps on cluster 0 and calls cluster 1 a
    # loopback.  The `audio-data` nodes each carry a 36-byte `reg` blob whose
    # decode settles it -- see decode_audio_data() below.
    spk = path(adt, "/device-tree/arm-io/mca0/mca0a/audio-speaker")
    ck.true("mca0a drives the sn012776 speaker array",
            "audio-data,sn012776" in compat(spk), str(compat(spk)))
    lb = path(adt, "/device-tree/arm-io/mca1/mca1a/audio-loopback")
    ck.true("mca1a is an internal loopback, NOT the right speakers",
            "audio-data,audio-loopback" in compat(lb), str(compat(lb)))
    out = path(adt, "/device-tree/arm-io/mca2/mca2a/audio-codec-output")
    ck.true("mca2a is the cs42l84 jack OUTPUT",
            "audio-data,cs42l84" in compat(out), str(compat(out)))
    inp = path(adt, "/device-tree/arm-io/mca2/mca2b/audio-codec-input")
    ck.true("mca2b is the cs42l84 jack INPUT (headset mic)",
            "audio-data,cs42l84-input" in compat(inp), str(compat(inp)))

    # --- RESOLVING THE AMPLIFIER-TOPOLOGY CONFLICT --------------------------
    #
    # Every `audio-data` node carries a 36-byte `reg` blob.  Four independent
    # instances in this ADT pin the layout of its tail, because in all four the
    # population count of the u32 at +20 equals the byte at +28, and the
    # population count of the u32 at +24 equals the byte at +29:
    #
    #   +20  u32   TX channel mask        +28  u8  TX channel count
    #   +24  u32   RX channel mask        +29  u8  RX channel count
    #                                     +30  u8  TX sample width (bits)
    #                                     +31  u8  RX sample width (bits)
    #
    # With that, mca0a/audio-speaker reads: SIX transmit channels (the six
    # amplifier inputs, mask 0x3f) and TWELVE receive channels (mask 0xfff).
    # Twelve is exactly six amplifiers' worth of I and V sense, and it is the
    # same twelve that speakersafetyd's `channels = 12` expects.  If the amps
    # were split across clusters 0 and 1, cluster 0 alone could only see six
    # sense channels.  mca0a additionally carries `internal-bclk-loopback`,
    # which is only meaningful when its RX and TX are the same physical bus,
    # and mca1a does not.
    #
    # Conclusion, first-hand and self-consistent: ALL SIX AMPLIFIERS AND ALL
    # TWELVE SENSE CHANNELS ARE ON CLUSTER 0.  mca1a is a 2-channel 48 kHz
    # internal loopback with no speakers on it at all.
    def decode_audio_data(node, label):
        blob = prop(node, "reg")
        ck.eq("%s audio-data reg is 36 bytes" % label, len(blob), 36)
        tx_mask, rx_mask = struct.unpack_from("<II", blob, 20)
        tx_ch, rx_ch, tx_bits, rx_bits = struct.unpack_from("<BBBB", blob, 28)
        ck.eq("%s TX channel count matches its mask popcount" % label,
              bin(tx_mask).count("1"), tx_ch)
        ck.eq("%s RX channel count matches its mask popcount" % label,
              bin(rx_mask).count("1"), rx_ch)
        return tx_mask, rx_mask, tx_ch, rx_ch, tx_bits, rx_bits

    s_txm, s_rxm, s_tx, s_rx, _, s_rxb = decode_audio_data(spk, "audio-speaker")
    ck.eq("cluster 0 transmits to six amplifiers", (s_txm, s_tx), (0x3F, 6))
    ck.eq("cluster 0 receives TWELVE I/V sense channels", (s_rxm, s_rx), (0xFFF, 12))
    ck.eq("I/V sense samples are 16-bit (speakersafetyd reads i16)", s_rxb, 16)
    ck.true("mca0a has internal-bclk-loopback (RX shares the TX bit clock)",
            has_prop(path(adt, "/device-tree/arm-io/mca0/mca0a"),
                     "internal-bclk-loopback"))
    ck.true("mca1a does NOT have internal-bclk-loopback",
            not has_prop(path(adt, "/device-tree/arm-io/mca1/mca1a"),
                         "internal-bclk-loopback"))

    l_txm, l_rxm, l_tx, l_rx, _, _ = decode_audio_data(lb, "audio-loopback")
    ck.eq("cluster 1 loopback is 2-in/2-out, not a speaker array",
          (l_txm, l_rxm, l_tx, l_rx), (0x3, 0x3, 2, 2))

    o_txm, o_rxm, o_tx, o_rx, _, _ = decode_audio_data(out, "audio-codec-output")
    ck.eq("jack output is stereo, no receive",
          (o_txm, o_rxm, o_tx, o_rx), (0x3, 0x0, 2, 0))

    i_txm, i_rxm, i_tx, i_rx, _, i_rxb = decode_audio_data(inp, "audio-codec-input")
    # NEW FACT, and it changes the capture endpoint: the headset microphone on
    # the 3.5 mm jack is MONO.  One receive channel, no transmit.
    ck.eq("headset mic is MONO (one receive channel)",
          (i_txm, i_rxm, i_tx, i_rx), (0x0, 0x1, 0, 1))
    ck.eq("headset mic samples are 32-bit slots", i_rxb, 32)
    ck.true("mca2b has internal-bclk-loopback (jack in shares jack out's clock)",
            has_prop(path(adt, "/device-tree/arm-io/mca2/mca2b"),
                     "internal-bclk-loopback"))

    # `data-sources` carries the supported rates as a little-endian u32 list
    # after a fourcc and two counts, terminated by an ASCII name.
    def data_source_rates(node):
        blob = prop(node, "data-sources")
        rates = set()
        for off in range(0, len(blob) - 4, 4):
            val = struct.unpack_from("<I", blob, off)[0]
            if val in (44100, 48000, 88200, 96000, 176400, 192000):
                rates.add(val)
        return rates

    ck.true("headset mic advertises 48 kHz",
            48000 in data_source_rates(inp), str(sorted(data_source_rates(inp))))
    ck.eq("cluster 1 loopback is 48 kHz only", data_source_rates(lb), {48000})

    # --- ADMAC channel assignment, straight from the ADT --------------------
    # Records are 8 u32; word 0 is the SIO-global DMA channel id, 0xffffffff
    # meaning "this direction is not wired".  admac-sio's audio channels are
    # numbered from 40, so ADMAC index = id - 40.  That reproduces Asahi's
    # `dmas = <&admac N>` numbering exactly, including the parity rule
    # (even = TX/MEM_TO_DEV, odd = RX/DEV_TO_MEM, apple-admac.c:224-228).
    SIO_ADMAC_CH_BASE = 40

    def channels(node_path):
        blob = prop(path(adt, node_path), "dma-channels")
        out = []
        for i in range(len(blob) // 32):
            cid = struct.unpack_from("<I", blob, i * 32)[0]
            out.append(None if cid == 0xFFFFFFFF else cid)
        return out

    m0 = channels("/device-tree/arm-io/mca0/mca0a")
    ck.eq("mca0a DMA channel ids", m0, [40, 41, 40, 41])
    ck.eq("mca0a ADMAC TX index", m0[0] - SIO_ADMAC_CH_BASE, 0)
    ck.eq("mca0a ADMAC RX index", m0[1] - SIO_ADMAC_CH_BASE, 1)

    m1 = channels("/device-tree/arm-io/mca1/mca1a")
    ck.eq("mca1a DMA channel ids", m1, [44, 45, 44, 45])
    ck.eq("mca1a ADMAC TX index", m1[0] - SIO_ADMAC_CH_BASE, 4)

    m2a = channels("/device-tree/arm-io/mca2/mca2a")
    ck.eq("mca2a is output-only (no RX channel)", [m2a[0], m2a[1]], [48, None])
    ck.eq("mca2a ADMAC TX index", m2a[0] - SIO_ADMAC_CH_BASE, 8)

    m2b = channels("/device-tree/arm-io/mca2/mca2b")
    ck.eq("mca2b is input-only (no TX channel)", [m2b[0], m2b[1]], [None, 51])
    # drivers/AppleMcaAudio/README.md section 5 derived "capture on cluster 2 RXB =
    # channel 11" from Asahi's formula 4*N + 2*unit + (d==rx).  Confirmed.
    ck.eq("mca2b ADMAC RX index (headset mic capture)",
          m2b[1] - SIO_ADMAC_CH_BASE, 11)
    ck.true("mca2b capture channel is odd (=> DEV_TO_MEM)",
            (m2b[1] - SIO_ADMAC_CH_BASE) % 2 == 1)

    # --- admac-sio -----------------------------------------------------------
    ad = child(armio, "admac-sio")
    ck.true("admac-sio compatible", "admac,t602x" in compat(ad), str(compat(ad)))
    ck.eq("admac-sio reg base", ad.get_reg(0)[0], ADMAC_SIO_BASE)
    ck.eq("admac-sio reg size", ad.get_reg(0)[1], 0x34000)
    ck.eq("admac-sio AIC line", int(list(prop(ad, "interrupts"))[0]), 1218)
    # The load-bearing one: every REG_CHAN_INTSTATUS/INTMASK is indexed by this.
    ck.eq("admac-sio irq-destination-index", int(prop(ad, "irq-destination-index")), 1)

    # --- NCO -----------------------------------------------------------------
    nco = child(armio, "nco")
    ck.true("nco compatible", "nco,t6020" in compat(nco), str(compat(nco)))
    ck.eq("nco reg base", nco.get_reg(0)[0], NCO_BASE)
    ck.eq("nco reg size", nco.get_reg(0)[1], NCO_SIZE)
    ck.eq("nco channel count (size/stride)", NCO_SIZE // NCO_CHANNEL_STRIDE, 5)

    # --- I2C buses and the seven codec addresses -----------------------------
    # ADT encodes the child `reg` as (0x9c4 << 32) | 7-bit-address.
    expected = {
        1: {"audio-speaker": 0x38,
            "audio-speaker-left-woofer-2": 0x39,
            "audio-speaker-left-tweeter": 0x3A},
        3: {"audio-speaker-right-woofer-1": 0x3B,
            "audio-speaker-right-woofer-2": 0x3C,
            "audio-speaker-right-tweeter": 0x3D},
        2: {"audio-codec-output": 0x4B},
    }
    for bus in (1, 2, 3):
        n = child(armio, "i2c%d" % bus)
        ck.eq("i2c%d reg base" % bus, n.get_reg(0)[0], I2C_BASE[bus])
        ck.eq("i2c%d AIC line" % bus, int(list(prop(n, "interrupts"))[0]), I2C_IRQ[bus])
        for name, addr in expected[bus].items():
            c = child(n, name)
            raw = list(prop(c, "reg"))[0]
            ck.eq("i2c%d/%s 7-bit address" % (bus, name), int(raw) & 0xFF, addr)
            want = "audio-control,cs42l84" if bus == 2 else "audio-control,sn012776"
            ck.true("i2c%d/%s compatible" % (bus, name), want in compat(c), str(compat(c)))

    # --- pmgr_east base, confirmed from a third independent node -------------
    # isp0's reg[1] IS the pmgr_east power-state page.  This is the cleanest
    # available proof of the base that docs section 2 spends a page defending.
    isp = child(armio, "isp0")
    ck.eq("pmgr_east base (via isp0 reg[1])", isp.get_reg(1)[0], PMGR_EAST_BASE)


# ---------------------------------------------------------------------------
# Section: internal microphone array (AOP)
# ---------------------------------------------------------------------------


def check_mic(adt, ck):
    armio = path(adt, "/device-tree/arm-io")

    aop = child(armio, "aop")
    ck.true("aop compatible", "iop,ascwrap-v4" in compat(aop), str(compat(aop)))
    ck.eq("aop ASC window", aop.get_reg(0)[0], AOP_ASC_BASE)
    ck.eq("aop role", str(prop(aop, "role")), "AOP")

    # TRAP: aop.get_reg(2) returns 0x4a6c00000 because the raw ADT reg value
    # (0x2a6c00000) is already above the arm-io range base and the translation
    # double-adds 0x2_0000_0000.  segment-ranges carries the TRUE physical
    # address of the AOP SRAM, and it agrees with Asahi's DT.  This is the
    # inverse of the usual "use get_reg(), not raw reg" rule -- see the note in
    # drivers/AppleMcaAudio/README.md.
    segs = decode_segments(aop)
    ck.eq("aop __TEXT physical base (SRAM, from segment-ranges)",
          segs["__TEXT"]["phys"], AOP_SRAM_BASE)
    ck.true("aop.get_reg(2) disagrees with segment-ranges (known translation trap)",
            aop.get_reg(2)[0] != AOP_SRAM_BASE,
            "get_reg(2)=0x%x" % aop.get_reg(2)[0])

    # --- the three AOP audio endpoints --------------------------------------
    aopaudio = path(adt, "/device-tree/arm-io/aop/iop-aop-nub/aop-audio")
    kids = sorted(c.name for c in aopaudio._children)
    ck.eq("aop-audio children", kids,
          ["audio-hp", "audio-lp-mic-in", "audio-pdm2", "dc-2400000", "dc-800000"])

    # The node NAMES are audio-pdm2 / audio-hp / audio-lp-mic-in, but the
    # FourCC `identifier` properties -- which are what the EPIC
    # AUDIO_ATTACH_DEVICE call actually carries -- are pdm0 / hpai / lpai.
    # Do NOT "correct" pdm0 to pdm2 from the node name.
    ck.eq("audio-pdm2 identifier FourCC",
          fourcc(prop(child(aopaudio, "audio-pdm2"), "identifier")), "pdm0")
    ck.eq("audio-hp identifier FourCC",
          fourcc(prop(child(aopaudio, "audio-hp"), "identifier")), "hpai")
    ck.eq("audio-lp-mic-in identifier FourCC",
          fourcc(prop(child(aopaudio, "audio-lp-mic-in"), "identifier")), "lpai")

    # --- PDM configuration, machine-specific, straight from the ADT ---------
    pdm = child(aopaudio, "audio-pdm2")
    ck.eq("PDM channelCount (internal mic array size)", int(prop(pdm, "channelCount")), 3)
    ck.eq("PDM channelsEnabled bitmap", int(prop(pdm, "channelsEnabled")), 0x7)
    ck.eq("PDM channelsSupported bitmap", int(prop(pdm, "channelsSupported")), 0x7)
    ck.eq("PDM bytesPerSample", int(prop(pdm, "bytesPerSample")), 2)
    ck.eq("PDM pdmFrequency", int(prop(pdm, "pdmFrequency")), 2400000)
    ck.eq("PDM pdmcFrequency", int(prop(pdm, "pdmcFrequency")), 24000000)
    ck.eq("PDM micTurnOnTimeMs", int(prop(pdm, "micTurnOnTimeMs")), 20)
    ck.eq("PDM micSettleTimeMs", int(prop(pdm, "micSettleTimeMs")), 50)

    # decimatorConfig points at one of the two dc-* nodes by phandle.  The
    # active one must be the 2.4 MHz table, matching pdmFrequency.
    dc24 = child(aopaudio, "dc-2400000")
    dc08 = child(aopaudio, "dc-800000")
    ck.eq("PDM decimatorConfig selects dc-2400000",
          int(prop(pdm, "decimatorConfig")), int(prop(dc24, "AAPL,phandle")))
    ck.eq("PDM decimatorConfigForHighPowerClks selects dc-2400000",
          int(prop(pdm, "decimatorConfigForHighPowerClks")),
          int(prop(dc24, "AAPL,phandle")))

    # Asahi hardcodes these as literals in sound/soc/apple/aop_audio.rs.  They
    # are per-machine ADT data, so a Windows driver can read them instead of
    # copying a GPL blob.
    r = prop(dc24, "ratios")
    ck.eq("dc-2400000 decimation ratios", [int(r.r0), int(r.r1), int(r.r2)], [0x0F, 0x05, 0x02])
    ck.eq("dc-2400000 filterLengths", int(prop(dc24, "filterLengths")), 0x00542C47)
    ck.eq("dc-2400000 identifier", fourcc(prop(dc24, "identifier")), "dc24")
    ck.eq("dc-2400000 latency", int(prop(dc24, "latency")), 15)
    coeff = prop(dc24, "coefficients")
    ck.eq("dc-2400000 coefficient blob length (bytes)", len(coeff), 400)
    ck.eq("dc-2400000 coefficient count (u32)", len(coeff) // 4, 100)

    r8 = prop(dc08, "ratios")
    ck.eq("dc-800000 decimation ratios", [int(r8.r0), int(r8.r1), int(r8.r2)], [5, 5, 2])
    ck.eq("dc-800000 filterLengths", int(prop(dc08, "filterLengths")), 0x00542C11)
    ck.eq("dc-800000 identifier", fourcc(prop(dc08, "identifier")), "dc08")

    # --- AOP ADMAC -----------------------------------------------------------
    ad = child(armio, "admac-aop-audio")
    ck.true("admac-aop-audio compatible", "admac,t602x" in compat(ad), str(compat(ad)))
    ck.eq("admac-aop-audio reg base", ad.get_reg(0)[0], AOP_ADMAC_BASE)
    ck.eq("admac-aop-audio reg size", ad.get_reg(0)[1], 0x34000)
    ck.eq("admac-aop-audio AIC line", int(list(prop(ad, "interrupts"))[0]), AOP_ADMAC_IRQ)
    ck.eq("admac-aop-audio irq-destination-index",
          int(prop(ad, "irq-destination-index")), AOP_ADMAC_IRQ_DEST_INDEX)
    ck.true("AOP ADMAC irq index differs from SIO ADMAC's (1)",
            AOP_ADMAC_IRQ_DEST_INDEX != 1)

    # --- AOP DART ------------------------------------------------------------
    dart = child(armio, "dart-aop")
    ck.true("dart-aop compatible", DART_T8110 in compat(dart), str(compat(dart)))
    ck.eq("dart-aop reg base", dart.get_reg(0)[0], AOP_DART_BASE)
    ck.eq("dart-aop page-size", int(prop(dart, "page-size")), DART_PAGE_SIZE)
    ck.eq("dart-aop AIC line", int(list(prop(dart, "interrupts"))[0]), AOP_DART_IRQ)

    # --- alc0: the capture front-end for the internal mic array -------------
    alc = child(armio, "alc0")
    ck.true("alc0 compatible", "alc,t602x" in compat(alc), str(compat(alc)))
    ck.eq("alc0 DMA parent is the AOP ADMAC",
          int(prop(alc, "dma-parent")), int(prop(ad, "AAPL,phandle")))
    ck.eq("alc0 AOP device-control id", fourcc(prop(alc, "function-aop-device-control-id")), "hpai")

    blob = prop(alc, "dma-channels")
    ids = []
    for i in range(len(blob) // 32):
        cid = struct.unpack_from("<I", blob, i * 32)[0]
        ids.append(None if cid == 0xFFFFFFFF else cid)
    ck.eq("alc0 uses AOP ADMAC channel 1 only (RX)", ids, [None, 1, None, 1])
    ck.true("alc0 capture channel is odd (=> DEV_TO_MEM)", ALC_ADMAC_CHANNEL % 2 == 1)

    mic = child(alc, "audio-leap-mic")
    ck.eq("audio-leap-mic device-uid", str(prop(mic, "device-uid")), "Digital Mic")
    sel = prop(mic, "input-data-selectors")
    ck.eq("audio-leap-mic input-data-selectors raw", bytes(sel), b"1imi2imi3imi")
    # FourCCs are stored little-endian: "1imi" reads back as "imi1".
    got = [bytes(sel[i:i + 4][::-1]).decode("ascii") for i in range(0, len(sel), 4)]
    ck.eq("audio-leap-mic channel FourCCs", got, ["imi1", "imi2", "imi3"])
    ck.eq("internal mic array is 3 channels", len(got), 3)

    # --- product/audio -------------------------------------------------------
    pa = path(adt, "/device-tree/product/audio")
    ck.eq("product/audio enabledChannels", int(prop(pa, "enabledChannels")), 0x7)
    ck.eq("product/audio supportedChannels", int(prop(pa, "supportedChannels")), 0x7)
    ck.eq("product/audio supports-secure-microphone",
          int(prop(pa, "supports-secure-microphone")), 1)
    # Per-unit factory speaker calibration, measured on THIS machine.  Recorded
    # for completeness only: nothing in this project drives the speakers.
    ts = prop(pa, "speaker-thiele-small")
    ck.eq("product/audio speaker-thiele-small entry count", len(ts.speakers), 6)


# ---------------------------------------------------------------------------
# Section: camera / ISP
# ---------------------------------------------------------------------------


def decode_segments(node):
    """Apple `segment-ranges` records are 32 bytes: phys u64, iova u64,
    vabase u64, size u32, pad u32.  Layout taken from m1n1
    proxyclient/m1n1/fw/isp/isp_base.py:305."""
    blob = prop(node, "segment-ranges")
    names = str(prop(node, "segment-names")).split(";")
    out = {}
    for i in range(len(blob) // 32):
        phys, iova, vabase, size = struct.unpack_from("<QQQI", blob, i * 32)
        out[names[i]] = {"phys": phys, "iova": iova, "vabase": vabase, "size": size}
    return out


def check_isp(adt, ck):
    armio = path(adt, "/device-tree/arm-io")
    isp = child(armio, "isp0")

    ck.eq("isp0 coproc window base", isp.get_reg(0)[0], ISP_COPROC_BASE)
    ck.eq("isp0 pmgr_east window base", isp.get_reg(1)[0], PMGR_EAST_BASE)
    ck.true("isp0 AIC line 569 present",
            ISP_AIC_IRQ in [int(x) for x in prop(isp, "interrupts")],
            str(list(prop(isp, "interrupts"))))
    ck.true("isp0 AIC line is BELOW the GIC carrier's 1019 limit (unlike audio)",
            ISP_AIC_IRQ < 1019)

    # J414s uses platform-id 7, NOT the 3 it would inherit from J314.
    ck.eq("isp0 sensor-type == Linux apple,platform-id", int(prop(isp, "sensor-type")),
          ISP_PLATFORM_ID)
    ck.eq("isp0 is the front (FaceTime) camera", int(prop(isp, "camera-front")), 1)

    # THE critical claim of drivers/AppleIsp/README.md section 0/7:
    # the firmware is placed by the Apple boot chain, not loaded by the OS.
    ck.eq("isp0 pre-loaded (firmware placed by iBoot, not request_firmware)",
          int(prop(isp, "pre-loaded")), 1)

    # --- the firmware carveout Mu must reserve ------------------------------
    segs = decode_segments(isp)
    ck.eq("isp0 segment names", sorted(segs.keys()), ["__DATA", "__TEXT"])
    text, data = segs["__TEXT"], segs["__DATA"]

    ck.eq("isp0 __TEXT physical base", text["phys"], 0x100009FC000)
    ck.eq("isp0 __TEXT size", text["size"], 0x934000)
    ck.eq("isp0 __TEXT IOVA", text["iova"], 0x0)
    ck.eq("isp0 __DATA physical base", data["phys"], 0x1000196C000)
    ck.eq("isp0 __DATA size", data["size"], 0x314000)
    ck.eq("isp0 __DATA IOVA", data["iova"], 0x934000)

    # Both segments must sit inside DRAM, or "reserve the carveout" is
    # meaningless.
    chosen = path(adt, "/device-tree/chosen")
    dram_base = int(prop(chosen, "dram-base"))
    dram_size = int(prop(chosen, "dram-size"))
    ck.eq("chosen dram-base", dram_base, DRAM_BASE)
    for name, s in (("__TEXT", text), ("__DATA", data)):
        ck.true("isp0 %s carveout lies inside DRAM" % name,
                dram_base <= s["phys"] and s["phys"] + s["size"] <= dram_base + dram_size,
                "0x%x+0x%x" % (s["phys"], s["size"]))
        ck.eq("isp0 %s carveout is DART-page aligned" % name, s["phys"] % DART_PAGE_SIZE, 0)
        ck.eq("isp0 %s size is DART-page aligned" % name, s["size"] % DART_PAGE_SIZE, 0)

    # The IOVA image is contiguous even though the physical backing is not.
    ck.eq("isp0 IOVA image is contiguous (__DATA starts where __TEXT ends)",
          text["iova"] + text["size"], data["iova"])
    total_iova = data["iova"] + data["size"]
    ck.eq("isp0 total firmware IOVA span", total_iova, 0xC48000)
    ck.true("isp0 firmware fits in apple,dart-vm-size", total_iova < ISP_DART_VM_SIZE)

    # Physical span Mu must keep out of the UEFI memory map.
    lo = min(text["phys"], data["phys"])
    hi = max(text["phys"] + text["size"], data["phys"] + data["size"])
    ck.eq("isp0 physical carveout span low", lo, 0x100009FC000)
    ck.eq("isp0 physical carveout span high", hi, 0x10001C80000)
    ck.true("isp0 physical carveout span is under 32 MB", hi - lo < 32 * 1024 * 1024,
            "0x%x" % (hi - lo))

    # --- the ISP DART --------------------------------------------------------
    # Asahi models this as THREE DARTs (isp_dart0/1/2, "all 3 must be kept in
    # sync").  The ADT models it as ONE node with six register windows.
    dart = child(armio, "dart-isp0")
    ck.true("dart-isp0 compatible", DART_T8110 in compat(dart), str(compat(dart)))
    ck.eq("dart-isp0 page-size", int(prop(dart, "page-size")), DART_PAGE_SIZE)
    ck.eq("dart-isp0 register window count (Asahi splits these into 3 DARTs)",
          len(prop(dart, "reg")), 6)
    # isp0's iommu-parent points at the DART's *mapper* child, not the DART
    # node itself; the mapper's `reg` is the stream/SID.  That reproduces
    # Asahi's `iommus = <&isp_dart0 0>` (stream 0).
    mapper = child(dart, "mapper-isp0")
    ck.eq("isp0 iommu-parent is dart-isp0/mapper-isp0",
          int(prop(isp, "iommu-parent")), int(prop(mapper, "AAPL,phandle")))
    ck.true("mapper-isp0 is an iommu-mapper",
            "iommu-mapper" in compat(mapper), str(compat(mapper)))
    ck.eq("isp0 DART stream id", int(prop(mapper, "reg")), 0)

    # apple,dart-vm-size = 0xa0000000 shows up as a DAPF range.
    spans = [int(e.end) - int(e.start) for e in prop(dart, "dapf-instance-0")]
    ck.true("dart-isp0 DAPF carries the 0xa0000000 VM window",
            ISP_DART_VM_SIZE in spans, str([hex(s) for s in spans]))

    # --- product/camera ------------------------------------------------------
    cam = path(adt, "/device-tree/product/camera")
    ck.eq("product/camera front 1080p max fps", int(prop(cam, "front-max-video-fps-1080p")), 60)
    ck.eq("product/camera front has no flash", int(prop(cam, "front-flash-capability")), 0)


# ---------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("adt", nargs="?", default=os.environ.get("AURORA_ADT_PATH"))
    ap.add_argument("--section", default="all", choices=["audio", "mic", "isp", "all"])
    args = ap.parse_args()

    if not args.adt:
        ap.error("ADT capture required: pass PATH or set AURORA_ADT_PATH")

    proxyclient = default_proxyclient()
    if str(proxyclient) not in sys.path:
        sys.path.insert(0, str(proxyclient))
    try:
        from m1n1.adt import load_adt
    except ImportError:
        print("FAIL: m1n1 proxyclient not importable; set "
              "AURORA_M1N1_PROXYCLIENT", file=sys.stderr)
        return 2

    try:
        with open(args.adt, "rb") as f:
            blob = f.read()
    except OSError as e:
        print("FAIL: cannot read ADT capture: %s" % e, file=sys.stderr)
        return 2

    import hashlib
    digest = hashlib.sha256(blob).hexdigest()
    adt = load_adt(blob)
    ck = Checker()

    sections = ["audio", "mic", "isp"] if args.section == "all" else [args.section]
    fn = {"audio": check_audio, "mic": check_mic, "isp": check_isp}
    for s in sections:
        fn[s](adt, ck)

    label = "+".join(sections)
    if ck.failed:
        print("apple-av-adt: FAIL (%s) -- %d passed, %d failed"
              % (label, ck.passed, len(ck.failed)))
        for f in ck.failed:
            print("   FAIL: %s" % f)
        return 1

    print("apple-av-adt: %s topology verified against live ADT %s (%d checks)"
          % (label, digest[:8], ck.passed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
