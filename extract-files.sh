#!/bin/bash
#
# Copyright (C) 2016 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

set -e

# Load extract_utils and do some sanity checks
MY_DIR="${BASH_SOURCE%/*}"
if [[ ! -d "$MY_DIR" ]]; then MY_DIR="$PWD"; fi

ANDROID_ROOT="$MY_DIR"/../../..

# Writes bytes (in hex) into a file: patch_bytes <file> <offset>:<bytes>...
function patch_bytes() {
    local file="${1}"
    shift
    for p in "$@"; do
        printf "$(sed 's/../\\x&/g' <<< "${p#*:}")" | dd of="${file}" bs=1 \
            seek=$((${p%%:*})) conv=notrunc 2>/dev/null
    done
}

# The offsets are those of the blobs of one device: check the others by
# themselves
function blob_fixup() {
    case "$DEVICE:${1}" in
        ef52:vendor/bin/sensors.qcom)
            # Text relocations, which the linker refuses: load the addresses
            # PC relative, make the relocations R_ARM_NONE and drop DT_TEXTREL
            # (now DT_BIND_NOW) and DF_TEXTREL.
            patch_bytes "${2}" 0x1858:00 0x1860:00 0x1868:00 0x1870:00 0x1878:00 \
                0x5e40:0000 0x6a18:2440 0x6a1c:0440 \
                0x6a1f:e0085084e2106084e2187084e2f0002de90d30a0e10c209fe502208fe0a84294e514ff2fe1dc6003 \
                0x6a48:893c0100 0x3bc80:18 0x3bc8c:08
            # It polls one descriptor and looks at the result of two, the
            # second of which it never set: clear that one (str for strh)
            patch_bytes "${2}" 0xeca8:cd
            # The calibration libraries of the magnetometers, and a place for
            # the calibration that a vendor process may write to
            sed -i -e 's|/system/lib/lib|/vendor/lib/lib|g' \
                -e 's|/data/system/sensors|/data/vendor/sensors|g' "${2}"
            ;;
        ef52:vendor/lib/libsensor1.so)
            # Text relocations, as above
            patch_bytes "${2}" 0x1c18:00 0x47da:9fe5 0x47de:8fe0 0x47e4:cc4b \
                0x7ee8:18 0x7efc:0a
            ;;
        ef52:vendor/lib/libsensor_reg.so)
            # Text relocations, as above
            patch_bytes "${2}" 0x874:00 0x13fa:9fe5 0x13fe:8fe0 0x1404:1c1c \
                0x1f50:18 0x1f64:0a
            ;;
        ef52:vendor/lib/libmorpho_easy_hdr.so)
            # Text relocations, as above
            patch_bytes "${2}" 0x4d20:00 0x51d2:9fe5 0x51d6:8fe0 0x51dc:f490 \
                0x5e140:18
            ;;
        ef52:vendor/lib/libnetmgr.so)
            # Netlink messages of up to 4096 bytes for 1024: the RTM_NEWLINK
            # of the current kernels has about 1500, and netmgrd waited for
            # the one it had dropped (netmgr_nl_alloc_msg and _recv_msg)
            patch_bytes "${2}" 0x3651:5f 0x50af:50
            ;;
        *:vendor/lib/libloc_core.so | *:vendor/lib/libloc_eng.so)
            # set_sched_policy, which libcutils no longer has
            "${PATCHELF_0_9}" --add-needed libprocessgroup.so "${2}"
            ;;
        *:vendor/lib/hw/sensors.msm8960.so)
            # The HALs that it chooses from
            sed -i 's|/system/lib/hw/|/vendor/lib/hw/|g' "${2}"
            ;;
        *:vendor/lib/libyas530.so)
            # A place for its files that a vendor process may write to
            sed -i -e 's|/data/system/yas_matrix.cfg|/data/vendor/sns/yas_matrix|g' \
                -e 's|/data/system/yas.cfg|/data/vendor/sns/yas|g' "${2}"
            ;;
    esac
}

HELPER="$ANDROID_ROOT"/tools/extract-utils/extract_utils.sh
if [ ! -f "$HELPER" ]; then
    echo "Unable to find helper script at $HELPER"
    exit 1
fi
. "$HELPER"

# The files of the lists, from the device or from an unpacked system image
SRC="${1:-adb}"

# Initialize the helper for the common tree
setup_vendor "$DEVICE_COMMON" "$VENDOR" "$ANDROID_ROOT" true

extract "$MY_DIR"/proprietary-files.txt "$SRC"

# Reinitialize the helper for the device
setup_vendor "$DEVICE" "$VENDOR" "$ANDROID_ROOT"

extract "$MY_DIR"/../$DEVICE/device-proprietary-files.txt "$SRC"

"$MY_DIR"/setup-makefiles.sh
