# Failure modes of the gears test program (written before the code)

The program: tools/one-tree/gears-test, built by its own build.sh with the
toolchain the package build uses for the off-screen test, into
aurora-gears-test.exe. `tools/one-tree/build-package.py` unconditionally builds
and packages `aurora-gears-test.exe` whenever `build.sh` is present in the
commit. An original Direct3D 11 gears program: three meshed involute gears turning,
flat-shaded with one light, a depth buffer, feature level 11_0, through
Microsoft's System32 runtime, our AuroraD3D11Triton.dll, DXVK (the translator)
and our Vulkan driver (vulkan_asahi.dll). The tooth profile, the extrusion, the
normals, the layout, the colours and the shader bytecode are this folder's own.

Three modes of one exe:

- Mode 1, off-screen (`--out <folder> [--frames n] [--timeout-ms n]`): what the
  guest agent runs in its own session, as it runs the off-screen test. N frames
  into a 256x256 target with a depth buffer; each is copied to a staging
  texture, read back, judged by gears_core.c and recorded; the result folder
  gets `result.txt` and the last frame as `last-frame.bmp` (and the first
  frame that failed the judge as `first-bad-frame.bmp`). Nothing is shown.
- Mode 2, windowed (no arguments at all): the gears in a window with a swap
  chain, for the step after dwm composes on our driver. Built and desk-checked
  now; never started by us. It refuses to start in the guest agent's
  conditions (below) and shows nothing when it refuses.
- Mode 3, the GDI window (exactly one argument, `--gdi`): an addition ruled
  by the coordinator for the route where our GPU is a render-only device
  beside Microsoft's display driver (C1). Each frame is drawn off-screen as
  mode 1 draws, read back through the same staging copy, turned into a
  top-down 32-bit DIB and put into the program's own window with
  StretchDIBits: no swap chain, no shared resource, no present binding.
  Started only by the user's own click; refused like mode 2.

It cannot draw at the desk: every check here is on the Mac (host, source,
build); only a run on the J813 draws.

## Outcomes (mode 1)

The off-screen test's scheme, the same codes and first words, from the same
function (otest_outcome_word/otest_outcome_code, linked from
../offscreen-test/otest_core.c):

