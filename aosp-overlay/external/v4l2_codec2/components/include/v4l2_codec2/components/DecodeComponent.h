// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_COMPONENT_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_COMPONENT_H

#include <atomic>
#include <memory>
#include <optional>
#include <cstdint>
#include <vector>

#include <C2Component.h>
#include <C2ComponentFactory.h>
#include <C2Work.h>
#include <base/memory/scoped_refptr.h>
#include <base/memory/weak_ptr.h>
#include <base/sequenced_task_runner.h>
#include <base/synchronization/waitable_event.h>
#include <base/threading/thread.h>

#include <v4l2_codec2/components/DecodeInterface.h>
#include <v4l2_codec2/components/VideoDecoder.h>
#include <v4l2_codec2/components/VideoFramePool.h>

namespace android {

class DecodeComponent : public C2Component, public std::enable_shared_from_this<DecodeComponent> {
public:
    DecodeComponent(uint32_t debugStreamId, const std::string& name, c2_node_id_t id,
                    const std::shared_ptr<DecodeInterface>& intfImpl);
    virtual ~DecodeComponent() override;

    // Implementation of C2Component.
    c2_status_t start() override;
    c2_status_t stop() override;
    c2_status_t reset() override;
    c2_status_t release() override;
    c2_status_t setListener_vb(const std::shared_ptr<Listener>& listener,
                               c2_blocking_t mayBlock) override;
    c2_status_t queue_nb(std::list<std::unique_ptr<C2Work>>* const items) override;
    c2_status_t announce_nb(const std::vector<C2WorkOutline>& items) override;
    c2_status_t flush_sm(flush_mode_t mode,
                         std::list<std::unique_ptr<C2Work>>* const flushedWork) override;
    c2_status_t drain_nb(drain_mode_t mode) override;
    std::shared_ptr<C2ComponentInterface> intf() override;

protected:
    // The C2Component state machine.
    enum class ComponentState {
        STOPPED,
        RUNNING,
        RELEASED,
        ERROR,
    };
    static const char* ComponentStateToString(ComponentState state);

    // Handle C2Component's public methods on |mDecoderTaskRunner|.
    virtual void startTask(c2_status_t* status, ::base::WaitableEvent* done) = 0;
    void stopTask();
    void releaseTask();
    void queueTask(std::unique_ptr<C2Work> work);
    void flushTask();
    void drainTask();
    void setListenerTask(const std::shared_ptr<Listener>& listener, ::base::WaitableEvent* done);

    // Try to process pending works at |mPendingWorks|. Paused when |mIsDraining| is set.
    void pumpPendingWorks();

    void processCSDWork(const int32_t bitstreamId, const C2Work* work);
    void processWork(const int32_t bitstreamId, const C2Work* work);
    // h96: what the stream says about its colours, for the pictures from |work| on
    bool setCodedColorAspects(C2StreamColorAspectsInfo::input* codedAspects, const C2Work& work);
    void processWorkBuffer(const int32_t bitstreamId, const C2ConstLinearBlock& linearBlock,
                           int64_t timestampUs = -1);

    /* h96 18.09: CSD-кэш. cacheCsd() копирует БАЙТЫ (не ссылку) из клиентского
     * блока; buildCsdBlocks() пересобирает блоки для повтора в НАШЕМ пуле;
     * clearCsdRun() вызывается ТОЛЬКО на границе сессии (stopTask/releaseTask),
     * никогда на flush. */
    void cacheCsd(const C2ConstLinearBlock& linearBlock);
    void cacheInBandCsd(const C2ConstLinearBlock& linearBlock);
    bool buildCsdBlocks();
    void clearCsdRun(const char* reason);

    // Get the buffer pool.
    std::unique_ptr<VideoFramePool> getVideoFramePool(const ui::Size& size,
                                                      HalPixelFormat pixelFormat,
                                                      size_t numBuffers);
    // Detect and report works with no-show frame, only used at VP8 and VP9.
    void detectNoShowFrameWorksAndReportIfFinished(const C2WorkOrdinalStruct& currOrdinal);
    // h96: finish the works of packets that give no picture when nothing moves any more
    void watchForStarvation();
    void checkForStarvation(uint64_t pictureCount);

    // Finish callbacks of each method.
    void onOutputFrameReady(std::unique_ptr<VideoFrame> frame);
    void onDecodeDone(int32_t bitstreamId, VideoDecoder::DecodeStatus status);
    void onDrainDone(uint32_t id, VideoDecoder::DecodeStatus status);
    void onFlushDone();

    // Try to process decoding works at |mPendingWorks|.
    void pumpReportWork();
    // Report finished work.
    bool reportWorkIfFinished(int32_t bitstreamId);
    bool reportEOSWork();
    void reportAbandonedWorks();
    bool reportWork(std::unique_ptr<C2Work> work);
    // Report error when any error occurs.
    void reportError(c2_status_t error);

    // h96: the decoder has given up. Start it again and go on with the next key picture.
    void onDecoderError();
    void recoverTask();
    void replayCsd();
    void waitForKeyPicture();
    // Finishes a work that has no picture.
    void dropWork(int32_t bitstreamId);

