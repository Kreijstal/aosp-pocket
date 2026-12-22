// SPDX-License-Identifier: GPL-3.0-only
// Guest side of the host broker's camera operations (dev.kreijstal.aosppocket.bridge.HostWire).
#pragma once
#include <stdint.h>
#include <string>
#include <utility>
#include <vector>

namespace pocket {

struct HostCameraSize {
    uint32_t width;
    uint32_t height;
    int64_t minFrameDurationNs; // host YUV_420_888 minimum frame duration, 0 if unknown
};

struct HostCamera {
    std::string id;
    int facing;      // android.lens.facing: 0 front, 1 back, 2 external
    int orientation; // android.sensor.orientation in degrees
    std::vector<HostCameraSize> sizes;
    std::vector<std::pair<int, int>> fpsRanges; // AE target fps ranges
    int hardwareLevel = 4;            // android.info.supportedHardwareLevel (default EXTERNAL)
    int timestampSource = 0;          // android.sensor.info.timestampSource (default UNKNOWN)
    int focusDistanceCalibration = 0; // android.lens.info.focusDistanceCalibration (default UNCALIBRATED)
    bool flashAvailable = false;      // android.flash.info.available
    bool hasPhysicalSize = false;
    float physicalWidth = 0.0f;       // mm
    float physicalHeight = 0.0f;      // mm
    std::vector<float> focalLengths;  // mm
    std::vector<float> apertures;     // f-number
    bool hasMinFocusDistance = false;
    float minFocusDistance = 0.0f;
    bool hasHyperfocalDistance = false;
    float hyperfocalDistance = 0.0f;
    bool hasMaxAnalogSensitivity = false;
    int32_t maxAnalogSensitivity = 0;
    bool hasSensitivityRange = false;
    int32_t sensitivityMin = 0;
    int32_t sensitivityMax = 0;
    bool hasExposureTimeRange = false;
    int64_t exposureTimeMin = 0;
    int64_t exposureTimeMax = 0;
    bool hasMaxFrameDuration = false;
    int64_t maxFrameDuration = 0;
    bool hasPixelArraySize = false;
    int32_t pixelArrayWidth = 0;
    int32_t pixelArrayHeight = 0;
    std::vector<uint8_t> nrModes;
    std::vector<uint8_t> oisModes;
    std::vector<uint8_t> afModes;
    bool hasAeComp = false;
    int32_t aeCompMin = 0;
    int32_t aeCompMax = 0;
    int32_t aeCompStepNum = 0;
    int32_t aeCompStepDen = 1;
    bool hasMaxDigitalZoom = false;
    float maxDigitalZoom = 1.0f;
};

// Per-frame CaptureResult metadata forwarded from host Camera2 TotalCaptureResult.
// Presence bits in `flags` match HostMedia.packCaptureResult().
struct HostFrameMetadata {
    static constexpr uint64_t kExposureTime        = 1ULL << 0;
    static constexpr uint64_t kFrameDuration       = 1ULL << 1;
    static constexpr uint64_t kRollingShutterSkew  = 1ULL << 2;
    static constexpr uint64_t kSensitivity         = 1ULL << 3;
    static constexpr uint64_t kPostRawBoost        = 1ULL << 4;
    static constexpr uint64_t kAeExposureComp      = 1ULL << 5;
    static constexpr uint64_t kDynamicWhiteLevel   = 1ULL << 6;
    static constexpr uint64_t kAperture            = 1ULL << 7;
    static constexpr uint64_t kFocalLength         = 1ULL << 8;
    static constexpr uint64_t kFocusDistance       = 1ULL << 9;
    static constexpr uint64_t kFilterDensity       = 1ULL << 10;
    static constexpr uint64_t kZoomRatio           = 1ULL << 11;
    static constexpr uint64_t kGreenSplit          = 1ULL << 12;
    static constexpr uint64_t kAeState             = 1ULL << 13;
    static constexpr uint64_t kAfState             = 1ULL << 14;
    static constexpr uint64_t kAwbState            = 1ULL << 15;
    static constexpr uint64_t kLensState           = 1ULL << 16;
    static constexpr uint64_t kFlashState          = 1ULL << 17;
    static constexpr uint64_t kFlashMode           = 1ULL << 18;
    static constexpr uint64_t kAeMode              = 1ULL << 19;
    static constexpr uint64_t kAfMode              = 1ULL << 20;
    static constexpr uint64_t kAwbMode             = 1ULL << 21;
    static constexpr uint64_t kAeAntibandingMode   = 1ULL << 22;
    static constexpr uint64_t kAeLock              = 1ULL << 23;
    static constexpr uint64_t kAwbLock             = 1ULL << 24;
    static constexpr uint64_t kAfSceneChange       = 1ULL << 25;
    static constexpr uint64_t kOisMode             = 1ULL << 26;
    static constexpr uint64_t kVideoStabMode       = 1ULL << 27;
    static constexpr uint64_t kNoiseReductionMode  = 1ULL << 28;
    static constexpr uint64_t kColorCorrectionMode = 1ULL << 29;
    static constexpr uint64_t kAberrationMode      = 1ULL << 30;
    static constexpr uint64_t kTonemapMode         = 1ULL << 31;
    static constexpr uint64_t kSceneFlicker        = 1ULL << 32;
    static constexpr uint64_t kControlMode         = 1ULL << 33;
    static constexpr uint64_t kCaptureIntent       = 1ULL << 34;
    static constexpr uint64_t kAePrecaptureTrigger = 1ULL << 35;
    static constexpr uint64_t kAfTrigger           = 1ULL << 36;

