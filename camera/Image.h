/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <HandleImporter.h>
#include <hardware/camera3.h>
#include <sys/types.h>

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

/*
 * The buffers of the streams, that go round. The allocator maps them anew for
 * every picture, and the faults on all of their pages take longer than to write
 * the picture does. The display and the encoder share them without a cache, so
 * there is nothing to do when the picture is complete.
 */
class Buffers {
  public:
    struct Map {
        uint8_t *y, *cb, *cr;
        size_t stride, chromaStride;
    };

    ~Buffers() { clear(); }
    const Map* get(buffer_handle_t buffer, int width, int height);
    void clear();

  private:
    struct Entry {
        uint64_t inode;
        void* data;
        size_t size;
        Map map;
    };

    std::vector<Entry> mEntries;
};

/*
 * What an app wants instead of the colours and the curve of the chip. That one
 * has no way to set them, so this takes both back first.
 */
struct Grade {
    /* From what the chip sends to linear light, of 4095 */
    uint16_t linear[256];
    /* In 1/1024, from linear light of the chip */
    int matrix[9];
    /* From linear light, for red, green and blue */
    uint8_t curve[3][4096];

    void apply(uint8_t* i420, int width, int height) const;
};

/* A picture of the sensor, in UYVY of the full range */
class Image {
  public:
    struct Memory {
        Scratch planar, scaled;
        Buffers buffers;
    };

    Image(const uint8_t* data, int stride, int width, int height, Memory* memory)
        : mData(data), mStride(stride), mWidth(width), mHeight(height), mMemory(memory) {}

    /* For all that comes out of it, it has to stay until then */
    void setGrade(const Grade* grade) { mGrade = grade; }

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
    const Grade* mGrade = nullptr;
    bool mPlanar = false;
};

/* To RAW16, either from packed 10 bits or from 10 bits at the top of 16 */
bool unpackRaw(const uint8_t* data, int stride, bool packed, int width, int height,
               buffer_handle_t buffer);

/* To RAW10, from packed 10 bits */
bool copyRaw(const uint8_t* data, int stride, int width, int height, buffer_handle_t buffer);

/*
 * Merges the darker and the brighter one into the one in the middle, all of them
 * are I420. That one stays as it is when it does not work.
 */
void mergeHdr(std::vector<uint8_t>* middle, std::vector<uint8_t> darker,
              std::vector<uint8_t> brighter, int width, int height);

/* Put it in a BLOB buffer, with the data that the settings ask for */
bool writeJpeg(const std::vector<uint8_t>& i420, int width, int height,
               const android::hardware::camera::common::V1_0::helper::CameraMetadata& settings,
               buffer_handle_t buffer);
