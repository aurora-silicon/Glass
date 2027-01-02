/* SPDX-License-Identifier: MIT */
/*
 * AvdBitReader.c - Bounds-checked RBSP / EPB / Exp-Golomb bit reader and
 * Annex-B / AVCC / HVCC NAL unit framer.
 */
#include "AvdBitReader.h"

#include <string.h>

static void AvdBrComputeRbspEnd(AVD_BIT_READER *br)
{
    br->HasRbspEnd = false;
    br->RbspEndByte = 0u;
    br->RbspEndBit = 0u;

    if (!br->Data || br->Size == 0u)
        return;

    /* Walk backwards past any trailing zero padding bytes to locate the RBSP stop bit. */
    size_t end = br->Size;
    while (end > 0u && br->Data[end - 1u] == 0x00u)
        end--;
    if (end == 0u)
        return;

    uint8_t last = br->Data[end - 1u];
    /* Locate lowest-order '1' bit in last byte (MSB-first index 0..7). */
    uint8_t bit_idx = 7u;
    while (bit_idx > 0u && ((last >> (7u - bit_idx)) & 1u) == 0u)
        bit_idx--;

    br->RbspEndByte = end - 1u;
    br->RbspEndBit = bit_idx;
    br->HasRbspEnd = true;
}

void AvdBrInit(AVD_BIT_READER *br, const uint8_t *data, size_t size)
{
    memset(br, 0, sizeof(*br));
    br->Data = data;
    br->Size = (data != NULL) ? size : 0u;
    AvdBrComputeRbspEnd(br);
}

static bool AvdBrRefillByte(AVD_BIT_READER *br)
{
    if (br->Error)
        return false;

    while (br->BytePos < br->Size) {
        size_t pos = br->BytePos++;
        uint8_t b = br->Data[pos];
        if (br->ZeroCount >= 2u && b == 0x03u) {
            /* Emulation prevention byte: skip 0x03 and reset zero counter. */
            br->ZeroCount = 0u;
            continue;
        }
        if (b == 0x00u) {
            if (br->ZeroCount < 2u)
                br->ZeroCount++;
        } else {
            br->ZeroCount = 0u;
        }
        br->CurByteRawPos = pos;
        br->CurByte = b;
        br->BitsLeft = 8u;
        return true;
    }

    br->Error = true;
    return false;
}

uint32_t AvdBrReadBit(AVD_BIT_READER *br)
{
    if (br->Error)
        return 0u;
    if (br->BitsLeft == 0u) {
        if (!AvdBrRefillByte(br))
            return 0u;
    }
    br->BitsLeft--;
    return (uint32_t)((br->CurByte >> br->BitsLeft) & 1u);
}

uint32_t AvdBrReadBits(AVD_BIT_READER *br, uint32_t n)
{
    if (n == 0u)
        return 0u;
    if (n > 32u || br->Error) {
        br->Error = true;
        return 0u;
    }

    uint32_t val = 0u;
    while (n > 0u) {
        if (br->BitsLeft == 0u) {
            if (!AvdBrRefillByte(br))
                return 0u;
        }
        uint32_t take = (n < (uint32_t)br->BitsLeft) ? n : (uint32_t)br->BitsLeft;
        uint32_t shift = (uint32_t)br->BitsLeft - take;
        uint32_t mask = (take == 8u) ? 0xffu : ((1u << take) - 1u);
        uint32_t chunk = ((uint32_t)br->CurByte >> shift) & mask;
        val = (take == 32u) ? chunk : ((val << take) | chunk);
        br->BitsLeft = (uint8_t)shift;
        n -= take;
    }
    return val;
}

void AvdBrSkipBits(AVD_BIT_READER *br, uint32_t n)
{
    while (n > 0u && !br->Error) {
        uint32_t chunk = (n > 32u) ? 32u : n;
        (void)AvdBrReadBits(br, chunk);
        n -= chunk;
    }
}

uint32_t AvdBrReadUe(AVD_BIT_READER *br)
{
    if (br->Error)
        return 0u;

    uint32_t zeros = 0u;
    while (zeros < 32u) {
        uint32_t bit = AvdBrReadBit(br);
        if (br->Error)
            return 0u;
        if (bit != 0u)
            break;
        zeros++;
    }
    if (zeros >= 32u) {
        /* Avoid UB (1u << 32) and reject hostile Exp-Golomb runs. */
        br->Error = true;
        return 0u;
    }
    if (zeros == 0u)
        return 0u;

    uint32_t suffix = AvdBrReadBits(br, zeros);
    if (br->Error)
        return 0u;

    /* For zeros == 31, (1u << 31) - 1 + suffix may wrap only if suffix > 0x7fffffff,
     * which still fits uint32_t iff zeros < 32; guard explicit overflow on zeros == 31. */
    uint32_t base = (1u << zeros) - 1u;
    if (suffix > UINT32_MAX - base) {
        br->Error = true;
        return 0u;
    }
    return base + suffix;
}

