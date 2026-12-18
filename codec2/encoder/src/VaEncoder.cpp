/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "pc_vaenc"

#include "VaEncoder.h"

#include <log/log.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>
#include <va/va_vpp.h>

#include <vector>

namespace pcvaenc {

namespace {

constexpr uint32_t constexprFourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8 |
           static_cast<uint32_t>(c) << 16 | static_cast<uint32_t>(d) << 24;
}

// What libva and the kernel call each frame format. Indexed by pc_vaenc_format.
struct FormatInfo {
    uint32_t va_fourcc;
    uint32_t drm_format;
    uint32_t rt_format;
    uint32_t plane_count;
};

const FormatInfo kFormats[] = {
        {VA_FOURCC_NV12, constexprFourcc('N', 'V', '1', '2'), VA_RT_FORMAT_YUV420, 2},
        // DRM names go by the 32 bit word, so RGBA bytes are ABGR8888 and BGRA bytes are ARGB8888.
        {VA_FOURCC_RGBA, constexprFourcc('A', 'B', '2', '4'), VA_RT_FORMAT_RGB32, 1},
        {VA_FOURCC_BGRA, constexprFourcc('A', 'R', '2', '4'), VA_RT_FORMAT_RGB32, 1},
};

constexpr uint32_t kUsageHintEncoder = VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER;
constexpr uint32_t kUsageHintConversion =
        VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER | VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE;
constexpr uint32_t kSliceTypeP = 0;
constexpr uint32_t kSliceTypeI = 2;
constexpr uint32_t kDefaultQp = 26;
constexpr uint32_t kMaxFrameNum = 256;
constexpr uint32_t kMaxPocLsb = 256;
constexpr uint32_t kMinCodedBuffer = 256 * 1024;
constexpr uint32_t kMaxFrameSide = 8192;
// A frame lasts two steps of the picture order count.
constexpr int32_t kPocStep = 2;
constexpr uint32_t kRateWindowMs = 1000;
constexpr uint32_t kVbrPeakPercent = 150;

bool isOk(VAStatus status, const char *what) {
    if (status == VA_STATUS_SUCCESS) return true;
    ALOGE("%s: %s", what, vaErrorStr(status));
    return false;
}

// Whether the config lists VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 among the memory types it takes.
// A driver that does not answer is given the benefit of the doubt.
bool isPrime2Listed(VADisplay display, VAConfigID config) {
    unsigned int count = 0;
    if (vaQuerySurfaceAttributes(display, config, nullptr, &count) != VA_STATUS_SUCCESS) return true;
    std::vector<VASurfaceAttrib> list(count);
    if (vaQuerySurfaceAttributes(display, config, list.data(), &count) != VA_STATUS_SUCCESS) {
        return true;
    }
    for (unsigned int i = 0; i < count && i < list.size(); i++) {
        if (list[i].type != VASurfaceAttribMemoryType) continue;
        if (list[i].value.type != VAGenericValueTypeInteger) continue;
        return (list[i].value.value.i & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) != 0;
    }
    return true;
}

uint32_t alignTo16(uint32_t value) {
    return (value + 15) & ~15u;
}

VAPictureH264 makePicture(VASurfaceID surface, uint32_t frame_idx, uint32_t flags, int32_t poc) {
    VAPictureH264 picture = {};
    picture.picture_id = surface;
    picture.frame_idx = frame_idx;
    picture.flags = flags;
    picture.TopFieldOrderCnt = poc;
    picture.BottomFieldOrderCnt = poc;
    return picture;
}

uint32_t countBits(const std::vector<uint8_t> &bytes) {
    return static_cast<uint32_t>(bytes.size() * 8);
}

VAPictureH264 makeInvalidPicture() {
    return makePicture(VA_INVALID_SURFACE, 0, VA_PICTURE_H264_INVALID, 0);
}

}  // namespace

