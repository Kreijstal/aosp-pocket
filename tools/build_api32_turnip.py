#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the opt-in Android 12L Adreno graphics bundle and standalone probes."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from build_api32_graphics import build_hal
from build_boot import reserve_interpreter
from prepare_api32 import CACHE, ROOT, prepare

# AOSP platform/external/{mesa3d,libdrm}. Extract the commits, never patch a
# developer's checkout. Use the Android 12L reference binary for libdrm.
MESA = 'd4b6f1eba289310b16ee77bedb3c1cf467b6b6fd'
DRM = 'abd25312f278da5cbeeca6a9b5fc1c5ea6dabc23'
PATCH = ROOT / 'runtime/api32/mesa-turnip.patch'
EGL = ('libEGL_mesa.so', 'libGLESv1_CM_mesa.so', 'libGLESv2_mesa.so')
PAYLOAD = (
    *('vendor/lib64/egl/' + name for name in EGL),
    # The generated Android 12L sphal namespace only searches vendor paths.
    # Neither Gallium nor libdrm is on its list of shared system libraries.
    'vendor/lib64/libgallium_dri.so',
    'vendor/lib64/libvulkan_freedreno.so',
    'vendor/lib64/libdrm.so',
    'vendor/lib64/hw/gralloc.turnip.so',
    'vendor/lib64/hw/hwcomposer.pocket.so',
    'system/bin/pocket-turnip-check',
    'system/etc/pocket-licenses/mesa.txt',
)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def extract(repo, commit, dest, patch=None):
    if dest.exists():
        return
    with tempfile.TemporaryDirectory(dir=dest.parent) as temp:
        archive = Path(temp) / 'source.tar'
        source = Path(temp) / 'source'
        source.mkdir()
        subprocess.run(['git', '-C', repo, 'archive', '--output', archive, commit], check=True)
        subprocess.run(['tar', '-xf', archive, '-C', source], check=True)
        if patch:
            subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', patch], cwd=source, check=True)
        source.rename(dest)


def cross_file(work, llvm, drm, libs):
    # Link against the actual guest binary. This catches accidental imports of
    # more recent libdrm symbols while compiling against Mesa's matching headers.
    pc = work / 'pkgconfig'
    pc.mkdir(exist_ok=True)
    (pc / 'libdrm.pc').write_text(f'''Name: libdrm
Description: Android libdrm
Version: 2.4.124
Libs: -L"{libs}" -ldrm
Cflags: -I"{drm}" -I"{drm}/include/drm"
''')
    cross = work / 'android.cross'
    cross.write_text(f'''[binaries]
c = '{llvm}/aarch64-linux-android32-clang'
cpp = ['{llvm}/aarch64-linux-android32-clang++', '-fno-exceptions', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments']
ar = '{llvm}/llvm-ar'
strip = '{llvm}/llvm-strip'
c_ld = 'lld'
cpp_ld = 'lld'
pkg-config = ['env', 'PKG_CONFIG_PATH=', 'PKG_CONFIG_LIBDIR={pc}', 'pkg-config']
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
[built-in options]
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_link_args = ['-Wl,-z,max-page-size=16384']
''')
    return cross


def build_mesa(work, llvm, mesa, drm, libs, jobs):
    cross = cross_file(work, llvm, drm, libs)
    options = ['--cross-file', cross, '--wrap-mode=nofallback', '--buildtype=release',
               '-Db_ndebug=true', '-Dplatforms=android', '-Dplatform-sdk-version=32',
               '-Dandroid-stub=true', '-Dllvm=disabled', '-Dzstd=disabled', '-Dexpat=disabled',
               '-Dglx=disabled', '-Dgbm=disabled']
    # Turnip with only KGSL disables DRM in Mesa. Zink needs the DRI image
    # loader for Android native buffers, so use separate build directories.
    builds = {
        'vk': (['-Dgallium-drivers=', '-Dvulkan-drivers=freedreno', '-Dfreedreno-kmds=kgsl',
                # Private ICD only. Zink requires KHR_dynamic_rendering, which
                # Mesa's Android API 32 extension filter otherwise hides.
                '-Dandroid-strict=false', '-Degl=disabled', '-Dopengl=false',
                '-Dgles1=disabled', '-Dgles2=disabled'],
               ['src/freedreno/vulkan/libvulkan_freedreno.so']),
        'gl': (['-Dgallium-drivers=zink', '-Dvulkan-drivers=', '-Degl=enabled',
                '-Dopengl=true', '-Dgles1=enabled', '-Dgles2=enabled',
                '-Degl-lib-suffix=_mesa', '-Dgles-lib-suffix=_mesa'],
               ['src/egl/libEGL_mesa.so', 'src/mapi/es1api/libGLESv1_CM_mesa.so',
                'src/mapi/es2api/libGLESv2_mesa.so', 'src/gallium/targets/dri/libgallium_dri.so']),
    }
    for kind, (args, targets) in builds.items():
        build = work / kind
        subprocess.run(['meson', 'setup', build, mesa, *options, *args], check=True)
        subprocess.run(['ninja', '-C', build, '-j', str(jobs), *targets], check=True)
        for target in targets:
            yield build / target


