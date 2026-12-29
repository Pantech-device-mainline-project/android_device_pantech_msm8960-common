/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <sys/types.h>

#include <vector>

#include "mm_camera.h"

/* The pictures as they come from the camera subsystem, one kind at a time */
class QCamera3Stream {
  public:
    struct Frame {
        unsigned int index;
        uint32_t sequence;
        int64_t timestamp;
        const uint8_t* data;
        size_t size;
    };

    explicit QCamera3Stream(MmCamera* camera) : mCamera(camera) {}
    ~QCamera3Stream() { stop(); }

    /*
     * The code is the one of the media bus, the format the one of V4L2. A chip
     * that takes single pictures sends the smaller ones of the preview in
     * between, those are left out.
     */
    bool start(uint32_t width, uint32_t height, uint32_t code, uint32_t format, bool single);
    void stop();
    bool streaming() const { return mStreaming; }
    uint32_t stride() const { return mStride; }

    /* The newest picture, older ones are given back */
    bool getBuf(Frame* frame, int timeoutMs);
    void bufDone(const Frame& frame);
    /* Gives back all that is there */
    void flushBufs();

  private:
    struct Buffer {
        void* data;
        size_t size;
    };

    void mark(unsigned int index);
    bool isWhole(unsigned int index) const;

    MmCamera* const mCamera;
    uint32_t mStride = 0;
    std::vector<Buffer> mBuffers;
    bool mStreaming = false;
    bool mSingle = false;
};
