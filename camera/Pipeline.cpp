/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Camera.Pipeline"

#include "Pipeline.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/v4l2-subdev.h>
#include <log/log.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

static constexpr char kDriver[] = "qcom-camss";
static constexpr unsigned int kBuffers = 6;
/* These are large, and one after the other */
static constexpr unsigned int kBuffersSingle = 4;
/* What is at the end of a buffer until a whole picture is in it */
static constexpr uint8_t kMark = 0x5a;
static constexpr size_t kMarkSize = 256;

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

        if (strncmp(entry->d_name, "v4l-subdev", 10) && strncmp(entry->d_name, "video", 5)) continue;
        if (stat(path.c_str(), &st) || !S_ISCHR(st.st_mode)) continue;
        if (major(st.st_rdev) == desc.dev.major && minor(st.st_rdev) == desc.dev.minor) {
            node = path;
            break;
        }
    }
    closedir(dir);

    return node;
}

int Pipeline::openMedia(std::vector<media_entity_desc>* entities) {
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

bool Pipeline::present(const std::string& sensor) {
    std::vector<media_entity_desc> entities;
    int fd = openMedia(&entities);

    if (fd < 0) return false;
    ::close(fd);

    return std::any_of(entities.begin(), entities.end(), [&](const auto& desc) {
        return !strncmp(desc.name, sensor.c_str(), sensor.size());
    });
}

Pipeline::~Pipeline() {
    close();
}

const Pipeline::Entity* Pipeline::find(const std::string& name) const {
    for (const auto& entity : mEntities) {
        /* The name of a sensor goes on with its address */
        std::string found = entity.desc.name;
        if (found == name || found.substr(0, found.find(' ')) == name) return &entity;
    }
    ALOGE("No entity %s", name.c_str());

    return nullptr;
}

bool Pipeline::open() {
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

void Pipeline::close() {
    stop();
    for (int* fd : {&mVideo, &mSensorFd, &mMedia}) {
        if (*fd >= 0) ::close(*fd);
        *fd = -1;
    }
    mEntities.clear();
}

/* Enable the links of the chain and none of the other ones of its entities */
bool Pipeline::link(const std::vector<std::string>& chain) {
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

bool Pipeline::setFormat(const std::string& name, uint32_t width, uint32_t height, uint32_t code) {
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

bool Pipeline::start(uint32_t width, uint32_t height, uint32_t code, uint32_t format,
                     bool single) {
    const std::string port = std::to_string(mPort);
    const std::vector<std::string> chain = {"msm_csiphy" + port, "msm_csid" + port,
                                            "msm_ispif" + port, "msm_vfe0_rdi0"};
    v4l2_format fmt = {};
    v4l2_requestbuffers request = {};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (mVideo < 0) return false;
    stop();

    if (!link(chain) || !setFormat(mSensor, width, height, code)) return false;
    for (const auto& name : chain)
        if (!setFormat(name, width, height, code)) return false;

    fmt.type = type;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = format;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (xioctl(mVideo, VIDIOC_S_FMT, &fmt)) {
        ALOGE("Cannot set the format: %s", strerror(errno));
        return false;
    }
    mStride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;

    request.count = single ? kBuffersSingle : kBuffers;
    request.type = type;
    request.memory = V4L2_MEMORY_MMAP;
    if (xioctl(mVideo, VIDIOC_REQBUFS, &request)) {
        ALOGE("Cannot get buffers: %s", strerror(errno));
        return false;
    }

    /* From here on stop() cleans up */
    mStreaming = true;
    mSingle = single;
    for (unsigned int i = 0; i < request.count; i++) {
        v4l2_plane plane = {};
        v4l2_buffer buffer = {};

        buffer.index = i;
        buffer.type = type;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (xioctl(mVideo, VIDIOC_QUERYBUF, &buffer)) {
            ALOGE("Cannot query a buffer: %s", strerror(errno));
            stop();
            return false;
        }
        void* data = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, mVideo,
                          plane.m.mem_offset);
        if (data == MAP_FAILED) {
            ALOGE("Cannot map a buffer: %s", strerror(errno));
            stop();
            return false;
        }
        mBuffers.push_back({data, plane.length});
        mark(i);
        if (xioctl(mVideo, VIDIOC_QBUF, &buffer)) {
            ALOGE("Cannot queue a buffer: %s", strerror(errno));
            stop();
            return false;
        }
    }

    if (xioctl(mVideo, VIDIOC_STREAMON, &type)) {
        ALOGE("Cannot start %s: %s", mSensor.c_str(), strerror(errno));
        stop();
        return false;
    }

    return true;
}

void Pipeline::stop() {
    v4l2_requestbuffers request = {};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (!mStreaming) return;

    if (xioctl(mVideo, VIDIOC_STREAMOFF, &type)) ALOGE("Cannot stop: %s", strerror(errno));
    for (const auto& buffer : mBuffers) munmap(buffer.data, buffer.size);
    mBuffers.clear();
    request.type = type;
    request.memory = V4L2_MEMORY_MMAP;
    xioctl(mVideo, VIDIOC_REQBUFS, &request);
    mStreaming = false;
}

void Pipeline::mark(unsigned int index) {
    const Buffer& buffer = mBuffers[index];

    if (mSingle) memset(static_cast<uint8_t*>(buffer.data) + buffer.size - kMarkSize, kMark, kMarkSize);
}

bool Pipeline::isWhole(unsigned int index) const {
    const Buffer& buffer = mBuffers[index];
    const uint8_t* end = static_cast<const uint8_t*>(buffer.data) + buffer.size;

    return !mSingle || std::any_of(end - kMarkSize, end, [](uint8_t data) { return data != kMark; });
}

bool Pipeline::dequeue(Frame* frame, int timeoutMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    pollfd fd = {mVideo, POLLIN, 0};
    bool found = false;

    if (!mStreaming) return false;

    while (true) {
        if (!found) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    end - std::chrono::steady_clock::now());
            if (left.count() <= 0 || TEMP_FAILURE_RETRY(poll(&fd, 1, left.count())) <= 0) break;
        }

        v4l2_plane plane = {};
        v4l2_buffer buffer = {};

        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (xioctl(mVideo, VIDIOC_DQBUF, &buffer)) {
            if (errno != EAGAIN) ALOGE("Cannot take a buffer: %s", strerror(errno));
            break;
        }
        if (!isWhole(buffer.index)) {
            Frame rest = {};

            rest.index = buffer.index;
            queue(rest);
            continue;
        }
        if (found) queue(*frame);
        found = true;
        frame->index = buffer.index;
        frame->sequence = buffer.sequence;
        frame->timestamp = buffer.timestamp.tv_sec * 1000000000LL + buffer.timestamp.tv_usec * 1000LL;
        frame->data = static_cast<const uint8_t*>(mBuffers[buffer.index].data);
        frame->size = mBuffers[buffer.index].size;
    }

    return found;
}

void Pipeline::drop() {
    while (mStreaming) {
        v4l2_plane plane = {};
        v4l2_buffer buffer = {};
        Frame frame = {};

        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (xioctl(mVideo, VIDIOC_DQBUF, &buffer)) break;
        frame.index = buffer.index;
        queue(frame);
    }
}

void Pipeline::queue(const Frame& frame) {
    v4l2_plane plane = {};
    v4l2_buffer buffer = {};

    buffer.index = frame.index;
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.m.planes = &plane;
    buffer.length = 1;
    mark(frame.index);
    if (xioctl(mVideo, VIDIOC_QBUF, &buffer)) ALOGE("Cannot give back a buffer: %s", strerror(errno));
}

bool Pipeline::set(uint32_t id, int32_t value) {
    v4l2_ext_control control = {};

    control.id = id;
    control.value = value;

    return set({control});
}

bool Pipeline::set(std::vector<v4l2_ext_control> controls) {
    v4l2_ext_controls request = {};

    request.which = V4L2_CTRL_WHICH_CUR_VAL;
    request.count = controls.size();
    request.controls = controls.data();
    if (!xioctl(mSensorFd, VIDIOC_S_EXT_CTRLS, &request)) return true;
    ALOGE("Cannot set control 0x%x to %d: %s", controls[0].id, controls[0].value, strerror(errno));

    return false;
}

bool Pipeline::set(uint32_t id, v4l2_rect rect) {
    v4l2_ext_control control = {};

    control.id = id;
    control.size = sizeof(rect);
    control.ptr = &rect;

    return set({control});
}

bool Pipeline::get(uint32_t id, int32_t* value) {
    std::vector<v4l2_ext_control> controls(1);

    controls[0].id = id;
    if (!get(&controls)) return false;
    *value = controls[0].value;

    return true;
}

bool Pipeline::get(std::vector<v4l2_ext_control>* controls) {
    v4l2_ext_controls request = {};

    request.which = V4L2_CTRL_WHICH_CUR_VAL;
    request.count = controls->size();
    request.controls = controls->data();

    return !xioctl(mSensorFd, VIDIOC_G_EXT_CTRLS, &request);
}
