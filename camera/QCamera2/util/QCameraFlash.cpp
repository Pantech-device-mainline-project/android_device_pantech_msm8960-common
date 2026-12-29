/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "QCameraFlash.h"

#include <linux/v4l2-controls.h>

bool QCameraFlash::setFlashMode(bool on) {
    if (!on) {
        deinitFlash();
        return true;
    }
    if (mCamera) return true;

    auto camera = std::make_unique<MmCamera>(mCapability.name, mCapability.port);
    if (!camera->open() || !camera->setParm(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_TORCH))
        return false;
    mCamera = std::move(camera);

    return true;
}

void QCameraFlash::deinitFlash() {
    if (!mCamera) return;

    mCamera->setParm(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
    mCamera.reset();
}
