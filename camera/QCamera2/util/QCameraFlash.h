/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>

#include "cam_types.h"
#include "mm_camera.h"

/* The lamp without a picture, as long as nobody has the camera */
class QCameraFlash {
  public:
    explicit QCameraFlash(const cam_capability_t& capability) : mCapability(capability) {}

    bool setFlashMode(bool on);
    void deinitFlash();

  private:
    const cam_capability_t& mCapability;
    std::unique_ptr<MmCamera> mCamera;
};
