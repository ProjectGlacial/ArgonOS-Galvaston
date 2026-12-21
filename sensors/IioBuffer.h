/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <android-base/unique_fd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace aidl::android::hardware::sensors {

/** Where one channel sits in a scan of an IIO buffer, from scan_elements/<channel>_{index,type}. */
struct ScanElement {
    std::string name;  // e.g. in_accel_x
    int index = 0;
    bool bigEndian = false;
    bool isSigned = false;
    unsigned bits = 0;
    unsigned storageBytes = 0;
    unsigned repeat = 1;
    unsigned shift = 0;
    size_t offset = 0;
};

/** A scan element's type, written "le:s32/32>>0" (or with a repeat, "le:s16/16X2>>0"), if the text is one. */
std::optional<ScanElement> parseScanType(const std::string& name, int index, const std::string& type);

/**
 * Places the elements in a scan: by index, each aligned to its own storage size, as the IIO core lays
 * them out. Returns the size of a whole scan (aligned to the largest element), or 0 when there is none.
 */
size_t layOutScan(std::vector<ScanElement>& elements);

/** The element's value in the scan, sign-extended, shifted and masked as its type says. */
int64_t readScanElement(const ScanElement& element, const uint8_t* scan);

/**
 * Three channels of an IIO device read through its buffer (/dev/iio:deviceN) instead of their sysfs
 * files. A HID sensor hub answers every sysfs read with a report of its own, so the three axes read
 * one after the other came from three reports; every report the buffer gets holds all three.
 */
class IioBuffer {
  public:
    IioBuffer(std::string dir, std::array<std::string, 3> channels);
    ~IioBuffer();

    /** Turns the buffer on with the three channels; false (and the buffer left off) if it cannot. */
    bool start();
    void stop();

    /** The raw values of the newest scan the buffer got since the last call, if it got one. */
    std::optional<std::array<int64_t, 3>> readNewest();

  private:
    bool writeAttribute(const std::string& name, const std::string& value) const;
    bool readLayout();

    std::string mDir;
    std::array<std::string, 3> mChannels;
    std::array<ScanElement, 3> mElements;
    size_t mScanBytes = 0;
    std::vector<uint8_t> mData;
    ::android::base::unique_fd mFd;
};

}  // namespace aidl::android::hardware::sensors
