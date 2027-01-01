/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <android/hardware/radio/1.0/types.h>

#include <string>

// The MNC of a cell: qcril takes the filler of one with two digits for a third (05 is 65)
int fixMnc(int mcc, int mnc);

// The tracking area of the serving LTE cell, that qcril does not report. 0 when this is
// not the cell the modem is on, or it did not answer.
int lteTac(int ci);

// Sets up the modem profiles before a data call on the IMS APN (protocol: IP, IPV6...)
void imsBeforeSetupDataCall(const char* apn, const char* protocol);

// Fills the P-CSCF of an IMS data call that qcril does not report
void imsFillPcscf(android::hardware::radio::V1_0::SetupDataCallResult& dcResult);

// An authentication on the SIM that qcril does not know (EAP-AKA). The challenge and the
// response are in base64; false when the modem did not answer.
bool imsSimAuthenticate(const std::string& aid, const std::string& challenge, int* sw1, int* sw2,
                        std::string* response);
