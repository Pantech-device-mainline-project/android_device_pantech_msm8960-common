/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <linux/videodev2.h>
#include <stdint.h>
#include <system/graphics.h>

#include <string>
#include <vector>

struct cam_rect_t {
    int left, top, width, height;
};

/* What the chip makes of the light. An app that has its own gets that in place of these */
struct cam_colour_t {
    /* Pairs of the linear light and what comes of it. Empty if that is not known */
    std::vector<float> tone;
    /* From the colours of the sensor after the white balance */
    float matrix[9];
};

/* What a sensor sends, and which part of its pixels that is */
struct cam_mode_t {
    int width, height;
    cam_rect_t area;
};

/* Raw pictures. The black level is 0 for all of them */
struct cam_raw_t {
    /* Without a width if there are none */
    cam_mode_t mode;
    /* The one of the media bus, and the one of V4L2 */
    uint32_t code, format;
    uint8_t arrangement;
    bool shaded;
    /* The sensor did the white balance already */
    bool balanced;
    /* The colours in the light of the day, in 1/10000 */
    int fromXyz[9], toXyz[9];
    /* What the noise is made of, of red, green and blue at ISO 100 */
    double shot[3];
    double read;
};

struct cam_capability_t {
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
    std::vector<cam_mode_t> modes;
    /* The one for photos, one picture after the other. Without a width if there is none */
    cam_mode_t still;
    cam_raw_t raw;

    /* The exposure by hand */
    bool manual;
    /* The white balance by hand, or one that stays */
    bool balance;
    cam_colour_t colour;
    /* Pictures one at a time, focus, and areas for that and for the exposure */
    bool processor;
    bool flash;
};

/* In 100 us */
constexpr int kExposureMin = 2, kExposureMax = 2500;
constexpr int kIsos[] = {50,  64,  80,  100, 125, 160,  200,  250,
                         320, 400, 500, 640, 800, 1000, 1250, 1600};
/*
 * The rest is done with the numbers. The chips do not tell where that starts,
 * this is a gain of 8 over the lowest one, as usual for such sensors.
 */
constexpr int kIsoAnalogMax = 400;
constexpr int kLensMax = 1023;
/*
 * The positions of the lens at infinity and at the nearest focus are not
 * calibrated, this only goes from far to near.
 */
constexpr int kLensFar = 300, kLensNear = 1000;
constexpr float kDioptersMax = 10.0f;
constexpr int kTonePoints = 64;
constexpr int kShadingWidth = 17, kShadingHeight = 13;
constexpr int64_t kFrameDuration = 33333333;
/* Of the pictures that are larger than the ones of the preview */
constexpr int64_t kStillDuration = 700000000;
/* When there is one after the other, that is how fast the sensor is with all of its pixels */
constexpr int64_t kBurstDuration = 106700000;
constexpr int64_t kFrameDurationMax = 1000000000;
constexpr int kJpegMaxSize = 13 * 1024 * 1024;

/* The ones that there may be on the boards of this platform */
const std::vector<cam_capability_t>& cam_sensors();

inline bool isRaw(int format) {
    return format == HAL_PIXEL_FORMAT_RAW16 || format == HAL_PIXEL_FORMAT_RAW10;
}

/* From three single pictures, that have the exposure by hand */
inline bool hasHdr(const cam_capability_t& sensor) {
    return sensor.processor && sensor.still.width;
}

/* Everything can be by hand, and that for each picture */
inline bool isFull(const cam_capability_t& sensor) {
    return sensor.manual && sensor.balance && !sensor.colour.tone.empty();
}

/* A sensor without the chip goes on with raw pictures at the rate of the preview */
inline int64_t rawDuration(const cam_capability_t& sensor) {
    return sensor.processor ? kStillDuration : kFrameDuration;
}