std::unique_ptr<VaEncoder> VaEncoder::create(std::unique_ptr<VaDevice> device,
                                             const pc_vaenc_config &config,
                                             const pc_vaenc_callbacks &callbacks) {
    std::unique_ptr<VaEncoder> encoder(new VaEncoder(std::move(device), config, callbacks));
    if (!encoder->setUp()) return nullptr;
    return encoder;
}

VaEncoder::~VaEncoder() {
    for (const InFlight &item : pending_) {
        vaSyncSurface(device_->display(), item.input);
        finish(item);
    }
    tearDown();
}

bool VaEncoder::setUp() {
    bool is_rate_ok = config_.rate_mode == PC_VAENC_CQP ? config_.qp >= 1 && config_.qp <= 51
                                                        : config_.bitrate > 0;
    if (config_.codec != PC_VAENC_H264 || !is_rate_ok) return false;
    if (config_.fps_num == 0 || config_.fps_den == 0) {
        config_.fps_num = 30;
        config_.fps_den = 1;
    }
    auto selection = findH264Selection(*device_, config_.rate_mode, config_.profile);
    if (!selection) {
        ALOGE("the driver has no H.264 encoder for this rate control");
        return false;
    }
    selection_ = *selection;
    bool is_even = config_.width % 2 == 0 && config_.height % 2 == 0;
    uint32_t min_size = device_->getMinSize();
    uint32_t coded_width = alignTo16(config_.width);
    uint32_t coded_height = alignTo16(config_.height);
    if (!is_even || config_.width < min_size || config_.height < min_size ||
        coded_width > selection_.max_width || coded_height > selection_.max_height) {
        ALOGE("size %ux%u is out of what the driver encodes", config_.width, config_.height);
        return false;
    }

    bitrate_ = config_.bitrate;
    stream_.profile = selection_.profile;
    stream_.width = config_.width;
    stream_.height = config_.height;
    stream_.coded_width = coded_width;
    stream_.coded_height = coded_height;
    stream_.fps_num = config_.fps_num;
    stream_.fps_den = config_.fps_den;
    stream_.level_idc = findH264Level(coded_width, coded_height, config_.fps_num, config_.fps_den);
    stream_.init_qp =
            static_cast<uint8_t>(config_.rate_mode == PC_VAENC_CQP ? config_.qp : kDefaultQp);
    sps_ = buildH264Sps(stream_);
    pps_ = buildH264Pps(stream_);
    csd_ = buildH264Csd(sps_, pps_);

    if (!setUpEncoder()) return false;
    // Only RGB and resizing need it: without it NV12 frames of the exact size still work.
    if (hasVideoProcessing(*device_) && !setUpVideoProcessing()) {
        ALOGW("video processing did not start: only NV12 frames of the encoder's size will work");
    }
    return true;
}

bool VaEncoder::createInternalSurface(uint32_t usage, VASurfaceID *out) {
    VASurfaceAttrib attrib = {};
    attrib.type = VASurfaceAttribUsageHint;
    attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrib.value.type = VAGenericValueTypeInteger;
    attrib.value.value.i = static_cast<int32_t>(usage);
    return isOk(vaCreateSurfaces(device_->display(), VA_RT_FORMAT_YUV420, stream_.coded_width,
                                 stream_.coded_height, out, 1, &attrib, 1),
                "vaCreateSurfaces");
}

