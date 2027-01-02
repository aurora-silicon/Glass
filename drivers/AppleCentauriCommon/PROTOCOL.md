# Centauri ACIPC transport — reference

The register map, doorbell layout, execution-stage model, and ring inventory for
the three PCIe functions of the Apple N1 wireless part (`centauri`, Apple
`t2026`). Companion to [`README.md`](README.md), which covers identity, bus
topology, and the Windows driver mapping.

**Overview:** The ACIPC v0x300 transport geometry (offsets, doorbells, execution
stages, and rings) was transcribed from Apple's `t2026-Centauri{Control,Alpha,Beta}`
transport descriptors and validated on live hardware (`T8142` `j813`/`j815`,
`T6050` `j714s`). The concrete Windows implementation lives in
`Centauri.c`, `CentauriPlatformCore.c`, `../AppleCentauriBus/AppleCentauriBus.c`,
`../AppleCentauriWifi/CentauriWifiRadio.c`, and
`../AppleCentauriBluetooth/AppleCentauriBluetooth.c`.

## 1. Scope and sources

| Label | Means |
|---|---|
| **MEASURED** | Decoded from the `t2026` transport descriptors or verified on live N1 hardware. |
| **DERIVED** | Inference from the above, with the inputs shown. |

Sources:

- Device transport interface descriptors (`t2026-Centauri{Control,Alpha,Beta}`;
  the `_AlphaPrimeFPGA` / `_BetaPrimeFPGA` variants are pre-silicon and not
  authoritative).
- Apple Device Trees (`T8142`, `T6050`, `T8152`) and live PCIe/ACIPC bring-up
  traces across Control, Alpha (Wi-Fi), and Beta (Bluetooth).

## 2. Model

The ACIPC transport architecture decomposes cleanly into the components
implemented across `AppleCentauriCommon`, `AppleCentauriBus`,
`AppleCentauriWifi`, and `AppleCentauriBluetooth`:

| Component | Role |
|---|---|
| Transport state machine | Owns exec-stage and IPC-stage transitions, interrupt/notifier setup, and sleep/standby handling (`Centauri.c`, `CentauriPlatformCore.c`). |
| Boot controller | Authenticated FTAB delivery, ROM scatter descriptor, secondary `2ftb` expansion, `mswc`/`mswb`/`msww` memory-swap handoffs, and CCHI bring-up (`CentauriPlatformCore.c`). |
| Context controller | `0x300` context block setup; arms transfer-ring (TR) and completion-ring (CR) index vectors (`context_init` / `CenStart`). |
| Ring manager / TR & CR rings | Transfer and completion ring allocation and producer/consumer indexing inside the DART-mapped DMA window. |
| Doorbell coordinator | Mode-specific doorbell writes and optional TX/RX moderation (`WifiDataDoorbell`). |
| Shared memory region manager | Shared SID-0 DART table management and per-radio lease/allocation tracking. |
| Message plumbing | Main transfer/completion ring (`mtr`/`mcr`) synchronous ring-management messages (`CenMessage`). |

### 2.1 Execution stages vs IPC stages

Two distinct concepts:

