# Apple AOP microphone driver

Capture-only KMDF/ACX driver for the internal PDM microphone array delivered by
the Apple Always-On Processor (`ACPI\NTAS0081`). This is separate from the MCA
speaker/headset complex and contains no render path.

## Status

- The ARM64 binary builds and links against ACX.
- Boot decision, AFK/EPIC, capture geometry, and telemetry cores are
  host-tested, including optional target-ADT verification.
- J316s (T6000) resource addresses and microphone settings were checked
  against the live macOS device tree. Windows capture remains unverified.
- The only advertised format is the measured AOP stream contract: 48 kHz,
  three interleaved 32-bit floating-point channels.

## PDM coefficients

The front end is configured from one of two sources, in this order:

1. the ACPI `APDM` buffer method, which is the machine's own ADT data passed
   through by Mu;
2. the compiled-in table verified against the J316s and J414s device trees.

`AOPA.asl` does not emit `APDM` today, because filling it in means transcribing
the `dc-2400000` `coefficients` property out of a private ADT capture. So on
every machine this driver has seen, the fallback is what gets used, and
`IOCTL_NTASI_AOP_GET_PDM_PARAMS` reports `FromAcpi = 0`.

The ACPI read is implemented anyway. The moment a generator for `APDM` exists,
a machine whose coefficients differ picks them up without a driver rebuild;
leaving the read unwritten would mean silently configuring the wrong front end
on the first machine that is not this one. Either source is validated against
`filterLengths` before anything is configured, so a blob is not trusted for
having come from firmware.

## Ownership and safety

Only one runtime owner may control the AOP mailbox, SRAM, and AFK endpoints.
Until `AppleAopBus` owns that lifecycle and enumerates audio/sensor children,
standalone AOP function drivers must not be published together.

The driver checks the AOP DART before RTKit or AFK startup. J316s uses T6000
stream 0 for the AOP and stream 7 for capture ADMAC. Both streams must already
be in bypass for the driver to supply physical DMA addresses. Translated,
disabled and unsupported configurations remain available for telemetry.

With the J316s resource layout and a usable DMA path, the default boot policy
is automatic attach or cold start. Set the J316s device parameter
`J316sBootPolicy` to DWORD 3 to measure without writes. J414s continues to use
`BootPolicy` from the INF. The driver publishes the ACX circuit after AFK
discovers the audio service and microphone configuration succeeds.

## Architecture

- `AppleAopAudio.c`, `.h`, `.inx`: KMDF/ACX resources and stream integration.
- `AppleAopHw.c`, `AppleAopAcx.c`: hardware runtime and ACX circuit.
- `AppleAopBootCore.c`: attach/cold-start/refusal planning.
- `AppleAopAfkCore.c`, `AppleAopAudioCore.c`: AFK/EPIC transport and service
  codecs.
- `AppleAopCaptureCore.c`: stream and ADMAC planning.
- `AppleAopSleepCore.c`: the AOP's side of a SoC sleep (endpoint SLEEP, AP
  idle, and the way back), after Linux `aop.rs`.
- `AppleAopHandoverCore.c`: a new driver version goes on with the running AOP.
- `AppleAopIoctl.h`: read-only telemetry contract.

Start telemetry is signature-bearing V3 with a sampled bitmap. Unsampled zero
values are reported as absent, configuration echoes are distinguished from
hardware readbacks, and the decoder derives field offsets from the C header.

On the T8142 profile, where Aura is set up to sleep the SoC in Modern Standby,
the driver puts the AOP's endpoints to sleep for the SoC sleep gate. This happens
only when the display is off, no stream or clock is running, and the amps are
idle. The driver-key DWORD `SocSleep` overrides Aura: 0 turns it off, 1 on. State
and counters are published as `AppleAopSleepV1` on the device key.

### Updating the driver while Windows runs

The AOP starts once per hardware reset. On the T8142 profile the driver pauses
it when Windows takes the device away and leaves a record of the session in the
volatile key `Handover` of its service, which only the system can open. The next
driver reads the record, deletes the key, wakes the AOP and goes on, so an update
needs no restart. If that is not possible (the running driver is older than this,
or the AOP does not answer), the device reports that it needs a restart.
`HandoverPause`, `HandoverResult` and `HandoverWakeFailures` in
`Parameters\Telemetry` say what happened. On the other profiles the running driver
refuses to go and the installer asks for a restart. A latched speaker fault goes
along on every profile.

## Build and test

```sh
drivers/AppleAopAudio/tests/run-host-tests.sh
drivers/AppleAopAudio/build-macos.sh
tools/driver package aop-audio
```

No Apple firmware is stored here. Wire formats are clean-room C
reimplementations of documented Asahi/Aura behavior; see source headers and
`LICENSES.md` for provenance.
