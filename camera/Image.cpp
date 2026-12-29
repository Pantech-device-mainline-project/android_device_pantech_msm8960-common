/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Camera.Image"

#include "Image.h"

#include <dlfcn.h>
#include <Exif.h>
#include <android/hardware/graphics/mapper/4.0/IMapper.h>
#include <arm_neon.h>
#include <cutils/properties.h>
#include <errno.h>
#include <gralloctypes/Gralloc4.h>
#include <libyuv.h>
#include <log/log.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <thread>

extern "C" {
#include <jpeglib.h>
}

using android::hardware::camera::common::V1_0::helper::CameraMetadata;
using android::hardware::camera::common::V1_0::helper::ExifUtils;
using android::hardware::camera::common::V1_0::helper::HandleImporter;
using MapperV4 = android::hardware::graphics::mapper::V4_0::IMapper;
using MapperErrorV4 = android::hardware::graphics::mapper::V4_0::Error;

static HandleImporter sImporter;

Rect cropTo(const Rect& rect, int width, int height) {
    Rect crop = rect;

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

int Image::brightness(const Rect& part) const {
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
static void gradeRows(const Grade& grade, uint8_t* i420, int width, int height, int from, int to) {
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

void Grade::apply(uint8_t* i420, int width, int height) const {
    constexpr int kThreads = 4;
    std::vector<std::thread> threads;

    for (int i = 1; i < kThreads; i++)
        threads.emplace_back(gradeRows, std::cref(*this), i420, width, height,
                             height * i / kThreads & ~1, height * (i + 1) / kThreads & ~1);
    gradeRows(*this, i420, width, height, 0, height / kThreads & ~1);
    for (auto& thread : threads) thread.join();
}

const Buffers::Map* Buffers::get(buffer_handle_t buffer, int width, int height) {
    constexpr size_t kMost = 32;
    struct stat info;

    /* The number is of the memory, a handle can come back with another one */
    if (buffer->numFds < 1 || fstat(buffer->data[0], &info)) return nullptr;
    for (const Entry& entry : mEntries)
        if (entry.inode == info.st_ino) return &entry.map;

    auto layout = sImporter.lockYCbCr(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, {0, 0, width, height});
    const uint8_t* y = static_cast<uint8_t*>(layout.y);
    const uint8_t* cb = static_cast<uint8_t*>(layout.cb);
    const uint8_t* cr = static_cast<uint8_t*>(layout.cr);

    if (!y) {
        ALOGE("Cannot lock a buffer");
        return nullptr;
    }
    sImporter.unlock(buffer);
    /* That is all that the allocator has for the formats of the streams */
    if (cb <= y || cr <= y || layout.chromaStep != 2 || (cr != cb + 1 && cb != cr + 1)) {
        ALOGE("No way to write chroma with a step of %u", layout.chromaStep);
        return nullptr;
    }

    const off_t size = lseek(buffer->data[0], 0, SEEK_END);
    const size_t end = std::max(cb, cr) - y + layout.cStride * (height / 2 - 1) + width - 1;
    if (size < 0 || end > static_cast<size_t>(size)) {
        ALOGE("A buffer of %ld bytes is too small for %dx%d", size, width, height);
        return nullptr;
    }
    void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, buffer->data[0], 0);
    if (data == MAP_FAILED) {
        ALOGE("Cannot map a buffer: %s", strerror(errno));
        return nullptr;
    }

    if (mEntries.size() >= kMost) clear();
    uint8_t* base = static_cast<uint8_t*>(data);
    mEntries.push_back({info.st_ino, data, static_cast<size_t>(size),
                        {base, base + (cb - y), base + (cr - y), layout.yStride, layout.cStride}});

    return &mEntries.back().map;
}

void Buffers::clear() {
    for (const Entry& entry : mEntries) munmap(entry.data, entry.size);
    mEntries.clear();
}

bool Image::toBuffer(buffer_handle_t buffer, const Rect& part, int width, int height,
                     bool limited) {
    const Buffers::Map* map = mMemory->buffers.get(buffer, width, height);

    if (!map) return false;
    if (!mGrade && map->cr == map->cb + 1 && part.width == width && part.height == height) {
        uyvyToNv12(mData + part.top * mStride + part.left * 2, mStride, map->y, map->stride,
                   map->cb, map->chromaStride, width, height, limited);
    } else {
        uint8_t* scaled = mMemory->scaled.get(width * height * 3 / 2);

        scale(part, width, height, false, scaled);
        if (mGrade) mGrade->apply(scaled, width, height);
        planarToSemiplanar(scaled, map->y, map->stride, std::min(map->cb, map->cr),
                           map->chromaStride, width, height, map->cr < map->cb, limited);
    }

    return true;
}

void Image::scale(const Rect& part, int width, int height, bool best, uint8_t* i420) {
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

std::vector<uint8_t> Image::toI420(const Rect& part, int width, int height) {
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

bool copyRaw(const uint8_t* data, int stride, int width, int height, buffer_handle_t buffer) {
    const uint32_t line = width * 10 / 8;
    uint32_t bytes = 0;

    if (sImporter.getMonoPlanarStrideBytes(buffer, &bytes) || bytes < line) {
        ALOGE("No stride of a raw buffer");
        return false;
    }

    auto* out = static_cast<uint8_t*>(
            sImporter.lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, {0, 0, width, height}));
    if (!out) return false;

    for (int row = 0; row < height; row++) memcpy(out + row * bytes, data + row * stride, line);
    sImporter.unlock(buffer);

    return true;
}

bool unpackRaw(const uint8_t* data, int stride, bool packed, int width, int height,
               buffer_handle_t buffer) {
    uint32_t bytes = 0;

    if (sImporter.getMonoPlanarStrideBytes(buffer, &bytes) || bytes < width * 2u) {
        ALOGE("No stride of a raw buffer");
        return false;
    }

    auto* out = static_cast<uint8_t*>(
            sImporter.lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, {0, 0, width, height}));
    if (!out) return false;

    /* The low bits of four pixels are in the byte after them */
    for (int row = 0; row < height; row++) {
        const uint8_t* from = data + row * stride;
        auto* to = reinterpret_cast<uint16_t*>(out + row * bytes);

        if (!packed) {
            auto* pixels = reinterpret_cast<const uint16_t*>(from);

            for (int x = 0; x < width; x++) to[x] = pixels[x] >> 6;
            continue;
        }
        for (int x = 0; x + 4 <= width; x += 4, from += 5, to += 4) {
            uint8_t low = from[4];

            to[0] = from[0] << 2 | (low & 3);
            to[1] = from[1] << 2 | (low >> 2 & 3);
            to[2] = from[2] << 2 | (low >> 4 & 3);
            to[3] = from[3] << 2 | low >> 6;
        }
    }
    sImporter.unlock(buffer);

    return true;
}

/* The JPEG library ends the process on an error unless it is told not to */
struct JpegError {
    jpeg_error_mgr manager;
    bool failed;
};

static void jpegError(j_common_ptr info) {
    char message[JMSG_LENGTH_MAX];

    info->err->format_message(info, message);
    ALOGE("%s", message);
    reinterpret_cast<JpegError*>(info->err)->failed = true;
}

struct JpegDestination {
    jpeg_destination_mgr manager;
    size_t size;
    bool full;
    uint8_t spare[4096];
};

/* When there is no room left, the rest goes nowhere */
static boolean jpegFull(j_compress_ptr info) {
    auto* destination = reinterpret_cast<JpegDestination*>(info->dest);

    destination->full = true;
    destination->manager.next_output_byte = destination->spare;
    destination->manager.free_in_buffer = sizeof(destination->spare);

    return TRUE;
}

/* Returns the size, 0 when it does not fit */
static size_t encode(const uint8_t* i420, int width, int height, int quality, const uint8_t* app1,
                     unsigned int app1Size, uint8_t* out, size_t size) {
    jpeg_compress_struct info = {};
    JpegError error = {};
    JpegDestination destination = {};

    info.err = jpeg_std_error(&error.manager);
    error.manager.error_exit = jpegError;
    jpeg_create_compress(&info);

    destination.manager.init_destination = [](j_compress_ptr) {};
    destination.manager.empty_output_buffer = jpegFull;
    destination.manager.term_destination = [](j_compress_ptr) {};
    destination.manager.next_output_byte = out;
    destination.manager.free_in_buffer = size;
    info.dest = &destination.manager;

    info.image_width = width;
    info.image_height = height;
    info.input_components = 3;
    info.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&info);
    jpeg_set_quality(&info, quality, TRUE);
    jpeg_set_colorspace(&info, JCS_YCbCr);
    info.raw_data_in = TRUE;
    info.dct_method = JDCT_IFAST;
    info.comp_info[0].h_samp_factor = 2;
    info.comp_info[0].v_samp_factor = 2;
    for (int i = 1; i < 3; i++) {
        info.comp_info[i].h_samp_factor = 1;
        info.comp_info[i].v_samp_factor = 1;
    }
    jpeg_start_compress(&info, TRUE);
    if (app1Size) jpeg_write_marker(&info, JPEG_APP0 + 1, app1, app1Size);

    /* It reads whole blocks, so the lines need some room at their end */
    const int lumaStride = (width + 15) & ~15, chromaStride = lumaStride / 2;
    std::vector<uint8_t> rows(lumaStride * 16 + chromaStride * 8 * 2);
    JSAMPROW y[16], u[8], v[8];
    JSAMPARRAY planes[3] = {y, u, v};
    for (int i = 0; i < 16; i++) y[i] = rows.data() + i * lumaStride;
    for (int i = 0; i < 8; i++) {
        u[i] = rows.data() + lumaStride * 16 + i * chromaStride;
        v[i] = u[i] + chromaStride * 8;
    }

    const uint8_t* sourceU = i420 + width * height;
    const uint8_t* sourceV = sourceU + (width / 2) * (height / 2);
    auto copy = [](uint8_t* to, const uint8_t* from, int length, int stride) {
        memcpy(to, from, length);
        memset(to + length, from[length - 1], stride - length);
    };
    while (info.next_scanline < info.image_height && !error.failed) {
        int line = info.next_scanline;

        for (int i = 0; i < 16; i++)
            copy(y[i], i420 + std::min(line + i, height - 1) * width, width, lumaStride);
        for (int i = 0; i < 8; i++) {
            int row = std::min(line / 2 + i, height / 2 - 1) * (width / 2);

            copy(u[i], sourceU + row, width / 2, chromaStride);
            copy(v[i], sourceV + row, width / 2, chromaStride);
        }
        jpeg_write_raw_data(&info, planes, 16);
    }
    if (!error.failed) jpeg_finish_compress(&info);
    jpeg_destroy_compress(&info);

    if (error.failed || destination.full) return 0;

    return size - destination.manager.free_in_buffer;
}

/* The framework makes the buffers of the smaller pictures smaller as well */
static size_t blobSize(buffer_handle_t buffer) {
    static const android::sp<MapperV4> mapper = MapperV4::getService();
    uint64_t width = 0;

    if (!mapper) return 0;
    mapper->get(const_cast<native_handle_t*>(buffer), android::gralloc4::MetadataType_Width,
                [&](const auto& error, const auto& data) {
                    if (error == MapperErrorV4::NONE) android::gralloc4::decodeWidth(data, &width);
                });

    return width;
}

/* The chroma of I420 to the one of NV21, or back */
static void swapChroma(std::vector<uint8_t>* image, int width, int height, bool toPlanar) {
    uint8_t* chroma = image->data() + width * height;
    const int half = width / 2, rows = height / 2;
    const std::vector<uint8_t> from(chroma, chroma + half * rows * 2);

    if (toPlanar)
        libyuv::SplitUVPlane(from.data(), width, chroma + half * rows, half, chroma, half, half,
                             rows);
    else
        libyuv::MergeUVPlane(from.data() + half * rows, half, from.data(), half, chroma, width,
                             half, rows);
}

/* As in the header of it, that has been published for other devices */
struct Morpho {
    struct Handle {
        void* data;
    };
    struct Picture {
        int width, height;
        void *y, *chroma, *unused;
    };

    int (*getBufferSize)(int width, int height, const char* format);
    int (*initialize)(Handle* handle, void* buffer, int size, int threads, const void* callback);
    int (*setImageFormat)(Handle* handle, const char* format);
    int (*merge)(Handle* handle, Picture* out, Picture* in[], int count);
    int (*process)(Handle* handle);
    int (*finalize)(Handle* handle);
    /* How it gets its threads */
    const void* const* callback;

    Morpho() {
        void* library = dlopen("libmorpho_easy_hdr.so", RTLD_NOW);
        auto find = [&](auto* symbol, const char* name) {
            *symbol = library ? reinterpret_cast<std::remove_pointer_t<decltype(symbol)>>(
                                        dlsym(library, name))
                              : nullptr;
            valid = valid && *symbol;
        };

        find(&getBufferSize, "morpho_EasyHDR_getBufferSize");
        find(&initialize, "morpho_EasyHDR_initialize");
        find(&setImageFormat, "morpho_EasyHDR_setImageFormat");
        find(&merge, "morpho_EasyHDR_merge");
        find(&process, "morpho_EasyHDR_process");
        find(&finalize, "morpho_EasyHDR_finalize");
        find(&callback, "sample_callback");
        if (!valid) ALOGE("Cannot merge pictures: %s", dlerror());
    }

    bool valid = true;
};

void mergeHdr(std::vector<uint8_t>* middle, std::vector<uint8_t> darker,
              std::vector<uint8_t> brighter, int width, int height) {
    static const Morpho morpho;
    static constexpr char kFormat[] = "YVU420_SEMIPLANAR";
    /* What it returns while there is more to do */
    static constexpr int kGoOn = 1;

    if (!morpho.valid || darker.size() != middle->size() || brighter.size() != middle->size())
        return;

    const int size = morpho.getBufferSize(width, height, kFormat);
    if (size <= 0) return;
    std::unique_ptr<uint8_t[]> buffer(new uint8_t[size]);
    std::vector<uint8_t> merged(middle->size());
    auto picture = [&](std::vector<uint8_t>* image) {
        return Morpho::Picture{width, height, image->data(), image->data() + width * height, nullptr};
    };
    Morpho::Handle handle = {};
    if (morpho.initialize(&handle, buffer.get(), size, 4, *morpho.callback)) return;

    for (auto* image : {middle, &darker, &brighter}) swapChroma(image, width, height, false);
    /* It lines the others up with the first, and leaves out what moved in between */
    Morpho::Picture in[] = {picture(middle), picture(&brighter), picture(&darker)};
    Morpho::Picture* order[] = {&in[0], &in[1], &in[2]};
    Morpho::Picture out = picture(&merged);
    int ret = morpho.setImageFormat(&handle, kFormat);
    if (!ret) {
        ret = morpho.merge(&handle, &out, order, 3);
        while (ret == kGoOn) ret = morpho.process(&handle);
    }
    morpho.finalize(&handle);
    if (ret)
        ALOGW("The pictures do not go together: 0x%x", ret);
    else
        middle->swap(merged);
    swapChroma(middle, width, height, true);
}

bool writeJpeg(const std::vector<uint8_t>& i420, int width, int height,
               const CameraMetadata& settings, buffer_handle_t buffer) {
    std::unique_ptr<ExifUtils> exif(ExifUtils::create());
    std::vector<uint8_t> thumbnail;
    char value[PROPERTY_VALUE_MAX];
    camera_metadata_ro_entry entry;
    int quality = 90;

    entry = settings.find(ANDROID_JPEG_QUALITY);
    if (entry.count) quality = entry.data.u8[0];

    exif->initialize();
    exif->setFromMetadata(settings, width, height);
    property_get("ro.product.manufacturer", value, "");
    exif->setMake(value);
    property_get("ro.product.model", value, "");
    exif->setModel(value);

    entry = settings.find(ANDROID_JPEG_THUMBNAIL_SIZE);
    if (entry.count == 2 && entry.data.i32[0] > 0 && entry.data.i32[1] > 0) {
        int thumbWidth = entry.data.i32[0], thumbHeight = entry.data.i32[1], thumbQuality = 80;
        std::vector<uint8_t> small(thumbWidth * thumbHeight * 3 / 2);
        Rect part = cropTo({0, 0, width, height}, thumbWidth, thumbHeight);
        const uint8_t* u = i420.data() + width * height;
        const uint8_t* v = u + (width / 2) * (height / 2);
        int chroma = part.top / 2 * (width / 2) + part.left / 2;

        entry = settings.find(ANDROID_JPEG_THUMBNAIL_QUALITY);
        if (entry.count) thumbQuality = entry.data.u8[0];
        libyuv::I420Scale(i420.data() + part.top * width + part.left, width, u + chroma, width / 2,
                          v + chroma, width / 2, part.width, part.height, small.data(), thumbWidth,
                          small.data() + thumbWidth * thumbHeight, thumbWidth / 2,
                          small.data() + thumbWidth * thumbHeight * 5 / 4, thumbWidth / 2,
                          thumbWidth, thumbHeight, libyuv::kFilterBox);
        /* All of the data has to fit in 64 KiB */
        thumbnail.resize(48 * 1024);
        thumbnail.resize(encode(small.data(), thumbWidth, thumbHeight, thumbQuality, nullptr, 0,
                                thumbnail.data(), thumbnail.size()));
    }
    bool tagged = exif->generateApp1(thumbnail.empty() ? nullptr : thumbnail.data(),
                                     thumbnail.size());

    size_t size = blobSize(buffer);
    if (size <= sizeof(camera3_jpeg_blob_t)) {
        ALOGE("No size of the buffer of a JPEG");
        return false;
    }

    uint8_t* out = static_cast<uint8_t*>(sImporter.lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, size));
    if (!out) return false;

    camera3_jpeg_blob_t blob = {};
    blob.jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
    blob.jpeg_size = encode(i420.data(), width, height, quality,
                            tagged ? exif->getApp1Buffer() : nullptr,
                            tagged ? exif->getApp1Length() : 0, out, size - sizeof(blob));
    memcpy(out + size - sizeof(blob), &blob, sizeof(blob));
    sImporter.unlock(buffer);
    ALOGE_IF(!blob.jpeg_size, "No JPEG of %dx%d in %zu bytes", width, height, size);

    return blob.jpeg_size > 0;
}
