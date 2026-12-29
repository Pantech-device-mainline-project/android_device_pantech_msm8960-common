/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3Stream"

#include "QCamera3Stream.h"

#include <errno.h>
#include <log/log.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

static constexpr unsigned int kBuffers = 6;
/* These are large, and one after the other */
static constexpr unsigned int kBuffersSingle = 4;
/* What is at the end of a buffer until a whole picture is in it */
static constexpr uint8_t kMark = 0x5a;
static constexpr size_t kMarkSize = 256;

static int xioctl(int fd, unsigned long request, void* arg) {
    return TEMP_FAILURE_RETRY(ioctl(fd, request, arg));
}

bool QCamera3Stream::start(uint32_t width, uint32_t height, uint32_t code, uint32_t format,
                           bool single) {
    v4l2_format fmt = {};
    v4l2_requestbuffers request = {};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (mCamera->video() < 0) return false;
    stop();

    if (!mCamera->setPath(width, height, code)) return false;

    fmt.type = type;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = format;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (xioctl(mCamera->video(), VIDIOC_S_FMT, &fmt)) {
        ALOGE("Cannot set the format: %s", strerror(errno));
        return false;
    }
    mStride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;

    request.count = single ? kBuffersSingle : kBuffers;
    request.type = type;
    request.memory = V4L2_MEMORY_MMAP;
    if (xioctl(mCamera->video(), VIDIOC_REQBUFS, &request)) {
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
        if (xioctl(mCamera->video(), VIDIOC_QUERYBUF, &buffer)) {
            ALOGE("Cannot query a buffer: %s", strerror(errno));
            stop();
            return false;
        }
        void* data = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                          mCamera->video(), plane.m.mem_offset);
        if (data == MAP_FAILED) {
            ALOGE("Cannot map a buffer: %s", strerror(errno));
            stop();
            return false;
        }
        mBuffers.push_back({data, plane.length});
        mark(i);
        if (xioctl(mCamera->video(), VIDIOC_QBUF, &buffer)) {
            ALOGE("Cannot queue a buffer: %s", strerror(errno));
            stop();
            return false;
        }
    }

    if (xioctl(mCamera->video(), VIDIOC_STREAMON, &type)) {
        ALOGE("Cannot start %s: %s", mCamera->name().c_str(), strerror(errno));
        stop();
        return false;
    }

    return true;
}

void QCamera3Stream::stop() {
    v4l2_requestbuffers request = {};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (!mStreaming) return;

    if (xioctl(mCamera->video(), VIDIOC_STREAMOFF, &type))
        ALOGE("Cannot stop: %s", strerror(errno));
    for (const auto& buffer : mBuffers) munmap(buffer.data, buffer.size);
    mBuffers.clear();
    request.type = type;
    request.memory = V4L2_MEMORY_MMAP;
    xioctl(mCamera->video(), VIDIOC_REQBUFS, &request);
    mStreaming = false;
}

void QCamera3Stream::mark(unsigned int index) {
    const Buffer& buffer = mBuffers[index];

    if (mSingle)
        memset(static_cast<uint8_t*>(buffer.data) + buffer.size - kMarkSize, kMark, kMarkSize);
}

bool QCamera3Stream::isWhole(unsigned int index) const {
    const Buffer& buffer = mBuffers[index];
    const uint8_t* end = static_cast<const uint8_t*>(buffer.data) + buffer.size;

    return !mSingle ||
           std::any_of(end - kMarkSize, end, [](uint8_t data) { return data != kMark; });
}

bool QCamera3Stream::getBuf(Frame* frame, int timeoutMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    pollfd fd = {mCamera->video(), POLLIN, 0};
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
        if (xioctl(mCamera->video(), VIDIOC_DQBUF, &buffer)) {
            if (errno != EAGAIN) ALOGE("Cannot take a buffer: %s", strerror(errno));
            break;
        }
        if (!isWhole(buffer.index)) {
            Frame rest = {};

            rest.index = buffer.index;
            bufDone(rest);
            continue;
        }
        if (found) bufDone(*frame);
        found = true;
        frame->index = buffer.index;
        frame->sequence = buffer.sequence;
        frame->timestamp =
                buffer.timestamp.tv_sec * 1000000000LL + buffer.timestamp.tv_usec * 1000LL;
        frame->data = static_cast<const uint8_t*>(mBuffers[buffer.index].data);
        frame->size = mBuffers[buffer.index].size;
    }

    return found;
}

void QCamera3Stream::flushBufs() {
    while (mStreaming) {
        v4l2_plane plane = {};
        v4l2_buffer buffer = {};
        Frame frame = {};

        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.m.planes = &plane;
        buffer.length = 1;
        if (xioctl(mCamera->video(), VIDIOC_DQBUF, &buffer)) break;
        frame.index = buffer.index;
        bufDone(frame);
    }
}

void QCamera3Stream::bufDone(const Frame& frame) {
    v4l2_plane plane = {};
    v4l2_buffer buffer = {};

    buffer.index = frame.index;
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.m.planes = &plane;
    buffer.length = 1;
    mark(frame.index);
    if (xioctl(mCamera->video(), VIDIOC_QBUF, &buffer))
        ALOGE("Cannot give back a buffer: %s", strerror(errno));
}
