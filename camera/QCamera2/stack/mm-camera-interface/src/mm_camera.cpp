/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "mm-camera-intf"

#include "mm_camera.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/v4l2-subdev.h>
#include <log/log.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>

static constexpr char kDriver[] = "qcom-camss";

static int xioctl(int fd, unsigned long request, void* arg) {
    return TEMP_FAILURE_RETRY(ioctl(fd, request, arg));
}

/* The node of an entity, without a look into sysfs */
static std::string findNode(const media_entity_desc& desc) {
    std::string node;
    DIR* dir = opendir("/dev");

    if (!dir) return node;

    while (dirent* entry = readdir(dir)) {
        struct stat st;
        std::string path = std::string("/dev/") + entry->d_name;

        if (strncmp(entry->d_name, "v4l-subdev", 10) && strncmp(entry->d_name, "video", 5))
            continue;
        if (stat(path.c_str(), &st) || !S_ISCHR(st.st_mode)) continue;
        if (major(st.st_rdev) == desc.dev.major && minor(st.st_rdev) == desc.dev.minor) {
            node = path;
            break;
        }
    }
    closedir(dir);

    return node;
}

int MmCamera::openMedia(std::vector<media_entity_desc>* entities) {
    for (int i = 0; i < 4; i++) {
        media_device_info info = {};
        std::string path = "/dev/media" + std::to_string(i);
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);

        if (fd < 0) continue;
        if (xioctl(fd, MEDIA_IOC_DEVICE_INFO, &info) || strcmp(info.driver, kDriver)) {
            ::close(fd);
            continue;
        }

        media_entity_desc desc = {};
        desc.id = MEDIA_ENT_ID_FLAG_NEXT;
        while (!xioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &desc)) {
            uint32_t id = desc.id;

            entities->push_back(desc);
            desc = {};
            desc.id = id | MEDIA_ENT_ID_FLAG_NEXT;
        }
        return fd;
    }

    return -1;
}

bool MmCamera::present(const std::string& sensor) {
    std::vector<media_entity_desc> entities;
    int fd = openMedia(&entities);

    if (fd < 0) return false;
    ::close(fd);

    return std::any_of(entities.begin(), entities.end(), [&](const auto& desc) {
        return !strncmp(desc.name, sensor.c_str(), sensor.size());
    });
}

MmCamera::~MmCamera() {
    close();
}

const MmCamera::Entity* MmCamera::find(const std::string& name) const {
    for (const auto& entity : mEntities) {
        /* The name of a sensor goes on with its address */
        std::string found = entity.desc.name;
        if (found == name || found.substr(0, found.find(' ')) == name) return &entity;
    }
    ALOGE("No entity %s", name.c_str());

    return nullptr;
}

