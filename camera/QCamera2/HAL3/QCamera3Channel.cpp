/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3Channel"

#include "QCamera3Channel.h"

#include <log/log.h>
#include <string.h>

#include <vector>

#include "QCamera3Mem.h"

bool QCamera3RegularChannel::request(buffer_handle_t buffer, QCameraImage* image,
                                     const cam_rect_t& part) {
    const QCamera3GrallocMemory::Map* map = mMemory.get(buffer, width(), height());

    if (!map) return false;
    image->toBuffer(*map, part, width(), height(),
                    format() == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED);

    return true;
}

/* To RAW10, from packed 10 bits */
static bool copyRaw(const uint8_t* data, int stride, int width, int height,
                    buffer_handle_t buffer) {
    const uint32_t line = width * 10 / 8;
    uint32_t bytes = 0;

    if (grallocImporter().getMonoPlanarStrideBytes(buffer, &bytes) || bytes < line) {
        ALOGE("No stride of a raw buffer");
        return false;
    }

    auto* out = static_cast<uint8_t*>(
            grallocImporter().lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, {0, 0, width, height}));
    if (!out) return false;

    for (int row = 0; row < height; row++) memcpy(out + row * bytes, data + row * stride, line);
    grallocImporter().unlock(buffer);

    return true;
}

/* To RAW16, either from packed 10 bits or from 10 bits at the top of 16 */
static bool unpackRaw(const uint8_t* data, int stride, bool packed, int width, int height,
                      buffer_handle_t buffer) {
    uint32_t bytes = 0;

    if (grallocImporter().getMonoPlanarStrideBytes(buffer, &bytes) || bytes < width * 2u) {
        ALOGE("No stride of a raw buffer");
        return false;
    }

    auto* out = static_cast<uint8_t*>(
            grallocImporter().lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, {0, 0, width, height}));
    if (!out) return false;

    /* What comes from the sensor is not in the cache, byte by byte it takes most of a second */
    const size_t size = packed ? width * 10 / 8 : width * 2;
    std::vector<uint8_t> line(size);
    std::vector<uint16_t> pixels(width);

    for (int row = 0; row < height; row++) {
        memcpy(line.data(), data + row * stride, size);
        if (packed) {
            /* The low bits of four pixels are in the byte after them */
            const uint8_t* from = line.data();
            uint16_t* to = pixels.data();

            for (int x = 0; x + 4 <= width; x += 4, from += 5, to += 4) {
                uint8_t low = from[4];

                to[0] = from[0] << 2 | (low & 3);
                to[1] = from[1] << 2 | (low >> 2 & 3);
                to[2] = from[2] << 2 | (low >> 4 & 3);
                to[3] = from[3] << 2 | low >> 6;
            }
        } else {
            memcpy(pixels.data(), line.data(), size);
            for (int x = 0; x < width; x++) pixels[x] >>= 6;
        }
        memcpy(out + row * bytes, pixels.data(), width * 2);
    }
    grallocImporter().unlock(buffer);

    return true;
}

bool QCamera3RawChannel::request(buffer_handle_t buffer, const uint8_t* data, int stride) {
    if (format() == HAL_PIXEL_FORMAT_RAW10) return copyRaw(data, stride, width(), height(), buffer);

    return unpackRaw(data, stride, mCapability.raw.format == V4L2_PIX_FMT_SRGGB10P, width(),
                     height(), buffer);
}

void QCamera3PicChannel::request(uint32_t frame, const camera3_stream_buffer_t& buffer,
                                 const CameraMetadata& settings, QCameraImage* image,
                                 const cam_rect_t& part, bool hdr) {
    QCamera3PostProcessor::Job job;

    job.frame = frame;
    job.settings = settings;
    job.buffer = buffer;
    job.width = width();
    job.height = height();
    job.i420 = image->toI420(part, width(), height());
    job.waiting = hdr;
    mPostProcessor.processData(std::move(job));
}
