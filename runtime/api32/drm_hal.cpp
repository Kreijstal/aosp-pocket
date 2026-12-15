// SPDX-License-Identifier: GPL-3.0-only
// In-process android.hardware.drm@1.0::IDrmFactory / IDrmPlugin forwarding host Android MediaDrm.
#include <android/hardware/drm/1.0/IDrmFactory.h>
#include <android/hardware/drm/1.0/IDrmPlugin.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using android::sp;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::hidl_array;
using android::hardware::hidl_string;
using android::hardware::hidl_vec;
using android::hidl::base::V1_0::IBase;
using namespace android::hardware::drm::V1_0;

// Must match dev.kreijstal.aosppocket.bridge.HostWire & HostDrm.
constexpr uint32_t kMagic = 0x504b4831;
constexpr uint32_t kOpDrm = 20;
constexpr uint32_t kMaxReply = 4 * 1024 * 1024;

constexpr uint8_t kSubIsSchemeSupported = 1;
constexpr uint8_t kSubIsMimeSupported = 2;
constexpr uint8_t kSubCreatePlugin = 3;
constexpr uint8_t kSubDestroyPlugin = 4;
constexpr uint8_t kSubGetPropString = 5;
constexpr uint8_t kSubGetPropBytes = 6;
constexpr uint8_t kSubSetPropString = 7;
constexpr uint8_t kSubSetPropBytes = 8;
constexpr uint8_t kSubOpenSession = 9;
constexpr uint8_t kSubCloseSession = 10;
constexpr uint8_t kSubGetKeyRequest = 11;
constexpr uint8_t kSubProvideKeyResponse = 12;
constexpr uint8_t kSubRemoveKeys = 13;
constexpr uint8_t kSubRestoreKeys = 14;
constexpr uint8_t kSubQueryKeyStatus = 15;
constexpr uint8_t kSubGetProvisionRequest = 16;
constexpr uint8_t kSubProvideProvisionResponse = 17;
constexpr uint8_t kSubGetSecureStops = 18;
constexpr uint8_t kSubGetSecureStop = 19;
constexpr uint8_t kSubReleaseAllSecureStops = 20;
constexpr uint8_t kSubReleaseSecureStop = 21;
constexpr uint8_t kSubCryptoOp = 22;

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

bool hostDrmRpc(const std::vector<uint8_t>& payload, std::vector<uint8_t>* response) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/dev/socket/pocket_host", sizeof(addr.sun_path) - 1);
    timeval tv{10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    uint32_t header[3] = {htonl(kMagic), htonl(kOpDrm), htonl(static_cast<uint32_t>(payload.size()))};
    uint32_t reply[2] = {};
    bool ok = sendAll(fd, header, sizeof(header)) &&
              sendAll(fd, payload.data(), payload.size()) &&
              readAll(fd, reply, sizeof(reply));
    if (!ok) {
        close(fd);
        return false;
    }
    uint32_t hostStatus = ntohl(reply[0]);
    uint32_t len = ntohl(reply[1]);
    if (hostStatus != 0 || len > kMaxReply) {
        close(fd);
        return false;
    }
    response->resize(len);
    if (len > 0 && !readAll(fd, response->data(), len)) {
        close(fd);
        return false;
    }
    close(fd);
    return true;
}

