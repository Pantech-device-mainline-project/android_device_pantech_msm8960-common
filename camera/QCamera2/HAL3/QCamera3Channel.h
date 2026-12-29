/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <hardware/camera3.h>

#include <utility>
#include <vector>

#include "QCamera3Mem.h"
#include "QCamera3PostProc.h"
#include "QCameraImage.h"
#include "cam_types.h"

/*
 * What fills the buffers of one stream of the framework, it is in the private
 * data of that. All of them are made of the same QCamera3Stream.
 */
class QCamera3Channel {
  public:
    explicit QCamera3Channel(const camera3_stream_t* stream)
        : mWidth(stream->width), mHeight(stream->height), mFormat(stream->format) {}
    virtual ~QCamera3Channel() = default;

    int width() const { return mWidth; }
    int height() const { return mHeight; }
    int format() const { return mFormat; }

    /* Until there is nothing left to do for the requests before */
    virtual void waitIdle() {}

  private:
    const int mWidth, mHeight, mFormat;
};

/* The preview, videos and YUV pictures */
class QCamera3RegularChannel : public QCamera3Channel {
  public:
    using QCamera3Channel::QCamera3Channel;

    bool request(buffer_handle_t buffer, QCameraImage* image, const cam_rect_t& part);

  private:
    QCamera3GrallocMemory mMemory;
};

/* RAW10 and RAW16 */
class QCamera3RawChannel : public QCamera3Channel {
  public:
    QCamera3RawChannel(const camera3_stream_t* stream, const cam_capability_t& capability)
        : QCamera3Channel(stream), mCapability(capability) {}

    bool request(buffer_handle_t buffer, const uint8_t* data, int stride);

  private:
    const cam_capability_t& mCapability;
};

/* JPEG, these come later than the rest of their request */
class QCamera3PicChannel : public QCamera3Channel {
  public:
    using CameraMetadata = QCamera3PostProcessor::CameraMetadata;

    QCamera3PicChannel(const camera3_stream_t* stream, QCamera3PostProcessor::Done done)
        : QCamera3Channel(stream), mPostProcessor(std::move(done)) {}

    void request(uint32_t frame, const camera3_stream_buffer_t& buffer,
                 const CameraMetadata& settings, QCameraImage* image, const cam_rect_t& part,
                 bool hdr);
    /* For a request with HDR, a darker and a brighter one */
    void requestHdr(uint32_t frame, std::vector<std::vector<uint8_t>> others) {
        mPostProcessor.processHdrData(frame, std::move(others));
    }
    void waitIdle() override { mPostProcessor.waitIdle(); }

  private:
    QCamera3PostProcessor mPostProcessor;
};