bool VaEncoder::setUpEncoder() {
    VADisplay display = device_->display();
    VAConfigAttrib attribs[] = {
            {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420},
            {VAConfigAttribRateControl, selection_.va_rate_control},
            {VAConfigAttribEncPackedHeaders, selection_.packed_headers},
    };
    if (!isOk(vaCreateConfig(display, selection_.profile.va, selection_.entrypoint, attribs,
                             std::size(attribs), &config_id_),
              "vaCreateConfig")) {
        return false;
    }
    is_prime_2_ = isPrime2Listed(display, config_id_);
    if (!is_prime_2_) ALOGI("the driver imports dmabufs as DRM_PRIME, not DRM_PRIME_2");
    for (VASurfaceID &surface : recon_) {
        if (!createInternalSurface(kUsageHintEncoder, &surface)) return false;
    }
    if (!isOk(vaCreateContext(display, config_id_, stream_.coded_width, stream_.coded_height,
                              VA_PROGRESSIVE, recon_, std::size(recon_), &context_id_),
              "vaCreateContext")) {
        return false;
    }
    uint32_t coded_size =
            std::max(stream_.coded_width * stream_.coded_height * 3 / 2, kMinCodedBuffer);
    for (VABufferID &coded : coded_) {
        coded = makeBuffer(VAEncCodedBufferType, coded_size, nullptr);
        if (coded == VA_INVALID_ID) return false;
    }
    ALOGI("H.264 %s, profile %u, %s, level %u, %ux%u",
          selection_.entrypoint == VAEntrypointEncSliceLP ? "low power" : "normal",
          static_cast<unsigned>(stream_.profile.idc),
          config_.rate_mode == PC_VAENC_CQP ? "CQP" : "bitrate",
          static_cast<unsigned>(stream_.level_idc), config_.width, config_.height);
    return true;
}

bool VaEncoder::setUpVideoProcessing() {
    VADisplay display = device_->display();
    if (!isOk(vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0,
                             &vpp_config_id_),
              "vaCreateConfig (video processing)")) {
        return false;
    }
    for (VASurfaceID &surface : converted_) {
        if (!createInternalSurface(kUsageHintConversion, &surface)) return false;
    }
    return isOk(
            vaCreateContext(display, vpp_config_id_, stream_.coded_width, stream_.coded_height,
                            VA_PROGRESSIVE, converted_, std::size(converted_), &vpp_context_id_),
            "vaCreateContext (video processing)");
}

void VaEncoder::tearDown() {
    VADisplay display = device_->display();
    for (VABufferID coded : coded_) {
        if (coded != VA_INVALID_ID) vaDestroyBuffer(display, coded);
    }
    if (vpp_context_id_ != VA_INVALID_ID) vaDestroyContext(display, vpp_context_id_);
    if (context_id_ != VA_INVALID_ID) vaDestroyContext(display, context_id_);
    for (VASurfaceID surface : converted_) {
        if (surface != VA_INVALID_SURFACE) vaDestroySurfaces(display, &surface, 1);
    }
    for (VASurfaceID surface : recon_) {
        if (surface != VA_INVALID_SURFACE) vaDestroySurfaces(display, &surface, 1);
    }
    if (vpp_config_id_ != VA_INVALID_ID) vaDestroyConfig(display, vpp_config_id_);
    if (config_id_ != VA_INVALID_ID) vaDestroyConfig(display, config_id_);
}

bool VaEncoder::isFrameValid(const pc_vaenc_frame &frame) const {
    if (frame.fd < 0 || static_cast<size_t>(frame.format) >= std::size(kFormats)) return false;
    if (frame.width < 2 || frame.height < 2 || frame.width > kMaxFrameSide ||
        frame.height > kMaxFrameSide) {
        return false;
    }
    bool is_nv12 = frame.format == PC_VAENC_NV12;
    uint32_t min_stride = is_nv12 ? frame.width : frame.width * 4;
    if (frame.stride[0] < min_stride || (is_nv12 && frame.stride[1] < frame.width)) return false;
    // What the engine does not read as it is goes through the video processing.
    return isDirect(frame) || vpp_context_id_ != VA_INVALID_ID;
}

bool VaEncoder::isDirect(const pc_vaenc_frame &frame) const {
    if (frame.format != PC_VAENC_NV12) return false;
    if (frame.width == stream_.coded_width && frame.height == stream_.coded_height) return true;
    // Mesa has the engine repeat the last row and column up to the coded size (radeon_vcn_enc.c,
    // padding_height), so a 1080 row frame needs no pass of the GPU to become one of 1088.
    return device_->isMesa() && frame.width == stream_.width && frame.height == stream_.height;
}

