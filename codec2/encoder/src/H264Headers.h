/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

// The H.264 SPS and PPS the encoder hands to the driver as packed headers, and to the caller as
// csd.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <va/va.h>

#include <vector>

namespace pcvaenc {

struct H264Profile {
    VAProfile va;
    uint8_t idc;
    // constraint_set0..5 flags, in the top six bits.
    uint8_t constraints;
    bool is_high;
    bool is_cabac;
    bool is_transform_8x8;
    // pc_vaenc_profile: 0 is the highest.
    int rank;
};

// Best first.
const std::vector<H264Profile> &getH264Profiles();

struct H264Stream {
    H264Profile profile;
    uint32_t width;
    uint32_t height;
    uint32_t coded_width;
    uint32_t coded_height;
    uint32_t fps_num;
    uint32_t fps_den;
    uint8_t level_idc;
    uint8_t init_qp;
};

// Smallest level that holds the size and the rate.
uint8_t findH264Level(uint32_t coded_width, uint32_t coded_height, uint32_t fps_num,
                      uint32_t fps_den);

// Annex B (four byte start code). The emulation prevention bytes are left to the driver.
std::vector<uint8_t> buildH264Sps(const H264Stream &stream);
std::vector<uint8_t> buildH264Pps(const H264Stream &stream);

// What changes from one picture to the next.
struct H264Slice {
    bool is_idr;
    uint32_t frame_num;
    uint32_t poc_lsb;
    uint32_t idr_pic_id;
};

// The header of a picture's only slice, start code included. It ends in the middle of a byte: the
// driver goes on from bit_length with the macroblocks.
struct H264SliceHeader {
    std::vector<uint8_t> bytes;
    uint32_t bit_length;
};
H264SliceHeader buildH264SliceHeader(const H264Stream &stream, const H264Slice &slice);

// SPS and PPS as a decoder reads them: emulation prevention bytes in.
std::vector<uint8_t> buildH264Csd(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps);

// How many bytes of SPS and PPS an Annex B packet starts with.
size_t countHeaderBytes(const std::vector<uint8_t> &packet);

// The first `headers` bytes of the packet cut down to one SPS then one PPS: the last of each, the
// pair the picture after them uses. A run with one pair comes back as it is.
std::vector<uint8_t> extractH264Csd(const std::vector<uint8_t> &packet, size_t headers);

}  // namespace pcvaenc
