<!-- SPDX-License-Identifier: MIT -->
# AuroraVideoDecMft (`AppleAvd`) Failure Modes & Verification Matrix

Enumerated prior to codec core and MFT implementation per workspace engineering discipline. Every failure mode maps directly to either a host ASan/UBSan test, INF contract test, or live Windows ARM64 E2E test (`mft-decode-test.exe`).

## 1. Bitstream Parsing & Framing (`AvdBitReader`)

1. **AVD-MFT-F1 — Out-of-bounds read or UB shift on hostile/truncated RBSP:**
   - Truncated NAL units, zero-byte buffers, or >31 consecutive leading zero bits in Exp-Golomb (`ue(v)`/`se(v)`) must never trigger undefined left-shifts, signed overflow, or reads past `size`; the reader latches a sticky `error` flag and returns `0`.
2. **AVD-MFT-F2 — Emulation-prevention byte (`00 00 03`) desynchronization of raw slice data offset:**
   - AVD hardware DMA consumes the raw escaped bitstream payload directly from the slice data byte offset. Removing `0x03` bytes into a detached RBSP copy without tracking the raw stream offset shifts `AVD_OP_CODED_DATA` into the wrong byte whenever an EPB occurs inside a slice header. `AvdBitReader` must strip `00 00 03` on the fly while preserving exact raw byte offset and bit position.
3. **AVD-MFT-F3 — Annex-B vs AVCC/HVCC length-prefix confusion or integer overflow:**
   - Hostile AVCC/HVCC length prefixes (e.g. `0xFFFFFFFF`, length exceeding remaining bytes, `nal_length_size` outside `{1, 2, 4}`) must fail closed without wrapping `offset + nal_len`.

## 2. H.264 Codec Core, DPB & Instruction Builder (`AvdH264Core`)

4. **AVD-MFT-F4 — Bit-exact instruction stream drift on proven 128×128 IDR vector:**
   - Any bit drift in `AVD_OP_EXEC`, `AVD_OP_HDR`, `sps_param`, `flags`, `FEAT`, `above_info`/`pipe_state`/`ip_above`/`lf_above`/`lf_above_info`, `comp_offs[0..3]`, `y_iova`/`uv_iova`, `AVD_OP_CODED_DATA`, `AVD_OP_QP`, `AVD_OP_DBLK`, `AVD_OP_SL_DIM_START`, or `AVD_OP_SL_REF` corrupts hardware output or hangs the VP. Parity against `avd-test.c`'s proven 128×128 High CABAC IDR program must be 100% word-exact.
5. **AVD-MFT-F5 — Missing `APPLE_AVD_QUIRK_H264_MV_128` colocated MV buffer scaling (M5 / T8142 / T6050 / M6):**
   - M5+ (Hibiscus/Kopsia) AVD requires 128 bytes per macroblock for the colocated MV buffer instead of 64 bytes per macroblock; undersizing causes inter-frame motion corruption or DART faults. Buffer sizing must double MV per-MB allocation whenever `APPLE_AVD_QUIRK_H264_MV_128` is set.
6. **AVD-MFT-F6 — Progressive active reference overflow (>16 refs) or inter slice under IDR header:**
   - `num_ref_idx_l{0,1}_active_minus1 >= 16` overflows 4-bit `AVD_OP_REF_LOOP_IDX` / `AVD_OP_SL_REF_NUM_L1` and collides bit 4 of `NUM_L0` with `AVD_OP_SL_REF_FLAG2` (bit 15). Likewise, P/B slices under an IDR picture header omit `set_refs()` and hang the VP. Both must be rejected before emitting instructions.
7. **AVD-MFT-F7 — Negative deblocking offset bleeding into `AVD_OP_DBLK_FLAG_EN` (bit 16):**
   - Signed 4-bit `slice_alpha_c0_offset_div2` and `slice_beta_offset_div2` in `[-6, +6]` must be masked with `& 0xFu` before shifting into bits `[11:8]` and `[15:12]` so sign-extension never sets bit 16 on deblock-disabled slices.
8. **AVD-MFT-F8 — Unscaled weighted prediction offsets or colocated MV read on all-I reference:**
   - H.264 explicit weighted prediction offsets must be scaled by `<< (bit_depth - 8)` before packing into `AVD_OP_OFFSETS_OFFSET`. B-slices referencing an all-I L1[0] picture must omit `AVD_OP_SL_REF_SLICE_B` (bit 18) and the colocated MV address.
