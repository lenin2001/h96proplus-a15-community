// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_V4L2_V4L2_DECODER_H
#define ANDROID_V4L2_CODEC2_V4L2_V4L2_DECODER_H

#include <stdint.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <utility>

#include <base/callback.h>
#include <base/memory/weak_ptr.h>
#include <base/time/time.h>

#include <ui/GraphicBuffer.h>
#include <ui/Rect.h>
#include <ui/Size.h>
#include <v4l2_codec2/common/Fourcc.h>
#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/VideoDecoder.h>
#include <v4l2_codec2/components/VideoFrame.h>
#include <v4l2_codec2/components/VideoFramePool.h>
#include <v4l2_codec2/plugin_store/DmabufHelpers.h>
#include <v4l2_codec2/v4l2/V4L2Device.h>

namespace android {

// Currently we only support flexible pixel 420 format YCBCR_420_888 in Android.
// Here is the list of flexible 420 format.
constexpr std::initializer_list<uint32_t> kSupportedOutputFourccs = {
        Fourcc::YU12, Fourcc::YV12, Fourcc::YM12, Fourcc::YM21,
        Fourcc::NV12, Fourcc::NV21, Fourcc::NM12, Fourcc::NM21,
};

namespace h96 {
class FrameCapture;  // H96Capture.h: disabled-by-default VP9 corruption capture
class CopyThreads;   // Nv12Copy.h
}

class V4L2Decoder : public VideoDecoder {
public:
    static std::unique_ptr<VideoDecoder> Create(
            uint32_t debugStreamId, const VideoCodec& codec, const size_t inputBufferSize,
            const size_t minNumOutputBuffers, GetPoolCB getPoolCB, OutputCB outputCb,
            ErrorCB errorCb, scoped_refptr<::base::SequencedTaskRunner> taskRunner, bool isSecure);
    ~V4L2Decoder() override;

    void decode(std::unique_ptr<ConstBitstreamBuffer> buffer, DecodeCB decodeCb) override;
    void drain(DecodeCB drainCb) override;
    void flush() override;
    bool recover() override;
    bool isIdle() const override;

private:
    // h96 26.12.2026: 8 instead of 16. The packets are copied into them, the driver hands each one back
    // as soon as it is in the decoder's own buffer, and at 4K one takes 4 MB of contiguous memory.
    static constexpr size_t kNumInputBuffers = 8;

    enum class State {
        Idle,  // Not received any decode buffer after initialized, flushed, or drained.
        Decoding,
        Draining,
        Error,
    };
    static const char* StateToString(State state);

    struct DecodeRequest {
        DecodeRequest(std::unique_ptr<ConstBitstreamBuffer> buffer, DecodeCB decodeCb)
              : buffer(std::move(buffer)), decodeCb(std::move(decodeCb)) {}
        DecodeRequest(DecodeRequest&&) = default;
        ~DecodeRequest() = default;

        std::unique_ptr<ConstBitstreamBuffer> buffer;  // nullptr means Drain
        DecodeCB decodeCb;
    };

    V4L2Decoder(uint32_t debugStreamId, scoped_refptr<::base::SequencedTaskRunner> taskRunner);
    bool start(const VideoCodec& codec, const size_t inputBufferSize,
               const size_t minNumOutputBuffers, GetPoolCB getPoolCb, OutputCB outputCb,
               ErrorCB errorCb, bool isSecure);
    bool setupInputFormat(const uint32_t inputPixelFormat, const size_t inputBufferSize);

    // Sets minimal resolution and allocates minimal amount of output buffers for
    // drain done signaling.
    bool setupInitialOutput();
    // Find the first output format and sets output to its minimal resolution.
    bool setupMinimalOutputFormat();
    // Allocates the at least |minOutputBuffersCount| of output buffers using set format
    bool startOutputQueue(size_t minOutputBuffersCount);
    // h96: may the decoder write straight into the buffers of the surface?
    bool canOutputDirectly() const;
    // h96: does a picture of the decoder look right in this block of the surface?
    bool layoutFits(VideoFrame* frame) const;
    // h96: the V4L2 buffer for a block of the surface, nullopt if all are at the driver
    std::optional<size_t> slotForBlock(uint32_t blockId);
    bool queueBlock(size_t slot);

    void pumpDecodeRequest();

    void serviceDeviceTask(bool event);
    bool dequeueResolutionChangeEvent();
    // h96: changes the buffers as soon as the client has got all pictures of the old size
    void changeResolutionIfReady();
    bool changeResolution();
    bool setupOutputFormat(const ui::Size& size);

    void tryFetchVideoFrame();
    void onVideoFrameReady(std::optional<VideoFramePool::FrameWithBlockId> frameWithBlockId);
    void copyFromNowOn();

