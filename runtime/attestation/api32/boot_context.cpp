// SPDX-License-Identifier: GPL-3.0-only
//
// Pocket API 32 self-contained TEESimulator Keymaster 4.1 HAL adapter.
//
// When the owner selects the `teesimulator` backend in Pocket Manager, there is
// NO host passthrough: this library is preloaded into `pocket-crypto-api32`
// (`pocket-keymaster`) and turns the guest's local Keymaster 4.1 HAL into a
// self-contained simulated TEE HAL driven solely by
// `/data/misc/keystore/pocket-teesim.json`:
//
//   1. CreateKeymasterDevice(SecurityLevel):
//      Upgrades the HAL from SecurityLevel::SOFTWARE (0) to
//      SecurityLevel::TRUSTED_ENVIRONMENT (1) so `getHardwareInfo()`,
//      `PureSoftKeymasterContext::GetSecurityLevel()`, and
//      `AttestationContext::GetSecurityLevel()` all report TRUSTED_ENVIRONMENT.
//      AOSP's `build_attestation_record()` then emits `RootOfTrust` in
//      `teeEnforced` ([704]) with `attestationSecurityLevel = 1` instead of
//      software-only attestation.
//
//   2. GetVerifiedBootParams():
//      Supplies locked/verified boot parameters (state, lock, 32-byte key and
//      vbmeta digest) from `bootInfo` in `pocket-teesim.json`.
//
//   3. getAttestationKey() / getAttestationChain():
//      Serves owner-supplied EC/RSA attestation keys and certificate chains
//      from `profiles[].keyboxB64` (standard keybox.xml) when present, falling
//      back via `dlsym(RTLD_NEXT, ...)` to stock `libsoft_attestation_cert.so`
//      when no real keybox is configured.
//
// Every interposed signature and calling convention was verified directly
// against the shipped Android 12L AArch64 binaries (`pocket-crypto-api32`,
// `libkeymaster41.so`, `libpuresoftkeymasterdevice.so`, `libkeymaster_portable.so`,
// `libsoft_attestation_cert.so`).

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "teesim_config.h"

struct kblob {
    const uint8_t* data;
    size_t size;
};

// Matches keymaster::AttestationContext::VerifiedBootParams on AArch64.
struct vboot_params {
    kblob verified_boot_key;
    kblob verified_boot_hash;
    int32_t verified_boot_state;
    bool device_locked;
};
static_assert(sizeof(vboot_params) == 40, "VerifiedBootParams layout");

// Matches keymaster::CertificateChain return ABI on AArch64:
// non-trivial destructor guarantees indirect return via x8 (sret), identical to
// libsoft_attestation_cert.so's keymaster::getAttestationChain().
struct CertChainReturn {
    kblob* entries;
    size_t entry_count;
    CertChainReturn() : entries(nullptr), entry_count(0) {}
    ~CertChainReturn() {}
};
static_assert(sizeof(CertChainReturn) == 16, "keymaster_cert_chain_t layout");

