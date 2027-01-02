# DXIL corpus — authentic signed test vectors for `dxil2agx`

> [!NOTE]
> **Repository scope note (Glass):** Only `hlsl/`, `golden/`, `run.sh`, and
> this `README.md` live in `aurora-silicon/Glass`. The standalone
> `gpu/d3d12-agx/` compiler tools (`dxil2agx` / `dxil2spirv` / `spirv2agx`),
> compiled `dxil/` blobs, `disasm-dxil/` dumps, and `docs/driver-porting-map.md`
> referenced below are **not** committed in Glass (native D3D12 now ships via
> Mesa `AuroraD3D12.dll`). Running `gpu/dxil-corpus/run.sh` therefore requires
> an external checkout providing `dxil2agx`/`dxil2spirv` and compiled `.dxil`
> inputs; the `hlsl/` sources and `golden/` execution oracles remain valid
> references for D3D12 compute testing (`gpu/vkprobe/d3dcompute.c`,
> `d3dgolden.c`).

Eight hand-written HLSL shaders compiled to **real, signed DXIL** by Microsoft's
own `dxc.exe`, originally used as the acceptance suite for the external
`dxil2agx` DXIL→AGX compiler (`gpu/d3d12-agx/dxil2agx/`).

## Why this exists

`dxil2agx` already had a test suite, but its four fixtures were vendored from
dxil-spirv's regression suite — narrow, targeted cases (`bfi`, `ibfe`, `ubfe`,
`constant-struct-aggregate`) chosen to exercise *dxil-spirv's* front-end
edge cases, not to resemble shaders a game would actually ship. Passing them
established that the pipeline runs end to end; it could not establish how much
of D3D12 the pipeline actually covers.

This corpus answers that second question, and the answer turned out to be
sharply different from the first.

## Provenance

| | |
|---|---|
| HLSL sources | written for this project (`hlsl/`), no upstream code |
| Compiler | `dxc.exe` from **Windows SDK 10.0.26100.0**, run on the x64 validation box |
| Signing | `dxil.dll`, same SDK — **verified**: DXBC container magic + non-zero signature hash on all eight |
| Profiles | `cs_6_0`, `vs_6_0`, `ps_6_0` |
| Reference disasm | `disasm-dxil/*.ll`, emitted by `dxc -Fc` |

Signing matters and is not incidental: D3D12 rejects unsigned DXIL containers,
so an unsigned blob would not be representative of what the runtime actually
hands a driver. These are production-shaped inputs.

## What each shader is for

| Shader | Stage | Targets |
|---|---|---|
| `01_cs_buffer_add` | cs | simplest possible resource use — two SRV loads, one UAV store |
| `02_cs_groupshared` | cs | threadgroup memory + `GroupMemoryBarrierWithGroupSync` — a distinct AGX address space, not a generic pointer |
| `03_cs_wave` | cs | SM6 wave intrinsics (`WaveActiveSum`, `WaveReadLaneFirst`) — must map to AGX SIMD ops rather than scalarise |
| `04_cs_atomics` | cs | device-scope UAV atomics — distinct encoding from plain stores |
| `05_vs_passthrough` | vs | vertex stage: `SV_Position`, attribute input, cbuffer load |
| `06_ps_solid` | fs | smallest fragment shader, **zero resources** |
| `07_ps_texture` | fs | `Texture2D.Sample` + `SamplerState` — lands squarely on the texture/PBE descriptor encoding that `agx-genxml-pack-core` deliberately does not model |
| `08_cs_alu_mix` | cs | broad ALU coverage: int/uint/float mixing, bit ops, transcendentals, dynamic-trip-count loop |

## Baseline result (2026-07-23, before any fix)

**1 of 8 compiles.** Three distinct failure signatures:

| Assertion | Site | Shaders |
|---|---|---|
| `handle_idx >= 0 && "must be bindless"` | `agx_nir_lower_texture.c:57` (`texture_descriptor_ptr`) | 01, 02, 08 |
| `!"should've been lowered"` | `agx_compile.c:2491` (`agx_emit_instr`) | 03, 04, 07 |
| `!"Unhandled intrinsic"` | `agx_compile.c:1756` (`agx_emit_intrinsic`) | 05 |

