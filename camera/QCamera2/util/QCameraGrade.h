/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

/*
 * Threads that stay, to do a number of parts. Nothing waits for one that is
 * late, the others take its parts.
 */
class QCameraWorkers {
  public:
    explicit QCameraWorkers(int threads);
    ~QCameraWorkers();

    /* From one thread at a time, which does its share. With each number below the count */
    void run(int count, const std::function<void(int)>& part);

  private:
    void work(std::unique_lock<std::mutex>& lock);

    std::mutex mLock;
    std::condition_variable mStart, mDone;
    std::vector<std::thread> mThreads;
    const std::function<void(int)>* mPart = nullptr;
    int mNext = 0, mCount = 0, mLeft = 0;
    bool mExit = false;
};

/*
 * What an app wants instead of the colours and the curve of the chip. That one
 * has no way to set them, so this takes both back first.
 */
class QCameraGrade {
  public:
    /* What there is to do with the light, any of it can change with each picture */
    struct Tables {
        /* From what the chip sends to linear light, of 4095 */
        uint16_t linear[256];
        /* In 1/1024, from linear light of the chip. The most is 8 */
        int matrix[9];
        /* From linear light, for red, green and blue */
        uint8_t curve[3][4096];
    };

    /* A picture with the chroma for every two pixels of a row, or for every four */
    struct Source {
        const uint8_t *y, *u, *v;
        int stride, chromaStride;
        /* From one pixel, and from one of the chroma, to the next: 1 1, 1 2 or 2 4 */
        int step, chromaStep;
        /* Every row has its own chroma, as with UYVY */
        bool everyRow;
    };
    struct Target {
        uint8_t *y, *u, *v;
        int stride, chromaStride, chromaStep;
        /* For the display and the encoders, 16 to 235 */
        bool limited;
    };

    void set(const Tables& tables);
    /* The width and the height are even. The target can be the source */
    void apply(const Source& source, const Target& target, int width, int height,
               QCameraWorkers* workers) const;

  private:
    void rows(const Source& source, const Target& target, int width, int from, int to) const;
    void block(uint8_t* y0, uint8_t* y1, uint8_t* u, uint8_t* v) const;

    /* What each colour adds to the three of them, the linear light and the matrix in one */
    alignas(64) int16_t mMix[3][256][4];
    int mShift;
    uint8_t mCurve[3][4096];
};
