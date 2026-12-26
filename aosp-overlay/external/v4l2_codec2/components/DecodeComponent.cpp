// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define ATRACE_TAG ATRACE_TAG_VIDEO
#define LOG_TAG "DecodeComponent"

#include <v4l2_codec2/components/DecodeComponent.h>

#include <inttypes.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <string.h>

#include <memory>

#include <C2.h>
#include <C2PlatformSupport.h>
#include <Codec2Mapper.h>
#include <SimpleC2Interface.h>
#include <base/bind.h>
#include <base/callback_helpers.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <media/stagefright/foundation/ABitReader.h>
#include <media/stagefright/foundation/ColorUtils.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/H264NalParser.h>
#include <v4l2_codec2/common/HEVCNalParser.h>
#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/VideoFramePool.h>

namespace android {
namespace {

// h96 25.12.2026: the framework gives a decoder about 24 packets at a time, and no new one before it
// gets something back. H.264 and HEVC may keep 16 pictures to bring them into order.
constexpr size_t kMaxReorderedPictures = 16;
// 4K H.264 takes 30 ms per picture, and the first one may come after 16 others.
constexpr ::base::TimeDelta kStarvationCheck = ::base::TimeDelta::FromMilliseconds(1500);
// A stream without anything that looks like a key picture is decoded all the same after this many
// packets.
constexpr int kMaxSkippedPackets = 300;

// Mask against 30 bits to avoid (undefined) wraparound on signed integer.
int32_t frameIndexToBitstreamId(c2_cntr64_t frameIndex) {
    return static_cast<int32_t>(frameIndex.peeku() & 0x3FFFFFFF);
}

bool parseCodedColorAspects(const C2ConstLinearBlock& input, std::optional<VideoCodec> codec,
                            C2StreamColorAspectsInfo::input* codedAspects) {
    C2ReadView view = input.map().get();
    NalParser::ColorAspects aspects;
    std::unique_ptr<NalParser> parser;
    if (codec == VideoCodec::H264) {
        parser = std::make_unique<H264NalParser>(view.data(), view.capacity());
    } else if (codec == VideoCodec::HEVC) {
        parser = std::make_unique<HEVCNalParser>(view.data(), view.capacity());
    } else {
        ALOGV("Unsupported codec for finding color aspects");
        return false;
    }

    if (!parser->locateSPS()) {
        ALOGV("Couldn't find SPS");
        return false;
    }

    if (!parser->findCodedColorAspects(&aspects)) {
        ALOGV("Couldn't find color description in SPS");
        return false;
    }

    // Convert ISO color aspects to ColorUtils::ColorAspects.
    ColorAspects colorAspects;
    ColorUtils::convertIsoColorAspectsToCodecAspects(
            aspects.primaries, aspects.transfer, aspects.coeffs, aspects.fullRange, colorAspects);
    ALOGV("Parsed ColorAspects from bitstream: (R:%d, P:%d, M:%d, T:%d)", colorAspects.mRange,
          colorAspects.mPrimaries, colorAspects.mMatrixCoeffs, colorAspects.mTransfer);

    // Map ColorUtils::ColorAspects to C2StreamColorAspectsInfo::input parameter.
    if (!C2Mapper::map(colorAspects.mPrimaries, &codedAspects->primaries)) {
        codedAspects->primaries = C2Color::PRIMARIES_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mRange, &codedAspects->range)) {
        codedAspects->range = C2Color::RANGE_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mMatrixCoeffs, &codedAspects->matrix)) {
        codedAspects->matrix = C2Color::MATRIX_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mTransfer, &codedAspects->transfer)) {
        codedAspects->transfer = C2Color::TRANSFER_UNSPECIFIED;
    }

    return true;
}

// h96: a key picture of VP9 says what its colours are. Without that Android goes by the size: it takes
// small videos for BT.601 and those in 4K for BT.2020, and most of them are BT.709.
bool parseVp9ColorAspects(const uint8_t* data, size_t size,
                          C2StreamColorAspectsInfo::input* codedAspects) {
    ABitReader br(data, std::min<size_t>(size, 16));
    uint32_t marker, low, high, bits, sync, space, full;
    if (!br.getBitsGraceful(2, &marker) || marker != 2 || !br.getBitsGraceful(1, &low) ||
        !br.getBitsGraceful(1, &high)) {
        return false;
    }
    const uint32_t profile = high * 2 + low;
    if (profile == 3 && !br.getBitsGraceful(1, &bits)) return false;
    // show_existing_frame and frame_type have to be 0, then show_frame and error_resilient_mode
    if (!br.getBitsGraceful(4, &bits) || (bits & 0xc) || !br.getBitsGraceful(24, &sync) ||
        sync != 0x498342) {
        return false;
    }
    if (profile >= 2 && !br.getBitsGraceful(1, &bits)) return false;  // 10 or 12 bits
    if (!br.getBitsGraceful(3, &space) || !br.getBitsGraceful(1, &full)) return false;

    switch (space) {
    case 0:  // it does not say: what the player knows is taken then, or the size decides
        codedAspects->primaries = C2Color::PRIMARIES_UNSPECIFIED;
        codedAspects->matrix = C2Color::MATRIX_UNSPECIFIED;
        break;
    case 1:
        codedAspects->primaries = C2Color::PRIMARIES_BT601_625;
        codedAspects->matrix = C2Color::MATRIX_BT601;
        break;
    case 2:
        codedAspects->primaries = C2Color::PRIMARIES_BT709;
        codedAspects->matrix = C2Color::MATRIX_BT709;
        break;
    case 3:
        codedAspects->primaries = C2Color::PRIMARIES_BT601_525;
        codedAspects->matrix = C2Color::MATRIX_BT601;
        break;
    case 5:
        codedAspects->primaries = C2Color::PRIMARIES_BT2020;
        codedAspects->matrix = C2Color::MATRIX_BT2020;
        break;
    default:
        return false;  // SMPTE 240M, RGB: nobody makes such videos
    }
    codedAspects->range = full ? C2Color::RANGE_FULL : C2Color::RANGE_LIMITED;
    // HDR or not is only known to the container, that comes from the player
    codedAspects->transfer = C2Color::TRANSFER_UNSPECIFIED;
    return true;
}

