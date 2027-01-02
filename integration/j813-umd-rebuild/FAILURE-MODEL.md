# UMD stack rebuild: how it could be wrong (written before the merge and before any build)

Scope: rebuild AuroraD3D11Triton.dll (and the files built with it), the renamed DXVK pair and vulkan_asahi.dll for Windows ARM64
on this Mac, with the toolchains already on disk, and bind every binary to its source commit, toolchain and command. Nothing is
registered, staged or installed. Known identities: 4a5fb596… (729a30c, ran on boots 140 and 153), d2939efc… (ce611b1),
06cec3d2… (ff94438); DXVK pair c36b1639… / 884b87ef…; vulkan_asahi 6a039e7f… (Mesa ad6e0e20, ran), 8ecacae4… (Mesa f98855c).

Each line: the failure, then the check that must catch it.

- R1 Wrong source tree: a dirty worktree, untracked or ignored files, or a regenerated file reach the compiler. Build only from
  `git archive` exports of named commits; record the tree id; every compiled input must lie in the export or in the pinned toolchain.
- R2 The merge changes UMD code: a conflict choice alters a compiled input. After the merge, umd/**, gpu/dxvk-port/** and
  integration/j813-primary-runtime/** must equal ff94438 byte for byte; the only other compiled inputs that may differ are 0240a506's
  drivers/AppleAgxWddm/core files, listed by name.
- R3 Toolchain or header drift since 2026-11-10: llvm-mingw, mingw import libraries, WDK/SDK 26100.6584. Compare current hashes with
  the pins in the preserved ce611b1 inputs-before.json; any difference is reported, not ignored.
- R4 The wrong compiler runs (script defaults point at missing $HOME/Toolchains, or a Homebrew clang). Set CC and TOOLCHAINS
  explicitly; record `--version` and the resolved path; the dependency files must name only pinned inputs.
- R5 Host inputs leak in (macOS SDK headers, a Python that changes a generated header). The staged winddk/d3d10umddi.h and every
  compiled header are hashed and compared with the preserved build's actual-compiled-inputs.json.
- R6 The build is not deterministic (link time, embedded absolute path, build id, link order). Calibrate: rebuild ce611b1 and require
  d2939efc exactly, with only the source root in `__FILE__` and the link time set from the preserved file. Two builds of one tree
  must match once those two inputs are fixed.
- R7 The path mapping changes more than `__FILE__`. Caught by R6: the calibration must be byte-identical, not "close".
- R8 Timestamp recovery patches the wrong bytes and misses a real match, or claims one by patching. Offsets are taken from
  llvm-readobj and proven on the calibration file; a found time is then given to the linker and the linker's own output is hashed.
- R9 A false "identical": hashing a stale copy, the unstripped file, or a copy in another folder. Hash the build's output path
  directly; record size; every quoted hash rechecked with shasum.
- R10 The DXVK gate is satisfied by a substitute: the original backend manifest (j813-bridge-lifecycle) is gone. Only a manifest
  produced by a DXVK build on this host may feed build-macos.sh's patch gates; never a hand-written one.
- R11 A build needs the network (git submodules, meson wraps, package caches). Builds run with downloads disabled; a missing input
  stops that part with the exact missing path.
- R12 A build writes into another worktree (Mesa source, external worktrees) or the takeover worktree. Build directories live in the
  scratch folder; git status of every touched worktree is recorded before and after.
- R13 Mesa from the wrong commit. Record the commit; calibrate the method against the preserved f98855c build 8ecacae4… before
  trusting a build of the fences tip.
- R14 Host workflows read the preserved copies or ~/.codex paths instead of this branch, or write under ~/.codex. Every workflow is
  run with explicit paths into this branch and the scratch folder; scripts that hard-code ~/.codex outputs are not run as is.
- R15 A workflow passes vacuously (zero cases, mutants not compiled, missing inputs read as success). Report cases, checks and
  mutants that failed as required, per workflow.
- R16 An environment failure (a removed pinned file) is reported as a regression, or the reverse. Each failure is classified with the
  missing path or the failing check.
- R17 The ICD JSON is regenerated with different bytes than 68381563… and called the same. Its source and substitutions are
  recorded; a byte mismatch is stated.
- R18 The identity of the shipped line is misreported: the branch-tip UMD compiles 0240a506's agxw_contract, so it cannot equal any
  earlier binary. Each build records which contract file hashes it compiled.

Added before writing the Mesa rebuild (after the UMD and DXVK results):

- R19 The Glass side of a reference Mesa build is not what we think. vulkan_asahi compiles Glass files (kmd-uapi-core,
  agxw_contract, the port overlay) and runs the port's scripts. A reconstructed AS tree must match every AS pin the reference recorded
  before its build counts as a calibration; where no pins survive (6a039e7f), the tree is a stated hypothesis and a miss is reported as
  a miss, not tuned until something matches.
- R20 The Mesa source is touched. Builds use a local `git clone --shared --no-checkout` of the on-disk Mesa repository (no remote,
  no fetch) in the scratch folder; the Mesa repository and its worktrees are not written.
- R21 Path-dependent bytes: vulkan_asahi embeds `__FILE__` relative to the meson build directory ("../../../../src/…"). The build
  directory must sit at the reference's depth under the source tree, or bytes differ for a path reason only.
- R22 A link-time search over a 54 MB file is slow and a wide window invites a false sense of coverage. Search only windows the
  records justify (Mesa commit time to the package commit that names the DLL), and state the window searched.

Added before the standard-only primary change (coordinator ruling B, 2026-11-17 23:15), case first:

- R23 After the change (scanout_candidate false, umd/compat/tritonResource.c:1059), the user-mode driver must request no allocation
  with AGXW_ALLOC_DIRECT_SCANOUT or AGXW_ALLOC_NO_CPU_MAP. That covers every CreateResource shape, with and without the runtime-device
  bridge, both in its own pfnAllocateCb requests and in the flags it hands the bridge to set. Mutant: the unchanged source (ff94438's
  tritonResource.c) must set them for the flip-buffer shape. Workflow: integration/j813-primary-runtime/run-create.py. Outside this
  case, and left unchanged by ruling: the allocation-pair probe (tritonResource.c:759-795, :1797-1798), which runs only in
  aurora-allocpair-probe.exe with AURORA_ALLOC_PAIR_PROBE=1, still requests one direct 257x129 allocation; dwm.exe cannot match its
  image-name check.
- R24 Observed, not gated: after the change a flip buffer is created without TRITON_D3D11_MISC_LINEAR_EXPORT (that flag is added only
  for linear candidates, :1101-1111). Its pages then hold the backend's chosen image layout, while the kernel's standard primary is
  linear rows of agxw_alloc_pitch (km/AppleAgxWddmMemory.c:15136-15149). The workflow records, per shape, whether the created texture
  asked for a linear layout.
- R25 EXPECTED RED, case only (coordinator ruling 2026-11-17 23:20; the user-mode fix waits for the driver reviewer's verdict).
  Every standard primary the create path makes must have asked the backend for a linear image, accepted only offset 0 and rows of
  agxw_alloc_pitch(width, flags), and handed the kernel a 64 KiB-rounded pitch × height allocation in a kernel standard format. Every
  primary it cannot make so (backend rows padded, no linear image, non-standard format) must fail closed: an error, no resource, and
  the runtime allocation retired. With an exact backend, every BGRA/BGRX primary must be created. Workflow:
  run-create.py variant standard-linear (create-linear-e2e.c), recorded RED/GREEN and not gating. Red at a37d8b7+: 27 of 27 cases
  violate (created without linear export).
  Extended by ruling PM16 (2026-11-17, both sides): the pitch of a standard primary is exactly width × 4, so PITCH_ALIGN128 must never
  be set where it would change it (12160 against 12096 at width 3024; a 3024×1964 shape is added). The declaration uses existing
  contract fields: bridge flag set exactly PRIMARY|SHAREABLE with PITCH_ALIGN128 cleared, and the reserved word the standard
  descriptor of width, height and format. The model now enforces DXVK's linear-export contract (render-target bind required, patch
  0005/0007). Red: 30 of 30.
  Fixed by the user-mode half of ruling PM16 (tritonStandardPrimaryLayout and the primary branch of tritonCreateAliasedTexture2D):
  green, 30 checks (9 created, 21 failed closed); now gating, with a37d8b7's source kept as its red mutant.

Added before the explicit linear-tight bit (coordinator ruling 2026-11-17 23:40, design rev2 S4 K16.3), case first:

- R26 A standard primary must carry AGXW_ALLOC_LINEAR_TIGHT = (1u << 10), listed in AGXW_ALLOC_FLAGS_ALL, and only a standard
  primary handed to the bridge may carry it. The kernel model in create-model.h applies the bridge's set/clear (Mesa
  agx_d3dkmt_bridge.c:590-600), validates with the contract as Mesa does, then the ruled S4 test: flags exactly
  PRIMARY|SHAREABLE|LINEAR_TIGHT (Memory.c:1877-1878 with the bit), standard descriptor, 64K-rounded width x 4 x height. A primary
  without the bit is refused there. Mutant: 15aae7b's source (PM16 without the bit) must stay red. Reopen: the user-mode reopen
  (tritonLinearPrimaryOpenShape) must accept a standard primary carrying the bit; integration/j813-primary-runtime/e2e.c mode 20.
  Red before the change: run-create.py change and standard-linear variants fail (flip buffers refused by the kernel model; the
  contract does not list the bit), run.py fixed fails at mode 20.

Added for the reviewer's first condition on the bit (coordinator, 2026-11-17 23:55), case first:

- R28 A failed measurement must fail the DDI create itself, with no handle left reachable. Through tritonCreateResource's real
  external-memory block (tritonResource.c:1876-1928, extracted verbatim) and the real create path, every primary the measurement
  refuses must:
  - reach the runtime as a failed create (pfnSetErrorCb with E_OUTOFMEMORY, the only value that does not remove the device,
    :1901-1920);
  - leave the resource without pResource, hKMResource, hKMAllocation or hAllocationRTResource;
  - retire the runtime allocation exactly once;
  - release every backend texture;
  - never take the device hold.
  Mutant: the same source with the layout refusal returning S_OK after retiring must be red. Workflow: run-create.py variant
  create-failure-reported (create-outer-e2e.c).

Added before the timestamp case (coordinator, 2026-11-17 23:35; case only, no driver change):

- R27 The answer about Mesa's timestamp is wrong because it was read, not run: the unit Mesa expects from AGXW_ESC_GET_TIME, what
  it does with the value, and what each consumer returns when the escape answers at 1 GHz, at 24 MHz, or fails. Workflow:
  integration/j813-umd-timestamps/run.py compiles the real Mesa bodies (d3dkmt_escape, d3dkmt_get_time, agx_get_gpu_timestamp,
  agx_init_timestamps, agx_gpu_timestamp_to_ns, hk_get_timestamp, Gallium agx_get_timestamp) from both the boot-153 Mesa (ad6e0e20)
  and the ship Mesa (1c230cc) against a model escape, and records each consumer's return in each scenario. Ways it could mislead:
  extracting a different body than the one compiled into vulkan_asahi (checked: the extracted file blobs are the committed ones, and
  Gallium is recorded as not built into the Windows ICD); a model escape that does not follow the escape ABI (it uses the real
  agxw_escape_header and AGXW_GET_TIME_SIZE from the matching Glass contract); a scenario that passes because nothing was
  read (each scenario checks the exact value).