// The older import, for drivers without DRM_PRIME_2: one dmabuf, the planes' pitches and offsets in
// VASurfaceAttribExternalBuffers. It has no modifier: i965 reads the tiling from the buffer object
// itself, so a linear gralloc buffer imports as linear. It takes the Y plane at the start of the
// dmabuf and reads the height of the first plane from the second plane's offset.
static bool importPrime(VADisplay display, const pc_vaenc_frame &frame, const FormatInfo &info,
                        uint32_t data_size, VASurfaceID *out) {
    if (frame.offset[0] != 0) {
        ALOGE("vaCreateSurfaces (import): the first plane does not start the buffer (offset %u)",
              frame.offset[0]);
        return false;
    }
    uintptr_t handle = static_cast<uintptr_t>(frame.fd);
    VASurfaceAttribExternalBuffers buffers = {};
    buffers.pixel_format = info.va_fourcc;
    buffers.width = frame.width;
    buffers.height = frame.height;
    buffers.data_size = data_size;
    buffers.num_planes = info.plane_count;
    for (uint32_t plane = 0; plane < info.plane_count; plane++) {
        buffers.pitches[plane] = frame.stride[plane];
        buffers.offsets[plane] = frame.offset[plane];
    }
    buffers.buffers = &handle;
    buffers.num_buffers = 1;

    VASurfaceAttrib attribs[2] = {};
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &buffers;
    return isOk(vaCreateSurfaces(display, info.rt_format, frame.width, frame.height, out, 1,
                                 attribs, std::size(attribs)),
                "vaCreateSurfaces (import, DRM_PRIME)");
}

bool VaEncoder::importFrame(const pc_vaenc_frame &frame, VASurfaceID *out) {
    const FormatInfo &info = kFormats[frame.format];
    // A dmabuf answers lseek with its size.
    off_t size = lseek(frame.fd, 0, SEEK_END);
    lseek(frame.fd, 0, SEEK_SET);
    uint32_t last_plane = info.plane_count - 1;
    uint32_t plane_rows = frame.format == PC_VAENC_NV12 ? frame.height / 2 : frame.height;
    uint32_t used = frame.offset[last_plane] + frame.stride[last_plane] * plane_rows;

    if (!is_prime_2_) return importPrime(device_->display(), frame, info,
                           size > 0 ? static_cast<uint32_t>(size) : used, out);

    VADRMPRIMESurfaceDescriptor descriptor = {};
    descriptor.fourcc = info.va_fourcc;
    descriptor.width = frame.width;
    descriptor.height = frame.height;
    descriptor.num_objects = 1;
    descriptor.objects[0].fd = frame.fd;
    descriptor.objects[0].size = size > 0 ? static_cast<uint32_t>(size) : used;
    descriptor.objects[0].drm_format_modifier = frame.modifier;
    descriptor.num_layers = 1;
    descriptor.layers[0].drm_format = info.drm_format;
    descriptor.layers[0].num_planes = info.plane_count;
    for (uint32_t plane = 0; plane < info.plane_count; plane++) {
        descriptor.layers[0].object_index[plane] = 0;
        descriptor.layers[0].offset[plane] = frame.offset[plane];
        descriptor.layers[0].pitch[plane] = frame.stride[plane];
    }

    VASurfaceAttrib attribs[2] = {};
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &descriptor;
    return isOk(vaCreateSurfaces(device_->display(), info.rt_format, frame.width, frame.height, out,
                                 1, attribs, std::size(attribs)),
                "vaCreateSurfaces (import)");
}

