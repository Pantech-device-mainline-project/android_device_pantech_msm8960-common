/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <sys/types.h>

#include <memory>
#include <vector>

#include "QCameraGrade.h"
#include "cam_types.h"

/* The largest part in the middle of it with the shape of width:height */
cam_rect_t cropTo(const cam_rect_t& rect, int width, int height);

/* Memory that stays from one picture to the next, getting it is slow */
class QCameraHeapMemory {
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
class QCameraImage {
  public:
    struct Memory {
        QCameraHeapMemory planar, scaled;
        /* From the first picture that needs them */
        std::unique_ptr<QCameraWorkers> workers;
    };
    /* A buffer that has a YUV 4:2:0 format, the two of the chroma in either order */
    struct Map {
        uint8_t *y, *cb, *cr;
        size_t stride, chromaStride;
    };

    QCameraImage(const uint8_t* data, int stride, int width, int height, Memory* memory)
        : mData(data), mStride(stride), mWidth(width), mHeight(height), mMemory(memory) {}

    /* For all that comes out of it, it has to stay until then */
    void setGrade(const QCameraGrade* grade) { mGrade = grade; }

    /*
     * The part goes to the whole of the buffer. What the display and the
     * encoders take is of the limited range.
     */
    void toBuffer(const Map& map, const cam_rect_t& part, int width, int height, bool limited);
    std::vector<uint8_t> toI420(const cam_rect_t& part, int width, int height);
    /* Of a part of it, from 0 to 255 */
    int brightness(const cam_rect_t& part) const;
    /* How much there is of fine lines, for the focus */
    float sharpness(const cam_rect_t& part) const;

  private:
    /* In place too, with the one that is set */
    QCameraWorkers* workers();
    void grade(const QCameraGrade::Source& source, const QCameraGrade::Target& target, int width,
               int height);
    void gradeI420(uint8_t* i420, int width, int height);
    void scale(const cam_rect_t& part, int width, int height, bool best, uint8_t* i420);

    const uint8_t* const mData;
    const int mStride, mWidth, mHeight;
    Memory* const mMemory;
    const QCameraGrade* mGrade = nullptr;
    bool mPlanar = false;
};
