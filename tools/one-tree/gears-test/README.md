# aurora-gears-test.exe

An original Direct3D 11 gears program of the J813 work: three meshed involute
gears turning, flat-shaded with one light, with a depth buffer, at feature
level 11_0. It draws through Microsoft's System32 runtime, our
AuroraD3D11Triton.dll, DXVK and our Vulkan driver. The tooth profile, the
meshes, the layout, the colours and the shader bytecode are this folder's
own; no other program's source was used. Why each guard exists:
FAILURE-MODES.md.

It cannot draw at the desk. Everything here is checked on the Mac (the core
with made frames, the source text, the built image); only a run on the J813
draws.

`tools/one-tree/build-package.py` unconditionally builds and packages
`aurora-gears-test.exe` whenever `tools/one-tree/gears-test/build.sh` is
present in the commit. `build.sh` can also be invoked on its own, with the
toolchain the package build uses for the off-screen test.

## Three modes, one exe

| mode | started by | what it does |
|---|---|---|
| 1, off-screen | the guest agent's sheet: `--out <folder> [--frames 9..1000] [--timeout-ms 1000..600000]` | N frames into a 256x256 target; each is read back, judged, and recorded in the result folder. Shows nothing. |
| 2, swap chain | the user's own double-click (an empty command line) | the gears in an 800x600 window with a flip-model swap chain, for the step after dwm composes on our driver |
| 3, GDI window | the user's own click with exactly `--gdi` (a shortcut, or typed in a console) | each 640x480 frame is drawn off-screen as in mode 1, read back, turned into a DIB and put into the window with StretchDIBits. This is route C1: our GPU render-only beside Microsoft's display driver. |

Which window mode a plain double-click gives is the coordinator's choice,
made with the user's answer on route C1. A flip is the two lines
`GEARS_EMPTY_MODE` and `GEARS_WINDOW_FLAG` in gears_core.h. The host test
holds a case for each mapping.

## For the sheet's author (mode 1)

- A missing result.txt is read as a crash, never as "not run".
- The sheet records the exit code and the result folder, both, for every run.
- The result folder must not exist before the run; its parent must. The program creates it and writes nothing anywhere else.
- No sheet, script or program of ours ever starts mode 2 or mode 3: they are for the user's own click. Both refuse to start (code 50, nothing shown) in session 0, when the console has no window (CreateNoWindow, as the agent starts its programs), when stdin, stdout or stderr is redirected, or when the window station is not a visible WinSta0 or the desktop not Default.

Start mode 1 as the off-screen test is started: the guest agent's own plain
CreateProcess (.NET Process.Start with UseShellExecute=$false and
CreateNoWindow=$true), in the agent's own session and on its own token. Do
not set any VK_, MESA_, AGX_, ASAHI_, DXVK_ or HONEYKRISP_ variable; the
program refuses them with code 50, using the off-screen test's own rule
(linked, not copied).

The DLL admits the program only by its image name. AGXW_AGREE_GEARS_IMAGE,
"aurora-gears-test.exe", is in agxw_agreement.h section 5 from commit
666c16e8 (codex/j813-one-tree) on, admitted by the same AgxwFirstDrawTest
value as the off-screen test, with no latch. Keep that image name. With an
agreement older than 666c16e8 the DLL refuses the process, and the run ends
10 (`no-device cause=create-failed`). This folder keeps an #ifndef-guarded
copy of the constant with the same string; the agreement's value wins.

The default limit is 60000 ms; the sheet waits at least the limit plus
5000 ms. All N frames must finish inside the limit, less a margin of a tenth
of the limit (250..5000 ms). A frame still drawing at that point, or frames
left undone, end as 23.

## Exit codes (and the first word of result.txt)

These are the off-screen test's codes and words, from its own functions.