// RGB to NV12 (BT.709, limited range) and scaling, on the GPU: the driver's video processing.
bool VaEncoder::convertFrame(const pc_vaenc_frame &frame, VASurfaceID source, VASurfaceID target) {
    VADisplay display = device_->display();
    VARectangle source_region = {0, 0, static_cast<uint16_t>(frame.width),
                                 static_cast<uint16_t>(frame.height)};
    VARectangle target_region = {0, 0, static_cast<uint16_t>(stream_.width),
                                 static_cast<uint16_t>(stream_.height)};
    VAProcPipelineParameterBuffer pipeline = {};
    pipeline.surface = source;
    pipeline.surface_region = &source_region;
    pipeline.output_region = &target_region;
    pipeline.output_background_color = 0xff000000;
    pipeline.surface_color_standard = VAProcColorStandardBT709;
    pipeline.output_color_standard = VAProcColorStandardBT709;
    bool is_nv12 = frame.format == PC_VAENC_NV12;
    pipeline.input_color_properties.color_range =
            is_nv12 ? VA_SOURCE_RANGE_REDUCED : VA_SOURCE_RANGE_FULL;
    pipeline.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;

    VABufferID buffer = makeBuffer(VAProcPipelineParameterBufferType, sizeof(pipeline), &pipeline);
    if (buffer == VA_INVALID_ID) return false;
    bool is_done = isOk(vaBeginPicture(display, vpp_context_id_, target),
                        "vaBeginPicture (video processing)") &&
                   isOk(vaRenderPicture(display, vpp_context_id_, &buffer, 1),
                        "vaRenderPicture (video processing)") &&
                   isOk(vaEndPicture(display, vpp_context_id_), "vaEndPicture (video processing)");
    // Mesa's contexts wait for each other's fences; the others are told to.
    return is_done && (device_->isMesa() || isOk(vaSyncSurface(display, target), "vaSyncSurface"));
}

VaEncoder::Position VaEncoder::nextPosition(bool is_force_idr) const {
    bool is_gop_over = config_.gop != 0 && frames_since_idr_ >= config_.gop;
    Position position = {};
    position.is_idr = !has_started_ || is_force_idr || is_gop_over;
    position.frame_num = position.is_idr ? 0 : frame_num_;
    position.poc = position.is_idr ? 0 : kPocStep * static_cast<int32_t>(frames_since_idr_);
    position.idr_pic_id = idr_pic_id_;
    return position;
}

VABufferID VaEncoder::makeBuffer(VABufferType type, size_t size, const void *data) const {
    VABufferID id = VA_INVALID_ID;
    // vaCreateBuffer reads data without changing it.
    bool is_made =
            isOk(vaCreateBuffer(
                         device_->display(),
                         type == VAProcPipelineParameterBufferType ? vpp_context_id_ : context_id_,
                         type, static_cast<unsigned int>(size), 1, const_cast<void *>(data), &id),
                 "vaCreateBuffer");
    return is_made ? id : VA_INVALID_ID;
}

void VaEncoder::addMisc(std::vector<VABufferID> *buffers, VAEncMiscParameterType type,
                        const void *payload, size_t size) {
    std::vector<uint8_t> raw(sizeof(VAEncMiscParameterBuffer) + size);
    auto *misc = reinterpret_cast<VAEncMiscParameterBuffer *>(raw.data());
    misc->type = type;
    memcpy(misc->data, payload, size);
    buffers->push_back(makeBuffer(VAEncMiscParameterBufferType, raw.size(), raw.data()));
}

// Without emulation prevention bytes: the driver puts them in.
void VaEncoder::addPackedHeader(std::vector<VABufferID> *buffers, VAEncPackedHeaderType type,
                                const std::vector<uint8_t> &nal, uint32_t bit_length) {
    VAEncPackedHeaderParameterBuffer parameter = {};
    parameter.type = type;
    parameter.bit_length = bit_length;
    parameter.has_emulation_bytes = 0;
    buffers->push_back(
            makeBuffer(VAEncPackedHeaderParameterBufferType, sizeof(parameter), &parameter));
    buffers->push_back(makeBuffer(VAEncPackedHeaderDataBufferType, nal.size(), nal.data()));
}

uint32_t VaEncoder::getVaBitrate() const {
    if (config_.rate_mode == PC_VAENC_CQP) return 0;
    uint64_t peak = config_.rate_mode == PC_VAENC_VBR
                            ? static_cast<uint64_t>(bitrate_) * kVbrPeakPercent / 100
                            : bitrate_;
    return static_cast<uint32_t>(std::min<uint64_t>(peak, UINT32_MAX));
}

