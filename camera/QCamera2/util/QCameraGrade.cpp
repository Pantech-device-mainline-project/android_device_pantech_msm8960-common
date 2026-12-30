/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "QCameraGrade.h"

#include <arm_neon.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

/* Pixels of a row at once, all that belongs to them stays in the first cache */
static constexpr int kBlock = 32;

QCameraWorkers::QCameraWorkers(int threads) {
    for (int i = 1; i < threads; i++)
        mThreads.emplace_back([this] {
            std::unique_lock lock(mLock);

            while (true) {
                mStart.wait(lock, [this] { return mExit || mNext < mCount; });
                if (mExit) return;
                work(lock);
            }
        });
}

QCameraWorkers::~QCameraWorkers() {
    {
        std::lock_guard lock(mLock);
        mExit = true;
    }
    mStart.notify_all();
    for (auto& thread : mThreads) thread.join();
}

void QCameraWorkers::work(std::unique_lock<std::mutex>& lock) {
    while (mNext < mCount) {
        const int i = mNext++;

        lock.unlock();
        (*mPart)(i);
        lock.lock();
        if (!--mLeft) mDone.notify_one();
    }
}

void QCameraWorkers::run(int count, const std::function<void(int)>& part) {
    std::unique_lock lock(mLock);

    mPart = &part;
    mNext = 0;
    mCount = mLeft = count;
    mStart.notify_all();
    work(lock);
    mDone.wait(lock, [this] { return !mLeft; });
}

void QCameraGrade::set(const Tables& tables) {
    /* As much of the 16 bits as the largest sum leaves, the curve is steep in the dark */
    int most = 1024;
    for (int to = 0; to < 3; to++) {
        const int* row = &tables.matrix[to * 3];
        most = std::max(most, abs(row[0]) + abs(row[1]) + abs(row[2]));
    }
    mShift = 0;
    while (mShift < 3 && (most << (mShift + 1)) <= 8 * 1024) mShift++;

    for (int from = 0; from < 3; from++)
        for (int i = 0; i < 256; i++) {
            for (int to = 0; to < 3; to++) {
                int part = (tables.matrix[to * 3 + from] * tables.linear[i] * (1 << mShift) + 512) >> 10;
                mMix[from][i][to] = std::clamp(part, -32768, 32767);
            }
            mMix[from][i][3] = 0;
        }
    memcpy(mCurve, tables.curve, sizeof(mCurve));
}