namespace {

constexpr const char* kConfigPath = "/data/misc/keystore/pocket-teesim.json";
constexpr int32_t kSecurityLevelTrustedEnvironment = 1;
constexpr int32_t kKmErrorOk = 0;
constexpr int32_t kKmErrorUnsupportedAlgorithm = -4;
constexpr int32_t kKmErrorMemoryAllocationFailed = -41;

// Static buffers: HAL Binder threads have small stacks.
char gJsonText[128 * 1024];
uint8_t gXmlScratch[pocket_teesim::kMaxXmlBytes];
pocket_teesim::Config gConfig;
vboot_params gBootParams;
kblob gRsaKeyBlob;
kblob gEcKeyBlob;
pthread_once_t gInitOnce = PTHREAD_ONCE_INIT;

void initConfig() {
    pocket_teesim::initDefaults(&gConfig);
    FILE* file = fopen(kConfigPath, "rb");
    if (file) {
        const size_t length = fread(gJsonText, 1, sizeof(gJsonText) - 1, file);
        fclose(file);
        if (length > 0 && length < sizeof(gJsonText) - 1) {
            gJsonText[length] = '\0';
            pocket_teesim::parseConfigJson(gJsonText, length, &gConfig, gXmlScratch,
                                           sizeof(gXmlScratch));
        }
    }
    gBootParams.verified_boot_key = {gConfig.boot_key, pocket_teesim::kBootBlobLength};
    gBootParams.verified_boot_hash = {gConfig.boot_hash, pocket_teesim::kBootBlobLength};
    gBootParams.verified_boot_state = gConfig.boot_state;
    gBootParams.device_locked = gConfig.device_locked;

    gRsaKeyBlob = {gConfig.rsa.key_der, gConfig.rsa.key_len};
    gEcKeyBlob = {gConfig.ec.key_der, gConfig.ec.key_len};
}

void ensureInitialized() {
    pthread_once(&gInitOnce, initConfig);
}

const pocket_teesim::KeyboxSlot* keyboxSlotFor(int32_t alg) {
    if (alg == pocket_teesim::kAlgEc && gConfig.ec.valid) return &gConfig.ec;
    if (alg == pocket_teesim::kAlgRsa && gConfig.rsa.valid) return &gConfig.rsa;
    return nullptr;
}

using OperatorNewArrayNothrowFn = void* (*)(size_t, const void*);
using OperatorDeleteArrayFn = void (*)(void*);

bool resolveCppArrayAlloc(OperatorNewArrayNothrowFn* out_new, const void** out_nothrow,
                          OperatorDeleteArrayFn* out_del) {
    void* fn_new = dlsym(RTLD_DEFAULT, "_ZnamRKSt9nothrow_t");
    void* sym_nothrow = dlsym(RTLD_DEFAULT, "_ZSt7nothrow");
    void* fn_del = dlsym(RTLD_DEFAULT, "_ZdaPv");
    if (!fn_new || !sym_nothrow || !fn_del) return false;
    *out_new = reinterpret_cast<OperatorNewArrayNothrowFn>(fn_new);
    *out_nothrow = sym_nothrow;
    *out_del = reinterpret_cast<OperatorDeleteArrayFn>(fn_del);
    return true;
}

}  // namespace

// -----------------------------------------------------------------------------
// 1. Upgrade local Keymaster 4.1 HAL to SecurityLevel::TRUSTED_ENVIRONMENT (1).
// -----------------------------------------------------------------------------
extern "C" __attribute__((visibility("default")))
void* pocket_create_keymaster_device(int32_t security_level) {
    ensureInitialized();
    using CreateFn = void* (*)(int32_t);
    static constexpr const char* kSym =
        "_ZN9keymaster4V4_121CreateKeymasterDeviceEN7android8hardware9keymaster4V4_013SecurityLevelE";
    CreateFn real_create = reinterpret_cast<CreateFn>(dlsym(RTLD_NEXT, kSym));
    if (!real_create) return nullptr;
    // Always promote SOFTWARE (0) to TRUSTED_ENVIRONMENT (1) under teesimulator.
    const int32_t effective_level =
        (security_level == 0) ? kSecurityLevelTrustedEnvironment : security_level;
    return real_create(effective_level);
}

__asm__(
    ".globl _ZN9keymaster4V4_121CreateKeymasterDeviceEN7android8hardware9keymaster4V4_013SecurityLevelE\n"
    ".set _ZN9keymaster4V4_121CreateKeymasterDeviceEN7android8hardware9keymaster4V4_013SecurityLevelE, "
    "pocket_create_keymaster_device\n");

// -----------------------------------------------------------------------------
// 2. Supply VerifiedBootParams from pocket-teesim.json bootInfo.
// -----------------------------------------------------------------------------
extern "C" __attribute__((visibility("default")))
const vboot_params* pocket_verified_boot_params(const void* self, int32_t* error) {
    (void)self;
    ensureInitialized();
    if (error) *error = kKmErrorOk;
    return &gBootParams;
}

#define POCKET_BOOT_PARAMS(symbol) \
    __asm__(".globl " symbol "\n.set " symbol ", pocket_verified_boot_params\n")

POCKET_BOOT_PARAMS(
    "_ZNK9keymaster24PureSoftKeymasterContext21GetVerifiedBootParamsEP17keymaster_error_t");
POCKET_BOOT_PARAMS(
    "_ZNK9keymaster22SoftAttestationContext21GetVerifiedBootParamsEP17keymaster_error_t");
