/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "H264Headers.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "BitWriter.h"

namespace pcvaenc {

namespace {

constexpr uint8_t kNalSps = 0x67;  // nal_ref_idc 3, type 7
constexpr uint8_t kNalPps = 0x68;  // nal_ref_idc 3, type 8
constexpr uint8_t kNalSliceIdr = 0x65;  // nal_ref_idc 3, type 5
constexpr uint8_t kNalSlice = 0x61;     // nal_ref_idc 3, type 1
constexpr uint32_t kSliceTypeP = 0;
constexpr uint32_t kSliceTypeI = 2;
constexpr int kFrameNumBits = 8;
constexpr int kPocLsbBits = 8;
constexpr uint8_t kConstraintSet1 = 0x40;
constexpr int kStartCodeSize = 4;

// Table A-1, level number times ten, frame size and macroblock rate limits.
struct Level {
    uint8_t idc;
    uint32_t max_frame_mbs;
    uint32_t max_mbs_per_second;
};

const Level kLevels[] = {
        {30, 1620, 40500},  {31, 3600, 108000},  {32, 5120, 216000},  {40, 8192, 245760},
        {42, 8704, 522240}, {50, 22080, 589824}, {51, 36864, 983040}, {52, 36864, 2073600},
};

void putStartCode(std::vector<uint8_t> *out, uint8_t header) {
    out->insert(out->end(), {0, 0, 0, 1, header});
}

// Frame cropping is counted in two-pixel steps for 4:2:0.
void putCropping(BitWriter *bits, const H264Stream &s) {
    bool is_cropped = s.coded_width != s.width || s.coded_height != s.height;
    bits->putFlag(is_cropped);
    if (!is_cropped) return;
    bits->putUe(0);
    bits->putUe((s.coded_width - s.width) / 2);
    bits->putUe(0);
    bits->putUe((s.coded_height - s.height) / 2);
}

// BT.709, limited range: what the conversion to NV12 produces, and what players assume for HD.
// No reordering and one frame of buffer: a decoder can show a frame as soon as it has it.
void putVui(BitWriter *bits, const H264Stream &s) {
    bits->putFlag(false);  // aspect_ratio_info_present_flag
    bits->putFlag(false);  // overscan_info_present_flag
    bits->putFlag(true);   // video_signal_type_present_flag
    bits->putBits(5, 3);   // video_format: unspecified
    bits->putFlag(false);  // video_full_range_flag
    bits->putFlag(true);   // colour_description_present_flag
    bits->putBits(1, 8);   // colour_primaries
    bits->putBits(1, 8);   // transfer_characteristics
    bits->putBits(1, 8);   // matrix_coefficients
    bits->putFlag(false);  // chroma_loc_info_present_flag
    bits->putFlag(true);   // timing_info_present_flag
    bits->putBits(s.fps_den, 32);
    bits->putBits(s.fps_num * 2, 32);
    bits->putFlag(false);  // fixed_frame_rate_flag
    bits->putFlag(false);  // nal_hrd_parameters_present_flag
    bits->putFlag(false);  // vcl_hrd_parameters_present_flag
    bits->putFlag(false);  // pic_struct_present_flag
    bits->putFlag(true);   // bitstream_restriction_flag
    bits->putFlag(true);   // motion_vectors_over_pic_boundaries_flag
    bits->putUe(0);        // max_bytes_per_pic_denom
    bits->putUe(0);        // max_bits_per_mb_denom
    bits->putUe(15);       // log2_max_mv_length_horizontal
    bits->putUe(15);       // log2_max_mv_length_vertical
    bits->putUe(0);        // max_num_reorder_frames
    bits->putUe(1);        // max_dec_frame_buffering
}

void putHighExtension(BitWriter *bits) {
    bits->putUe(1);        // chroma_format_idc: 4:2:0
    bits->putUe(0);        // bit_depth_luma_minus8
    bits->putUe(0);        // bit_depth_chroma_minus8
    bits->putFlag(false);  // qpprime_y_zero_transform_bypass_flag
    bits->putFlag(false);  // seq_scaling_matrix_present_flag
}

}  // namespace

const std::vector<H264Profile> &getH264Profiles() {
    static const std::vector<H264Profile> kProfiles = {
            {VAProfileH264High, 100, 0, true, true, true, 0},
            {VAProfileH264Main, 77, 0, false, true, false, 1},
            {VAProfileH264ConstrainedBaseline, 66, kConstraintSet1, false, false, false, 2},
    };
    return kProfiles;
}

uint8_t findH264Level(uint32_t coded_width, uint32_t coded_height, uint32_t fps_num,
                      uint32_t fps_den) {
    uint64_t frame_mbs = static_cast<uint64_t>(coded_width / 16) * (coded_height / 16);
    uint64_t mbs_per_second = frame_mbs * fps_num / std::max<uint32_t>(fps_den, 1);
    for (const Level &level : kLevels) {
        if (frame_mbs <= level.max_frame_mbs && mbs_per_second <= level.max_mbs_per_second) {
            return level.idc;
        }
    }
    return kLevels[std::size(kLevels) - 1].idc;
}

std::vector<uint8_t> buildH264Sps(const H264Stream &s) {
    BitWriter bits;
    bits.putBits(s.profile.idc, 8);
    bits.putBits(s.profile.constraints, 8);
    bits.putBits(s.level_idc, 8);
    bits.putUe(0);  // seq_parameter_set_id
    if (s.profile.is_high) putHighExtension(&bits);
    bits.putUe(kFrameNumBits - 4);  // log2_max_frame_num_minus4: frame numbers wrap at 256
    bits.putUe(0);        // pic_order_cnt_type
    bits.putUe(kPocLsbBits - 4);  // log2_max_pic_order_cnt_lsb_minus4: wraps at 256
    bits.putUe(1);        // max_num_ref_frames
    bits.putFlag(false);  // gaps_in_frame_num_value_allowed_flag
    bits.putUe(s.coded_width / 16 - 1);
    bits.putUe(s.coded_height / 16 - 1);
    bits.putFlag(true);  // frame_mbs_only_flag
    bits.putFlag(true);  // direct_8x8_inference_flag
    putCropping(&bits, s);
    bits.putFlag(true);  // vui_parameters_present_flag
    putVui(&bits, s);
    bits.putTrailing();

    std::vector<uint8_t> out;
    putStartCode(&out, kNalSps);
    out.insert(out.end(), bits.bytes().begin(), bits.bytes().end());
    return out;
}

std::vector<uint8_t> buildH264Pps(const H264Stream &s) {
    BitWriter bits;
    bits.putUe(0);  // pic_parameter_set_id
    bits.putUe(0);  // seq_parameter_set_id
    bits.putFlag(s.profile.is_cabac);
    bits.putFlag(false);  // bottom_field_pic_order_in_frame_present_flag
    bits.putUe(0);        // num_slice_groups_minus1
    bits.putUe(0);        // num_ref_idx_l0_default_active_minus1
    bits.putUe(0);        // num_ref_idx_l1_default_active_minus1
    bits.putFlag(false);  // weighted_pred_flag
    bits.putBits(0, 2);   // weighted_bipred_idc
    bits.putSe(s.init_qp - 26);
    bits.putSe(0);        // pic_init_qs_minus26
    bits.putSe(0);        // chroma_qp_index_offset
    bits.putFlag(true);   // deblocking_filter_control_present_flag
    bits.putFlag(false);  // constrained_intra_pred_flag
    bits.putFlag(false);  // redundant_pic_cnt_present_flag
    if (s.profile.is_high) {
        bits.putFlag(s.profile.is_transform_8x8);
        bits.putFlag(false);  // pic_scaling_matrix_present_flag
        bits.putSe(0);        // second_chroma_qp_index_offset
    }
    bits.putTrailing();

    std::vector<uint8_t> out;
    putStartCode(&out, kNalPps);
    out.insert(out.end(), bits.bytes().begin(), bits.bytes().end());
    return out;
}

H264SliceHeader buildH264SliceHeader(const H264Stream &s, const H264Slice &slice) {
    BitWriter bits;
    bits.putUe(0);  // first_mb_in_slice
    bits.putUe(slice.is_idr ? kSliceTypeI : kSliceTypeP);
    bits.putUe(0);  // pic_parameter_set_id
    bits.putBits(slice.frame_num, kFrameNumBits);
    if (slice.is_idr) bits.putUe(slice.idr_pic_id);
    bits.putBits(slice.poc_lsb, kPocLsbBits);
    if (slice.is_idr) {
        bits.putFlag(false);  // no_output_of_prior_pics_flag
        bits.putFlag(false);  // long_term_reference_flag
    } else {
        bits.putFlag(false);  // num_ref_idx_active_override_flag
        bits.putFlag(false);  // ref_pic_list_modification_flag_l0
        bits.putFlag(false);  // adaptive_ref_pic_marking_mode_flag
        if (s.profile.is_cabac) bits.putUe(0);  // cabac_init_idc
    }
    bits.putSe(0);  // slice_qp_delta: the driver writes its own
    bits.putUe(0);  // disable_deblocking_filter_idc
    bits.putSe(0);  // slice_alpha_c0_offset_div2
    bits.putSe(0);  // slice_beta_offset_div2

    H264SliceHeader out;
    putStartCode(&out.bytes, slice.is_idr ? kNalSliceIdr : kNalSlice);
    out.bit_length = static_cast<uint32_t>(out.bytes.size() * 8 + bits.countBits());
    out.bytes.insert(out.bytes.end(), bits.bytes().begin(), bits.bytes().end());
    return out;
}

namespace {

// 00 00 0x (x up to 3) inside a NAL unit becomes 00 00 03 0x. The start code and the NAL header
// stay.
void appendWithEmulationPrevention(const std::vector<uint8_t> &nal, std::vector<uint8_t> *out) {
    out->insert(out->end(), nal.begin(), nal.begin() + kStartCodeSize + 1);
    int zeros = 0;
    for (size_t i = kStartCodeSize + 1; i < nal.size(); i++) {
        if (zeros >= 2 && nal[i] <= 3) {
            out->push_back(3);
            zeros = 0;
        }
        out->push_back(nal[i]);
        zeros = nal[i] == 0 ? zeros + 1 : 0;
    }
}

}  // namespace

std::vector<uint8_t> buildH264Csd(const std::vector<uint8_t> &sps,
                                  const std::vector<uint8_t> &pps) {
    std::vector<uint8_t> out;
    appendWithEmulationPrevention(sps, &out);
    appendWithEmulationPrevention(pps, &out);
    return out;
}

namespace {

constexpr uint8_t kNalTypeMask = 0x1f;
constexpr uint8_t kNalTypeSps = 7;
constexpr uint8_t kNalTypePps = 8;

bool isStartCode(const std::vector<uint8_t> &data, size_t at) {
    return at + 3 <= data.size() && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 1;
}

// Where the NAL unit after the one at `from` begins, with the zero that makes its start code four
// bytes. The size when there is none.
size_t findNextNal(const std::vector<uint8_t> &data, size_t from) {
    for (size_t at = from; at + 3 <= data.size(); at++) {
        if (isStartCode(data, at)) return at > from && data[at - 1] == 0 ? at - 1 : at;
    }
    return data.size();
}

}  // namespace

size_t countHeaderBytes(const std::vector<uint8_t> &packet) {
    size_t at = 0;
    while (at < packet.size()) {
        const size_t code = isStartCode(packet, at) ? 3 : 4;
        if (at + code >= packet.size()) return at;
        const uint8_t type = packet[at + code] & kNalTypeMask;
        if (type != kNalTypeSps && type != kNalTypePps) return at;
        at = findNextNal(packet, at + code);
    }
    return at;
}

std::vector<uint8_t> extractH264Csd(const std::vector<uint8_t> &packet, size_t headers) {
    using Range = std::pair<size_t, size_t>;
    Range sps = {0, 0};
    Range pps = {0, 0};
    size_t at = 0;
    while (at < headers) {
        const size_t code = isStartCode(packet, at) ? 3 : 4;
        const size_t next = std::min(findNextNal(packet, at + code), headers);
        const uint8_t type = packet[at + code] & kNalTypeMask;
        if (type == kNalTypeSps) sps = {at, next};
        if (type == kNalTypePps) pps = {at, next};
        at = next;
    }
    const bool isPair = sps.second > sps.first && pps.second > pps.first;
    if (!isPair) return std::vector<uint8_t>(packet.begin(), packet.begin() + headers);

    std::vector<uint8_t> out(packet.begin() + sps.first, packet.begin() + sps.second);
    out.insert(out.end(), packet.begin() + pps.first, packet.begin() + pps.second);
    return out;
}

}  // namespace pcvaenc
