/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "PcEncoder"
#include <log/log.h>

#include "PcEncoder.h"

#include <string.h>
#include <unistd.h>

#include <chrono>

#include <C2Debug.h>

namespace android::pc {

namespace {

using Clock = std::chrono::steady_clock;

// How long an output block may be waited for: the client holds a few and gives them back.
constexpr auto kBlockPatience = std::chrono::seconds(2);
constexpr useconds_t kRetrySleepUs = 1000;
// The producer's fence (the GPU that drew the frame) is signalled within a frame or two.
constexpr c2_nsecs_t kFenceTimeoutNs = 1000000000;

}  // namespace

PcEncoder::PcEncoder(const char *name, c2_node_id_t id,
                     const std::shared_ptr<PcEncoderInterface> &intf, std::string renderNode)
    : PcComponentBase(std::make_shared<SimpleInterface<PcEncoderInterface>>(name, id, intf),
                      C2BlockPool::BASIC_LINEAR),
      mIntf(intf),
      mRenderNode(std::move(renderNode)) {}

PcEncoder::~PcEncoder() {
    // release() closes the library on the worker thread; this is only for a component dropped without it.
    closeEncoder();
}

// ---------------------------------------------------------------------------------------------
// Worker thread: life cycle.

c2_status_t PcEncoder::onInit() {
    return ensureOpen(mIntf->readConfig());
}

c2_status_t PcEncoder::onStop() {
    closeEncoder();
    mPool.reset();
    mIsFailed = false;
    return C2_OK;
}

void PcEncoder::onReset() {
    (void)onStop();
}

void PcEncoder::onRelease() {
    (void)onStop();
}

c2_status_t PcEncoder::onFlush_sm() {
    // The base class has already given every queued and pending work back.
    mIsFailed = false;
    discardInFlight();
    // The packets just dropped were the references of the next ones.
    mIsIdrNext = true;
    return C2_OK;
}

c2_status_t PcEncoder::ensureOpen(const PcEncoderConfig &config) {
    if (mEnc != nullptr) return C2_OK;
    pc_vaenc_config open = {};
    open.codec = PC_VAENC_H264;
    open.width = config.width;
    open.height = config.height;
    open.bitrate = config.bitrate;
    open.rate_mode = config.rateMode;
    open.fps_num = config.fpsNum;
    open.fps_den = config.fpsDen;
    open.gop = config.syncFrames;
    open.profile = config.profile;
    pc_vaenc_callbacks callbacks = {.ctx = this, .release = &releaseThunk};
    mEnc = pc_vaenc_open(mRenderNode.c_str(), &open, &callbacks);
    if (mEnc == nullptr) {
        ALOGE("%s does not open an H.264 encoder for %ux%u", mRenderNode.c_str(), config.width,
              config.height);
        return C2_CORRUPTED;
    }
    mOpened = config;
    mBitrate = config.bitrate;
    mIsCsdSent = false;
    mIsIdrNext = true;
    return C2_OK;
}

bool PcEncoder::isReopenNeeded(const PcEncoderConfig &config) const {
    // What the library takes at open and not later. The frame rate has no field of its own: it is
    // only the sync interval in frames that follows it. The next frame is an IDR frame anyway.
    return mEnc != nullptr && (config.width != mOpened.width || config.height != mOpened.height ||
                               config.rateMode != mOpened.rateMode ||
                               config.profile != mOpened.profile ||
                               config.syncFrames != mOpened.syncFrames);
}

void PcEncoder::applyBitrate(const PcEncoderConfig &config) {
    if (mEnc == nullptr || config.bitrate == mBitrate) return;
    if (pc_vaenc_set_bitrate(mEnc, config.bitrate) != PC_VAENC_OK) {
        ALOGW("the encoder does not take the bitrate %u", config.bitrate);
        return;
    }
    mBitrate = config.bitrate;
}

void PcEncoder::closeEncoder() {
    if (mEnc != nullptr) {
        pc_vaenc_close(mEnc);  // gives back every frame through the release callback
        mEnc = nullptr;
    }
    mHeld.clear();
    mFrames.clear();
    mIsCsdSent = false;
    mIsIdrNext = true;
}

// What is in the hardware when a flush comes is thrown away: nobody waits for it.
void PcEncoder::discardInFlight() {
    if (mEnc == nullptr) return;
    if (pc_vaenc_flush(mEnc) != PC_VAENC_OK) return closeEncoder();
    for (;;) {
        pc_vaenc_packet packet = {};
        if (pc_vaenc_next_packet(mEnc, &packet) != PC_VAENC_OK) return closeEncoder();
        if (packet.data == nullptr) return;
    }
}

// ---------------------------------------------------------------------------------------------
// Worker thread: the library's callback.

void PcEncoder::releaseThunk(void *ctx, uint64_t id) {
    static_cast<PcEncoder *>(ctx)->releaseFrame(id);
}

// The encoder will not read the frame again: the framework's buffer may go back.
void PcEncoder::releaseFrame(uint64_t id) {
    auto held = mHeld.find(id);
    if (held == mHeld.end()) return;
    mFrames.putBack(held->second.frame);
    mHeld.erase(held);
}

// ---------------------------------------------------------------------------------------------
// Worker thread: one work.

void PcEncoder::process(const std::unique_ptr<C2Work> &work, const std::shared_ptr<C2BlockPool> &) {
    mCurrent = &work;
    mIsCurrentDone = false;
    mWorkEpoch = mInterruptEpoch.load();
    processCurrent(work);
    mCurrent = nullptr;
}

void PcEncoder::processCurrent(const std::unique_ptr<C2Work> &work) {
    work->result = C2_OK;
    work->workletsProcessed = 0u;
    work->worklets.front()->output.flags = work->input.flags;
    if (mIsFailed) return failWork(work, C2_CORRUPTED);

    const PcEncoderConfig config = mIntf->readConfig();
    if (isReopenNeeded(config)) closeEncoder();
    c2_status_t err = ensureOpen(config);
    if (err == C2_OK) err = ensurePool();
    if (err != C2_OK) return endFailed(work, C2_CORRUPTED);
    mIsPrependHeader = config.isPrependHeader;
    applyBitrate(config);

    const bool isEos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0;
    const bool isDropped = (work->input.flags & C2FrameData::FLAG_DROP_FRAME) != 0;
    // The framework queues an empty work at the start, and the end of a stream has no frame either; a
    // dropped frame (a surface that thins its frames) has nothing to encode.
    if (work->input.buffers.empty() || isDropped) {
        if (isEos && !flushPackets()) return endFailed(work, C2_CORRUPTED);
        return fillEmptyWork(work);
    }

    err = submitFrame(work, config);
    if (err != C2_OK) return endFailed(work, err);
    if (!takePackets() || (isEos && !flushPackets())) return endFailed(work, C2_CORRUPTED);
    // Not done means the library holds the frame: the work waits in the base class's pending list.
    if (!mIsCurrentDone && isEos) fillEmptyWork(work);
}

// The csd goes with the first frame and not before: what the driver writes in the stream may differ
// from what it was given, and only a key frame tells.
std::shared_ptr<C2StreamInitDataInfo::output> PcEncoder::takeCsd(const pc_vaenc_packet &packet) {
    if (mIsCsdSent || packet.csd == nullptr || packet.csd_size == 0) return nullptr;
    std::shared_ptr<C2StreamInitDataInfo::output> csd =
            C2StreamInitDataInfo::output::AllocShared(packet.csd_size, 0u);
    if (!csd) {
        ALOGE("no memory for the csd");
        return nullptr;
    }
    memcpy(csd->m.value, packet.csd, packet.csd_size);
    mIsCsdSent = true;
    return csd;
}

c2_status_t PcEncoder::submitFrame(const std::unique_ptr<C2Work> &work,
                                   const PcEncoderConfig &config) {
    const std::shared_ptr<C2Buffer> &buffer = work->input.buffers[0];
    if (buffer->data().type() != C2BufferData::GRAPHIC) return C2_BAD_VALUE;
    const std::vector<C2ConstGraphicBlock> blocks = buffer->data().graphicBlocks();
    if (blocks.empty()) return C2_BAD_VALUE;

    // The producer may still be drawing: the engine must not read before it is done.
    C2Fence fence = blocks.front().fence();
    if (fence.wait(kFenceTimeoutNs) != C2_OK) {
        ALOGE("the input frame is not ready");
        return C2_TIMED_OUT;
    }

    InputFrame *frame = mFrames.acquire(blocks.front(), mIntf->isRgbaInput());
    if (frame == nullptr) return C2_BAD_VALUE;
    const uint64_t id = ++mLastFrameId;
    pc_vaenc_frame layout = frame->layout;
    layout.id = id;
    mHeld[id] = {buffer, frame};

    const bool isIdr = decideIdr(config);
    const uint64_t index = work->input.ordinal.frameIndex.peeku();
    if (submitToLibrary(layout, index, isIdr) != PC_VAENC_OK) {
        // The library never took it, so it will not give it back.
        releaseFrame(id);
        return C2_CORRUPTED;
    }
    mIsIdrNext = false;
    return C2_OK;
}

// The frame number rides the library's timestamp, so a packet finds its work. The library holds as
// many frames as it can (AGAIN): the packets are taken, and the same frame is offered once more.
pc_vaenc_status PcEncoder::submitToLibrary(const pc_vaenc_frame &layout, uint64_t index,
                                           bool isIdr) {
    pc_vaenc_status status = pc_vaenc_submit(mEnc, &layout, index, isIdr);
    if (status != PC_VAENC_AGAIN) return status;
    if (!takePackets()) return PC_VAENC_ERROR;
    return pc_vaenc_submit(mEnc, &layout, index, isIdr);
}

// The library makes the first frame and the periodic ones IDR frames by itself (gop); this is the
// rest: after a flush or a lost packet, and when the framework asks.
bool PcEncoder::decideIdr(const PcEncoderConfig &config) {
    if (config.isSyncRequested) clearSyncRequest();
    return mIsIdrNext || config.isSyncRequested;
}

void PcEncoder::clearSyncRequest() {
    C2StreamRequestSyncFrameTuning::output clearSync(0u, C2_FALSE);
    std::vector<std::unique_ptr<C2SettingResult>> failures;
    mIntf->config({&clearSync}, C2_MAY_BLOCK, &failures);
}

// A refused frame (a format the encoder cannot read, a producer that is late) is an error of the
// work; a library that fails is closed, and the next works fail until a flush or a stop.
void PcEncoder::endFailed(const std::unique_ptr<C2Work> &work, c2_status_t status) {
    failWork(work, status);
    mIsCurrentDone = true;
    if (status != C2_CORRUPTED) return;
    ALOGE("encoding failed, closing the encoder");
    mIsFailed = true;
    closeEncoder();
}

c2_status_t PcEncoder::drain(uint32_t drainMode, const std::shared_ptr<C2BlockPool> &) {
    if (drainMode == NO_DRAIN) return C2_OK;
    if (drainMode == DRAIN_CHAIN) return C2_OMITTED;
    if (mEnc == nullptr) return C2_OK;
    c2_status_t err = ensurePool();
    if (err != C2_OK) return err;
    if (flushPackets()) return C2_OK;
    mIsFailed = true;
    closeEncoder();
    return C2_CORRUPTED;
}

// ---------------------------------------------------------------------------------------------
// Worker thread: packets.

// Every packet that is ready: next_packet waits for the engine to finish the frame it returns.
bool PcEncoder::takePackets() {
    for (;;) {
        pc_vaenc_packet packet = {};
        if (pc_vaenc_next_packet(mEnc, &packet) != PC_VAENC_OK) return false;
        if (packet.data == nullptr) return true;
        const c2_status_t err = deliver(packet);
        if (err == C2_OK) continue;
        // The stream goes on, but the next frame cannot lean on the one that was lost.
        mIsIdrNext = true;
        auto fillWork = [err](const std::unique_ptr<C2Work> &work) { failWork(work, err); };
        completeWork(packet.timestamp, fillWork);
    }
}

// Waits for the engine to finish every frame in flight, then takes their packets.
bool PcEncoder::flushPackets() {
    if (mEnc == nullptr) return true;
    return pc_vaenc_flush(mEnc) == PC_VAENC_OK && takePackets();
}

// The only copy: the coded bytes into the framework's block. Without the request for the headers,
// the SPS and PPS the library puts before an IDR frame are left out (the csd has them).
c2_status_t PcEncoder::deliver(const pc_vaenc_packet &packet) {
    const size_t skip = packet.is_key && !mIsPrependHeader
                                ? packet.headers_size
                                : 0;
    const size_t size = skip < packet.size ? packet.size - skip : packet.size;
    const uint8_t *data = skip < packet.size ? packet.data + skip : packet.data;

    std::shared_ptr<C2LinearBlock> block;
    c2_status_t err = fetchBlock(static_cast<uint32_t>(size), &block);
    if (err != C2_OK) return err;
    C2WriteView view = block->map().get();
    if (view.error() != C2_OK) return view.error();
    memcpy(view.base(), data, size);

    std::shared_ptr<C2Buffer> buffer = createLinearBuffer(block, 0, size);
    if (packet.is_key) {
        buffer->setInfo(std::make_shared<C2StreamPictureTypeMaskInfo::output>(
                0u, C2Config::SYNC_FRAME));
    }
    std::shared_ptr<C2StreamInitDataInfo::output> csd = takeCsd(packet);
    auto fillWork = [buffer, csd](const std::unique_ptr<C2Work> &work) {
        C2FrameData &out = work->worklets.front()->output;
        if (csd != nullptr) out.configUpdate.push_back(C2Param::Copy(*csd));
        out.flags = static_cast<C2FrameData::flags_t>(work->input.flags &
                                                      C2FrameData::FLAG_END_OF_STREAM);
        out.buffers.clear();
        out.buffers.push_back(buffer);
        out.ordinal = work->input.ordinal;
        work->workletsProcessed = 1u;
        work->result = C2_OK;
    };
    completeWork(packet.timestamp, fillWork);
    return C2_OK;
}

// The pool is asked without blocking, so a flush or a stop is not kept waiting for a client that
// has not given its output buffers back.
c2_status_t PcEncoder::fetchBlock(uint32_t size, std::shared_ptr<C2LinearBlock> *block) {
    const C2MemoryUsage usage(C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE);
    const Clock::time_point deadline = Clock::now() + kBlockPatience;
    for (;;) {
        const c2_status_t err = mPool->fetchLinearBlock(size, usage, block);
        if (err == C2_OK || !isTransient(err)) return err;
        // A flush or a stop wants the thread: the work goes back as one that was not done.
        if (mInterruptEpoch.load() != mWorkEpoch) return C2_NOT_FOUND;
        if (Clock::now() > deadline) return C2_TIMED_OUT;
        usleep(kRetrySleepUs);
    }
}

// The packet's number is the work's frame index: the current work is filled in place, any other is
// in the base class's pending list.
void PcEncoder::completeWork(uint64_t index, const FillWork &fillWork) {
    if (mCurrent != nullptr && (*mCurrent)->input.ordinal.frameIndex.peeku() == index) {
        fillWork(*mCurrent);
        mIsCurrentDone = true;
        return;
    }
    finish(index, fillWork);
}

}  // namespace android::pc
