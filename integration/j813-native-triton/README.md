# J813 offline registered native Triton candidate (`0.19.23.1`)

> [!NOTE]
> **Historical Nov 2026 bring-up candidate (superseded on `unified-windows`).**
> Glass now defaults to the native Mesa D3D11 UMD (`AuroraD3D11.dll`, see
> [`integration/agx-native-d3d11/README.md`](../agx-native-d3d11/README.md))
> shipped inside the Display-class `AppleAgxWddm.inx` (`0.1.999.0`) package;
> Triton+DXVK is retained only as the optional `AGX_WDDM_D3D11_BACKEND=triton`
> fallback (`umd/`).

This is an **offline registered native Triton candidate**, not an installation or Windows qualification. It keeps the signed AppleAgxWddm **0.19.23.0 SYS byte-identical** and derives INF package **0.19.23.1** solely for DriverStore copy/registration. System class, hardware ID, service, security, G17R/profile and one-shot activation remain unchanged. No `.24`, primary, scanout or sharing changes are included.

From this checkout, with existing cached tools only:

```
python3 integration/j813-native-triton/build-umd.py --out build/native-triton/umd-NEW
# Review component.json and substitute its independently checked SHA below.
python3 integration/j813-native-triton/package.py --out build/native-triton/candidate-NEW --umd-component build/native-triton/umd-NEW/component.json --umd-component-sha256 REVIEWED_SHA
python3 integration/j813-native-triton/catalog.py --prepare build/native-triton/candidate-NEW --out build/native-triton/catalog-inputs-NEW
python3 integration/j813-native-triton/e2e.py --out build/native-triton/workflow-NEW --umd-component build/native-triton/umd-NEW/component.json --umd-component-sha256 REVIEWED_SHA
```

The selected Triton is a constrained build of the frozen FREE source: its actual CreateDevice entry requires exact process-local `HONEYKRISP_RT_DEVICE=1` before touching runtime/private device state or creating the nested backend. The probe sets this opt-in only for itself. Unmodified applications, including DWM, receive an unsupported-device result instead of entering a separate raw KMT path. This is explicit native D3D11 qualification, not general DWM readiness. The frozen FREE binary remains unchanged.

The package has eight DriverStore members: unchanged signed SYS, derived INF, selected real `AuroraD3D11Triton.dll`, the private `dxvk_d3d11.dll`/`dxvk_dxgi.dll` pair, corrected `vulkan_asahi.dll`, fixed `dxvk.conf` and its adjacent ICD JSON. The scaffold is excluded. The probe lives separately; it is not registered or installed as a driver. The frozen FREE manifest's stale top-level ICD scalar is preserved in its original file and never treated as the selected ICD identity. The selected ICD is exactly `6ed7380a57db59def52ab4603909b9c7f298649ed9584844f083905739494213`.

Catalog/signing preparation is concrete but incomplete until Windows acts. `AppleAgxNativeTriton.cdf` uses the already-used SHA256/ARM64 makecat format. `catalog.py --prepare` extracts genuine Authenticode SIP digests with the existing host `osslsigncode extract-data` for all five PE members and computes raw SHA256 for the three other members. It writes a plan tied to the exact package/CDF hashes. It neither signs nor generates a synthetic deployable catalog. Root must:

1. Reconfirm current identity and rollback availability. `rollback/` contains exact old `.23` SYS/INF plus signed CAT `380ef94f…93e0`, bound to actual boot122/run79 authenticated natural installation and Windows `Valid` response; the observed published INF was `oem60.inf`. This is historical proof, not a fresh current-state assertion.
2. Stage the exact immutable files into a protected create-only directory and run the already-owned cached `makecat.exe /v AppleAgxNativeTriton.cdf`, working directory at the staged package root. Parent owns source/signature verification, bounded child/tree/capture and complete transport; no invocation is performed here.
3. Copy the authenticated CAT response into a new host artifact, then run `catalog.py --check ACTUAL.cat --plan catalog-inputs-NEW/catalog-plan.json --plan-sha256 REVIEWED_PLAN_SHA --out check-NEW`. It requires exactly eight expected SHA256 SIP/raw members plus eight compatibility tags; unexpected members, duplicates, wrong kinds or digests stop.
4. Sign only that authenticated member-checked CAT using the existing cached OEM test certificate/chain workflow, preserving the unsigned catalog. Recheck exact membership and existing CMS/messageDigest/RSA chain verification. The existing known OEM test-CA OpenSSL PKIX limitation is not permission to skip Windows trust. No network timestamp is needed.
5. Create a **new** complete signed-delivery revision adding the CAT beside the eight driver members, and run actual Windows catalog/member trust verification for every member. Preserve the initial preparation package. No deployment-ready claim exists until this and rollback binding pass.

