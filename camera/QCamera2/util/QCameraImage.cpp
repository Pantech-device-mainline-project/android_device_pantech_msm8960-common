/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCameraImage"

#include "QCameraImage.h"

#include <arm_neon.h>
#include <libyuv.h>

#include <algorithm>
#include <functional>
#include <thread>

cam_rect_t cropTo(const cam_rect_t& rect, int width, int height) {
    cam_rect_t crop = rect;

    if (static_cast<int64_t>(rect.width) * height > static_cast<int64_t>(rect.height) * width)
        crop.width = static_cast<int64_t>(rect.height) * width / height;
    else
        crop.height = static_cast<int64_t>(rect.width) * height / width;
    crop.width = std::max(crop.width & ~1, 2);
    crop.height = std::max(crop.height & ~1, 2);
    crop.left = (rect.left + (rect.width - crop.width) / 2) & ~1;
    crop.top = (rect.top + (rect.height - crop.height) / 2) & ~1;

    return crop;
}

int QCameraImage::brightness(const cam_rect_t& part) const {
    const int stepY = std::max(part.height / 30, 1), stepX = std::max(part.width / 40, 1);
    uint64_t sum = 0;
    unsigned int count = 0;

    for (int y = part.top; y < part.top + part.height; y += stepY)
        for (int x = part.left; x < part.left + part.width; x += stepX, count++)
            sum += mData[y * mStride + x * 2 + 1];

    return sum / std::max(count, 1u);
}

/* From the full to the limited range: 219 / 255 for the luma and 224 / 255 */
static inline uint8x16_t narrow(uint8x16_t data, uint8_t factor, uint16_t offset) {
    const uint16x8_t add = vdupq_n_u16(offset);
    uint16x8_t low = vmlal_u8(add, vget_low_u8(data), vdup_n_u8(factor));
    uint16x8_t high = vmlal_u8(add, vget_high_u8(data), vdup_n_u8(factor));

    return vcombine_u8(vshrn_n_u16(low, 8), vshrn_n_u16(high, 8));
}

static inline uint8x16_t narrowLuma(uint8x16_t data) {
    return narrow(data, 220, 16 * 256 + 128);
}

static inline uint8x16_t narrowChroma(uint8x16_t data) {
    /* 128 stays 128 */
    return narrow(data, 225, 128 * 256 + 128 - 128 * 225);
}

static uint8_t narrowLuma(uint8_t data) {
    return (data * 220 + 16 * 256 + 128) >> 8;
}

static uint8_t narrowChroma(uint8_t data) {
    return (data * 225 + 128 * 256 + 128 - 128 * 225) >> 8;
}

/* In one go, it is what every picture of the preview goes through */
static void uyvyToNv12(const uint8_t* source, int stride, uint8_t* luma, int lumaStride,
                       uint8_t* chroma, int chromaStride, int width, int height, bool limited) {
    for (int row = 0; row < height; row += 2) {
        const uint8_t* line[2] = {source + row * stride, source + (row + 1) * stride};
        uint8_t* y[2] = {luma + row * lumaStride, luma + (row + 1) * lumaStride};
        uint8_t* uv = chroma + row / 2 * chromaStride;
        int x = 0;

        for (; x + 32 <= width; x += 32) {
            uint8x16x4_t first = vld4q_u8(line[0] + x * 2), second = vld4q_u8(line[1] + x * 2);
            uint8x16x2_t y0 = {{first.val[1], first.val[3]}}, y1 = {{second.val[1], second.val[3]}};
            uint8x16x2_t c = {{vrhaddq_u8(first.val[0], second.val[0]),
                               vrhaddq_u8(first.val[2], second.val[2])}};

            __builtin_prefetch(line[0] + x * 2 + 256);
            __builtin_prefetch(line[1] + x * 2 + 256);
            if (limited) {
                for (int i = 0; i < 2; i++) {
                    y0.val[i] = narrowLuma(y0.val[i]);
                    y1.val[i] = narrowLuma(y1.val[i]);
                    c.val[i] = narrowChroma(c.val[i]);
                }
            }
            vst2q_u8(y[0] + x, y0);
            vst2q_u8(y[1] + x, y1);
            vst2q_u8(uv + x, c);
        }
        for (; x < width; x += 2) {
            for (int i = 0; i < 2; i++) {
                for (int k = 0; k < 2; k++) {
                    uint8_t data = line[i][x * 2 + k * 2 + 1];
                    y[i][x + k] = limited ? narrowLuma(data) : data;
                }
                uint8_t data = (line[0][x * 2 + i * 2] + line[1][x * 2 + i * 2] + 1) / 2;
                uv[x + i] = limited ? narrowChroma(data) : data;
            }
        }
    }
}

