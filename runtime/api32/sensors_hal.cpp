// SPDX-License-Identifier: GPL-3.0-only
// In-process android.hardware.sensors@1.0::ISensors HAL forwarding host Android SensorManager.
#include <android/hardware/sensors/1.0/ISensors.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using android::sp;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::hidl_vec;
using android::hidl::base::V1_0::IBase;
using namespace android::hardware::sensors::V1_0;

// Must match dev.kreijstal.aosppocket.bridge.HostWire.
constexpr uint32_t kMagic = 0x504b4831;
constexpr uint32_t kOpSensorsList = 18;
constexpr uint32_t kOpSensorsStream = 19;
constexpr uint32_t kMaxReply = 4 * 1024 * 1024;
constexpr size_t kMaxQueuedEvents = 1024;

constexpr uint8_t kCmdActivate = 1;
constexpr uint8_t kCmdDeactivate = 2;
constexpr uint8_t kCmdBatch = 3;

bool sendAll(int fd, const void* data, size_t size) {
    auto* bytes = static_cast<const uint8_t*>(data);
    while (size > 0) {
        ssize_t n = send(fd, bytes, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

bool readAll(int fd, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        ssize_t n = recv(fd, bytes, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

void setTimeout(int fd, int seconds) {
    timeval tv{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int hostRequest(uint32_t op, std::string* body, int* status) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        *status = -errno;
        return -1;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/dev/socket/pocket_host", sizeof(addr.sun_path) - 1);
    setTimeout(fd, 5);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        *status = -errno;
        close(fd);
        return -1;
    }
    uint32_t header[3] = {htonl(kMagic), htonl(op), 0};
    uint32_t reply[2] = {};
    if (!sendAll(fd, header, sizeof(header)) || !readAll(fd, reply, sizeof(reply))) {
        *status = -EIO;
        close(fd);
        return -1;
    }
    uint32_t len = ntohl(reply[1]);
    if (len > kMaxReply) {
        *status = -EPROTO;
        close(fd);
        return -1;
    }
    body->resize(len);
    if (len > 0 && !readAll(fd, &(*body)[0], len)) {
        *status = -EIO;
        close(fd);
        return -1;
    }
    *status = static_cast<int>(ntohl(reply[0]));
    if (*status != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

class BinaryReader {
    const uint8_t* ptr_;
    const uint8_t* end_;
public:
    BinaryReader(const void* data, size_t size)
        : ptr_(static_cast<const uint8_t*>(data)), end_(ptr_ + size) {}

    bool readU32(uint32_t* out) {
        if (static_cast<size_t>(end_ - ptr_) < 4) return false;
        *out = (static_cast<uint32_t>(ptr_[0]) << 24) |
               (static_cast<uint32_t>(ptr_[1]) << 16) |
               (static_cast<uint32_t>(ptr_[2]) << 8) |
               static_cast<uint32_t>(ptr_[3]);
        ptr_ += 4;
        return true;
    }
    bool readI32(int32_t* out) {
        uint32_t u = 0;
        if (!readU32(&u)) return false;
        *out = static_cast<int32_t>(u);
        return true;
    }
    bool readI64(int64_t* out) {
        uint32_t hi = 0, lo = 0;
        if (!readU32(&hi) || !readU32(&lo)) return false;
        *out = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
        return true;
    }
    bool readFloat(float* out) {
        uint32_t bits = 0;
        if (!readU32(&bits)) return false;
        memcpy(out, &bits, sizeof(*out));
        return true;
    }
    bool readString(std::string* out) {
        uint32_t len = 0;
        if (!readU32(&len) || len > static_cast<size_t>(end_ - ptr_)) return false;
        out->assign(reinterpret_cast<const char*>(ptr_), len);
        ptr_ += len;
        return true;
    }
};

void writeBe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    dst[3] = static_cast<uint8_t>(v & 0xff);
}

void fillEventPayload(Event* ev, int32_t type, int32_t accuracy, const float* v, uint32_t count) {
    memset(&ev->u, 0, sizeof(ev->u));
    auto at = [&](uint32_t idx) -> float { return idx < count ? v[idx] : 0.0f; };
    SensorStatus status = static_cast<SensorStatus>(std::clamp(accuracy, -1, 3));

    switch (static_cast<SensorType>(type)) {
        case SensorType::ACCELEROMETER:
        case SensorType::MAGNETIC_FIELD:
        case SensorType::ORIENTATION:
        case SensorType::GYROSCOPE:
        case SensorType::GRAVITY:
        case SensorType::LINEAR_ACCELERATION:
            ev->u.vec3.x = at(0);
            ev->u.vec3.y = at(1);
            ev->u.vec3.z = at(2);
            ev->u.vec3.status = status;
            break;
        case SensorType::GAME_ROTATION_VECTOR:
            ev->u.vec4.x = at(0);
            ev->u.vec4.y = at(1);
            ev->u.vec4.z = at(2);
            ev->u.vec4.w = at(3);
            break;
        case SensorType::MAGNETIC_FIELD_UNCALIBRATED:
        case SensorType::GYROSCOPE_UNCALIBRATED:
        case SensorType::ACCELEROMETER_UNCALIBRATED:
            ev->u.uncal.x = at(0);
            ev->u.uncal.y = at(1);
            ev->u.uncal.z = at(2);
            ev->u.uncal.x_bias = at(3);
            ev->u.uncal.y_bias = at(4);
            ev->u.uncal.z_bias = at(5);
            break;
        case SensorType::STEP_COUNTER: {
            float raw = at(0);
            ev->u.stepCount = raw > 0.0f ? static_cast<uint64_t>(raw) : 0ULL;
            break;
        }
        case SensorType::HEART_RATE:
            ev->u.heartRate.bpm = at(0);
            ev->u.heartRate.status = status;
            break;
        case SensorType::LIGHT:
        case SensorType::PRESSURE:
        case SensorType::TEMPERATURE:
        case SensorType::PROXIMITY:
        case SensorType::RELATIVE_HUMIDITY:
        case SensorType::AMBIENT_TEMPERATURE:
        case SensorType::SIGNIFICANT_MOTION:
        case SensorType::STEP_DETECTOR:
        case SensorType::TILT_DETECTOR:
        case SensorType::WAKE_GESTURE:
        case SensorType::GLANCE_GESTURE:
        case SensorType::PICK_UP_GESTURE:
        case SensorType::WRIST_TILT_GESTURE:
        case SensorType::DEVICE_ORIENTATION:
        case SensorType::STATIONARY_DETECT:
        case SensorType::MOTION_DETECT:
        case SensorType::HEART_BEAT:
        case SensorType::LOW_LATENCY_OFFBODY_DETECT:
            ev->u.scalar = at(0);
            break;
        case SensorType::POSE_6DOF:
            for (uint32_t i = 0; i < 15 && i < count; ++i) ev->u.pose6DOF[i] = v[i];
            break;
        case SensorType::ROTATION_VECTOR:
        case SensorType::GEOMAGNETIC_ROTATION_VECTOR:
            for (uint32_t i = 0; i < 16 && i < count; ++i) ev->u.data[i] = v[i];
            if (count < 5) ev->u.data[4] = -1.0f;
            break;
        default:
            for (uint32_t i = 0; i < 16 && i < count; ++i) ev->u.data[i] = v[i];
            break;
    }
}

class PocketSensors final : public ISensors {
    struct SensorState {
        int32_t type = 0;
        int32_t reportingMode = 0;  // 0=cont, 1=on_change, 2=one_shot, 3=special
        bool active = false;
        int32_t periodUs = 20000;
        int32_t latencyUs = 0;
    };

    // Lock ordering: always ctrlMutex_ before queueMutex_. poll() only locks queueMutex_.
    std::mutex ctrlMutex_;
    std::vector<SensorInfo> sensorList_;
    std::unordered_map<int32_t, SensorState> states_;
    int streamFd_ = -1;

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<Event> queue_;

    void loadSensorsLocked() {
        if (!sensorList_.empty()) return;
        std::string body;
        int status = -EIO;
        for (int attempt = 0; attempt < 3; ++attempt) {
            int fd = hostRequest(kOpSensorsList, &body, &status);
            if (fd >= 0) {
                close(fd);
                break;
            }
            if (attempt + 1 < 3) usleep(100000);
        }
        if (status != 0 || body.empty()) {
            fprintf(stderr, "POCKET_SENSORS_HOST_UNAVAILABLE status=%d\n", status);
            return;
        }
        BinaryReader reader(body.data(), body.size());
        uint32_t count = 0;
        if (!reader.readU32(&count) || count > 256) {
            fprintf(stderr, "POCKET_SENSORS_HOST_LIST_INVALID count=%u\n", count);
            return;
        }
        sensorList_.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            int32_t handle = 0, type = 0, version = 0, minDelay = 0, maxDelay = 0, flags = 0;
            float maxRange = 0.0f, resolution = 0.0f, power = 0.0f;
            std::string name, vendor, stringType;
            if (!reader.readI32(&handle) || !reader.readI32(&type) || !reader.readI32(&version) ||
                !reader.readI32(&minDelay) || !reader.readI32(&maxDelay) || !reader.readI32(&flags) ||
                !reader.readFloat(&maxRange) || !reader.readFloat(&resolution) || !reader.readFloat(&power) ||
                !reader.readString(&name) || !reader.readString(&vendor) || !reader.readString(&stringType)) {
                fprintf(stderr, "POCKET_SENSORS_HOST_LIST_TRUNCATED at=%u\n", i);
                break;
            }
            SensorInfo info{};
            info.sensorHandle = handle;
            info.name = name;
            info.vendor = vendor;
            info.version = version;
            info.type = static_cast<SensorType>(type);
            info.typeAsString = stringType;
            info.maxRange = maxRange;
            info.resolution = resolution;
            info.power = power;
            info.minDelay = minDelay;
            info.fifoReservedEventCount = 0;
            info.fifoMaxEventCount = 0;
            info.requiredPermission = "";
            info.maxDelay = maxDelay;
            info.flags = static_cast<uint32_t>(flags);
            sensorList_.push_back(std::move(info));

            SensorState st;
            st.type = type;
            st.reportingMode = (flags >> 1) & 0x7;
            st.periodUs = minDelay > 0 ? std::max(minDelay, 20000) : 20000;
            states_[handle] = st;
        }
        fprintf(stderr, "POCKET_SENSORS_HOST_LIST count=%zu\n", sensorList_.size());
    }

    bool sendCmdLocked(int fd, uint8_t cmd, int32_t handle, int32_t periodUs, int32_t latencyUs) {
        uint8_t pkt[13];
        pkt[0] = cmd;
        writeBe32(pkt + 1, static_cast<uint32_t>(handle));
        writeBe32(pkt + 5, static_cast<uint32_t>(periodUs));
        writeBe32(pkt + 9, static_cast<uint32_t>(latencyUs));
        return sendAll(fd, pkt, sizeof(pkt));
    }

    bool ensureStreamLocked() {
        if (streamFd_ >= 0) return true;
        std::string body;
        int status = -EIO;
        int fd = hostRequest(kOpSensorsStream, &body, &status);
        if (fd < 0) {
            fprintf(stderr, "POCKET_SENSORS_STREAM_OPEN_FAILED status=%d\n", status);
            return false;
        }
        // Clear receive timeout so reader blocks cleanly between events (e.g. on-change sensors).
        setTimeout(fd, 0);
        streamFd_ = fd;
        sp<PocketSensors> self(this);
        std::thread([self, fd]() { self->readerLoop(fd); }).detach();
        return true;
    }

    void closeStreamLocked() {
        if (streamFd_ >= 0) {
            int fd = streamFd_;
            streamFd_ = -1;
            // Reader thread owns close(fd); shutdown wakes its blocking recv().
            shutdown(fd, SHUT_RDWR);
        }
    }

    size_t activeCountLocked() const {
        size_t n = 0;
        for (const auto& kv : states_) {
            if (kv.second.active) ++n;
        }
        return n;
    }

    void readerLoop(int fd) {
        uint8_t header[24];
        float values[16];
        while (true) {
            if (!readAll(fd, header, sizeof(header))) break;
            BinaryReader hdr(header, sizeof(header));
            int32_t handle = 0, type = 0, accuracy = 0;
            uint32_t count = 0;
            int64_t timestampNs = 0;
            if (!hdr.readI32(&handle) || !hdr.readI32(&type) || !hdr.readI32(&accuracy) ||
                !hdr.readU32(&count) || !hdr.readI64(&timestampNs) || count > 16) {
                break;
            }
            if (count > 0) {
                uint8_t vbuf[16 * 4];
                if (!readAll(fd, vbuf, count * 4)) break;
                BinaryReader vr(vbuf, count * 4);
                for (uint32_t i = 0; i < count; ++i) {
                    if (!vr.readFloat(&values[i])) break;
                }
            }

            bool deliver = false;
            {
                std::lock_guard<std::mutex> lock(ctrlMutex_);
                auto it = states_.find(handle);
                if (it != states_.end() && it->second.active) {
                    deliver = true;
                    if (it->second.reportingMode == 2 /* ONE_SHOT */) {
                        it->second.active = false;
                    }
                }
            }
            if (!deliver) continue;

            Event ev{};
            ev.timestamp = timestampNs;
            ev.sensorHandle = handle;
            ev.sensorType = static_cast<SensorType>(type);
            fillEventPayload(&ev, type, accuracy, values, count);

            {
                std::lock_guard<std::mutex> qlock(queueMutex_);
                if (queue_.size() >= kMaxQueuedEvents) {
                    queue_.pop_front();
                }
                queue_.push_back(ev);
            }
            queueCv_.notify_one();
        }

        {
            std::lock_guard<std::mutex> lock(ctrlMutex_);
            if (streamFd_ == fd) {
                streamFd_ = -1;
            }
        }
        close(fd);
    }

public:
    Return<void> getSensorsList(getSensorsList_cb _hidl_cb) override {
        hidl_vec<SensorInfo> out;
        {
            std::lock_guard<std::mutex> lock(ctrlMutex_);
            loadSensorsLocked();
            out = sensorList_;
        }
        _hidl_cb(out);
        return Void();
    }

    Return<Result> setOperationMode(OperationMode mode) override {
        return mode == OperationMode::NORMAL ? Result::OK : Result::INVALID_OPERATION;
    }

    Return<Result> activate(int32_t sensorHandle, bool enabled) override {
        std::lock_guard<std::mutex> lock(ctrlMutex_);
        loadSensorsLocked();
        auto it = states_.find(sensorHandle);
        if (it == states_.end()) return Result::BAD_VALUE;

        it->second.active = enabled;
        if (!enabled) {
            {
                std::lock_guard<std::mutex> qlock(queueMutex_);
                queue_.erase(
                    std::remove_if(queue_.begin(), queue_.end(), [&](const Event& e) {
                        return e.sensorHandle == sensorHandle && e.sensorType != SensorType::META_DATA;
                    }),
                    queue_.end());
            }
            if (streamFd_ >= 0) {
                if (!sendCmdLocked(streamFd_, kCmdDeactivate, sensorHandle, 0, 0) || activeCountLocked() == 0) {
                    closeStreamLocked();
                }
            }
            return Result::OK;
        }

        bool openedFresh = (streamFd_ < 0);
        if (!ensureStreamLocked()) {
            it->second.active = false;
            return Result::INVALID_OPERATION;
        }
        if (openedFresh) {
            // Re-activate every sensor currently marked active (including sensorHandle).
            for (const auto& kv : states_) {
                if (kv.second.active) {
                    if (!sendCmdLocked(streamFd_, kCmdActivate, kv.first, kv.second.periodUs, kv.second.latencyUs)) {
                        closeStreamLocked();
                        return Result::INVALID_OPERATION;
                    }
                }
            }
        } else {
            if (!sendCmdLocked(streamFd_, kCmdActivate, sensorHandle, it->second.periodUs, it->second.latencyUs)) {
                closeStreamLocked();
                if (!ensureStreamLocked()) {
                    it->second.active = false;
                    return Result::INVALID_OPERATION;
                }
                for (const auto& kv : states_) {
                    if (kv.second.active) {
                        sendCmdLocked(streamFd_, kCmdActivate, kv.first, kv.second.periodUs, kv.second.latencyUs);
                    }
                }
            }
        }
        return Result::OK;
    }

    Return<void> poll(int32_t maxCount, poll_cb _hidl_cb) override {
        if (maxCount <= 0) {
            _hidl_cb(Result::BAD_VALUE, {}, {});
            return Void();
        }
        hidl_vec<Event> out;
        {
            std::unique_lock<std::mutex> qlock(queueMutex_);
            queueCv_.wait(qlock, [&] { return !queue_.empty(); });
            size_t count = std::min(static_cast<size_t>(maxCount), queue_.size());
            out.resize(count);
            for (size_t i = 0; i < count; ++i) {
                out[i] = queue_.front();
                queue_.pop_front();
            }
        }
        _hidl_cb(Result::OK, out, {});
        return Void();
    }

    Return<Result> batch(int32_t sensorHandle, int64_t samplingPeriodNs, int64_t maxReportLatencyNs) override {
        if (samplingPeriodNs < 0 || maxReportLatencyNs < 0) return Result::BAD_VALUE;
        std::lock_guard<std::mutex> lock(ctrlMutex_);
        loadSensorsLocked();
        auto it = states_.find(sensorHandle);
        if (it == states_.end()) return Result::BAD_VALUE;

        int64_t periodUs = samplingPeriodNs / 1000;
        int64_t latencyUs = maxReportLatencyNs / 1000;
        if (periodUs > INT32_MAX) periodUs = INT32_MAX;
        if (latencyUs > INT32_MAX) latencyUs = INT32_MAX;
        it->second.periodUs = static_cast<int32_t>(periodUs);
        it->second.latencyUs = static_cast<int32_t>(latencyUs);

        if (it->second.active && streamFd_ >= 0) {
            if (!sendCmdLocked(streamFd_, kCmdBatch, sensorHandle, it->second.periodUs, it->second.latencyUs)) {
                closeStreamLocked();
            }
        }
        return Result::OK;
    }

    Return<Result> flush(int32_t sensorHandle) override {
        std::lock_guard<std::mutex> lock(ctrlMutex_);
        loadSensorsLocked();
        auto it = states_.find(sensorHandle);
        if (it == states_.end() || !it->second.active || it->second.reportingMode == 2 /* ONE_SHOT */) {
            return Result::BAD_VALUE;
        }
        Event ev{};
        ev.timestamp = 0;
        ev.sensorHandle = sensorHandle;
        ev.sensorType = SensorType::META_DATA;
        ev.u.meta.what = MetaDataEventType::META_DATA_FLUSH_COMPLETE;
        {
            std::lock_guard<std::mutex> qlock(queueMutex_);
            queue_.push_back(ev);
        }
        queueCv_.notify_one();
        return Result::OK;
    }

    Return<Result> injectSensorData(const Event&) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> registerDirectChannel(const SharedMemInfo&, registerDirectChannel_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, -1);
        return Void();
    }

    Return<Result> unregisterDirectChannel(int32_t) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> configDirectReport(int32_t, int32_t, RateLevel, configDirectReport_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, 0);
        return Void();
    }
};

}  // namespace

extern "C" IBase* pocketCreateSensorsService32(const char* descriptor) {
    if (!descriptor || strcmp(descriptor, "android.hardware.sensors@1.0::ISensors") != 0) {
        return nullptr;
    }
    static sp<IBase> instance = new PocketSensors();
    return instance.get();
}
