/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "PcRenderNodes.h"

#include <cutils/properties.h>

#include <fstream>

namespace android::pc {

namespace {

constexpr int kFirstRenderMinor = 128;
constexpr int kLastRenderMinor = 135;
constexpr char kDriverKey[] = "DRIVER=";
constexpr char kXeDriver[] = "xe";
constexpr char kXeSwitch[] = "persist.vendor.pc.hwvideo.xe";
constexpr char kPanelNodeProp[] = "vendor.pc.gpu.render_node";

}  // namespace

std::string readDriverName(const char *node) {
    const std::string name = std::string(node).substr(std::string(node).rfind('/') + 1);
    std::ifstream uevent("/sys/class/drm/" + name + "/device/uevent");
    std::string line;
    while (std::getline(uevent, line)) {
        if (line.starts_with(kDriverKey)) return line.substr(sizeof(kDriverKey) - 1);
    }
    return "";
}

bool isHwDecodeHeldBack(const char *node) {
    return readDriverName(node) == kXeDriver && !property_get_bool(kXeSwitch, false);
}

std::optional<PcRenderNode> findRenderNode(const PcNodeProbe &probe) {
    char panelNode[PROPERTY_VALUE_MAX] = {};
    if (property_get(kPanelNodeProp, panelNode, "") > 0) {
        std::optional<PcNodeCaps> caps = probe(panelNode);
        if (caps) return PcRenderNode{panelNode, *caps};
    }
    for (int minor = kFirstRenderMinor; minor <= kLastRenderMinor; minor++) {
        const std::string node = "/dev/dri/renderD" + std::to_string(minor);
        std::optional<PcNodeCaps> caps = probe(node.c_str());
        if (caps) return PcRenderNode{node, *caps};
    }
    return std::nullopt;
}

}  // namespace android::pc
