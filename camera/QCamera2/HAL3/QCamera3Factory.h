/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <hardware/camera3.h>

#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "QCameraFlash.h"
#include "cam_types.h"

class QCamera3Factory {
  public:
    static int get_number_of_cameras();
    static int get_camera_info(int camera_id, struct camera_info* info);
    static int set_callbacks(const camera_module_callbacks_t* callbacks);
    static int set_torch_mode(const char* camera_id, bool on);
    static hw_module_methods_t mModuleMethods;

  private:
    struct Camera {
        const cam_capability_t* capability;
        android::hardware::camera::common::V1_0::helper::CameraMetadata staticMetadata;
        QCameraFlash flash;
        std::vector<std::string> others;
        std::vector<char*> conflicts;
        bool open;
    };

    QCamera3Factory();
    /* The sensors are looked for when somebody asks the first time */
    static QCamera3Factory& get();

    int getCameraInfo(int id, camera_info* info);
    int setCallbacks(const camera_module_callbacks_t* callbacks);
    int setTorchMode(const char* name, bool on);
    static int camera_device_open(const hw_module_t* module, const char* id, hw_device_t** device);
    int cameraDeviceOpen(const hw_module_t* module, const char* name, hw_device_t** device);

    Camera* find(int id);
    void notifyTorch(const Camera& camera, int status);

    /* The ones at the back first. They stay where they are */
    std::deque<Camera> mCameras;
    std::mutex mLock;
    const camera_module_callbacks_t* mCallbacks = nullptr;
};