int32_t AvdBrReadSe(AVD_BIT_READER *br)
{
    uint32_t code = AvdBrReadUe(br);
    if (br->Error)
        return 0;
    if (code == 0u)
        return 0;
    if ((code & 1u) != 0u) {
        uint32_t mag = (code >> 1) + 1u;
        if (mag > (uint32_t)INT32_MAX) {
            br->Error = true;
            return 0;
        }
        return (int32_t)mag;
    } else {
        uint32_t mag = code >> 1;
        if (mag > (uint32_t)INT32_MAX) {
            br->Error = true;
            return 0;
        }
        return -(int32_t)mag;
    }
}

uint32_t AvdBrByteAlign(AVD_BIT_READER *br, bool require_ones)
{
    uint32_t rem = (uint32_t)br->BitsLeft;
    if (rem == 0u || br->Error)
        return 0u;
    uint32_t bits = AvdBrReadBits(br, rem);
    if (require_ones) {
        uint32_t expect = (1u << rem) - 1u;
        if (bits != expect)
            br->Error = true;
    }
    return rem;
}

bool AvdBrHevcByteAlign(AVD_BIT_READER *br)
{
    if (AvdBrReadBit(br) != 1u || br->Error) {
        br->Error = true;
        return false;
    }
    if (br->BitsLeft > 0u) {
        uint32_t rem = (uint32_t)br->BitsLeft;
        uint32_t pad = AvdBrReadBits(br, rem);
        if (br->Error || pad != 0u) {
            br->Error = true;
            return false;
        }
    }
    return !br->Error;
}

bool AvdBrMoreRbspData(const AVD_BIT_READER *br)
{
    if (br->Error || !br->HasRbspEnd)
        return false;

    size_t cur_byte = 0u;
    uint32_t cur_bit = 0u;
    AvdBrGetRawPos(br, &cur_byte, &cur_bit);

    if (cur_byte < br->RbspEndByte)
        return true;
    if (cur_byte > br->RbspEndByte)
        return false;
    return cur_bit < (uint32_t)br->RbspEndBit;
}

void AvdBrGetRawPos(const AVD_BIT_READER *br, size_t *out_raw_byte, uint32_t *out_bit_off)
{
    if (br->BitsLeft == 0u) {
        size_t pos = br->BytePos;
        /* Skip a pending emulation-prevention 0x03 byte sitting at a byte boundary
         * after >= 2 zero bytes so raw byte positions (e.g. AVD_OP_CODED_DATA)
         * point to the true payload byte rather than the EPB marker. */
        if (br->ZeroCount >= 2u && pos < br->Size && br->Data[pos] == 0x03u)
            pos++;
        *out_raw_byte = pos;
        *out_bit_off = 0u;
    } else {
        *out_raw_byte = br->CurByteRawPos;
        *out_bit_off = 8u - (uint32_t)br->BitsLeft;
    }
}

/* ---------------- NAL Framing ---------------- */

bool AvdIsAnnexB(const uint8_t *data, size_t size)
{
    if (!data || size < 3u)
        return false;
    if (data[0] == 0x00u && data[1] == 0x00u && data[2] == 0x01u)
        return true;
    if (size >= 4u && data[0] == 0x00u && data[1] == 0x00u &&
        data[2] == 0x00u && data[3] == 0x01u)
        return true;
    return false;
}

static bool AvdValidLengthSize(uint8_t n)
{
    return n == 1u || n == 2u || n == 4u;
}

static bool AvdValidateLengthPrefixedBuffer(const uint8_t *data, size_t size, uint8_t len_size)
{
    if (!data || size == 0u || !AvdValidLengthSize(len_size))
        return false;
    size_t pos = 0u;
    uint32_t count = 0u;
    while (pos < size) {
        if (size - pos < (size_t)len_size)
            return false;
        uint32_t nlen = 0u;
        for (uint8_t i = 0; i < len_size; ++i)
            nlen = (nlen << 8) | (uint32_t)data[pos + i];
        pos += (size_t)len_size;
        if (nlen == 0u || (size_t)nlen > size - pos)
            return false;
        pos += (size_t)nlen;
        count++;
    }
    return count > 0u && pos == size;
}