POCKET_BOOT_PARAMS(
    "_ZThn16_NK9keymaster24PureSoftKeymasterContext21GetVerifiedBootParamsEP17keymaster_error_t");
POCKET_BOOT_PARAMS(
    "_ZThn8_NK9keymaster22SoftAttestationContext21GetVerifiedBootParamsEP17keymaster_error_t");

// -----------------------------------------------------------------------------
// 3. Serve owner-supplied keybox attestation key & chain when configured.
// -----------------------------------------------------------------------------
extern "C" __attribute__((visibility("default")))
const kblob* pocket_get_attestation_key(int32_t algorithm, int32_t* error) {
    ensureInitialized();
    if (const pocket_teesim::KeyboxSlot* slot = keyboxSlotFor(algorithm)) {
        if (error) *error = kKmErrorOk;
        return (algorithm == pocket_teesim::kAlgEc) ? &gEcKeyBlob : &gRsaKeyBlob;
    }
    using KeyFn = const kblob* (*)(int32_t, int32_t*);
    static constexpr const char* kSym =
        "_ZN9keymaster17getAttestationKeyE21keymaster_algorithm_tP17keymaster_error_t";
    KeyFn real_fn = reinterpret_cast<KeyFn>(dlsym(RTLD_NEXT, kSym));
    if (real_fn) return real_fn(algorithm, error);
    if (error) *error = kKmErrorUnsupportedAlgorithm;
    return nullptr;
}

__asm__(
    ".globl _ZN9keymaster17getAttestationKeyE21keymaster_algorithm_tP17keymaster_error_t\n"
    ".set _ZN9keymaster17getAttestationKeyE21keymaster_algorithm_tP17keymaster_error_t, "
    "pocket_get_attestation_key\n");

__attribute__((visibility("default")))
CertChainReturn pocket_get_attestation_chain(int32_t algorithm, int32_t* error)
    __asm__("_ZN9keymaster19getAttestationChainE21keymaster_algorithm_tP17keymaster_error_t");

CertChainReturn pocket_get_attestation_chain(int32_t algorithm, int32_t* error) {
    ensureInitialized();
    if (const pocket_teesim::KeyboxSlot* slot = keyboxSlotFor(algorithm)) {
        OperatorNewArrayNothrowFn cpp_new = nullptr;
        const void* cpp_nothrow = nullptr;
        OperatorDeleteArrayFn cpp_del = nullptr;
        if (resolveCppArrayAlloc(&cpp_new, &cpp_nothrow, &cpp_del)) {
            CertChainReturn chain;
            const size_t count = slot->cert_count;
            kblob* entries =
                static_cast<kblob*>(cpp_new(count * sizeof(kblob), cpp_nothrow));
            if (!entries) {
                if (error) *error = kKmErrorMemoryAllocationFailed;
                return chain;
            }
            memset(entries, 0, count * sizeof(kblob));
            for (size_t i = 0; i < count; ++i) {
                const size_t clen = slot->cert_len[i];
                uint8_t* copy = static_cast<uint8_t*>(cpp_new(clen, cpp_nothrow));
                if (!copy) {
                    for (size_t j = 0; j < i; ++j) {
                        cpp_del(const_cast<uint8_t*>(entries[j].data));
                    }
                    cpp_del(entries);
                    if (error) *error = kKmErrorMemoryAllocationFailed;
                    return chain;
                }
                memcpy(copy, slot->cert_der[i], clen);
                entries[i].data = copy;
                entries[i].size = clen;
            }
            chain.entries = entries;
            chain.entry_count = count;
            if (error) *error = kKmErrorOk;
            return chain;
        }
    }
    using ChainFn = CertChainReturn (*)(int32_t, int32_t*);
    static constexpr const char* kSym =
        "_ZN9keymaster19getAttestationChainE21keymaster_algorithm_tP17keymaster_error_t";
    ChainFn real_fn = reinterpret_cast<ChainFn>(dlsym(RTLD_NEXT, kSym));
    if (real_fn) return real_fn(algorithm, error);
    if (error) *error = kKmErrorUnsupportedAlgorithm;
    return CertChainReturn();
}
