/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* What the parts of QCamera3HardwareInterface share */
#pragma once

#include <CameraMetadata.h>
#include <linux/v4l2-controls.h>
#include <linux/videodev2.h>
#include <time.h>

#include <algorithm>
#include <utility>
#include <vector>

#include "cam_types.h"

using android::hardware::camera::common::V1_0::helper::CameraMetadata;

constexpr size_t kMaxRequests = 4;
/* The first start loads the firmware, and an exposure can be 0.25 s */
constexpr int kFrameTimeoutMs = 2500;
/* From a setting to the first picture that has all of it */
constexpr uint32_t kExposureLatency = 6;
constexpr uint32_t kWhiteBalanceLatency = 6;
constexpr uint32_t kLensLatency = 3;
constexpr uint32_t kLampLatency = 25;
/* A picture that was sent before a change can still be on its way */
constexpr int64_t kStillMargin = 20000000;
/* After a raw picture by hand, how long the next one can take to come */
constexpr int64_t kRawHold = 400000000;
/*
 * The chip goes on taking single pictures, each for longer than 250 ms. What
 * is set in between these two times is for the one after.
 */
constexpr int64_t kShotBegun = 50000000;
constexpr int64_t kShotLate = 120000000;
constexpr int32_t kGainOne = 1024;
#ifndef V4L2_CID_CE1502_FOCUS_AREA
#define V4L2_CID_CE1502_FOCUS_AREA (V4L2_CID_USER_BASE + 0x1260)
#endif
/* The one of the driver for no area to focus on */
constexpr uint32_t kAreaAll = 1920;
#ifndef V4L2_CID_CE1502_BURST
#define V4L2_CID_CE1502_BURST (V4L2_CID_USER_BASE + 0x1261)
#endif
#ifndef V4L2_CID_CE1502_ISO_FINE
#define V4L2_CID_CE1502_ISO_FINE (V4L2_CID_USER_BASE + 0x1262)
#endif
/*
 * With this many pictures after the first one a burst is not slower than one by
 * one, as it takes a while to start. The framework has no more of them ready.
 */
constexpr size_t kBurstLeast = 2;
constexpr int64_t kBurstWait = 100000000;
/* So many have the exposure of the preview in any case, more are not for one photo */
constexpr unsigned int kBurstHeld = 10;
/* Then with that many in a row of another brightness it is another scene */
constexpr unsigned int kBurstChanged = 3;
/* An older one is from before a pause of the requests */
constexpr int64_t kBurstAge = 250000000;
/* How bright an area is made that the exposure is for, and the whole picture */
constexpr float kAreaBrightness = 110, kSceneBrightness = 103;
/* The pictures until one has the exposure that was set, when that is done in time */
constexpr unsigned int kHeldLatency = 5;
constexpr int64_t kHeldEarliest = 11000000;
/* Where the focus looks, with so much in between for the first and the second time */
constexpr int kScanFar = 260, kScanNear = 1000;
constexpr int kScanCoarse = 45, kScanFine = 12;
/* The lens is that far behind while it moves, measured with the one of the EF52S */
constexpr int kScanBehind = 4;
/* So many pictures after the lens was told to move it is there */
constexpr size_t kScanLatency = 3;
/* For rates below 30, this is what the chip has as the longest one */
constexpr int32_t kExposureLongest = 667;
/* The longest one that still gives 30 different pictures in a second */
constexpr int32_t kExposureSteady = 333;
/* For a photo it can be twice that, what the chip has as the longest one too */
constexpr int kStillSteps = 3;
/* The chip makes the exposure shorter instead of going below 100 */
constexpr int kIsoLowest = 3;
static_assert(kIsos[kIsoLowest] == 100);
/* For HDR, in thirds of a stop. More light has to come from the gain in the end */
constexpr int kHdrDarker = -6, kHdrBrighter = 6;
constexpr int kIsoHighest = 15;
static_assert(kIsos[kIsoHighest] == 1600);

template <typename T>
static inline T value(const CameraMetadata& metadata, uint32_t tag, T fallback) {
    camera_metadata_ro_entry entry = metadata.find(tag);

    return entry.count ? *reinterpret_cast<const T*>(entry.data.u8) : fallback;
}

template <typename T>
static inline void put(CameraMetadata* metadata, uint32_t tag, T data) {
    metadata->update(tag, &data, 1);
}

static inline bool modeIsOff(const CameraMetadata& settings) {
    return value<uint8_t>(settings, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO) ==
           ANDROID_CONTROL_MODE_OFF;
}

static inline v4l2_ext_control control(uint32_t id, int32_t data) {
    v4l2_ext_control result = {};

    result.id = id;
    result.value = data;

    return result;
}

static inline bool exposureIsOff(const CameraMetadata& settings) {
    return modeIsOff(settings) ||
           value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON) ==
                   ANDROID_CONTROL_AE_MODE_OFF;
}

static inline int64_t monotonic() {
    timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000LL + now.tv_nsec;
}

static inline bool isPhoto(const CameraMetadata& settings) {
    return value<uint8_t>(settings, ANDROID_CONTROL_CAPTURE_INTENT, 0) ==
           ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
}

static inline uint8_t whiteBalanceMode(const CameraMetadata& settings) {
    if (modeIsOff(settings)) return ANDROID_CONTROL_AWB_MODE_OFF;
    return value<uint8_t>(settings, ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
}

static inline uint8_t focusMode(const CameraMetadata& settings) {
    if (modeIsOff(settings)) return ANDROID_CONTROL_AF_MODE_OFF;
    return value<uint8_t>(settings, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
}

/* Whether the values are not the ones of the last time, they are after it */
static inline bool replace(std::vector<std::pair<uint32_t, int32_t>>* applied,
                           const std::vector<v4l2_ext_control>& controls) {
    bool changed = false;

    for (const auto& control : controls) {
        auto known = std::find_if(applied->begin(), applied->end(),
                                  [&](const auto& pair) { return pair.first == control.id; });
        if (known == applied->end()) {
            applied->push_back({control.id, control.value});
            changed = true;
        } else if (known->second != control.value) {
            known->second = control.value;
            changed = true;
        }
    }

    return changed;
}

static inline bool isContinuous(uint8_t mode) {
    return mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
           mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
}

static inline bool isScanning(uint8_t state) {
    return state == ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN ||
           state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
}
