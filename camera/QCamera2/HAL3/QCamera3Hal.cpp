/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <hardware/camera_common.h>

#include "QCamera3Factory.h"

camera_module_t HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = CAMERA_HARDWARE_MODULE_ID,
                        .name = "msm8960 camera",
                        .author = "The LineageOS Project",
                        .methods = &QCamera3Factory::mModuleMethods,
                },
        .get_number_of_cameras = QCamera3Factory::get_number_of_cameras,
        .get_camera_info = QCamera3Factory::get_camera_info,
        .set_callbacks = QCamera3Factory::set_callbacks,
        .set_torch_mode = QCamera3Factory::set_torch_mode,
};
