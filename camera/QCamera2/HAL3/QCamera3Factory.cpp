/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3Factory"

#include "QCamera3Factory.h"

#include <errno.h>
#include <log/log.h>
#include <stdlib.h>

#include <memory>

#include "QCamera3HWI.h"
#include "mm_camera.h"

hw_module_methods_t QCamera3Factory::mModuleMethods = {
        .open = QCamera3Factory::camera_device_open,
};

QCamera3Factory& QCamera3Factory::get() {
    /* Never goes away, somebody may still have a camera at the end of the process */
    static QCamera3Factory* factory = new QCamera3Factory;

    return *factory;
}

QCamera3Factory::QCamera3Factory() {
    for (int facing : {CAMERA_FACING_BACK, CAMERA_FACING_FRONT})
        for (const auto& capability : cam_sensors())
            if (capability.facing == facing && MmCamera::present(capability.name))
                mCameras.push_back({&capability,
                                    QCamera3HardwareInterface::initStaticMetadata(capability),
                                    QCameraFlash(capability),
                                    {},
                                    {},
                                    false});
    /* There is one way through the VFE only */
    for (size_t i = 0; i < mCameras.size(); i++)
        for (size_t j = 0; j < mCameras.size(); j++)
            if (i != j) mCameras[i].others.push_back(std::to_string(j));
    for (auto& camera : mCameras)
        for (auto& other : camera.others) camera.conflicts.push_back(other.data());
    ALOGI("%zu cameras", mCameras.size());
}

int QCamera3Factory::get_number_of_cameras() {
    return get().mCameras.size();
}

int QCamera3Factory::get_camera_info(int camera_id, camera_info* info) {
    return get().getCameraInfo(camera_id, info);
}

int QCamera3Factory::set_callbacks(const camera_module_callbacks_t* callbacks) {
    return get().setCallbacks(callbacks);
}

int QCamera3Factory::set_torch_mode(const char* camera_id, bool on) {
    return get().setTorchMode(camera_id, on);
}

int QCamera3Factory::camera_device_open(const hw_module_t* module, const char* id,
                                        hw_device_t** device) {
    return get().cameraDeviceOpen(module, id, device);
}

QCamera3Factory::Camera* QCamera3Factory::find(int id) {
    return id >= 0 && id < static_cast<int>(mCameras.size()) ? &mCameras[id] : nullptr;
}

int QCamera3Factory::getCameraInfo(int id, camera_info* info) {
    Camera* camera = find(id);

    if (!camera || !info) return -EINVAL;

    info->facing = camera->capability->facing;
    info->orientation = camera->capability->orientation;
    info->device_version = CAMERA_DEVICE_API_VERSION_3_4;
    info->static_camera_characteristics = camera->staticMetadata.getAndLock();
    camera->staticMetadata.unlock(info->static_camera_characteristics);
    info->resource_cost = 100;
    info->conflicting_devices = camera->conflicts.data();
    info->conflicting_devices_length = camera->conflicts.size();

    return 0;
}

int QCamera3Factory::setCallbacks(const camera_module_callbacks_t* callbacks) {
    std::lock_guard lock(mLock);

    mCallbacks = callbacks;

    return 0;
}

void QCamera3Factory::notifyTorch(const Camera& camera, int status) {
    if (!mCallbacks || !camera.capability->flash) return;

    for (size_t i = 0; i < mCameras.size(); i++)
        if (&mCameras[i] == &camera)
            mCallbacks->torch_mode_status_change(mCallbacks, std::to_string(i).c_str(), status);
}

int QCamera3Factory::setTorchMode(const char* name, bool on) {
    std::lock_guard lock(mLock);
    Camera* camera = name ? find(atoi(name)) : nullptr;

    if (!camera) return -EINVAL;
    if (!camera->capability->flash) return -ENOSYS;
    if (camera->open) return -EBUSY;
    if (!camera->flash.setFlashMode(on)) return -EINVAL;
    notifyTorch(*camera, on ? TORCH_MODE_STATUS_AVAILABLE_ON : TORCH_MODE_STATUS_AVAILABLE_OFF);

    return 0;
}

int QCamera3Factory::cameraDeviceOpen(const hw_module_t* module, const char* name,
                                      hw_device_t** device) {
    std::lock_guard lock(mLock);
    Camera* camera = name ? find(atoi(name)) : nullptr;

    if (!camera || !device) return -EINVAL;

    camera->flash.deinitFlash();
    auto hw = std::make_unique<QCamera3HardwareInterface>(*camera->capability, [this, camera] {
        std::lock_guard lock(mLock);

        camera->open = false;
        notifyTorch(*camera, TORCH_MODE_STATUS_AVAILABLE_OFF);
    });
    if (!hw->openCamera(module, device)) return -ENODEV;
    camera->open = true;
    notifyTorch(*camera, TORCH_MODE_STATUS_NOT_AVAILABLE);
    /* It goes when it is closed */
    hw.release();

    return 0;
}
