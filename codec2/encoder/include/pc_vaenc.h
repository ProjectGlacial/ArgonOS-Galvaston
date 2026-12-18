/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A small VA-API video encoder behind a C interface, for screen and camera recording.
 *
 * Same rules as pc_vadec.h: an encoder belongs to the thread that opened it (libva's display is not
 * shared between threads): every call, and every callback, happens on that thread.
 *
 * What it does: I and P frames only (no B frames, one reference), one slice per frame, no
 * lookahead, so a packet comes out for each frame that goes in, in the same order. Frames come in
 * as gralloc dmabufs and are used where they are, with no copy. When the frame is RGBA/BGRA, or its
 * size is not the encoder's size, the GPU converts it first (the driver's VA video processing),
 * still with no CPU.
 *
 * pc_vaenc_next_packet waits for the hardware to finish the frame it returns; nothing else blocks.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pc_vaenc;

enum pc_vaenc_codec {
    PC_VAENC_H264 = 0,
    /* Declared for the day it is written: caps say it is not supported and open returns NULL. */
    PC_VAENC_HEVC = 1,
};

enum pc_vaenc_rate_mode {
    PC_VAENC_CBR = 0,
    /* bitrate is the average the encoder aims for; the peak is half as much again. */
    PC_VAENC_VBR = 1,
    /* A fixed quantizer (pc_vaenc_config.qp); the bitrate is not used. */
    PC_VAENC_CQP = 2,
};

/* H.264 profiles. The stream is never of a higher one than asked for; BEST is the driver's highest. */
enum pc_vaenc_profile {
    PC_VAENC_PROFILE_BEST = 0,
    PC_VAENC_PROFILE_MAIN = 1,
    PC_VAENC_PROFILE_BASELINE = 2,
};

enum pc_vaenc_format {
    PC_VAENC_NV12 = 0,
    /* Bytes R G B A in memory (Android RGBA_8888). Needs caps.is_rgba_input. */
    PC_VAENC_RGBA = 1,
    /* Bytes B G R A in memory (Android BGRA_8888). Needs caps.is_rgba_input. */
    PC_VAENC_BGRA = 2,
};

enum pc_vaenc_status {
    PC_VAENC_OK = 0,
    /* Take the pending packets and call again with the same data. */
    PC_VAENC_AGAIN = 1,
    /* The stream, or the driver, cannot go on: close the encoder. */
    PC_VAENC_ERROR = 2,
};

struct pc_vaenc_caps {
    bool is_supported;
    /* The GPU converts RGBA and BGRA frames to NV12. */
    bool is_rgba_input;
    /* VBR is real; when false a VBR request runs as CBR. */
    bool is_vbr;
    /* The driver's low power (fixed function) encoder is the one in use. */
    bool is_low_power;
    uint32_t min_width;
    uint32_t min_height;
    uint32_t max_width;
    uint32_t max_height;
};

struct pc_vaenc_config {
    enum pc_vaenc_codec codec;
    /* What the picture shows; both even. */
    uint32_t width;
    uint32_t height;
    /* Bits per second. */
    uint32_t bitrate;
    enum pc_vaenc_rate_mode rate_mode;
    uint32_t fps_num;
    uint32_t fps_den;
    /* Frames between two IDR frames; 0 means only the first and the ones asked for. */
    uint32_t gop;
    /* CQP only: 1 to 51. */
    uint32_t qp;
    enum pc_vaenc_profile profile;
};

/*
 * A frame in one dmabuf. The encoder uses fd during pc_vaenc_submit only; the caller keeps it.
 * NV12: two planes (Y, then CbCr). RGBA and BGRA: one plane, offset[0] and stride[0] only.
 */
struct pc_vaenc_frame {
    int fd;
    uint64_t modifier;
    enum pc_vaenc_format format;
    uint32_t width;
    uint32_t height;
    uint32_t offset[2];
    uint32_t stride[2];
    /* The caller's name for the frame, given back in release. */
    uint64_t id;
};

struct pc_vaenc_callbacks {
    void *ctx;
    /* The encoder will not read the frame again: the caller can reuse the buffer. */
    void (*release)(void *ctx, uint64_t id);
};

struct pc_vaenc_packet {
    /* Annex B. NULL when no frame is in flight. Valid until the next call. */
    const uint8_t *data;
    size_t size;
    /* The timestamp the frame was submitted with. */
    uint64_t timestamp;
    bool is_key;
    /* SPS and PPS in Annex B, the same bytes as pc_vaenc_get_csd. Key frames carry them in data
     * too. */
    const uint8_t *csd;
    size_t csd_size;
    /* How many bytes of SPS and PPS data starts with: 0 when it has none. A driver may write more
     * than one pair, so this can be longer than csd_size, and csd need not be a prefix of data. */
    size_t headers_size;
};

/* What the driver of the render node can do for the codec. Opens and closes it. */
bool pc_vaenc_query(const char *render_node, enum pc_vaenc_codec codec, struct pc_vaenc_caps *caps);

/* NULL when the driver cannot encode the codec at that size and rate mode. */
struct pc_vaenc *pc_vaenc_open(const char *render_node, const struct pc_vaenc_config *config,
                               const struct pc_vaenc_callbacks *callbacks);

/* SPS and PPS in Annex B, known from open on. Valid until close. */
void pc_vaenc_get_csd(const struct pc_vaenc *enc, const uint8_t **data, size_t *size);

/* The frame is encoded as an IDR frame when it is the first, when gop says so or when is_force_idr.
 */
enum pc_vaenc_status pc_vaenc_submit(struct pc_vaenc *enc, const struct pc_vaenc_frame *frame,
                                     uint64_t timestamp, bool is_force_idr);

/* The oldest frame, in order. packet->data is NULL when nothing is in flight. */
enum pc_vaenc_status pc_vaenc_next_packet(struct pc_vaenc *enc, struct pc_vaenc_packet *packet);

/* Takes effect on the next frame submitted. */
enum pc_vaenc_status pc_vaenc_set_bitrate(struct pc_vaenc *enc, uint32_t bitrate);

/* Waits for every frame in flight; their packets are still taken with next_packet. */
enum pc_vaenc_status pc_vaenc_flush(struct pc_vaenc *enc);

/* Frames still in flight are dropped, and their release is called. */
void pc_vaenc_close(struct pc_vaenc *enc);

#ifdef __cplusplus
}
#endif
