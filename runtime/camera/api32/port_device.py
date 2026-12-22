# SPDX-License-Identifier: GPL-3.0-only
"""Pocket edits to the 12L external camera HAL device (device@3.4): host cameras instead of V4L2 nodes."""
import sys
from pathlib import Path

def edit(path, pairs):
    text = path.read_text()
    for old, new in pairs:
        if text.count(old) != 1:
            raise SystemExit(f'{path.name}: expected one match for {old[:70]!r}, found {text.count(old)}')
        text = text.replace(old, new)
    path.write_text(text)

root = Path(sys.argv[1]) / 'camera/device/3.4/default'
edit(root / 'ExternalCameraDevice.cpp', [
('#include <regex>\n', '#include <regex>\n#include <set>\n'),
('''ExternalCameraDevice::ExternalCameraDevice(
        const std::string& devicePath, const ExternalCameraConfig& cfg) :
        mCameraId("-1"),
        mDevicePath(devicePath),
        mCfg(cfg) {
    std::smatch sm;
    if (std::regex_match(mDevicePath, sm, kDevicePathRE)) {
        mCameraId = std::to_string(mCfg.cameraIdOffset + std::stoi(sm[1]));
    } else {
        ALOGE("%s: device path match failed for %s", __FUNCTION__, mDevicePath.c_str());
    }
}''', '''// Pocket: one device per host camera; the camera id is the host's, and no V4L2 node exists.
ExternalCameraDevice::ExternalCameraDevice(
        const std::string& devicePath, const ExternalCameraConfig& cfg,
        const ::pocket::HostCamera& host) :
        mCameraId(host.id),
        mDevicePath(devicePath),
        mCfg(cfg),
        mHost(host) {
}'''),
('''    unique_fd fd(::open(mDevicePath.c_str(), O_RDWR));
    if (fd.get() < 0) {
        int numAttempt = 0;
        do {
            ALOGW("%s: v4l2 device %s open failed, wait 33ms and try again",
                    __FUNCTION__, mDevicePath.c_str());
            usleep(OPEN_RETRY_SLEEP_US); // sleep and try again
            fd.reset(::open(mDevicePath.c_str(), O_RDWR));
            numAttempt++;
        } while (fd.get() < 0 && numAttempt <= MAX_RETRY);

        if (fd.get() < 0) {
            ALOGE("%s: v4l2 device open %s failed: %s",
                    __FUNCTION__, mDevicePath.c_str(), strerror(errno));
            mLock.unlock();
            _hidl_cb(Status::INTERNAL_ERROR, nullptr);
            return Void();
        }
    }

    session = createSession(
            callback, mCfg, mSupportedFormats, mCroppingType,
            mCameraCharacteristics, mCameraId, std::move(fd));''',
'''    // Pocket: the session opens the host stream when it configures one.
    session = createSession(
            callback, mCfg, mSupportedFormats, mCroppingType,
            mCameraCharacteristics, mHost.id, unique_fd());'''),
('''        // init camera characteristics
        unique_fd fd(::open(mDevicePath.c_str(), O_RDWR));
        if (fd.get() < 0) {
            ALOGE("%s: v4l2 device open %s failed", __FUNCTION__, mDevicePath.c_str());
            return DEAD_OBJECT;
        }
''', '''        // init camera characteristics from the host camera description
        const int fd = -1;
'''),
('ret = initCameraControlsCharsKeys(fd.get(), &mCameraCharacteristics);','ret = initCameraControlsCharsKeys(fd, &mCameraCharacteristics);'),
('ret = initOutputCharsKeys(fd.get(), &mCameraCharacteristics);','ret = initOutputCharsKeys(fd, &mCameraCharacteristics);'),
('''    const uint8_t hardware_level = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL;
    UPDATE(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hardware_level, 1);''',
 '''    // Pocket: report LIMITED for real internal host cameras (LIMITED/FULL/LEVEL_3)
    // and preserve LEGACY/EXTERNAL as reported by the host.
    const uint8_t hardware_level =
        (mHost.hardwareLevel == ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY ||
         mHost.hardwareLevel == ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL)
            ? static_cast<uint8_t>(mHost.hardwareLevel)
            : static_cast<uint8_t>(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
    UPDATE(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hardware_level, 1);'''),
('''    const uint8_t flashInfo = ANDROID_FLASH_INFO_AVAILABLE_FALSE;
    UPDATE(ANDROID_FLASH_INFO_AVAILABLE, &flashInfo, 1);''',
 '''    const uint8_t flashInfo = mHost.flashAvailable
            ? ANDROID_FLASH_INFO_AVAILABLE_TRUE
            : ANDROID_FLASH_INFO_AVAILABLE_FALSE;
    UPDATE(ANDROID_FLASH_INFO_AVAILABLE, &flashInfo, 1);'''),
('''    const uint8_t focusDistanceCalibration =
            ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
    UPDATE(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focusDistanceCalibration, 1);''',
 '''    const uint8_t focusDistanceCalibration =
        (mHost.focusDistanceCalibration >= ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED &&
         mHost.focusDistanceCalibration <= ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_CALIBRATED)
            ? static_cast<uint8_t>(mHost.focusDistanceCalibration)
            : static_cast<uint8_t>(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
    UPDATE(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focusDistanceCalibration, 1);'''),
('    const uint8_t facing = ANDROID_LENS_FACING_EXTERNAL;\n',
 '    // Pocket: the host camera\'s facing and orientation; the guest shares the host\'s display.\n    const uint8_t facing = static_cast<uint8_t>(mHost.facing);\n'),
('''    const uint8_t timestampSource = ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    UPDATE(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, &timestampSource, 1);''',
 '''    const uint8_t timestampSource =
        (mHost.timestampSource == ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME)
            ? ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME
            : ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    UPDATE(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, &timestampSource, 1);'''),
('    const int32_t orientation = mCfg.orientation;\n','    const int32_t orientation = mHost.orientation;\n'),
('''    const uint8_t opticalStabilizationMode =
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    UPDATE(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
           &opticalStabilizationMode, 1);''',
 '''    const uint8_t opticalStabilizationMode =
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    if (!mHost.oisModes.empty()) {
        UPDATE(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
               mHost.oisModes.data(), mHost.oisModes.size());
    } else {
        UPDATE(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
               &opticalStabilizationMode, 1);
    }'''),
('''    const uint8_t noiseReductionMode = ANDROID_NOISE_REDUCTION_MODE_OFF;
    UPDATE(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
           &noiseReductionMode, 1);''',
 '''    const uint8_t noiseReductionMode = ANDROID_NOISE_REDUCTION_MODE_OFF;
    if (!mHost.nrModes.empty()) {
        UPDATE(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
               mHost.nrModes.data(), mHost.nrModes.size());
    } else {
        UPDATE(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
               &noiseReductionMode, 1);
    }'''),
('''    const int32_t controlAeCompensationRange[] = {0, 0};
    UPDATE(ANDROID_CONTROL_AE_COMPENSATION_RANGE, controlAeCompensationRange,
           ARRAY_SIZE(controlAeCompensationRange));
    const camera_metadata_rational_t controlAeCompensationStep[] = {{0, 1}};
    UPDATE(ANDROID_CONTROL_AE_COMPENSATION_STEP, controlAeCompensationStep,
           ARRAY_SIZE(controlAeCompensationStep));


    // TODO: Check V4L2_CID_AUTO_FOCUS_*.
    const uint8_t afAvailableModes[] = {ANDROID_CONTROL_AF_MODE_AUTO,
                                        ANDROID_CONTROL_AF_MODE_OFF};
    UPDATE(ANDROID_CONTROL_AF_AVAILABLE_MODES, afAvailableModes,
           ARRAY_SIZE(afAvailableModes));''',
 '''    const int32_t controlAeCompensationRange[] = {
        mHost.hasAeComp ? mHost.aeCompMin : 0,
        mHost.hasAeComp ? mHost.aeCompMax : 0};
    UPDATE(ANDROID_CONTROL_AE_COMPENSATION_RANGE, controlAeCompensationRange,
           ARRAY_SIZE(controlAeCompensationRange));
    const camera_metadata_rational_t controlAeCompensationStep[] = {{
        mHost.hasAeComp ? mHost.aeCompStepNum : 0,
        mHost.hasAeComp ? mHost.aeCompStepDen : 1}};
    UPDATE(ANDROID_CONTROL_AE_COMPENSATION_STEP, controlAeCompensationStep,
           ARRAY_SIZE(controlAeCompensationStep));

    const uint8_t afAvailableModes[] = {ANDROID_CONTROL_AF_MODE_AUTO,
                                        ANDROID_CONTROL_AF_MODE_OFF};
    if (!mHost.afModes.empty()) {
        UPDATE(ANDROID_CONTROL_AF_AVAILABLE_MODES,
               mHost.afModes.data(), mHost.afModes.size());
    } else {
        UPDATE(ANDROID_CONTROL_AF_AVAILABLE_MODES, afAvailableModes,
               ARRAY_SIZE(afAvailableModes));
    }'''),
('''    // TODO: V4L2_CID_ZOOM_*
    const float scalerAvailableMaxDigitalZoom[] = {1};
    UPDATE(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
           scalerAvailableMaxDigitalZoom,
           ARRAY_SIZE(scalerAvailableMaxDigitalZoom));

    return OK;''',
 '''    const float scalerAvailableMaxDigitalZoom[] = {
        mHost.hasMaxDigitalZoom ? mHost.maxDigitalZoom : 1.0f};
    UPDATE(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
           scalerAvailableMaxDigitalZoom,
           ARRAY_SIZE(scalerAvailableMaxDigitalZoom));

    return OK;'''),
('''    int32_t activeArraySize[] = {0, 0,
                                 static_cast<int32_t>(maximumFormat.width),
                                 static_cast<int32_t>(maximumFormat.height)};
    UPDATE(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
           activeArraySize, ARRAY_SIZE(activeArraySize));
    UPDATE(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, activeArraySize,
           ARRAY_SIZE(activeArraySize));

    int32_t pixelArraySize[] = {static_cast<int32_t>(maximumFormat.width),
                                static_cast<int32_t>(maximumFormat.height)};''',
 '''    const int32_t sensorW = mHost.hasPixelArraySize
        ? mHost.pixelArrayWidth : static_cast<int32_t>(maximumFormat.width);
    const int32_t sensorH = mHost.hasPixelArraySize
        ? mHost.pixelArrayHeight : static_cast<int32_t>(maximumFormat.height);
    int32_t activeArraySize[] = {0, 0, sensorW, sensorH};
    UPDATE(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
           activeArraySize, ARRAY_SIZE(activeArraySize));
    UPDATE(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, activeArraySize,
           ARRAY_SIZE(activeArraySize));

    int32_t pixelArraySize[] = {sensorW, sensorH};'''),
('''        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
        ANDROID_STATISTICS_SCENE_FLICKER};
    UPDATE(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, availableResultKeys,
           ARRAY_SIZE(availableResultKeys));''',
 '''        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
        ANDROID_STATISTICS_SCENE_FLICKER,
        ANDROID_SENSOR_EXPOSURE_TIME,
        ANDROID_SENSOR_FRAME_DURATION,
        ANDROID_SENSOR_ROLLING_SHUTTER_SKEW,
        ANDROID_SENSOR_SENSITIVITY,
        ANDROID_SENSOR_DYNAMIC_WHITE_LEVEL,
        ANDROID_SENSOR_GREEN_SPLIT,
        ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST,
        ANDROID_CONTROL_AF_SCENE_CHANGE,
        ANDROID_CONTROL_ZOOM_RATIO,
        ANDROID_LENS_APERTURE,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_FOCUS_DISTANCE,
        ANDROID_LENS_FILTER_DENSITY,
        ANDROID_LENS_STATE,
        ANDROID_COLOR_CORRECTION_MODE,
        ANDROID_TONEMAP_MODE};
    UPDATE(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, availableResultKeys,
           ARRAY_SIZE(availableResultKeys));'''),
('''    UPDATE(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
           AVAILABLE_CHARACTERISTICS_KEYS_3_4.data(),
           AVAILABLE_CHARACTERISTICS_KEYS_3_4.size());''',
 '''    std::vector<int32_t> charKeys = AVAILABLE_CHARACTERISTICS_KEYS_3_4;
    if (mHost.hasPhysicalSize) {
        const float physicalSize[] = {mHost.physicalWidth, mHost.physicalHeight};
        UPDATE(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, physicalSize, ARRAY_SIZE(physicalSize));
        charKeys.push_back(ANDROID_SENSOR_INFO_PHYSICAL_SIZE);
    }
    if (!mHost.focalLengths.empty()) {
        UPDATE(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
               mHost.focalLengths.data(), mHost.focalLengths.size());
        charKeys.push_back(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
    }
    if (!mHost.apertures.empty()) {
        UPDATE(ANDROID_LENS_INFO_AVAILABLE_APERTURES,
               mHost.apertures.data(), mHost.apertures.size());
        charKeys.push_back(ANDROID_LENS_INFO_AVAILABLE_APERTURES);
    }
    if (mHost.hasMinFocusDistance) {
        UPDATE(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &mHost.minFocusDistance, 1);
        charKeys.push_back(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE);
    }
    if (mHost.hasHyperfocalDistance) {
        UPDATE(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, &mHost.hyperfocalDistance, 1);
        charKeys.push_back(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE);
    }
    if (mHost.hasMaxAnalogSensitivity) {
        UPDATE(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, &mHost.maxAnalogSensitivity, 1);
        charKeys.push_back(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY);
    }
    if (mHost.hasSensitivityRange) {
        const int32_t sensRange[] = {mHost.sensitivityMin, mHost.sensitivityMax};
        UPDATE(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, sensRange, ARRAY_SIZE(sensRange));
        charKeys.push_back(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE);
    }
    if (mHost.hasExposureTimeRange) {
        const int64_t expRange[] = {mHost.exposureTimeMin, mHost.exposureTimeMax};
        UPDATE(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, expRange, ARRAY_SIZE(expRange));
        charKeys.push_back(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE);
    }
    if (mHost.hasMaxFrameDuration) {
        UPDATE(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, &mHost.maxFrameDuration, 1);
        charKeys.push_back(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION);
    }
    UPDATE(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
           charKeys.data(), charKeys.size());'''),
('''    int fd, ::android::hardware::camera::common::V1_0::helper::CameraMetadata* metadata) {
    initSupportedFormatsLocked(fd);''','''    int, ::android::hardware::camera::common::V1_0::helper::CameraMetadata* metadata) {
    initSupportedFormatsLocked();'''),
('''            case V4L2_PIX_FMT_MJPEG:
                hasColor = true;''','''            case V4L2_PIX_FMT_MJPEG:
            case V4L2_PIX_FMT_YUV420:
                hasColor = true;'''),
('''            case V4L2_PIX_FMT_MJPEG: hasColor = true; break;''',
 '''            // Pocket: host frames are I420; without this the device lacks BACKWARD_COMPATIBLE
            // and cameraserver counts it as no normal camera, so apps cannot open it.
            case V4L2_PIX_FMT_MJPEG:
            case V4L2_PIX_FMT_YUV420: hasColor = true; break;'''),
('''        initOutputCharskeysByFormat(metadata, V4L2_PIX_FMT_MJPEG, halFormats,''',
 '''        initOutputCharskeysByFormat(metadata, V4L2_PIX_FMT_YUV420, halFormats,'''),
('''void ExternalCameraDevice::getFrameRateList(
        int fd, double fpsUpperBound, SupportedV4L2Format* format) {
    format->frameRates.clear();
''', '''// Pocket: frame rates are the host's AE target maxima this size can sustain, up to fpsUpperBound.
void ExternalCameraDevice::getFrameRateList(
        const ::pocket::HostCamera& host, const ::pocket::HostCameraSize& size,
        double fpsUpperBound, SupportedV4L2Format* format) {
    format->frameRates.clear();
    double sizeLimit = size.minFrameDurationNs > 0 ? 1e9 / size.minFrameDurationNs : 1000.0;
    std::set<int> rates;
    for (const auto& range : host.fpsRanges) {
        if (range.second > 0 && range.second <= fpsUpperBound + 0.01 && range.second <= sizeLimit + 0.5) {
            rates.insert(range.second);
        }
    }
    for (int rate : rates) {
        format->frameRates.push_back({/*durationNumerator*/1, /*durationDenominator*/static_cast<uint32_t>(rate)});
    }
}

#if 0  // V4L2 enumeration, replaced by the host description above
static void v4l2FrameRateList(int fd, double fpsUpperBound, SupportedV4L2Format* format) {
'''),
('''                frameInterval.width, frameInterval.height);
    }
}

void ExternalCameraDevice::trimSupportedFormats(''','''                frameInterval.width, frameInterval.height);
    }
}
#endif

void ExternalCameraDevice::trimSupportedFormats('''),
('''std::vector<SupportedV4L2Format> ExternalCameraDevice::getCandidateSupportedFormatsLocked(
    int fd, CroppingType cropType,
    const std::vector<ExternalCameraConfig::FpsLimitation>& fpsLimits,
    const std::vector<ExternalCameraConfig::FpsLimitation>& depthFpsLimits,
    const Size& minStreamSize,
    bool depthEnabled) {
    std::vector<SupportedV4L2Format> outFmts;
''','''std::vector<SupportedV4L2Format> ExternalCameraDevice::getCandidateSupportedFormatsLocked(
    const ::pocket::HostCamera& host, CroppingType cropType,
    const std::vector<ExternalCameraConfig::FpsLimitation>& fpsLimits,
    const std::vector<ExternalCameraConfig::FpsLimitation>& depthFpsLimits,
    const Size& minStreamSize,
    bool depthEnabled) {
    (void)depthFpsLimits; (void)depthEnabled;
    std::vector<SupportedV4L2Format> outFmts;
    // Pocket: the host streams tightly packed I420 at any of its YUV_420_888 sizes.
    for (const auto& size : host.sizes) {
        // Disregard h > w formats so all aspect ratio (h/w) <= 1.0; odd sizes cannot hold I420.
        if (size.height > size.width || (size.width % 2) || (size.height % 2)) continue;
        if (size.width < minStreamSize.width || size.height < minStreamSize.height) continue;
        SupportedV4L2Format format {
            .width = size.width,
            .height = size.height,
            .fourcc = V4L2_PIX_FMT_YUV420
        };
        updateFpsBounds(host, size, cropType, fpsLimits, format, outFmts);
    }
    trimSupportedFormats(cropType, &outFmts);
    return outFmts;
}

#if 0  // V4L2 enumeration, replaced by the host description above
static std::vector<SupportedV4L2Format> v4l2CandidateFormats(int fd) {
    std::vector<SupportedV4L2Format> outFmts;
'''),
('''        fmtdesc.index++;
    }
    trimSupportedFormats(cropType, &outFmts);
    return outFmts;
}

void ExternalCameraDevice::updateFpsBounds(
    int fd, CroppingType cropType,''','''        fmtdesc.index++;
    }
    trimSupportedFormats(cropType, &outFmts);
    return outFmts;
}
#endif

void ExternalCameraDevice::updateFpsBounds(
    const ::pocket::HostCamera& host, const ::pocket::HostCameraSize& size, CroppingType cropType,'''),
('''    getFrameRateList(fd, fpsUpperBound, &format);
    if (!format.frameRates.empty()) {''','''    getFrameRateList(host, size, fpsUpperBound, &format);
    if (!format.frameRates.empty()) {'''),
('''void ExternalCameraDevice::initSupportedFormatsLocked(int fd) {
    std::vector<SupportedV4L2Format> horizontalFmts = getCandidateSupportedFormatsLocked(
        fd, HORIZONTAL, mCfg.fpsLimits, mCfg.depthFpsLimits, mCfg.minStreamSize, mCfg.depthEnabled);
    std::vector<SupportedV4L2Format> verticalFmts = getCandidateSupportedFormatsLocked(
        fd, VERTICAL, mCfg.fpsLimits, mCfg.depthFpsLimits, mCfg.minStreamSize, mCfg.depthEnabled);''',
'''void ExternalCameraDevice::initSupportedFormatsLocked() {
    std::vector<SupportedV4L2Format> horizontalFmts = getCandidateSupportedFormatsLocked(
        mHost, HORIZONTAL, mCfg.fpsLimits, mCfg.depthFpsLimits, mCfg.minStreamSize, mCfg.depthEnabled);
    std::vector<SupportedV4L2Format> verticalFmts = getCandidateSupportedFormatsLocked(
        mHost, VERTICAL, mCfg.fpsLimits, mCfg.depthFpsLimits, mCfg.minStreamSize, mCfg.depthEnabled);'''),
])