bool MmCamera::open() {
    std::vector<media_entity_desc> entities;

    close();
    mMedia = openMedia(&entities);
    if (mMedia < 0) {
        ALOGE("No camera subsystem");
        return false;
    }
    for (const auto& desc : entities) mEntities.push_back({desc, findNode(desc)});

    const Entity* sensor = find(mSensor);
    const Entity* video = find("msm_vfe0_video0");
    if (sensor) mSensorFd = ::open(sensor->node.c_str(), O_RDWR | O_CLOEXEC);
    if (video) mVideo = ::open(video->node.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (mSensorFd < 0 || mVideo < 0) {
        ALOGE("Cannot open the nodes of %s: %s", mSensor.c_str(), strerror(errno));
        close();
        return false;
    }

    return true;
}

void MmCamera::close() {
    for (int* fd : {&mVideo, &mSensorFd, &mMedia}) {
        if (*fd >= 0) ::close(*fd);
        *fd = -1;
    }
    mEntities.clear();
}

/* Enable the links of the chain and none of the other ones of its entities */
bool MmCamera::link(const std::vector<std::string>& chain) {
    std::vector<media_link_desc> enable;

    for (const auto& entity : mEntities) {
        std::vector<media_pad_desc> pads(entity.desc.pads);
        std::vector<media_link_desc> links(entity.desc.links);
        media_links_enum request = {};

        request.entity = entity.desc.id;
        request.pads = pads.data();
        request.links = links.data();
        if (xioctl(mMedia, MEDIA_IOC_ENUM_LINKS, &request)) {
            ALOGE("Cannot list the links of %s: %s", entity.desc.name, strerror(errno));
            return false;
        }

        auto place = std::find(chain.begin(), chain.end(), entity.desc.name);
        for (auto& link : links) {
            bool wanted = false;

            if (link.flags & MEDIA_LNK_FL_IMMUTABLE) continue;
            if (place != chain.end() && place + 1 != chain.end()) {
                const Entity* next = find(*(place + 1));
                wanted = next && link.sink.entity == next->desc.id;
            }
            if (wanted) {
                link.flags |= MEDIA_LNK_FL_ENABLED;
                enable.push_back(link);
            } else if (link.flags & MEDIA_LNK_FL_ENABLED) {
                link.flags &= ~MEDIA_LNK_FL_ENABLED;
                if (xioctl(mMedia, MEDIA_IOC_SETUP_LINK, &link))
                    ALOGW("Cannot disable a link of %s: %s", entity.desc.name, strerror(errno));
            }
        }
    }

    for (auto& link : enable) {
        if (xioctl(mMedia, MEDIA_IOC_SETUP_LINK, &link)) {
            ALOGE("Cannot enable a link: %s", strerror(errno));
            return false;
        }
    }

    return enable.size() == chain.size() - 1;
}

bool MmCamera::setFormat(const std::string& name, uint32_t width, uint32_t height, uint32_t code) {
    const Entity* entity = find(name);
    v4l2_subdev_format format = {};

    if (!entity) return false;

    int fd = ::open(entity->node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("Cannot open %s: %s", name.c_str(), strerror(errno));
        return false;
    }

    format.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    format.format.width = width;
    format.format.height = height;
    format.format.code = code;
    format.format.field = V4L2_FIELD_NONE;
    int ret = xioctl(fd, VIDIOC_SUBDEV_S_FMT, &format);
    ::close(fd);
    if (ret || format.format.width != width || format.format.height != height ||
        format.format.code != code) {
        ALOGE("%s does not take %ux%u 0x%x", name.c_str(), width, height, code);
        return false;
    }

    return true;
}

bool MmCamera::setPath(uint32_t width, uint32_t height, uint32_t code) {
    const std::string port = std::to_string(mPort);
    const std::vector<std::string> chain = {"msm_csiphy" + port, "msm_csid" + port,
                                            "msm_ispif" + port, "msm_vfe0_rdi0"};

    if (!link(chain) || !setFormat(mSensor, width, height, code)) return false;
    for (const auto& name : chain)
        if (!setFormat(name, width, height, code)) return false;

    return true;
}

bool MmCamera::setParm(uint32_t id, int32_t value) {
    v4l2_ext_control control = {};

    control.id = id;
    control.value = value;

    return setParm({control});
}

bool MmCamera::setParm(std::vector<v4l2_ext_control> controls) {
    v4l2_ext_controls request = {};

    request.which = V4L2_CTRL_WHICH_CUR_VAL;
    request.count = controls.size();
    request.controls = controls.data();
    if (!xioctl(mSensorFd, VIDIOC_S_EXT_CTRLS, &request)) return true;
    ALOGE("Cannot set control 0x%x to %d: %s", controls[0].id, controls[0].value, strerror(errno));

    return false;
}

bool MmCamera::setParm(uint32_t id, v4l2_rect rect) {
    v4l2_ext_control control = {};

    control.id = id;
    control.size = sizeof(rect);
    control.ptr = &rect;

    return setParm({control});
}

bool MmCamera::getParm(uint32_t id, int32_t* value) {
    std::vector<v4l2_ext_control> controls(1);

    controls[0].id = id;
    if (!getParm(&controls)) return false;
    *value = controls[0].value;

    return true;
}

bool MmCamera::getParm(std::vector<v4l2_ext_control>* controls) {
    v4l2_ext_controls request = {};

    request.which = V4L2_CTRL_WHICH_CUR_VAL;
    request.count = controls->size();
    request.controls = controls->data();

    return !xioctl(mSensorFd, VIDIOC_G_EXT_CTRLS, &request);
}
