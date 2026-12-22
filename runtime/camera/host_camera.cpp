// SPDX-License-Identifier: GPL-3.0-only
#include "host_camera.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <sstream>

namespace pocket {
namespace {
// Must match dev.kreijstal.aosppocket.bridge.HostWire.
constexpr uint32_t kMagic = 0x504b4831, kCameras = 7, kCameraStream = 15;
constexpr uint32_t kMaxReply = 1 << 20;

bool sendAll(int fd, const void* data, size_t size) {
    auto* bytes = static_cast<const uint8_t*>(data);
    while (size) {
        ssize_t n = send(fd, bytes, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n; size -= n;
    }
    return true;
}
bool readAll(int fd, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size) {
        ssize_t n = recv(fd, bytes, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n; size -= n;
    }
    return true;
}
void setTimeout(int fd, int seconds) {
    timeval timeout{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}
// Sends one request and reads the reply header and body. Returns the socket with *status set,
// or -1 with *status set to the host status or -errno.
int request(uint32_t op, const std::string& payload, std::string* body, int* status) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { *status = -errno; return -1; }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    strncpy(address.sun_path, "/dev/socket/pocket_host", sizeof(address.sun_path) - 1);
    // Opening a host camera can take a few seconds.
    setTimeout(fd, 10);
    uint32_t header[3] = {htonl(kMagic), htonl(op), htonl(static_cast<uint32_t>(payload.size()))};
    uint32_t reply[2];
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        *status = -errno; close(fd); return -1;
    }
    if (!sendAll(fd, header, sizeof(header)) || !sendAll(fd, payload.data(), payload.size()) ||
        !readAll(fd, reply, sizeof(reply))) {
        *status = -EIO; close(fd); return -1;
    }
    uint32_t length = ntohl(reply[1]);
    if (length > kMaxReply) { *status = -EPROTO; close(fd); return -1; }
    body->resize(length);
    if (length && !readAll(fd, &(*body)[0], length)) { *status = -EIO; close(fd); return -1; }
    *status = static_cast<int>(ntohl(reply[0]));
    if (*status != 0) { close(fd); return -1; }
    return fd;
}
}  // namespace

std::vector<HostCamera> hostCameras(int* status) {
    std::vector<HostCamera> cameras;
    std::string body;
    int fd = request(kCameras, "{\"format\":\"lines\"}", &body, status);
    if (fd < 0) return cameras;
    close(fd);
    std::istringstream lines(body);
    std::string line;
    while (std::getline(lines, line)) {
        char id[33];
        int facing, orientation;
        unsigned width, height;
        long long duration;
        int low, high, ival;
        float fval1, fval2;
        if (sscanf(line.c_str(), "camera %32s %d %d", id, &facing, &orientation) == 3) {
            HostCamera cam;
            cam.id = id;
            cam.facing = facing;
            cam.orientation = orientation;
            cameras.push_back(std::move(cam));
        } else if (!cameras.empty() &&
                   sscanf(line.c_str(), "size %u %u %lld", &width, &height, &duration) == 3) {
            cameras.back().sizes.push_back({width, height, duration});
        } else if (!cameras.empty() && sscanf(line.c_str(), "fps %d %d", &low, &high) == 2) {
            cameras.back().fpsRanges.emplace_back(low, high);
        } else if (!cameras.empty() && sscanf(line.c_str(), "hw_level %d", &ival) == 1) {
            cameras.back().hardwareLevel = ival;
        } else if (!cameras.empty() && sscanf(line.c_str(), "timestamp_source %d", &ival) == 1) {
            cameras.back().timestampSource = ival;
        } else if (!cameras.empty() && sscanf(line.c_str(), "focus_cal %d", &ival) == 1) {
            cameras.back().focusDistanceCalibration = ival;
        } else if (!cameras.empty() && sscanf(line.c_str(), "flash %d", &ival) == 1) {
            cameras.back().flashAvailable = (ival != 0);
        } else if (!cameras.empty() &&
                   sscanf(line.c_str(), "physical_size %f %f", &fval1, &fval2) == 2 &&
                   fval1 > 0.0f && fval2 > 0.0f) {
            cameras.back().hasPhysicalSize = true;
            cameras.back().physicalWidth = fval1;
            cameras.back().physicalHeight = fval2;
        } else if (!cameras.empty() && sscanf(line.c_str(), "focal_length %f", &fval1) == 1 && fval1 > 0.0f) {
            cameras.back().focalLengths.push_back(fval1);
        } else if (!cameras.empty() && sscanf(line.c_str(), "aperture %f", &fval1) == 1 && fval1 > 0.0f) {
            cameras.back().apertures.push_back(fval1);
        } else if (!cameras.empty() && sscanf(line.c_str(), "min_focus_distance %f", &fval1) == 1 && fval1 >= 0.0f) {
            cameras.back().hasMinFocusDistance = true;
            cameras.back().minFocusDistance = fval1;
        } else if (!cameras.empty() && sscanf(line.c_str(), "hyperfocal_distance %f", &fval1) == 1 && fval1 >= 0.0f) {
            cameras.back().hasHyperfocalDistance = true;
            cameras.back().hyperfocalDistance = fval1;
        } else if (!cameras.empty() && sscanf(line.c_str(), "max_analog_sensitivity %d", &ival) == 1 && ival > 0) {
            cameras.back().hasMaxAnalogSensitivity = true;
            cameras.back().maxAnalogSensitivity = ival;
        } else if (!cameras.empty() && sscanf(line.c_str(), "sensitivity_range %d %d", &low, &high) == 2 && low > 0 && high >= low) {
            cameras.back().hasSensitivityRange = true;
            cameras.back().sensitivityMin = low;
            cameras.back().sensitivityMax = high;
        } else if (!cameras.empty() && sscanf(line.c_str(), "pixel_array %u %u", &width, &height) == 2 && width > 0 && height > 0) {
            cameras.back().hasPixelArraySize = true;
            cameras.back().pixelArrayWidth = static_cast<int32_t>(width);
            cameras.back().pixelArrayHeight = static_cast<int32_t>(height);
        } else if (!cameras.empty() && sscanf(line.c_str(), "nr_mode %d", &ival) == 1 && ival >= 0 && ival <= 255) {
            cameras.back().nrModes.push_back(static_cast<uint8_t>(ival));
        } else if (!cameras.empty() && sscanf(line.c_str(), "ois_mode %d", &ival) == 1 && ival >= 0 && ival <= 255) {
            cameras.back().oisModes.push_back(static_cast<uint8_t>(ival));
        } else if (!cameras.empty() && sscanf(line.c_str(), "af_mode %d", &ival) == 1 && ival >= 0 && ival <= 255) {
            cameras.back().afModes.push_back(static_cast<uint8_t>(ival));
        } else if (!cameras.empty() && sscanf(line.c_str(), "max_zoom %f", &fval1) == 1 && fval1 >= 1.0f) {
            cameras.back().hasMaxDigitalZoom = true;
            cameras.back().maxDigitalZoom = fval1;
        } else if (!cameras.empty()) {
            long long ll1 = 0, ll2 = 0;
            int a1 = 0, a2 = 0, a3 = 0, a4 = 0;
            if (sscanf(line.c_str(), "exposure_time_range %lld %lld", &ll1, &ll2) == 2 && ll1 > 0 && ll2 >= ll1) {
                cameras.back().hasExposureTimeRange = true;
                cameras.back().exposureTimeMin = ll1;
                cameras.back().exposureTimeMax = ll2;
            } else if (sscanf(line.c_str(), "max_frame_duration %lld", &ll1) == 1 && ll1 > 0) {
                cameras.back().hasMaxFrameDuration = true;
                cameras.back().maxFrameDuration = ll1;
            } else if (sscanf(line.c_str(), "ae_comp %d %d %d %d", &a1, &a2, &a3, &a4) == 4 && a4 > 0 && a2 >= a1) {
                cameras.back().hasAeComp = true;
                cameras.back().aeCompMin = a1;
                cameras.back().aeCompMax = a2;
                cameras.back().aeCompStepNum = a3;
                cameras.back().aeCompStepDen = a4;
            }
        }
    }
    return cameras;
}

namespace {
constexpr uint32_t kFrameMetaBytes = 96;

uint32_t readBe32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}
uint64_t readBe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}
float readBeFloat(const uint8_t* p) {
    uint32_t bits = readBe32(p);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}