// The sequence, the rate and the frame rate: with an IDR frame, and when the bitrate has changed.
void VaEncoder::addSequenceBuffers(std::vector<VABufferID> *buffers, bool is_reset) {
    VAEncSequenceParameterBufferH264 sequence = {};
    sequence.seq_parameter_set_id = 0;
    sequence.level_idc = stream_.level_idc;
    sequence.intra_period = config_.gop;
    sequence.intra_idr_period = config_.gop;
    // 1: no B frames.
    sequence.ip_period = 1;
    sequence.bits_per_second = getVaBitrate();
    sequence.max_num_ref_frames = 1;
    sequence.picture_width_in_mbs = static_cast<uint16_t>(stream_.coded_width / 16);
    sequence.picture_height_in_mbs = static_cast<uint16_t>(stream_.coded_height / 16);
    sequence.seq_fields.bits.chroma_format_idc = 1;
    sequence.seq_fields.bits.frame_mbs_only_flag = 1;
    sequence.seq_fields.bits.direct_8x8_inference_flag = 1;
    sequence.seq_fields.bits.log2_max_frame_num_minus4 = 4;
    sequence.seq_fields.bits.pic_order_cnt_type = 0;
    sequence.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
    sequence.frame_cropping_flag =
            stream_.coded_width != stream_.width || stream_.coded_height != stream_.height;
    sequence.frame_crop_right_offset = (stream_.coded_width - stream_.width) / 2;
    sequence.frame_crop_bottom_offset = (stream_.coded_height - stream_.height) / 2;
    sequence.vui_parameters_present_flag = 1;
    sequence.vui_fields.bits.timing_info_present_flag = 1;
    sequence.vui_fields.bits.bitstream_restriction_flag = 1;
    sequence.vui_fields.bits.log2_max_mv_length_horizontal = 15;
    sequence.vui_fields.bits.log2_max_mv_length_vertical = 15;
    sequence.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
    sequence.num_units_in_tick = stream_.fps_den;
    sequence.time_scale = stream_.fps_num * 2;
    buffers->push_back(makeBuffer(VAEncSequenceParameterBufferType, sizeof(sequence), &sequence));

    if (config_.rate_mode != PC_VAENC_CQP) {
        VAEncMiscParameterRateControl rate = {};
        rate.bits_per_second = getVaBitrate();
        rate.target_percentage =
                config_.rate_mode == PC_VAENC_VBR ? 100 * 100 / kVbrPeakPercent : 100;
        rate.window_size = kRateWindowMs;
        rate.initial_qp = kDefaultQp;
        rate.rc_flags.bits.reset = is_reset;
        // A frame is always made: the packets match the frames one to one.
        rate.rc_flags.bits.disable_frame_skip = 1;
        rate.rc_flags.bits.disable_bit_stuffing = 1;
        addMisc(buffers, VAEncMiscParameterTypeRateControl, &rate, sizeof(rate));
    }

    VAEncMiscParameterFrameRate frame_rate = {};
    frame_rate.framerate =
            stream_.fps_den == 1 ? stream_.fps_num : (stream_.fps_num | (stream_.fps_den << 16));
    addMisc(buffers, VAEncMiscParameterTypeFrameRate, &frame_rate, sizeof(frame_rate));
}

VABufferID VaEncoder::makePictureBuffer(VABufferID coded, const Position &position) const {
    VAEncPictureParameterBufferH264 picture = {};
    picture.CurrPic = makePicture(recon_[current_], position.frame_num, 0, position.poc);
    for (VAPictureH264 &reference : picture.ReferenceFrames) reference = makeInvalidPicture();
    if (!position.is_idr) {
        // The picture before this one, made into the other reconstructed surface.
        uint32_t reference_num = (position.frame_num + kMaxFrameNum - 1) % kMaxFrameNum;
        picture.ReferenceFrames[0] =
                makePicture(recon_[current_ ^ 1], reference_num,
                            VA_PICTURE_H264_SHORT_TERM_REFERENCE, position.poc - kPocStep);
    }
    picture.coded_buf = coded;
    picture.frame_num = static_cast<uint16_t>(position.frame_num);
    picture.pic_init_qp = stream_.init_qp;
    picture.pic_fields.bits.idr_pic_flag = position.is_idr;
    picture.pic_fields.bits.reference_pic_flag = 1;
    picture.pic_fields.bits.entropy_coding_mode_flag = stream_.profile.is_cabac;
    picture.pic_fields.bits.transform_8x8_mode_flag = stream_.profile.is_transform_8x8;
    picture.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    return makeBuffer(VAEncPictureParameterBufferType, sizeof(picture), &picture);
}

