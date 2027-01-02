# Apple ISP camera driver

ARM64 AVStream capture minidriver (`0.3.42.1` in `AppleIsp.inx`) for Apple
Silicon ISP coprocessors, binding the four ACPI hardware IDs plus a root
bring-up ID:

- `ACPI\AURAISP0` — unified live-ADT ISP node (`T8142` M5, `T6050` M5 Pro/Max)
- `ACPI\NTAS0090` — legacy `T6020` (M2 Pro / J414s)
- `ACPI\AURA6037` — `T6030` / `T6031` / `T6034` (M3 Pro / M3 Max)
- `ACPI\AURA8190` — `T8152` (M6 / J804)
- `ROOT\AURORA_ISP` — root-enumerated bring-up ID

It discovers the active SoC via live ADT (`AppleIspAdtCore.h`, failing closed
on unsupported silicon or headless desktop Macs — see
[`FAILURE-MODES-isp-adt.md`](FAILURE-MODES-isp-adt.md)), brings the
coprocessor up, configures a capture channel, runs the buffer-exchange loop,
and delivers NV12 (and RGB32 on supported paths) frames to Media Foundation and
DirectShow clients.

## Status

| Area | State |
| --- | --- |
| ARM64 AVStream binary | Built and linked against `ks.sys` (`build-macos.sh`, `/INTEGRITYCHECK`). |
| Shared runtime (`AppleIspDirect`), live-ADT router (`AppleIspAdtCore.h`), & ANE MLVNR (`AppleIspAne.c`) | Implemented and host-tested (`tests/run-host-tests.sh`). |
| **M5 (`T8142` ISP17a + IMX958: J813 / J815 / J704)** | **Hardware-verified** — streams FaceTime HD NV12 frames to Windows Media Foundation & Camera app (`AppleIspT8142.c`), with Desk View, 60 fps, board-aware setfiles, and ANE MLVNR. |
| **M5 Pro / Max (`T6050` ISP17c + IMX958: J714s)** | Supported (`AppleIspT6050.c`) — non-overlapping PMGR group-1 domains, 4-level T8110 v2 DART + DAPF, H17 `0x290`-byte handshake, capture watchdog, ANE MLVNR peer doorbell, and `isp_2226_02XX`/`01XX` setfile loading. |
| **M6 (`T8152` RTKit v12 + IMX958: J804)** | Supported (`AppleIspT8152.c`) — `iop-isp,ascwrap-v8` + Gen3 DART (`16` `_CRS` windows), Exclave PIODMA (`piostate=4`), IMX958 config 7 (`3040x2880`), raw `isp_2224_01XX.dat` loading, and secure CIL privacy LED. |
| **M3 Pro / Max (`T6030` / `T6031` / `T6034` ISP15 + IMX558: J514s / J516c)** | Supported (`AppleIspT6031.c`, `>=9` `_CRS` windows, `ACPI\AURA6037`) — consumes optional `isp_1921_01XX.dat` setfile (`0x19210106` BE). |
| **M2 Pro (`T6020` / `ACPI\NTAS0090`: J414s)** | Legacy 8-window `_CRS` backend (`AppleIspHw.c`); topology checked against ADT fixture, hardware capture unverified. |
| Desk View camera (`T8142`) | Second camera, "Apple Desk View Camera", 1920x1440: full active IMX958 frame on config 7 (`3040x2880`) paired with `AuroraDeskViewMft` lens dewarp + overhead homography. One of the two cameras can run at a time. Test: `isp-capture.exe --desk-view`. |
| 60 fps (`T8142`) | NV12 1920x1080, 1280x720 and 640x480 from the sensor's single-exposure 60 fps configuration (config 7 without MLVNR). Listed after the 30 fps modes. Test: `isp-capture.exe --60fps`. |
| Camera plug-ins (`AuroraCameraMft.dll`) | Registers both `AuroraCameraMft` (FaceTime: noise filter + Center Stage) and `AuroraDeskViewMft` (Desk View: ultra-wide dewarp + overhead homography + zoom), see [Camera plug-in](#camera-plug-in). |

The driver stays loaded after a staged bring-up failure so its telemetry can be
read, and the pin refuses to leave ACQUIRE with the phase number it stopped at
rather than hanging.

## What the first hardware boot measures

Telemetry **version 3** (`NTASI_ISP_TELEMETRY_VERSION = 3u`, private KS
property set `{0D5B2F21-9E31-4F7A-9C2E-4B1F1C9A5D80}`, property 0) reports
**seventeen** ordered bring-up/streaming phases after `NtasiIspPhaseUnstarted`
(`NtasiIspPhaseResourcesMapped` = 1 through `NtasiIspPhaseFirstFrameRendered`
= 17, `NtasiIspPhaseCount` = 18), six frame-loop counters, the luma instrument
(added in v2), and stream-loss/restart counters `StreamsLost` and
`StreamsRestarted` (added in v3). The frame-loop counters are separate because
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

`effects/` builds a single Device MFT DLL (`AuroraCameraMft.dll`) that
`AppleIsp.inx` registers as **two** COM classes when effects are enabled:

- **`AuroraCameraMft`** (`{F999BBEE-2FF7-4A10-B82A-5D106EC6523A}`), attached
  to the FaceTime camera (`AppleIsp.Interface`): temporal/spatial noise filter
  and automatic framing (Center Stage) on NV12 frames.
- **`AuroraDeskViewMft`** (`{4A7F2E18-9C63-4B5D-A81E-3C9B2F4D7E10}`), attached
  to the Desk View camera (`AppleIsp.DeskView.Interface`): queries
  `NTASI_ISP_PROPSETID_DeskView` (`{0D5B2F22-9E31-4F7A-9C2E-4B1F1C9A5D80}`) for
  hardware capability and optical intrinsics and applies ultra-wide lens dewarp
  and overhead homography (`effects/desk-view.c`, supporting both NV12 and
  RGB32) plus optional noise filtering and manual zoom.

| Effect | Windows switch | Default |
| --- | --- | --- |
| Noise filter over time and neighbours | `KSPROPERTY_CAMERACONTROL_EXTENDED_VIDEOTEMPORALDENOISING`: auto, on, off | auto: on up to 30 fps |
| Automatic framing (FaceTime) / manual zoom (Desk View) | `KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW` ("Automatic framing" in Settings) or a fixed window up to 3x | off |

- On FaceTime, both effects work on NV12 while RGB32 passes through unchanged;
  on Desk View, lens dewarp and zoom handle both NV12 and RGB32.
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

Windows remembers `CameraDeviceMftClsid` on both the FaceTime and Desk View
interfaces when a package is removed or an older one is installed, and then no
program can open the camera (`0x80040154`). The package without the plug-in
deletes `CameraDeviceMftClsid` on both interfaces (`;plain` `DelReg` rules). A
package from before the plug-in does not: install the one without the plug-in
first, or uninstall the camera in Device Manager and scan for new hardware.

`camera-mft-test.exe [DLL folder] [portrait.gray WIDTH HEIGHT]` plays the camera
and the camera service (covering both `AuroraCameraMft` and `AuroraDeskViewMft`):
setup, switches, format changes, stop, shutdown, time per picture, and with a
portrait (8-bit grey, raw) whether the view follows it.

`camera-app-test.exe FOLDER plain|effects` runs on the Mac and uses both cameras
through Media Foundation like any program: every format, the noise filter on and
off, a fixed window, Desk View, and automatic framing. It leaves its log and a
few pictures in FOLDER.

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
On legacy targets where the AIC line does not fire, a 4 ms poll drains
`BUF_T2H`; `PollTimerActive` in telemetry says which one is doing the work.

### How long a start may take

`CH_START` is answered only after the firmware has started its whole pipeline.
Meanwhile it asks for dozens of buffers, 16 KiB to 8 MiB each. The driver gives
it single 16 KiB pages, which the DART makes one buffer of: to find 256 KiB in
one run Windows may have to search all memory, and that took 5 s of one start.
Only without such pages it still asks for a run. The 3 s limit of a command therefore counts from the last buffer
the firmware got, and 15 s is the limit for the whole start. Firmware that is
dead still ends the start after 3 s. The log has one line per start:
`CH_START ms=` (all of it) `sm=` (buffers) `smms=` (time spent on them) `bufms=`
(time spent on the stream's own buffers before) `nopages=` (how often there were
no pages), in hex.

### When the firmware stops

Firmware that dies under a stream says nothing: the pictures just stop. The
service thread notices when none has come for 2 s (5 s for the first one)
although the firmware has its buffers, loads the firmware again and starts the
stream again, while the program keeps its pin. It sees a gap of about 3 s. A
program that does not read, or a machine that slept, is not a loss. After three
restarts the driver gives up, until pictures have come for a minute or the
camera is opened again; from the second restart on it leaves the neural noise
reduction out. `isp-capture` prints `lost=` and `restarted=`, and the log has
`STREAM_LOST` and `STREAM_GAVE_UP`.

`tests/stream-loss` runs the frame loop, the pin states and the restart as they
are against a model of the firmware, with many orders of events.

## ANE MLVNR and safety contract

- **ANE MLVNR (`AppleIspAne.c`):** On direct-hardware H17 targets (`T8142`,
  `T6050`), the driver attaches to the `AppleAne` peer endpoint and loads
  `ispane-<target-type>.afpp` networks to enable neural video noise reduction
  (sensor config `7`). If `AppleAne` or the `.afpp` file is absent, or after a
  stream/firmware failure with the peer attached, it fails open to non-MLVNR
  (config `8`, sharpness `0x80`).
- **Legacy `T6020` IMX558 config pin:** `CISP_CMD_CH_CAMERA_CONFIG_SELECT`
  remains pinned to `0` (`ConfigIndexPinned = 1`) on legacy `T6020` where ANE
  MLVNR is not wired. This restriction is enforced by `AppleIspCore`,
  `AppleIspCmdCore`, target ACPI, and host tests.
- **DART ownership:** On legacy `T6020`, the driver adopts the inherited SID-0
  page tables across all three ISP DART instances and broadcasts invalidations
  without replacing a live inherited domain. Direct-hardware backends
  (`T6030`/`T6031`/`T6034`, `T8142`, `T6050`, `T8152`) program only host-owned
  streams (leaving exclave/bypass SIDs intact) and configure DAPF windows.

## Architecture

- `AppleIsp.c`, `.h`, `.inx`: AVStream filter/pin descriptors (FaceTime + Desk
  View), formats, configuration, Desk View capability property, and v3
  telemetry property.
- `AppleIspAdtCore.h`: pure-C11 live-ADT M1–M6 discovery and fail-closed
  backend routing (see [`FAILURE-MODES-isp-adt.md`](FAILURE-MODES-isp-adt.md)).
- `AppleIspDirect.c`, `.h`: shared direct-hardware runtime (PMGR, live ADT
  snapshot, setfile loader, buffer lifecycle, backend vtable).
- `AppleIspAne.c`: ANE peer endpoint integration for MLVNR.
- `AppleIspT6031.c`: `T6030` / `T6031` / `T6034` (M3 Pro/Max, ISP15 + IMX558)
  direct backend.
- `AppleIspT8142.c`: `T8142` (M5, ISP17a + IMX958) direct backend (Desk View,
  60 fps, MLVNR).
- `AppleIspT6050.c`: `T6050` (M5 Pro/Max, ISP17c + IMX958) direct backend.
- `AppleIspT8152.c`, `.h`: `T8152` (M6, RTKit v12 + Gen3 DART + Exclave PIODMA
  + IMX958) backend.
- `AppleIspHw.c`, `AppleIspDart.c`, `AppleIspStream.c`: legacy `T6020` power,
  coprocessor, DART, and AVStream frame-loop runtime.
- `AppleIspCore.c`, `AppleIspBootCore.c`, `AppleIspCmdCore.c`,
  `AppleIspIpcCore.c`, `AppleIspIovaCore.c`, `AppleIspStreamCore.c`: portable
  pure-C cores for topology, boot planning, CISP/IPC codecs, T8110 DART PTEs,
  buffer-list matching, and luma instrumentation.
- `effects/`: `AuroraCameraMft.dll` (`AuroraCameraMft` + `AuroraDeskViewMft`).
- `tools/`: `isp-capture.c`, `camera-mft-test.cpp`, `camera-app-test.cpp`.
- `tests/`: portable host suites (`Core`, `IpcCore`, `CmdCore`, `BootCore`,
  `IovaCore`, `StreamCore`, `AdtCore`, `power_teardown`, `stream-loss`) and
  optional live-ADT topology verification.

The telemetry property (v3) reports seventeen ordered phases from resource
mapping through first rendered frame, plus failure status, observed firmware
mapping, sensor identity, preset count, frame-loop/luma stats, and stream-loss
recovery counters.

## External calibration setfiles

Apple ISP sensor calibration setfiles are proprietary firmware data and are not
redistributed in this repository. Run `tools\stage-aurora-vendorfw.ps1` on
Windows to verify and stage the `ESP:\vendorfw\firmware.tar` bundle created by
`aurora-installer` into `C:\Windows\System32\drivers\aurora-firmware\`.

Per-SoC search order and fixup rules (verified against backend source):

- **`T8142` (M5 / IMX958, `AppleIspT8142.c`):** chooses search order from live
  ADT `target-type`, applying the idempotent H17 lens-shading stride fixup
  (`ntasi_isp_setfile_fixup_h17`, needed for `2224` files; `2226` files pass
  through unchanged):
  - `j813`: `aurora-firmware\apple\isp_2224_01XX.dat` -> `isp_2226_02XX.dat` -> `isp_2226_01XX.dat` -> `apple\isp_2224_01XX.dat` -> `apple-isp-imx958-setfile.bin`
  - `j815`: `aurora-firmware\apple\isp_2226_02XX.dat` -> `isp_2224_01XX.dat` -> `isp_2226_01XX.dat` -> `apple\isp_2224_01XX.dat` -> `apple-isp-imx958-setfile.bin`
  - `j704`: `aurora-firmware\apple\isp_2226_01XX.dat` -> `isp_2226_02XX.dat` -> `isp_2224_01XX.dat` -> `apple\isp_2224_01XX.dat` -> `apple-isp-imx958-setfile.bin`
- **`T6050` (M5 Pro/Max / IMX958, `AppleIspT6050.c`):** searches
  `aurora-firmware\apple\isp_2226_02XX.dat` -> `isp_2226_01XX.dat` ->
  `isp_2224_01XX.dat` -> `apple\isp_2226_02XX.dat` -> `apple\isp_2224_01XX.dat`
  -> `apple-isp-imx958-setfile.bin`, applying `ntasi_isp_setfile_fixup_h17`.
- **`T8152` (M6 / IMX958, `AppleIspT8152.c`):** searches
  `aurora-firmware\apple\isp_2224_01XX.dat` -> `apple\isp_2224_01XX.dat` ->
  `apple-isp-imx958-setfile.bin` and loads the raw setfile **without**
  `ntasi_isp_setfile_fixup_h17`.
- **`T6030` / `T6031` / `T6034` (M3 Pro/Max / IMX558, `AppleIspT6031.c`):**
  searches `aurora-firmware\apple\isp_1921_01XX.dat` ->
  `apple\isp_1921_01XX.dat` -> `apple-isp-imx558-setfile.bin` (magic
  `0x19210106` BE).
- **`T6020` legacy (M2 Pro / IMX558, `AppleIspHw.c`):** does not load a setfile
  (`CalibrationLoaded = 0`); frames arrive without lens-shading or colour
  calibration.

On all direct backends, missing setfiles are non-fatal: the driver logs an
informational notice and continues stream initialization (`CalibrationLoaded = 0`).

## Remaining work (legacy `T6020` J414s)

1. Boot once on J414s and read the last completed phase. If
   `NtasiIspPhaseFirmwareMappingVerified` was not reached, the fix is in Mu's
   memory map, not here.
2. Open the camera and read the six frame-loop counters against the table
   above.
3. On legacy `T6020`, `CalibrationLoaded` stays `0` (IMX558 setfile loading is
   currently wired only in `AppleIspT6031.c` for M3 Pro/Max), so uncalibrated
   colour/lens-shading is expected and is not a bug in the frame loop.

## Build and test

```sh
drivers/AppleIsp/tests/run-host-tests.sh
tools/driver build isp
tools/driver package isp
```

The private ADT fixture is optional and no host test contacts hardware.
