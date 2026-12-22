# SPDX-License-Identifier: GPL-3.0-only
"""Pocket edits to the 12L external camera HAL session (device@3.4): host I420 frames instead of V4L2 buffers.

The streaming functions are the ones the Android 9 port uses (runtime/camera/external-camera-pocket.patch);
12L keeps the same session structure around them.
"""
import sys
from pathlib import Path

from port_util import edit, region

root = Path(sys.argv[1]) / 'camera/device/3.4/default'
path = root / 'ExternalCameraDeviceSession.cpp'
text = path.read_text()
text = edit(text, path.name, [
('#include "ExternalCameraDeviceSession.h"\n', '#include "ExternalCameraDeviceSession.h"\n#include "host_camera.h"\n#include <cutils/properties.h>\n'),
('''    nsecs_t shutterTs = 0;
    sp<V4L2Frame> frameIn = dequeueV4l2FrameLocked(&shutterTs);
    if ( frameIn == nullptr) {
        ALOGE("%s: V4L2 deque frame failed!", __FUNCTION__);
        return Status::INTERNAL_ERROR;
    }

    std::shared_ptr<HalRequest> halReq = std::make_shared<HalRequest>();
    halReq->frameNumber = request.frameNumber;
    halReq->setting = mLatestReqSetting;
    halReq->frameIn = frameIn;
    halReq->shutterTs = shutterTs;''',
 '''    nsecs_t shutterTs = 0;
    ::pocket::HostFrameMetadata hostMeta;
    sp<V4L2Frame> frameIn = dequeueV4l2FrameLocked(&shutterTs, &hostMeta);
    if ( frameIn == nullptr) {
        ALOGE("%s: V4L2 deque frame failed!", __FUNCTION__);
        return Status::INTERNAL_ERROR;
    }

    std::shared_ptr<HalRequest> halReq = std::make_shared<HalRequest>();
    halReq->frameNumber = request.frameNumber;
    halReq->setting = mLatestReqSetting;
    halReq->hostMeta = hostMeta;
    applyHostFrameMetadata(halReq->setting, hostMeta, /*override3A*/false, /*afLocked*/false);
    halReq->frameIn = frameIn;
    halReq->shutterTs = shutterTs;'''),
('''    // Fill capture result metadata
    fillCaptureResult(req->setting, req->shutterTs);''',
 '''    // Fill capture result metadata
    fillCaptureResult(req->setting, req->shutterTs, &req->hostMeta);'''),
('''status_t ExternalCameraDeviceSession::fillCaptureResult(
        common::V1_0::helper::CameraMetadata &md, nsecs_t timestamp) {''',
 '''void ExternalCameraDeviceSession::applyHostFrameMetadata(
        common::V1_0::helper::CameraMetadata &md,
        const ::pocket::HostFrameMetadata& hm,
        bool override3A,
        bool afLocked) {
    if (hm.flags == 0) return;
    using M = ::pocket::HostFrameMetadata;
    if (hm.flags & M::kExposureTime)        md.update(ANDROID_SENSOR_EXPOSURE_TIME, &hm.exposureTimeNs, 1);
    if (hm.flags & M::kFrameDuration)       md.update(ANDROID_SENSOR_FRAME_DURATION, &hm.frameDurationNs, 1);
    if (hm.flags & M::kRollingShutterSkew)  md.update(ANDROID_SENSOR_ROLLING_SHUTTER_SKEW, &hm.rollingShutterSkewNs, 1);
    if (hm.flags & M::kSensitivity)         md.update(ANDROID_SENSOR_SENSITIVITY, &hm.sensitivity, 1);
    if (hm.flags & M::kPostRawBoost)        md.update(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST, &hm.postRawSensitivityBoost, 1);
    if (hm.flags & M::kDynamicWhiteLevel)   md.update(ANDROID_SENSOR_DYNAMIC_WHITE_LEVEL, &hm.dynamicWhiteLevel, 1);
    if (hm.flags & M::kGreenSplit)          md.update(ANDROID_SENSOR_GREEN_SPLIT, &hm.greenSplit, 1);
    if (hm.flags & M::kAperture)            md.update(ANDROID_LENS_APERTURE, &hm.aperture, 1);
    if (hm.flags & M::kFocalLength)         md.update(ANDROID_LENS_FOCAL_LENGTH, &hm.focalLength, 1);
    if (hm.flags & M::kFocusDistance)       md.update(ANDROID_LENS_FOCUS_DISTANCE, &hm.focusDistance, 1);
    if (hm.flags & M::kFilterDensity)       md.update(ANDROID_LENS_FILTER_DENSITY, &hm.filterDensity, 1);
    if (hm.flags & M::kLensState)           md.update(ANDROID_LENS_STATE, &hm.lensState, 1);
    if (hm.flags & M::kOisMode)             md.update(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, &hm.oisMode, 1);
    if (hm.flags & M::kAfSceneChange)       md.update(ANDROID_CONTROL_AF_SCENE_CHANGE, &hm.afSceneChange, 1);
    if (hm.flags & M::kColorCorrectionMode) md.update(ANDROID_COLOR_CORRECTION_MODE, &hm.colorCorrectionMode, 1);
    if (hm.flags & M::kAberrationMode)      md.update(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, &hm.aberrationMode, 1);
    if (hm.flags & M::kNoiseReductionMode)  md.update(ANDROID_NOISE_REDUCTION_MODE, &hm.noiseReductionMode, 1);
    if (hm.flags & M::kTonemapMode)         md.update(ANDROID_TONEMAP_MODE, &hm.tonemapMode, 1);
    if (hm.flags & M::kVideoStabMode)       md.update(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, &hm.videoStabMode, 1);
    if ((hm.flags & M::kZoomRatio) && !md.exists(ANDROID_CONTROL_ZOOM_RATIO))
        md.update(ANDROID_CONTROL_ZOOM_RATIO, &hm.zoomRatio, 1);
    if (override3A) {
        if (hm.flags & M::kAeState)          md.update(ANDROID_CONTROL_AE_STATE, &hm.aeState, 1);
        if ((hm.flags & M::kAfState) && !afLocked)
                                             md.update(ANDROID_CONTROL_AF_STATE, &hm.afState, 1);
        if (hm.flags & M::kAwbState)         md.update(ANDROID_CONTROL_AWB_STATE, &hm.awbState, 1);
        if (hm.flags & M::kAeLock)           md.update(ANDROID_CONTROL_AE_LOCK, &hm.aeLock, 1);
        if (hm.flags & M::kAwbLock)          md.update(ANDROID_CONTROL_AWB_LOCK, &hm.awbLock, 1);
        if (hm.flags & M::kFlashState)       md.update(ANDROID_FLASH_STATE, &hm.flashState, 1);
        if (hm.flags & M::kSceneFlicker)     md.update(ANDROID_STATISTICS_SCENE_FLICKER, &hm.sceneFlicker, 1);
        if (hm.flags & M::kAeAntibandingMode) md.update(ANDROID_CONTROL_AE_ANTIBANDING_MODE, &hm.aeAntibandingMode, 1);
    }
}

status_t ExternalCameraDeviceSession::fillCaptureResult(
        common::V1_0::helper::CameraMetadata &md, nsecs_t timestamp,
        const ::pocket::HostFrameMetadata* hostMeta) {'''),
('''    return fillCaptureResultCommon(md, timestamp, activeArraySize);''',
 '''    status_t st = fillCaptureResultCommon(md, timestamp, activeArraySize);
    if (st == OK && hostMeta != nullptr) {
        applyHostFrameMetadata(md, *hostMeta, /*override3A*/true, afTrigger);
    }
    return st;'''),
('''    struct v4l2_capability capability;
    int ret = ioctl(mV4l2Fd.get(), VIDIOC_QUERYCAP, &capability);
    std::string make, model;
    if (ret < 0) {
        ALOGW("%s v4l2 QUERYCAP failed", __FUNCTION__);
        mExifMake = "Generic UVC webcam";
        mExifModel = "Generic UVC webcam";
    } else {
        // capability.card is UTF-8 encoded
        char card[32];
        int j = 0;
        for (int i = 0; i < 32; i++) {
            if (capability.card[i] < 128) {
                card[j++] = capability.card[i];
            }
            if (capability.card[i] == '\\0') {
                break;
            }
        }
        if (j == 0 || card[j - 1] != '\\0') {
            mExifMake = "Generic UVC webcam";
            mExifModel = "Generic UVC webcam";
        } else {
            mExifMake = card;
            mExifModel = card;
        }
    }
''', '''    // Pocket: use guest device make/model for JPEG EXIF instead of webcam placeholders.
    char exifMake[PROPERTY_VALUE_MAX] = {};
    char exifModel[PROPERTY_VALUE_MAX] = {};
    property_get("ro.product.manufacturer", exifMake, "Android");
    property_get("ro.product.model", exifModel, "Camera");
    mExifMake = exifMake[0] ? exifMake : "Android";
    mExifModel = exifModel[0] ? exifModel : "Camera";
'''),
('''bool ExternalCameraDeviceSession::initialize() {
    if (mV4l2Fd.get() < 0) {
        ALOGE("%s: invalid v4l2 device fd %d!", __FUNCTION__, mV4l2Fd.get());
        return true;
    }
''', '''bool ExternalCameraDeviceSession::initialize() {
'''),
('''    if (req->frameIn->mFourcc != V4L2_PIX_FMT_MJPEG && req->frameIn->mFourcc != V4L2_PIX_FMT_Z16) {''',
 '''    if (req->frameIn->mFourcc != V4L2_PIX_FMT_MJPEG && req->frameIn->mFourcc != V4L2_PIX_FMT_Z16 &&
            req->frameIn->mFourcc != V4L2_PIX_FMT_YUV420) {'''),
('''    // TODO: in some special case maybe we can decode jpg directly to gralloc output?
    if (req->frameIn->mFourcc == V4L2_PIX_FMT_MJPEG) {''', '''    if (req->frameIn->mFourcc == V4L2_PIX_FMT_YUV420) {
        // Pocket: host frames are already tightly packed I420 of the stream size.
        const uint32_t w = mYu12Frame->mWidth, h = mYu12Frame->mHeight;
        int copied = -1;
        if (inDataSize == static_cast<size_t>(w) * h * 3 / 2) {
            ATRACE_BEGIN("I420Copy");
            copied = libyuv::I420Copy(
                    inData, w, inData + w * h, w / 2, inData + w * h + (w / 2) * (h / 2), w / 2,
                    static_cast<uint8_t*>(mYu12FrameLayout.y), mYu12FrameLayout.yStride,
                    static_cast<uint8_t*>(mYu12FrameLayout.cb), mYu12FrameLayout.cStride,
                    static_cast<uint8_t*>(mYu12FrameLayout.cr), mYu12FrameLayout.cStride,
                    w, h);
            ATRACE_END();
        }
        if (copied != 0) {
            ALOGE("%s: host I420 frame of %zu bytes does not match %ux%u", __FUNCTION__, inDataSize, w, h);
            lk.unlock();
            Status st = parent->processCaptureRequestError(req);
            if (st != Status::OK) {
                return onDeviceError("%s: failed to process capture request error!", __FUNCTION__);
            }
            signalRequestDone();
            return true;
        }
    }

    // TODO: in some special case maybe we can decode jpg directly to gralloc output?
    if (req->frameIn->mFourcc == V4L2_PIX_FMT_MJPEG) {'''),
])
donor = (Path(__file__).parent / 'host_streaming.inc').read_text()
a, c = region(text, 'int ExternalCameraDeviceSession::v4l2StreamOffLocked() {', 'void ExternalCameraDeviceSession::enqueueV4l2Frame(')
text = text[:a] + donor[donor.index('int ExternalCameraDeviceSession::'):] + text[c:]
path.write_text(text)