Fresh activation must use root's existing normal-health→policy1→one-shot guard→retained owner flow, updated explicitly for package version `.23.1` and unchanged loaded SYS `.23.0`; do not relax existing generic `.23.0` string gates silently. After installation, query the actual expanded DriverStore root and actual KMT DX11 filename. Do not guess an OEM INF name, folder hash, LUID, owner PID or future boot. A successful registry readback alone does not prove the runtime will load this UMD.

The Vulkan loader requires a separately owned temporary standard ICD registration naming this newly installed `native-triton-icd.json`. Reuse the audited durable prior-state/nonce transaction and restore-only recovery, adapted explicitly to this package's immutable JSON/path. This INF deliberately does not create a global ICD registration or machine-wide environment variables. Registration remains pending while any owned child is uncertain; no follow-up request is permitted in that state. KMD registration rollback and the temporary ICD transaction are different obligations.

Root must acquire and authenticate current System32 `dxgi.dll` and `d3d11.dll` SHA256/length/signature facts before the child. The probe also pins the already-observed exact `vulkan-1.dll` and `d3dcompiler_47.dll`. An actual invocation has only this form, with root-owned values substituted (no code here executes it):

```
native-triton-arm64.exe --j813-luid HHHHHHHH:LLLLLLLL --runtime-dir "ACTUAL_DRIVERSTORE_ROOT" --j813-output "FRESH_OWNED_OUTPUT" --compiler-sha256 a32fc7f9b88c8774db9d0032885397fa879f2328f3fd12ec901ef40831d03b96 --system-dxgi-sha256 AUTHENTICATED_SHA --system-d3d11-sha256 AUTHENTICATED_SHA
```

Use the existing bounded native/wtrun controller, single invocation and no retry. All six options are mandatory and unique; alternate modes are not admitted. It holds exact input bytes, rejects inherited graphics overrides/preloaded graphics modules, limits DLL search, loads System32 entrypoints, matches one exact nonsoftware LUID and rechecks the created device's LUID. It queries KMT DX11 filename on that LUID, closes the metadata handle, and refuses anything but the actual DriverStore Triton path. Device creation requests only FL11.0/UNKNOWN. It then executes the unchanged 64-word compute and 64×64 graphics/readback workload and releases owned resources.

The provider observation uses existing read-only ABI4 exports, never invokes runtime callbacks manually. Provider count must be one with live real runtime handles, then zero/revoked/no inflight after synchronous device release. The unchanged corrected ICD prints an unconditional actual bridge-install event; the oracle matches its runtime device/callback pointers to that snapshot. Its optional per-callback file logging is compiled out at `AGX_GPU_DIAG=0`; no counter/timing claim is made. Actual callback routing is established by those mode/provider/install facts plus the immutable bridge function-table implementation and independently authenticated real GPU work/journal. The probe never enables global logging or modifies any UMD/ICD bytes.

For exported capture, keep `stdout.txt`, `stderr.txt`, the five `output/` numerical/shader artifacts, and `process.json` written only from authenticated natural child completion. Required process fields are exact `exit_code:0`, `natural_exit:true`, `capture_complete:true`, `timed_out:false`, `child_termination_confirmed:true`. `system.json` contains exactly the two authenticated system DLL facts `{name:{sha256,length}}`.

```
python3 oracle.py CAPTURE --luid HHHHHHHH:LLLLLLLL --driver-store ACTUAL_DRIVERSTORE_ROOT --output-root FRESH_OWNED_OUTPUT --system-json system.json
```

`PASS_NATIVE_CAPTURE` is not standalone hardware qualification. Root must also bind installed/loaded SYS and INF/catalog identity, actual journal continuity and per-owner queue/fence retirement, zero inflight/fault/loss, no new TDR, known native child absence, correct ICD restoration and retained graceful shutdown. CreateDevice alone, a published provider alone, or raw DXVK output cannot pass. Successful private native resources do not qualify ordinary fragmented sharing, cross-process security, primary/Present, DWM selection, physical scanout or desktop smoothness.

Offline workflow results label Windows/COM responses as modeled. Real ARM64 compilation, real SDK ABI checks, repeated PE identity, donor/package derivation, actual SIP digest extraction and negative package/capture admissions are preserved. The first actual Windows boundary still requires root review and actual PS5 type/path/array validation before any mutation. No current hardware, active served inventory or frozen source is changed by this implementation.