// h96: finds the parameter sets in front of the first slice, start codes included. Empty if they
// are not complete.
std::vector<uint8_t> parameterSets(const uint8_t* data, size_t size, VideoCodec codec) {
    const uint8_t* const end = data + size;
    const uint8_t* first = nullptr;
    const uint8_t* last = nullptr;
    const unsigned all = codec == VideoCodec::HEVC ? 7 : 3;
    unsigned seen = 0;

    for (const uint8_t* p = data; p + 3 < end;) {
        if (p[0] != 0 || p[1] != 0 || p[2] != 1) {
            ++p;
            continue;
        }
        const unsigned type = codec == VideoCodec::HEVC ? (p[3] >> 1) & 0x3f : p[3] & 0x1f;
        const uint8_t* const code = p > data && p[-1] == 0 ? p - 1 : p;
        unsigned bit = 0;
        if (codec == VideoCodec::HEVC) {
            if (type >= 32 && type <= 34) bit = 1u << (type - 32);  // VPS, SPS, PPS
        } else if (type == 7 || type == 8) {
            bit = 1u << (type - 7);  // SPS, PPS
        }
        if (bit) {
            if (!first) first = code;
            seen |= bit;
        } else if (first) {
            last = code;
            break;
        } else if (codec == VideoCodec::HEVC ? type < 32 : type >= 1 && type <= 5) {
            break;  // a slice, the usual case
        }
        p += 3;
    }
    if (seen != all) return {};
    return std::vector<uint8_t>(first, last ? last : end);
}

// h96: does this SEI contain a recovery point? With x264's --intra-refresh there are no key pictures.
bool hasRecoveryPoint(const uint8_t* p, const uint8_t* end) {
    while (p + 2 < end && !(p[0] == 0x80 && p[1] == 0)) {
        unsigned type = 0, size = 0;
        while (p < end && *p == 0xff) type += *p++;
        if (p < end) type += *p++;
        while (p < end && *p == 0xff) size += *p++;
        if (p < end) size += *p++;
        if (type == 6) return true;
        if (size > static_cast<size_t>(end - p)) break;
        p += size;
    }
    return false;
}

// h96: can decoding begin with this packet? Broadcast H.264 often has no IDR pictures, only I ones.
bool isKeyPicture(const uint8_t* data, size_t size, VideoCodec codec) {
    if (codec == VideoCodec::VP9) {
        // frame_marker 10, profile, show_existing_frame, frame_type (0 is a key picture)
        return size > 0 && (data[0] & 0xcc) == 0x80;
    }
    if (codec == VideoCodec::VP8) return size > 0 && !(data[0] & 1);
    for (size_t i = 0; i + 4 < size; ++i) {
        if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) continue;
        if (codec == VideoCodec::HEVC) {
            const unsigned type = (data[i + 3] >> 1) & 0x3f;
            if (type < 32) return type >= 16 && type <= 21;
        } else {
            const unsigned type = data[i + 3] & 0x1f;
            if (type == 5) return true;
            if (type == 6 && hasRecoveryPoint(data + i + 4, data + size)) return true;
            if (type >= 1 && type <= 4) {
                ABitReader br(data + i + 4, std::min<size_t>(size - i - 4, 16));
                uint32_t firstMb, sliceType;
                return NalParser::parseUE(&br, &firstMb) && NalParser::parseUE(&br, &sliceType) &&
                       sliceType % 5 == 2;
            }
        }
        i += 3;
    }
    return false;
}

bool isWorkDone(const C2Work& work) {
    const int32_t bitstreamId = frameIndexToBitstreamId(work.input.ordinal.frameIndex);

    // Exception: EOS work should be processed by reportEOSWork().
    // Always return false here no matter the work is actually done.
    if (work.input.flags & C2FrameData::FLAG_END_OF_STREAM) return false;

    // Work is done when all conditions meet:
    // 1. mDecoder has released the work's input buffer.
    // 2. mDecoder has returned the work's output buffer in normal case,
    //    or the input buffer is CSD, or we decide to drop the frame.
    bool inputReleased = (work.input.buffers.front() == nullptr);
    bool outputReturned = !work.worklets.front()->output.buffers.empty();
    bool ignoreOutput = (work.input.flags & C2FrameData::FLAG_CODEC_CONFIG) ||
                        (work.worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
    ALOGV("work(%d): inputReleased: %d, outputReturned: %d, ignoreOutput: %d", bitstreamId,
          inputReleased, outputReturned, ignoreOutput);
    return inputReleased && (outputReturned || ignoreOutput);
}

bool isNoShowFrameWork(const C2Work& work, const C2WorkOrdinalStruct& currOrdinal) {
    // We consider Work contains no-show frame when all conditions meet:
    // 1. Work's ordinal is smaller than current ordinal.
    // 2. Work's output buffer is not returned.
    // 3. Work is not EOS, CSD, or marked with dropped frame.
    bool smallOrdinal = (work.input.ordinal.timestamp < currOrdinal.timestamp) &&
                        (work.input.ordinal.frameIndex < currOrdinal.frameIndex);
    bool outputReturned = !work.worklets.front()->output.buffers.empty();
    bool specialWork = (work.input.flags & C2FrameData::FLAG_END_OF_STREAM) ||
                       (work.input.flags & C2FrameData::FLAG_CODEC_CONFIG) ||
                       (work.worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
    return smallOrdinal && !outputReturned && !specialWork;
}

}  // namespace

DecodeComponent::DecodeComponent(uint32_t debugStreamId, const std::string& name, c2_node_id_t id,
                                 const std::shared_ptr<DecodeInterface>& intfImpl)
      : mDebugStreamId(debugStreamId),
        mIntfImpl(intfImpl),
        mIntf(std::make_shared<SimpleInterface<DecodeInterface>>(name.c_str(), id, mIntfImpl)) {
    ALOGV("%s(%s)", __func__, name.c_str());
    mIsSecure = name.find(".secure") != std::string::npos;
}

DecodeComponent::~DecodeComponent() {
    ALOGV("%s()", __func__);
    if (mDecoderThread.IsRunning() && !mDecoderTaskRunner->RunsTasksInCurrentSequence()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::releaseTask, mWeakThis));
        mDecoderThread.Stop();
    }
    ALOGV("%s() done", __func__);
}

