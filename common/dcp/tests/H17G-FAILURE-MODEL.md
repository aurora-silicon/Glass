# H17G (J813 / M5) swap codec: failure model

Written before `AppleDcpIomfbV26Core.c`. The codec is the first piece of the
J813 DCP display path for AppleDisplay and the embedded AppleAgxWddm display.
It only builds and parses byte records; it owns no session, mapping, timer or
MMIO. The reference is public aurora-silicon/linux e50ba38
(`iomfb_template.c`, `iomfb_h17p.[ch]`, `plane.c`), hardware-tested on J813.

## How the firmware would see a wrong record

Every item below has either been seen on hardware in the Linux bring-up or
follows directly from the record layout.

1. Wrong record size. A408 in-length is exactly 0xe9c, out 0xc; A406 is
   0x10 in, 0x8 out. A short or long record is decoded as a different call
   or rejected, and later calls queue behind it.
2. H17G is the unserialized template record, not the H17P wire. Surfaces start
   at +0x58a (H17P wire: +0x588). Using the H17P serializer shifts every field.
3. Missing H17G surface shift. Inside each 0x22c surface, bytes from +3 move
   to +1 (no is_tearing_allowed / is_premultiplied on the wire) and the last
   two bytes are zero. Without it the firmware reads the format two bytes late
   and rejects the swap as an unsupported format.
4. Missing tail shift. surf_iova and everything after it sit two bytes earlier
   (surf_iova[0] at +0xe38, not +0xe3a). Without it every IOVA is read two
   bytes off (bogus DMA address, DART fault) and the null-flag block is
   misaligned (layers verified that are not present).
5. Missing constants. flags1 = 0x34865202 (+0x40), flags2 = 4 (+0x48), and the
   two pre-swap-id counters 2 (+0x50) and 3 (+0x78) are required on every swap.
6. swap_id not taken from the A406 reply, or reused. The firmware ties the
   submit and the D590 completion to it.
7. swap_completed differing from swap_enabled. They must be equal.
8. Brightness written to the DAC words (+0x32f..+0x33b). H17G ignores them;
   brightness must use the H17P encoding: activation +0x354 (u32 1, three 1
   bytes, u16 1), binary64 nits +0x35e, ceiling pair +0x36e/+0x376, unity at
   +0x37e and +0x3e6, DAC block zeroed.
9. Non-exact binary64. Integer nits must be encoded exactly (no FP in the
   kernel). An off-by-one exponent is a 2x brightness error.
10. Brightness 0 on an ordinary present. Linux sends no update rather than 0
    when no level is known; a 0-nit present turns the backlight off.
11. Blank that is not the Linux clear swap. DPMS off on H17G is a black,
    surface-free swap with background bit + slots 0..2 updated, bg 0xff000000,
    all surfaces null, unknown pointer/output null, backlight 0 nits. Using
    setPowerState(0) instead freezes the panel until reboot (A473 off times
    out and the following on is never answered). The codec must not offer a
    power-off record at all.
12. Unvalidated geometry. Zero or oversize width/height, stride not a multiple
    of 64 or smaller than width*4, buffer size overflow, a source rectangle
    outside the surface, a zero destination, or scaling beyond 2x down / 4x
    up make the firmware fault or reject. Validate before writing anything.
13. IOVA not in the scanout aperture or zero for a present layer. The disp0
    DART range is [0x100_0000_0000, 0x110_0000_0000); a raw physical address
    is never a valid IOVA. The codec checks a nonzero, 64-byte-aligned, 42-bit
    IOVA with no wrap; the platform checks the exact DART range and mapping.
14. A present plane in a slot that is not enabled, or an enabled slot with
    a present plane missing its surface. J813 scans the primary plane out on
    IOMFB surface 2 (DT apple,iomfb-surfaces = <0 0 1 0>), so slot 0 alone
    would update the wrong layer.
15. Completion misread. D590 carries 0x730 bytes with swap_id at +0. Another
    tag or length is not a completion; a completion is an observation only and
    never permission to release a surface mapping.
16. Partial output on error. A failed pack must leave the destination
    unchanged so a half-built record is never queued.
17. Unaligned or overlapping buffers. Records are marshalled byte by byte;
    input structs must not overlap the output.

## Tests that catch each

The host test builds the reference record by running the same steps Linux
runs (copied test-only from the MIT option of the Linux driver, against the
Linux structures preprocessed for DCP_FW_VERSION(26, 6, 0)) and compares the
codec output byte for byte: blank (1, 3, 5, 6, 7, 8, 11), present with and
without brightness in slot 2 and slot 0 (2-10, 14), several nits values
including powers of two and 500 (9), rejection cases (12, 13, 14, 16), reply
and completion parsing (1, 6, 15). The real end-to-end test is the hardware
run, which this file does not replace.