    // Identifier used for debugging purposes.
    uint32_t mDebugStreamId;

    // The pointer of component interface implementation.
    std::shared_ptr<DecodeInterface> mIntfImpl;
    // The pointer of component interface.
    const std::shared_ptr<C2ComponentInterface> mIntf;
    // The pointer of component listener.
    std::shared_ptr<Listener> mListener;

    std::unique_ptr<VideoDecoder> mDecoder;
    /* h96 16.09: ВСЕ CSD-блоки текущей серии. avc1 в DASH/MP4 доставляет SPS и PPS
     * ДВУМЯ отдельными CODEC_CONFIG-работами (csd-0, csd-1); hvc1 - одним блоком.
     * meson-vdec на STREAMOFF CAPTURE сбрасывает прошивку вместе с параметрами,
     * поэтому после flush повторяем серию целиком, в исходном порядке.
     *
     * h96 18.09: храним СОБСТВЕННЫЕ байты, а не C2ConstLinearBlock клиента.
     * C2ConstLinearBlock - только ссылка на аллокацию входного пула CCodec
     * (C2Buffer.h:1236); в array-режиме MediaCodec тот же самый C2LinearBlock
     * выдаётся клиенту обратно и перезаписывается сразу после того, как мы
     * отпускаем work->input.buffers (CCodecBuffers.cpp:772-791 +
     * CCodecBufferChannel.cpp:2383), а V4L2Decoder читает байты только в момент
     * QBUF (V4L2Decoder.cpp:532-544), т.е. уже при повторе. Плюс каждая ссылка
     * держала до 1 МиБ входного пула (CCodecBuffers.h:40). */
    std::vector<std::vector<uint8_t>> mCsdRunBytes;
    // Блоки для повтора, собранные из |mCsdRunBytes| в нашем пуле.
    std::vector<C2ConstLinearBlock> mCsdRunBlocks;
    std::shared_ptr<C2BlockPool> mCsdBlockPool;
    bool mCsdRunOpen = false;  // true, пока приходят подряд идущие CSD-работы
    // The queue of works that haven't processed and sent to |mDecoder|.
    std::queue<std::unique_ptr<C2Work>> mPendingWorks;
    // The works whose input buffers are sent to |mDecoder|. The key is the
    // bitstream ID of work's input buffer.
    std::map<int32_t, std::unique_ptr<C2Work>> mWorksAtDecoder;
    // The bitstream ID of the works that output frames have been returned from |mDecoder|.
    // The order is display order.
    std::queue<int32_t> mOutputBitstreamIds;

    // Set to true when decoding the protected playback.
    bool mIsSecure = false;
    // The component state.
    std::atomic<ComponentState> mComponentState{ComponentState::STOPPED};
    // Whether we are currently draining the component. This is set when the component is processing
    // the drain request, and unset either after reportEOSWork() (EOS is outputted), or
    // reportAbandonedWorks() (drain is cancelled and works are abandoned).
    bool mIsDraining = false;
    // h96: between onDecoderError() and recoverTask() nothing goes to the decoder
    bool mRecovering = false;
    // h96: nothing can be decoded before the next key picture. So these packets are not even sent:
    // nobody would tell us that they gave no picture.
    bool mWaitForKey = true;
    int mSkipped = 0;
    // h96: the decoder does not know the newest parameter sets yet
    bool mCsdChanged = false;
    // h96: how often in a row, without a single picture in between
    int mRecoveries = 0;
    bool mHadPicture = false;
    uint64_t mPictureCount = 0;
    bool mWatching = false;  // checkForStarvation() is on its way
    // h96: the drain that |mIsDraining| means, see onDrainDone()
    uint32_t mDrainId = 0;

    // The mutex lock to synchronize start/stop/reset/release calls.
    std::mutex mStartStopLock;

    // The color aspects parameter for current decoded output buffers.
    std::shared_ptr<C2StreamColorAspectsInfo::output> mCurrentColorAspects;
    // The flag of pending color aspects change. This should be set once we have parsed color
    // aspects from bitstream by parseCodedColorAspects(), at the same time recorded input frame
    // index into |mPendingColorAspectsChangeFrameIndex|.
    // When this flag is true and the corresponding frame index is not less than
    // |mPendingColorAspectsChangeFrameIndex| for the output buffer in onOutputBufferDone(), update
    // |mCurrentColorAspects| from component interface and reset the flag.
    bool mPendingColorAspectsChange = false;
    // The record of frame index to update color aspects. Details as above.
    uint64_t mPendingColorAspectsChangeFrameIndex;
    // h96: what the last key picture of a VP9 stream has said
    std::unique_ptr<C2StreamColorAspectsInfo::input> mVp9ColorAspects;

    // The device task runner and its sequence checker. We should interact with
    // |mDevice| on this.
    ::base::Thread mDecoderThread{"DecodeComponentDecoderThread"};
    scoped_refptr<::base::SequencedTaskRunner> mDecoderTaskRunner;

    ::base::WeakPtrFactory<DecodeComponent> mWeakThisFactory{this};
    ::base::WeakPtr<DecodeComponent> mWeakThis;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_COMPONENT_H
