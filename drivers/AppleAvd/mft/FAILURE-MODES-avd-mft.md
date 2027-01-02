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
    - *Updated by Section 6 ([F32](#6-real-app-hardening-hevc-v4v5-parity-decoupled-dma--tracked-d3d11-pool)):* coded bounds were raised to `AVD_MIN_CODED_DIM = 16u`, `AVD_MAX_CODED_WIDTH = 8192u`, `AVD_MAX_CODED_HEIGHT = 4320u` (`AvdInst.h`), and `SetInputType` accepts `(0, 0)` unknown input size pending in-band SPS/headers.

## 3. HEVC Codec Core, RPS/DPB & v4/v5 Instruction Builder (`AvdHevcCore`)

11. **AVD-MFT-F11 — Wrong HEVC v4 vs v5 header layout (`APPLE_AVD_QUIRK_HEVC_V5_HEADER`):**
    - Sending the pre-v5 (M3 / T8122 / T603x) HEVC header to a v5 decoder (M4 Pro/Max T6040/T6041, M5 T8142/T6050, M6 T8152) — or vice versa — misaligns the 2 extra DMA config words after `FEAT` and the 2-word reserved scratch slot between `lf_left_info` (scratch 4) and `lf_above_info` (scratch 8), hanging the VP with zero completion. Quirk switching must emit the exact v4 vs v5 word layouts.
    - *Refined by Section 6 ([F25, F26](#6-real-app-hardening-hevc-v4v5-parity-decoupled-dma--tracked-d3d11-pool)):* both v4 and v5 emit **4** DMA config words after `FEAT` (`(0,0,0,0)` on v4 vs `(1<<26,0,1<<26,1<<26)` on v5, plus `set_refs()` word 0 = `1<<26` on v5), and the exact scratch pointer order is `[PipeState, IpAbove, LfAbove, LfAboveInfo, LfLeft, LfLeftInfo, (v5: 0), AzAbove, SwLeft]` (placing the v5 reserved slot between `LfLeftInfo` and `AzAbove`, while keeping v4 left-scratch pointers non-zero when untiled).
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
    - *Updated by Section 6 ([F32](#6-real-app-hardening-hevc-v4v5-parity-decoupled-dma--tracked-d3d11-pool)), plus [F38](#7-vp9-hardware-decoder-core--mft-avdvp9core-mfvideoformat_vp90) and [F48](#8-av1-hardware-decoder-core-obu-parser-film-grain--mft-avdav1parse-avdav1core-avdav1grain-mfvideoformat_av1):* ready checks accept `Ready && (QfwActive || (Quirks & APPLE_AVD_QUIRK_DIRECT_HOST))` (supporting direct-host silicon such as M6/Kopsia), and gate VP9/AV1 on `APPLE_AVD_CAP_VP9` / `APPLE_AVD_CAP_AV1`.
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

## 6. Real-App Hardening, HEVC v4/v5 Parity, Decoupled DMA & Tracked D3D11 Pool

25. **AVD-MFT-F25 — HEVC v4/v5 DMA config words & `set_refs()` word 0 mismatch:**
    - Both v4 (M3) and v5 (M4/M5/M6) HEVC headers emit **4** DMA config words after `FEAT`: `(0, 0, 0, 0)` on v4 and `(1<<26, 0, 1<<26, 1<<26)` on v5, and `set_refs()` word 0 must emit `1<<26` on v5 (`0` on v4). Emitting only 2 words on v4 or zeros on v5 shifts all subsequent scratch pointers and hangs or faults the VP.
26. **AVD-MFT-F26 — HEVC scratch pointer permutation & v4 non-tile zero pointers:**
    - Hardware expects scratch pointers in exact order `[PipeState, IpAbove, LfAbove, LfAboveInfo, LfLeft, LfLeftInfo, (v5: 0), AzAbove, SwLeft]`. Permuting `AzAbove` and `LfAboveInfo` corrupts loop filtering and intra prediction. On v4 (`!v5_hdr`), `LfLeft`/`LfLeftInfo`/`SwLeft` must remain non-zero mapped pointers even when `pps.TilesEnabledFlag == 0`, and scratch must reallocate whenever `pps.TilesEnabledFlag` toggles mid-stream.
27. **AVD-MFT-F27 — HEVC `LUMA_CBS`/`LUMA_TBS`/`sps_pcm` missing `min` sizes, missing `AVD_REF_FLAG_LONG`, multi-row tile `vflip` col-0 bug, slice-count cap, & CRA/BLA `NoRaslOutputFlag`:**
    - `AVD_HDR_COMMON_LUMA_CBS` must encode `Log2MinCbSizeMinus3 + Log2DiffMaxMinCbSize`; `AVD_HDR_COMMON_LUMA_TBS` must encode `Log2MinTbSizeMinus2 + Log2DiffMaxMinTbSize`; `sps_pcm` must place Luma bit depth in `[11:8]`, Chroma in `[7:4]`, `Log2MinPcmCbSizeMinus3` in `[3:2]`, and `min + diff` in `[1:0]`.
    - HEVC `set_refs()` must include `AVD_REF_FLAG_LONG(ref->IsLongTerm)` for long-term references.
    - Multi-row HEVC tiles must NOT gate `vflip` (`qx |= 8`) on `sy > 0`, or column-0 tiles in row >= 1 drop `vflip`.
    - `AVD_HEVC_MAX_SLICES` must support up to 256 slices per picture with slice DMA buffer sized `len + maxSlices * 96u` (and heap-backed slice arrays to avoid thread stack overflow).
    - HEVC BLA and first-after-seek CRA pictures must set `NoRaslOutputFlag = 1` and skip unreferenceable leading `RASL_N`/`RASL_R` pictures cleanly without aborting playback.
28. **AVD-MFT-F28 — 4K 10-bit DMA bloat & unaligned linear stride:**
    - `YStride` must be 128-byte aligned (`AvdAlignUpU32(w * bpc, 128u)`).
    - DPB reference slots must hold ONLY `Comp + MV` while ONE shared linear Y/UV DMA buffer serves the active decode target, copying out into the ready `IMFSample` immediately after `IOCTL_AVD_SUBMIT` and storing the `IMFSample` in the reorder queue (halving 4K 10-bit DMA memory footprint).
29. **AVD-MFT-F29 — `AVC1`/`HVC1` length-prefixed NALs misparsed as Annex-B (`00 00 01 XX` / `00 00 00 01`) or silent truncation:**
    - Length-prefixed 4-byte headers for NALs of 256..511 bytes (`00 00 01 XX`) or 1 byte (`00 00 00 01`) look identical to Annex-B start codes. Framing must honor input subtype (`AVC1`/`HVC1`) and `MF_MT_MPEG2_FLAGS` (`nal_length_size` in `{1, 2, 4}`, default 4 for `AVC1`/`HVC1`) BEFORE checking `AvdIsAnnexB()`, check `it.Error` after `AvdNalIterNext`, and register `H264`/`H264_ES`/`AVC1` and `HEVC`/`HEVC_ES`/`HVC1` across `AppleAvd.inx`, `DllRegisterServer()`, and `GetInputAvailableType()` (with exact Windows SDK GUID `MFVideoFormat_HEVC_ES = FCC('HEVS')`).
30. **AVD-MFT-F30 — Tracked D3D11 pool use-after-free teardown, 1088->1080 chroma misalignment, WARP/shared-texture sync, & odd dimensions:**
    - Downstream may release `IMFTrackedSample` instances after `Shutdown()` / `~AuroraAvdMft()`. Pool recycling must live in a separate ref-counted `TexturePoolState` guarded by an `abandoned` flag + `CRITICAL_SECTION` (max 12 pooled `ArraySize == 1` textures), abandoned/recreated on format change, `SET_D3D_MANAGER`, `MF_E_DXGI_NEW_VIDEO_DEVICE`, `NOTIFY_END_STREAMING`, and `Shutdown()`, and never recycling a texture whose external refcount > 1.
    - `UpdateSubresource` single-copy fast path is valid ONLY when `m_cropX == 0 && m_cropY == 0 && outH == aligned_coded_h && !isP010ToNv12Fallback && uvCpu == yCpu + outH * srcStride && texW == outW && texH == outH`; cropped heights (e.g. 1080p where coded height is 1088) or P010->NV12 fallback must use ONE persistent `m_stgTex` (zero per-frame `CreateTexture2D`) so UV planes are never shifted by 8 rows.
    - Odd `(outW, outH)` must round up to even for 4:2:0 `D3D11_TEXTURE2D_DESC`, honor downstream `MF_SA_D3D11_BINDFLAGS`/`USAGE`/`SHARED`/`SHARED_WITHOUT_MUTEX` (falling back to `D3D11_BIND_SHADER_RESOURCE` on WARP), and call `d3dCtx->Flush()` before `UnlockDevice` on shared textures.
31. **AVD-MFT-F31 — Async MFT event-queue reentrancy deadlock, duplicate drain events, marker reordering, flush stale events, & error stall:**
    - `BeginGetEvent`, `EndGetEvent`, `QueueEvent`, and internal event emissions must release `m_cs` before calling into `m_eventQueue`.
    - Track `m_haveOutputPending` so `COMMAND_DRAIN` never emits a duplicate `METransformHaveOutput`; clear `m_draining` when emitting `METransformDrainComplete`.
    - Queue a replacement `METransformNeedInput` on recoverable `ProcessInput` failures so the pipeline never stalls.
    - On `COMMAND_FLUSH`, drain stale queued events (`MF_EVENT_FLAG_NO_WAIT`) and arm `m_discontinuityPending` so the first post-flush output carries `MFSampleExtension_Discontinuity`.
    - Enqueue `COMMAND_MARKER` behind pending output frames in `m_outQueue` instead of overtaking them.
32. **AVD-MFT-F32 — `NO_RECOVERY_RESET` premature fatal abort, `DIRECT_HOST` ready-check rejection, `HwVersion` REV3/REV4 `OP_EXEC_START`, & MF negotiation polish:**
    - On submit error, ALWAYS probe `IOCTL_AVD_GET_CAPS` before declaring `m_fatalError`; only gate `IOCTL_AVD_RESET` on `!noReset`.
    - Accept `Ready && (QfwActive || (Quirks & APPLE_AVD_QUIRK_DIRECT_HOST))` in all ready checks (`ProbeAppleAvdReady`, `EnsureAvdDeviceLocked`, `SubmitAvdProgramLocked`).
    - Select `AVD_OP_EXEC_FLAG_START_REV3` (`HwVersion != 0 && (HwVersion >> 16) < 4`) vs `AVD_OP_EXEC_FLAG_START_REV4` from `HwVersion`.
    - Emit `MF_MT_MINIMUM_DISPLAY_APERTURE`, `MF_MT_GEOMETRIC_APERTURE`, and `MF_MT_PAN_SCAN_APERTURE`; accept `(0,0)` unknown input size and dimensions up to `8192x4320`; clear stale `m_outType` on `SetInputType`; offer `P010` + `NV12` (10->8 fallback) on 10-bit streams; generate synthetic PTS in display order; support `MF_LOW_LATENCY` and Baseline `reorder = 0`; parse H.264/HEVC VUI color/SAR/FPS and pass through HDR10 mastering/CLL attributes; handle caller-provided `IMFDXGIBuffer`/`IMF2DBuffer` samples in `ProcessOutput`; return `E_NOINTERFACE` on non-DXGI `MFT_MESSAGE_SET_D3D_MANAGER`.

## 7. VP9 Hardware Decoder Core & MFT (`AvdVp9Core`, `MFVideoFormat_VP90`)

33. **AVD-MFT-F33 — VP9 Annex-B superframe index truncation or integer overflow:**
    - Superframe markers (`(marker & 0xE0) == 0xC0`) with matching leading marker must validate `1..8` frames, `1..4` size bytes, and overflow-checked cumulative payload bounds before splitting; malformed indices must fail closed without OOB reads.
34. **AVD-MFT-F34 — VP9 unsupported profiles/bit-depths or `vpcC` malformed extradata:**
    - AVD VP9 hardware supports ONLY Profile 0 (4:2:0 8-bit) and Profile 2 (4:2:0 10-bit). Profile 1/3 (4:2:2/4:4:4), RGB, 12-bit, or dimensions outside `[64..8192] x [64..4320]` must be refused before hardware submission to prevent VP hangs and global resets.
35. **AVD-MFT-F35 — VP9 `altref` (`show_frame == 0`) & `show_existing_frame == 1` output loss or re-decode:**
    - Invisible `altref` frames must update the 8-slot `RefMap` (backed by 9 decoupled `Comp`-only DMA slots) and cache cropped linear pixels on host without emitting output; subsequent `show_existing_frame == 1` frames must emit the cached frame immediately with current sample timestamps without re-submitting to hardware.
36. **AVD-MFT-F36 — VP9 dynamic resolution `xscale`/`yscale` packing, scale-ratio/bit-depth bounds, & per-slot `Comp` DMA isolation:**
    - Reference scaling word must pack `AVD_HDR_HEIGHT(yscale) | AVD_HDR_WIDTH(xscale)` (`yscale` in `[31:16]`, `xscale` in `[15:0]`, 14-bit fixed point `(ref_dim << 14) / cur_dim`), rejecting references outside the VP9 `[1/2, 16]` scale-ratio bounds or with mismatched bit depth before submitting. Dynamic resolution changes must reallocate only the overwritten DPB `Comp` slot while preserving active reference slots at their original coded dimensions, preserve `LastValid` for backward adaptation, disable `use_prev_mv`, and latch a pending segmentation map reset across intermediate unsegmented frames.
37. **AVD-MFT-F37 — VP9 probability table DMA alignment (1905 B / 12252 B) & backward probability adaptation drift:**
    - Hardware probs input struct must be compile-time asserted at exactly 1905 bytes and counts output struct at exactly 12252 bytes; compressed-header boolean decoding, `setup_past_independence()` context resets, and `refresh_frame_context` backward adaptation across all 4 frame contexts must follow VP9 Bitstream Specification Sections 6.1.2, 6.2, 6.3, 8.4, 9.2, and 9.3.
38. **AVD-MFT-F38 — VP9 MFT fail-closed gating & INF/COM registration parity:**
    - `CLSID_AuroraAvdVp9Dec` (`{A5D81420-5650-3930-8003-4155524F5241}`, `MFVideoFormat_VP90`, `AuroraAppleAvdVp9`) must fail closed unless `APPLE_AVD_CAP_VP9` is advertised, and match byte-for-byte between `AppleAvd.inx` and `AuroraVideoDecMft.cpp` in `tests/test_avd_mft_inf.py`.

## 8. AV1 Hardware Decoder Core, OBU Parser, Film Grain & MFT (`AvdAv1Parse`, `AvdAv1Core`, `AvdAv1Grain`, `MFVideoFormat_AV1`)

39. **AVD-MFT-F39 — OBU `leb128()` truncation, >8-byte encoding, 32-bit overflow, or header overrun:**
    - `leb128()` size decoding (AV1 Spec 4.10.5) must bounds-check every byte, reject encodings longer than 8 bytes or values exceeding `0xFFFFFFFF`, reject `obu_forbidden_bit != 0`, bounds-check `obu_extension_flag` header bytes, and verify `obu_size <= remaining` without integer wraparound before advancing. `obu_has_size_field == 0` must consume only remaining bytes in the buffer.
40. **AVD-MFT-F40 — Unsupported AV1 profiles, chroma subsampling, bit depth, dimensions, or malformed `av1C` extradata:**
    - Apple AVD AV1 hardware supports ONLY Main profile (`seq_profile == 0`), 4:2:0 chroma (`!mono_chrome && subsampling_x == 1 && subsampling_y == 1`), 8-bit or 10-bit (`!twelve_bit`), coded dimensions `[16..8192]` (`upscaled_w <= 8192`, `coded_w >= 16`, `coded_h in [16..8192]`), and DMA allocations `<= 64 MiB` per buffer. High/Professional profiles, monochrome, 4:2:2, 4:4:4, 12-bit, or oversized buffers must fail closed (including at `SetInputType` when `av1C` extradata advertises an unsupported configuration) so MF falls back cleanly to software decode.
41. **AVD-MFT-F41 — `OBU_TILE_LIST` large-scale tile mode, tile count > 256 (`PpKicks`), or malformed tile group geometry:**
    - `OBU_TILE_LIST` (OBU type 8) is unsupported and must be rejected cleanly. Tile columns and rows must each be in `[1..64]` covering the coded superblock grid exactly, total tile count `tile_cols * tile_rows <= 256` (`AVD_AV1_MAX_TILES`, matching the AVD `PpKicks <= 256` limit), `context_update_tile_id < tile_count`, and tile groups must supply every tile `[0..tile_count-1]` exactly once with non-zero in-bounds `DataOffset` / `DataSize`.
42. **AVD-MFT-F42 — `show_existing_frame` & invisible altref clean-pixel cache budget, exception safety, and keyframe slot refresh:**
    - Invisible frames (`show_frame == 0`, e.g. altrefs) must update the 8-slot `RefMap` (backed by 9 decoupled `Comp + MotionField + SegMap` DMA slots) and cache clean (grain-free) cropped linear pixels on host within a 256 MiB total cache cap guarded against `std::bad_alloc` crossing the COM ABI. `show_existing_frame == 1` must emit the cached clean pixels with current sample timestamps without hardware re-decode, apply the referenced slot's stored film grain params ONLY to a separate displayed copy, and refresh all 8 `RefMap` entries whenever `RefFrameType[frame_to_show_map_idx] == KEY_FRAME` (AV1 Spec 5.9.2).
43. **AVD-MFT-F43 — `primary_ref_frame` CDF, loop-filter, segmentation, global-motion, and `load_grain_params` inheritance drift:**
    - When `primary_ref_frame == 7` (`AVD_AV1_PRIMARY_NONE`), CDFs must initialize via `AvdAv1DefaultCdfs(base_q_idx)`, loop-filter deltas reset to AV1 Spec defaults (`{1, 0, 0, 0, -1, 0, -1, -1}` and `{0, 0}`), segmentation tables clear, and `PrevGmParams` reset to identity. When `primary_ref_frame < 7`, CDFs, loop-filter deltas, non-updated segmentation feature data, and `PrevGmParams` must inherit from `RefMap[ref_frame_idx[primary_ref_frame]]`, while `prev_seg` DMA inherits only when `same_mi_size()` matches. For `film_grain_params()` with `apply_grain && !update_grain`, grain parameters must inherit from `RefMap[film_grain_params_ref_idx]` while preserving the new `grain_seed`.
44. **AVD-MFT-F44 — Super-resolution (`use_superres`) dimension split, `superres_left` work buffer overrun, and reference scaling:**
    - Super-resolution (`superres_denom` in `[9..16]`) widens `coded_w` to `upscaled_w`; AVD stores reference `Comp`, `MotionField`, `SegMap`, and linear Y/UV at `upscaled_w x coded_h`, whereas tile geometry, `same_mi_size()`, and reference scale factors operate on `coded_w` vs `ref->upscaled_w`. When `tile_cols > 1 && use_superres`, `AvdAv1WorkLayout` must allocate `superres_left` and widen `rf_left` (`48` vs `36` per line) or adjacent work buffers silently corrupt.
45. **AVD-MFT-F45 — `set_frame_refs()` (AV1 Spec 7.8) & order-hint modular wraparound:**
    - Short reference signaling (`frame_refs_short_signaling == 1`) must derive all 7 reference indices via `get_relative_dist(OrderHintBits, a, b)` per AV1 Spec 7.8 (`ALTREF`, `BWDREF`, `ALTREF2`, forward list `[LAST2, LAST3, BWDREF, ALTREF2, ALTREF]`, and earliest-ref fallback), and `skip_mode_refs()` (5.9.22) / `motion_field_refs()` (7.9) must use the same modular wraparound arithmetic without UB when `OrderHintBits == 0`.
46. **AVD-MFT-F46 — Film grain synthesis mutating reference pixels, invalid scaling points, or 8-bit/10-bit P010 shift mismatch:**
    - Film grain synthesis (`AvdAv1ApplyGrain`, AV1 Spec 7.18.3) must NEVER mutate `m_linearOutBuf` before caching or any DPB reference buffer; it must synthesize strictly into a separate displayed output buffer (for both `show_frame == 1` and `show_existing_frame == 1`), validate strictly increasing `scaling_points_{y,cb,cr}` and counts (`<= 14`, `<= 10`, `<= 10`) plus stride/alignment bounds, preserve P010 high-10-bit sample alignment (`>> 6` / `<< 6`), and match scalar and ARM64 NEON implementations bit-for-bit.
47. **AVD-MFT-F47 — Mixed 8-bit/10-bit reference rejection, out-of-range `[1/2x..16x]` ref scale, and 9166-byte `AVD_AV1_CDFS` layout drift:**
    - Inter frames referencing a picture with mismatched bit depth or dimensions outside AV1 Spec 6.8.6 `[1/2x, 16x]` bounds (`2 * coded_w < ref->upscaled_w || coded_w > 16 * ref->upscaled_w || 2 * coded_h < ref->coded_h || coded_h > 16 * ref->coded_h`) must be refused before hardware submission. `sizeof(AVD_AV1_CDFS) == 9166u` is enforced via compile-time static assertion.
48. **AVD-MFT-F48 — Fail-closed `APPLE_AVD_CAP_AV1` gating, `HwVersion`-aware `OP_EXEC_START`, HDR10 `OBU_METADATA`, & 4-MFT INF/COM parity:**
    - `CLSID_AuroraAvdAv1Dec` (`{A5D81420-4156-3031-8004-4155524F5241}`, `MFVideoFormat_AV1` / `'AV01'`, `AuroraAppleAvdAv1`) must fail closed unless `APPLE_AVD_CAP_AV1` is advertised by `IOCTL_AVD_GET_CAPS`, emit `AvdExecStartFlag(HwVersion)` in `OP_EXEC`, forward in-band `OBU_METADATA` HDR10 CLL/MDCV attributes onto output media types, and match byte-for-byte between `AppleAvd.inx` and `AuroraVideoDecMft.cpp` across all 4 registered MFTs in `tests/test_avd_mft_inf.py`.
