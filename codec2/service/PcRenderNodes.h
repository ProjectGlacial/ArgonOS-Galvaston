/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include <functional>
#include <optional>
#include <string>

namespace android::pc {

/* What a driver says about the work a component asks of it. A size it does not give is 0. */
struct PcNodeCaps {
    uint32_t minWidth = 0;
    uint32_t minHeight = 0;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    // Decoders only: the driver also decodes the codec's 10-bit 4:2:0 profile (HEVC Main 10) into P010.
    bool isMain10 = false;
    // Encoders only: a real VBR, and RGBA or BGRA frames converted on the GPU.
    bool isVbr = false;
    bool isRgbaInput = false;
};

struct PcRenderNode {
    std::string path;
    // What its driver says about the codec it was found for.
    PcNodeCaps caps;
};

// Nothing for a missing node, a driver without VA-API and one that does not do the work.
using PcNodeProbe = std::function<std::optional<PcNodeCaps>(const char *node)>;

// The kernel driver of a render node ("i915", "xe", "amdgpu"), or an empty string when sysfs does not say.
std::string readDriverName(const char *node);

// Intel's `xe` driver (Lunar Lake and later) has no way yet to give the video engine a buffer it can
// write: the decoders stay off it unless persist.vendor.pc.hwvideo.xe is 1 (#160).
bool isHwDecodeHeldBack(const char *node);

/*
 * The render node of the GPU that drives the panel (vendor.pc.gpu.render_node, set by pc-gpu-power.sh) when
 * the probe accepts it, so the component and gralloc use the same GPU (#398). Otherwise the first of
 * /dev/dri/renderD128..135 the probe accepts, or nothing.
 */
std::optional<PcRenderNode> findRenderNode(const PcNodeProbe &probe);

}  // namespace android::pc