| code | word | meaning here |
|---|---|---|
| 0 | `pass` | every frame passed every check of the judge, and the cross-frame checks passed |
| 10 | `no-device` | no adapter of ours, D3D11CreateDevice failed (the gate), or the device is not ours |
| 20 | `submit-refused` | a Flush was issued, then the device reported removed, hung, reset or driver-internal error |
| 21 | `map-error` | flushed, alive, a read-back Map failed otherwise |
| 22 | `device-lost-before-submit` | a loss before the first Flush (a refused shader on a lost device included) |
| 23 | `no-completion` | flushed, alive, a frame still drawing (or frames undone) at the wait's end |
| 24 | `device-lost-other` | flushed, then a loss for none of the four reasons |
| 30 | `readback-differs` | a frame failed the judge (`cause=checks-failed`, or `cause=nothing-drawn` when no gear pixel showed at all: a pipeline that was never built), or a mapping could not hold the frame |
| 40 | `timeout` | the watchdog fired; the phase and the frames done are named |
| 50 | `setup-error` | ours to fix: arguments, result folder, image name, environment, System32 DLLs, a compiled VS layout mismatch (`cause=shader-layout`), a shader refused at creation (`cause=shader-rejected`, the call, its HRESULT, the form and the shader's container hash — including when both compile and fallback failed), a failing call on a live device; for modes 2 and 3 also their refusal (`cause=window-refused`) |
| 60 | `crash` | an unhandled exception or abort (code and address) |

## The result folder (mode 1)

- `result.txt`. The first line is exactly `<word> code=<n> phase=<phase>`.
  Then `key=value` lines follow in a fixed order: cause, refused-env-count
  and refused-env, call and hr, removed, luid, dll, session, run, shaders
  (`shaders=<compiled|fallback|mixed> vs-form=<form> vs=<hash> ps-form=<form>
  ps=<hash>`), shader-finding (present whenever fallback was used, including
  on a passing run), one `frame=` line per frame, period, first-fail, the
  image lines, exception, wait-ms, timeout-ms and elapsed-ms, marker, message.
  The identity lines (luid, dll, marker) are in the off-screen test's form.
  ASCII, LF line ends. The file is written to `result.txt.tmp` and renamed
  into place.
- A frame line: `frame=<k> crc=0x<CRC-32 of the packed RGBA rows> us=<draw
  to read-back> cover=<bg>,<a>,<b>,<c>,<stray> ring=<a>,<b>,<c> period=<n|->
  still=<n|-> fails=<-|check names>`. The ring values are the measured minus
  the expected angle of each gear, in thousandths of a tooth pitch.
- `last-frame.bmp` is the last frame read back. `first-bad-frame.bmp` is the
  first frame that failed the judge, when one did. Both are 24-bit BMPs,
  renamed into place, and named in result.txt only once they are in place.

## How a frame is judged without a reference machine

The camera looks straight down the gear axes (orthographic), so a right frame
has exactly four colours: the clear colour (24, 28, 36) and the lit front face
of each gear. Each pixel is classed by the nearest of the four within 3 per
channel, else it is stray. Per frame, the judge checks:

- the background points (on a 16-pixel grid, at least 3 pixels clear of
  every gear, the four corners included);
- each gear's hub, a 5x5 block that no other gear ever covers;
- each gear's pixel count against the count of pixel centres inside its exact
  outline at that frame (an eighth of the outline length in pixels, plus 16);
- strays (at most 16);
- the depth points, inside both A's and C's root circles: C is in front, and
  is drawn before A;
- each gear's measured angle (the first harmonic of its tooth pattern on a
  circle half way up its teeth) against the expected one, within 3 percent of
  a pitch.

Across frames: B turns one eighth of its pitch a frame, and A and C turn by
the meshing ratios. So frame k and frame k+8 must be equal, and consecutive
frames must differ by at least a quarter of the analytic change. What it
cannot catch is listed in FAILURE-MODES.md, section E.

## The shaders

The toolchain on the Mac has no HLSL-to-DXBC compiler (llvm-mingw has none;
glslang makes SPIR-V). Under the coordinator's ruling of 2026-11-21
(GEARS-NEXT.md), the program uses two shader forms in fixed order (FAILURE-MODES.md,
section I, rows 61-65):

