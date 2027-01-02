/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <vendor/lineage/touch/1.0/IGloveMode.h>

#include <string>

namespace vendor::lineage::touch::msm8960 {

using ::android::hardware::Return;

// High touch sensitivity, for gloves and covers
struct GloveMode : public V1_0::IGloveMode {
    GloveMode();

    Return<bool> isEnabled() override;
    Return<bool> setEnabled(bool enabled) override;

  private:
    bool apply(bool enabled);

    std::string mModePath;
};

}  // namespace vendor::lineage::touch::msm8960