9. **AVD-MFT-F9 — DPB slot leakage, POC wraparound error, or B-frame display-order corruption:**
   - IDR frames must flush prior reference slots; non-reference pictures (`nal_ref_idc == 0`) must not evict reference slots; B-frames must be output in strictly non-decreasing POC order and flushed cleanly on drain/IDR.
10. **AVD-MFT-F10 — Unsupported stream geometry or profile silently sent to hardware:**
    - Interlaced (`frame_mbs_only_flag == 0`), non-4:2:0 chroma (`chroma_format_idc != 1`), unequal luma/chroma bit depth, unsupported bit depth, or coded dimensions outside hardware bounds (`[16..4096]`, overflow-checked) must fail cleanly so MF falls back to software decode.

## 3. HEVC Codec Core, RPS/DPB & v4/v5 Instruction Builder (`AvdHevcCore`)

11. **AVD-MFT-F11 — Wrong HEVC v4 vs v5 header layout (`APPLE_AVD_QUIRK_HEVC_V5_HEADER`):**
    - Sending the pre-v5 (M3 / T8122 / T603x) HEVC header to a v5 decoder (M4 Pro/Max T6040/T6041, M5 T8142/T6050, M6 T8152) — or vice versa — misaligns the 2 extra DMA config words after `FEAT` and the 2-word reserved scratch slot between `lf_left_info` (scratch 4) and `lf_above_info` (scratch 8), hanging the VP with zero completion. Quirk switching must emit the exact v4 vs v5 word layouts.
12. **AVD-MFT-F12 — HEVC deblocking wrongly gated on SAO/strong-intra-smoothing or negative beta bleed:**
    - Per H.265 7.4.3.3.1 & 7.4.7.1, `AVD_OP_DBLK_FLAG_EN` (bit 16) must be set whenever `slice_deblocking_filter_disabled_flag == 0` regardless of SAO or strong-intra-smoothing flags, with 4-bit masked `tc` and `beta` offsets.
13. **AVD-MFT-F13 — HEVC `mvd_l1_zero` bit set on P-slices or weight denominator > 7 UB shift:**
    - `AVD_OP_SL_REF_FLAG1` (bit 6, `!mvd_l1_zero_flag`) must be emitted ONLY on B-slices, never P-slices. Weight denominators outside `[0..7]` must be rejected before shifting.
14. **AVD-MFT-F14 — HEVC 10-bit P010 tile scratch overrun (`sw_left`/`lf_left`/`lf_above`/`az_above`):**
    - Tiled 10-bit HEVC pictures fault DART if tile scratch buffers are sized for 8-bit (`216 B/4 rows` instead of `27 * bit_depth`). Buffer layout calculation must scale `sw_left`, `lf_left`, `lf_above`, and `az_above` by `bit_depth` (8 or 10) and size compressed 10-bit reference tiles at `2048 B` (Y) / `768 B` (UV).
15. **AVD-MFT-F15 — Mixed I+P/B multi-slice picture missing reference header or P/B slice with zero refs:**
    - If slice 0 is I and a later slice in the same picture is P or B, the picture header must still emit `set_refs()` (`INTRA=0`). Any P or B slice with zero available reference pictures in the DPB must be refused rather than submitting an unmapped reference slot.
16. **AVD-MFT-F16 — HEVC tile boundary underflow / out-of-bounds CTB address / zero-length slice:**
    - Tile columns/rows exceeding picture CTBs, explicit column/row widths leaving zero-size final tiles, `slice_segment_address >= pic_size_in_ctbs`, or empty slice segments must be rejected prior to program generation.

## 4. Media Foundation Async MFT, D3D11/DXGI & Driver Interop (`AuroraVideoDecMft`)

17. **AVD-MFT-F17 — Fail-closed multi-SoC gating bypassed when AVD is absent, not ready, or lacks codec cap:**
    - `Init()` must probe `\\.\AppleAvd` via `IOCTL_AVD_GET_CAPS` and immediately close the probe handle. If the device cannot be opened, `Ready == 0`, `QfwActive == 0`, or the required `APPLE_AVD_CAP_H264` / `APPLE_AVD_CAP_HEVC` bit is clear, instantiation must fail cleanly so MF selects software decode.
