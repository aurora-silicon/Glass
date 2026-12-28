/** @file
  J414s AOP (Always-On Processor) lid angle sensor ACPI device.

  This historical ACPI example describes the hinge-angle sensor exposed by
  the AOP coprocessor as the "las" EPIC service. The standalone lid-angle
  driver has been retired. Keep this example separate from the active AOP
  device described below.

  The three memory windows are listed in the original resource order.

    0: aop ASC (coprocessor control), 0x2a6400000 + 0x6c000
    1: aop SRAM / mmio window,        0x2a6c00000 + 0x250000
    2: aop_dart (T8110),              0x2a6808000 + 0x4000

  The first three windows of AOPA.asl, byte for byte.  There is deliberately no
  fourth window because the sensor does not use the audio DMA ring.

  > ### THIS DEVICE AND \_SB.AOPA ARE MUTUALLY EXCLUSIVE
  > NTAS0081 (AppleAopAudio, the internal microphone array) and NTAS0082
  > describe THE SAME coprocessor, the same ASC mailbox and the same SRAM
  > aperture.  **Publish exactly one of them per firmware build.**  Two drivers
  > each running an RTKit handshake against one mailbox will corrupt each
  > other's message sequence and neither will come up.  This is the same
  > constraint AppleSmc (NTAS0032) and AppleSmcGpio (NTAS0052) already have,
  > and the same reason: one mailbox, one owner.
  >
  > A shared AOP bus driver can own the coprocessor and enumerate one
  > PDO per EPIC service, as in the Linux AOP driver.

  THE MAILBOX IS NOT A FOURTH WINDOW.  /arm-io/aop-mbox is at 0x2a6408000,
  which is window 0 + 0x8000 and already inside it; the driver derives the
  mailbox pointer rather than taking an overlapping resource.

  > #### Address trap on the `aop` node -- the inverse of the usual rule
  > `aop.get_reg(2)` returns 0x4a6c00000, which is WRONG.  The raw ADT `reg`
  > value is 0x2a6c00000, already above the `arm-io` range base, so the range
  > translation double-adds 0x2_0000_0000.  This project's standing advice is
  > "use get_reg(), not the raw reg"; that advice is wrong for this node.
  > tools/verify-j414s-av-adt.py asserts the disagreement so it cannot be
  > silently "fixed".  See integration/hardware/m2-pro/aop-audio/AOPA.asl.

  NO INTERRUPT IS PUBLISHED.  The AOP's AIC lines are 613/614/615/616
  (mailbox), 628 (dart-aop) and 631 (admac-aop-audio).  Every one is below
  1019, so they are legal GSIVs under the GIC carrier and would need no CSRT
  ALI2 alias.  They are omitted anyway for the same reason AOPA.asl omits them:
  the GIC carrier's declared SPI count is not something this file can verify,
  and a _CRS the interrupt arbiter cannot satisfy stops the device from
  starting at all.  The driver's entire bring-up polls the ASC mailbox, and its
  RX rings are drained by a 50 ms WDF timer.  A lid angle does not need better
  than 50 ms, so unlike an audio ring there is no real cost to that choice.

  NO POWER DOMAIN.  The `aop` node's `clock-gates` and `power-gates` are both
  empty and there is no `ps_aop` in t602x-pmgr.dtsi, so there is nothing to
  raise before touching the block.

  Provenance:
    Linux drivers/iio/common/aop_sensors/aop_las.rs
      ("Apple AOP lid angle sensor driver", compatible "apple,aop-las";
       the whole decode is `message[1] as u32`)
    Linux drivers/soc/apple/aop.rs:722-744
      (register_service maps the announce name b"las" -> the "las" child;
       the only other names it knows are b"aop-audio" and b"als")
    Linux drivers/soc/apple/aop.rs:412-413
      (EPIC category REPORT 0x00 / subtype FAKEHID_REPORT 0xc4 carries samples)
    Linux arch/arm64/boot/dts/apple/t602x-die0.dtsi:441-443
      (las { compatible = "apple,t6020-aop-las", "apple,aop-las"; },
       a child of aop@2a6c00000; T6020 is the J414s SoC)
    Linux arch/arm64/boot/dts/apple/t602x-j414-j416.dtsi:18
      -> t600x-j314-j316.dtsi:588-602 (&aop_mbox, &aop_dart, &aop_admac and
       &aop all set to "okay"; the `las` child inherits that)
    all at Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd
    m1n1 src/dart.c (T8110 TCR bit assignments, MIT)
    Windows SDK 10.0.26100.0 Include/shared/hidusage.h:2176, :2501 and
      Include/shared/sensorsdef.h:110 (the hinge-angle HID and sensor contract)
    The pinned live-ADT capture sha256 93d96b4a..., asserted by
      tools/verify-j414s-av-adt.py (the AOP block addresses; the `las` service
      itself has no ADT node -- it is a firmware service announcement)

  SAFETY: this device is a READER.  Its driver issues no EPIC calls at all --
  aop_las.rs does not either -- so it cannot reconfigure, power down or
  otherwise disturb the coprocessor that the microphone array and the ambient
  light sensor also live on.  Nothing in this file should ever grow a property
  that changes that.

  SPDX-License-Identifier: GPL-2.0-only OR MIT
**/