- **exec stage** — what firmware image the function is currently running (read
  from each function's `exec_stage` register).
- **IPC stage** — which transport configuration is active.

MEASURED exec-stage values:

| Stage | Control | Alpha (Wi-Fi) | Beta (BT) |
|---|---|---|---|
| `rom` | 0 | — | — |
| `boot` | 1 | — | — |
| `os` | 2 | 2 | 2 |
| `abort` | 3 | 3 | 3 |
| `preboot` | 4 | — | — |
| `lpm-boot` | 6 | — | — |
| `lpm-os` | 7 | — | — |

Only **Control** has ROM/preboot/boot and low-power-mode stages; Alpha and Beta
expose `os` (`2`) and `abort` (`3`) and are brought up by Control. Any `exec`
value other than `2` (including `3` abort or `0xFFFFFFFF` lost link) is treated
as a session fault by `CenHealthy()`.

### 2.2 Bring-up and IPC handshake sequence

Verified on hardware in `CentauriPlatformCore.c` (`cen_core_boot`) and
`Centauri.c` (`CenStart`):

1. **Control ROM → preboot → boot → OS:**
   - Verify Control `exec_stage` (`0x8000`) == `0` (ROM).
   - Write `(board_id << 16) | chip_id` to `0x807C`, `0` to `0x803C`, scatter
     descriptor IOVA to `0x8044`/`0x8048`, size `0x20` to `0x804C`, and ring
     `0x9000 = 1`.
   - Wait for `0x8040 != 0` and `exec_stage == 4` (preboot, up to 20 s).
   - Run the measured root-port PCIe cycle (`cen_pcie_cycle`), wait for
     `exec_stage == 1` (boot, 2 s), and prepare all three PCIe functions.
   - Hand off the expanded secondary `2ftb` buffer via Control PCI config
     `0xF88..0xF90`, write `0x62746632` (`"2ftb"`) to `0x8074`, ring
     `0x9070 = 1`, and wait for `exec_stage == 2` (OS, 3 s).
2. **IPC handshake (`ipc_control` / `ipc_status`, shared across Control, Alpha, Beta):**
   - For Alpha/Beta, program `window_base_lo`/`hi` and `window_size` first.
   - Write `1` to `ipc_control` and poll `ipc_status` until `1` (bounded by
     `ipc_running_timeout = 2000 ms`).
   - Write the 64-bit `context_info` IOVA to `context_info_address_lo`/`hi`.
   - Write `2` to `ipc_control` and poll `ipc_status` until `2` (running).
3. **Memory-swap handoff and CCHI (Control):**
   - Hand off `mswc` (fn 0), `mswb` (fn 2), and `msww` (fn 1) via PCI config
     `0xF88..0xF90`.
   - Configure Control CCHI rings (`3`/`4`/`5`), send the initial 64-byte CCHI
     message on ring `3`, verify the reply on ring `4`, and wait for both Alpha
     and Beta to reach `exec_stage == 2` and `ipc_status == 0`.

Descriptor timing budgets: `ipc_running_timeout` = 2000 ms,
`ipc_power_on_timeout_ms` / `ipc_power_off_timeout_ms` = 2000 ms,
`device_power_on_timeout_ms` = 5000 ms, `device_power_off_timeout_ms` = 15000 ms.

## 3. Register map

All offsets are BAR0-relative (bank 0 maps directly to each function's BAR0,
sub-allocated inside `AppleCentauriBus`'s 6 MiB BAR window at `+0x000000`
Control, `+0x200000` Alpha, `+0x400000` Beta), 32 bits wide, and MEASURED.

### 3.1 Control — IPC stages `os` and `lpm-os`

| Register | Offset |
|---|---|
| `exec_stage` (in `device_info`) | `0x8000` |
| `ipc_status` | `0x8050` |
| `context_info_address_lo` | `0x8054` |
| `context_info_address_hi` | `0x8058` |
| `window_base_lo` | `0x4014` |
| `window_base_hi` | `0x4018` |
| `window_size` | `0x401C` |
| `sleep_control` | `0x9078` |
| `ipc_control` | `0x907C` |

IPC version `0x300`; `tr_index_count = 13`, `cr_index_count = 1`.

### 3.2 Alpha (Wi-Fi) — IPC stage `os`

| Register | Offset |
|---|---|
| `exec_stage` | `0x0008` |
| `ipc_status` | `0x000C` |
| `context_info_address_lo` | `0x0010` |
| `context_info_address_hi` | `0x0014` |
| `window_base_lo` | `0x0018` |
| `window_base_hi` | `0x001C` |
| `window_size` | `0x0020` |
| `sleep_control` | `0x1024` |
| `ipc_control` | `0x1028` |

IPC version `0x300`; `tr_index_count = 192`, `cr_index_count = 234`;
`scratch_size = 5,242,880` (5 MiB at window `+8 MiB`, the only function with a
scratch region; window is 16 MiB default or 32 MiB with `WifiRxLarge` / `WifiAwdl`).

### 3.3 Beta (Bluetooth) — IPC stage `os`

| Register | Offset |
|---|---|
| `ipc_status` | `0x0000` |
| `context_info_address_lo` | `0x0004` |
| `context_info_address_hi` | `0x0008` |
| `window_base_lo` | `0x000C` |
| `window_base_hi` | `0x0010` |
| `window_size` | `0x0014` |
| `exec_stage` | `0x0018` |
| `sleep_control` | `0x1078` |
| `ipc_control` | `0x107C` |

IPC version `0x300`; `tr_index_count = 22`, `cr_index_count = 1`.

The three functions use different offsets for the same logical registers;
`CenPrepareWindow` selects the register map by function ID (`CEN_ALPHA` / `CEN_BETA`).

### 3.4 `context_info` layout (`0x300`)

Verified in `CentauriPlatformCore.c` (`context_init`) and `Centauri.c` (`CenStart`):

- `+0x00` u16 version `0x0300`, `+0x02` u16 header size `0x68`, `+0x08` u64
  config IOVA (`ctx + 0x68`).
- `+0x10..+0x2F` four u64 index-array IOVAs (`index[0]` CR heads, `index[1]` TR
  tails, `index[2]` CR tails, `index[3]` TR heads — 16-bit entries packed from
  `ctx + 0x78`).
- `+0x30` u16 `cr_count`, `+0x32` u16 `tr_count`, `+0x34` u64 `main_cr` IOVA,
  `+0x3C` u64 `main_tr` IOVA, `+0x44` u16 `main_cr_slots` (16), `+0x46` u16
  `main_tr_slots` (16).
- `+0x53` u8 `main_cr_footer_words` (`4` on Beta = 16-byte footer, `0` on
  Control/Alpha).
- `+0x58` u64 scratch IOVA (`window + 8 MiB` on Alpha, `+ 0x10000` on Beta,
  `ctx + 0x2B0` on Control), `+0x60` u64 scratch size (`5 MiB` on Alpha, `0` on
  Control/Beta).

## 4. Doorbells

MEASURED. Two modes appear:

- **`index`** — register selected by `base + ring_id * 4`, written with the
  ring's new producer index (Control and Beta).
- **`shared_constant`** — fixed value `1` written to a dedicated register to
  kick a group of rings (Alpha).

| Function | Doorbell | Offset | Mode | Vector | Count / value |
|---|---|---|---|---|---|
| Control | `ringdb` | `0x9000` | index | 0 | 13 selectors (`0x9000 + sel * 4`) |
| Control | `SystemEvents` | `0x906C` | index | 27 | resource `SystemEvents` |
| Alpha | `ringdb-control` | `0x1004` | shared_constant | 0 | value 1 |
| Alpha | `ringdb-data-tx` | `0x1030` | shared_constant | 18 | value 1 |
| Alpha | `ringdb-data-rx` | `0x1050` | shared_constant | 11 | value 1 |
| Beta | `ringdb` | `0x1000` | index | 0 | 16 selectors (`0x1000 + id * 4`) |

Moderation: Alpha's descriptors declare `min_interval_usec = 1000` (exposed as
optional `WifiDoorbellMinUs` in `AppleCentauriWifi`); Beta declares 1000 µs with
50 µs leeway. All three declare `doorbell_timer_tolerance_us = 150`.

