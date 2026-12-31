<!-- SPDX-License-Identifier: MIT -->
# A video on its own display layer: failure modes (written before the code)

## Facts this rests on

- Windows shows a video in one of two ways. DWM draws it into the desktop
  with the GPU, once per video frame, or it hands the video's own buffer to
  the display driver as a second plane (`MaxPlanes` >= 2). Then the GPU does
  nothing for a frame.
- In a plane list, layer 0 is the top plane. For DWM that is the desktop, with
  premultiplied alpha and a hole where the video shows. Layer 1 lies under it.
  Black lies under everything.
- The 27.x display firmware scales and converts a 4:2:0 picture itself and
  puts an alpha desktop over it (`common/display`, failure model V1-V15).
  Every layer has to be at least 32 x 32 pixels, stay on the panel, and be
  scaled by at most 4x up or 2x down. A layer outside these limits crashes the
  firmware, so the library refuses it before the first mailbox word.
- A swap names every layer it shows. A layer left out is off. One swap is in
  flight at a time on this path.
- Windows may change one plane and leave the other out of the call. The plane
  that is left out stays on the screen as it is.
- Each plane has its own `PresentId`. Windows waits for each of them.
- Display buffers come from one pool of physical memory. The three desktop
  buffers and the two snapshot buffers take most of it.
- The display side can map eight buffers of up to 32 MiB at a time. Six are
  free for this.
- A driver that offers two planes gets every picture as a plane list, the
  desktop alone too: first in `DxgkDdiPresent`, with the flag
  `FlipWithMultiPlaneOverlay`, then in the flip. In that call the plane list
  takes the place of the allocation list (a union).

## Change

With the driver key's DWORD `AgxwVideoPlane` = 1 (default 0) and a display
that takes a video, the driver offers Windows a second plane for NV12 and
P010. A queued flip carries, besides the desktop, what happens to the video:
keep, show, hide. The flip worker keeps the shown video as its own state and
names it in every swap. A flip that changes only the video shows the last
desktop again.

`core/agxw_video_plane.c` holds the decisions: storage, colour, what a plane
list means, whether two queued flips fit into one swap, which layers a VSync
reports. `km/` holds the buffers and the locking.

## Failure modes

### Desktop

- **P1** The switch is off and something still changes. Guard: every new path
  starts from a stored video operation; with the switch off none is ever
  stored, the caps are the old ones, the pool has the old size. Sign: the
  record says `enabled 0` and any other counter is not 0.
- **P2** The desktop covers the video: the hole is drawn, but the desktop is
  sent as an opaque format. Guard: a pair is accepted only with an 8-bit ARGB
  desktop with alpha blending. Sign: a black rectangle where the video is.
- **P3** With two planes offered, DWM presents the desktop alone but still
  marked as alpha-blended. If that is refused, the desktop stops. Guard: layer
  0 alone is accepted with either blend mode. Over black, premultiplied colour
  is already the right colour, so alpha may be ignored.
- **P4** A 10-bit desktop has two alpha bits that the display ignores. Guard:
  a pair with a 10-bit desktop is refused; DWM draws the video itself.
- **P5** A video-only flip has no desktop to show, because none was shown yet
  or it was taken back. Guard: the flip goes through the blank path and the
  video is dropped. It is completed either way.

### Video

- **P6** Geometry the firmware cannot take. Guard: `asi_disp_video_layer_rects`
  decides in the check and again when the flip is queued, the library a third
  time. Windows hands over any 32-bit rectangle, so all of the arithmetic is
  64-bit and pictures and modes over 16384 pixels are refused. Sign:
  `library_refused` in the record is not 0.
- **P7** Windows was told yes and the flip then fails. A failure from
  `SetVidPnSourceAddressWithMultiPlaneOverlay3` is a bugcheck. Guard: once the
  list is well-formed, trouble with the video never fails the call. The frame
  is dropped (the last one stays) and its `PresentId` is still completed.
  Sign: `dropped`.
- **P8** The colours are off: studio range shown as full range or the wrong
  matrix. Guard: the colour space of the plane picks format and matrix; one
  that is not in the table is refused in the check. PQ is refused.
- **P9** The storage layout differs between the driver that draws and the one
  that shows: a green or sheared picture. Guard: one function computes stride,
  chroma offset and size from format and dimensions, both sides use the same
  rule, and an allocation smaller than the result is refused.
- **P10** The video stays on the screen after its window is gone. Guard: a
  plane list with layer 1 disabled hides it, a flip through the old
  single-plane call hides it, and so do a mode change, a stop and a blank.