/* The chroma is shared by four pixels, on the way in and on the way out */
void QCameraGrade::block(uint8_t* y0, uint8_t* y1, uint8_t* u, uint8_t* v) const {
    uint8_t in[3][2][kBlock], out[3][2][kBlock];
    uint8_t* const luma[2] = {y0, y1};

    for (int x = 0; x < kBlock; x += 16) {
        int16x8_t cb = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(u + x / 2), vdup_n_u8(128)));
        int16x8_t cr = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(v + x / 2), vdup_n_u8(128)));
        /* These multiply by the second one of 32768 */
        int16x8_t add[3] = {
                vqrdmulhq_n_s16(vshlq_n_s16(cr, 2), 11485),
                vrshrq_n_s16(vaddq_s16(vqrdmulhq_n_s16(vshlq_n_s16(cb, 4), -11277),
                                       vqrdmulhq_n_s16(vshlq_n_s16(cr, 4), -23401)),
                             4),
                vqrdmulhq_n_s16(vshlq_n_s16(cb, 2), 14516)};

        for (int i = 0; i < 3; i++) {
            int16x8x2_t both = vzipq_s16(add[i], add[i]);
            for (int row = 0; row < 2; row++) {
                uint8x16_t y = vld1q_u8(luma[row] + x);
                int16x8_t low = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y))),
                                          both.val[0]);
                int16x8_t high = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y))),
                                           both.val[1]);
                vst1q_u8(in[i][row] + x, vcombine_u8(vqmovun_s16(low), vqmovun_s16(high)));
            }
        }
    }

    const int16x8_t most = vdupq_n_s16(4095), least = vdupq_n_s16(0), shift = vdupq_n_s16(-mShift);
    for (int row = 0; row < 2; row++) {
        const uint8_t *r = in[0][row], *g = in[1][row], *b = in[2][row];
        alignas(16) uint16_t index[kBlock][4];

        for (int x = 0; x < kBlock; x += 2) {
            int16x8_t red = vcombine_s16(vld1_s16(mMix[0][r[x]]), vld1_s16(mMix[0][r[x + 1]]));
            int16x8_t green = vcombine_s16(vld1_s16(mMix[1][g[x]]), vld1_s16(mMix[1][g[x + 1]]));
            int16x8_t blue = vcombine_s16(vld1_s16(mMix[2][b[x]]), vld1_s16(mMix[2][b[x + 1]]));
            int16x8_t sum = vrshlq_s16(vqaddq_s16(vqaddq_s16(red, green), blue), shift);

            vst1q_u16(index[x],
                      vreinterpretq_u16_s16(vmaxq_s16(vminq_s16(sum, most), least)));
        }
        for (int x = 0; x < kBlock; x++) {
            out[0][row][x] = mCurve[0][index[x][0]];
            out[1][row][x] = mCurve[1][index[x][1]];
            out[2][row][x] = mCurve[2][index[x][2]];
        }
    }

    for (int x = 0; x < kBlock; x += 16) {
        uint16x8_t sums[3];

        for (int row = 0; row < 2; row++) {
            uint8x16_t r = vld1q_u8(out[0][row] + x), g = vld1q_u8(out[1][row] + x),
                       b = vld1q_u8(out[2][row] + x);
            uint16x8_t low = vmull_u8(vget_low_u8(r), vdup_n_u8(77));
            uint16x8_t high = vmull_u8(vget_high_u8(r), vdup_n_u8(77));
            low = vmlal_u8(low, vget_low_u8(g), vdup_n_u8(150));
            high = vmlal_u8(high, vget_high_u8(g), vdup_n_u8(150));
            low = vmlal_u8(low, vget_low_u8(b), vdup_n_u8(29));
            high = vmlal_u8(high, vget_high_u8(b), vdup_n_u8(29));
            vst1q_u8(luma[row] + x, vcombine_u8(vrshrn_n_u16(low, 8), vrshrn_n_u16(high, 8)));

            sums[0] = row ? vpadalq_u8(sums[0], r) : vpaddlq_u8(r);
            sums[1] = row ? vpadalq_u8(sums[1], g) : vpaddlq_u8(g);
            sums[2] = row ? vpadalq_u8(sums[2], b) : vpaddlq_u8(b);
        }
        /* Of four pixels each */
        int16x8_t r = vreinterpretq_s16_u16(sums[0]), g = vreinterpretq_s16_u16(sums[1]),
                  b = vreinterpretq_s16_u16(sums[2]);
        auto chroma = [](int16x8_t one, int16x8_t two, int16x8_t three, int first, int second,
                         int third) {
            int32x4_t low = vmull_n_s16(vget_low_s16(one), first);
            int32x4_t high = vmull_n_s16(vget_high_s16(one), first);
            low = vmlal_n_s16(low, vget_low_s16(two), second);
            high = vmlal_n_s16(high, vget_high_s16(two), second);
            low = vmlal_n_s16(low, vget_low_s16(three), third);
            high = vmlal_n_s16(high, vget_high_s16(three), third);
            int16x8_t sum = vcombine_s16(vrshrn_n_s32(low, 10), vrshrn_n_s32(high, 10));
            return vqmovun_s16(vaddq_s16(sum, vdupq_n_s16(128)));
        };
        vst1_u8(u + x / 2, chroma(b, g, r, 128, -85, -43));
        vst1_u8(v + x / 2, chroma(r, g, b, 128, -107, -21));
    }
}

/* From the full to the limited range: 219 / 255 for the luma and 224 / 255 */
static inline uint8x16_t narrow(uint8x16_t data, uint8_t factor, uint16_t offset) {
    const uint16x8_t add = vdupq_n_u16(offset);
    uint16x8_t low = vmlal_u8(add, vget_low_u8(data), vdup_n_u8(factor));
    uint16x8_t high = vmlal_u8(add, vget_high_u8(data), vdup_n_u8(factor));

    return vcombine_u8(vshrn_n_u16(low, 8), vshrn_n_u16(high, 8));
}

