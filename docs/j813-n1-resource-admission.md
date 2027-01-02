# J813 N1 Windows resource admission

> [!NOTE]
> **Historical J813 bring-up record — superseded by the shipped unified N1 stack:**
> This document preserves the failure model and replay evidence for the original
> `BusPrepare` `CmResourceTypeDevicePrivate` fix. Current `unified-windows`
> behavior has moved well beyond the early bring-up deployment steps and
> "remaining work" listed below:
> - **Multi-SoC live-ADT admission:** `AppleCentauriBus` now discovers N1 MMIO
>   windows and DART/PCIe profiles dynamically from the live ADT across
>   `T8142` (`j813`/`j815`), `T6050`/`T6051` (`j714s`), and `T8152` (`j804`,
>   including Gen3 DART) rather than checking six hardcoded J813 bases only.
> - **Firmware path:** Primary staged FTAB paths are
>   `\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\<board>-ftab.bin`
>   (via `tools/stage-aurora-vendorfw.ps1 -ProvisionCentauriHash`), keeping
>   `AppleN1-25G76.ftab` only as a J813/J815 fallback.
> - **Zero-touch identity:** `AppleWifiCommon` resolves Wi-Fi MAC addresses
>   (`#421`) and dual-boot-safe LAA Bluetooth BD_ADDRs (`#468`) automatically from
>   the live ADT; manual registry `WifiAddress`/`BluetoothAddress` entries are
>   overrides only.
> - **Native WiFiCx, IRQ, 6 GHz & S4:** `AppleCentauriWifi` now ships as a
>   native WiFiCx adapter with interrupt-driven RX (`#419`), 6 GHz + local EAPOL
>   (`#330`), and S4 resume (`#380`). `CentauriWifiControl.exe connect` was
>   removed in ABI 2 (`status`, `scan`, and `disconnect` only).

## Failure model recorded before the change

Windows can attach `CmResourceTypeDevicePrivate` descriptors to an ACPI memory
resource. The current `BusPrepare` requires exactly six total descriptors and
therefore rejects an otherwise valid six-range N1 grant when this opaque metadata
is present. The J813 CPU driver's captured Windows resource list established this
behavior for ACPI devices; it is not an N1 resource capture.

The N1 owner must still fail before loading firmware, mapping registers, taking
an owner reference, or changing hardware if any of these occur:

- Raw or translated lists have fewer than six or more than 24 descriptors, or
  their total counts differ. The bound permits up to three private descriptors
  per required memory grant without unbounded enumeration.
- A descriptor lookup returns null, raw/translated descriptor types differ, or
  any descriptor is neither a normal memory range, private metadata nor the
  one interrupt described below.
- Any one of the six fixed ranges is absent, duplicated, resized, relocated, or
  replaced by an unknown range, even when the total descriptor count is valid.
- A raw/translated memory address, length, access flags, or sharing disposition
  differs. Each memory grant must be exclusive and read/write; access flags
  other than `CM_RESOURCE_MEMORY_READ_WRITE` are unsupported by this owner.
- All descriptors are private metadata, or metadata disguises a missing range.
- The bus already owns resources or is closing. Such states must be rejected
  before even enumerating descriptors.

Private descriptor contents, flags, and sharing fields are opaque and may differ
between raw and translated lists. They must not influence range identity or be
interpreted as addresses. Valid metadata may precede, follow, or separate memory
ranges; memory ordering may vary. Exactly six unique memory identities remain
required. The first five mappings and the complete BAR window stay unchanged.

One interrupt is optional. Firmware that describes none starts as before and
the Wi-Fi driver polls. The port raises an edge that nothing else shares, so
the bus refuses a second interrupt and a level-triggered, shared or
message-signalled one, on either side of the list. An interrupt counts towards
the 24 descriptors but never towards the six ranges, and its raw and translated
vectors may differ. `drivers/AppleCentauriCommon/BUS.md` (I1-I13) describes
what the line is used for.