def build_probes(llvm, out):
    src = ROOT / 'runtime/tests/gpu'
    includes = [CACHE / name / 'include' for name in (
        'libhardware', 'system-core/libcutils', 'system-core/libsystem', 'system-core/libsync',
        'system-logging/liblog', 'frameworks-native/vulkan', 'frameworks-native/libs/nativebase',
        'frameworks-native/libs/nativewindow', 'frameworks-native/libs/arect')]
    cc = [llvm / 'aarch64-linux-android32-clang', '-O2', '-Wall', '-Wextra', '-Werror',
          '-Wno-deprecated-declarations', '-Wl,-z,max-page-size=16384', '-ldl']
    cc.extend('-I' + str(p) for p in includes)
    for name, args in [('vk', []), ('gles', ['-rdynamic']),
                       ('image', ['-lEGL', '-lGLESv2', '-lnativewindow']),
                       ('window', ['-L' + str(out), '-lEGL_mesa', '-lGLESv2_mesa'])]:
        subprocess.run([*cc, src / (name + '_probe.c'), *args, '-o', out / ('pocket-' + name + '-probe')],
                       check=True)
    # Keep a directly runnable copy for standalone tests. Manager supplies
    # this copy's interpreter when preparing its private root.
    check = out / 'pocket-turnip-check'
    shutil.copy2(out / 'pocket-window-probe', check)
    if not reserve_interpreter(check):
        raise ValueError('Missing Turnip check interpreter')


def load_bundle(directory, image=None):
    if image is not None:
        for path in ('system/lib64/libdmabufheap.so', 'apex/com.android.vndk.v32/lib64/libdmabufheap.so',
                     'vendor/lib64/hw/gralloc.pocket.so', 'vendor/lib64/egl/libEGL_swiftshader.so',
                     'vendor/lib64/egl/libGLESv1_CM_swiftshader.so', 'vendor/lib64/egl/libGLESv2_swiftshader.so'):
            if path not in image:
                raise ValueError('Missing API 32 graphics dependency: ' + path)
    receipt = json.loads((directory / 'turnip.json').read_text())
    if (receipt['sdk'], receipt['mesa'], receipt['libdrm'], receipt['patch']) != (32, MESA, DRM, digest(PATCH)):
        raise ValueError('Rebuild the API 32 Turnip bundle with the current source pins')
    files = {path: directory / Path(path).name for path in PAYLOAD}
    for path, source in files.items():
        if digest(source) != receipt['files'][path]:
            raise ValueError('Changed Turnip input: ' + path)
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ndk', type=Path, required=True)
    parser.add_argument('--mesa', type=Path, required=True, help='AOSP external/mesa3d git checkout')
    parser.add_argument('--libdrm', type=Path, required=True, help='AOSP external/libdrm git checkout')
    parser.add_argument('--out', type=Path, default=CACHE / 'graphics/turnip')
    parser.add_argument('--jobs', type=int, default=12)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    ndk = args.ndk.resolve()
    out = args.out.resolve()
    llvm = ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin'
    key = hashlib.sha256((MESA + DRM + digest(PATCH) + digest(Path(__file__)) + str(ndk)
                          + digest(ndk / 'source.properties')).encode()).hexdigest()[:16]
    work = CACHE / 'turnip-build' / key
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    mesa, drm = work / 'mesa', work / 'libdrm'
    extract(args.mesa, MESA, mesa, PATCH)
    extract(args.libdrm, DRM, drm)
    libs = prepare() / 'system/lib64'
    shutil.copy2(libs / 'libdrm.so', out / 'libdrm.so')
    for lib in build_mesa(work, llvm, mesa, drm, libs, args.jobs):
        subprocess.run([llvm / 'llvm-strip', '--strip-unneeded', lib, '-o', out / lib.name], check=True)
        # Meson's build-tree RUNPATH points at Android stubs and the local
        # reference image. Use only the guest linker's paths at runtime.
        subprocess.run(['patchelf', '--set-rpath', '', out / lib.name], check=True)
        subprocess.run(['patchelf', '--remove-rpath', out / lib.name], check=True)
    hal = build_hal(ndk, turnip=True)
    for name in ('gralloc.turnip.so', 'hwcomposer.pocket.so'):
        shutil.copy2(hal / name, out / name)
    shutil.copy2(mesa / 'LICENSE', out / 'mesa.txt')
    build_probes(llvm, out)
    receipt = {'sdk': 32, 'mesa': MESA, 'libdrm': DRM, 'patch': digest(PATCH),
               'files': {path: digest(out / Path(path).name) for path in PAYLOAD}}
    (out / 'turnip.json').write_text(json.dumps(receipt, indent=2) + '\n')
    load_bundle(out)
    print('API32_TURNIP_BUILD_PASS', out)


if __name__ == '__main__':
    main()
