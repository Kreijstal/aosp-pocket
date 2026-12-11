// SPDX-License-Identifier: GPL-3.0-only
// Preserve version authorizations in the set that owns them in simulated TEE keys.
#include <keymaster/key.h>
#include <keymaster/key_blob_utils/integrity_assured_key_blob.h>
#include <optional>
#include <string.h>

// These pinned declarations avoid the unrelated OpenSSL types pulled in by
// software_keyblobs.h. Their implementations remain the platform's own code.
namespace keymaster {
extern KeymasterBlob softwareRootOfTrust;
keymaster_error_t BuildHiddenAuthorizations(const AuthorizationSet&, AuthorizationSet*,
                                           const KeymasterBlob&);
}

namespace {
using namespace keymaster;

bool upgradeVersion(keymaster_tag_t tag, uint32_t value, bool allow_zero,
                    AuthorizationSet* hardware, AuthorizationSet* software) {
    bool found = false;
    for (AuthorizationSet* set : {hardware, software}) {
        int index = set->find(tag);
        if (index < 0) continue;
        found = true;
        if ((*set)[index].integer > value && !(allow_zero && value == 0)) return false;
        (*set)[index].integer = value;
    }
    if (!found) {
        keymaster_key_param_t parameter{};
        parameter.tag = tag; parameter.integer = value;
        software->push_back(parameter);
    }
    return hardware->is_valid() == AuthorizationSet::OK && software->is_valid() == AuthorizationSet::OK;
}
}

// The pinned platform uses std::__1, whereas NDK headers use std::__ndk1.
// Its unique_ptr<Key> reference is a single pointer; optional<uint32_t> is 8 bytes.
// Keep the exported platform signature explicit instead of exporting NDK STL names.
static_assert(sizeof(keymaster::UniquePtr<keymaster::Key>) == sizeof(void*), "Key owner ABI");
static_assert(sizeof(std::optional<uint32_t>) == 8, "Patch level ABI");
extern "C" __attribute__((visibility("default")))
keymaster_error_t pocket_upgrade_soft_key_blob(const void* owner, uint32_t os_version,
        uint32_t os_patchlevel, std::optional<uint32_t> vendor_patchlevel,
        std::optional<uint32_t> boot_patchlevel, const keymaster::AuthorizationSet& parameters,
        keymaster::KeymasterKeyBlob* upgraded) {
    using namespace keymaster;
    const Key* key = nullptr;
    if (!owner || !upgraded) return KM_ERROR_INVALID_ARGUMENT;
    memcpy(&key, owner, sizeof(key));
    if (!key) return KM_ERROR_INVALID_ARGUMENT;
    AuthorizationSet hardware(key->hw_enforced()), software(key->sw_enforced());
    if (!upgradeVersion(KM_TAG_OS_VERSION, os_version, true, &hardware, &software) ||
        !upgradeVersion(KM_TAG_OS_PATCHLEVEL, os_patchlevel, false, &hardware, &software) ||
        (vendor_patchlevel && !upgradeVersion(KM_TAG_VENDOR_PATCHLEVEL, *vendor_patchlevel,
                                              false, &hardware, &software)) ||
        (boot_patchlevel && !upgradeVersion(KM_TAG_BOOT_PATCHLEVEL, *boot_patchlevel,
                                            false, &hardware, &software)))
        return KM_ERROR_INVALID_ARGUMENT;
    AuthorizationSet hidden;
    auto error = BuildHiddenAuthorizations(parameters, &hidden, softwareRootOfTrust);
    if (error != KM_ERROR_OK) return error;
    // Always serialize a complete valid blob. The platform's compatibility bridge
    // otherwise prefixes an empty successful no-op result and persists just its header.
    return SerializeIntegrityAssuredBlob(key->key_material(), hidden, hardware, software, upgraded);
}

__asm__(
    ".globl _ZN9keymaster22FullUpgradeSoftKeyBlobERKNSt3__110unique_ptrINS_3KeyENS0_14default_deleteIS2_EEEEjjNS0_8optionalIjEES9_RKNS_16AuthorizationSetEPNS_14TKeymasterBlobI20keymaster_key_blob_tEE\n"
    ".set _ZN9keymaster22FullUpgradeSoftKeyBlobERKNSt3__110unique_ptrINS_3KeyENS0_14default_deleteIS2_EEEEjjNS0_8optionalIjEES9_RKNS_16AuthorizationSetEPNS_14TKeymasterBlobI20keymaster_key_blob_tEE, pocket_upgrade_soft_key_blob\n");