class Writer {
    std::vector<uint8_t> buf_;
public:
    explicit Writer(uint8_t op, int32_t pluginId) {
        buf_.reserve(64);
        writeU8(op);
        writeI32(pluginId);
    }
    void writeU8(uint8_t v) { buf_.push_back(v); }
    void writeU32(uint32_t v) {
        buf_.push_back(static_cast<uint8_t>((v >> 24) & 0xff));
        buf_.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
        buf_.push_back(static_cast<uint8_t>(v & 0xff));
    }
    void writeI32(int32_t v) { writeU32(static_cast<uint32_t>(v)); }
    void writeRaw(const uint8_t* data, size_t len) {
        if (len > 0) buf_.insert(buf_.end(), data, data + len);
    }
    void writeBytes(const uint8_t* data, size_t len) {
        writeU32(static_cast<uint32_t>(len));
        writeRaw(data, len);
    }
    void writeVec(const hidl_vec<uint8_t>& v) { writeBytes(v.data(), v.size()); }
    void writeString(const std::string& s) {
        writeBytes(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    const std::vector<uint8_t>& data() const { return buf_; }
};

class Reader {
    const uint8_t* ptr_;
    const uint8_t* end_;
public:
    explicit Reader(const std::vector<uint8_t>& v) : ptr_(v.data()), end_(v.data() + v.size()) {}
    bool readU8(uint8_t* out) {
        if (ptr_ >= end_) return false;
        *out = *ptr_++;
        return true;
    }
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
    bool readStatus(Status* out) {
        uint32_t u = 0;
        if (!readU32(&u)) return false;
        *out = (u <= static_cast<uint32_t>(Status::ERROR_DRM_UNKNOWN))
                   ? static_cast<Status>(u)
                   : Status::ERROR_DRM_UNKNOWN;
        return true;
    }
    bool readVec(hidl_vec<uint8_t>* out) {
        uint32_t len = 0;
        if (!readU32(&len) || len > static_cast<size_t>(end_ - ptr_)) return false;
        out->setToExternal(const_cast<uint8_t*>(ptr_), len, false);
        hidl_vec<uint8_t> copy;
        copy.resize(len);
        if (len > 0) memcpy(copy.data(), ptr_, len);
        *out = std::move(copy);
        ptr_ += len;
        return true;
    }
    bool readString(hidl_string* out) {
        uint32_t len = 0;
        if (!readU32(&len) || len > static_cast<size_t>(end_ - ptr_)) return false;
        out->setToExternal(reinterpret_cast<const char*>(ptr_), len);
        std::string copy(reinterpret_cast<const char*>(ptr_), len);
        *out = copy;
        ptr_ += len;
        return true;
    }
};

std::string sessionKey(const SessionId& sid) {
    return std::string(reinterpret_cast<const char*>(sid.data()), sid.size());
}

class PocketDrmPlugin final : public IDrmPlugin {
    int32_t pluginId_;
    std::mutex mu_;
    sp<IDrmPluginListener> listener_;
    std::unordered_map<std::string, std::string> cipherAlg_;
    std::unordered_map<std::string, std::string> macAlg_;

    Return<Status> simpleStatusCall(const Writer& w) {
        std::vector<uint8_t> resp;
        if (!hostDrmRpc(w.data(), &resp)) return Status::ERROR_DRM_UNKNOWN;
        Reader r(resp);
        Status st = Status::ERROR_DRM_UNKNOWN;
        if (!r.readStatus(&st)) return Status::ERROR_DRM_UNKNOWN;
        return st;
    }

public:
    explicit PocketDrmPlugin(int32_t pluginId) : pluginId_(pluginId) {}

    ~PocketDrmPlugin() override {
        if (pluginId_ > 0) {
            Writer w(kSubDestroyPlugin, pluginId_);
            std::vector<uint8_t> resp;
            hostDrmRpc(w.data(), &resp);
        }
    }

    Return<void> openSession(openSession_cb _hidl_cb) override {
        Writer w(kSubOpenSession, pluginId_);
        std::vector<uint8_t> resp;
        hidl_vec<uint8_t> sid;
        Status st = Status::ERROR_DRM_UNKNOWN;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readVec(&sid)) st = Status::ERROR_DRM_UNKNOWN;
        }
        _hidl_cb(st, sid);
        return Void();
    }