The single shader that passes is `06_ps_solid` — **the only one in the corpus
with no resource declarations at all**:

```
; AGX disassembly for entry 'main' (fragment), 38 bytes total
   0: 6181010000000000       iter     r0_r1_r2_r3, cf1, cf0
   8: 480c0000               pixwait  12, 0
   c: 09010002f0fc0003       st_tile  r0_r1_r2_r3, 0, 255, 0, i32, xyzw
  14: 8800                   stop
```

Every shader declaring a `register(...)` binding or `groupshared` fails. That is
an unambiguous signal rather than scattered breakage, and it points at one
cause: `spirv2agx_cli.c` runs a **reduced** set of NIR lowering passes. Its own
README already says so honestly — `lower_flat_descriptor_index()` is documented
as a placeholder standing in for Borealis's real `hk_nir_lower_descriptors.c`,
which was explicitly out of scope when the tool was built. The assertions above
are precisely what calling `agx_compile_shader_nir()` without Borealis's
lowering pipeline looks like.

**This is the corpus doing its job.** "Works end to end" was true and remains
true; it was simply measured against inputs that avoided the hard part. The
number to move is now visible, attributable, and reproducible.

## Result after closing the gap (2026-07-23)

**8 of 8 compile**, and each one's AGX disassembly was checked by hand against
its HLSL (real threadgroup `lstore`/`lload`/`barrier` for `02`, real `atomic`
for `04`, real SIMD `simd`/`ballot`/`shuffle` for `03`, a real `smpf` texture
sample for `07`, real `st_var` UVS writes with a correct `mul(mvp, ...)` FMA
chain for `05`, real transcendentals + a dynamic-trip-count loop for `08`) —
see `gpu/dxil-corpus/run.sh`, which encodes the same per-shader signature
checks so this is a one-command, reproducible score rather than a claim to
take on faith:

```sh
export PATH=$TOOLCHAINS/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$PATH
gpu/dxil-corpus/run.sh
```

The fix was almost entirely a matter of establishing and porting Borealis's
*real* ordered NIR lowering pipeline (`hk_lower_nir()` /
`src/asahi/vulkan/hk_shader.c` in the Mesa tree) into `spirv2agx_cli.c`, plus
one upstream-DXIL-frontend config change:

- **Buffer/UAV descriptor access** (fixed 01, 03, 04, 08 outright; needed by
  02 too): `dxil2spirv_cli.cpp` was changed to request dxil-spirv's SSBO
  descriptor representation (`DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO`) for
  `StructuredBuffer`/`RWStructuredBuffer`/raw-buffer SRVs and UAVs, instead of
  dxil-spirv's default texel-buffer/image representation for those resource
  kinds. This is a real, documented dxil-spirv option (`dxil_spirv_c.h`'s own
  comment: *"For untyped buffer types, we can select whether to use an SSBO
  implementation or texel buffer one"*) — not a workaround. Once the SPIR-V
  says SSBO, `spirv2agx_cli.c`'s existing cbuffer-only flat-descriptor
  placeholder handles it unmodified, because a D3D structured/raw buffer's
  SSBO representation is exactly the same NIR shape (`vulkan_resource_index` +
  `load_vulkan_descriptor` + explicit-io) a cbuffer already used. This also
  required relaxing dxil-spirv's default 16-byte minimum SSBO alignment to 4
  bytes (`DXIL_SPV_OPTION_SSBO_ALIGNMENT`), since `StructuredBuffer<float>`/
  `<uint>` only have 4-byte element alignment.
- **`needs_g13x_coherency`**: the reduced key's `U_TRISTATE_UNSET` aborted in
  `agx_pack_instr()` as soon as a shader contained an atomic (a real hardware
  quirk bit, not tuning). This is genuinely a *target-part* choice with no
  safe default across this project's own target matrix: per
  `docs/driver-porting-map.md` ("Silicon generations"), the confirmed
  bring-up target is M1 (T8103), and M1 Pro/Max/Ultra (T6000/T6001/T6002)
  are explicitly supported too — G13 multi-cluster is a first-class target
  here, not one that can be assumed away, and the `num_dies > 1` half of the
  quirk condition applies to *any* Ultra part regardless of generation.
  `spirv2agx` now takes an explicit `--g13x-coherency=yes|no|unset` flag
  (default `unset`, valid per `agx_pack.c:807-810` for the atomic-free
  majority of shaders) and hard-errors, rather than guessing, for any shader
  that contains an atomic and didn't get one. `gpu/dxil-corpus/run.sh` passes
  `--g13x-coherency=no`, i.e. base M1 / single-die non-Ultra, as this
  corpus's documented baseline target — not "no G13 target".
- **Groupshared + barrier** (02): added `nir_lower_vars_to_explicit_types` /
  `nir_lower_explicit_io` for `nir_var_mem_shared`, plus a *second*
  `agx_preprocess_nir()` call late in the pipeline (Borealis calls it
  twice; the second call is what runs `agx_nir_lower_shared_bitsize()`,
  which AGX's local-memory instructions hard-require — a 16-bit offset — and
  which is a no-op the first time since shared memory hasn't been lowered to
  explicit `load_shared`/`store_shared` yet at that point).
- **Vertex input attributes** (05): a synthetic flat per-attribute VBO model
  (one placeholder buffer per attribute, exact real format matching the
  HLSL's own declared type) feeding Mesa's real `agx_nir_lower_vbo()`, plus
  `nir_recompute_io_bases()` (without it, every vertex attribute's
  `load_input` silently aliased index 0 — a real bug caught by manually
  reading the disassembly, not just checking "did it compile").
- **Vertex output / hardware UVS** (05): `agx_nir_lower_uvs()`, matching
  Borealis's `hk_lower_hw_vs()`.
- **Texture sampling** (07): a synthetic bindless descriptor-heap model —
  one placeholder heap-base uniform, written via an explicit shader preamble
  (`nir_store_preamble()`), with each `(binding)` given a distinct byte
  offset into it — feeding the real `nir_bindless_image_agx()` /
  `nir_bindless_sampler_agx()` intrinsics and `agx_nir_lower_texture()`
  exactly as Borealis's real descriptor-heap lowering would. Unlike the
  buffer/VBO placeholders, real texture *descriptor bytes* (image dimensions/
  pixel format/tiling) are genuinely PSO/VkImageView state this tool cannot
  recover from the shader alone and does not attempt to fabricate — but
  those bytes are irrelevant to whether the compiler *produces* correct AGX
  instructions (same "this tool never dereferences that address; nothing
  executes" scope as every other placeholder here), so this was tractable
  without inventing anything hardware-specific.
- **Wave intrinsics** (03) needed no new code at all: `agx_preprocess_nir()`
  (called early, already part of the original pipeline) already lowers
  `OpGroupNonUniform*` to AGX-native `reduce`/`ballot`/`read_invocation`
  intrinsics via `agx_nir_lower_subgroups()`; `03` was blocked purely by the
  same UAV-descriptor issue as `01`/`04`/`08`.

Full details, file:line citations, and the exact NIR/AGX diffs are in
`gpu/d3d12-agx/dxil2agx/tools/spirv2agx/spirv2agx_cli.c` and
`gpu/d3d12-agx/dxil2agx/tools/dxil2spirv/dxil2spirv_cli.cpp` (see the comments
at each lowering pass and placeholder model), and in
`gpu/d3d12-agx/dxil2agx/README.md`'s updated "What's real vs. simplified"
section.

## Golden references — `golden/`

The corpus is not only a compiler test. `01_cs_buffer_add` has been **executed
on real hardware** through the complete D3D12 path — signed DXIL → our
vkd3d-proton build → AMD GPU → readback — and its output recorded in
`golden/01_cs_buffer_add.golden`:

```
INPUT   A[i] = i        INPUT  B[i] = 2*i
EXPECT  Out[i] = 3*i    for i in [0,64)     — all 64 verified, 0 mismatches
```

That makes it an **acceptance oracle**: any implementation claiming to run this
shader, including the native D3D12-on-AGX driver in `gpu/d3d12-agx/`, must
reproduce these exact values against this exact container — and can be checked
against them **without a Windows machine in the loop**. The harness that
produced it is `gpu/vkprobe/d3dcompute.c`, which is also staged into all three
bundles, so the same measurement can be repeated on the M1 once an ICD exists.

All five compute shaders have since been executed and recorded
(`gpu/vkprobe/d3dgolden.c` generalises the harness to a table). **Crucially,
they are not all comparable the same way**, and a suite that pretended otherwise
would fail a correct AGX driver for the wrong reasons:

| Shader | Oracle class | What may be asserted |
|---|---|---|
| `01_cs_buffer_add` | **exact, portable** | `Out[i] == 3i`, bit-for-bit |
| `02_cs_groupshared` | **exact, portable** | `Out[i] == 63-i`, bit-for-bit — threadgroup memory + barrier have exactly-defined semantics |
| `03_cs_wave` | **architecture-dependent** | *not* a bare equality. See below |
| `04_cs_atomics` | **partially exact** | `Counter[0]==64` and `Counter[1]==63` exactly; `Counter[2..65]` only as a **permutation** of 0..63 |
| `08_cs_alu_mix` | **tolerance only** | relative tolerance (1e-5); `sqrt`/`sin`/`log2` are not required to be bit-identical across vendors |

Two results were worth decoding rather than just recording:

**`03_cs_wave` returned 519 on every lane.** That decomposes exactly as
`496` (`WaveActiveSum` of lane over 0..31) + `23` (`WaveActiveCountBits(lane>8)`,
lanes 9..31) + `0` (`WaveReadLaneFirst`) — so the device ran at **wave width
32**. A wave64 device would legitimately return `2016 + 55 + 0 = 2071` and still
be correct. Apple AGX is simd32, so an AGX implementation is *expected* to also
produce 519 — but the assertion must derive the expected value from the reported
subgroup size, never hard-code 519.

**`08_cs_alu_mix[0]` returned 4294967296.0.** `In[0]=0`, so `firstbithigh(0)`
returns `-1` (`0xFFFFFFFF`) per the HLSL/D3D definition, and
`(float)4294967295u` rounds to exactly `2^32` in float32. Defined and
deterministic, but sitting on the float32 precision edge — a relative-tolerance
comparison handles it, an absolute one will not.

`04_cs_atomics` came back in identity order this run. That is scheduling luck.
Asserting it would produce a test that passes on AMD and fails on AGX for a
reason that has nothing to do with correctness.

The run deliberately uses **root descriptors, not descriptor tables**, so it
tests the execution path (PSO creation from DXIL, dispatch, fence, readback)
rather than descriptor plumbing. Descriptor handling is the subject of the
compile-side failures above and is better isolated separately.

## Interpreting future scores

Report the honest fraction. A pass means the shader compiles **and** its AGX
disassembly plausibly corresponds to the HLSL — `04_cs_atomics` must show atomic
instructions, `02_cs_groupshared` must show threadgroup memory access. Code that
compiles to obviously wrong instructions is a failure, not a pass. Weakening an
assertion or special-casing a shader to raise the score defeats the entire point
of having the corpus.

## Reproducing

The whole corpus, scored, in one command (see "Result after closing the gap"
above for what counts as a pass):

```sh
export PATH=$TOOLCHAINS/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$PATH
gpu/dxil-corpus/run.sh
```

This is also wired into `dxil2agx`'s own test tree as a second, additive
suite (`gpu/d3d12-agx/dxil2agx/tests/run_corpus_tests.sh`) alongside its
original 4-fixture `run_tests.sh`, which it does not modify or replace.

A single shader, by hand:

```sh
export PATH=$TOOLCHAINS/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$PATH
gpu/d3d12-agx/dxil2agx/dxil2agx -s cs gpu/dxil-corpus/dxil/01_cs_buffer_add.dxil /tmp/o.bin -d /tmp/o.txt
```

Stage mapping follows the filename: `*_cs_*` → `cs`, `*_vs_*` → `vs`,
`*_ps_*` → `fs`.

Regenerating the DXIL requires a Windows machine with the SDK; the checked-in
blobs mean routine work does not need one. `hlsl/build.bat` is the exact script
used, and it expects the sources in `C:\build\dxil-corpus`.