## 5. Interrupts

MEASURED. Every function has a `main` interrupt on vector 0; Alpha splits its
data path across up to 9 MSI vectors:

| Function | Interrupts |
|---|---|
| Control | `main` (vector 0) |
| Beta | `main` (vector 0) |
| Alpha | `main` (0), `control` (2), `data-tx` (3, `multi.count = 5`), `data-rx` (8), `data-rx-llw` (9) |

After the boot port cycle, `CentauriPcieCore.c` enables 32 MSI vectors (MME=5)
for all three functions. When Mu supplies an exclusive latched edge interrupt on
`ACPI\AURA8130`, `AppleCentauriBus` routes all 32 vectors of Alpha to port
interrupt 0 (`CEN_MSI_ADDRESS = 0xFFFFF000`, `port+0x16C`, `port+0x3800..0x387C`)
and notifies `AppleCentauriWifi` via `GUID_CENTAURI_INTERRUPT_INTERFACE`; Beta
keeps its memory MSI mailbox and uses adaptive polling.

## 6. Rings

`tfoot` / `cfoot` are `transfer_footer_size` / `completion_footer_size` in
bytes. `sel` is the doorbell selector. All MEASURED.

### 6.1 Control — 10 rings, doorbell `ringdb`

| id | Name | Resource | Size | sel | tfoot | cfoot |
|---|---|---|---|---|---|---|
| 1 | `binlogger-tx` | binlogger | 16 | 1 | — | — |
| 2 | `binlogger-rx` | binlogger | 16 | 2 | — | — |
| 3 | `cchi-tx` | cchi | 16 | 3 | 1024 | — |
| 4 | `cchi-rx` | cchi | 16 | 4 | 1024 | 1024 |
| 5 | `dbg-rx` | dbg | 16 | 5 | 256 | 256 |
| 8 | `coexlogger-rx` | coexlogger | 4 | 8 | — | — |
| 9 | `loopback-tx` | loopback | 2 | 9 | — | — |
| 10 | `loopback-rx` | loopback | 2 | 10 | — | — |
| 11 | `aonsensed-tx` | aonsensed | 4 | 11 | — | — |
| 12 | `aonsensed-rx` | aonsensed | 4 | 12 | — | — |