| code | word | meaning for this program |
|---|---|---|
| 0 | `pass` | every frame passed every check of the judge, and the cross-frame checks passed |
| 10 | `no-device` | no adapter of ours, D3D11CreateDevice failed (the DLL's gate refused: see row 14), or the device is not ours |
| 20 | `submit-refused` | EXACTLY: the program issued a Flush, then the device reported removed, hung, reset or driver-internal error |
| 21 | `map-error` | flushed, device alive, a read-back Map failed otherwise |
| 22 | `device-lost-before-submit` | a device loss before the program's first Flush |
| 23 | `no-completion` | flushed, device alive, a frame still drawing at the end of the polled wait (the file says which frame, and how many were done) |
| 24 | `device-lost-other` | flushed, then a loss for none of the four reasons of 20 |
| 30 | `readback-differs` | the frames were read back and at least one check of the judge failed (the file names the frames and the checks), or a mapping had no data or an impossible row pitch |
| 40 | `timeout` | the watchdog fired; the phase and the frames done are named |
| 50 | `setup-error` | ours to fix: arguments, result folder, image name, environment, System32 DLLs, the shader containers, a failing call on a live device |
| 60 | `crash` | an unhandled exception or abort (code and address) |

The result folder: `--out <folder>` names a folder that must NOT exist; its
parent must. The program creates it (create-only) and writes inside it only:
`result.txt` (first line exactly `<word> code=<n> phase=<phase>`, then
`key=value` lines in a fixed order), `last-frame.bmp`, and on a judge failure
`first-bad-frame.bmp`; each through `<name>.tmp` renamed into place, so a file
that exists is complete. A missing result.txt is a crash for the sheet.

Phases, in order: `args`, `output`, `image-name`, `environment`, `load`,
`shaders`, `adapter`, `create-device`, `identity`, `resources`, then per frame
`draw`, `flush`, `wait`, `judge`; then `image`, `result`.

## Ways it could fail to keep that promise

Check column: `host` = a check in gears_core_tests.c (the portable core, run
natively by run-host-tests.sh and again under ASan/UBSan); `source` = a check
by run-host-tests.sh on the text of main.c, window.c or gears_core.c; `build` =
a check in build.sh on the built image; `machine` = only a run on the J813
shows it.

### A. The harness (mode 1), kept from the off-screen test

1. A hang inside the driver keeps the process alive past the sheet's patience.
   Guard: the off-screen test's watchdog: a thread started right after the
   arguments are parsed and before any DLL is loaded writes `timeout` (phase
   reached, frames done) and ends the process with TerminateProcess, never
   ExitProcess. The same claim and watchdog decisions (otest_claim_*,
   otest_watchdog_step from otest_core.c). Check: host (the shared decisions,
   already tested by the off-screen test, are linked, not copied; the timeout
   text of this program); source (CreateThread of the watchdog before the
   first LoadLibraryExW; TerminateProcess present; ExitProcess absent).
2. The limits are not what the sheet was told. Guard: `--timeout-ms` as the
   off-screen test (1000..600000, default 60000, decimal, no sign, no leading
   zero); `--frames` 9..1000 (default 96), the same digit rules; `--out` once,
   non-empty, at most 1024 bytes; no other argument. Check: host.
3. A half-written result, or two writers. Guard: `result.txt.tmp` renamed into
   place (MoveFileExW REPLACE_EXISTING | WRITE_THROUGH); one claim: the first
   of main path, watchdog and crash handler is the only writer. Check: host
   (shared claim); source (MoveFileExW with MOVEFILE_REPLACE_EXISTING).
4. The claimant hangs while writing. Guard: the off-screen test's grace: the
   watchdog writes its own `timeout` through `result.txt.wd.tmp` after 3000 ms.
   Check: host (shared watchdog step); source (`.wd.tmp`).
5. A stale result is read as this run's. Guard: create-only: the result folder
   must not exist; CreateDirectoryW makes it; if it exists, or cannot be made,
   the program writes nothing anywhere, prints the reason on stderr and ends
   with 50. Nothing is ever written into a folder that existed before the run.
   Check: source (CreateDirectoryW of the --out path, before any file; no
   DeleteFileW of a result path); host (the derived paths fit their buffers).
6. A crash ends the process with no file. Guard: the off-screen test's
   unhandled-exception filter (installed first and again after the device) and
   SIGABRT handler write `crash` (code, address, frames done) and end with 60;
   static buffers, the core's own formatting, no heap, no printf family.
   Check: host (crash text); source (two SetUnhandledExceptionFilter calls,
   signal(SIGABRT); gears_core.c calls no malloc and no printf family).
7. A device loss is reported as a wrong frame. Guard: GetDeviceRemovedReason
   after every failing device call and after every successful Map; removed
   beats differs (otest_classify_poll); a frame is judged only after a
   successful Map on a live device. Check: source (in the device section every
   FAILED() goes to fail_dev(), which asks GetDeviceRemovedReason).
8. A refused submit shows only as a wait that never ends. Guard: every
   read-back is Map with D3D11_MAP_FLAG_DO_NOT_WAIT, polled; the wait for every
   frame ends at the one deadline of the run (otest_wait_deadline_ms of the
   limit), so a frame still drawing then is 23 (written by the main path,
   inside the limit), with the frame and the number done. Check: source (every
   Map carries DO_NOT_WAIT; the poll goes through otest_classify_poll).
9. The codes 20-24 do not keep their one meaning. Guard: one "flush issued"
   flag, set on the line before the program's one Flush call site (in
   frame_through, which modes 1 and 3 share): a loss before the first frame's Flush is 22; after it, 20 for
   the four listed reasons, 24 otherwise; a live failing call is 50 before the
   wait, a failing Map on a live device 21 (otest_classify_failure,
   otest_wait_outcome). Check: source (the flag on the line before the one
   Flush; fail_dev() passes it).
10. The program draws on the wrong adapter. Guard: the off-screen test's rule,
    the same function: the KMT DX11 user-mode driver path must be exactly
    `<System32>\DriverStore\FileRepository\<one folder>\AuroraD3D11Triton.dll`
    (otest_umd_path_ours), not software, exactly one (otest_adapter_verdict).
    Check: host (shared function, tested by the off-screen test); source.
11. The device is not ours. Guard: after creation the device's adapter LUID
    equals the chosen one, the feature level is 11_0, the loaded
    AuroraD3D11Triton.dll's path equals the KMT path (otest_path_equal); else
    `no-device` with the off-screen test's causes. Check: source.
