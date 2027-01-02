# AppleCentauriHfpAudio

Hands-free (HFP) voice audio driver for Bluetooth headsets on Apple N1 Macs
(`T8142` `j813`/`j815`, `T6050`/`T6051` `j714s`+, and `T8152` `j804`;
`DriverVer = 0.1.2.0`, HWID `Root\AppleCentauriHfpAudio`). Implements the
Windows hands-free HCI-bypass audio side and moves SCO/eSCO voice packets
through [AppleCentauriBluetooth](../AppleCentauriBluetooth/README.md)
(`\Device\AppleCentauriBluetooth`), which must be installed and started.

## Status

Merged into the shipping `wireless-centauri` SKU driver set
(`tools/profiles/families.json`, PRs `#151` and `#334`, HVCI/DCH-clean). The
portable audio and packet core (`HfpScoCore.c` plus the shared integer mSBC
codec in `../AppleBcmBluetooth/AppleBcmBtHfpCore.c`) is verified by
`tests/run-host-tests.sh` under ASan and UBSan (31-tap half-band filter
response, wideband mSBC and narrowband CVSD round-trips across six SCO packet
sizes, packet-loss concealment, jitter FIFOs, stream clock, and render gate).
`j804` (`T8152`) awaits physical hardware sign-off, and dedicated end-to-end
live voice-call measurements on N1 silicon remain lighter than A2DP/LE
Bluetooth qualification.

## What it does

The Windows hands-free profile driver (`BthHFEnum`) handles the headset's
service-level connection: AT commands, call state, and codec choice.
`AppleCentauriBluetooth` tells the stack that voice is not carried over BTHX
(`ScoSupportHCIBypass`), so `BthHFEnum` publishes a
`GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS` interface for each paired
hands-free device and delegates audio transport to this driver.

- **Endpoints.** Root-enumerated `MEDIA` ACX device with two fixed circuits:
  `"Hands-Free Headset"` (render) and `"Hands-Free Headset Microphone"`
  (capture), both 16 kHz mono 16-bit PCM. ACX accepts circuits only during
  `PrepareHardware`, so both circuits stay registered and their jacks report
  plugged in only while the bound headset's service-level connection is up.
- **Headsets.** The bypass interface persists for as long as a headset is
  paired (even when powered off). A PnP notification tracks arrivals and
  removals (up to 4 paired headsets) and a work item opens each interface to:
  - advertise 16 kHz capability (`IOCTL_BTHHFP_DEVICE_INDICATE_AUDIO_DEVICE_CAPABILITIES`)
    so the profile driver offers mSBC alongside CVSD;
  - query initial connection state;
  - keep a `IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE` request pending
    for connect/disconnect transitions.
- **Active headset selection.** The first connected headset claims the
  endpoints and keeps them until it disconnects; another connected headset
  takes over only once no stream is prepared (`hfp_pick_headset`), so a running
  stream never jumps between headsets.
- **Two codings.** Endpoints remain fixed at 16 kHz regardless of air mode:
  - **Wideband (transparent air mode):** mSBC frames coded and decoded with the
    portable integer codec from [AppleBcmBluetooth](../AppleBcmBluetooth/AppleBcmBtHfpCore.c).
    Lost packets are concealed using the previous frame fading out to preserve
    capture timing.
  - **Narrowband (CVSD):** the controller converts between CVSD and 8 kHz PCM,
    and a 31-tap half-band filter resamples 8 kHz ↔ 16 kHz.
- **Streaming.** Preparing either stream opens the voice link
  (`IOCTL_BTHHFP_STREAM_OPEN`, reference-counted across render and capture) and
  starts a `LOW_REALTIME_PRIORITY` pump thread woken every 4 ms by a
  high-resolution `EX_TIMER`. Each pass:
  1. moves the ACX render ring into the render FIFO;
  2. trades SCO packets with `AppleCentauriBluetooth` (`IOCTL_CEN_BT_SCO_STATE`,
     `READ`, `WRITE`), answering each received packet with one of matching size
     from the render FIFO;
  3. moves the capture FIFO into the ACX capture ring.

  Both jitter FIFOs prime to 30 ms (`HFP_FIFO_TARGET`) before draining and trim
  back to 30 ms if they exceed 100 ms (`HFP_FIFO_LIMIT`), bounding latency
  under clock drift between the headset and the host audio engine.

`HfpScoCore.c` contains the portable non-WDK core (FIFOs, SCO packet parsing
and framing, link session with CVSD/mSBC codings, 31-tap rate filter, stream
clock, and render-packet gate). Run `drivers/AppleCentauriHfpAudio/tests/run-host-tests.sh`
for host + ASan/UBSan checks.

## Building and installing

Build individually with `drivers/AppleCentauriHfpAudio/build-macos.sh` or as
part of any N1 Mac SKU profile via `tools/driver profile build <sku>` (included
by the `wireless-centauri` trait). Sign the package, install with
`pnputil /add-driver AppleCentauriHfpAudio.inf /install`, and create the root
device node once:

```powershell
devgen /add /bus ROOT /hardwareid "Root\AppleCentauriHfpAudio"
```

(Or use the repo's idempotent SetupAPI helper built from
`tools/root-devnode/ensure-root-devnode.c`.)

## Diagnostics and tunables

- **`VoiceLinkV1` (`REG_BINARY`, 12 ULONGs in the device key):** Records the
  last session — magic (`0x31564843`, `"CHV1"`), last link coding (`1` CVSD,
  `2` mSBC, `3` other), links, packets received, damaged packets, mSBC frames
  decoded, CRC errors, concealed frames, packets sent, packets refused by the
  transport, foreign-handle packets, and unsupported-coding packets.
- **`NarrowbandOnly` (`REG_DWORD` = `1` in the service's `Parameters` key):**
  Advertises narrowband-only capability so every link negotiates CVSD. Read
  when a headset interface is opened; restart the device after changing.

## Not yet implemented

- **Super-wideband speech (LC3):** Headsets supporting LC3 negotiate mSBC.
- **Headset volume and noise reduction (NREC):** `IOCTL_BTHHFP_SPEAKER_SET_VOLUME`,
  `GET_VOLUMEPROPERTYVALUES`, and `SET_NREC` are not handled; endpoints expose
  no volume node.
- **Per-headset endpoints:** Endpoints use fixed names rather than per-headset
  circuit devices grouped under the paired device in Settings.
- **Multi-headset switching:** Only one connected headset owns the endpoints at
  a time with no manual selector.
- **Open retries and stream-drop notifications:** A headset whose profile
  interface fails to open is not retried until it re-arrives;
  `IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE` is not used, so a mid-stream voice
  link drop plays silence until the stream restarts.
