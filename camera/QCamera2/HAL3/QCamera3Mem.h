/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <HandleImporter.h>
#include <sys/types.h>

#include <vector>

#include "QCameraImage.h"

/* The one that locks the buffers */
android::hardware::camera::common::V1_0::helper::HandleImporter& grallocImporter();

/*
 * The buffers of a stream, that go round. The allocator maps them anew for
 * every picture, and the faults on all of their pages take longer than to write
 * the picture does. The display and the encoder share them without a cache, so
 * there is nothing to do when the picture is complete.
 */
class QCamera3GrallocMemory {
  public:
    using Map = QCameraImage::Map;

    QCamera3GrallocMemory() = default;
    QCamera3GrallocMemory(const QCamera3GrallocMemory&) = delete;
    QCamera3GrallocMemory& operator=(const QCamera3GrallocMemory&) = delete;
    ~QCamera3GrallocMemory() { clear(); }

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
