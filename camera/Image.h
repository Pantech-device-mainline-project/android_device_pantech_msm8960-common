/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <HandleImporter.h>
#include <hardware/camera3.h>

#include <memory>
#include <vector>

struct Rect {
    int left, top, width, height;
};

/* The largest part in the middle of it with the shape of width:height */
Rect cropTo(const Rect& rect, int width, int height);

/* Memory that stays from one picture to the next, getting it is slow */
class Scratch {
  public:
    uint8_t* get(size_t size) {
        if (size > mSize) {
            mData.reset(new uint8_t[size]);
            mSize = size;
        }
        return mData.get();
    }

  private:
    std::unique_ptr<uint8_t[]> mData;
    size_t mSize = 0;
};

/* A picture of the sensor, in UYVY of the full range */
class Image {
  public:
    struct Memory {
        Scratch planar, scaled;
    };

    Image(const uint8_t* data, int stride, int width, int height, Memory* memory)
        : mData(data), mStride(stride), mWidth(width), mHeight(height), mMemory(memory) {}

    /*
     * The part goes to the whole of the buffer, that has a YUV 4:2:0 format.
     * What the display and the encoders take is of the limited range.
     */
    bool toBuffer(buffer_handle_t buffer, const Rect& part, int width, int height, bool limited);
    std::vector<uint8_t> toI420(const Rect& part, int width, int height);
    /* Of a part of it, from 0 to 255 */
    int brightness(const Rect& part) const;

  private:
    void scale(const Rect& part, int width, int height, bool best, uint8_t* i420);

    const uint8_t* const mData;
    const int mStride, mWidth, mHeight;
    Memory* const mMemory;
    bool mPlanar = false;
};

/* From the packed 10 bits of the bus to RAW16 */
bool unpackRaw(const uint8_t* data, int stride, int width, int height, buffer_handle_t buffer);

/* Put it in a BLOB buffer, with the data that the settings ask for */
bool writeJpeg(const std::vector<uint8_t>& i420, int width, int height,
               const android::hardware::camera::common::V1_0::helper::CameraMetadata& settings,
               buffer_handle_t buffer);