AVD_NAL_FRAMING_MODE AvdSelectNalFraming(bool subtype_is_length_prefixed,
                                         uint8_t mpeg2_nal_len_size,
                                         uint8_t extradata_nal_len_size,
                                         const uint8_t *data, size_t size,
                                         uint8_t *out_len_size)
{
    uint8_t explicit_len = 0u;
    if (AvdValidLengthSize(mpeg2_nal_len_size))
        explicit_len = mpeg2_nal_len_size;
    else if (AvdValidLengthSize(extradata_nal_len_size))
        explicit_len = extradata_nal_len_size;
    else if (subtype_is_length_prefixed)
        explicit_len = 4u;

    /* Subtype AVC1/HVC1 or explicit MF_MT_MPEG2_FLAGS in {1,2,4}: ALWAYS length-prefixed
     * BEFORE inspecting AvdIsAnnexB() (fixes 256..511B '00 00 01 XX' & 1B '00 00 00 01'). */
    if (subtype_is_length_prefixed || AvdValidLengthSize(mpeg2_nal_len_size)) {
        if (out_len_size)
            *out_len_size = explicit_len;
        return AVD_NAL_FRAMING_LENGTH_PREFIXED;
    }

    /* Non-AVC1/HVC1 subtype with avcC/hvcC extradata: validate length-prefixed FIRST
     * so length-prefixed samples starting with 00 00 01 XX are still parsed cleanly,
     * while allowing genuine Annex-B samples on H264/HEVC subtypes. */
    if (AvdValidLengthSize(extradata_nal_len_size)) {
        if (AvdValidateLengthPrefixedBuffer(data, size, extradata_nal_len_size)) {
            if (out_len_size)
                *out_len_size = extradata_nal_len_size;
            return AVD_NAL_FRAMING_LENGTH_PREFIXED;
        }
        if (AvdIsAnnexB(data, size)) {
            if (out_len_size)
                *out_len_size = 0u;
            return AVD_NAL_FRAMING_ANNEX_B;
        }
        if (out_len_size)
            *out_len_size = extradata_nal_len_size;
        return AVD_NAL_FRAMING_LENGTH_PREFIXED;
    }

    if (out_len_size)
        *out_len_size = 0u;
    if (AvdIsAnnexB(data, size))
        return AVD_NAL_FRAMING_ANNEX_B;
    return AVD_NAL_FRAMING_RAW_SINGLE;
}

bool AvdParseLen2Extradata(const uint8_t *data, size_t size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx)
{
    if (!AvdValidateLengthPrefixedBuffer(data, size, 2u))
        return false;
    AVD_NAL_ITER it;
    AVD_NAL_SLICE nal;
    if (!AvdNalIterInitLengthPrefixed(&it, data, size, 2u))
        return false;
    bool parsed_any = false;
    while (AvdNalIterNext(&it, &nal)) {
        if (cb && !cb(ctx, nal.Data, nal.Size))
            return false;
        parsed_any = true;
    }
    return !it.Error && parsed_any;
}

void AvdNalIterInitAnnexB(AVD_NAL_ITER *it, const uint8_t *data, size_t size)
{
    memset(it, 0, sizeof(*it));
    it->Data = data;
    it->Size = (data != NULL) ? size : 0u;
    it->LengthSize = 0u;
}

bool AvdNalIterInitLengthPrefixed(AVD_NAL_ITER *it, const uint8_t *data, size_t size,
                                  uint8_t nal_length_size)
{
    memset(it, 0, sizeof(*it));
    if (nal_length_size != 1u && nal_length_size != 2u && nal_length_size != 4u) {
        it->Error = true;
        return false;
    }
    it->Data = data;
    it->Size = (data != NULL) ? size : 0u;
    it->LengthSize = nal_length_size;
    return true;
}

static bool AvdFindStartCode(const uint8_t *data, size_t size, size_t from,
                             size_t *sc_pos, size_t *sc_len)
{
    if (size < 3u || from > size - 3u)
        return false;
    for (size_t i = from; i <= size - 3u; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *sc_pos = i;
                *sc_len = 3u;
                return true;
            }
            if (i + 3u < size && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *sc_pos = i;
                *sc_len = 4u;
                return true;
            }
        }
    }
    return false;
}