    Return<Status> closeSession(const SessionId& sessionId) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::string k = sessionKey(sessionId);
            cipherAlg_.erase(k);
            macAlg_.erase(k);
        }
        Writer w(kSubCloseSession, pluginId_);
        w.writeVec(sessionId);
        return simpleStatusCall(w);
    }

    Return<void> getKeyRequest(const hidl_vec<uint8_t>& scope, const hidl_vec<uint8_t>& initData,
                               const hidl_string& mimeType, KeyType keyType,
                               const KeyedVector& optionalParameters,
                               getKeyRequest_cb _hidl_cb) override {
        Writer w(kSubGetKeyRequest, pluginId_);
        w.writeVec(scope);
        w.writeVec(initData);
        w.writeString(mimeType.c_str());
        w.writeI32(static_cast<int32_t>(keyType));
        w.writeU32(static_cast<uint32_t>(optionalParameters.size()));
        for (const auto& kv : optionalParameters) {
            w.writeString(kv.key.c_str());
            w.writeString(kv.value.c_str());
        }
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<uint8_t> req;
        KeyRequestType reqType = KeyRequestType::UNKNOWN;
        hidl_string url;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            int32_t rt = 3;
            if (r.readStatus(&st) && r.readVec(&req) && r.readI32(&rt) && r.readString(&url)) {
                reqType = (rt >= 0 && rt <= 3) ? static_cast<KeyRequestType>(rt) : KeyRequestType::UNKNOWN;
            } else {
                st = Status::ERROR_DRM_UNKNOWN;
            }
        }
        _hidl_cb(st, req, reqType, url);
        return Void();
    }

    Return<void> provideKeyResponse(const hidl_vec<uint8_t>& scope, const hidl_vec<uint8_t>& response,
                                    provideKeyResponse_cb _hidl_cb) override {
        Writer w(kSubProvideKeyResponse, pluginId_);
        w.writeVec(scope);
        w.writeVec(response);
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<uint8_t> keySetId;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readVec(&keySetId)) st = Status::ERROR_DRM_UNKNOWN;
        }
        _hidl_cb(st, keySetId);
        return Void();
    }

    Return<Status> removeKeys(const SessionId& sessionId) override {
        Writer w(kSubRemoveKeys, pluginId_);
        w.writeVec(sessionId);
        return simpleStatusCall(w);
    }

    Return<Status> restoreKeys(const SessionId& sessionId, const hidl_vec<uint8_t>& keySetId) override {
        Writer w(kSubRestoreKeys, pluginId_);
        w.writeVec(sessionId);
        w.writeVec(keySetId);
        return simpleStatusCall(w);
    }

    Return<void> queryKeyStatus(const SessionId& sessionId, queryKeyStatus_cb _hidl_cb) override {
        Writer w(kSubQueryKeyStatus, pluginId_);
        w.writeVec(sessionId);
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        KeyedVector info;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            uint32_t count = 0;
            if (r.readStatus(&st) && r.readU32(&count) && count <= 256) {
                info.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    if (!r.readString(&info[i].key) || !r.readString(&info[i].value)) {
                        st = Status::ERROR_DRM_UNKNOWN;
                        info.resize(0);
                        break;
                    }
                }
            } else {
                st = Status::ERROR_DRM_UNKNOWN;
            }
        }
        _hidl_cb(st, info);
        return Void();
    }

    Return<void> getProvisionRequest(const hidl_string& /*certificateType*/,
                                     const hidl_string& /*certificateAuthority*/,
                                     getProvisionRequest_cb _hidl_cb) override {
        Writer w(kSubGetProvisionRequest, pluginId_);
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<uint8_t> req;
        hidl_string url;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readVec(&req) || !r.readString(&url)) {
                st = Status::ERROR_DRM_UNKNOWN;
            }
        }
        _hidl_cb(st, req, url);
        return Void();
    }

    Return<void> provideProvisionResponse(const hidl_vec<uint8_t>& response,
                                          provideProvisionResponse_cb _hidl_cb) override {
        Writer w(kSubProvideProvisionResponse, pluginId_);
        w.writeVec(response);
        Status st = simpleStatusCall(w);
        _hidl_cb(st, {}, {});
        return Void();
    }

    Return<void> getSecureStops(getSecureStops_cb _hidl_cb) override {
        Writer w(kSubGetSecureStops, pluginId_);
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<SecureStop> stops;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            uint32_t count = 0;
            if (r.readStatus(&st) && r.readU32(&count) && count <= 256) {
                stops.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    if (!r.readVec(&stops[i].opaqueData)) {
                        st = Status::ERROR_DRM_UNKNOWN;
                        stops.resize(0);
                        break;
                    }
                }
            } else {
                st = Status::ERROR_DRM_UNKNOWN;
            }
        }
        _hidl_cb(st, stops);
        return Void();
    }

    Return<void> getSecureStop(const SecureStopId& secureStopId, getSecureStop_cb _hidl_cb) override {
        Writer w(kSubGetSecureStop, pluginId_);
        w.writeVec(secureStopId);
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        SecureStop stop{};
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readVec(&stop.opaqueData)) st = Status::ERROR_DRM_UNKNOWN;
        }
        _hidl_cb(st, stop);
        return Void();
    }

    Return<Status> releaseAllSecureStops() override {
        Writer w(kSubReleaseAllSecureStops, pluginId_);
        return simpleStatusCall(w);
    }

    Return<Status> releaseSecureStop(const hidl_vec<uint8_t>& ssRelease) override {
        Writer w(kSubReleaseSecureStop, pluginId_);
        w.writeVec(ssRelease);
        return simpleStatusCall(w);
    }

    Return<void> getPropertyString(const hidl_string& propertyName, getPropertyString_cb _hidl_cb) override {
        Writer w(kSubGetPropString, pluginId_);
        w.writeString(propertyName.c_str());
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_string value;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readString(&value)) st = Status::ERROR_DRM_UNKNOWN;
        }
        _hidl_cb(st, value);
        return Void();
    }

    Return<void> getPropertyByteArray(const hidl_string& propertyName, getPropertyByteArray_cb _hidl_cb) override {
        Writer w(kSubGetPropBytes, pluginId_);
        w.writeString(propertyName.c_str());
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<uint8_t> value;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readVec(&value)) st = Status::ERROR_DRM_UNKNOWN;
        }
        _hidl_cb(st, value);
        return Void();
    }

    Return<Status> setPropertyString(const hidl_string& propertyName, const hidl_string& value) override {
        Writer w(kSubSetPropString, pluginId_);
        w.writeString(propertyName.c_str());
        w.writeString(value.c_str());
        return simpleStatusCall(w);
    }

    Return<Status> setPropertyByteArray(const hidl_string& propertyName, const hidl_vec<uint8_t>& value) override {
        Writer w(kSubSetPropBytes, pluginId_);
        w.writeString(propertyName.c_str());
        w.writeVec(value);
        return simpleStatusCall(w);
    }

    Return<Status> setCipherAlgorithm(const SessionId& sessionId, const hidl_string& algorithm) override {
        std::lock_guard<std::mutex> lock(mu_);
        cipherAlg_[sessionKey(sessionId)] = algorithm.c_str();
        return Status::OK;
    }

    Return<Status> setMacAlgorithm(const SessionId& sessionId, const hidl_string& algorithm) override {
        std::lock_guard<std::mutex> lock(mu_);
        macAlg_[sessionKey(sessionId)] = algorithm.c_str();
        return Status::OK;
    }

    Status runCryptoOp(uint8_t mode, const SessionId& sessionId, const hidl_vec<uint8_t>& keyId,
                       const hidl_vec<uint8_t>& input, const hidl_vec<uint8_t>& ivOrSig,
                       hidl_vec<uint8_t>* output, bool* match) {
        std::string cAlg, mAlg;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::string k = sessionKey(sessionId);
            auto ci = cipherAlg_.find(k);
            if (ci != cipherAlg_.end()) cAlg = ci->second;
            auto mi = macAlg_.find(k);
            if (mi != macAlg_.end()) mAlg = mi->second;
        }
        Writer w(kSubCryptoOp, pluginId_);
        w.writeU8(mode);
        w.writeVec(sessionId);
        w.writeString(cAlg);
        w.writeString(mAlg);
        w.writeVec(keyId);
        w.writeVec(input);
        w.writeVec(ivOrSig);
        std::vector<uint8_t> resp;
        if (!hostDrmRpc(w.data(), &resp)) return Status::ERROR_DRM_UNKNOWN;
        Reader r(resp);
        Status st = Status::ERROR_DRM_UNKNOWN;
        hidl_vec<uint8_t> out;
        uint8_t m = 0;
        if (!r.readStatus(&st) || !r.readVec(&out) || !r.readU8(&m)) return Status::ERROR_DRM_UNKNOWN;
        if (output) *output = std::move(out);
        if (match) *match = (m != 0);
        return st;
    }

    Return<void> encrypt(const SessionId& sessionId, const hidl_vec<uint8_t>& keyId,
                         const hidl_vec<uint8_t>& input, const hidl_vec<uint8_t>& iv,
                         encrypt_cb _hidl_cb) override {
        hidl_vec<uint8_t> output;
        Status st = runCryptoOp(1, sessionId, keyId, input, iv, &output, nullptr);
        _hidl_cb(st, output);
        return Void();
    }

    Return<void> decrypt(const SessionId& sessionId, const hidl_vec<uint8_t>& keyId,
                         const hidl_vec<uint8_t>& input, const hidl_vec<uint8_t>& iv,
                         decrypt_cb _hidl_cb) override {
        hidl_vec<uint8_t> output;
        Status st = runCryptoOp(2, sessionId, keyId, input, iv, &output, nullptr);
        _hidl_cb(st, output);
        return Void();
    }

    Return<void> sign(const SessionId& sessionId, const hidl_vec<uint8_t>& keyId,
                      const hidl_vec<uint8_t>& message, sign_cb _hidl_cb) override {
        hidl_vec<uint8_t> signature;
        Status st = runCryptoOp(3, sessionId, keyId, message, {}, &signature, nullptr);
        _hidl_cb(st, signature);
        return Void();
    }

    Return<void> verify(const SessionId& sessionId, const hidl_vec<uint8_t>& keyId,
                        const hidl_vec<uint8_t>& message, const hidl_vec<uint8_t>& signature,
                        verify_cb _hidl_cb) override {
        bool match = false;
        Status st = runCryptoOp(4, sessionId, keyId, message, signature, nullptr, &match);
        _hidl_cb(st, match);
        return Void();
    }

    Return<void> signRSA(const SessionId&, const hidl_string&, const hidl_vec<uint8_t>&,
                         const hidl_vec<uint8_t>&, signRSA_cb _hidl_cb) override {
        _hidl_cb(Status::ERROR_DRM_CANNOT_HANDLE, {});
        return Void();
    }

    Return<void> setListener(const sp<IDrmPluginListener>& listener) override {
        std::lock_guard<std::mutex> lock(mu_);
        listener_ = listener;
        return Void();
    }

    Return<void> sendEvent(EventType, const SessionId&, const hidl_vec<uint8_t>&) override {
        return Void();
    }

    Return<void> sendExpirationUpdate(const SessionId&, int64_t) override {
        return Void();
    }

    Return<void> sendKeysChange(const SessionId&, const hidl_vec<KeyStatus>&, bool) override {
        return Void();
    }
};

