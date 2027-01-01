/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_EDID_CORE_H
#define ASI_APPLE_DISPLAY_EDID_CORE_H

/*
 * J414s synthesized-EDID core, host-testable seam.
 *
 * The J414s panel has NO real EDID: it is an internal eDP panel whose
 * identity comes from DCP TimingElements/the ADT, not from a DDC EDID
 * (Asahi drivers/gpu/drm/apple/dcp.c:1020-1042 -- eDP connector inferred
 * from the DT panel node; EDID reads exist only for external DPAVSERV
 * displays).  Windows still needs one: without an EDID, BasicDisplay's
 * monitor has neither aspect ratio nor physical size, Windows composes at
 * 4:3 (measured: 2618 px pillarboxed in the 3024 px buffer) and pins DPI at
 * 96 (WIP.md:60-74, root-caused 2026-07-28).
 *
 * Mu's SimpleFbDxe therefore synthesizes a 128-byte EDID 1.4 block
 * (SimpleFbBuildEdid, SimpleFbDxe.c:184-257, Mu clone
 * mu-j414s-10core-alias37 commit 62e52ef "feat(display): publish a
 * synthesized panel EDID"), publishing vendor "APP" product 0x1414 -- the
 * live monitor PnP instance DISPLAY\APP1414 seen bound to the inbox monitor
 * driver (build/m2-pro-readiness/logs/run-input-smbios-FINAL.log).
 *
 * THIS MODULE IS A BYTE-EXACT MIRROR of that firmware function, quirks
 * included, so the WDDM KMD's DxgkDdiQueryDeviceDescriptor reports the
 * identical EDID and Windows keeps the identical monitor identity, mode,
 * and DPI when the KMD replaces BasicDisplay.  Reproduced verbatim, not
 * "fixed":
 *   - byte 20 = 0x95: bit7 digital + interface DisplayPort; the color-depth
 *     bits (6:4 = 001) actually mean 6 bpc per EDID 1.4 even though the
 *     firmware comment says 8 bpc.  Kept byte-exact; it is metadata only.
 *   - chromaticity bytes are the stock sRGB block, not the panel's P3.
 *   - pixel clock is TRUNCATED to 10 kHz units, not rounded.
 *   - descriptors 3 and 4 are dummy (tag 0x10); no range-limits block.
 * Divergence from the firmware EDID is a host-test failure, not a tuning
 * knob.
 *
 * Pure C11, no WDK/UEFI dependency, no dynamic allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleDisplayModeCore.h"

#define ASI_DISP_EDID_SIZE 128u
#define ASI_DISP_EDID_HDR_SIZE 256u

/* Identity constants (SimpleFbDxe.c:203-206). "APP" packs to 0x0610
 * big-endian (5-bit letters: A=1,P=16,P=16). */
#define ASI_DISP_EDID_VENDOR_BYTE0 0x06u
#define ASI_DISP_EDID_VENDOR_BYTE1 0x10u
#define ASI_DISP_EDID_PRODUCT      0x1414u /* -> monitor HWID DISPLAY\APP1414 */

/* Monitor name text, 13-byte field: "Apple Panel" + 0x0A + space padding
 * (SimpleFbDxe.c:246-249). */
#define ASI_DISP_EDID_NAME "Apple Panel"

/*
 * Build the 128-byte EDID for an active geometry of width x height pixels
 * on a width_mm x height_mm panel.  The detailed timing descriptor uses the
 * caller-supplied refresh rate and the same reduced-blanking arithmetic as
 * Mu.  Fails closed
 * (ASI_DISP_ERR_RANGE) if any field would not fit its EDID encoding
 * (active/blank/mm 12 bits, pixel clock 16 bits, cm sizes 8 bits).
 */
int asi_disp_edid_build_at_refresh(uint32_t width, uint32_t height,
                                     uint32_t width_mm, uint32_t height_mm,
                                     uint32_t refresh_hz,
                                     uint8_t out[ASI_DISP_EDID_SIZE]);

/* Compatibility wrapper for generic inherited/external paths: 60 Hz. */
int asi_disp_edid_build(uint32_t width, uint32_t height, uint32_t width_mm,
                          uint32_t height_mm, uint8_t out[ASI_DISP_EDID_SIZE]);

/* The canonical J414s compatibility EDID: build(3024, 1964, 302, 196, 60).
 * The native 120 Hz timing is advertised separately through VidPN/DCP. */
int asi_disp_edid_build_j414s(uint8_t out[ASI_DISP_EDID_SIZE]);

/* Preserve the sRGB primaries and compatibility timing; no CTA PQ block. */
int asi_disp_edid_build_sdr10(uint32_t width, uint32_t height,
                              uint32_t width_mm, uint32_t height_mm,
                              uint8_t out[ASI_DISP_EDID_SIZE]);

/* Build a 256-byte EDID 1.4 + CTA-861 Rev 3 extension block advertising
 * 10 bpc Display P3 primaries, BT.2020 colorimetry, and ST 2084 (PQ) HDR
 * static metadata for Liquid Retina XDR mini-LED panels (J516c). */
int asi_disp_edid_build_hdr_p3(uint32_t width, uint32_t height,
                               uint32_t width_mm, uint32_t height_mm,
                               uint32_t peak_nits, uint32_t max_fall_nits,
                               uint8_t out[ASI_DISP_EDID_HDR_SIZE]);

/* ---- Validation / parsing (for host tests and the KMD self-check) ---- */

/* Header (00 FF FF FF FF FF FF 00), version 1.4, zero extension count, and
 * checksum (bytes sum to 0 mod 256). */
int asi_disp_edid_validate(const uint8_t *edid, size_t len);

/* Decode bytes 8-9 into a 3-letter PnP vendor code + trailing NUL
 * (out[4]).  Fails if any letter decodes outside 'A'..'Z'. */
int asi_disp_edid_vendor(const uint8_t *edid, size_t len, char out[4]);

/* Little-endian product code from bytes 10-11. */
int asi_disp_edid_product(const uint8_t *edid, size_t len, uint16_t *out);

/* Windows monitor hardware ID, "DISPLAY\" + vendor + %04X product
 * (uppercase hex), e.g. "DISPLAY\APP1414".  out_cap must be >= 16. */
int asi_disp_edid_monitor_hwid(const uint8_t *edid, size_t len, char *out,
                                 size_t out_cap);

/* Decode the first detailed timing descriptor back into a timing struct
 * plus the DTD's mm image size.  Fails on a non-timing descriptor. */
int asi_disp_edid_dtd_parse(const uint8_t *edid, size_t len,
                              struct asi_disp_timing *timing, uint32_t *width_mm,
                              uint32_t *height_mm);

/* Extract the monitor name descriptor (tag 0xFC) text with the 0x0A
 * terminator and space padding stripped.  out_cap must be >= 14. */
int asi_disp_edid_name(const uint8_t *edid, size_t len, char *out, size_t out_cap);

#endif