12. Microsoft's runtime is not the one loaded. Guard: gdi32.dll, dxgi.dll,
    d3d11.dll, d3dcompiler_47.dll (optional: absent falls back per row 61; when
    loaded its path is still checked) and user32.dll (in the window modes only)
    by full System32 path with LOAD_LIBRARY_SEARCH_SYSTEM32, each loaded
    module's path checked; before any load none of the chain's DLLs
    (d3dcompiler_47.dll included) may already be in the process. The DLL search
    order is not changed. Check: source.
13. A variable left in the environment changes the chain. Guard: the
    off-screen test's refusal, by its own functions (otest_env_entry_refused,
    otest_env_exact, otest_namelist_*): every name beginning VK_, MESA_, AGX_,
    ASAHI_, DXVK_ or HONEYKRISP_ (ASCII case-insensitive, empty values too),
    plus Windows' own lookup of the seven exact names; 50 in phase
    `environment` with `refused-env-count=` and `refused-env=` lines in the
    off-screen test's form; checked once, before the device; the program sets
    nothing. Mode 2 refuses the same way. Check: source (the shared functions
    are called and no prefix list of our own exists; no SetEnvironmentVariable
    or putenv; one check_environment() call, before D3D11CreateDevice).
14. The DLL's gate does not admit this program. Today AuroraD3D11Triton.dll
    admits a process only as dwm.exe (AgxwFirstDrawUmd) or by the image name
    AGXW_AGREE_TEST_IMAGE, "aurora-offscreen-test.exe" (AgxwFirstDrawTest).
    This program's name is "aurora-gears-test.exe", the constant
    AGXW_AGREE_GEARS_IMAGE that section 5 names from commit 666c16e8 on
    (codex/j813-one-tree; admitted by the same AgxwFirstDrawTest value, no
    latch). This folder keeps an #ifndef-guarded copy equal to that string;
    with an agreement older than 666c16e8 the DLL refuses the process,
    D3D11CreateDevice fails and the run ends 10, `no-device
    cause=create-failed`. Guard: the program checks its own image name
    (`setup-error cause=image-name` under any other name), so a renamed copy
    cannot slip through the test gate by accident; the README states the gate
    dependency. Check: host (name rule, shared function); machine.
15. Mode 1 shows something. Guard: console subsystem; mode 1 has no window,
    no swap chain, no present; user32.dll is loaded only by window.c, which is
    reached only through modes 2 and 3, after their refusal's first stage. Check: source (no
    window, swap chain or present call in main.c; the one user32 load is in
    window.c); build (console subsystem; imports kernel32 and the CRT only).
16. A teardown hang after the result is written. Guard: wmain never returns
    and never calls exit; the process ends with TerminateProcess once the
    files are in place; COM objects are not released. Check: source.
17. A stale or foreign build. Guard: AGXW_PACKAGE_VERSION_MARKER exactly once
    with its NUL, printed in the result; PE TimeDateStamp = SOURCE_DATE_EPOCH
    or 0. Check: build (marker count, stamp; two builds equal).

### B. Nothing of ours starts a window mode

18. Mode 2 is started by the guest agent, a sheet or a script. Guard: mode 2
    is chosen only by an empty command line (a double-click); before it loads
    any graphics DLL or creates anything it refuses (exit 50, the reason on
    stderr, nothing shown, no waiting) when any of these holds: an argument is
    present; the process is in session 0 or its session cannot be read; the
    console has no window (CreateNoWindow / DETACHED_PROCESS, as the guest
    agent starts its programs); stdin, stdout or stderr is not a console (a
    pipe or a file: a redirected start); the window station is not a visible
    `WinSta0`; the thread's desktop is not `Default`. The README states that
    no sheet or script of ours may start it. Check: host (the verdict for each
    fact, and for all facts good); source (the refusal runs before
    RegisterClassExW, CreateWindowExW and the device; no other path reaches
    the window code).
19. The program reaches beyond itself. Guard: no launching (CreateProcess*,
    ShellExecute*, WinExec, system), no other session or desktop
    (WTS*, SetThreadDesktop, SwitchDesktop, OpenInputDesktop), no token
    borrowing (OpenProcessToken of another process, DuplicateToken*,
    Impersonate*, SetThreadToken), no other process (OpenProcess,
    ReadProcessMemory), no input (SendInput, keybd_event, mouse_event), no
    wake (SetThreadExecutionState, power requests), no registry (Reg*), no
    environment writes. Check: source (none of these names in main.c,
    window.c or gears_core.c); build (the import list).