c2_status_t DecodeComponent::start() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::STOPPED) {
        ALOGE("Could not start at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    if (!mDecoderThread.Start()) {
        ALOGE("Decoder thread failed to start.");
        return C2_CORRUPTED;
    }
    mDecoderTaskRunner = mDecoderThread.task_runner();
    mWeakThis = mWeakThisFactory.GetWeakPtr();

    c2_status_t status = C2_CORRUPTED;
    ::base::WaitableEvent done;
    mDecoderTaskRunner->PostTask(
            FROM_HERE, ::base::BindOnce(&DecodeComponent::startTask, mWeakThis,
                                        ::base::Unretained(&status), ::base::Unretained(&done)));
    done.Wait();

    if (status == C2_OK) mComponentState.store(ComponentState::RUNNING);
    return status;
}

std::unique_ptr<VideoFramePool> DecodeComponent::getVideoFramePool(const ui::Size& size,
                                                                   HalPixelFormat pixelFormat,
                                                                   size_t numBuffers) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto sharedThis = weak_from_this().lock();
    if (sharedThis == nullptr) {
        ALOGE("%s(): DecodeComponent instance is destroyed.", __func__);
        return nullptr;
    }

    // (b/157113946): Prevent malicious dynamic resolution change exhausts system memory.
    constexpr int kMaximumSupportedArea = 4096 * 4096;
    if (getArea(size).value_or(INT_MAX) > kMaximumSupportedArea) {
        ALOGE("The output size (%dx%d) is larger than supported size (4096x4096)", size.width,
              size.height);
        reportError(C2_BAD_VALUE);
        return nullptr;
    }

    // Get block pool ID configured from the client.
    auto poolId = mIntfImpl->getBlockPoolId();
    ALOGI("Using C2BlockPool ID = %" PRIu64 " for allocating output buffers", poolId);
    std::shared_ptr<C2BlockPool> blockPool;
    auto status = GetCodec2BlockPool(poolId, std::move(sharedThis), &blockPool);
    if (status != C2_OK) {
        ALOGE("Graphic block allocator is invalid: %d", status);
        reportError(status);
        return nullptr;
    }

    return VideoFramePool::Create(std::move(blockPool), numBuffers, size, pixelFormat, mIsSecure,
                                  mDecoderTaskRunner);
}

c2_status_t DecodeComponent::stop() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING && currentState != ComponentState::ERROR) {
        ALOGE("Could not stop at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    if (mDecoderThread.IsRunning()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::stopTask, mWeakThis));
        mDecoderThread.Stop();
        mDecoderTaskRunner = nullptr;
    }

    mComponentState.store(ComponentState::STOPPED);
    return C2_OK;
}

void DecodeComponent::stopTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    reportAbandonedWorks();
    mIsDraining = false;
    mRecovering = mHadPicture = mWatching = mCsdChanged = false;
    waitForKeyPicture();
    mRecoveries = 0;
    /* h96 18.09: RUNNING -> STOPPED - это граница СЕССИИ. Seek-flush обязан
     * сохранить серию (flushTask), stop - обязан её выбросить: CCodec
     * переиспользует ЭТОТ ЖЕ объект между stop()/configure()/start()
     * (CCodec.cpp:2266-2329 и 2157-2171). Если серия осталась "открытой"
     * (stop сразу после CSD, до первого кадра), SPS следующей сессии
     * допишется к старой серии вместо замены. */
    clearCsdRun("stopTask");

    releaseTask();
}

c2_status_t DecodeComponent::reset() {
    ALOGV("%s()", __func__);
    auto currentState = mComponentState.load();

    if (currentState == ComponentState::STOPPED)
        return C2_OK;

    return stop();
}

c2_status_t DecodeComponent::release() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    if (mDecoderThread.IsRunning()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::releaseTask, mWeakThis));
        mDecoderThread.Stop();
        mDecoderTaskRunner = nullptr;
    }

    mComponentState.store(ComponentState::RELEASED);
    return C2_OK;
}

void DecodeComponent::releaseTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mWeakThisFactory.InvalidateWeakPtrs();
    mDecoder = nullptr;
    // release() приходит сюда МИМО stopTask() (см. DecodeComponent::release()).
    clearCsdRun("releaseTask");
}

c2_status_t DecodeComponent::setListener_vb(const std::shared_ptr<C2Component::Listener>& listener,
                                            c2_blocking_t mayBlock) {
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState == ComponentState::RELEASED ||
        (currentState == ComponentState::RUNNING && listener)) {
        ALOGE("Could not set listener at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }
    if (currentState == ComponentState::RUNNING && mayBlock != C2_MAY_BLOCK) {
        ALOGE("Could not set listener at %s state non-blocking",
              ComponentStateToString(currentState));
        return C2_BLOCKING;
    }

    // If the decoder thread is not running it's safe to update the listener directly.
    if (!mDecoderThread.IsRunning()) {
        mListener = listener;
        return C2_OK;
    }

    ::base::WaitableEvent done;
    mDecoderTaskRunner->PostTask(
            FROM_HERE, ::base::Bind(&DecodeComponent::setListenerTask, mWeakThis, listener, &done));
    done.Wait();
    return C2_OK;
}

void DecodeComponent::setListenerTask(const std::shared_ptr<Listener>& listener,
                                      ::base::WaitableEvent* done) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mListener = listener;
    done->Signal();
}

c2_status_t DecodeComponent::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not queue at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    while (!items->empty()) {
        if (ATRACE_ENABLED()) {
            const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
            ATRACE_ASYNC_BEGIN(atraceLabel.c_str(),
                               items->front()->input.ordinal.frameIndex.peekull());
        }

        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::queueTask, mWeakThis,
                                                      std::move(items->front())));
        items->pop_front();
    }
    return C2_OK;
}

void DecodeComponent::queueTask(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOGV("%s(): flags=0x%x, index=%llu, timestamp=%llu", __func__, work->input.flags,
          work->input.ordinal.frameIndex.peekull(), work->input.ordinal.timestamp.peekull());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (work->worklets.size() != 1u || work->input.buffers.size() > 1u) {
        ALOGE("Invalid work: worklets.size()=%zu, input.buffers.size()=%zu", work->worklets.size(),
              work->input.buffers.size());
        work->result = C2_CORRUPTED;
        reportWork(std::move(work));
        return;
    }

    work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    if (work->input.buffers.empty()) {
        // Client may queue a work with no input buffer for either it's EOS or empty CSD, otherwise
        // every work must have one input buffer.
        if ((work->input.flags & C2FrameData::FLAG_END_OF_STREAM) == 0 &&
            (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) == 0) {
            ALOGE("Invalid work: work with no input buffer should be EOS or CSD.");
            reportError(C2_BAD_VALUE);
            return;
        }

        // Emplace a nullptr to unify the check for work done.
        ALOGV("Got a work with no input buffer! Emplace a nullptr inside.");
        work->input.buffers.emplace_back(nullptr);
    }

    mPendingWorks.push(std::move(work));
    pumpPendingWorks();
}

