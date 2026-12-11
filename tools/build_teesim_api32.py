#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the API 32 self-contained TEESimulator Keymaster HAL library (libpocket_teesim_api32.so).

When the `teesimulator` backend is selected, Pocket preloads this library into
`pocket-crypto-api32` with no host passthrough:
  - promotes CreateKeymasterDevice() to SecurityLevel::TRUSTED_ENVIRONMENT (1)
  - overrides GetVerifiedBootParams() from pocket-teesim.json bootInfo
  - serves owner-supplied keyboxB64 EC/RSA keys & cert chains (falling back to
    stock libsoft_attestation_cert.so when no keybox is configured)
  - upgrades version tags in their owning authorization set without losing key blobs.
"""
import argparse
import hashlib
import json
import subprocess
from pathlib import Path
from prepare_api32 import CACHE, prepare, prepare_sources

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'runtime/attestation/api32'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ndk', type=Path,
                        default=Path.home()/'.local/share/android-neutral-test/sdk/ndk/android-ndk-r27c')
    parser.add_argument('--out-dir', type=Path, default=ROOT/'out/teesim-api32')
    parser.add_argument('--guest-lib-dir', type=Path,
                        help='Version-matched API32 system/lib64 directory (otherwise prepare the pinned SDK)')
    args = parser.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    llvm = args.ndk/'toolchains/llvm/prebuilt/linux-x86_64/bin'
    if not (llvm/'aarch64-linux-android32-clang++').is_file():
        parser.error('NDK not found at %s' % args.ndk)
    prepare_sources(['system-keymaster', 'libhardware'])
    libraries = args.guest_lib_dir.resolve() if args.guest_lib_dir else prepare()/'system/lib64'
    for name in ('libkeymaster_portable.so', 'libc++.so'):
        if not (libraries/name).is_file():
            parser.error('Missing API32 guest library: '+str(libraries/name))
    release = args.out_dir/'libpocket_teesim_api32.so'
    subprocess.run([
        str(llvm/'aarch64-linux-android32-clang++'), '-std=c++17', '-O2', '-fPIC', '-shared',
        '-fvisibility=hidden', '-fno-rtti', '-fno-exceptions', '-nostdlib++',
        '-Wall', '-Wextra', '-Werror',
        '-isystem', str(CACHE/'system-keymaster/include'),
        '-isystem', str(CACHE/'libhardware/include'),
        '-Wl,-z,max-page-size=16384', '-Wl,--exclude-libs,ALL', '-Wl,--no-undefined',
        '-o', str(release), str(SOURCE/'boot_context.cpp'), str(SOURCE/'key_blob_upgrade.cpp'),
        '-L'+str(libraries), '-lkeymaster_portable', '-l:libc++.so', '-ldl'], check=True)
    subprocess.run([str(llvm/'llvm-strip'), '--strip-unneeded', str(release)], check=True)
    validation = {
        'api': 32, 'abi': 'arm64-v8a', 'nativeBuild': 'PASS',
        'interposed': [
            '_ZN9keymaster4V4_121CreateKeymasterDeviceEN7android8hardware9keymaster4V4_013SecurityLevelE',
            '_ZNK9keymaster24PureSoftKeymasterContext21GetVerifiedBootParamsEP17keymaster_error_t',
            '_ZNK9keymaster22SoftAttestationContext21GetVerifiedBootParamsEP17keymaster_error_t',
            '_ZThn16_NK9keymaster24PureSoftKeymasterContext21GetVerifiedBootParamsEP17keymaster_error_t',
            '_ZThn8_NK9keymaster22SoftAttestationContext21GetVerifiedBootParamsEP17keymaster_error_t',
            '_ZN9keymaster17getAttestationKeyE21keymaster_algorithm_tP17keymaster_error_t',
            '_ZN9keymaster19getAttestationChainE21keymaster_algorithm_tP17keymaster_error_t',
            '_ZN9keymaster22FullUpgradeSoftKeyBlobERKNSt3__110unique_ptrINS_3KeyENS0_14default_deleteIS2_EEEEjjNS0_8optionalIjEES9_RKNS_16AuthorizationSetEPNS_14TKeymasterBlobI20keymaster_key_blob_tEE',
        ],
        'activation': 'system-data/misc/keystore/pocket-attestation-backend = teesimulator '
                      'and system-data/misc/keystore/pocket-teesim.json (owner, 0600)',
        'preloadTarget': 'pocket-keymaster (/system/bin/pocket-crypto-api32)',
        'privateKeysBundled': False,
        'sha256': hashlib.sha256(release.read_bytes()).hexdigest(),
        'size': release.stat().st_size,
        'sources': {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
                    for p in (SOURCE/'boot_context.cpp', SOURCE/'key_blob_upgrade.cpp',
                              SOURCE/'teesim_config.h', ROOT/'tools/build_teesim_api32.py')},
        'guestLibraries': {name: hashlib.sha256((libraries/name).read_bytes()).hexdigest()
                           for name in ('libkeymaster_portable.so', 'libc++.so')},
    }
    (args.out_dir/'build-validation32.json').write_text(json.dumps(validation, indent=2) + '\n')
    print('PASS: API 32 adapter:', release, validation['size'], 'bytes')


if __name__ == '__main__':
    main()