VABufferID VaEncoder::makeSliceBuffer(const Position &position) {
    VAEncSliceParameterBufferH264 slice = {};
    slice.macroblock_address = 0;
    slice.num_macroblocks = stream_.coded_width / 16 * (stream_.coded_height / 16);
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = position.is_idr ? kSliceTypeI : kSliceTypeP;
    slice.idr_pic_id = static_cast<uint16_t>(position.idr_pic_id);
    slice.pic_order_cnt_lsb = static_cast<uint16_t>(position.poc % kMaxPocLsb);
    for (VAPictureH264 &reference : slice.RefPicList0) reference = makeInvalidPicture();
    for (VAPictureH264 &reference : slice.RefPicList1) reference = makeInvalidPicture();
    if (!position.is_idr) {
        uint32_t reference_num = (position.frame_num + kMaxFrameNum - 1) % kMaxFrameNum;
        slice.RefPicList0[0] =
                makePicture(recon_[current_ ^ 1], reference_num,
                            VA_PICTURE_H264_SHORT_TERM_REFERENCE, position.poc - kPocStep);
    }
    return makeBuffer(VAEncSliceParameterBufferType, sizeof(slice), &slice);
}

bool VaEncoder::encodeFrame(VASurfaceID input, VABufferID coded, const Position &position) {
    VADisplay display = device_->display();
    std::vector<VABufferID> buffers;
    if (position.is_idr || is_rate_changed_)
        addSequenceBuffers(&buffers, has_started_ && is_rate_changed_);
    if (position.is_idr) {
        addPackedHeader(&buffers, VAEncPackedHeaderSequence, sps_, countBits(sps_));
        addPackedHeader(&buffers, VAEncPackedHeaderPicture, pps_, countBits(pps_));
    }
    buffers.push_back(makePictureBuffer(coded, position));
    // Mesa takes the type, the frame number and the references of the slice from here, and writes no
    // header at all without it.
    if (selection_.packed_headers & VA_ENC_PACKED_HEADER_SLICE) {
        H264SliceHeader header = buildH264SliceHeader(
                stream_, {position.is_idr, position.frame_num,
                          static_cast<uint32_t>(position.poc) % kMaxPocLsb, position.idr_pic_id});
        addPackedHeader(&buffers, VAEncPackedHeaderSlice, header.bytes, header.bit_length);
    }
    buffers.push_back(makeSliceBuffer(position));

    bool is_made = std::none_of(buffers.begin(), buffers.end(),
                                [](VABufferID id) { return id == VA_INVALID_ID; });
    if (!is_made) {
        for (VABufferID id : buffers) {
            if (id != VA_INVALID_ID) vaDestroyBuffer(display, id);
        }
        return false;
    }
    // vaEndPicture takes the buffers; only the coded buffer is ours to reuse.
    return isOk(vaBeginPicture(display, context_id_, input), "vaBeginPicture") &&
           isOk(vaRenderPicture(display, context_id_, buffers.data(),
                                static_cast<int>(buffers.size())),
                "vaRenderPicture") &&
           isOk(vaEndPicture(display, context_id_), "vaEndPicture");
}

