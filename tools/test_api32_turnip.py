#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify an API 32 GPU image against its local driver bundle and software fallback."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import zipfile

from build_api32_turnip import CACHE, load_bundle
from build_boot import headers


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--turnip-dir', type=Path, default=CACHE / 'graphics/turnip')
    args = parser.parse_args()
    with zipfile.ZipFile(args.image) as archive:
        manifest = json.loads(archive.read('pocket-image.json'))
        assert manifest['sdk'] == 32 and manifest['abi'] == 'arm64-v8a'
        entries = manifest['entries']
        bundle = load_bundle(args.turnip_dir, entries)
        profile = archive.read('system/etc/pocket-profile.prop').splitlines()
        for key, value in [(b'ro.hardware.gralloc=', b'pocket'), (b'ro.hardware.egl=', b'swiftshader')]:
            assert [line for line in profile if line.startswith(key)] == [key + value]
        # Android loads EGL in the isolated sphal namespace. A successful
        # bootstrap check alone cannot detect misplaced secondary libraries.
        for name in ('libgallium_dri.so', 'libvulkan_freedreno.so', 'libdrm.so'):
            assert 'vendor/lib64/' + name in bundle
        assert 'vendor/lib64/libvulkan.so' not in bundle
        for name, path in bundle.items():
            data = archive.read(name)
            assert data == path.read_bytes(), name
            assert hashlib.sha256(data).hexdigest() == entries[name]['sha256'], name
            if name.endswith('.so'):
                tags = subprocess.check_output(['readelf', '-d', path], text=True)
                assert '(RUNPATH)' not in tags and '(RPATH)' not in tags, name
        check = 'system/bin/pocket-turnip-check'
        assert entries[check]['mode'] == 0o755
        assert [p[5] for _, p in headers(archive.read(check)) if p[0] == 3] == [513]
        assert not any('system/bin/pocket-' + key + '-probe' in entries
                       for key in ('gles', 'window', 'image', 'vk'))
    print('API32_TURNIP_IMAGE_PASS', args.image)


if __name__ == '__main__':
    main()
