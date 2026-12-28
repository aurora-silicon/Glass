# Primary resource reopen candidate

This candidate preserves the existing standard allocation ABI. Triton reopens an exact `PRIMARY|DIRECT_SCANOUT|SHAREABLE|NO_CPU_MAP` allocation through the runtime's local allocation handle, passes the private linear-image flag to the unchanged DXVK backend, and verifies the resulting Vulkan offset, pitch and size. It retains the borrowed texture/device lifetime and never substitutes an NT handle, donor or newly allocated backing for this primary. The ordinary non-primary path is unchanged. A failed import that returns a texture releases it.

Mesa records the `NO_CPU_MAP` fact from successful authoritative KMD metadata queries for local and external imports. Its map path checks the pool's exact allocation identity and refuses the prohibition before `Lock2`. This is internal metadata, not a wire or KMD ABI change. No UMD opt-in, v6 producer ownership check, unified activation gate or KMD allocation guard is removed.

The supported reopen shape is one 2D BGRA/BGRX UNORM or SRGB image, one sample and a 64 KiB rounded allocation. GPU-only primaries retain exact `width*4` pitch. Standard CPU-visible `PRIMARY|SHAREABLE` allocations, with optional `PITCH_ALIGN128`, use the exact `agxw_alloc_pitch` result. Both roles require actual backend offset, pitch and size to match. Planar formats, multisampling and layouts the backend cannot reproduce remain unsupported. No tight-stride lowering was added: the J813 2560-pixel row already has 128-byte alignment.

`STANDARD-FAILURE-MODEL.md` and new standard-primary lifecycle cases preceded the admission change. The unchanged ce611b1 source failed the valid standard-primary reopen. The corrected workflow passes 121 checks while retaining the GPU-only CPU-map refusal and ordinary non-primary control; it also rejects the previous classifier and four targeted omissions. CPU-visible storage is authoritative KMD metadata, not a D3D staging-texture request. Mesa f98855c already preserves that distinction and requires no source change. Standard-primary KMD copy-in/out, snapshot ownership, OS locking and actual GPU/CPU coherence are separate integration boundaries, not results of this modeled reopen workflow.

## Open reference lifetime

The current replay imports through `tritonOpenResourceNow`, rotates the runtime handle and runs the real destroy and deallocation helpers. The consumer must close the original open once after releasing the texture. The creator must still be able to close its allocation separately. Failure paths must leave the creator intact. A mutation that omits the consumer close must fail. The reserved `AGXW_ALLOC_LINEAR_TIGHT` bit must be rejected before import.

The replay models a single thread and immediate completion. It does not exercise concurrent release, delayed opens, GPU fence waits, write watch or physical scanout. Use the Windows resource test for both release orders.

## Evidence and reproduction

`FAILURE-MODEL.md` predates the production changes. `run.py` compiles actual Triton allocate/open/destroy functions, actual Mesa borrowed-import/map/free bodies and the real allocation pool/contract. Windows runtime callbacks, COM, Vulkan layout queries, GPUVA adoption and OS effects are modeled. The actual backend implementation is source-bound, not executed by the host replay.

Use a Glass checkout with the historical commits for the two predecessor controls. Point the replay at the matching Windows Mesa checkout and a fresh output directory.

```sh
python3 integration/j813-primary-runtime/run.py \
  --mesa /path/to/mesa \
  --out /absolute/new/e2e-directory
```

Each run records source hashes, build arguments and results for all variants in `result.json`. The historical `build/primary-runtime/e2e-dev-03/result.json` contains 76 successful lifecycle checks, a compiled predecessor failure and four targeted omission failures (linear role, row pitch, map refusal and failed-import release). The initial extractor compile failure and earlier evidence are preserved. Native UMD receipts come from `build-umd.py --out /absolute/new/build-directory`; the Mesa recipe, environment, source/tool hashes, compiler dependencies and generated-input hashes are recorded in its component receipt. The local SDK and host runtime are not hermetic attestations.

## Integration and physical qualification

This is a component candidate for the separately owned unified display work. It is not an installed package and does not enable DWM. Keep the native .23.2 baseline and frozen .24/.25 evidence unchanged. Before hardware, combine this candidate with reviewed canonical primary provisioning, CPU/GPU/DCP ownership and unified startup, then review the exact resulting package.

The first hardware campaign must preserve an offscreen native control, then create and reopen one real primary through standard runtime callbacks. Record that both views name the same KMD allocation and canonical backing, validate measured row/layout and the actual GPU output, and show that accidental CPU-map requests are refused. Present only after genuine GPU retirement; prove the D590 predecessor retires before releasing or reusing its lease. Destroy the reopened view and creator in both valid orders without deallocating the other's ownership. Capture journal faults, outstanding references and exact cleanup. A working offscreen control alone cannot qualify primary sharing, scanout or DWM.