Control boot opens rings `3`, `4`, and `5` (`cchi-tx`, `cchi-rx`, `dbg-rx`).

### 6.2 Alpha (Wi-Fi) — 11 descriptor rings (+ optional AWDL rings)

| id | Name | Resource | Size | Doorbell | tfoot | cfoot |
|---|---|---|---|---|---|---|
| 1 | `cmd-request` | command | 64 | ringdb-control | — | — |
| 2 | `cmd-response` | command | 192 | ringdb-control | — | — |
| 3 | `events` | events | 96 | ringdb-control | — | — |
| 4 | `management` | management | 192 | ringdb-control | — | — |
| 5 | `hw_debug` | debug | 16 | ringdb-control | — | — |
| 6 | `fw_debug` | debug | 128 | ringdb-control | — | — |
| 12 | `data-rx` | data-rx | 2048 | ringdb-data-rx | — | 16 |
| 13 | `data-rx-llw` | data-rx-llw | 2048 | ringdb-data-rx | — | 16 |
| 14 | `monitor` | monitor | 256 | ringdb-data-rx | — | 16 |
| 24 | `eapol` | eapol | 2048 | ringdb-data-tx | 16 | 16 |
| 25 | `data-tx` | data-tx | 2048 | ringdb-data-tx | 16 | 16 |

On the data path, `AppleCentauriWifi` pairs TR12 with CR15 (vector 207) for RX
and TR24/TR25 with CR76 (vector 192) for TX completions. With `WifiAwdl` set,
the driver also opens AWDL completion rings 18 (vector 210), 78 (vector 194), and
79 (vector 195), plus TR31 when the second interface is started.

### 6.3 Beta (Bluetooth) — 15 rings, doorbell `ringdb`, selector = id

