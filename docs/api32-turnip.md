# Android 12L guest GLES on Adreno

The optional ARM64 driver bundle lets Android's EGL loader select Mesa Zink
for guest GLES. Zink uses a private Turnip Vulkan driver on the host's KGSL
device. Android's system Vulkan loader and the guest's advertised Vulkan
features stay unchanged. SwiftShader is the default.

## Update an existing Manager

Install the `aosp-pocket-manager-0.78.201.apk` asset from
[Pocket 0.78.201](https://github.com/Kreijstal/aosp-pocket/releases/tag/pocket-0.78.201)
over the existing Manager. Stop the guest first and keep the installed
app and its data. Start Android 12L once so Manager downloads and verifies
the updated image. After that boot, stop the guest to change the GPU setting.

Release builds use package `dev.kreijstal.aosppocket.api32managerimage`,
the existing Manager signing certificate and an increasing version code.
The catalog in the APK and the published `pocket-images.json` must match.
The API 32 URL points to the ZIP on the same GitHub release as the APK.

## Build

Use the normal API 32 build environment with NDK r27c on Linux x86-64.
The Mesa cross-build also uses Meson, Ninja, pkg-config, patchelf, Bison,
Flex, glslangValidator, Python Mako and PyYAML. Set `NDK` to the NDK root
and `EXT` to a directory with these two AOSP Git checkouts.

| Checkout under `$EXT` | Required commit |
| --- | --- |
| [mesa3d](https://android.googlesource.com/platform/external/mesa3d) | `d4b6f1eba289310b16ee77bedb3c1cf467b6b6fd` |
| [libdrm](https://android.googlesource.com/platform/external/libdrm) | `abd25312f278da5cbeeca6a9b5fc1c5ea6dabc23` |

The builder extracts the pinned revisions into `out/api32/turnip-build`.
It compiles against the pinned libdrm headers and links the library from
the 12L reference image. It leaves both source checkouts untouched.

```sh
python3 tools/build_api32_turnip.py --ndk "$NDK" --mesa "$EXT/mesa3d" --libdrm "$EXT/libdrm"
make -f runtime/Makefile check-turnip-profile
```

Add `--turnip-dir out/api32/graphics/turnip` to the normal
`tools/build_api32_image.py` invocation with the complete runtime fixture.
The image builder checks the bundle hashes, keeps both software drivers,
and includes the updated Pocket composer and the startup check. The
standalone developer probes stay outside the image. Verify the resulting
ZIP with `python3 tools/test_api32_turnip.py --image "$IMAGE"`, where
`IMAGE` is the path to the ZIP. Build Manager with the resulting catalog.

## Select or recover

1. Select Android 12L and let Manager install the image. The first boot
   uses SwiftShader.
2. Stop the guest. On a host with readable `/dev/kgsl-3d0`, Settings shows
   **Adreno GPU acceleration** when the installed image has the bundle.
3. Enable it and start Android again. To switch back, stop the guest and
   clear the checkbox. No guest data reset is needed.

On each opted-in boot, Manager runs `pocket-turnip-check` under the guest
loader before init publishes read-only properties. The check renders eight
frames each to RGBA and RGBX native windows, waits for native fences and
verifies every pixel through gralloc. A successful check selects
`ro.hardware.egl=mesa` and `ro.hardware.gralloc=turnip` together. An error,
crash or eight-second timeout selects `swiftshader` and `pocket` for that
boot. Check `logs/turnip-check.log` in the API 32 instance and the
`guest_egl` field of `logs/display-performance.json`. The latter reports
the configured EGL profile. The host presenter has its own renderer.

## Driver checks

For standalone checks, copy the contents of `out/api32/graphics/turnip`
into an executable app-private directory on a compatible ARM64 Android
host. Run these commands from that directory in a subshell.

```sh
(
    set -e
    export LD_LIBRARY_PATH="$PWD:/system/lib64"
    ./pocket-vk-probe ./libvulkan_freedreno.so
    ./pocket-gles-probe libEGL_mesa.so libGLESv2_mesa.so 724 1608 60
    ./pocket-window-probe
)
```

The Vulkan probe checks a 64 MiB GPU fill. The GLES probe draws 40
blended quads per offscreen frame and checks a known blend result.
These timings exclude guest composition and display presentation.

Also test the generated 12L linker configuration. The isolated `sphal`
namespace needs Gallium, Turnip and libdrm in `/vendor/lib64`. In a
prepared Pocket 12L test root, run `pocket-image-probe` with the same
Binder and HIDL preloads as the graphics probe. It exercises Android
`AHardwareBuffer` allocation, EGLImage import, CPU-to-GL and GL-to-CPU
readback. This probe uses the platform EGL and GLES libraries. Use the
normal guest executable preparation step to reserve and bind its interpreter.

## Scope

The graphics probes passed on an Adreno 650. Color buffers use linear
DMA-BUFs allocated through Android's libdmabufheap, with a 64-pixel stride
alignment and four-row storage alignment. Pocket's composer still copies
completed rows into Manager's shared frame slots. Camera YUV, RAW and
BLOB allocations retain their software path. Camera sampling, full
SurfaceFlinger startup and sustained app performance need separate
end-to-end testing. A successful startup check only covers the tested
window formats and the private driver path.