void QCameraGrade::rows(const Source& source, const Target& target, int width, int from,
                        int to) const {
    /* The memory of the camera has no cache, so it is read once and in one piece */
    alignas(16) uint8_t y[2][kBlock], u[kBlock], v[kBlock], line[2][kBlock * 2];
    const bool packed = source.step == 2 && source.y == source.u + 1 && source.v == source.u + 2;

    for (int row = from; row < to; row += 2) {
        const int chroma = source.everyRow ? row : row / 2;

        for (int x = 0; x < width; x += kBlock) {
            const int count = std::min(width - x, kBlock);

            if (packed) {
                const uint8_t* data[2] = {source.u + row * source.stride + x * 2,
                                          source.u + (row + 1) * source.stride + x * 2};
                if (count < kBlock) {
                    for (int i = 0; i < 2; i++) {
                        memset(line[i], 0, sizeof(line[i]));
                        memcpy(line[i], data[i], count * 2);
                        data[i] = line[i];
                    }
                }
                uint8x16x4_t first = vld4q_u8(data[0]), second = vld4q_u8(data[1]);
                uint8x16x2_t luma0 = {{first.val[1], first.val[3]}};
                uint8x16x2_t luma1 = {{second.val[1], second.val[3]}};
                vst2q_u8(y[0], luma0);
                vst2q_u8(y[1], luma1);
                vst1q_u8(u, vrhaddq_u8(first.val[0], second.val[0]));
                vst1q_u8(v, vrhaddq_u8(first.val[2], second.val[2]));
            } else {
                for (int i = 0; i < 2; i++) {
                    const uint8_t* data = source.y + (row + i) * source.stride + x * source.step;
                    if (source.step == 1)
                        memcpy(y[i], data, count);
                    else
                        for (int k = 0; k < count; k++) y[i][k] = data[k * source.step];
                }
                const uint8_t* cb =
                        source.u + chroma * source.chromaStride + x / 2 * source.chromaStep;
                const uint8_t* cr =
                        source.v + chroma * source.chromaStride + x / 2 * source.chromaStep;
                for (int k = 0; k < count / 2; k++) {
                    u[k] = cb[k * source.chromaStep];
                    v[k] = cr[k * source.chromaStep];
                }
            }

            block(y[0], y[1], u, v);

            uint8x16_t cb = vld1q_u8(u), cr = vld1q_u8(v);
            if (target.limited) {
                for (auto& data : y)
                    for (int i = 0; i < kBlock; i += 16)
                        vst1q_u8(data + i, narrow(vld1q_u8(data + i), 220, 16 * 256 + 128));
                /* 128 stays 128 */
                cb = narrow(cb, 225, 128 * 256 + 128 - 128 * 225);
                cr = narrow(cr, 225, 128 * 256 + 128 - 128 * 225);
            }
            uint8_t* to0 = target.y + row * target.stride + x;
            uint8_t* toU = target.u + row / 2 * target.chromaStride + x / 2 * target.chromaStep;
            uint8_t* toV = target.v + row / 2 * target.chromaStride + x / 2 * target.chromaStep;
            if (count == kBlock) {
                memcpy(to0, y[0], kBlock);
                memcpy(to0 + target.stride, y[1], kBlock);
                if (target.chromaStep == 2 && (toV == toU + 1 || toU == toV + 1)) {
                    uint8x16x2_t both = {{toV > toU ? cb : cr, toV > toU ? cr : cb}};
                    vst2q_u8(std::min(toU, toV), both);
                    continue;
                }
            } else {
                memcpy(to0, y[0], count);
                memcpy(to0 + target.stride, y[1], count);
            }
            vst1q_u8(u, cb);
            vst1q_u8(v, cr);
            for (int k = 0; k < count / 2; k++) {
                toU[k * target.chromaStep] = u[k];
                toV[k * target.chromaStep] = v[k];
            }
        }
    }
}

void QCameraGrade::apply(const Source& source, const Target& target, int width, int height,
                         QCameraWorkers* workers) const {
    /* Small enough that the last one is no long wait */
    const int parts = std::max(height / 64, 1);

    workers->run(parts, [&](int i) {
        rows(source, target, width, height * i / parts & ~1, height * (i + 1) / parts & ~1);
    });
}