Strict memory flags match the published Mu contract: all six `N1.asl`
`QWordMemory` descriptors specify `NonCacheable, ReadWrite` and zero translation.
The inspected N1 AML source SHA-256 is
`85494bf94e6f6167ceb2927a36b5e1d7ad16e1e9927aa83b0e400cc5db0bb192`.
The CPU capture's two memory descriptors are type 3, share 1, flags 0; its two
private descriptors are type 129, share 1, flags `0x6000`. The captured raw and
translated lists are identical. The binary capture hash is
`acee542929b6a4fc99b6b7ea92c8c4115b74fcacc01f64b7fc9e2e7bf4ee938c`.
Thus cacheable/prefetch flags are not part of this grant contract, while the
private `0x6000` flags must be ignored rather than applied to MMIO.

Raw and translated descriptor types must correspond at the same position. This
preserves the existing paired-resource contract while admitting matching private
entries with independently opaque contents; skipping arbitrary unmatched entries
could hide a changed memory grant. The cap of 24 is an explicit defensive bound,
not a Windows-defined maximum or a claim that N1 needs that many descriptors.
It allows the observed one-private-per-memory shape plus additional metadata
headroom. A future larger or differently paired real N1 list needs a captured
resource review rather than silently loosening ownership.

## Repeatable admission-boundary replay

`python3 tests/e2e/centauri-bus-resources.py --out build/<fresh-directory>` freezes
its source inputs and extracts the verbatim production `BusPrepare` function,
including the production range constants. It compiles that exact entry point
with traced host PnP, firmware, and MMIO dependencies under ASan/UBSan. Firmware
loading intentionally returns `STATUS_OBJECT_NAME_NOT_FOUND`: a valid grant must
reach that boundary once; an invalid grant must never reach it. No hardware or
firmware file is opened. This deliberately isolated boundary replay catches a
Windows resource-list regression missed by the existing Control/DART and PCIe
engine replays. It does not emulate KMDF or claim a complete N1 boot.

The output retains frozen source, extracted production code and its hash,
compiler invocation/log, executable, per-case JSONL events, and a SHA-256 receipt.
The native ARM64 build separately checks the modified source against actual WDK
resource descriptors. Hardware qualification still requires an Aura/Mu N1
ownership census, a real Windows resource capture, successful Control boot, radio
children, and actual network traffic.

## Native package receipt failure model

The first candidate compiled successfully against the WDK, but the existing
verifier rejected its artifact set: the builder now retains four mandatory PE
validation receipts while the verifier still expects only drivers, INFs, the
platform library, and the control executable. The isolated native-build replay
also omits the shared PE gate from its frozen source fixture.

Before changing that verifier, preserve these failures in the real package
pipeline: a valid builder receipt must verify; a missing or extra artifact must
fail; altered PE receipts must fail even if their outer artifact hash is updated;
each retained PE receipt must describe the exact binary and current gate; a false
hardware-execution claim must fail. The fix must keep the exact artifact set and
all source/tool/dependency fingerprints, and rerun the existing PE inspection
without rewriting the original evidence. The build E2E copies the actual shared
gate and retains two independent reproducible builds and mutation transcripts.

## Current evidence

The pre-fix admission replay retained 229 scenarios with 123 failures. The fixed
production entry point passes all 229 under ASan/UBSan. This includes the
interleaved metadata layout, distinct raw/translated private payloads, all six
memory identities and every unsupported protection bit. Every rejected grant
stops before firmware loading, MMIO mapping, or owner-reference acquisition.

The native package replay passes 19 checks, including two byte-identical ARM64
builds, source/artifact tampering, false hardware claims, and four altered PE
receipt fields whose outer artifact hashes were recomputed. The receipts remain
offline evidence; the package is unsigned and uninstalled.

## Guest deployment sequence after a successful ownership census

The existing guest agent can perform these actions; no local typing is required.
Do not stage all three drivers with a recursive install before provisioning the
devices. An unbound Alpha child permits setting its actual identity before its
driver's `EvtDeviceAdd` reads the values.

1. Confirm the current boot used Aura `n1=j813-v1` and Mu's
   `internal-storage-windows-n1` profile, and retained a successful NW1H/N1RD32
   census. Enumerate the actual `ACPI\AURA8130` instance and its raw/translated
   resources. A missing bus cannot be created by a registry setting or INF.
2. Copy the exact frozen SYS/INF inputs to the existing authorized catalog/signing
   workflow. Generate and sign each catalog there, retain the resulting package
   hashes, and verify the target's signing policy. The platform `.lib` is a build
   input, not a guest driver. No signing key or certificate is bundled here.
