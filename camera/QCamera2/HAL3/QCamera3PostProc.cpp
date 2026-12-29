/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3PostProc"

#include "QCamera3PostProc.h"

#include <Exif.h>
#include <android/hardware/graphics/mapper/4.0/IMapper.h>
#include <cutils/properties.h>
#include <dlfcn.h>
#include <gralloctypes/Gralloc4.h>
#include <libyuv.h>
#include <log/log.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <memory>

#include "QCamera3Mem.h"
#include "QCameraImage.h"

extern "C" {
#include <jpeglib.h>
}

using android::hardware::camera::common::V1_0::helper::CameraMetadata;
using android::hardware::camera::common::V1_0::helper::ExifUtils;
using MapperV4 = android::hardware::graphics::mapper::V4_0::IMapper;
using MapperErrorV4 = android::hardware::graphics::mapper::V4_0::Error;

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
static size_t encodeJpeg(const uint8_t* i420, int width, int height, int quality,
                         const uint8_t* app1, unsigned int app1Size, uint8_t* out, size_t size) {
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

/* The interface of EasyHDR, as in the header that has been published for other devices */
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

/*
 * Merges the darker and the brighter one into the one in the middle, all of them
 * are I420. That one stays as it is when it does not work.
 */
static void mergeHdr(std::vector<uint8_t>* middle, std::vector<uint8_t> darker,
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
        return Morpho::Picture{width, height, image->data(), image->data() + width * height,
                               nullptr};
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

/* Put it in a BLOB buffer, with the data that the settings ask for */
static bool writeJpeg(const std::vector<uint8_t>& i420, int width, int height,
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
        cam_rect_t part = cropTo({0, 0, width, height}, thumbWidth, thumbHeight);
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
        thumbnail.resize(encodeJpeg(small.data(), thumbWidth, thumbHeight, thumbQuality, nullptr, 0,
                                    thumbnail.data(), thumbnail.size()));
    }
    bool tagged =
            exif->generateApp1(thumbnail.empty() ? nullptr : thumbnail.data(), thumbnail.size());

    size_t size = blobSize(buffer);
    if (size <= sizeof(camera3_jpeg_blob_t)) {
        ALOGE("No size of the buffer of a JPEG");
        return false;
    }

    uint8_t* out = static_cast<uint8_t*>(
            grallocImporter().lock(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, size));
    if (!out) return false;

    camera3_jpeg_blob_t blob = {};
    blob.jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
    blob.jpeg_size = encodeJpeg(i420.data(), width, height, quality,
                                tagged ? exif->getApp1Buffer() : nullptr,
                                tagged ? exif->getApp1Length() : 0, out, size - sizeof(blob));
    memcpy(out + size - sizeof(blob), &blob, sizeof(blob));
    grallocImporter().unlock(buffer);
    ALOGE_IF(!blob.jpeg_size, "No JPEG of %dx%d in %zu bytes", width, height, size);

    return blob.jpeg_size > 0;
}

QCamera3PostProcessor::QCamera3PostProcessor(Done done) : mDone(std::move(done)) {
    mThread = std::thread(&QCamera3PostProcessor::dataProcessRoutine, this);
}

/* What is there already is finished before */
QCamera3PostProcessor::~QCamera3PostProcessor() {
    {
        std::lock_guard lock(mLock);
        mExit = true;
    }
    mChanged.notify_all();
    mThread.join();
}

void QCamera3PostProcessor::processData(Job job) {
    std::lock_guard lock(mLock);

    mJobs.push_back(std::move(job));
    mChanged.notify_all();
}

void QCamera3PostProcessor::processHdrData(uint32_t frame,
                                           std::vector<std::vector<uint8_t>> others) {
    std::lock_guard lock(mLock);

    for (auto& job : mJobs)
        if (job.frame == frame) {
            job.others = std::move(others);
            job.waiting = false;
        }
    mChanged.notify_all();
}

void QCamera3PostProcessor::waitIdle() {
    std::unique_lock lock(mLock);

    mChanged.wait(lock, [&] { return mJobs.empty() && !mBusy; });
}

void QCamera3PostProcessor::dataProcessRoutine() {
    std::unique_lock lock(mLock);

    while (true) {
        mChanged.wait(lock, [&] {
            return (mExit && mJobs.empty()) || (!mJobs.empty() && !mJobs.front().waiting);
        });
        if (mJobs.empty()) break;

        Job job = std::move(mJobs.front());
        mJobs.pop_front();
        mBusy = true;
        lock.unlock();

        if (job.others.size() == 2)
            mergeHdr(&job.i420, std::move(job.others[0]), std::move(job.others[1]), job.width,
                     job.height);
        mDone(job.frame, job.buffer,
              writeJpeg(job.i420, job.width, job.height, job.settings, *job.buffer.buffer));

        lock.lock();
        mBusy = false;
        mChanged.notify_all();
    }
}