18. **AVD-MFT-F18 — Persistent handle leak blocking driver live-update or session teardown:**
    - Never hold a global or constructor-lifetime `\\.\AppleAvd` handle. Open only while actively streaming, free every `IOCTL_AVD_ALLOC_BUF` handle before `CloseHandle()`, and tear down unconditionally on `MFT_MESSAGE_NOTIFY_END_STREAMING`, `IMFShutdown::Shutdown()`, and `~AuroraAvdMft()`.
19. **AVD-MFT-F19 — Illegal `IOCTL_AVD_RESET` on `APPLE_AVD_QUIRK_NO_RECOVERY_RESET` silicon (T6041 / T8152):**
    - On hardware errors/timeouts or DART faults, invoke `IOCTL_AVD_RESET` only when `(Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) == 0`. On `NO_RECOVERY_RESET` SoCs, or after persistent hardware failure, fail closed cleanly (`MEError` / `MF_E_UNSUPPORTED_BYTESTREAM_TYPE`) instead of hanging the fabric.
20. **AVD-MFT-F20 — D3D11 / DXGI device lock leak or format mismatch:**
    - When `MFT_MESSAGE_SET_D3D_MANAGER` attaches an `IMFDXGIDeviceManager`, every `LockDevice` must pair with `UnlockDevice` on all error paths, handle `MF_E_DXGI_NEW_VIDEO_DEVICE` by reopening the device handle, output `ID3D11Texture2D` (`DXGI_FORMAT_NV12` / `DXGI_FORMAT_P010`) wrapped via `MFCreateDXGISurfaceBuffer`, and fall back cleanly to CPU `IMFMediaBuffer` when `ulParam == 0` or no D3D manager is set.
21. **AVD-MFT-F21 — Async MFT event deadlock on B-frame buffering, flush, drain, dynamic format change, or shutdown:**
    - When `ProcessInput` buffers a frame without yet emitting display output, the MFT must issue another `METransformNeedInput` so the pipeline never stalls. On `COMMAND_DRAIN`, emit all reordered DPB frames before `METransformDrainComplete`. On in-band resolution/bit-depth change, signal `MF_E_TRANSFORM_STREAM_CHANGE` with `MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE`. On `Shutdown()`, shut down the event queue to break `BeginGetEvent` reference cycles.
22. **AVD-MFT-F22 — Missing WDDM Node 1 (Video Decode) utilization bracketing or fatal failure when WDDM absent:**
    - Every `IOCTL_AVD_SUBMIT` must be bracketed with `AvdWddmVideoBegin(&m_wddm, 1500u)` / `AvdWddmVideoEnd(&m_wddm, wtag)` on Node 1 (`Video Decode`), degrading silently when WDDM/AGXW is unavailable and closing cleanly on session end.

## 5. INF, DriverStore & COM Registration Parity (`AppleAvd.inx`, `test_avd_mft_inf.py`)

23. **AVD-MFT-F23 — Drift between `AppleAvd.inx` AddReg entries and `DllRegisterServer()`:**
    - CLSIDs, friendly names, `%13%\AuroraVideoDecMft.dll`, `ThreadingModel = Both`, `MFT_CATEGORY_VIDEO_DECODER`, `MFTFlags = 4` (`MFT_ENUM_FLAG_HARDWARE`, inherently async via `MF_TRANSFORM_ASYNC = 1` in `Attributes` — per MSDN `MFTRegister` rejects `ASYNCMFT | HARDWARE` with `E_INVALIDARG`), `InputTypes`, `OutputTypes`, `Attributes` (`AFMI` blob with `MFT_ENUM_HARDWARE_URL_Attribute`, `MFT_ENUM_HARDWARE_VENDOR_ID_Attribute = VEN_41525541`, `MF_TRANSFORM_ASYNC = 1`), and `HardwareMFT\EnableDecoders = 1` must match byte-for-byte between `AppleAvd.inx` and `AuroraVideoDecMft.cpp`, enforced by `tests/test_avd_mft_inf.py`.
24. **AVD-MFT-F24 — Catalog signing omits `AuroraVideoDecMft.dll` or build order leaves stale DLL:**
    - `drivers/AppleAvd/build-macos.sh` must build `AuroraVideoDecMft.dll` into `$out` BEFORE `aurora_kmdf_build_driver AppleAvd` and include `$out/AuroraVideoDecMft.dll` in `KMDF_EXTRA_HASH_FILES` so `AppleAvd.cat` hashes both `AppleAvd.sys` and `AuroraVideoDecMft.dll`.