/* The two of the chroma can be in either order, for NV12 and NV21 */
static void planarToSemiplanar(const uint8_t* i420, uint8_t* luma, int lumaStride, uint8_t* chroma,
                               int chromaStride, int width, int height, bool vFirst, bool limited) {
    const uint8_t* first = i420 + width * height;
    const uint8_t* second = first + (width / 2) * (height / 2);

    if (vFirst) std::swap(first, second);
    for (int row = 0; row < height; row++) {
        const uint8_t* from = i420 + row * width;
        uint8_t* to = luma + row * lumaStride;
        int x = 0;

        for (; x + 16 <= width; x += 16) {
            uint8x16_t data = vld1q_u8(from + x);
            vst1q_u8(to + x, limited ? narrowLuma(data) : data);
        }
        for (; x < width; x++) to[x] = limited ? narrowLuma(from[x]) : from[x];
    }
    for (int row = 0; row < height / 2; row++) {
        const uint8_t* a = first + row * (width / 2);
        const uint8_t* b = second + row * (width / 2);
        uint8_t* to = chroma + row * chromaStride;
        int x = 0;

        for (; x + 16 <= width / 2; x += 16) {
            uint8x16x2_t data = {{vld1q_u8(a + x), vld1q_u8(b + x)}};
            if (limited) {
                data.val[0] = narrowChroma(data.val[0]);
                data.val[1] = narrowChroma(data.val[1]);
            }
            vst2q_u8(to + x * 2, data);
        }
        for (; x < width / 2; x++) {
            to[x * 2] = limited ? narrowChroma(a[x]) : a[x];
            to[x * 2 + 1] = limited ? narrowChroma(b[x]) : b[x];
        }
    }
}

/* The chroma is shared by four pixels, on the way in and on the way out */
static void gradeRows(const QCameraGrade& grade, uint8_t* i420, int width, int height, int from,
                      int to) {
    uint8_t* const planeU = i420 + width * height;
    uint8_t* const planeV = planeU + width * height / 4;
    const int* m = grade.matrix;

    auto clamp = [](int data, int max) { return data < 0 ? 0 : data > max ? max : data; };
    for (int row = from; row < to; row += 2) {
        uint8_t* line[2] = {i420 + row * width, i420 + (row + 1) * width};
        uint8_t* u = planeU + row / 2 * (width / 2);
        uint8_t* v = planeV + row / 2 * (width / 2);

        for (int x = 0; x < width; x += 2, u++, v++) {
            const int cb = *u - 128, cr = *v - 128;
            const int addR = (359 * cr + 128) >> 8;
            const int addG = (-88 * cb - 183 * cr + 128) >> 8;
            const int addB = (454 * cb + 128) >> 8;
            int sumR = 0, sumG = 0, sumB = 0;

            for (int i = 0; i < 4; i++) {
                uint8_t& y = line[i >> 1][x + (i & 1)];
                const int r = grade.linear[clamp(y + addR, 255)];
                const int g = grade.linear[clamp(y + addG, 255)];
                const int b = grade.linear[clamp(y + addB, 255)];
                const int red = grade.curve[0][clamp((m[0] * r + m[1] * g + m[2] * b) >> 10, 4095)];
                const int green =
                        grade.curve[1][clamp((m[3] * r + m[4] * g + m[5] * b) >> 10, 4095)];
                const int blue =
                        grade.curve[2][clamp((m[6] * r + m[7] * g + m[8] * b) >> 10, 4095)];

                y = (77 * red + 150 * green + 29 * blue + 128) >> 8;
                sumR += red;
                sumG += green;
                sumB += blue;
            }
            *u = clamp(((-43 * sumR - 85 * sumG + 128 * sumB + 512) >> 10) + 128, 255);
            *v = clamp(((128 * sumR - 107 * sumG - 21 * sumB + 512) >> 10) + 128, 255);
        }
    }
}