20. Mode 2 hangs or crashes in front of the user. Guard: a frame watchdog
    thread: no completed Present for 10 s ends the process with 40 and a
    console line; the crash handler prints the code and address and ends with
    60; on Esc or close the process ends at once with TerminateProcess (no
    teardown). After its checks have passed (an interactive console), mode 2
    keeps a failure on screen for up to 60 s or until Enter. Check: source.
21. The window is drawn with the wrong camera or the wrong animation. Mode 2
    has no judge. Guard: it uses the same core (mesh, constants, bytecode) as
    mode 1 with a perspective camera; the core's perspective constants are
    host-checked (the hubs project inside the window, depth in 0..1). Check:
    host; machine (the user's eyes).

### C. The shader bytecode (embedded HLSL first; hand-assembled SM5 fallback)

There is no HLSL-to-DXBC compiler on this Mac (llvm-mingw has none; glslang
makes SPIR-V, not DXBC). Under the coordinator's ruling of 2026-11-21
(GEARS-NEXT.md), the first form compiles the program's embedded HLSL on the
guest with D3DCompile from System32's d3dcompiler_47.dll (the off-screen test's
route, proved up to shader creation on boot 178). The hand-assembled SM5 DXBC
containers built at run time by gears_core.c from token arrays are kept as the
fallback, used only when d3dcompiler_47.dll is absent or D3DCompile fails
(section I, rows 61-65). Rows 22-27 cover the hand-assembled containers' own
integrity and device-side shader refusal.