1. **First form (the off-screen test's route):** the HLSL of both shaders
   (`gears_hlsl` in gears_core.c) is embedded as text and compiled on the
   guest with `D3DCompile` (`vs_5_0`, `ps_5_0`) from `d3dcompiler_47.dll`,
   loaded by full System32 path (`GetSystemDirectoryW` + `LoadLibraryExW` with
   `LOAD_LIBRARY_SEARCH_SYSTEM32`, checked against preloading and verified by
   `GetModuleFileNameW`). Compiled containers are validated by
   `gears_dxbc_check`, and the compiled vertex shader's input signature is
   checked against our `POSITION`/`NORMAL` layout by
   `gears_dxbc_check_vs_layout` before device creation.
2. **Fallback (hand-assembled SM5 containers):** the two hand-assembled Shader
   Model 5.0 DXBC containers built at run time by gears_core.c are used **only**
   when `d3dcompiler_47.dll` is absent (or lacks `D3DCompile`) or `D3DCompile`
   fails (or returns invalid DXBC). They are never used when a compiled shader
   or its input layout is refused on a live device (exit 50).

`result.txt` records which form and container hash each shader used on the
`shaders=` line, and writes a `shader-finding=` line whenever either shader
fell back. A fallback run that passes all judge checks exits 0 (`pass`) with
that finding. Exit 50 stays for a compiled shader or layout refused on a live
device, or when both compile and fallback fail.

The host test checks the hand-assembled containers and the shader-route logic:

- the container hash against two containers fxc made
  (umd/vendor/triton/tritonBlitShaders.h);
- the encoder, word for word against fxc's encoding of the same forms;
- the structure, by the rules of integration/j813-native-triton/dxbc.py;
- the programs themselves, run by the test's own small interpreter;
- all five shader-route failure modes (rows 61-65): DLL absent / missing
  export, compile error, compiled shader refused, compiled VS layout mismatch,
  and fallback container refused.

The made frames are rasterized from that interpreter's output.

### What is known about a container without RDEF and STAT (added 2026-11-21 by the executor, from the coordinator's questions)

- **The off-screen test's shaders are made another way, so boot 178 is not evidence for ours.** aurora-offscreen-test.exe compiles its HLSL at run time: it loads d3dcompiler_47.dll by full System32 path (offscreen-test/main.c:534, 602) and calls D3DCompile on its embedded HLSL for vs_5_0 and ps_5_0 (main.c:608, 611-623, 803-804). Those containers are fxc's own, with RDEF and STAT.
- **What boot 178 does show.** Its test ended `submit-refused code=20 phase=wait` (boot178-run/out/T3.txt:6). Code 20 means the flush was issued and the device then reported a loss (README of offscreen-test, row 20). Both shaders are created in the resources phase (main.c:869-874), before the draw, the flush and the wait. So on boot 178:
  - d3dcompiler_47.dll loaded from System32 on the guest;
  - D3DCompile compiled both shaders;
  - CreateVertexShader and CreatePixelShader accepted fxc's containers through our UMD.
  It says nothing about a container that lacks RDEF and STAT.
- **What Microsoft documents.** D3DStripShader "Removes unwanted blobs from a compilation result" (learn.microsoft.com/en-us/windows/win32/api/d3dcompiler/nf-d3dcompiler-d3dstripshader). D3DCOMPILER_STRIP_REFLECTION_DATA (0x1) is documented as "Remove reflection data" (…/ne-d3dcompiler-d3dcompiler_strip_flags). Both pages were read on 2026-11-21. Neither page:
  - says that a stripped shader can still be passed to CreateVertexShader or CreatePixelShader;
  - says that reflection data is not needed at run time;
  - names the chunks removed (RDEF, STAT or any other).
  So the claim "stripped shaders are created normally" is not on Microsoft's public pages; it stays unproven here.
- **Shader route implemented (coordinator's ruling, 2026-11-21):** the order is compile-first (embedded HLSL via System32 `d3dcompiler_47.dll` `D3DCompile`), with the hand-assembled SM5 containers kept only as the fallback when the DLL is absent or `D3DCompile` fails. `result.txt` records each shader's form (`shaders=`) and reports any fallback via `shader-finding=`; exit 50 stays for a refused compiled shader/layout or both forms failed (FAILURE-MODES.md, rows 61-65).

## Modes 2 and 3 (for the user)

- Start: double-click (mode 2), or `aurora-gears-test.exe --gdi` (mode 3).
  A console window opens beside the gears window; it shows what happens.
- End: Esc or the window's close box ends the process at once, with code 0.
  Any failure is printed in the console with the same codes and kept on
  screen until Enter, or for 60 s. If no frame appears for 10 s (60 s before
  the first), the process ends with 40.
- Mode 3 makes only private resources: an off-screen target, its depth
  buffer, the staging copy, and the vertex and constant buffers. All have
  MiscFlags 0, no present binding and no primary. None of them needs
  external memory under umd/compat/tritonResource.c's rule
  (tritonResourceNeedsExternalMemory, lines 2015-2028). The pixels reach GDI
  through our own CPU-side DIB, never a GDI-compatible surface. Mode 2's
  swap chain is the one place a present binding appears.

## Building and checking (desk)

- `build.sh` (TOOLCHAINS=..., OUT_DIR=..., SOURCE_DATE_EPOCH=...) builds
  reproducibly with llvm-mingw. On the image it checks that the version
  marker occurs once, ARM64 PE32+, the timestamp and the console subsystem.
  The imports are kernel32 and the CRT only; they are the off-screen test's
  DLLs. user32.dll (modes 2 and 3), gdi32.dll, dxgi.dll, d3d11.dll and
  d3dcompiler_47.dll are loaded at run time by full System32 path.
- `run-host-tests.sh` is the dry run on the Mac. It runs the source checks on
  main.c, window.c, gears_core.c, build.sh and this README. It also runs the
  core's host test, natively and again under ASan/UBSan, with a red case per
  failure mode. `GEARS_TESTS_VERBOSE=1` prints what each red case trips, and
  `GEARS_TESTS_BMP=<file>` writes a made frame to look at.