    uint64_t flags = 0;
    int64_t exposureTimeNs = 0;
    int64_t frameDurationNs = 0;
    int64_t rollingShutterSkewNs = 0;
    int32_t sensitivity = 0;
    int32_t postRawSensitivityBoost = 0;
    int32_t aeExposureCompensation = 0;
    int32_t dynamicWhiteLevel = 0;
    float aperture = 0.0f;
    float focalLength = 0.0f;
    float focusDistance = 0.0f;
    float filterDensity = 0.0f;
    float zoomRatio = 1.0f;
    float greenSplit = 0.0f;
    uint8_t aeState = 0;
    uint8_t afState = 0;
    uint8_t awbState = 0;
    uint8_t lensState = 0;
    uint8_t flashState = 0;
    uint8_t flashMode = 0;
    uint8_t aeMode = 0;
    uint8_t afMode = 0;
    uint8_t awbMode = 0;
    uint8_t aeAntibandingMode = 0;
    uint8_t aeLock = 0;
    uint8_t awbLock = 0;
    uint8_t afSceneChange = 0;
    uint8_t oisMode = 0;
    uint8_t videoStabMode = 0;
    uint8_t noiseReductionMode = 0;
    uint8_t colorCorrectionMode = 0;
    uint8_t aberrationMode = 0;
    uint8_t tonemapMode = 0;
    uint8_t sceneFlicker = 0;
    uint8_t controlMode = 0;
    uint8_t captureIntent = 0;
    uint8_t aePrecaptureTrigger = 0;
    uint8_t afTrigger = 0;
};

// Host cameras with YUV output. *status is 0, a host status (403 without camera permission)
// or -errno for transport failures.
std::vector<HostCamera> hostCameras(int* status);

// Starts a host I420 frame stream. Returns the socket, or a negative status.
// When hasMeta != nullptr, requests per-frame CaptureResult metadata and sets *hasMeta
// according to whether the host agreed to send it.
int hostCameraOpen(const std::string& id, uint32_t width, uint32_t height, int fps,
                   bool* hasMeta = nullptr);

// Reads the next frame into data, which must already hold width*height*3/2 bytes.
// Returns 0, or a negative errno when the stream ended or is malformed.
int hostCameraRead(int fd, std::vector<uint8_t>& data, int64_t* timestampNs);
int hostCameraRead(int fd, std::vector<uint8_t>& data, int64_t* timestampNs,
                   bool expectMeta, HostFrameMetadata* meta);

}  // namespace pocket
