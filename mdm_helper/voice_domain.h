/*
 * Copyright (C) 2027 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include <string>

// Has the modem keep the voice domain preference, and asks init to start it
// over when that is a new one. saved is the folder with its file system.
int SetVoiceDomain(uint8_t preference, const std::string& saved);