class PocketDrmFactory final : public IDrmFactory {
public:
    Return<bool> isCryptoSchemeSupported(const hidl_array<uint8_t, 16>& uuid) override {
        Writer w(kSubIsSchemeSupported, 0);
        w.writeRaw(uuid.data(), 16);
        std::vector<uint8_t> resp;
        if (!hostDrmRpc(w.data(), &resp)) return false;
        Reader r(resp);
        Status st = Status::ERROR_DRM_UNKNOWN;
        uint8_t ok = 0;
        if (!r.readStatus(&st) || !r.readU8(&ok)) return false;
        return st == Status::OK && ok != 0;
    }

    Return<bool> isContentTypeSupported(const hidl_string& mimeType) override {
        Writer w(kSubIsMimeSupported, 0);
        w.writeString(mimeType.c_str());
        std::vector<uint8_t> resp;
        if (!hostDrmRpc(w.data(), &resp)) return false;
        Reader r(resp);
        Status st = Status::ERROR_DRM_UNKNOWN;
        uint8_t ok = 0;
        if (!r.readStatus(&st) || !r.readU8(&ok)) return false;
        return st == Status::OK && ok != 0;
    }

    Return<void> createPlugin(const hidl_array<uint8_t, 16>& uuid, const hidl_string& appPackageName,
                              createPlugin_cb _hidl_cb) override {
        Writer w(kSubCreatePlugin, 0);
        w.writeRaw(uuid.data(), 16);
        w.writeString(appPackageName.c_str());
        std::vector<uint8_t> resp;
        Status st = Status::ERROR_DRM_CANNOT_HANDLE;
        int32_t pluginId = 0;
        if (hostDrmRpc(w.data(), &resp)) {
            Reader r(resp);
            if (!r.readStatus(&st) || !r.readI32(&pluginId)) {
                st = Status::ERROR_DRM_UNKNOWN;
                pluginId = 0;
            }
        }
        if (st == Status::OK && pluginId > 0) {
            sp<IDrmPlugin> plugin = new PocketDrmPlugin(pluginId);
            _hidl_cb(Status::OK, plugin);
        } else {
            _hidl_cb(st == Status::OK ? Status::ERROR_DRM_CANNOT_HANDLE : st, nullptr);
        }
        return Void();
    }
};

}  // namespace

extern "C" IBase* pocketCreateDrmService32(const char* descriptor) {
    if (!descriptor || strcmp(descriptor, "android.hardware.drm@1.0::IDrmFactory") != 0) {
        return nullptr;
    }
    static sp<IBase> factory = new PocketDrmFactory();
    return factory.get();
}