void decodeFrameMetadata(const uint8_t* b, HostFrameMetadata* m) {
    *m = HostFrameMetadata{};
    m->flags = readBe64(b + 0);
    m->exposureTimeNs = static_cast<int64_t>(readBe64(b + 8));
    m->frameDurationNs = static_cast<int64_t>(readBe64(b + 16));
    m->rollingShutterSkewNs = static_cast<int64_t>(readBe64(b + 24));
    m->sensitivity = static_cast<int32_t>(readBe32(b + 32));
    m->postRawSensitivityBoost = static_cast<int32_t>(readBe32(b + 36));
    m->aeExposureCompensation = static_cast<int32_t>(readBe32(b + 40));
    m->dynamicWhiteLevel = static_cast<int32_t>(readBe32(b + 44));
    m->aperture = readBeFloat(b + 48);
    m->focalLength = readBeFloat(b + 52);
    m->focusDistance = readBeFloat(b + 56);
    m->filterDensity = readBeFloat(b + 60);
    m->zoomRatio = readBeFloat(b + 64);
    m->greenSplit = readBeFloat(b + 68);
    m->aeState = b[72];
    m->afState = b[73];
    m->awbState = b[74];
    m->lensState = b[75];
    m->flashState = b[76];
    m->flashMode = b[77];
    m->aeMode = b[78];
    m->afMode = b[79];
    m->awbMode = b[80];
    m->aeAntibandingMode = b[81];
    m->aeLock = b[82];
    m->awbLock = b[83];
    m->afSceneChange = b[84];
    m->oisMode = b[85];
    m->videoStabMode = b[86];
    m->noiseReductionMode = b[87];
    m->colorCorrectionMode = b[88];
    m->aberrationMode = b[89];
    m->tonemapMode = b[90];
    m->sceneFlicker = b[91];
    m->controlMode = b[92];
    m->captureIntent = b[93];
    m->aePrecaptureTrigger = b[94];
    m->afTrigger = b[95];
}
}  // namespace