void DecodeComponent::pumpPendingWorks() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGW("Could not pump C2Work at state: %s", ComponentStateToString(currentState));
        return;
    }

    while (!mPendingWorks.empty() && !mIsDraining && !mRecovering) {
        std::unique_ptr<C2Work> pendingWork(std::move(mPendingWorks.front()));
        mPendingWorks.pop();

        const int32_t bitstreamId = frameIndexToBitstreamId(pendingWork->input.ordinal.frameIndex);
        const bool isCSDWork = pendingWork->input.flags & C2FrameData::FLAG_CODEC_CONFIG;
        const bool isEmptyWork = pendingWork->input.buffers.front() == nullptr;
        const bool isEOSWork = pendingWork->input.flags & C2FrameData::FLAG_END_OF_STREAM;
        const C2Work* work = pendingWork.get();
        ALOGV("Process C2Work bitstreamId=%d isCSDWork=%d, isEmptyWork=%d", bitstreamId, isCSDWork,
              isEmptyWork);

        // h96: insert() had destroyed the work when the number was there already, and |work| was
        // used below.
        auto res = mWorksAtDecoder.try_emplace(bitstreamId, std::move(pendingWork));
        if (!res.second) {
            ALOGE("bitstreamId %d is at the decoder already", bitstreamId);
            reportError(C2_CORRUPTED);
            return;
        }

        if (!isEmptyWork) {
            if (isCSDWork) {
                processCSDWork(bitstreamId, work);
            } else {
                processWork(bitstreamId, work);
            }
        }

        if (isEOSWork) {
            mDecoder->drain(
                    ::base::BindOnce(&DecodeComponent::onDrainDone, mWeakThis, ++mDrainId));
            mIsDraining = true;
        }

        // Directly report the empty CSD work as finished.
        if (isCSDWork && isEmptyWork) reportWorkIfFinished(bitstreamId);
    }
    watchForStarvation();
}

void DecodeComponent::processCSDWork(const int32_t bitstreamId, const C2Work* work) {
    // If input.buffers is not empty, the buffer should have meaningful content inside.
    C2ConstLinearBlock linearBlock = work->input.buffers.front()->data().linearBlocks().front();
    ALOG_ASSERT(linearBlock.size() > 0u, "Input buffer of work(%d) is empty.", bitstreamId);

    if (mIntfImpl->getVideoCodec() == VideoCodec::VP9) {
        // The VP9 decoder does not support and does not need the Codec Specific Data (CSD):
        // https://www.webmproject.org/docs/container/#vp9-codec-feature-metadata-codecprivate.
        // The most of its content (profile, level, bit depth and chroma subsampling)
        // can be extracted directly from VP9 bitstream. Ignore CSD if it was passed.
        // h96: without its input buffer, a work that has one is never finished.
        mWorksAtDecoder[bitstreamId]->input.buffers.front().reset();
        reportWorkIfFinished(bitstreamId);
        return;
    } else if ((!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::H264) ||
               mIntfImpl->getVideoCodec() == VideoCodec::HEVC) {
        // Try to parse color aspects from bitstream for CSD work of non-secure H264 codec or HEVC
        // codec (HEVC will only be CENCv3 which is parseable for secure).
        C2StreamColorAspectsInfo::input codedAspects = {0u};
        if (parseCodedColorAspects(linearBlock, mIntfImpl->getVideoCodec(), &codedAspects) &&
            !setCodedColorAspects(&codedAspects, *work)) {
            return;
        }
        cacheCsd(linearBlock);
    }

    processWorkBuffer(bitstreamId, linearBlock);
}

bool DecodeComponent::setCodedColorAspects(C2StreamColorAspectsInfo::input* codedAspects,
                                           const C2Work& work) {
    std::vector<std::unique_ptr<C2SettingResult>> failures;
    c2_status_t status = mIntfImpl->config({codedAspects}, C2_MAY_BLOCK, &failures);
    if (status != C2_OK) {
        ALOGE("Failed to config color aspects to interface: %d", status);
        reportError(status);
        return false;
    }
    // Record current frame index, color aspects should be updated only for output
    // buffers whose frame indices are not less than this one.
    mPendingColorAspectsChange = true;
    mPendingColorAspectsChangeFrameIndex = work.input.ordinal.frameIndex.peeku();
    return true;
}

void DecodeComponent::processWork(const int32_t bitstreamId, const C2Work* work) {
    // If input.buffers is not empty, the buffer should have meaningful content inside.
    C2ConstLinearBlock linearBlock = work->input.buffers.front()->data().linearBlocks().front();
    ALOG_ASSERT(linearBlock.size() > 0u, "Input buffer of work(%d) is empty.", bitstreamId);

    mCsdRunOpen = false;  // h96: обычный кадр закрывает серию CSD -> следующий CSD начнёт новую
    cacheInBandCsd(linearBlock);
    if (mWaitForKey) {
        C2ReadView view = linearBlock.map().get();
        if (view.error() == C2_OK && view.data() && mSkipped < kMaxSkippedPackets &&
            !isKeyPicture(view.data(), view.capacity(), *mIntfImpl->getVideoCodec())) {
            ++mSkipped;
            dropWork(bitstreamId);
            return;
        }
        if (mSkipped) ALOGI("h96: %d packets in front of the first key picture", mSkipped);
        mWaitForKey = false;
        if (mCsdChanged) replayCsd();  // only now: the packets left out may have brought new ones
    }
    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::VP9) {
        C2StreamColorAspectsInfo::input codedAspects = {0u};
        C2ReadView view = linearBlock.map().get();
        if (view.error() == C2_OK && view.data() &&
            parseVp9ColorAspects(view.data(), view.capacity(), &codedAspects) &&
            (!mVp9ColorAspects || *mVp9ColorAspects != codedAspects)) {
            mVp9ColorAspects = std::make_unique<C2StreamColorAspectsInfo::input>(codedAspects);
            if (!setCodedColorAspects(&codedAspects, *work)) return;
        }
    }
    processWorkBuffer(bitstreamId, linearBlock,
                      static_cast<int64_t>(work->input.ordinal.timestamp.peekll()));
}