    std::optional<size_t> getNumOutputBuffers();
    std::optional<struct v4l2_format> getFormatInfo();
    Rect getVisibleRect(const ui::Size& codedSize);
    bool halfIsEnough(const ui::Size& size) const;
    // h96: how fast does the video go?
    enum class Cadence { UNKNOWN, SLOW, FAST };
    Cadence cadence() const;
    bool needsMoreStamps() const;
    void onStampsTimer();
    void notePicture(int32_t bitstreamId);
    bool isScaled(const ui::Size& from, const ui::Size& to) const;
    bool sendV4L2DecoderCmd(bool start);

    void setState(State newState);
    void onError();

    uint32_t mDebugStreamId;

    std::unique_ptr<VideoFramePool> mVideoFramePool;

    scoped_refptr<V4L2Device> mDevice;
    scoped_refptr<V4L2Queue> mInputQueue;
    scoped_refptr<V4L2Queue> mOutputQueue;

    // Contains the initial EOS buffer, until DRC event is dequeued.
    sp<GraphicBuffer> mInitialEosBuffer;

    std::queue<DecodeRequest> mDecodeRequests;
    std::map<int32_t, DecodeCB> mPendingDecodeCbs;
    // Marks that we need to wait for DRC before drain can complete.
    bool mPendingDRC = false;
    // h96: the driver has reported a new size and waits for new buffers.
    bool mChangePending = false;
    // Holds information about secure playback, which won't allow decoder to
    // access frames in order to provide extra meta information (like checking
    // for pending DRC).
    bool mIsSecure;
    VideoCodec mCodec;

    // Tracks the last DMA buffer ID which was used for a given V4L2 input
    // buffer ID. Used to try to avoid re-importing buffers.
    unique_id_t mLastDmaBufferId[kNumInputBuffers];

    // The next input buffer ID to allocate. Note that since we don't un-allocate
    // ids, all entries less than this in mLastDmaBufferId are valid.
    size_t mNextInputBufferId = 0;

    size_t mMinNumOutputBuffers = 0;
    GetPoolCB mGetPoolCb;
    OutputCB mOutputCb;
    DecodeCB mDrainCb;
    bool mDrainLastSeen = false;
    // h96: the driver ended the drain with LAST+ERROR (timed out / failed).
    bool mDrainFailed = false;
    ErrorCB mErrorCb;

    ui::Size mStreamSize;  // h96: the pictures may come at half of it, see halfIsEnough()

    // h96: when the pictures of the last packets are to be shown, for cadence()
    struct Stamp {
        int32_t bitstreamId;
        int64_t us;
    };
    std::deque<Stamp> mStamps;
    int64_t mOutUntil = INT64_MIN;    // the latest of those that the client has got
    ::base::TimeTicks mStampsUntil;   // changeResolutionIfReady() waits for more of them
    bool mStampsTimer = false;

    ui::Size mCodedSize;
    Rect mVisibleRect;

    // Currently enqueued frame at the deocder device, mapped using V4L2 buffer ID.
    std::map<size_t, std::unique_ptr<VideoFrame>> mFrameAtDevice;

    // Block IDs can be arbitrarily large, but we only have a limited number of
    // buffers. This maintains an association between a block ID and a specific
    // V4L2 buffer index.
    std::map<size_t, size_t> mBlockIdToV4L2Id;

    // h96: MMAP-выход с копированием (см. комментарий в startOutputQueue).
    std::queue<std::unique_ptr<VideoFrame>> mReadyClientFrames;
    std::queue<V4L2ReadableBufferRef> mDecodedMmapFrames;
    uint32_t mCaptureStride = 0;
    uint32_t mCaptureChromaStride = 0;
    size_t mCapturePlaneSize = 0;  // luma, the chroma plane is smaller
    std::unique_ptr<h96::CopyThreads> mCopyThreads;

    // h96 25.12.2026: direct output, see canOutputDirectly(). A block keeps its V4L2 buffer for
    // as long as possible: mapping it anew costs time, and the hardware reads older pictures
    // while it decodes new ones.
    bool mUseDmabufOutput = false;
    bool mDirectRefused = false;  // the hardware cannot write into the blocks of this surface
    size_t mBuffersForDriver = 0;
    std::vector<uint64_t> mSlotLastUse;
    uint64_t mSlotClock = 0;
    void tryOutputDecodedFrame();
    void finishDrainIfReady();
    bool copyMmapFrame(const V4L2ReadableBufferRef& src, VideoFrame* frame);
    std::unique_ptr<h96::FrameCapture> mCap;

    State mState = State::Idle;

    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;

    ::base::WeakPtr<V4L2Decoder> mWeakThis;
    ::base::WeakPtrFactory<V4L2Decoder> mWeakThisFactory{this};
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_V4L2_V4L2_DECODER_H
