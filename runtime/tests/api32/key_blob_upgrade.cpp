// SPDX-License-Identifier: GPL-3.0-only
// Run against the pinned guest Keymaster library, with and without the adapter preload.
#include <keymaster/key.h>
#include <keymaster/key_blob_utils/integrity_assured_key_blob.h>
#include <dlfcn.h>
#include <optional>
#include <stdio.h>
#include <string.h>

using namespace keymaster;
namespace keymaster {
extern KeymasterBlob softwareRootOfTrust;
keymaster_error_t BuildHiddenAuthorizations(const AuthorizationSet&, AuthorizationSet*, const KeymasterBlob&);
}
class TestKey final : public Key {
  public:
    TestKey(AuthorizationSet hardware, AuthorizationSet software)
        : Key(std::move(hardware), std::move(software), nullptr) {
        static const uint8_t material[32] = {1, 2, 3};
        key_material() = KeymasterKeyBlob(material, sizeof(material));
    }
    keymaster_error_t formatted_key_material(keymaster_key_format_t, UniquePtr<uint8_t[]>*, size_t*) const override {
        return KM_ERROR_UNIMPLEMENTED;
    }
};
using Upgrade = keymaster_error_t (*)(const void*, uint32_t, uint32_t,
        std::optional<uint32_t>, std::optional<uint32_t>, const AuthorizationSet&, KeymasterKeyBlob*);
static constexpr const char* SYMBOL = "_ZN9keymaster22FullUpgradeSoftKeyBlobERKNSt3__110unique_ptrINS_3KeyENS0_14default_deleteIS2_EEEEjjNS0_8optionalIjEES9_RKNS_16AuthorizationSetEPNS_14TKeymasterBlobI20keymaster_key_blob_tEE";
static void require(bool ok, const char* message) {
    if (!ok) { fprintf(stderr, "FAIL %s\n", message); exit(1); }
}
int main(int argc, char** argv) {
    require(argc == 2, "expected original or fixed");
    bool fixed = !strcmp(argv[1], "fixed");
    auto upgrade = reinterpret_cast<Upgrade>(dlsym(RTLD_DEFAULT, SYMBOL));
    require(upgrade, "upgrade symbol");
    AuthorizationSet hardware, software, parameters, hidden;
    hardware.push_back(TAG_ALGORITHM, KM_ALGORITHM_AES);
    hardware.push_back(TAG_PURPOSE, KM_PURPOSE_DECRYPT);
    hardware.push_back(TAG_KEY_SIZE, 256);
    hardware.push_back(TAG_USER_SECURE_ID, static_cast<uint64_t>(123456789));
    hardware.push_back(TAG_AUTH_TIMEOUT, 15);
    hardware.push_back(TAG_OS_VERSION, 120000);
    hardware.push_back(TAG_OS_PATCHLEVEL, 202401);
    TestKey key(hardware, software); const Key* owner = &key; KeymasterKeyBlob upgraded;
    require(upgrade(&owner, 120000, 202610, {}, {}, parameters, &upgraded) == KM_ERROR_OK, "patch upgrade status");
    require(upgraded.key_material_size > 8, "complete upgraded blob");
    KeymasterKeyBlob material; AuthorizationSet newHardware, newSoftware;
    require(BuildHiddenAuthorizations(parameters, &hidden, softwareRootOfTrust) == KM_ERROR_OK, "hidden authorizations");
    require(DeserializeIntegrityAssuredBlob(upgraded, hidden, &material, &newHardware, &newSoftware) == KM_ERROR_OK, "integrity check");
    uint32_t patch = 0;
    require(newHardware.GetTagValue(TAG_OS_PATCHLEVEL, &patch), "hardware patch exists");
    printf("hardware_patch=%u upgraded_bytes=%zu\n", patch, upgraded.key_material_size);
    require(patch == (fixed ? 202610U : 202401U), "expected hardware patch behavior");
    uint64_t sid = 0; uint32_t timeout = 0;
    require(newHardware.GetTagValue(TAG_USER_SECURE_ID, &sid) && sid == 123456789,
            "credential binding preserved");
    require(newHardware.GetTagValue(TAG_AUTH_TIMEOUT, &timeout) && timeout == 15,
            "authentication timeout preserved");
    require(newHardware.Contains(TAG_PURPOSE, KM_PURPOSE_DECRYPT), "key purpose preserved");
    require(material.key_material_size == key.key_material().key_material_size &&
            !memcmp(material.key_material, key.key_material().key_material, material.key_material_size), "key material preserved");
    TestKey repeated(newHardware, newSoftware); owner = &repeated;
    KeymasterKeyBlob noOp;
    require(upgrade(&owner, 120000, 202610, {}, {}, parameters, &noOp) == KM_ERROR_OK, "repeat upgrade status");
    printf("repeat_upgrade_bytes=%zu\n", noOp.key_material_size);
    require(fixed ? noOp.key_material_size > 8 : noOp.key_material_size == 0, "expected no-op behavior");
    KeymasterKeyBlob downgrade;
    auto error = upgrade(&owner, 120000, 202312, {}, {}, parameters, &downgrade);
    if (fixed) require(error == KM_ERROR_INVALID_ARGUMENT, "patch downgrade rejected");
    if (fixed) {
        AuthorizationSet softVersions;
        softVersions.push_back(TAG_OS_VERSION, 120000); softVersions.push_back(TAG_OS_PATCHLEVEL, 202401);
        TestKey soft({}, softVersions); owner = &soft; KeymasterKeyBlob softBlob;
        require(upgrade(&owner, 120000, 202610, 202611U, 20261105U, parameters, &softBlob) == KM_ERROR_OK, "software and optional versions upgrade");
        AuthorizationSet hw, sw;
        require(DeserializeIntegrityAssuredBlob(softBlob, hidden, &material, &hw, &sw) == KM_ERROR_OK, "software blob integrity");
        require(sw.GetTagValue(TAG_OS_PATCHLEVEL, &patch) && patch == 202610, "software patch updated");
        require(sw.GetTagValue(TAG_VENDOR_PATCHLEVEL, &patch) && patch == 202611, "vendor patch updated");
        require(sw.GetTagValue(TAG_BOOT_PATCHLEVEL, &patch) && patch == 20261105, "boot patch updated");
    }
    puts(fixed ? "KEY_BLOB_UPGRADE_FIXED_PASS" : "KEY_BLOB_UPGRADE_ORIGINAL_BUG_REPRODUCED");
    return 0;
}
