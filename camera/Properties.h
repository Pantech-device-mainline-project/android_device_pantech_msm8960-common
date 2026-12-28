/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>

#include <string>
#include <vector>

#include "Image.h"

/* What a sensor sends, and which part of its pixels that is */
struct Mode {
    int width, height;
    Rect area;
};

struct Sensor {
    /* The first word of the name of the entity */
    std::string name;
    /* The CSIPHY that it is at */
    int port;
    int facing;
    int orientation;

    /* All of the pixels */
    int width, height;
    /* In mm, of all of the pixels */
    float physicalWidth, physicalHeight;
    float focalLength;
    float aperture;

    /* The smaller ones first */
    std::vector<Mode> modes;
    /* The one for photos, one picture after the other. Without a width if there is none */
    Mode still;
    /* All of the pixels as they are, 10 bits of each */
    Mode raw;

    /* Exposure, white balance and focus by hand */
    bool manual;
    bool flash;
};

/* In 100 us */
constexpr int kExposureMin = 2, kExposureMax = 2500;
constexpr int kIsos[] = {50,  64,  80,  100, 125, 160, 200,  250,
                         320, 400, 500, 640, 800, 1000, 1250, 1600};
constexpr int kLensMax = 1023;
/*
 * The positions of the lens at infinity and at the nearest focus are not
 * calibrated, this only goes from far to near.
 */
constexpr int kLensFar = 300, kLensNear = 1000;
constexpr float kDioptersMax = 10.0f;
constexpr int64_t kFrameDuration = 33333333;
/* Of the pictures that are larger than the ones of the preview */
constexpr int64_t kStillDuration = 700000000;
constexpr int64_t kFrameDurationMax = 1000000000;
constexpr int kJpegMaxSize = 13 * 1024 * 1024;

/* The ones that there may be on the boards of this platform */
const std::vector<Sensor>& sensors();

using android::hardware::camera::common::V1_0::helper::CameraMetadata;

CameraMetadata staticProperties(const Sensor& sensor);
CameraMetadata defaultSettings(const Sensor& sensor, int type);
bool supported(const Sensor& sensor, int format, int width, int height);
/* What the noise is made of, of red, green and blue at ISO 100 */
extern const double kNoiseShot[3];
constexpr double kNoiseRead = 2e-6;
/* Whether that only comes from the mode for photos */
bool isStill(const Sensor& sensor, int width, int height);