DefinitionBlock ("LIDA.aml", "SSDT", 0x02, "Apple", "J414LIDA", 0x00000001)
{
    Scope (\_SB)
    {
        Device (LIDA)
        {
            Name (_HID, "NTAS0082")
            Name (_UID, Zero)
            Name (_CCA, One)

            Name (_CRS, ResourceTemplate ()
            {
                // 0: aop ASC control block.  CPU_CONTROL is at +0x44 and the
                // ASC mailbox at +0x8000; both are inside this window.
                QWordMemory (
                    ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000002A6400000,
                    0x00000002A646BFFF,
                    0x0000000000000000,
                    0x000000000006C000
                    )
                // 1: aop SRAM.  The firmware image is already placed here by
                // the Apple boot chain; the two u32 at +0x22c and +0x230 hold
                // the offset and length of the bootargs blob.
                QWordMemory (
                    ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000002A6C00000,
                    0x00000002A6E4FFFF,
                    0x0000000000000000,
                    0x0000000000250000
                    )
                // 2: dart-aop, apple,t8110-dart, page-size 16384.  Only stream
                // 0 (the AOP itself) matters here; stream 10 is the AOP ADMAC,
                // which this driver never touches.  The driver INSPECTS this
                // window and refuses to publish a shared buffer unless stream 0
                // is in bypass -- the AFK ring is DMA'd through it, and a
                // translating stream would make the physical address handed to
                // GETBUF_ACK point at somebody else's memory.
                QWordMemory (
                    ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000002A6808000,
                    0x00000002A680BFFF,
                    0x0000000000000000,
                    0x0000000000004000
                    )
            })

            //
            // Descriptive properties for verification tooling and for the
            // interrupt work deliberately not done here.  None is a _CRS
            // resource and none can make this driver write to the sensor.
            //
            Name (_DSD, Package ()
            {
                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                Package ()
                {
                    // The EPIC service.  MATCHED BY NAME, NEVER BY ENDPOINT
                    // NUMBER: m1n1's own two endpoint tables disagree about
                    // what 0x24 is -- proxyclient/m1n1/fw/aop/client.py:13
                    // calls it ALS, proxyclient/hv/trace_aop.py:231 calls it
                    // LAS -- which is exactly why aop.rs scans 0x20..0x2e and
                    // keys off the announcement string.
                    Package () { "ntasp,aop-epic-service-name", "las" },
                    Package () { "ntasp,aop-afk-endpoint-first", 0x20 },
                    Package () { "ntasp,aop-afk-endpoint-count", 0x0F },
                    Package () { "ntasp,aop-epic-report-category", 0x00 },
                    Package () { "ntasp,aop-epic-fakehid-subtype", 0xC4 },
                    Package () { "ntasp,aop-epic-announce-subtype", 0xC0 },
                    Package () { "ntasp,aop-epic-header-size", 0x28 },

                    // The sample.  aop_las.rs:22 in its entirety.
                    Package () { "ntasp,las-angle-payload-offset", 1 },
                    Package () { "ntasp,las-angle-payload-width", 1 },
                    // ASSUMED, NOT MEASURED.  Asahi registers the channel as
                    // IIO_ANGL with IIO_CHAN_INFO_RAW and publishes no scale,
                    // so upstream does not state the unit -- only that the byte
                    // tracks the hinge.  The driver's ScaleNumerator /
                    // ScaleDenominator / ScaleOffsetCentidegrees parameters
                    // correct it without a rebuild, and its telemetry records
                    // observed_raw_min / observed_raw_max so one session
                    // settles it.
                    Package () { "ntasp,las-angle-unit", "degrees-assumed" },
                    // Nothing is sent to start reporting.  aop_las.rs's probe()
                    // contains no epic_call at all; compare aop_als.rs, which
                    // must upload a calibration blob and set an interval.
                    Package () { "ntasp,las-enable-required", Zero },

                    // AIC lines, published as data rather than as _CRS
                    // Interrupt() descriptors.  All below 1019, so no CSRT
                    // ALI2 alias would be required.  See the header.
                    Package () { "ntasp,aop-aic-mailbox-0", 613 },
                    Package () { "ntasp,aop-aic-mailbox-1", 614 },
                    Package () { "ntasp,aop-aic-mailbox-2", 615 },
                    Package () { "ntasp,aop-aic-mailbox-3", 616 },
                    Package () { "ntasp,aop-aic-dart", 628 },
                    Package () { "ntasp,aop-interrupts-published", Zero },
                    Package () { "ntasp,aop-csrt-ali2-required", Zero },

                    // Coprocessor facts, identical to AOPA.asl.
                    Package () { "ntasp,aop-mailbox-offset", 0x8000 },
                    Package () { "ntasp,aop-cpu-control-offset", 0x44 },
                    Package () { "ntasp,aop-cpu-run-bit", 0x10 },
                    Package () { "ntasp,aop-bootargs-ptr-offset", 0x22C },
                    Package () { "ntasp,aop-bootargs-size-offset", 0x230 },
                    Package () { "ntasp,aop-power-domain", "none" },
                    Package () { "ntasp,aop-firmware-preloaded", One },
                    Package () { "ntasp,aop-preboot-owner", "unknown" },
                    Package () { "ntasp,aop-dart-stream-aop", 0 },
                    Package () { "ntasp,aop-dart-page-size", 16384 },

                    // The exclusion, stated as data so a build check can see
                    // it.  Publishing both this device and \_SB.AOPA gives two
                    // drivers one mailbox.
                    Package () { "ntasp,aop-exclusive-with", "NTAS0081" },

                    // Windows model.
                    Package () { "ntasp,las-windows-model", "vhf-hid-sensor" },
                    Package () { "ntasp,las-hid-usage-page", 0x20 },
                    Package () { "ntasp,las-hid-usage", 0xE4 },
                    Package () { "ntasp,las-hid-data-field", 0x5E1 },
                    Package () { "ntasp,las-write-path", "none" }
                }
            })

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }
        }
    }
}
