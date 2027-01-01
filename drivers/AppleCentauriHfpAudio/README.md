# AppleCentauriHfpAudio

Hands-free (HFP) voice for Bluetooth headsets on N1 (J813, J815): the audio
driver for the Windows hands-free HCI bypass. It moves the voice over SCO
through [AppleCentauriBluetooth](../AppleCentauriBluetooth/README.md), which
must be installed and started.

Nothing here has run on hardware yet.

## What it does

The Windows hands-free profile driver (BthHFEnum) handles the headset's
service-level connection: AT commands, call state, codec choice. The Centauri
transport tells the stack that voice is not carried over BTHX, so BthHFEnum
publishes a `GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS` interface for each
paired hands-free device and leaves the audio to a driver like this one.

- **Endpoints.** The driver is a root-enumerated MEDIA device with two fixed
  ACX circuits: "Hands-Free Headset" (render) and "Hands-Free Headset
  Microphone" (capture). Both are 16 kHz, mono, 16-bit PCM. ACX accepts circuits
  only while the device is being prepared, so the circuits are always there.
  Their jacks show plugged in only while the service-level connection of the
  headset that has the endpoints is up.
- **Headsets.** The bypass interface stays as long as the headset is paired,
  also when it is switched off. A PnP notification records the interfaces as
  they arrive and leave, up to four, and a work item opens every one of them.
  Opening does three things:
  - tells the profile driver this side can do 16 kHz, so it offers the headset
    mSBC next to CVSD;
  - reads the connection state;
  - keeps a connection-status request pending, which completes when the headset
    connects or disconnects.
- **Which headset.** The endpoints go to a headset that is connected. It keeps
  them until it disconnects. Another one then gets them once no stream is
  prepared any more, so a stream never moves to a different headset.
- **Two codings.** The endpoints stay at 16 kHz whatever the link carries, and
  each link is played by the air mode it came up with:
  - wideband (transparent air mode): mSBC frames, coded and decoded here with
    the codec of [AppleBcmBluetooth](../AppleBcmBluetooth). A lost packet is
    covered by the last frame, fading out, so the stream keeps its timing;
  - narrowband (CVSD): the controller converts to and from 8 kHz PCM, and a
    31-tap half-band filter takes that to and from 16 kHz.
- **Streaming.** Preparing either stream opens the voice link
  (`IOCTL_BTHHFP_STREAM_OPEN`, counted across both streams) and starts the
  pump. Releasing both closes the link and stops the pump. The pump is a system
  thread, woken every 4 ms by a high-resolution timer. On each pass it:
  1. moves the render ring into a render FIFO;
  2. reads the received SCO packets from the transport and answers each one
     with a packet of the same size from the render FIFO;
  3. moves the capture FIFO into the capture ring.

  The FIFOs fill to 30 ms before they are used and are trimmed back to 30 ms if
  they pass 100 ms, so the headset's clock and the audio engine's clock can
  drift apart without the delay growing.

`HfpScoCore.c` holds everything that does not need the kernel: the FIFOs, SCO
packet parsing and building, the link session with both codings, the rate
filter, the stream clock, and the render-packet checks. `tests/run-host-tests.sh` tests it on the host, also
under ASan and UBSan.

## Installing

Build it with `build-macos.sh`, sign the package, add it with `pnputil
/add-driver AppleCentauriHfpAudio.inf /install`, and create the device node
once:

```
devgen /add /bus ROOT /hardwareid "Root\AppleCentauriHfpAudio"
```

## Finding faults

- `VoiceLinkV1` (binary) in the device's key says what the last use of the
  endpoints carried, in 32-bit words: a magic, the last link's coding (1 CVSD,
  2 mSBC, 3 neither), links, packets received, damaged ones, mSBC frames
  decoded, frames that failed their check, frames covered for, packets sent,
  packets the transport refused, packets for another link, packets that could
  not be played.
- `NarrowbandOnly` (DWORD) = 1 in the service's `Parameters` key keeps every
  link at CVSD. It is read when a headset is opened, so restart the device after
  changing it.

## Not yet

- **Super-wideband speech (LC3).** Headsets that have it use mSBC here.
- **Headset volume and noise reduction (NREC).** These come through
  `IOCTL_BTHHFP_SPEAKER_SET_VOLUME`, `GET_VOLUMEPROPERTYVALUES` and
  `SET_NREC`. The endpoints have no volume node.
- **Per-headset endpoints.** The endpoints are not named after the headset or
  grouped with it in Settings. That needs one circuit device per headset
  instead of fixed circuits.
- **Two connected headsets.** Only one has the endpoints, and it keeps them
  while it stays connected. There is no way to choose the other one.
- **Retries.** A headset whose profile driver cannot be opened is not tried
  again until its interface goes away and comes back. A stream that was
  prepared when its headset disconnected stays silent and has to be restarted.
- **Stream status.** The driver does not use
  `IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE`. If the voice link drops while a
  stream runs, the stream plays into silence until it is restarted.
