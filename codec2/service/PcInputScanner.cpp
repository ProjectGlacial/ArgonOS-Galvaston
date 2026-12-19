/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "PcInputScanner.h"

namespace android::pc {

namespace {

constexpr uint8_t kAvcNalSlice = 1;
constexpr uint8_t kAvcNalIdrSlice = 5;

constexpr uint8_t kHevcNalBlaWLp = 16;
constexpr uint8_t kHevcNalCra = 21;

constexpr uint8_t kAv1ObuSequenceHeader = 1;

/* Offset of the first byte after a 00 00 01 start code, or size when there is none. */
size_t findPayload(const uint8_t *data, size_t size, size_t from) {
    for (size_t i = from; i + 3 <= size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) return i + 3;
    }
    return size;
}

/* first_mb_in_slice is ue(v): the value 0 is the single bit 1. */
bool isFirstSliceOfAvcPicture(const uint8_t *nal, size_t left) {
    return left > 1 && (nal[1] & 0x80) != 0;
}

/* VCL NAL unit types of pictures: TRAIL, TSA, STSA, RADL, RASL (0 to 9) and IRAP (16 to 21). */
bool isHevcPictureType(uint8_t type) {
    return type <= 9 || (type >= 16 && type <= 21);
}

/* IRAP pictures, where the decoder starts: BLA (16 to 18), IDR (19, 20) and CRA (21). */
bool isHevcKeyType(uint8_t type) {
    return type >= kHevcNalBlaWLp && type <= kHevcNalCra;
}

/* Only the base layer is decoded. */
bool isHevcBaseLayer(const uint8_t *nal) {
    return (nal[0] & 1) == 0 && (nal[1] & 0xf8) == 0;
}

/* first_slice_segment_in_pic_flag is the first bit after the two bytes of NAL header. */
bool isFirstSliceOfHevcPicture(const uint8_t *nal, size_t left) {
    return left > 2 && isHevcBaseLayer(nal) && (nal[2] & 0x80) != 0;
}

/* The bits of the data, most significant first, as the frame headers read them. */
class BitReader {
public:
    BitReader(const uint8_t *data, size_t size) : mData(data), mSize(size) {}

    /* 0 past the end: the callers check isValid() once, at the end. */
    uint32_t read(unsigned count) {
        uint32_t value = 0;
        for (unsigned i = 0; i < count; i++) {
            const size_t byte = mBit / 8;
            const bool isBit = byte < mSize && ((mData[byte] >> (7 - mBit % 8)) & 1) != 0;
            mIsPastEnd |= byte >= mSize;
            value = (value << 1) | (isBit ? 1u : 0u);
            mBit++;
        }
        return value;
    }

    bool isValid() const { return !mIsPastEnd; }

private:
    const uint8_t *mData;
    size_t mSize;
    size_t mBit = 0;
    bool mIsPastEnd = false;
};

/* A work with something to decode that is not waiting for a key frame it does not have. */
InputSummary summarizeOneUnit(bool isWaitingKey, bool isKey, bool hasData) {
    InputSummary summary;
    summary.isWaitingKey = isWaitingKey && !isKey;
    summary.isFeedable = hasData && !summary.isWaitingKey;
    summary.pictures = summary.isFeedable ? 1 : 0;
    return summary;
}

}  // namespace

InputSummary scanAvc(const uint8_t *data, size_t size, bool isWaitingKey) {
    InputSummary summary;
    summary.isWaitingKey = isWaitingKey;
    for (size_t at = findPayload(data, size, 0); at < size; at = findPayload(data, size, at)) {
        const uint8_t type = data[at] & 0x1f;
        if (type != kAvcNalSlice && type != kAvcNalIdrSlice) continue;
        if (type == kAvcNalIdrSlice) summary.isWaitingKey = false;
        if (summary.isWaitingKey || !isFirstSliceOfAvcPicture(data + at, size - at)) continue;
        summary.pictures++;
    }
    return summary;
}

// The decoder starts again at an IRAP picture (IDR, CRA or BLA); a repeated sequence parameter set
// is not a restart. After a start at a CRA picture it drops the RASL pictures that follow, as they
// refer to pictures from before it: they are counted here, and the component retires them with the
// others the decoder drops.
InputSummary scanHevc(const uint8_t *data, size_t size, bool isWaitingKey) {
    InputSummary summary;
    summary.isWaitingKey = isWaitingKey;
    for (size_t at = findPayload(data, size, 0); at + 1 < size; at = findPayload(data, size, at)) {
        const uint8_t type = (data[at] >> 1) & 0x3f;
        if (isHevcKeyType(type)) summary.isWaitingKey = false;
        if (summary.isWaitingKey || !isHevcPictureType(type)) continue;
        if (isFirstSliceOfHevcPicture(data + at, size - at)) summary.pictures++;
    }
    return summary;
}

// The frame tag: bit 0 is 0 for a key frame.
InputSummary scanVp8(const uint8_t *data, size_t size, bool isWaitingKey) {
    if (size == 0) return summarizeOneUnit(isWaitingKey, false, false);
    return summarizeOneUnit(isWaitingKey, (data[0] & 1) == 0, true);
}

// uncompressed_header(): frame_marker, the two bits of the profile (one more for profile 3),
// show_existing_frame, frame_type (0 is a key frame). The first frame of a superframe tells.
InputSummary scanVp9(const uint8_t *data, size_t size, bool isWaitingKey) {
    BitReader bits(data, size);
    bits.read(2);
    const uint32_t lowProfileBit = bits.read(1);
    const uint32_t highProfileBit = bits.read(1);
    if (lowProfileBit != 0 && highProfileBit != 0) bits.read(1);
    const bool isShowExisting = bits.read(1) != 0;
    const bool isKey = !isShowExisting && bits.read(1) == 0;
    return summarizeOneUnit(isWaitingKey, bits.isValid() && isKey, size > 0);
}

// A key frame comes with its sequence header, so the temporal unit that has one is where decoding
// starts. The OBUs have a size (the low overhead format Codec2 gives).
InputSummary scanAv1(const uint8_t *data, size_t size, bool isWaitingKey) {
    bool isKey = false;
    for (size_t at = 0; at < size;) {
        const uint8_t header = data[at];
        const bool hasExtension = (header & 0x04) != 0;
        const bool hasSize = (header & 0x02) != 0;
        isKey |= ((header >> 3) & 0x0f) == kAv1ObuSequenceHeader;
        size_t sizeAt = at + 1 + (hasExtension ? 1 : 0);
        if (!hasSize || sizeAt >= size) break;
        size_t length = 0;
        unsigned shift = 0;
        // leb128(): seven bits at a time, the top bit says there is another byte.
        for (; sizeAt < size && shift < 56; shift += 7) {
            length |= static_cast<size_t>(data[sizeAt] & 0x7f) << shift;
            if ((data[sizeAt++] & 0x80) == 0) break;
        }
        if (length > size - sizeAt) break;
        at = sizeAt + length;
    }
    return summarizeOneUnit(isWaitingKey, isKey, size > 0);
}

}  // namespace android::pc
