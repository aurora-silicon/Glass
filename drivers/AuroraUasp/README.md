# AuroraUasp — 64-Bit-DMA-Safe USB Attached SCSI (UAS) StorPort Virtual Miniport

ARM64 StorPort virtual miniport (`0.1.7.1`, `Class = SCSIAdapter`) implementing
USB-IF UAS r1.0 over Windows' inbox USB 3.x (`USBD` / `USBXHCI`) stack.

## Why this driver exists

On Apple Silicon systems (e.g., M3 Max J514s), all physical RAM begins above
1 TiB (`0x0000_0100_xxxx_xxxx`) with zero physical RAM below 4 GiB.

Windows' inbox `uaspstor.sys` sets `PORT_CONFIGURATION_INFORMATION.VirtualDevice = TRUE`
without setting `Dma64BitAddresses`. In `storport.sys`, `RaidInitializeAdapter`
defaults `HighestAcceptableAddress` to `0xFFFFFFFF` (4 GiB - 1) and only raises
it to 64-bit (`0xFFFFFFFFFFFFFFFF`) if the miniport sets `Dma64BitAddresses` to
`SCSI_DMA64_MINIPORT_SUPPORTED` (2), `SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED` (3),
or `SCSI_DMA64_MINIPORT_64BIT_ONE_4GB_BOUNDARY` (4). Consequently, every StorPort
XRB/SRB-extension allocation for `uaspstor.sys` fails in
`MmAllocateContiguousNodeMemory` with `STATUS_NO_MEMORY` (`0xC0000017`, StorPort
Event 591), leaving UASP external SSDs with 0 enumerated LUNs.

## Windows-visible contract

- **Hardware ID & ranking (`AuroraUasp.inx`):** Binds
  `USB\Class_08&SubClass_06&Prot_62` with `FeatureScore = 80` so it outranks
  inbox `uaspstor.sys`. Sets `BusType = 7` (USB), `IoTimeoutValue = 15`,
  `BootFlags = 0x14`, and disables idle power management
  (`EnableIdlePowerManagement = 0`, `EnhancedPowerManagementEnabled = 0`,
  `DeviceIdleEnabled = 0`, `AllowIdleIrpInD3 = 0`).
- **64-bit DMA & UAS transport (`AuroraUasp.c`, `AuroraUaspCore.{c,h}`):**
  - `PortConfig->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED` (`0x03`).
  - Modern `STORAGE_REQUEST_BLOCK` (SRBEX), `STOR_FEATURE_VIRTUAL_MINIPORT | STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES`, `MaximumTransferLength = 512 KiB`, `NumberOfPhysicalBreaks = 129`, up to 16 LUNs.
  - USB 3.x SuperSpeed/SuperSpeedPlus Static Streams: up to 32 negotiated
    streams — Tag 1 (Stream 1) reserved for Task Management, Tags 2..32 (up to
    31 concurrent tagged SCSI commands) for I/O.
  - Automatic non-stream (USB 2.0 High-Speed, single serialized I/O slot on
    Tag 2 using `Read Ready` / `Write Ready` IUs) fallback.
  - Zero-copy MDL / partial-MDL transfers, `UNMAP` (TRIM), `SYNCHRONIZE CACHE`,
    Sense IU autosense, endpoint stall recovery, and clean surprise removal /
    hotplug teardown via WDM `IO_WORKITEM`s (avoiding StorPort's ~64 s worker
    drain delay).
- **Quick Removal & write-through / coalesced flush:**
  - `StorQueryCapabilities` reports `Removable = 0`, `SurpriseRemovalOK = 1`,
    and `DefaultWriteCacheEnabled = 0`, matching Windows' "Quick removal"
    default while allowing users to opt into "Better performance" in Device
    Manager.
  - Advertises `ConfigInfo->CachesData = TRUE` so StorPort dispatches
    `SRB_FUNCTION_FLUSH` and `SRB_FUNCTION_SHUTDOWN` to `HwStartIo`, which the
    driver translates into SCSI `SYNCHRONIZE CACHE(10)` (`0x35`) — protecting
    USB-NVMe bridges (such as Realtek RTL9210B-CG) that report `WCE=0` in
    `MODE SENSE` while buffering writes in volatile DRAM.
  - When OS write caching is off (`SRB_FLAGS_ADAPTER_CACHE_ENABLE` clear) and a
    `WRITE(6/10/12/16)` CDB has `FUA=0` (`aurora_uasp_cdb_needs_write_through_sync`):
    - Small writes (`<= 512` bytes, `AURORA_UASP_IMMEDIATE_WT_SYNC_MAX`) chain
      an immediate asynchronous `SYNCHRONIZE CACHE(10)` on the same slot/tag
      before completing the SRB.
    - Larger writes (`> 512` bytes) advance `WtWriteSeq` and arm a coalesced
      100 ms (`AURORA_UASP_IDLE_FLUSH_MS`) idle-flush timer/work-item
      (`AuroraUaspIdleFlushWorker`) that emits a single `SYNCHRONIZE CACHE(10)`
      after bursts settle (satisfied early by any explicit flush).
    - If a device rejects `SYNCHRONIZE CACHE(10)` with `CHECK CONDITION` /
      Sense Key `0x05` (`ILLEGAL REQUEST`, `aurora_uasp_is_sync_cache_unsupported`),
      further synthetic flushes are disabled cleanly.
- **Diagnostics:** Persists a bring-up diagnostic ring to
  `HKLM\SYSTEM\CurrentControlSet\Services\AuroraUasp\Parameters\DiagLog`.

## Build and test

Host unit tests (strict warnings + Clang ASan/UBSan, no WDK required):

```sh
tools/driver test uasp
# or directly:
drivers/AuroraUasp/tests/run-host-tests.sh
```

ARM64 Windows kernel driver cross-build on macOS:

```sh
tools/driver build uasp
# or directly:
AURORA_ASAHI_WORKSPACE=/path/to/workspace drivers/AuroraUasp/build-macos.sh
```
