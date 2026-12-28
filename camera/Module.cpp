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
#include <linux/v4l2-controls.h>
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
    /* The lamp works without a picture, as long as nobody has the camera */
    std::unique_ptr<Pipeline> lamp;
    bool open;
};

static std::mutex sLock;
static const camera_module_callbacks_t* sCallbacks;

/* The sensors that are there, the ones at the back first */
static std::vector<Entry>& cameras() {
    static std::vector<Entry> list = [] {
        std::vector<Entry> found;

        for (int facing : {CAMERA_FACING_BACK, CAMERA_FACING_FRONT})
            for (const auto& sensor : sensors())
                if (sensor.facing == facing && Pipeline::present(sensor.name))
                    found.push_back({&sensor, staticProperties(sensor), {}, {}, nullptr, false});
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

static void tellLamp(const Entry* entry, int status) {
    if (sCallbacks && entry->sensor->flash)
        sCallbacks->torch_mode_status_change(sCallbacks,
                                             std::to_string(entry - cameras().data()).c_str(), status);
}

static int setLamp(const char* name, bool on) {
    std::lock_guard lock(sLock);
    Entry* entry = name ? find(atoi(name)) : nullptr;

    if (!entry) return -EINVAL;
    if (!entry->sensor->flash) return -ENOSYS;
    if (entry->open) return -EBUSY;

    if (on && !entry->lamp) {
        auto lamp = std::make_unique<Pipeline>(entry->sensor->name, entry->sensor->port);
        if (!lamp->open() || !lamp->set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_TORCH))
            return -EINVAL;
        entry->lamp = std::move(lamp);
    } else if (!on && entry->lamp) {
        entry->lamp->set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
        entry->lamp.reset();
    }
    tellLamp(entry, on ? TORCH_MODE_STATUS_AVAILABLE_ON : TORCH_MODE_STATUS_AVAILABLE_OFF);

    return 0;
}

static int openCamera(const hw_module_t* module, const char* name, hw_device_t** device) {
    std::lock_guard lock(sLock);
    Entry* entry = name ? find(atoi(name)) : nullptr;

    if (!entry || !device) return -EINVAL;

    if (entry->lamp) {
        entry->lamp->set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
        entry->lamp.reset();
    }

    auto camera = std::make_unique<Camera>(*entry->sensor, [entry] {
        std::lock_guard lock(sLock);

        entry->open = false;
        tellLamp(entry, TORCH_MODE_STATUS_AVAILABLE_OFF);
    });
    if (!camera->open(module, device)) return -ENODEV;
    entry->open = true;
    tellLamp(entry, TORCH_MODE_STATUS_NOT_AVAILABLE);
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
        .set_callbacks =
                [](const camera_module_callbacks_t* callbacks) {
                    std::lock_guard lock(sLock);

                    sCallbacks = callbacks;
                    return 0;
                },
        .set_torch_mode = setLamp,
};
