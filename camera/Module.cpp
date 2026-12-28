/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Camera.Module"

#include <errno.h>
#include <hardware/camera_common.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <stdlib.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Camera.h"

struct Entry {
    const Sensor* sensor;
    CameraMetadata properties;
    std::vector<std::string> others;
    std::vector<char*> conflicts;
};

/* The sensors that are there, the ones at the back first */
static std::vector<Entry>& cameras() {
    static std::vector<Entry> list = [] {
        std::vector<Entry> found;

        for (int facing : {CAMERA_FACING_BACK, CAMERA_FACING_FRONT})
            for (const auto& sensor : sensors())
                if (sensor.facing == facing && Pipeline::present(sensor.name))
                    found.push_back({&sensor, staticProperties(sensor), {}, {}});
        /* There is one way through the VFE only */
        for (size_t i = 0; i < found.size(); i++)
            for (size_t j = 0; j < found.size(); j++)
                if (i != j) found[i].others.push_back(std::to_string(j));
        ALOGI("%zu cameras", found.size());
        return found;
    }();

    return list;
}

static Entry* find(int id) {
    auto& list = cameras();

    return id >= 0 && id < static_cast<int>(list.size()) ? &list[id] : nullptr;
}

static int getInfo(int id, camera_info* info) {
    Entry* entry = find(id);

    if (!entry || !info) return -EINVAL;

    if (entry->conflicts.empty())
        for (auto& other : entry->others) entry->conflicts.push_back(other.data());
    info->facing = entry->sensor->facing;
    info->orientation = entry->sensor->orientation;
    info->device_version = CAMERA_DEVICE_API_VERSION_3_4;
    info->static_camera_characteristics = entry->properties.getAndLock();
    entry->properties.unlock(info->static_camera_characteristics);
    info->resource_cost = 100;
    info->conflicting_devices = entry->conflicts.data();
    info->conflicting_devices_length = entry->conflicts.size();

    return 0;
}

static int openCamera(const hw_module_t* module, const char* name, hw_device_t** device) {
    Entry* entry = name ? find(atoi(name)) : nullptr;

    if (!entry || !device) return -EINVAL;

    auto camera = std::make_unique<Camera>(*entry->sensor);
    if (!camera->open(module, device)) return -ENODEV;
    /* It goes when it is closed */
    camera.release();

    return 0;
}

static hw_module_methods_t sMethods = {.open = openCamera};

camera_module_t HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = CAMERA_HARDWARE_MODULE_ID,
                        .name = "msm8960 camera",
                        .author = "The LineageOS Project",
                        .methods = &sMethods,
                },
        .get_number_of_cameras = [] { return static_cast<int>(cameras().size()); },
        .get_camera_info = getInfo,
        .set_callbacks = [](const camera_module_callbacks_t*) { return 0; },
};