pc_vaenc_status VaEncoder::submit(const pc_vaenc_frame &frame, uint64_t timestamp,
                                  bool is_force_idr) {
    if (!isFrameValid(frame)) return PC_VAENC_ERROR;
    if (pending_.size() >= kDepth) return PC_VAENC_AGAIN;

    uint32_t slot = next_slot_ % kDepth;
    VASurfaceID imported = VA_INVALID_SURFACE;
    if (!importFrame(frame, &imported)) return PC_VAENC_ERROR;
    VASurfaceID input = isDirect(frame) ? imported : converted_[slot];
    Position position = nextPosition(is_force_idr);
    bool is_encoded = (input == imported || convertFrame(frame, imported, input)) &&
                      encodeFrame(input, coded_[slot], position);
    if (!is_encoded) {
        vaDestroySurfaces(device_->display(), &imported, 1);
        return PC_VAENC_ERROR;
    }

    has_started_ = true;
    is_rate_changed_ = false;
    frame_num_ = position.is_idr ? 1 : (frame_num_ + 1) % kMaxFrameNum;
    frames_since_idr_ = position.is_idr ? 1 : frames_since_idr_ + 1;
    idr_pic_id_ = position.is_idr ? (idr_pic_id_ + 1) & 0xffff : idr_pic_id_;
    current_ ^= 1;
    next_slot_++;
    pending_.push_back({frame.id, timestamp, position.is_idr, input, imported, coded_[slot]});
    return PC_VAENC_OK;
}

bool VaEncoder::readCoded(VABufferID coded) {
    VADisplay display = device_->display();
    VACodedBufferSegment *segment = nullptr;
    if (!isOk(vaMapBuffer(display, coded, reinterpret_cast<void **>(&segment)), "vaMapBuffer")) {
        return false;
    }
    packet_.clear();
    for (; segment; segment = static_cast<VACodedBufferSegment *>(segment->next)) {
        const uint8_t *data = static_cast<const uint8_t *>(segment->buf);
        packet_.insert(packet_.end(), data, data + segment->size);
    }
    vaUnmapBuffer(display, coded);
    return !packet_.empty();
}

void VaEncoder::finish(const InFlight &item) {
    VASurfaceID imported = item.imported;
    vaDestroySurfaces(device_->display(), &imported, 1);
    if (callbacks_.release) callbacks_.release(callbacks_.ctx, item.id);
}

pc_vaenc_status VaEncoder::nextPacket(pc_vaenc_packet *packet) {
    *packet = {};
    if (pending_.empty()) return PC_VAENC_OK;
    InFlight item = pending_.front();
    pending_.pop_front();
    bool is_read = isOk(vaSyncSurface(device_->display(), item.input), "vaSyncSurface") &&
                   readCoded(item.coded);
    finish(item);
    if (!is_read) return PC_VAENC_ERROR;

    // Drivers write headers of their own from ours: radeonsi turns the 8x8 transform off in the PPS
    // when the engine has none. What a player needs is what is in the stream.
    const size_t headers = item.is_key ? countHeaderBytes(packet_) : 0;
    if (headers > 0) csd_.assign(packet_.begin(), packet_.begin() + static_cast<ptrdiff_t>(headers));

    packet->data = packet_.data();
    packet->size = packet_.size();
    packet->timestamp = item.timestamp;
    packet->is_key = item.is_key;
    packet->csd = csd_.data();
    packet->csd_size = csd_.size();
    return PC_VAENC_OK;
}

pc_vaenc_status VaEncoder::setBitrate(uint32_t bitrate) {
    if (bitrate == 0) return PC_VAENC_ERROR;
    bitrate_ = bitrate;
    is_rate_changed_ = config_.rate_mode != PC_VAENC_CQP;
    return PC_VAENC_OK;
}

pc_vaenc_status VaEncoder::flush() {
    for (const InFlight &item : pending_) {
        if (!isOk(vaSyncSurface(device_->display(), item.input), "vaSyncSurface"))
            return PC_VAENC_ERROR;
    }
    return PC_VAENC_OK;
}

void VaEncoder::getCsd(const uint8_t **data, size_t *size) const {
    *data = csd_.data();
    *size = csd_.size();
}

}  // namespace pcvaenc
