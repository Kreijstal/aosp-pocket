# SPDX-License-Identifier: GPL-3.0-only
"""Pocket edits to 12L's camera HandleImporter: graphics mapper 2.0/3.0 only.

The 12L guest provides graphics mapper 2.0, so the mapper 4.0 path (and the gralloc4 AIDL plane-layout
types it alone needs) is compiled out; the importer falls back to 3.0 and then 2.0 as stock does.
"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parent))
from port_util import edit, region

path = Path(sys.argv[1]) / 'camera/common/1.0/default/HandleImporter.cpp'
text = edit(path.read_text(), path.name, [
('#include <gralloctypes/Gralloc4.h>\n', ''),
('''using aidl::android::hardware::graphics::common::PlaneLayout;
using aidl::android::hardware::graphics::common::PlaneLayoutComponent;
using aidl::android::hardware::graphics::common::PlaneLayoutComponentType;
''', ''),
('''    mMapperV4 = IMapperV4::getService();
    if (mMapperV4 != nullptr) {
        mInitialized = true;
        return;
    }

''', '''    // Pocket: no mapper 4.0 in this guest; mMapperV4 stays null.
'''),
('''    if (mMapperV4 != nullptr) {
        return lockYCbCrInternal<IMapperV4, MapperErrorV4>(mMapperV4, buf, cpuUsage, accessRegion);
    }

''', ''),
('''    if (mMapperV4 != nullptr) {
        std::vector<PlaneLayout> planeLayouts = getPlaneLayouts(mMapperV4, buf);
        if (planeLayouts.size() != 1) {
            ALOGE("%s: Unexpected number of planes %zu!",  __FUNCTION__, planeLayouts.size());
            return BAD_VALUE;
        }

        *stride = planeLayouts[0].strideInBytes;
    } else {
        ALOGE("%s: mMapperV4 is null! Query not supported!", __FUNCTION__);
        return NO_INIT;
    }
''', '''    ALOGE("%s: mMapperV4 is null! Query not supported!", __FUNCTION__);
    return NO_INIT;
'''),
])
a, c = region(text, 'std::vector<PlaneLayout> getPlaneLayouts(', 'YCbCrLayout HandleImporter::lockYCbCrInternal<IMapperV4, MapperErrorV4>(')
text = text[:a] + '#if 0  // Pocket: mapper 4.0 plane layouts\n' + text[a:c] + '#endif\n' + text[c:]
path.write_text(text)

# Pocket: write ISO sensitivity into JPEG EXIF and handle FLASH_INFO_AVAILABLE_TRUE
# without aborting setFromMetadata() before WhiteBalance and SubSecTime.
exif_path = Path(sys.argv[1]) / 'camera/common/1.0/default/Exif.cpp'
exif_text = edit(exif_path.read_text(), exif_path.name, [
('''    if (metadata.exists(ANDROID_LENS_APERTURE)) {
        const int kAperturePrecision = 10000;
        entry = metadata.find(ANDROID_LENS_APERTURE);
        if (!setFNumber(entry.data.f[0] * kAperturePrecision,
                                                      kAperturePrecision)) {
            ALOGE("%s: setting F number failed.", __FUNCTION__);
            return false;
        }
    }

    if (metadata.exists(ANDROID_FLASH_INFO_AVAILABLE)) {
        entry = metadata.find(ANDROID_FLASH_INFO_AVAILABLE);
        if (entry.data.u8[0] == ANDROID_FLASH_INFO_AVAILABLE_FALSE) {
            const uint32_t kNoFlashFunction = 0x20;
            if (!setFlash(kNoFlashFunction)) {
                ALOGE("%s: setting flash failed.", __FUNCTION__);
                return false;
            }
        } else {
            ALOGE("%s: Unsupported flash info: %d",__FUNCTION__, entry.data.u8[0]);
            return false;
        }
    }''',
 '''    if (metadata.exists(ANDROID_LENS_APERTURE)) {
        const int kAperturePrecision = 10000;
        entry = metadata.find(ANDROID_LENS_APERTURE);
        if (!setFNumber(entry.data.f[0] * kAperturePrecision,
                                                      kAperturePrecision)) {
            ALOGE("%s: setting F number failed.", __FUNCTION__);
            return false;
        }
    }

    if (metadata.exists(ANDROID_SENSOR_SENSITIVITY)) {
        entry = metadata.find(ANDROID_SENSOR_SENSITIVITY);
        if (entry.count > 0 && entry.data.i32[0] > 0) {
            uint16_t iso = entry.data.i32[0] > 65535 ? 65535 : static_cast<uint16_t>(entry.data.i32[0]);
            if (!setIsoSpeedRating(iso)) {
                ALOGE("%s: setting ISO speed rating failed.", __FUNCTION__);
                return false;
            }
        }
    }

    if (metadata.exists(ANDROID_FLASH_INFO_AVAILABLE)) {
        entry = metadata.find(ANDROID_FLASH_INFO_AVAILABLE);
        if (entry.data.u8[0] == ANDROID_FLASH_INFO_AVAILABLE_FALSE) {
            const uint32_t kNoFlashFunction = 0x20;
            if (!setFlash(kNoFlashFunction)) {
                ALOGE("%s: setting flash failed.", __FUNCTION__);
                return false;
            }
        } else if (entry.data.u8[0] == ANDROID_FLASH_INFO_AVAILABLE_TRUE) {
            uint16_t flashVal = 0x10; // Flash did not fire, compulsory flash suppression
            if (metadata.exists(ANDROID_FLASH_STATE)) {
                auto fs = metadata.find(ANDROID_FLASH_STATE);
                if (fs.count > 0 && fs.data.u8[0] == ANDROID_FLASH_STATE_FIRED) {
                    flashVal = 0x01; // Flash fired
                }
            }
            if (!setFlash(flashVal)) {
                ALOGE("%s: setting flash failed.", __FUNCTION__);
                return false;
            }
        } else {
            ALOGE("%s: Unsupported flash info: %d",__FUNCTION__, entry.data.u8[0]);
            return false;
        }
    }'''),
])
exif_path.write_text(exif_text)
