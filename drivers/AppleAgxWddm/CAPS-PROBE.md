<!-- SPDX-License-Identifier: MIT -->
# Caps probe — hardware measurement request

> [!NOTE]
> **Historical bring-up runbook (superseded).** Written for `0.1.25` when the
> package bound 2 HWIDs (`ACPI\NTAS0024` + `Root\AppleAgxWddm`), shipped
> `AgxwStartMode=0`, and bundled Triton + DXVK. On `unified-windows` HEAD,
> WDDM 2.0 GpuMmu is proven and shipped in `AppleAgxWddm.sys` (`DriverVer
> 0.1.999.0`, WDDM 2.4 `0x9006` / opt-in 2.5 `0xA00B`, Pure Dynamic UMA,
> unified display+render), `AppleAgxWddm.inx` ships **`AgxwStartMode = 2`**
> across 30 hardware IDs (29 ACPI IDs + `Root\AppleAgxWddm`), and the default
> UMD stack is native Mesa `AuroraD3D11.dll` + ARM64X `AuroraD3D12.dll` +
> `vulkan_asahi.dll`. `Root\AppleAgxWddm` and `AgxwStartMode = 1` remain
> available for manual probe diagnostics; see [`README.md`](README.md).

**What this answers:** whether dxgkrnl on Windows 11 ARM64 (10.0.26200) accepts
a **WDDM 2.0 GpuMmu** adapter whose page-table geometry implies a **16 KiB
page**, and whether it then engages the GpuMmu path.

That is `CONTRACT.md §11` items 1–2 and `README.md §3.0` — **the largest open
architectural risk in this driver**, and the one that gates task #11's entire
userspace GPU-VA model. If the answer is no, the WDDM 2.0 decision reopens and
the fallback is the WDDM 1.3 aperture/patch model the UTM prior art shipped.

**Why it is worth running now:** it needs no working GPU.

- No MMIO is mapped, no firmware is booted, no initdata is exchanged. So it is
  **unaffected by the broken `P_GPU_INITDATA_FILL` boot chain** and does not
  wait on it.
- No interrupt is connected and no DPC is queued, so it **cannot contribute
  load to the `CLOCK_WATCHDOG_TIMEOUT` investigation**. The driver is inert by
  construction, and `tests/AgxwStartModeTests.c` asserts that as a property
  rather than a comment.
- It does not involve `AppleAgxGpu` at all, so it cannot disturb the existing
  GPU driver.

---

## 1. Status: the package is built and verified

**Install-failure post-mortem, 2026-08-06.** The 0.1.0.0 package could not be
installed at all: `pnputil /add-driver AppleAgxWddm.inf /install` failed with
*"The system cannot find the file specified"*, because the INF's
`[SourceDisksFiles]` named `AuroraD3D11.dll` and `AuroraD3D11_x86.dll` and the
package shipped neither. SetupAPI stages every `[SourceDisksFiles]` member
before anything else happens, so one missing file refuses the whole package —
the probe run was lost before any dxgkrnl question was asked. 0.1.1.0 fixes
it: a real native ARM64 UMD now ships signed and catalogued in the package, the
nonexistent x86 DLL is gone from the INF (its WOW registration is deferred
until an x86 build exists),
and both the package builder and the verifier now fail closed if any
`[SourceDisksFiles]` member is absent from the package.

The current 0.1.25 package replaces the original non-rendering skeleton with
the complete colocated userspace chain: `AuroraD3D11Triton.dll`, the renamed
`dxvk_d3d11.dll`/`dxvk_dxgi.dll` pair, the Honeykrisp D3DKMT
`vulkan_asahi.dll`, and its machine-registered loader manifest. Every PE and
the JSON manifest is a catalog member; package verification checks the UMD
entry point, renamed DXGI import, Vulkan ICD exports, and Vulkan 1.4 manifest.

```
tools/internal/driver/build-apple-agx-wddm-package.sh   -> signed package
tools/internal/driver/make-apple-agx-wddm-catalog-qemu.sh
tools/internal/driver/verify-apple-agx-wddm-package.sh  -> PASS
```

Output at `build/apple-agx-wddm-stage/package/`, embed-signed on the host with
`osslsigncode` and catalogued by MakeCat + SignTool inside the WinPE QEMU VM,
using the WDK `OEM_Test_Cert_2017` lab certificate — the same path every other
driver in this repo takes.

The verifier asserts the INF binds both node IDs, ships `AgxwStartMode = 0`, is
demand-start, is an ARM64 PE, and actually linked `displib`. That last check is
not an import-table check: a miniport does not *import* dxgkrnl, so an import
check would pass a driver whose `DxgkInitialize` had been dead-stripped. It
looks for the runtime strings `displib` emits instead.

`devcon.exe` (ARM64, from the WDK) is staged **inside the package** so the
target needs nothing else.

---

## 2. Which PnP node — Option A, root-enumerated

The INF binds **two** hardware IDs to the same install section:

- `ACPI\NTAS0024` — the real adapter, deliberately distinct from
  `AppleAgxGpu`'s `ACPI\NTAS0023` so the two front ends can never race for the
  same hardware (`README.md §5`).
- `Root\AppleAgxWddm` — **this probe.** Root-enumerated devices are never
  created by enumeration; one exists only if someone deliberately installs it.
  So this ID cannot bind by accident, cannot contend for the GPU, and needs no
  SSDT change — which is what makes the probe independent of the GPU entirely.

What the driver *does* is governed by `AgxwStartMode` regardless of which node
it bound to, so the probe node carries no extra privilege.