22. The runtime rejects the container because its hash is wrong. Guard: the
    container hash (MD5 with DXBC's own final block) is checked against two
    containers made by Microsoft's compiler (fxc 10.1) in
    umd/vendor/triton/tritonBlitShaders.h; the hash has two ways of ending,
    and both of those containers take the one where the bytes after the last
    64-byte block are fewer than 56, so our containers must take that one too.
    Check: host (both fxc hashes reproduced; our two containers end that way).
23. The container's structure is wrong. Guard: the rules of
    integration/j813-native-triton/dxbc.py (magic, version 1, total size,
    chunk offsets inside and not overlapping, exactly one SHEX with the right
    program type, version 5.0 and length); the program checks its own two
    containers in phase `shaders` (50 if not). Check: host.
24. An instruction is encoded wrongly. Guard: the encoder is checked word for
    word against fxc's encoding of the same forms in those two containers
    (dcl_globalFlags, dcl_constantbuffer, dcl_input_ps, dcl_output_siv,
    dcl_output, dcl_temps, mov with a mask, a swizzle and an immediate, mad
    with constant-buffer operands, ret); the instruction lengths add up to the
    program's length. Check: host.
25. The signatures disagree. Guard: VS input signature POSITION and NORMAL
    (float, xyz) matches the input layout (R32G32B32_FLOAT, offsets 0 and 12);
    the VS output and PS input signatures agree in names, registers and masks;
    the PS output is SV_Target float xyzw. Check: host (fields); source (the
    input layout's names and formats).
26. The bytecode computes the wrong thing. Guard: the host test executes the
    two token streams with its own small interpreter (the opcodes used: mov,
    dp3, dp4, max, mad, mul_sat, ret) on the core's constants and meshes, and
    the made frames are rasterized from that execution; the clip positions and
    colours equal the core's reference math. Residual: a runtime or DXVK rule
    the desk cannot see (e.g. a chunk it wants that fxc emits and we do not:
    RDEF, STAT); on the machine that is `setup-error` at CreateVertexShader or
    CreatePixelShader with its HRESULT. Check: host; machine.

27. A container the translator accepts at the desk check but rejects on the
    machine (Microsoft's runtime, our DLL, DXVK or Mesa refuses what the desk
    could not judge). Guard: a refusal at creation ends with 50 (or 22 when
    the device is lost), never a crash: `cause=shader-rejected`, `call=` the
    call that refused (CreateVertexShader, CreatePixelShader or
    CreateInputLayout, the last being the vertex shader's signature), its
    HRESULT, and a message naming the shader and its container hash; a call
    that succeeds without returning an object is a refusal too. A refusal
    later, when the pipeline is first built (DXVK and Mesa compile at the
    first draw), shows as a frame with no gear at all: the result's cause is
    then `nothing-drawn` (30). Check: host (a stand-in refusal, E_INVALIDARG on
    a live device, gives 50 with the shader named for each of the three calls;
    the same with the device removed gives 22; a frame of only the clear colour
    gives `nothing-drawn`); source (the three calls go to that helper).

### D. The scene

28. Meshing gears interpenetrate (wrong centre distance, wrong phase, a tooth
    profile that interferes). Guard: involute teeth (20 degree pressure
    angle, 18 or more teeth, backlash), centre distance = sum of pitch radii,
    each driven gear's phase set so a gap meets the driver's tooth on the line
    of centres. Check: host (no pixel centre inside two gears of one depth
    band, at every frame of a pitch).
29. One tooth pitch does not map the frame onto itself. Guard: the driver
    (gear B, 18 teeth) turns pitch/8 per frame; A (30) and C (24) turn by
    18/30 and 18/24 of that the other way, so after 8 frames every gear has
    turned exactly one of its own pitches. Check: host (angles at k+8 equal
    angles at k plus one pitch; the analytic image at k+8 equals the one at
    k).
30. The fixed points are not what the checks assume. Guard: the hubs (5x5
    pixels at each centre) lie inside their own gear's root circle and inside
    no gear in front; the depth points lie inside both A's and C's root
    circles (C is in front of A); the background points lie at least 3 pixels
    outside every tip circle; at every frame. Check: host.
31. The mesh is wrong (winding, normals, cracks, degenerate faces). Guard:
    front fan normal (0,0,1), back fan (0,0,-1), walls outward and unit; the
    fan's area equals the outline's; vertex counts fit the buffer; every
    outline edge has its fan triangle, the ones over the radial part of a
    flank too (no area in exact numbers, a sliver after rotation and
    snapping: left out, they cracked the faces along every radial line; the
    desk's made frames showed it). Check: host (no clear pixel 1.5 pixels
    inside any root circle in 25 made frames).
32. The judge's numbers differ between the Mac and the J813. Guard: the core
    uses its own sin, cos, atan2 and sqrt (no math.h, no CRT math), so the
    host test and the exe compute the same values. Check: host (against libm
    within 1e-12); source (gears_core.c includes no math.h).

### E. The judge (a pure function: gears_judge_frame, gears_frame_differ)

The frame has exactly four colours when it is right: the clear colour and the
lit front face of each gear (the camera looks straight down the axes with an
orthographic projection, so walls are edge-on and backs are hidden). Every
pixel is classed by the nearest of the four within 3 per channel (alpha
included), else `stray`.

33. A correct frame fails (a false alarm on the machine). Guard: tolerances
    from geometry, not from a reference machine: coverage allows an eighth of
    the gear's outline length in pixels plus 16; period equality allows one
    pixel per 32 of total outline plus 16; the ring phase allows 3 percent of
    a pitch. Check: host (frames made by rasterizing the interpreted bytecode
    pass at every frame of a run, each tolerance at least twice the largest
    deviation seen).
34. A wrong background passes. Guard: background points must be the clear
    colour. Check: host (red: another clear colour; R and B swapped).
35. A missing gear passes. Guard: each gear's coverage count against the count
    of pixel centres inside its exact outline at that frame (in front of
    others); each hub block must be the gear's lit colour. Check: host (red:
    each gear left out in turn).
36. A wrong depth order passes. Guard: the depth points (inside both A and C)
    must be C's colour; gears are drawn B, C, A and each gear's back face
    after its front, so a missing or wrong depth test puts A or a back face on
    top. Check: host (red: depth test off).
37. A frozen rotation passes. Guard: the ring phase: on a circle half way up
    each gear's teeth, 1440 samples (whole tooth periods only, none near
    another gear), the first harmonic at the gear's tooth count gives the
    gear's measured angle against the analytic one, both read at the centre
    of the pixel under each sample; plus
    consecutive frames must differ by at least a floor (a quarter of the
    smallest change the desk renderer shows). Check: host (red: every frame at
    frame 0's angles; a read-back one frame late).
38. A wrong rotation passes. Guard: the ring phase per gear, every frame (a
    wrong direction or ratio grows past 3 percent of a pitch within three
    frames); frame k and frame k+8 equal within the period tolerance. Check:
    host (red: gear A turning the wrong way; gear C at the wrong ratio; a
    frame with garbage that only the period check sees).
39. Wrong lighting or colour passes. Guard: hub blocks against the lit colour
    computed by the core. Check: host (red: the light term changed).
40. Stray pixels pass. Guard: at most 16 pixels match none of the four
    colours. Check: host (red: noise in a gap).
41. Wrong scale or position passes. Guard: coverage, hubs, background points.
    Check: host (red: the scene 3 percent larger; shifted 3 pixels).
42. A padded row pitch is misread, or a mapping cannot hold the frame. Guard:
    the judge reads rows at the mapping's RowPitch; no data or a pitch below
    1024 or above 65536 is `readback-differs` (`cause=no-data`,
    `cause=row-pitch`) with no read. Check: host.

What the judge cannot catch, by design: anything below its tolerances (a
colour within 3 per channel, an edge off by a pixel, fewer than 16 stray
pixels, a phase error under 3 percent of a pitch); walls and back faces in
mode 1 (edge-on or hidden: the normals of walls and the perspective path are
not exercised by mode 1); a rotation error of a whole tooth pitch per frame
(the frame is then the same by symmetry); pixels between the sampled points
when the coverage counts still balance; timing (frame times are recorded, not
judged); anything in mode 2.

### F. The result folder

43. The first line, code or word is not the table's. Guard: the shared
    otest_outcome_word/otest_outcome_code; the core's phase names. Check: host
    (every outcome; the first line's exact form).
44. Lines out of their fixed order, or missing. Check: host (a full result's
    key order: cause, refused-env-count/refused-env, call/hr, removed, luid,
    dll, session, run, shaders, shader-finding, frame lines, period,
    first-fail, image lines, exception, wait-ms, timeout-ms/elapsed-ms,
    marker, message).
45. A driver string damages the text. Guard: control characters become `?`;
    the message cut at 240 bytes and the DLL path at 1024 (the off-screen
    test's rule). Check: host.
46. The text does not fit. Guard: the buffer holds 1000 frame lines at their
    largest with room to spare; when it still does not fit the frame lines
    are dropped and `frames-cut=` says so; the formatter never writes past its
    buffer. Check: host.
47. A frame line is wrong. Guard: frame index, CRC-32 of the tightly packed
    RGBA rows, microseconds from the frame's draw to its successful Map, the
    class counts, the three ring errors in thousandths of a pitch, the failed
    checks by name. Check: host (CRC-32 check value; line form).
48. The image is wrong or half-written. Guard: 24-bit BMP, bottom-up, BGR,
    rows padded to 4 bytes, encoded by the core; written to `<name>.tmp` and
    renamed into place; the result names an image only after its rename
    succeeded; no frame read, no image. Check: host (headers, size, pixel
    order); source (the image line is set after the MoveFileExW).
49. The timeout or crash writer reads a frame record being written. Guard:
    records are complete before an atomic count publishes them; writers read
    only below the count. Check: source.

### G. Mode 3, the GDI window

52. Mode 3 is started by the guest agent, a sheet or a script. Guard: only
    the exact command line `--gdi` reaches it (with anything else `--gdi` is
    an unknown argument of mode 1); mode 2's refusal, the same facts and the
    same order (the first stage before user32.dll is loaded, the rest before
    the device and the window); no sheet or script of ours starts it (README).
    Check: host (the parser; the verdict counts only arguments beyond the
    mode's own); source (the order in window.c).
53. A frame is shown wrong because the frame-to-DIB conversion is wrong (the
    channel order, the row order, the source pitch, alpha). Guard: one pure
    conversion in the core: RGBA rows at the mapping's pitch to a top-down
    32-bit BI_RGB DIB (negative height), B G R and a zero fourth byte, rows
    packed at 4 * width; the 40-byte header built by the core too. Check:
    host (a 3x2 frame with a padded pitch; the header's fields; a short
    buffer).
54. The pacing burns the CPU, bursts after a stall, or stops the window's
    messages (Windows then shows "not responding"). Guard: one pure pacing
    rule: a frame is drawn when it is due (60 a second); after a late frame
    the next one is due a period after now (no catch-up burst); between
    frames the loop waits for messages with MsgWaitForMultipleObjects, never
    longer than the time to the next frame; a clock that runs backward counts
    as due. The driver angle comes from the frame's time. Check: host (on
    time, early, late, very late, backward, the angle); source (the wait).
55. The loop ends with a code that means something else. Guard: one mapping
    for both window modes: the user's Esc or close box is 0; a frame's
    read-back ending otherwise is the shared wait outcome (20, 21, 23, 24); a
    failing device call is the shared failure classification with the submit
    flag (set before the first Flush or Present: 22 before it, 20 or 24
    after, 50 on a live device); a failed blit on a visible window is 50; no
    frame for 10 s is 40 (the stall watchdog). Check: host (every end).
56. A frame's read-back never completes. Guard: each frame's poll (Map with
    DO_NOT_WAIT, as mode 1) ends 10 s after its Flush: 23; a Map or Flush
    that never returns is the stall watchdog's 40. Check: host (the
    deadline); source.
57. An allocation needs memory our DLL gives only through external memory.
    Guard: mode 3 makes only private resources: the target, the depth
    buffer, the staging copy, the vertex and constant buffers, every one with
    MiscFlags 0 and without a present binding, no primary; under
    umd/compat/tritonResource.c's rule (tritonResourceNeedsExternalMemory,
    lines 2015-2028: BIND_PRESENT, MISC_SHARED, the keyed-mutex and
    GDI-compatible bits 0x100 and 0x200, REMOTE, the restricted bits, or a
    primary) none of them needs external memory. The pixels reach GDI through
    our own CPU-side DIB, never a GDI-compatible surface. Check: source (no
    swap chain, no MiscFlags set, no RESOURCE_MISC name in main.c or the GDI
    path); machine.
58. A blit to a minimized window fails and ends the run. Guard: no blit while
    the window is iconic; a failed blit on a visible window is 55's 50.
    Check: source.
59. A message arrives while the process ends. Guard: Esc, the close box and
    every failure end with TerminateProcess at once; no teardown, no
    DestroyWindow. Check: source.

### I. The shader route: compile first, hand-assembled fallback (GEARS-NEXT.md, 2026-11-21)

The first form is the off-screen test's route: embedded HLSL (`gears_hlsl`)
compiled on the guest with `D3DCompile` from `d3dcompiler_47.dll`, loaded by
full System32 path (`GetSystemDirectoryW` + `LoadLibraryExW` with
`LOAD_LIBRARY_SEARCH_SYSTEM32`, module path verified). The hand-assembled SM5
containers are used only as a fallback when the DLL is absent (or lacks
`D3DCompile`) or `D3DCompile` fails. `result.txt` names which form each shader
used (`shaders=<summary> vs-form=<form> vs=<hash> ps-form=<form> ps=<hash>`)
and emits `shader-finding=` whenever fallback was used; a fallback run that
passes every judge check exits 0 (`pass`) with that finding. Exit 50 stays for
a compiled shader or layout refused on a live device, or both forms failed.

61. `d3dcompiler_47.dll` is absent on the guest (or lacks the `D3DCompile`
    export), or a foreign copy is loaded. Guard: `check_not_preloaded()`
    refuses an already-loaded `d3dcompiler_47.dll` with 50 (`preloaded`);
    `load_system()` loads `<System32>\d3dcompiler_47.dll` through the one
    `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` helper and verifies
    `GetModuleFileNameW` against `<System32>\d3dcompiler_47.dll` (a wrong path
    fails 50 `module-path`, never falls back). Only when `LoadLibraryExW`
    returns NULL (absent/unloadable) or `GetProcAddress(..., "D3DCompile")`
    returns NULL does the program fall back to the hand-assembled SM5
    containers for both VS and PS; `shaders=` records `fallback` for both and
    `shader-finding=` records the reason (and HRESULT); a passing fallback run
    still exits 0. Check: host (DLL absent and missing export choose fallback
    for both shaders, emit the finding, and pass stays 0); source
    (`d3dcompiler_47.dll` in `check_not_preloaded()`, loaded through the one
    `LOAD_LIBRARY_SEARCH_SYSTEM32` helper, not imported by `build.sh`).
62. `D3DCompile` fails on one or both shaders (failing HRESULT, NULL or short
    blob, or output failing `gears_dxbc_check`). Guard: VS (`vs_main`,
    `vs_5_0`) and PS (`ps_main`, `ps_5_0`) are compiled independently from
    `gears_hlsl` and checked by `gears_dxbc_check`; any shader whose compile
    fails falls back to its own hand-assembled SM5 container while the other
    keeps its compiled container when it succeeded. `shaders=` records each
    shader's form and container hash (`compiled`, `fallback`, or `mixed`), and
    `shader-finding=` records the compile failure (HRESULT and sanitized error
    text); a passing fallback run still exits 0. If the fallback container
    itself fails self-check, exit 50 (`setup-error`, phase `shaders`,
    `cause=shader-container`). Check: host (VS-only, PS-only and both compile
    failures; NULL blob; corrupt compiled container; result text shows each
    shader's form and finding; fallback self-check failure exits 50); source
    (`D3DCompile` on `gears_hlsl`, checked through `gears_shader_choose()`).
63. A compiled shader is refused by the device (`CreateVertexShader` or
    `CreatePixelShader` fails or returns NULL on a compiled container). Guard:
    no fallback is attempted when `D3DCompile` succeeded (fallback is only for
    DLL absent or compile error). A refusal on a live device ends with 50
    (`setup-error`, phase `resources`, `cause=shader-rejected`, `call=` the
    refusing call, its HRESULT, `shaders=` naming `compiled`, and a message
    naming the shader, `"compiled DXBC"` and its container hash); on a lost
    device before Flush it ends with 22 (`device-lost-before-submit`). Check:
    host (compiled VS and PS refused live -> 50, `"compiled DXBC"` and hash in
    message, no fallback; S_OK with NULL object -> 50; device lost -> 22);
    source (no fallback branch in `create_shared()`, refusals go to
    `shader_fail()` with the chosen form).
64. A compiled vertex shader's input signature does not match the input layout
    (`POSITION` and `NORMAL`, `R32G32B32_FLOAT`, offsets 0 and 12). Guard: two
    layers, neither falling back to the hand-assembled container. First, in
    phase `shaders`, `gears_dxbc_check_vs_layout()` parses the VS `ISGN` (or
    `ISG1`) chunk and requires exactly `POSITION` (index 0, sysval 0, float32,
    mask `xyz`, used) and `NORMAL` (index 0, sysval 0, float32, mask `xyz`,
    used); any mismatch ends 50 (`setup-error`, phase `shaders`,
    `cause=shader-layout`, naming the mismatch and compiled VS hash). Second,
    in phase `resources`, `CreateInputLayout` receives the chosen VS bytecode
    and any refusal or NULL layout goes to `shader_fail(GEARS_CALL_LAYOUT, ...)`
    (50 live, 22 if device lost). Check: host (`gears_dxbc_check_vs_layout`
    accepts assembled VS and compiled-style VS with RDEF/STAT, ISG1, reversed
    order or lowercase semantics; rejects missing `NORMAL`/`POSITION`, extra
    semantic, wrong index, wrong type, wrong mask, unused attribute, missing
    ISGN; `gears_shader_choose` returns `GEARS_CHOOSE_LAYOUT_ERROR` instead of
    falling back; `CreateInputLayout` refusal on compiled VS gives 50 live / 22
    lost; `gears_hlsl` declares `POSITION`, `NORMAL`, `SV_Position`, `COLOR`,
    `nointerpolation`, `SV_Target`, `register(b0)`); source (`gears_shader_choose`
    handles `GEARS_CHOOSE_LAYOUT_ERROR` with 50; `CreateInputLayout` goes to
    `shader_fail`).
65. The fallback container is refused too (both forms failed: `d3dcompiler_47.dll`
    was absent or `D3DCompile` failed, and then the hand-assembled SM5
    container fails self-check in phase `shaders` or is refused by
    `CreateVertexShader`, `CreatePixelShader` or `CreateInputLayout` in phase
    `resources`). Guard: self-check failure ends 50 (`setup-error`, phase
    `shaders`, `cause=shader-container`); device refusal (or S_OK with NULL
    object) on a live device ends 50 (`setup-error`, phase `resources`,
    `cause=shader-rejected`, naming the call, HRESULT, `"fallback DXBC"`, the
    container hash, and that both forms failed), while `shaders=` shows
    `fallback` and `shader-finding=` records why compile was not used; on a
    lost device before Flush it ends 22 (`device-lost-before-submit`). Check:
    host (fallback self-check failure -> 50; fallback VS, PS and input layout
    refused live -> 50 naming `"fallback DXBC"`, both-forms-failed and hash,
    with `shader-finding=` present; S_OK with NULL -> 50; device lost -> 22);
    source (`shader_fail` passes the chosen shader's form; `fill_common`
    carries `shader-finding` onto every result).

### H. Only the machine

50. The DLL's gate admits the program (row 14) and the first run passes.
    Expected only after boot 2's off-screen frame passes and the agreement
    names this image. Check: machine.
51. Mode 2 in a window on the desktop composed by dwm. Check: machine, started
    by the user's own double-click.
60. Mode 3 in a window on Microsoft's display driver with our GPU rendering
    (C1). Check: machine, started by the user's own click.