- **P11** The GPU still writes the buffer that is about to be shown. Guard:
  the worker holds the flip for the video's pending writes as it does for the
  desktop's.

### Present

- **P25** `DxgkDdiPresent` refuses the plane list. Then no picture is ever
  presented: DWM gives up its device, starts again, and the desktop stays
  black, with nothing wrong in the flips. Guard: with the switch on, a plane
  list is taken. Sign: `presents_refused`, with the flags and the reason.
- **P26** The plane list is read as an allocation list, or the other way
  round: a read past the end of the structure. Guard: the flag decides before
  either is read, and a call that is a copy or a redirected flip as well is
  refused.
- **P27** A plane that is turned off has no allocation. If the list is refused
  for that, the desktop stops when a video is closed. Guard: only a plane that
  is on needs one; a list with nothing on it is taken.
- **P28** A plane names an allocation that is gone or that the panel cannot
  read. Guard: each plane that is on passes the check the source of an
  ordinary flip passes, under the same lock.
- **P29** The packet keeps the private data of an older one and is run as a
  copy. Guard: the private data is cleared, as for an ordinary flip.
- **P30** With the switch off, a plane list is suddenly taken. Guard: it is
  still refused by the flag check (P1).

### Memory

- **P12** The video takes the pool and the desktop's next buffer cannot be
  made: no desktop after a mode change. Guard: with the switch on the pool
  grows by a fixed share, and video buffers may use no more than that share.
  Sign: `pool_refused` counts; the user mode driver then makes an ordinary
  buffer and DWM draws the video.
- **P13** A video buffer is unmapped or freed while the panel still reads it:
  a display fault, and the picture is gone until a restart. Guard: retirement,
  eviction and aperture removal ask the same question for the video as for the
  desktop (shown, in flight, or about to be shown), and the library refuses to
  unmap a surface it shows. Taking a shown video away keeps the desktop, but only
  one that is still mapped: a desktop without a handle is not shown again.
- **P14** All six maps are in use. Guard: a retired surface is evicted and the
  map tried again; if there is none, the frame is dropped.
- **P15** A flip slot is released on another path than the worker's (stop,
  power-on, a revoked allocation, a coalesced flip) and the reference on the
  video stays: the allocation can never be destroyed. Guard: one function
  takes the video out of a slot, and every release goes through it. A flip put
  back in the queue has decided its video already; if it still held the
  reference, the merge with an older flip would overwrite it. So the reference
  ends with the decision: a flip that says "keep" names no picture.
- **P16** The same reference is given back twice, by the slot and by the
  pending swap: the allocation is freed too early. Guard: the reference
  belongs to the slot only. The worker moves it out before the state is copied
  into the pending entry.

### Order and timing

- **P17** The `PresentId` of one plane is not reported. DWM waits for ever and
  the desktop freezes. Guard: a completion reports both layers it carried;
  a report that could not be delivered is kept per layer and sent again.
- **P18** A plane that did not change is reported again. Guard: a layer is
  reported only if the flip had a `PresentId` for it.
- **P19** Desktop and video both change at 60 Hz as two calls per VSync. With
  one swap in flight each gets half the rate. Guard: two neighbouring queued
  flips that touch different planes go into one swap. Two flips of the same
  plane never do: each frame is shown.
- **P20** The merged flip loses something: a `PresentId`, a reference, or the
  order (a show and then a hide). Guard: a merge needs one flip that changes
  only the desktop and one that changes only the video, so nothing is
  overwritten; it is refused if either is a blank, an immediate flip or waits
  for a GPU write.
- **P21** The library refuses the pair and the worker tries again for ever, 25
  times per flip. Guard: a refusal of the layers is a different status from a
  busy display. On a refusal the video is dropped and the desktop is shown
  alone, once.
- **P22** The worker is asked to show a video flip that was put back into the
  queue (a GPU write, a busy display). Guard: the video leaves the slot only
  when the swap is certain to be tried; a flip that is put back still has it.

### Both halves

- **P23** The kernel driver offers the plane but the user mode driver is old,
  or the other way round. Guard: a feature bit in the adapter identity. The
  user mode driver asks for display memory for a video only if the bit is
  set; the check refuses a video that is not in display memory.
- **P24** Nobody can tell from a test run why DWM did not use the plane.
  Guard: the driver writes one record to its registry key: what was offered,
  asked and refused, with the last refused pair in full.