**The open question this run also answers:** whether dxgkrnl accepts a
root-enumerated *full display miniport* at all. IddCx drivers are root-enumerated
routinely, but that is a different driver model, and neither the WDK headers nor
the PCI-bound UTM prior art settle it. If it refuses, that refusal is a
first-class result and `ACPI\NTAS0024` is the known-good fallback.

---

## 3. Install and enable

Run from the package directory, elevated. Test signing is already on.

```console
:: 1. Stage the driver into the driver store.
pnputil /add-driver AppleAgxWddm.inf /install

:: 2. Create the root-enumerated node. THIS is what makes the device exist;
::    step 1 alone only stages the package.
devcon.exe install AppleAgxWddm.inf Root\AppleAgxWddm

:: 3. Find the device and its driver-key index.
pnputil /enum-devices /class Display /connected
```

Then find the class-key index whose `MatchingDeviceId` is `root\appleagxwddm`:

```console
for /f %K in ('reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"') do @reg query %K /v MatchingDeviceId 2>nul | find /i "appleagxwddm" >nul && echo %K
```

```console
:: 4. Turn ON caps-probe mode. It ships DISABLED and must stay that way in the
::    package -- the build and the package verifier both fail if that default
::    changes. This is a per-boot, by-hand action.
reg add "<CLASSKEY from step 3>" /v AgxwStartMode /t REG_DWORD /d 1 /f

:: 5. Restart the device so StartDevice re-runs.
devcon.exe restart Root\AppleAgxWddm
```

Two failure points worth separating, because they look alike and mean opposite
things:

- **Step 2 fails, or no device appears.** An INF/binding failure — send the
  `C:\Windows\INF\setupapi.dev.log` tail. Not a caps result.
- **The device appears but is flagged with a problem code.** That *is* a result:
  it most likely means dxgkrnl declined the adapter. Send the problem code and
  the event log below; the probe record may still exist and is worth reading.

---

## 4. What to read back

**The one value that matters:**

```console
reg query "<CLASSKEY from step 3>" /v AgxwCapsProbeResult
```

It is a `REG_BINARY` of `struct agxw_probe_result` (`core/agxw_startmode.h`),
little-endian, 60 bytes, written after **every** `QueryAdapterInfo` call — so a
record exists even if the adapter never finishes starting, which is exactly the
case where it is most valuable.

Please also send:

```console
:: Did the adapter start, and if not, why?
pnputil /enum-devices /class Display /problem
:: dxgkrnl's own view.
wevtutil qe System /q:"*[System[Provider[@Name='Display']]]" /c:40 /rd:true /f:text
```

**Send me the raw hex of `AgxwCapsProbeResult` — do not interpret it.** I will
decode it; the field meanings are pinned in the header and I would rather read
the bytes than a summary.

### What the fields mean, so the output is legible to you too

Offsets in bytes, all `uint32` little-endian:

| Off | Field | Reading |
| --- | --- | --- |
| 0 | `magic` | must be `41 47 58 50` (`'AGXP'`) |
| 16 | `qai_types_requested` | **the headline.** Bit 1 = DRIVERCAPS, bit 3 = GPUMMUCAPS, bit 4 = PAGETABLELEVELDESC |
| 20 | `pagetable_levels_requested` | expect `0x7` — levels 0, 1, 2 |
| 24 | `undersized_output_buffers` | non-zero ⇒ our pinned WDK disagrees with the running OS |
| 32 | `start_completed` | 1 ⇒ StartDevice returned success |

**The verdict, in one line:** if bits 1, 3 **and** 4 are all set in
`qai_types_requested`, dxgkrnl engaged the GpuMmu path and accepted the
geometry — WDDM 2.0 stands. If bit 1 is set but 3 and 4 are not, VidMm declined
GpuMmu, and that is the falsifier.

`agxw_probe_gpummu_engaged()` encodes exactly that rule, so the analysis cannot
drift from the data.

---

## 5. Possible outcomes and what each means

| Outcome | Reading | Consequence |
| --- | --- | --- |
| bits 1+3+4 set, `start_completed = 1` | GpuMmu engaged, geometry accepted | **WDDM 2.0 confirmed.** Proceed to the hardware lift and the paging DDIs. |
| bit 1 set, 3+4 clear | VidMm declined GpuMmu | **Falsifier for `CONTRACT.md §11` item 1.** Reopens WDDM 1.3 vs 2.0; I would report to you before task #11 builds further on VA ownership. |
| `pagetable_levels_requested` ≠ `0x7` | VidMm wants a different level count | Our 3-level/39-bit description is not what it expects; recoverable by re-describing, but I need the actual value. |
| `undersized_output_buffers` ≠ 0 | WDK/OS struct mismatch | Pinned WDK 26100.6584 vs running 26200. Fixable; worth knowing early. |
| device present, `start_completed = 0`, no record | StartDevice failed before any query | Most likely the root-enumeration question in §2. Send the event log. |
| device absent | INF/binding failure | Not a caps result. Send `setupapi.dev.log`. |

**None of these outcomes can damage the target.** Worst case the adapter fails
to start, which is the driver's default behaviour anyway.

---

## 6. Afterwards

Remove the probe node entirely — it has no reason to persist, and leaving a
render adapter published that cannot render is the exact condition the
fail-closed default exists to prevent:

```console
devcon.exe remove Root\AppleAgxWddm
```

The staged driver package can stay; with no node and `AgxwStartMode = 0` it is
inert.
