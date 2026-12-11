# Changing the guest patch level can corrupt encrypted storage protector keys

Status: resolved and validated on CV72. Root cause reproduced against the shipped Keymaster library, fix implemented and packaged in test Manager 0.78.191, and all acceptance checks completed.

Severity: high availability impact. Affected guests can lose access to their encrypted application data even when the owner knows the correct password.

## Environment

- Pocket Manager 0.78.190, package `dev.kreijstal.aosppocket.api32managerimage`.
- Android 12L/API 32 ARM64 guest on CV72, hosted by LineageOS Cuttlefish on the Pi.
- Android 12L image SHA-256: `e99e525c03ec8d8afe367d84a0957b8aaecd667dc25b3c4ff6f34f011d2252e1`.
- Attestation backend: TEESimulator; credential-encrypted private storage enabled.

## Reproduction sequence

1. Select TEESimulator in Pocket Manager and start Android 12L.
2. Set a guest screen-lock password and enable encrypted private storage.
3. Restart and unlock the guest. This initially succeeded on CV72; Attest Probe reported secure lock and encrypted storage as passing.
4. Increase `ro.build.version.security_patch` through guest property overrides, restart, then attempt to unlock with the same password. Repeated key-upgrade attempts corrupt the protector.

On the affected CV72 instance, step 4 leaves user 0 in `RUNNING_LOCKED`. The affected protector recorded patch level `202401`; the active override had advanced to `2026-10-05`. Revolut remains installed, but cannot be tested normally while its user's credential-encrypted storage is locked.

## Expected behavior

The existing password unlocks the same encrypted data across guest, Manager and host restarts. Restarting a simulated hardware service must not invalidate Android's lock-screen protector key.

## Observed behavior

The following command reproduces the failure with the known lab password:

```sh
python3 tools/pocketctl.py --config /tmp/cv72-pocketctl.json shell -c \
  'cmd lock_settings verify --old rainbow'
```

It exits with status 255. The relevant exception chain is:

```text
java.lang.IllegalStateException: Failed to decrypt blob
  at com.android.server.locksettings.SyntheticPasswordCrypto.decryptBlob
Caused by: java.security.InvalidKeyException: Keystore operation failed
Caused by: android.security.KeyStoreException: Invalid key blob
```

The synthetic-password handle and associated files remain present. The failure occurs when Keystore begins using the protector key, rather than producing an ordinary incorrect-password response. No guest data or credentials were reset during diagnosis.

## Confirmed root cause

The affected protector's persisted key blob contains only the eight-byte Keymaster compatibility header `pKMblob\0`. Its original key material is gone. The Keystore entry and synthetic-password files still exist, but cannot decrypt credential-encrypted storage.

Pocket's simulated TEE puts OS version and patch-level authorizations in the hardware-enforced set. The pinned Android 12L [`FullUpgradeSoftKeyBlob`](https://android.googlesource.com/platform/system/keymaster/+/72feb64c50e24121a5d1765d0a7718ec744380c9/key_blob_utils/software_keyblobs.cpp) updates only the software-enforced set. After a patch-level increase, the hardware-enforced value remains old, so subsequent use continues to require an upgrade. Once the software-enforced values are current, a repeat upgrade reports success with an empty blob.

The pinned [`KeyMintDevice::upgradeKey` compatibility bridge](https://android.googlesource.com/platform/system/security/+/391dab55876a8a2cd12babf3dcee5cdd01350c07/keystore2/src/km_compat/km_compat.cpp) prefixes that empty result. Keystore persists the resulting eight-byte header before retrying the operation, destroying the usable key blob.

A native regression against the actual shipped library on CV72 reproduced both defects: upgrading a hardware-enforced patch from `202401` to `202610` left it at `202401`, and the next upgrade returned zero bytes. The patched adapter advanced it to `202610`, returned complete integrity-checked blobs on both calls, preserved key material, and rejected a patch-level downgrade.

An earlier rollback-resistance hypothesis was ruled out: the affected protector has neither rollback-resistance nor usage-count-limit tags. Android 12L's synthetic-password implementation does not request rollback resistance for this key.

## Fix

`runtime/attestation/api32/key_blob_upgrade.cpp` replaces the software key-blob upgrade helper in the simulated-TEE adapter. It updates each version tag in its owning authorization set, rejects downgrades, and always serializes a complete authenticated blob. Original cryptographic validation, key material, and credential authentication remain intact.

The rebuilt adapter is packaged in test Manager 0.78.191 and is installed automatically on the next guest start. The fix prevents new corruption; a protector already reduced to its compatibility header cannot be recovered from that header. With the owner's permission, CV72's guest data and CE vault were reset while retaining installed APKs and Manager settings for fresh validation.

## Acceptance checks

1. **Passed — isolate which keys fail on the original build:** `runtime/tests/api32/key_blob_upgrade.cpp` run against CV72's shipped `libkeymaster_portable.so` without preload reproduced both defects: upgrading a hardware-enforced `202401` key to `202610` left `hardware_patch=202401`, and a repeat upgrade returned `repeat_upgrade_bytes=0` (`KEY_BLOB_UPGRADE_ORIGINAL_BUG_REPRODUCED`), which `km_compat` prefixes into an 8-byte `pKMblob\0` header.
2. **Passed — verify key authentication and persistence on the fixed build:** With `LD_PRELOAD=/system/lib64/libpocket_teesim_api32.so` (SHA-256 `9a0eca19bfa9a1b11ad66e756c9510fadc9a719fe4932c572c546aee269b53a1`, bit-for-bit reproducible via `tools/build_teesim_api32.py`), the native regression passed (`hardware_patch=202610`, `repeat_upgrade_bytes=129`, downgrade rejected, `KEY_BLOB_UPGRADE_FIXED_PASS`). `runtime/tests/api32/KeymasterRestartProbe32.java` created ordinary and critical-to-device-encryption AES keys at `2024-01-05`; both survived the patch upgrade to `2026-10-05`, a Manager process restart, and three additional guest restart cycles.
3. **Passed — CE password, private-data canary, guest restarts and Manager restart:** After setting password `rainbow` and encrypting CE at `2024-01-05`, upgrading `ro.build.version.security_patch` to `2026-10-05`, and writing canaries to both `/data/user/0/dev.kreijstal.attestprobe/files/ce-restart-canary` and `/data/system_ce/0/pocket-ce-restart-canary` (SHA-256 `283afc90fbc3939b8cda7ec84ab71b51fc135ee184414b1c6f89cc475348a1f6`), both canaries survived a Manager process restart (PID `14087 -> 23225`) and two further guest stop/start cycles.
4. **Passed — correct password unlocks CE and wrong password does not:** Across the patch upgrade and all three restart cycles, an invalid password threw `SecurityException` and left user 0 in `RUNNING_LOCKED`, while the valid password unlocked CE to `RUNNING_UNLOCKED` with `/.pocket-ce-enabled` present.
5. **Passed — unchanged Attest Probe and Revolut retry after unlock:** On the unlocked guest (`2026-10-05`, TEESimulator, CE enabled, microG installed), the unchanged Attest Probe passed 68/86 device checks including `attestation_chain` (`TrustedEnvironment`, `deviceLocked=true`, `Verified`), `payload_classifier_verdict` (`0`), `device_secure`, `storage_encryption`, `runtime_keystore_nondumpable`, `runtime_storage_io`, and `gms_present` (only the 2 sideloaded-installer checks `installer_source` and `payload_installer_identity` failed). Revolut 10.151 installed and launched into `ProtectedRevolutApplication$q` without CE lock failures or crashes (reaching its separate environment-check screen, unrelated to CE unlock).