/* h96 18.09: копия БАЙТОВ CSD. Новая серия (после обычных кадров) заменяет
 * старую; внутри серии блоки копятся по порядку: SPS, PPS[, PPS...]. */
void DecodeComponent::cacheCsd(const C2ConstLinearBlock& linearBlock) {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    C2ReadView view = linearBlock.map().get();
    if (view.error() != C2_OK || view.capacity() == 0u) {
        ALOGE("h96: cannot map CSD block (err=%d, cap=%u), CSD run not updated", view.error(),
              view.capacity());
        return;
    }

    if (!mCsdRunOpen) {
        mCsdRunBytes.clear();
        mCsdRunBlocks.clear();
    }
    mCsdRunOpen = true;
    mCsdRunBytes.emplace_back(view.data(), view.data() + view.capacity());
    mCsdRunBlocks.clear();  // собрать заново вместе с новым элементом
    buildCsdBlocks();       // заранее, чтобы seek не платил за аллокацию
    ALOGI("h96: CSD cached, run=%zu blocks, last=%u bytes", mCsdRunBytes.size(), view.capacity());
}

/* Пересобирает |mCsdRunBlocks| из |mCsdRunBytes| в BASIC_LINEAR-пуле, которым
 * владеем мы. V4L2Decoder всё равно копирует байты в MMAP-буфер драйвера
 * (V4L2Decoder.cpp:532-544), так что любая линейная аллокация подходит. */
void DecodeComponent::waitForKeyPicture() {
    mWaitForKey = true;
    mSkipped = 0;
}

void DecodeComponent::replayCsd() {
    mCsdChanged = false;
    /* h96 03.09 (H3): драйвер meson-vdec на flush делает полный teardown (прошивка,
     * SPS/PPS теряются), а CCodec пересылает CSD только из flushedWork, которого мы не
     * даём. Для DASH avc1/hvc1 (YouTube AVC) после seek приходили одни слайсы - ни
     * кадров, ни SOURCE_CHANGE. Повторяем последний CSD первым же буфером. */
    if (!mCsdRunBytes.empty() && (mIntfImpl->getVideoCodec() == VideoCodec::H264 ||
                                  mIntfImpl->getVideoCodec() == VideoCodec::HEVC)) {
        /* h96 16.09: повторяем ВСЮ серию CSD (SPS, потом PPS[, ...]) в исходном
         * порядке. id = -2, -3, ... - отрицательные, никогда не совпадут с
         * frameIndex настоящих AU. Это ровно стартовая последовательность,
         * которую firmware принимает (два CSD-work -> src_change за ~5 мс). */
        if (!buildCsdBlocks()) {
            ALOGE("h96: CSD replay skipped, %zu blocks unavailable", mCsdRunBytes.size());
        }
        int32_t replayId = -2;
        for (const C2ConstLinearBlock& csd : mCsdRunBlocks) {
            mDecoder->decode(std::make_unique<ConstBitstreamBuffer>(replayId, csd,
                                                                    csd.offset(), csd.size()),
                             ::base::BindOnce([](VideoDecoder::DecodeStatus) {}));
            ALOGV("h96: CSD replayed after flush id=%d size=%zu", replayId, csd.size());
            --replayId;
        }
    }
}

// h96 25.12.2026: a player that changes the quality without a new decoder sends the parameter sets
// of the new stream in front of its first picture. After a seek these are to be repeated, not those
// the decoder was started with.
void DecodeComponent::cacheInBandCsd(const C2ConstLinearBlock& linearBlock) {
    const std::optional<VideoCodec> codec = mIntfImpl->getVideoCodec();
    if (mIsSecure || (codec != VideoCodec::H264 && codec != VideoCodec::HEVC)) return;

    C2ReadView view = linearBlock.map().get();
    if (view.error() != C2_OK || !view.data()) return;
    std::vector<uint8_t> sets = parameterSets(view.data(), view.capacity(), *codec);
    if (sets.empty() || (mCsdRunBytes.size() == 1 && mCsdRunBytes[0] == sets)) return;

    mCsdRunBytes.clear();
    mCsdRunBytes.push_back(std::move(sets));
    mCsdRunBlocks.clear();
    buildCsdBlocks();
    mCsdChanged = true;
    ALOGI("h96: CSD cached from the stream, %zu bytes", mCsdRunBytes[0].size());
}

bool DecodeComponent::buildCsdBlocks() {
    if (mCsdRunBlocks.size() == mCsdRunBytes.size()) return true;

    if (!mCsdBlockPool) {
        c2_status_t status = GetCodec2BlockPool(C2BlockPool::BASIC_LINEAR, nullptr, &mCsdBlockPool);
        if (status != C2_OK || !mCsdBlockPool) {
            ALOGE("h96: no BASIC_LINEAR pool for CSD replay: %d", status);
            mCsdBlockPool = nullptr;
            return false;
        }
    }

    mCsdRunBlocks.clear();
    C2MemoryUsage usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    for (const std::vector<uint8_t>& csd : mCsdRunBytes) {
        std::shared_ptr<C2LinearBlock> block;
        c2_status_t status = mCsdBlockPool->fetchLinearBlock(csd.size(), usage, &block);
        if (status != C2_OK || !block) {
            ALOGE("h96: fetchLinearBlock(%zu) for CSD replay failed: %d", csd.size(), status);
            mCsdRunBlocks.clear();
            return false;
        }
        C2WriteView wView = block->map().get();
        if (wView.error() != C2_OK) {
            ALOGE("h96: cannot map CSD replay block: %d", wView.error());
            mCsdRunBlocks.clear();
            return false;
        }
        memcpy(wView.data(), csd.data(), csd.size());
        mCsdRunBlocks.push_back(block->share(0u, csd.size(), C2Fence()));
    }
    return true;
}

void DecodeComponent::clearCsdRun(const char* reason) {
    if (!mCsdRunBytes.empty() || mCsdRunOpen) {
        ALOGI("h96: CSD run cleared at session boundary (%s): %zu blocks dropped", reason,
              mCsdRunBytes.size());
    }
    mCsdRunBytes.clear();
    mCsdRunBlocks.clear();
    mCsdRunOpen = false;
    mCsdBlockPool = nullptr;
}