void QCameraGrade::apply(uint8_t* i420, int width, int height) const {
    constexpr int kThreads = 4;
    std::vector<std::thread> threads;

    for (int i = 1; i < kThreads; i++)
        threads.emplace_back(gradeRows, std::cref(*this), i420, width, height,
                             height * i / kThreads & ~1, height * (i + 1) / kThreads & ~1);
    gradeRows(*this, i420, width, height, 0, height / kThreads & ~1);
    for (auto& thread : threads) thread.join();
}

void QCameraImage::toBuffer(const Map& map, const cam_rect_t& part, int width, int height,
                            bool limited) {
    if (!mGrade && map.cr == map.cb + 1 && part.width == width && part.height == height) {
        uyvyToNv12(mData + part.top * mStride + part.left * 2, mStride, map.y, map.stride, map.cb,
                   map.chromaStride, width, height, limited);
    } else {
        uint8_t* scaled = mMemory->scaled.get(width * height * 3 / 2);

        scale(part, width, height, false, scaled);
        if (mGrade) mGrade->apply(scaled, width, height);
        planarToSemiplanar(scaled, map.y, map.stride, std::min(map.cb, map.cr), map.chromaStride,
                           width, height, map.cr < map.cb, limited);
    }
}

void QCameraImage::scale(const cam_rect_t& part, int width, int height, bool best, uint8_t* i420) {
    uint8_t* planar = mMemory->planar.get(mWidth * mHeight * 3 / 2);
    uint8_t* planarU = planar + mWidth * mHeight;
    uint8_t* planarV = planarU + mWidth * mHeight / 4;
    uint8_t* u = i420 + width * height;
    const int chroma = part.top / 2 * (mWidth / 2) + part.left / 2;

    if (!mPlanar) {
        libyuv::UYVYToI420(mData, mStride, planar, mWidth, planarU, mWidth / 2, planarV, mWidth / 2,
                           mWidth, mHeight);
        mPlanar = true;
    }
    libyuv::I420Scale(planar + part.top * mWidth + part.left, mWidth, planarU + chroma, mWidth / 2,
                      planarV + chroma, mWidth / 2, part.width, part.height, i420, width, u,
                      width / 2, u + width * height / 4, width / 2, width, height,
                      best ? libyuv::kFilterBox : libyuv::kFilterBilinear);
}

std::vector<uint8_t> QCameraImage::toI420(const cam_rect_t& part, int width, int height) {
    std::vector<uint8_t> i420(width * height * 3 / 2);
    uint8_t* u = i420.data() + width * height;

    /* A large one, there is no need for it twice */
    if (part.width == width && part.height == height) {
        libyuv::UYVYToI420(mData + part.top * mStride + part.left * 2, mStride, i420.data(), width,
                           u, width / 2, u + width * height / 4, width / 2, width, height);
        if (mGrade) mGrade->apply(i420.data(), width, height);
        return i420;
    }
    scale(part, width, height, true, i420.data());
    if (mGrade) mGrade->apply(i420.data(), width, height);

    return i420;
}