# A frame received from the host, owned in memory instead of mmap'ed from a V4L2 buffer.
path = root / 'ExternalCameraUtils.cpp'
path.write_text(edit(path.read_text(), path.name, [
('''        mBufferIndex(bufIdx), mFd(fd), mDataSize(dataSize), mOffset(offset) {}
''', '''        mBufferIndex(bufIdx), mFd(fd), mDataSize(dataSize), mOffset(offset) {}

V4L2Frame::V4L2Frame(uint32_t w, uint32_t h, uint32_t fourcc, std::vector<uint8_t>&& data) :
        Frame(w, h, fourcc),
        mBufferIndex(-1), mFd(-1), mDataSize(data.size()), mOffset(0),
        mHeapData(std::move(data)) {}
'''),
('''    std::lock_guard<std::mutex> lk(mLock);
    if (!mMapped) {
        void* addr = mmap(''', '''    std::lock_guard<std::mutex> lk(mLock);
    if (mFd < 0) {
        *data = mHeapData.data();
        *dataSize = mHeapData.size();
        return 0;
    }
    if (!mMapped) {
        void* addr = mmap('''),
]))
path = root / 'include/ext_device_v3_4_impl/ExternalCameraUtils.h'
path.write_text(edit(path.read_text(), path.name, [
('#include <HandleImporter.h>\n', '#include <HandleImporter.h>\n#include "host_camera.h"\n'),
('''              uint32_t dataSize, uint64_t offset);
    ~V4L2Frame() override;''', '''              uint32_t dataSize, uint64_t offset);
    // Pocket: a frame received from the host, owned in memory instead of mmap'ed from V4L2.
    V4L2Frame(uint32_t w, uint32_t h, uint32_t fourcc, std::vector<uint8_t>&& data);
    std::vector<uint8_t> takeHeapData() {
        std::lock_guard<std::mutex> lk(mLock);
        return std::move(mHeapData);
    }
    ~V4L2Frame() override;'''),
('''    uint8_t* mData = nullptr;
    bool  mMapped = false;
};''', '''    uint8_t* mData = nullptr;
    bool  mMapped = false;
    std::vector<uint8_t> mHeapData;
};'''),
('''    nsecs_t shutterTs;
    std::vector<HalStreamBuffer> buffers;
};''', '''    nsecs_t shutterTs;
    ::pocket::HostFrameMetadata hostMeta;
    std::vector<HalStreamBuffer> buffers;
};'''),
]))
path = root / 'include/ext_device_v3_4_impl/ExternalCameraDeviceSession.h'
path.write_text(edit(path.read_text(), path.name, [
('''    status_t fillCaptureResult(common::V1_0::helper::CameraMetadata& md, nsecs_t timestamp);''',
 '''    static void applyHostFrameMetadata(common::V1_0::helper::CameraMetadata& md,
                                       const ::pocket::HostFrameMetadata& hm,
                                       bool override3A, bool afLocked);
    status_t fillCaptureResult(common::V1_0::helper::CameraMetadata& md, nsecs_t timestamp,
                               const ::pocket::HostFrameMetadata* hostMeta = nullptr);'''),
('''    sp<V4L2Frame> dequeueV4l2FrameLocked(/*out*/nsecs_t* shutterTs); // Called with mLock hold''',
 '''    sp<V4L2Frame> dequeueV4l2FrameLocked(/*out*/nsecs_t* shutterTs,
                                         /*out*/::pocket::HostFrameMetadata* outMeta = nullptr); // Called with mLock hold'''),
('''    size_t mNumDequeuedV4l2Buffers = 0;
    uint32_t mMaxV4L2BufferSize = 0;''', '''    size_t mNumDequeuedV4l2Buffers = 0;
    uint32_t mMaxV4L2BufferSize = 0;
    bool mHostHasMeta = false;
    std::vector<std::vector<uint8_t>> mFreeHostBuffers;'''),
]))