edit(root / 'include/ext_device_v3_4_impl/ExternalCameraDevice_3_4.h', [
('#include "ExternalCameraDeviceSession.h"\n', '#include "ExternalCameraDeviceSession.h"\n#include "host_camera.h"\n'),
('    ExternalCameraDevice(const std::string& cameraId, const ExternalCameraConfig& cfg);\n',
 '    // Pocket: host describes the host camera this device streams from.\n'
 '    ExternalCameraDevice(const std::string& cameraId, const ExternalCameraConfig& cfg,\n'
 '                         const ::pocket::HostCamera& host);\n'),
('    void initSupportedFormatsLocked(int fd);\n', '    void initSupportedFormatsLocked();\n'),
('    static void getFrameRateList(int fd, double fpsUpperBound, SupportedV4L2Format* format);\n',
 '    static void getFrameRateList(const ::pocket::HostCamera& host, const ::pocket::HostCameraSize& size,\n'
 '                                 double fpsUpperBound, SupportedV4L2Format* format);\n'),
('    static void updateFpsBounds(int fd, CroppingType cropType,\n',
 '    static void updateFpsBounds(const ::pocket::HostCamera& host, const ::pocket::HostCameraSize& size,\n'
 '            CroppingType cropType,\n'),
('''    static std::vector<SupportedV4L2Format> getCandidateSupportedFormatsLocked(
            int fd, CroppingType cropType,''','''    static std::vector<SupportedV4L2Format> getCandidateSupportedFormatsLocked(
            const ::pocket::HostCamera& host, CroppingType cropType,'''),
('    const ExternalCameraConfig& mCfg;\n    std::vector<SupportedV4L2Format> mSupportedFormats;\n',
 '    const ExternalCameraConfig& mCfg;\n    const ::pocket::HostCamera mHost;\n    std::vector<SupportedV4L2Format> mSupportedFormats;\n'),
])
