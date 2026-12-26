# Apple ISP camera driver

ARM64 AVStream capture minidriver for the Apple ISP coprocessor
(`ACPI\NTAS0090`). It brings the coprocessor up, configures a capture channel,
runs the buffer-exchange loop, and delivers NV12 frames to Media Foundation and
DirectShow clients.

## Status

| Area | State |
| --- | --- |
| ARM64 AVStream binary | Built and linked against `ks.sys` (`build-macos.sh`). |
| Shared runtime (`AppleIspDirect`) & backend vtable | Implemented and host-tested (`tests/run-host-tests.sh`). |
| **J813 (`T8142` ISP17a + IMX958)** | **Hardware-verified** — streams FaceTime HD NV12 frames to Windows Media Foundation & Camera app (`isp_2224_01XX.dat`). |
| Desk View camera (`T8142`) | Second camera, "Apple Desk View Camera", 1920x1440: the lower window of the full sensor picture, as on Linux. One of the two cameras can run at a time. Test: `isp-capture.exe --desk-view`. Not run on hardware yet. |
| 60 fps (`T8142`) | NV12 1920x1080, 1280x720 and 640x480, from the sensor's single-exposure 60 fps configuration, without MLVNR, as on Linux. Listed after the 30 fps modes. Test: `isp-capture.exe --60fps`. Not run on hardware yet. |
| Camera plug-in | `AuroraCameraMft.dll`: noise filter and automatic framing (Center Stage) in every camera program, see [Camera plug-in](#camera-plug-in). Passes `camera-mft-test.exe`; not run in the Windows camera service yet. |
| **J516c (`T6031` ISP15 + IMX558, `AURA6037`)** | **Active bring-up** — driver loads (`State=Running`), consumes `isp_1921_01XX.dat`, full capture streaming validation ongoing. |
| **J414s (`T6020` / `NTAS0090`)** | Topology checked against ADT fixture; hardware capture unverified. |

The driver stays loaded after a staged bring-up failure so its telemetry can be
read, and the pin refuses to leave ACQUIRE with the phase number it stopped at
rather than hanging.

## What the first hardware boot measures

Telemetry version 2 reports seventeen ordered phases and six frame-loop
counters. The counters are separate rather than one "frames" number because
each gap between them names a different bug:

| Reading | Meaning |
| --- | --- |
| `BuffersSubmitted` > 0, `BuffersReturned` == 0 | The firmware never finished a frame: wrong pool type, dead sensor, or `CH_START` did nothing. |
| `BuffersReturned` > 0, `FramesRendered` == 0 | Buffers come back flagged something other than `RENDER`. Their contents are not an image. |
| `FramesRendered` > 0, `FramesDelivered` == 0 | Frames are arriving and nothing is reading them: no KS client, or `Process` is not being called. |
| `ReturnsUnmatched` > 0 | A returned IOVA matched no slot. The low-32-bit match rule went wrong and nothing downstream can be believed. |
| `LumaMean` == 0 with `LumaMax` == 0 | Frames arrive full of zeroes: the firmware returned buffers it never wrote. |
| `BesWidth`/`BesHeight` != the mode's output size | The crop/output configuration did not take. |

## Camera plug-in

`effects/` holds a Device MFT: the Windows camera service loads
`AuroraCameraMft.dll` for the FaceTime camera and passes every picture through
it, so all programs get the effects. The Desk View camera has no plug-in.

| Effect | Windows switch | Default |
| --- | --- | --- |
| Noise filter over time and neighbours | `KSPROPERTY_CAMERACONTROL_EXTENDED_VIDEOTEMPORALDENOISING`: auto, on, off | auto: on up to 30 fps |
| Automatic framing: finds the faces and follows them with a closer view | `KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW` ("Automatic framing" in Settings) or a fixed window up to 3x | off |

- Both work on NV12. The RGB32 formats pass through unchanged.
- The filter, the window follower and the scaler give the same bytes as
  [camera-denoise](https://github.com/aurora-silicon/camera-denoise) on Linux.
  Keep the arithmetic the same in both.
- `face-find.c` runs the YuNet face model (`face-model.h`, made from the ONNX
  file by `face-model.py`) without a machine learning library.
- One thread, no GPU: 1080p takes about 3 ms a picture for the noise filter and
  3 ms more for framing on an M5.
- An effect that fails leaves the picture as the camera made it.

The plug-in needs llvm-mingw (`AURORA_LLVM_MINGW_BIN`). Without it, or with
`AURORA_CAMERA_EFFECTS=0`, `build-macos.sh` builds the package without it; that
package is also the way back if the plug-in makes trouble.

`camera-mft-test.exe [DLL folder] [portrait.gray WIDTH HEIGHT]` plays the camera
and the camera service: setup, switches, format changes, stop, shutdown, time
per picture, and with a portrait (8-bit grey, raw) whether the view follows it.

`camera-app-test.exe FOLDER plain|effects` runs on the Mac and uses both cameras
through Media Foundation like any program: every format, the noise filter on and
off, a fixed window and automatic framing. It leaves its log and a few pictures
in FOLDER.

## The frame loop

There is no capture command that returns a frame. The host gives the firmware a
list of buffers on `BUF_H2T` and the firmware hands them back on `BUF_T2H`. Two
pools travel on it and they are not interchangeable: pool type 0 carries the
statistics blocks the firmware fills for its own 3A loops, and pool type 9
(T6020 sets `.scl1`) carries the NV12 frames.

Three facts in that loop are easy to get wrong and each fails silently:

- A returned buffer matches on the **low 32 bits** of its IOVA only. A 64-bit
  comparison matches nothing and streaming stops after one pool's worth of
  frames with no error anywhere.
- The `BUF_T2H` acknowledgement carries `ISP_IPC_BUFEXC_FLAG_ACK`. This is the
  one channel in the IPC layer whose acknowledgement has a payload flag; a bare
  ACK is accepted by the ring and then ignored.
- Submitting more buffers than the pool config declared makes the firmware
  **time out** rather than error. The meta pool and the render pool have
  different depths, so they are two numbers, not one. `C_ASSERT`s in
  `AppleIsp.h` keep the declarations, the slot tables and the builder's
  ceilings in agreement.

Frames are copied into client buffers rather than rendered into them directly:
a DART page is 16 KiB and a Windows ARM64 page is 4 KiB, so a client allocation
cannot be DART-mapped without four physically adjacent host pages per PTE,
which nothing promises. That copy is ~3 MiB per frame at 30 fps.

Exactly one thread touches a firmware ring outside `AppleIspCommandSend`. The
interrupt, the poll timer and the `Process` handler all only set an event.
Interrupt 569 is connected but has never been observed to fire on this machine,
so a 4 ms poll is what actually drains `BUF_T2H`; `PollTimerActive` in telemetry
says which one is doing the work.

## Required safety contract

`CISP_CMD_CH_CAMERA_CONFIG_SELECT` must remain `0` for the current IMX558
target. Other presets enable an ML noise-reduction path that requires an Apple
Neural Engine driver. This restriction is enforced by the core, command
builder, target ACPI, and host tests.

The live target describes one ISP DART node containing three translation
instances plus SMMU/DAPF windows. The driver adopts the inherited SID-0 page
tables, shares one IOVA space, and broadcasts invalidations to all three DART
instances. It does not replace a live inherited domain.

## Architecture

- `AppleIsp.c`, `.h`, `.inx`: AVStream filter/pin descriptors, formats,
  configuration, and telemetry property.
- `AppleIspHw.c`: power, coprocessor, IPC, and CISP runtime.
- `AppleIspDart.c`: inherited-domain validation, mapping, and TLB broadcast.
- `AppleIspCore.c`, `AppleIspBootCore.c`: topology and boot planning.
- `AppleIspCmdCore.c`, `AppleIspIpcCore.c`: command and ring codecs.
- `AppleIspIovaCore.c`: T8110 table/leaf descriptor handling.
- `AppleIspStreamCore.c`: buffer-list codec, the low-32-bit return match, and
  the luma instrument.
- `AppleIspStream.c`: frame surfaces, the service thread, and the KS `Process`
  handler.
- `tests/`: portable suites and optional target-ADT verification.

The telemetry property reports fourteen ordered phases from resource mapping
through `CH_START`, plus the failure status, observed firmware mapping, sensor
identity, and preset count. Interrupt 569 is optional; all first-light waits
have bounded polling fallbacks.

## External calibration setfile (T8142 / IMX958)

Apple ISP sensor calibration setfiles are proprietary firmware data and are not
redistributed in this repository. Run `tools\stage-aurora-vendorfw.ps1` on
Windows to verify and stage the `ESP:\vendorfw\firmware.tar` bundle created by
`aurora-installer` into `C:\Windows\System32\drivers\aurora-firmware\`.

`AppleIsp` searches for the IMX958 setfile (magic `0x22240106` BE) in order:

```text
C:\Windows\System32\drivers\aurora-firmware\apple\isp_2224_01XX.dat
C:\Windows\System32\drivers\apple\isp_2224_01XX.dat
C:\Windows\System32\drivers\apple-isp-imx958-setfile.bin
```

Raw `aurora-installer` / macOS `isp_2224_01XX.dat` files work drop-in: the
driver applies the clean-room, idempotent H17 lens-shading row-stride fixup
(`ntasi_isp_setfile_fixup_h17`) before issuing `CH_SET_FILE_LOAD`. If no
setfile is present, the driver logs an informational notice and continues
camera bring-up without failing stream initialization.

## Remaining work

Everything below is a hardware measurement, not code:

1. Boot once and read the last completed phase. If
   `NtasiIspPhaseFirmwareMappingVerified` was not reached, the fix is in Mu's
   memory map, not here.
2. Open the camera and read the six frame-loop counters against the table
   above.
3. `CalibrationLoaded` is 0 in this revision: the IMX558 setfile is
   Apple-proprietary and is not shipped. Frames still arrive, without
   lens-shading or colour calibration, so a washed-out picture is expected and
   is not a bug in the frame loop.

## Build and test

```sh
drivers/AppleIsp/tests/run-host-tests.sh
tools/driver build isp
tools/driver package isp
```

The private ADT fixture is optional and no host test contacts hardware.