void DecodeComponent::processWorkBuffer(const int32_t bitstreamId,
                                        const C2ConstLinearBlock& linearBlock,
                                        int64_t timestampUs) {
    std::unique_ptr<ConstBitstreamBuffer> buffer = std::make_unique<ConstBitstreamBuffer>(
            bitstreamId, linearBlock, linearBlock.offset(), linearBlock.size());
    if (!buffer) {
        reportError(C2_CORRUPTED);
        return;
    }
    buffer->timestampUs = timestampUs;
    mDecoder->decode(std::move(buffer),
                     ::base::BindOnce(&DecodeComponent::onDecodeDone, mWeakThis, bitstreamId));
}

void DecodeComponent::onDecodeDone(int32_t bitstreamId, VideoDecoder::DecodeStatus status) {
    ATRACE_CALL();
    ALOGV("%s(bitstreamId=%d, status=%s)", __func__, bitstreamId,
          VideoDecoder::DecodeStatusToString(status));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) return;  // h96: abandoned or dropped
    C2Work* work = it->second.get();

    switch (status) {
    case VideoDecoder::DecodeStatus::kAborted:
        // h96: the decoder has not taken it yet, recoverTask() sends it again
        if (mRecovering) return;
        work->input.buffers.front().reset();
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(
                work->worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
        mOutputBitstreamIds.push(bitstreamId);

        pumpReportWork();
        return;

    case VideoDecoder::DecodeStatus::kError:
        reportError(C2_CORRUPTED);
        return;

    case VideoDecoder::DecodeStatus::kOk:
        // Release the input buffer.
        work->input.buffers.front().reset();

        // CSD Work doesn't have output buffer, the corresponding onOutputFrameReady() won't be
        // called. Push the bitstreamId here.
        // h96: not with the end of the stream in it, reportEOSWork() does that
        if ((work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) &&
            !(work->input.flags & C2FrameData::FLAG_END_OF_STREAM))
            mOutputBitstreamIds.push(bitstreamId);

        pumpReportWork();
        return;
    }
}

void DecodeComponent::onOutputFrameReady(std::unique_ptr<VideoFrame> frame) {
    ALOGV("%s(bitstreamId=%d)", __func__, frame->getBitstreamId());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    const int32_t bitstreamId = frame->getBitstreamId();
    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) {
        // h96: this ended the playback. One picture less is not that bad.
        ALOGW("Work with bitstreamId=%d not found, picture dropped", bitstreamId);
        return;
    }
    C2Work* work = it->second.get();
    mHadPicture = true;
    ++mPictureCount;
    mRecoveries = 0;

    C2ConstGraphicBlock constBlock = std::move(frame)->getGraphicBlock();
    std::shared_ptr<C2Buffer> buffer = C2Buffer::CreateGraphicBuffer(std::move(constBlock));
    if (mPendingColorAspectsChange &&
        work->input.ordinal.frameIndex.peeku() >= mPendingColorAspectsChangeFrameIndex) {
        mIntfImpl->queryColorAspects(&mCurrentColorAspects);
        mPendingColorAspectsChange = false;
    }
    if (mCurrentColorAspects) {
        buffer->setInfo(mCurrentColorAspects);
    }
    if (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) {
        // h96: with B pictures the last packet is not the last picture, but its work must be the
        // last one. So the picture goes ahead in a work of its own.
        std::unique_ptr<C2Work> ahead = std::make_unique<C2Work>();
        ahead->input.ordinal = work->input.ordinal;
        ahead->worklets.emplace_back(std::make_unique<C2Worklet>());
        C2FrameData& output = ahead->worklets.front()->output;
        output.flags = C2FrameData::FLAG_INCOMPLETE;
        output.ordinal = work->input.ordinal;
        output.buffers.emplace_back(std::move(buffer));
        ahead->workletsProcessed = 1;
        ahead->result = C2_OK;
        reportWork(std::move(ahead));
        return;
    }
    work->worklets.front()->output.buffers.emplace_back(std::move(buffer));

    // Check no-show frame by timestamps for VP8/VP9 cases before reporting the current work.
    if (mIntfImpl->getVideoCodec() == VideoCodec::VP8 ||
        mIntfImpl->getVideoCodec() == VideoCodec::VP9) {
        detectNoShowFrameWorksAndReportIfFinished(work->input.ordinal);
    }

    mOutputBitstreamIds.push(bitstreamId);
    pumpReportWork();
}

// h96 25.12.2026: a packet that is damaged, or lies before the first key picture, gives no picture.
// Nobody tells us, so its work was never finished, and with 24 of them the player got no more
// input and stood still for good. From outside such a packet looks like one whose picture has to
// wait for later ones. So act only when nothing moves any more: the decoder has taken everything,
// there is room for a picture, but none has come for a while.
void DecodeComponent::watchForStarvation() {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (mWatching || mWorksAtDecoder.size() <= kMaxReorderedPictures) return;
    mWatching = true;
    mDecoderTaskRunner->PostDelayedTask(
            FROM_HERE,
            ::base::BindOnce(&DecodeComponent::checkForStarvation, mWeakThis, mPictureCount),
            kStarvationCheck);
}

void DecodeComponent::checkForStarvation(uint64_t pictureCount) {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mWatching = false;
    if (mRecovering || mIsDraining || mWorksAtDecoder.size() <= kMaxReorderedPictures) return;
    if (pictureCount == mPictureCount && mPendingWorks.empty() && mDecoder->isIdle()) {
        // The newest ones may still be waiting for their turn, if there was a beginning at all.
        const size_t keep = mHadPicture ? kMaxReorderedPictures : 0;
        std::vector<int32_t> lost;
        for (const auto& kv : mWorksAtDecoder) {
            if (mWorksAtDecoder.size() - lost.size() <= keep) break;
            lost.push_back(kv.first);
        }
        ALOGW("h96: %zu packets without a picture", lost.size());
        for (const int32_t bitstreamId : lost) dropWork(bitstreamId);
    }
    watchForStarvation();
}

