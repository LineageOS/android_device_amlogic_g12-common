#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)

from extract_utils.fixups_lib import (
    lib_fixups,
)

from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

namespace_imports = [
    'device/amlogic/g12-common',
    'hardware/amlogic',
]

blob_fixups: blob_fixups_user_type = {
    (
       'vendor/bin/hw/android.hardware.graphics.allocator-service',
       'vendor/lib/hw/android.hardware.graphics.allocator-V2-arm.so',
       'vendor/lib/hw/android.hardware.graphics.mapper@4.0-impl-arm.so',
       'vendor/lib/hw/mapper.arm.so'
    ): blob_fixup()
        .replace_needed('android.hardware.graphics.common-V4-ndk.so', 'android.hardware.graphics.common-V7-ndk.so'),
    'vendor/lib/hw/audio.primary.amlogic.so': blob_fixup()
        .add_needed('libbluetooth_audio_session_aidl_shim.so')
        .binary_regex_replace(
            b'BluetoothAudioSession14GetAudioConfigEv',
            b'BluetoothAudioSession14GetAudioConfV3Ev',
        )
        .replace_needed('android.hardware.bluetooth.audio-V3-ndk.so', 'android.hardware.bluetooth.audio-V6-ndk.so'),
    (
        'vendor/lib/hw/camera.amlogic.so',
        'vendor/lib/hw/hwcomposer.amlogic.so',
        'vendor/lib/libmeson_display_service.so',
        'vendor/lib/libscreencontrolservice.so'
    ): blob_fixup()
        .add_needed('libui_shim.so'),
    'vendor/lib/libcodec2_aml_video_decoder.so': blob_fixup()
        .replace_needed('libchrome.so', 'libchrome-v36.so'),
    'vendor/lib/libvp_hevc_codec_new.so': blob_fixup()
        .binary_regex_replace(
            b'\x11\x50\xa0\xe3\x1c\x51\x80\xe5',
            b'\x16\x50\xa0\xe3\x1c\x51\x80\xe5',
        )
        .binary_regex_replace(
            b'\x11\x30\xa0\xe3\x00\x00\x50\xe3\x1c\x31\x84\xe5',
            b'\x16\x30\xa0\xe3\x00\x00\x50\xe3\x1c\x31\x84\xe5',
        ),
}  # fmt: skip

module = ExtractUtilsModule(
    'g12-common',
    'amlogic',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
