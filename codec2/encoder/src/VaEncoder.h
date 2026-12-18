/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

// The H.264 encoder: libva calls, in order, for the frames the C interface hands over.
#pragma once

#include <stdint.h>
#include <va/va.h>

#include <algorithm>
#include <deque>
#include <iterator>
#include <memory>
#include <vector>

#include "H264Headers.h"
#include "VaDevice.h"
#include "pc_vaenc.h"

namespace pcvaenc {

class VaEncoder {
public:
    // NULL when the driver cannot do what the config asks.
    static std::unique_ptr<VaEncoder> create(std::unique_ptr<VaDevice> device,
                                             const pc_vaenc_config &config,
                                             const pc_vaenc_callbacks &callbacks);
    ~VaEncoder();

    VaEncoder(const VaEncoder &) = delete;
    VaEncoder &operator=(const VaEncoder &) = delete;

    pc_vaenc_status submit(const pc_vaenc_frame &frame, uint64_t timestamp, bool is_force_idr);
    pc_vaenc_status nextPacket(pc_vaenc_packet *packet);
    pc_vaenc_status setBitrate(uint32_t bitrate);
    pc_vaenc_status flush();
    void getCsd(const uint8_t **data, size_t *size) const;

private:
    // How many frames can be in the hardware at once.
    static constexpr uint32_t kDepth = 4;

    struct InFlight {
        uint64_t id;
        uint64_t timestamp;
        bool is_key;
        // What the encoder reads: the caller's dmabuf as a surface, or the conversion of it.
        VASurfaceID input;
        // The surface made from the caller's dmabuf; destroyed when the frame is done.
        VASurfaceID imported;
        VABufferID coded;
    };

    // Which of the frames of a sequence this one is.
    struct Position {
        bool is_idr;
        uint32_t frame_num;
        int32_t poc;
        uint32_t idr_pic_id;
    };

    VaEncoder(std::unique_ptr<VaDevice> device, const pc_vaenc_config &config,
              const pc_vaenc_callbacks &callbacks)
        : device_(std::move(device)), config_(config), callbacks_(callbacks) {
        std::fill(std::begin(converted_), std::end(converted_), VA_INVALID_SURFACE);
        std::fill(std::begin(coded_), std::end(coded_), VA_INVALID_ID);
    }

    bool setUp();
    bool setUpEncoder();
    bool setUpVideoProcessing();
    bool createInternalSurface(uint32_t usage, VASurfaceID *out);
    void tearDown();

    bool isFrameValid(const pc_vaenc_frame &frame) const;
    bool isDirect(const pc_vaenc_frame &frame) const;
    bool importFrame(const pc_vaenc_frame &frame, VASurfaceID *out);
    bool convertFrame(const pc_vaenc_frame &frame, VASurfaceID source, VASurfaceID target);

    Position nextPosition(bool is_force_idr) const;
    bool encodeFrame(VASurfaceID input, VABufferID coded, const Position &position);
    VABufferID makeBuffer(VABufferType type, size_t size, const void *data) const;
    void addMisc(std::vector<VABufferID> *buffers, VAEncMiscParameterType type, const void *payload,
                 size_t size);
    void addPackedHeader(std::vector<VABufferID> *buffers, VAEncPackedHeaderType type,
                         const std::vector<uint8_t> &nal, uint32_t bit_length);
    void addSequenceBuffers(std::vector<VABufferID> *buffers, bool is_reset);
    VABufferID makePictureBuffer(VABufferID coded, const Position &position) const;
    VABufferID makeSliceBuffer(const Position &position);

    bool readCoded(VABufferID coded);
    void finish(const InFlight &item);
    uint32_t getVaBitrate() const;

    std::unique_ptr<VaDevice> device_;
    pc_vaenc_config config_;
    pc_vaenc_callbacks callbacks_;
    H264Selection selection_ = {};
    H264Stream stream_ = {};

    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    std::vector<uint8_t> csd_;

    VAConfigID config_id_ = VA_INVALID_ID;
    VAContextID context_id_ = VA_INVALID_ID;
    VAConfigID vpp_config_id_ = VA_INVALID_ID;
    VAContextID vpp_context_id_ = VA_INVALID_ID;
    // Whether the driver imports dmabufs as DRM_PRIME_2. i965 (Intel before Broadwell) only has
    // the older DRM_PRIME, with the layout in VASurfaceAttribExternalBuffers.
    bool is_prime_2_ = true;

    // Reconstructed pictures: the one being made, and the one it refers to.
    VASurfaceID recon_[2] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    // NV12 targets of the conversion, one for each slot.
    VASurfaceID converted_[kDepth];
    VABufferID coded_[kDepth];

    std::deque<InFlight> pending_;
    std::vector<uint8_t> packet_;
    uint32_t next_slot_ = 0;

    // Where the sequence is. recon_[current_] is the next picture to be made.
    bool has_started_ = false;
    uint32_t frames_since_idr_ = 0;
    uint32_t frame_num_ = 0;
    uint32_t idr_pic_id_ = 0;
    uint32_t current_ = 0;
    bool is_rate_changed_ = true;
    uint32_t bitrate_ = 0;
};

}  // namespace pcvaenc