bool AvdNalIterNext(AVD_NAL_ITER *it, AVD_NAL_SLICE *out)
{
    out->Data = NULL;
    out->Size = 0u;
    if (it->Error || !it->Data || it->Pos >= it->Size)
        return false;

    if (it->LengthSize == 0u) {
        /* Annex-B */
        size_t sc_pos = 0u, sc_len = 0u;
        if (!AvdFindStartCode(it->Data, it->Size, it->Pos, &sc_pos, &sc_len)) {
            it->Pos = it->Size;
            return false;
        }
        size_t nal_start = sc_pos + sc_len;
        if (nal_start >= it->Size) {
            it->Pos = it->Size;
            return false;
        }

        size_t next_sc_pos = it->Size, next_sc_len = 0u;
        if (AvdFindStartCode(it->Data, it->Size, nal_start, &next_sc_pos, &next_sc_len)) {
            /* Trim trailing zero byte(s) belonging to a 4-byte start code before next NAL. */
            size_t nal_end = next_sc_pos;
            while (nal_end > nal_start && it->Data[nal_end - 1u] == 0x00u)
                nal_end--;
            out->Data = it->Data + nal_start;
            out->Size = nal_end - nal_start;
            it->Pos = next_sc_pos;
        } else {
            size_t nal_end = it->Size;
            while (nal_end > nal_start && it->Data[nal_end - 1u] == 0x00u)
                nal_end--;
            out->Data = it->Data + nal_start;
            out->Size = nal_end - nal_start;
            it->Pos = it->Size;
        }
        return out->Size > 0u;
    }

    /* Length-prefixed (AVCC / HVCC) */
    if (it->Size - it->Pos < (size_t)it->LengthSize) {
        it->Error = true;
        return false;
    }
    uint32_t nal_len = 0u;
    for (uint8_t i = 0; i < it->LengthSize; ++i)
        nal_len = (nal_len << 8) | (uint32_t)it->Data[it->Pos + i];
    it->Pos += it->LengthSize;

    if ((size_t)nal_len > it->Size - it->Pos) {
        it->Error = true;
        return false;
    }
    out->Data = it->Data + it->Pos;
    out->Size = (size_t)nal_len;
    it->Pos += (size_t)nal_len;
    return true;
}

bool AvdParseAvccExtradata(const uint8_t *data, size_t size,
                           uint8_t *out_nal_length_size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx)
{
    if (!data || size < 7u || data[0] != 1u)
        return false;

    uint8_t len_size = (uint8_t)((data[4] & 0x03u) + 1u);
    if (len_size != 1u && len_size != 2u && len_size != 4u)
        return false;
    if (out_nal_length_size)
        *out_nal_length_size = len_size;

    size_t pos = 5u;
    uint32_t num_sps = data[pos++] & 0x1fu;
    for (uint32_t i = 0; i < num_sps; ++i) {
        if (size - pos < 2u)
            return false;
        uint32_t nlen = ((uint32_t)data[pos] << 8) | (uint32_t)data[pos + 1u];
        pos += 2u;
        if (nlen == 0u || (size_t)nlen > size - pos)
            return false;
        if (cb && !cb(ctx, data + pos, nlen))
            return false;
        pos += nlen;
    }

    if (pos >= size)
        return false;
    uint32_t num_pps = data[pos++];
    for (uint32_t i = 0; i < num_pps; ++i) {
        if (size - pos < 2u)
            return false;
        uint32_t nlen = ((uint32_t)data[pos] << 8) | (uint32_t)data[pos + 1u];
        pos += 2u;
        if (nlen == 0u || (size_t)nlen > size - pos)
            return false;
        if (cb && !cb(ctx, data + pos, nlen))
            return false;
        pos += nlen;
    }
    return true;
}

bool AvdParseHvccExtradata(const uint8_t *data, size_t size,
                           uint8_t *out_nal_length_size,
                           AVD_EXTRADATA_NAL_CB cb, void *ctx)
{
    if (!data || size < 23u || data[0] != 1u)
        return false;

    uint8_t len_size = (uint8_t)((data[21] & 0x03u) + 1u);
    if (len_size != 1u && len_size != 2u && len_size != 4u)
        return false;
    if (out_nal_length_size)
        *out_nal_length_size = len_size;

    uint32_t num_arrays = data[22];
    size_t pos = 23u;
    for (uint32_t a = 0; a < num_arrays; ++a) {
        if (size - pos < 3u)
            return false;
        pos++; /* array_completeness | NAL_unit_type */
        uint32_t num_nals = ((uint32_t)data[pos] << 8) | (uint32_t)data[pos + 1u];
        pos += 2u;
        for (uint32_t i = 0; i < num_nals; ++i) {
            if (size - pos < 2u)
                return false;
            uint32_t nlen = ((uint32_t)data[pos] << 8) | (uint32_t)data[pos + 1u];
            pos += 2u;
            if (nlen == 0u || (size_t)nlen > size - pos)
                return false;
            if (cb && !cb(ctx, data + pos, nlen))
                return false;
            pos += nlen;
        }
    }
    return true;
}
