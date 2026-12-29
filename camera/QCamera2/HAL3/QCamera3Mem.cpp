/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3Mem"

#include "QCamera3Mem.h"

#include <errno.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

using android::hardware::camera::common::V1_0::helper::HandleImporter;

HandleImporter& grallocImporter() {
    static HandleImporter importer;

    return importer;
}

const QCamera3GrallocMemory::Map* QCamera3GrallocMemory::get(buffer_handle_t buffer, int width,
                                                             int height) {
    constexpr size_t kMost = 32;
    struct stat info;

    /* The number is of the memory, a handle can come back with another one */
    if (buffer->numFds < 1 || fstat(buffer->data[0], &info)) return nullptr;
    for (const Entry& entry : mEntries)
        if (entry.inode == info.st_ino) return &entry.map;

    auto layout = grallocImporter().lockYCbCr(buffer, GRALLOC_USAGE_SW_WRITE_OFTEN,
                                              {0, 0, width, height});
    const uint8_t* y = static_cast<uint8_t*>(layout.y);
    const uint8_t* cb = static_cast<uint8_t*>(layout.cb);
    const uint8_t* cr = static_cast<uint8_t*>(layout.cr);

    if (!y) {
        ALOGE("Cannot lock a buffer");
        return nullptr;
    }
    grallocImporter().unlock(buffer);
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
    mEntries.push_back({info.st_ino,
                        data,
                        static_cast<size_t>(size),
                        {base, base + (cb - y), base + (cr - y), layout.yStride, layout.cStride}});

    return &mEntries.back().map;
}

void QCamera3GrallocMemory::clear() {
    for (const Entry& entry : mEntries) munmap(entry.data, entry.size);
    mEntries.clear();
}