3. Independently verify the device-compatible FTAB, copy it to
   `%SystemRoot%\System32\drivers\AppleN1-25G76.ftab`, and verify that guest copy.
   The established working Linux FTAB was read-only audited: 34,152,874 bytes,
   SHA-256 `60d906bc56d97a79998cff026bc6869a90cb1fb3cc0821b66ed8c3ad58992611`,
   85 entries, banner
   `256.2708120003000000.4385|25.6.0.0|date:2026 7 11|chip_revision_b0`.
   The actual production `secondary()` validator accepts its 592-byte sparse
   seed, 11,418,624-byte expanded image, and required `mswc/msww/mswb` regions
   under ASan/UBSan. Its hash stayed unchanged across the audit; no firmware was
   copied into this tree. This establishes structural/profile compatibility,
   not Apple's personalization-signature validity or Windows firmware execution.
   The original public restore member and its different hash remain documented
   in [FIRMWARE.md](../drivers/AppleCentauriCommon/FIRMWARE.md); that old digest
   must not be substituted for the actual working Linux file's digest.
   Provision `FirmwareSha256` as **32 binary bytes**, not a 64-character string,
   in the actual bus hardware key opened by `PLUGPLAY_REGKEY_DEVICE`.
4. Install only the signed bus package with
   `pnputil /add-driver <package>\AppleCentauriBus\AppleCentauriBus.inf /install`.
   Retain PnP problem/status codes, the actual resource list, and the relevant
   `setupapi.dev.log` section. Successful Control boot must create
   `AURORA\N1ALPHA` and `AURORA\N1BETA`; absence of either is a bus/firmware
   failure, not a Wi-Fi scan problem.
5. On the actual Alpha child hardware key, provision REG_BINARY `WifiAddress`
   with its genuine six-byte unicast MAC and REG_BINARY `WifiCountry` with the
   correct two uppercase ASCII country bytes. Obtain them from device/platform
   provenance; do not invent values. The hardware key is the device-instance
   `Device Parameters` key, not the service key. Then install only
   `AppleCentauriWifi.inf` and confirm the Alpha child and network adapter start.
   Beta requires its own genuine six-byte REG_BINARY `BluetoothAddress` before
   `AppleCentauriBluetooth.inf`; Bluetooth installation is unnecessary for the
   initial Wi-Fi test.
6. Run the frozen `CentauriWifiControl.exe status`, then `scan`. `connect`
   prompts for a selected result and passphrase with echo disabled; do not put
   credentials in the agent command, transcript, environment, or package.
   Retain the resulting status and counters. Prove the selected interface obtains
   an IP address and carries bidirectional traffic; an association indication or
   an unrelated active network interface is insufficient.

`Get-PnpDevice -PresentOnly`, `pnputil /enum-devices /instanceid <actual-id> /resources`,
`Get-NetAdapter`, and `Get-NetIPConfiguration` provide the guest census. Resource
and firmware checks precede bus installation. A failed hardware epoch requires
the established cold ownership path; restarting a driver is not a proven reset.

## Reference and remaining work

The public [Linux N1 PCI backend at efa93c24](https://github.com/aurora-silicon/linux/blob/efa93c24e38da07318b5eb79c8a7ac562125effc/drivers/net/wireless/apple/centauri/centauri_pci.c)
confirms that firmware delivery, retained DMA buffers, and link transitions are
separate from radio registration. This change only repairs Windows admission
and package verification; it does not change the Linux-derived hardware sequence.
Microsoft documents distinct memory/private descriptor types in
[CM_PARTIAL_RESOURCE_DESCRIPTOR](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_cm_partial_resource_descriptor)
and identifies `PLUGPLAY_REGKEY_DEVICE` as the hardware key in
[WdfDeviceOpenRegistryKey](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdeviceopenregistrykey).

The first admitted Control/DART/PCIe boot, actual Wi-Fi traffic, real interrupt
delivery, reusable reset/suspend epochs, and WifiCx/WLAN Settings integration
remain unqualified or unimplemented. Current Wi-Fi exposes an Ethernet-framed
NetAdapterCx adapter with the explicit scan/connect utility. The six-range bus
resource fix does not establish any of those later stages.