| id | Name | Resource | Size | tfoot | cfoot |
|---|---|---|---|---|---|
| 1 | `hci-tx` | hci | 5 | 260 | — |
| 2 | `acl-tx` | acl | 9 | 2592 | — |
| 3 | `sco-tx` | sco | 9 | 724 | — |
| 4 | `le-tx` | le | 17 | 256 | — |
| 5 | `lea-tx` | lea | 9 | 260 | — |
| 6 | `lla-tx` | lla | 5 | 1024 | — |
| 7 | `hci-rx` | hci | 17 | 260 | 260 |
| 8 | `acl-rx` | acl | 9 | 2592 | 2592 |
| 9 | `sco-rx` | sco | 9 | 724 | 724 |
| 10 | `le-rx` | le | 17 | 256 | 256 |
| 11 | `lea-rx` | lea | 9 | 268 | 268 |
| 12 | `debug-rx` | debug | 128 | 1024 | 1024 |
| 13 | `lmp-rx` | lmp | 17 | 260 | 260 |
| 14 | `tsi-tx` | tsi | 9 | 1304 | — |
| 15 | `tsi-rx` | tsi | 9 | 1304 | 1304 |

`AppleCentauriBluetooth` opens all 15 rings in `BtOpenRings()`. Classic ACL uses
rings 2/8, LE ACL uses rings 4/10 (routed by connection handle), SCO/eSCO voice
uses rings 3/9 (served to `AppleCentauriHfpAudio` via `IOCTL_CEN_BT_SCO_*`),
and trailing vendor records appended after ACL/SCO payloads are stripped using
the HCI length header.

## 7. Main transfer / completion rings (`mtr` / `mcr`)

Every function declares a 16-slot `mtr` and `mcr` on the `main` interrupt to
configure and open/close the numbered rings (`CenMessage()`):

- **Control and Beta:** ring `ringdb` selector `0` (`0x9000` / `0x1000`) with
  the new producer slot; Beta checks the 32-byte `mcr` entry (16-byte header +
  16-byte footer) for matching tag, length, and zero status.
- **Alpha:** publish the `mtr` head at `index[3][0]` and, for every message
  after the very first (`MainMirror`), mirror it at `index[3][8]` (`MTR_VEC`);
  ring `0x1004 = 1`, wait for `index[1][0]` to advance, and acknowledge CR0
  (`index[2][0] = index[0][0]`).

## 8. Status summary

| Item | State |
|---|---|
| Register offsets, doorbells, exec stages, ring inventory | **MEASURED and hardware-verified** across `T8142` (`j813`/`j815`) and `T6050` (`j714s`). |
| Bank 0 → BAR0 mapping & `context_info` (`0x300`) | **Verified on silicon** and implemented in `Centauri.c` / `CentauriPlatformCore.c`. |
| `ipc_status` handshake (`0 → 1 → 2`) | **Verified on silicon** (`CenStart`, `cen_core_boot`). |
| Alpha Wi-Fi ACI command set | **Implemented and hardware-verified** in `drivers/AppleCentauriWifi/CentauriWifiRadio.c` (commands 0–2, 6, 7, 9, 10, 19, 20, 43, 52, `0x31`/`0x70031`, `0x33`, scan `0x1000F`, connect `0x20000`, disconnect `0x20001`, roam-scan-off `0x20016`, `AciSetMasterKey` `0x30000`, statistics `0xB0001`, and AWDL interface-1 commands). See [`../AppleCentauriWifi/README.md`](../AppleCentauriWifi/README.md) and [`../AppleCentauriWifi/KEY-INSTALL.md`](../AppleCentauriWifi/KEY-INSTALL.md). |
| Beta Bluetooth HCI/ACL/SCO framing | **Implemented and hardware-verified** (HCI/ACL/LE/A2DP verified on `j815`; SCO/eSCO transport + `AppleCentauriHfpAudio` merged and host-tested). See [`../AppleCentauriBluetooth/README.md`](../AppleCentauriBluetooth/README.md). |