int hostCameraOpen(const std::string& id, uint32_t width, uint32_t height, int fps, bool* hasMeta) {
    char payload[192];
    if (hasMeta != nullptr) {
        *hasMeta = false;
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%d,\"meta\":1}",
                 id.c_str(), width, height, fps);
    } else {
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%d}",
                 id.c_str(), width, height, fps);
    }
    std::string body;
    int status;
    int fd = request(kCameraStream, payload, &body, &status);
    if (fd < 0) {
        fprintf(stderr, "POCKET_CAMERA_HOST_UNAVAILABLE id=%s status=%d\n", id.c_str(), status);
        return status < 0 ? status : -status;
    }
    bool negotiatedMeta = (hasMeta != nullptr) && (body.find("\"meta\":1") != std::string::npos);
    if (hasMeta != nullptr) *hasMeta = negotiatedMeta;
    // Frames arrive at the stream rate; a stalled host must not hang the capture pipeline.
    setTimeout(fd, 3);
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    fprintf(stderr, "POCKET_CAMERA_HOST_STREAM id=%s size=%ux%u fps=%d meta=%d open=1\n",
            id.c_str(), width, height, fps, negotiatedMeta ? 1 : 0);
    return fd;
}

int hostCameraRead(int fd, std::vector<uint8_t>& data, int64_t* timestampNs,
                   bool expectMeta, HostFrameMetadata* meta) {
    if (meta != nullptr) *meta = HostFrameMetadata{};
    uint8_t header[16];
    size_t hdrLen = expectMeta ? 16 : 12;
    if (!readAll(fd, header, hdrLen)) return -EIO;
    uint32_t length = readBe32(header);
    uint64_t stamp = readBe64(header + 4);
    if (length != data.size()) return -EPROTO;
    if (expectMeta) {
        uint32_t metaLen = readBe32(header + 12);
        if (metaLen > 4096) return -EPROTO;
        if (metaLen > 0) {
            uint8_t metaBuf[kFrameMetaBytes];
            size_t toRead = metaLen < kFrameMetaBytes ? metaLen : kFrameMetaBytes;
            if (!readAll(fd, metaBuf, toRead)) return -EIO;
            if (metaLen > kFrameMetaBytes) {
                std::vector<uint8_t> extra(metaLen - kFrameMetaBytes);
                if (!readAll(fd, extra.data(), extra.size())) return -EIO;
            }
            if (meta != nullptr && metaLen >= kFrameMetaBytes) {
                decodeFrameMetadata(metaBuf, meta);
            }
        }
    }
    if (!readAll(fd, data.data(), length)) return -EIO;
    *timestampNs = static_cast<int64_t>(stamp);
    return 0;
}

int hostCameraRead(int fd, std::vector<uint8_t>& data, int64_t* timestampNs) {
    return hostCameraRead(fd, data, timestampNs, false, nullptr);
}

}  // namespace pocket