void DecodeComponent::detectNoShowFrameWorksAndReportIfFinished(
        const C2WorkOrdinalStruct& currOrdinal) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    std::vector<int32_t> noShowFrameBitstreamIds;
    for (auto& kv : mWorksAtDecoder) {
        const int32_t bitstreamId = kv.first;
        const C2Work* work = kv.second.get();

        // A work in mWorksAtDecoder would be considered to have no-show frame if there is no
        // corresponding output buffer returned while the one of the work with latter timestamp is
        // already returned. (VD is outputted in display order.)
        if (isNoShowFrameWork(*work, currOrdinal)) {
            work->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;

            // We need to call reportWorkIfFinished() for all detected no-show frame works. However,
            // we should do it after the detection loop since reportWorkIfFinished() may erase
            // entries in |mWorksAtDecoder|.
            noShowFrameBitstreamIds.push_back(bitstreamId);
            ALOGV("Detected no-show frame work index=%llu timestamp=%llu",
                  work->input.ordinal.frameIndex.peekull(),
                  work->input.ordinal.timestamp.peekull());
        }
    }

    // Try to report works with no-show frame.
    for (const int32_t bitstreamId : noShowFrameBitstreamIds) reportWorkIfFinished(bitstreamId);
}

void DecodeComponent::pumpReportWork() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    while (!mOutputBitstreamIds.empty()) {
        if (!reportWorkIfFinished(mOutputBitstreamIds.front())) break;
        mOutputBitstreamIds.pop();
    }
}

bool DecodeComponent::reportWorkIfFinished(int32_t bitstreamId) {
    ATRACE_CALL();
    ALOGV("%s(bitstreamId = %d)", __func__, bitstreamId);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    // EOS work will not be reported here. reportEOSWork() does it.
    if (mIsDraining && mWorksAtDecoder.size() == 1u) {
        ALOGV("work(bitstreamId = %d) is EOS Work.", bitstreamId);
        return false;
    }

    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) {
        ALOGI("work(bitstreamId = %d) is dropped, skip.", bitstreamId);
        return true;
    }

    if (!isWorkDone(*(it->second))) {
        ALOGV("work(bitstreamId = %d) is not done yet.", bitstreamId);
        return false;
    }

    std::unique_ptr<C2Work> work = std::move(it->second);
    mWorksAtDecoder.erase(it);

    work->result = C2_OK;
    work->workletsProcessed = static_cast<uint32_t>(work->worklets.size());
    // A work with neither flags nor output buffer would be treated as no-corresponding
    // output by C2 framework, and regain pipeline capacity immediately.
    if (work->worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME)
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);

    return reportWork(std::move(work));
}

bool DecodeComponent::reportEOSWork() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    const auto it =
            std::find_if(mWorksAtDecoder.begin(), mWorksAtDecoder.end(), [](const auto& kv) {
                return kv.second->input.flags & C2FrameData::FLAG_END_OF_STREAM;
            });
    if (it == mWorksAtDecoder.end()) {
        ALOGE("Failed to find EOS work.");
        return false;
    }

    std::unique_ptr<C2Work> eosWork(std::move(it->second));
    mWorksAtDecoder.erase(it);

    eosWork->result = C2_OK;
    eosWork->workletsProcessed = static_cast<uint32_t>(eosWork->worklets.size());
    eosWork->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
    if (!eosWork->input.buffers.empty()) eosWork->input.buffers.front().reset();

    if (!mWorksAtDecoder.empty()) {
        ALOGW("There are remaining works except EOS work. abandon them.");
        for (const auto& kv : mWorksAtDecoder) {
            ALOGW("bitstreamId(%d) => Work index=%llu, timestamp=%llu", kv.first,
                  kv.second->input.ordinal.frameIndex.peekull(),
                  kv.second->input.ordinal.timestamp.peekull());
        }
        reportAbandonedWorks();
    }

    return reportWork(std::move(eosWork));
}

bool DecodeComponent::reportWork(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOGV("%s(work=%llu)", __func__, work->input.ordinal.frameIndex.peekull());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (!mListener) {
        ALOGE("mListener is nullptr, setListener_vb() not called?");
        return false;
    }

    if (ATRACE_ENABLED()) {
        const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
        ATRACE_ASYNC_END(atraceLabel.c_str(), work->input.ordinal.frameIndex.peekull());
    }
    std::list<std::unique_ptr<C2Work>> finishedWorks;
    finishedWorks.emplace_back(std::move(work));
    mListener->onWorkDone_nb(weak_from_this(), std::move(finishedWorks));
    return true;
}

c2_status_t DecodeComponent::flush_sm(flush_mode_t mode,
                                      std::list<std::unique_ptr<C2Work>>* const /* flushedWork */) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not flush at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }
    if (mode != FLUSH_COMPONENT) {
        return C2_OMITTED;  // Tunneling is not supported by now
    }

    mDecoderTaskRunner->PostTask(FROM_HERE,
                                 ::base::BindOnce(&DecodeComponent::flushTask, mWeakThis));
    return C2_OK;
}

void DecodeComponent::flushTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (mRecovering) {
        // h96: recoverTask() would come too late, the works are needed for the callbacks of those
        // packets that the decoder has not taken.
        mRecovering = false;
        if (!mDecoder->recover()) reportError(C2_CORRUPTED);
    } else {
        mDecoder->flush();
    }
    ++mDrainId;  // h96: onDrainDone() may be on its way already
    reportAbandonedWorks();

    replayCsd();
    waitForKeyPicture();

    // Pending EOS work will be abandoned here due to component flush if any.
    mIsDraining = false;
}

void DecodeComponent::reportAbandonedWorks() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    // h96: these numbers belong to works that are gone now. One of them at the front held up all
    // the others.
    std::queue<int32_t>().swap(mOutputBitstreamIds);

    std::list<std::unique_ptr<C2Work>> abandonedWorks;
    while (!mPendingWorks.empty()) {
        abandonedWorks.emplace_back(std::move(mPendingWorks.front()));
        mPendingWorks.pop();
    }
    for (auto& kv : mWorksAtDecoder) {
        abandonedWorks.emplace_back(std::move(kv.second));
    }
    mWorksAtDecoder.clear();

    for (auto& work : abandonedWorks) {
        // TODO: correlate the definition of flushed work result to framework.
        work->result = C2_NOT_FOUND;
        // When the work is abandoned, buffer in input.buffers shall reset by component.
        if (!work->input.buffers.empty()) {
            work->input.buffers.front().reset();
        }

        if (ATRACE_ENABLED()) {
            const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
            ATRACE_ASYNC_END(atraceLabel.c_str(), work->input.ordinal.frameIndex.peekull());
        }
    }
    if (!abandonedWorks.empty()) {
        if (!mListener) {
            ALOGE("mListener is nullptr, setListener_vb() not called?");
            return;
        }
        mListener->onWorkDone_nb(weak_from_this(), std::move(abandonedWorks));
    }
}

