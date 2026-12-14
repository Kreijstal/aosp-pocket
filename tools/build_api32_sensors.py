#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the 12L host sensors HIDL HAL, libpocket_sensors_api32.so."""
import argparse
from pathlib import Path
import subprocess
from prepare_api32 import ROOT, CACHE, prepare, prepare_sources, prepare_hidl

PACKAGES = ('android.hidl.base@1.0', 'android.hidl.manager@1.0',
            'android.hardware.sensors@1.0')


def build_sensors(ndk):
    prepare_sources(['libcxx', 'system-core', 'system-logging', 'libbase', 'libhardware',
                     'hardware-interfaces', 'libhidl', 'libhwbinder', 'libfmq'])
    reference = prepare()
    out = CACHE / 'sensors'
    generated = out / 'generated'
    generated.mkdir(parents=True, exist_ok=True)
    for package in PACKAGES:
        subprocess.run([str(prepare_hidl()), '-o', str(generated), '-Lc++-headers',
                        '-randroid.hidl:' + str(CACHE / 'libhidl/transport'),
                        '-randroid.hardware:' + str(CACHE / 'hardware-interfaces'), package], check=True)
    includes = [generated, CACHE / 'libhardware/include', CACHE / 'libbase/include',
                CACHE / 'system-logging/liblog/include', CACHE / 'libhidl/base/include',
                CACHE / 'libhidl/transport/include', CACHE / 'libhwbinder/include',
                CACHE / 'libfmq/include', CACHE / 'libfmq/base']
    includes += [CACHE / 'system-core' / name / 'include' for name in ('libutils', 'libcutils', 'libsystem')]
    llvm = ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin'
    clang = llvm / 'aarch64-linux-android32-clang++'
    libs = reference / 'system/lib64'
    bionic = reference / 'apex/com.android.runtime/lib64/bionic'
    target = out / 'libpocket_sensors_api32.so'
    subprocess.run([str(clang), '-DPOCKET_GUEST_API=32', '-D_LIBCPP_SUPPORT_XLOCALE_POSIX_L_FALLBACK_H',
                    '-DPAGE_SIZE=((size_t)getpagesize())',
                    '-nostdinc++', '-isystem', str(CACHE / 'libcxx/include'),
                    '-std=c++17', '-O2', '-fPIC', '-fno-rtti', '-fno-exceptions', '-nostdlib++',
                    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-Wno-inconsistent-missing-override', '-Wno-deprecated-declarations',
                    *['-I' + str(p) for p in includes],
                    '-shared', str(ROOT / 'runtime/api32/sensors_hal.cpp'),
                    str(bionic / 'libc.so'),
                    '-L' + str(libs), '-L' + str(bionic),
                    '-Wl,-rpath-link,' + str(libs), '-Wl,-rpath-link,' + str(bionic),
                    '-l:android.hardware.sensors@1.0.so',
                    '-lhidlbase', '-lutils', '-lcutils', '-lbase', '-llog', '-lc++',
                    '-Wl,--no-undefined', '-Wl,-z,max-page-size=16384',
                    '-Wl,-soname,libpocket_sensors_api32.so',
                    '-o', str(target)], check=True)
    print('API32_SENSORS_BUILD_PASS', target, flush=True)
    return target


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ndk', type=Path, required=True)
    build_sensors(parser.parse_args().ndk.resolve())
