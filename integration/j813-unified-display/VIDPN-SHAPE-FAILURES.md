# J813 unified VidPN target shape

The replay exercises the unified AppleAgxWddm display library. Run
`python3 -I vidpn-shape-run.py --out NEW_DIR` with the same WDK, SDK and
LLVM installation used for the driver. Set `AURORA_ASAHI_WORKSPACE` to
the workspace containing `build/deps`. The output includes the extracted
driver code, input hashes, per-case traces, and a `result.json` verdict.
This offline model cannot qualify a Mac or replace a Windows boot.

Failure modes updated before the post-retirement replay repair. A stale
standalone driver path, build flag, or removed source helper can prevent
the real unified code from running. A stale board model can choose the
wrong EDID dimensions, refresh, or raster. A stale host mode limit can
reject legitimate scaled modes. Source checks, driver preprocessing,
and a sanitized replay must all succeed on the current library. The
negative controls must each fail their intended assertion.

Evidence each item leans on (dxgkrnl cannot run on the host, so its rules are
modelled one row per hardware observation, AppleDisplayDirectDmmTests.c:6-20):
display-only + explicit target: STATUS_GRAPHICS_INVALID_FREQUENCY (J813 boot
73, J414s 0.5.1.0); display-only + NOTSPECIFIED: accepted, commits
(BasicDisplay on the J813; AppleDisplay 0.7.1.0 boots 84-86: target add 0,
monitor set 2 modes, 1 match); full WDDM2 + NOTSPECIFIED: INVALID_FREQUENCY
(AppleAgxWddm 0.1.155); full WDDM2 + explicit: accepted, commits (0.1.221+);
BML commits only with a monitor mode equal to the target field for field
(0.1.210/0.1.221); two equal monitor modes at 60 Hz: endless reconstruction
(.268/.269, AppleDisplay.c RecommendMonitorModes comment).

## Unified owner active

VS1. Half a configuration: one site still fills or expects the NOTSPECIFIED
     sample while the target add publishes explicit (or the reverse): the
     target add, the cofunc match, the rebuild check, the pinned-shape
     diagnostic, the monitor census, the telemetry slot, the monitor site.
     Case: every site observed in one run agrees on the explicit signal.
VS2. Reconstruction loop: the target set holds the explicit mode while the
     rebuild check compares against NOTSPECIFIED, so NeedsRebuild is set on
     every pass. Case: 25 enumeration passes over every pivot, unpinned then
     pinned; after the first pass no source or target rebuild and no target
     pfnAddMode; a DMM-supplied legacy NOTSPECIFIED constraint is kept.
     The mutant accepts only the legacy NOTSPECIFIED constraint.
VS3. A driver monitor mode at 60 Hz: RecommendMonitorModes adds a mode equal
     to monitor.sys's EDID mode (two equal modes, the .268/.269 loop) or the
     sample mode (no pair for the explicit target). Case: the monitor set
     is untouched (no create, no add), AgxDiagMonitorAddSkipped = 1,
     AgxDiagMonitorAddStatus not written. Mutant: the monitor site keeps the
     J813 sample block.
VS4. The explicit target does not equal monitor.sys's EDID mode field for
     field (BML's commit condition). Case: the EDID the driver builds for the
     J813 equals, byte for byte, the EDID Windows received on boot 74
     (BasicDisplay's monitor); monitor.sys's mode from its DTD (modelled:
     the arithmetic the J414s 60 Hz census measured equal) equals the
     published target in every compared field; the census counts exactly one
     match in a one-mode set.
VS5. DescribeAllocation reports a different refresh from the target.
     Case: AppleDisplayLibraryGetVSyncFrequency = the target's VSyncFreq
     (3342125/55704).
VS6. Accidentally restoring the retired display-only policy causes the
     unified explicit-target checks to fail. Mutant: select the sample
     shape whenever the direct owner is active. With `--base-ref`, also
     replay the selected unified `AppleDisplay.c` bodies against the same
     schedule, board and cores and compare all case traces.
VS7. The J813 raster numbers drift (pclk, totals, reduced ratios). Case: the
     target carries active 2560x1664, total 2640x1688, 267370000 Hz, hsync
     3342125/33, vsync 3342125/55704, the boot 73 figures.
VS8. A rejected target is hidden. Case: under the opposite dxgkrnl rule the
     enumeration fails at TARGET_ADD_MODE with the raw status in
     AgxDiagTargetAddStatus and the telemetry slot; the start is not
     involved (the add sites run in the DDIs, after StartDevice).

VS9. Dropping the scaled source modes can still leave an explicit target
     and a stable VidPN. Check that the first unconstrained enumeration
     publishes native first, plus at least one smaller resolution, with
     the three accepted RGB formats. The mutant restricts the driver to native.