c2_status_t DecodeComponent::drain_nb(drain_mode_t mode) {
    ALOGV("%s(mode=%u)", __func__, mode);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not drain at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    switch (mode) {
    case DRAIN_CHAIN:
        return C2_OMITTED;  // Tunneling is not supported.

    case DRAIN_COMPONENT_NO_EOS:
        return C2_OK;  // Do nothing special.

    case DRAIN_COMPONENT_WITH_EOS:
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::drainTask, mWeakThis));
        return C2_OK;
    }
}

void DecodeComponent::drainTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (!mPendingWorks.empty()) {
        ALOGV("Set EOS flag at last queued work.");
        auto& flags = mPendingWorks.back()->input.flags;
        flags = static_cast<C2FrameData::flags_t>(flags | C2FrameData::FLAG_END_OF_STREAM);
        return;
    }

    if (!mWorksAtDecoder.empty()) {
        ALOGV("Drain the pending works at the decoder.");
        mDecoder->drain(::base::BindOnce(&DecodeComponent::onDrainDone, mWeakThis, ++mDrainId));
        mIsDraining = true;
    }
}

void DecodeComponent::onDrainDone(uint32_t id, VideoDecoder::DecodeStatus status) {
    ALOGV("%s(status=%s)", __func__, VideoDecoder::DecodeStatusToString(status));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    // h96: from before a flush, its work is gone. It ended the playback, or the next stream.
    if (id != mDrainId) return;

    switch (status) {
    case VideoDecoder::DecodeStatus::kAborted:
        return;

    case VideoDecoder::DecodeStatus::kError:
        reportError(C2_CORRUPTED);
        return;

    case VideoDecoder::DecodeStatus::kOk:
        mIsDraining = false;
        if (!reportEOSWork()) {
            reportError(C2_CORRUPTED);
            return;
        }

        mDecoderTaskRunner->PostTask(
                FROM_HERE, ::base::BindOnce(&DecodeComponent::pumpPendingWorks, mWeakThis));
        return;
    }
}

// h96 25.12.2026: the driver gives up when a stream is damaged badly, H.264 for a single wrong picture.
// For most players an error is the end of the video. A software decoder shows a few bad pictures
// and goes on, so do nearly the same: start again, and leave out what comes before the next key
// picture.
void DecodeComponent::onDecoderError() {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (mRecovering) return;  // recoverTask() is at it, and sees that it has failed
    if (mComponentState.load() == ComponentState::ERROR) return;
    // Without any picture so far it is probably not a damaged stream, but one we cannot decode.
    if (mIsSecure || mRecoveries >= (mHadPicture ? 3 : 1)) {
        reportError(C2_CORRUPTED);
        return;
    }
    ++mRecoveries;
    mRecovering = true;
    // Not from here, the decoder is in the middle of something.
    mDecoderTaskRunner->PostTask(FROM_HERE,
                                 ::base::BindOnce(&DecodeComponent::recoverTask, mWeakThis));
}

void DecodeComponent::recoverTask() {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (!mRecovering) return;  // flushTask() was faster
    const bool ok = mDecoder->recover();
    mRecovering = false;
    if (!ok) {
        reportError(C2_CORRUPTED);
        return;
    }
    waitForKeyPicture();
    mCsdChanged = true;
    std::queue<int32_t>().swap(mOutputBitstreamIds);

    // What the decoder had not taken yet, and the end of the stream, go through it again. The
    // pictures it had and has not given out are lost.
    std::queue<std::unique_ptr<C2Work>> again;
    std::vector<int32_t> lost;
    for (auto it = mWorksAtDecoder.begin(); it != mWorksAtDecoder.end();) {
        const C2FrameData& input = it->second->input;
        if ((input.flags & C2FrameData::FLAG_END_OF_STREAM) ||
            (!input.buffers.empty() && input.buffers.front() != nullptr)) {
            again.push(std::move(it->second));
            it = mWorksAtDecoder.erase(it);
        } else {
            lost.push_back((it++)->first);
        }
    }
    ALOGW("h96: the stream is damaged, %zu packets lost, %zu again, from the next key picture on",
          lost.size(), again.size());
    for (; !mPendingWorks.empty(); mPendingWorks.pop()) again.push(std::move(mPendingWorks.front()));
    mPendingWorks.swap(again);
    for (const int32_t bitstreamId : lost) dropWork(bitstreamId);

    ++mDrainId;
    mIsDraining = false;
    pumpPendingWorks();
}

void DecodeComponent::dropWork(int32_t bitstreamId) {
    C2Work* work = mWorksAtDecoder[bitstreamId].get();
    if (!work->input.buffers.empty()) work->input.buffers.front().reset();
    if (work->worklets.front()->output.buffers.empty()) {
        work->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
    }
    reportWorkIfFinished(bitstreamId);
}

void DecodeComponent::reportError(c2_status_t error) {
    ALOGE("%s(error=%u)", __func__, static_cast<uint32_t>(error));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (mComponentState.load() == ComponentState::ERROR) return;
    mComponentState.store(ComponentState::ERROR);

    if (!mListener) {
        ALOGE("mListener is nullptr, setListener_vb() not called?");
        return;
    }
    mListener->onError_nb(weak_from_this(), static_cast<uint32_t>(error));
}

c2_status_t DecodeComponent::announce_nb(const std::vector<C2WorkOutline>& /* items */) {
    return C2_OMITTED;  // Tunneling is not supported by now
}

std::shared_ptr<C2ComponentInterface> DecodeComponent::intf() {
    return mIntf;
}

// static
const char* DecodeComponent::ComponentStateToString(ComponentState state) {
    switch (state) {
    case ComponentState::STOPPED:
        return "STOPPED";
    case ComponentState::RUNNING:
        return "RUNNING";
    case ComponentState::RELEASED:
        return "RELEASED";
    case ComponentState::ERROR:
        return "ERROR";
    }
}

}  // namespace android
