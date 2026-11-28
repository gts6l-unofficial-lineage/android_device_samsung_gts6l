#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2025 The LineageOS Project
# SPDX-FileCopyrightText: 2026 lunar-seal
# SPDX-License-Identifier: Apache-2.0
#

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

namespace_imports = [
    'device/samsung/sm8150-common',
    'hardware/qcom-caf/sm8150',
    'hardware/samsung',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/qcom/opensource/display',
    'vendor/samsung/sm8150-common',
]


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


# The stock Adreno libOpenCL (sm8150-common) clashes with a LineageOS source module and is shipped
# with MODULE_SUFFIX=_vendor (see proprietary-files.txt); point users at them.
lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'libOpenCL',
    ): lib_fixup_vendor_suffix,
}

# The stock 32-bit camera provider was built against the Android 11 camera.device@*-impl and
# camera.provider@2.x-legacy libraries. Their Android 17 sources export a different ABI
# (e.g. common::helper::CameraModule instead of common::V1_0::helper::CameraModule) and
# install to the same vendor paths, so the stock copies ship as *-v30 (see
# proprietary-files.txt) and their stock users are pointed at them.
def use_stock_camera_impls(*libs: str) -> blob_fixup:
    fixup = blob_fixup()
    for lib in libs:
        fixup = fixup.replace_needed(f'{lib}.so', f'{lib}-v30.so')
    return fixup


camera_device_impls = (
    'camera.device@1.0-impl',
    'camera.device@3.2-impl',
    'camera.device@3.3-impl',
    'camera.device@3.4-impl',
    'camera.device@3.5-impl',
)

# The stock mixer paths name the microphone routes for the stock audio HAL ("rec-main-mic",
# "camcorder-stereo-mic", ...). The open-source HAL asks for its own device names; map those
# for the built-in microphones onto the stock routes.
mic_path_aliases = {
    'handset-mic': 'rec-main-mic',
    'speaker-mic': 'rec-main-mic',
    'voice-rec-mic': 'rec-main-mic',
    'camcorder-mic': 'camcorder-main-mic',
    'unprocessed-mic': 'unprocessed-main-mic',
    'voice-speaker-mic': 'call-speaker-mic',
    'voice-speaker-mic-hfp': 'call-speaker-mic',
    'dmic-endfire': 'rec-stereo-mic',
    'speaker-dmic-endfire': 'rec-stereo-mic',
    'speaker-dmic-broadside': 'rec-stereo-mic',
    'handset-stereo-dmic-ef': 'rec-stereo-mic',
    'speaker-stereo-dmic-ef': 'rec-stereo-mic',
    'voice-rec-dmic-ef': 'rec-stereo-mic',
    'voice-rec-dmic-ef-fluence': 'rec-stereo-mic',
    'unprocessed-stereo-mic': 'rec-stereo-mic',
    'voice-dmic-ef': 'call-dual-speaker-mic',
    'voice-speaker-dmic-ef': 'call-dual-speaker-mic',
    'voice-speaker-dmic-broadside': 'call-dual-speaker-mic',
}
mic_path_block = (
    '\n    <!-- Names the open-source audio HAL uses for the built-in microphones -->\n'
    + ''.join(
        f'    <path name="{alias}">\n        <path name="{stock}" />\n    </path>\n'
        for alias, stock in mic_path_aliases.items()
    )
    + '\n</mixer>'
)

# The stock calibration (/vendor/etc/audconf, ACDB) is indexed by the device numbers of the stock
# audio HAL, which are compiled into that HAL; the stock audio_platform_info.xml lists only a few.
# The open-source HAL has other defaults: its Bluetooth SCO output (22), for example, is a USB
# TTY microphone in the stock data, and the stock file's own entry for the unprocessed USB
# microphone (133) is the echo canceller for voice wake-up during playback. Give the devices the
# open-source HAL uses on this tablet the number of the stock device that plays the same role
# (its name in the calibration is in the comment).
acdb_ids = {
    # Playback
    'SND_DEVICE_OUT_SPEAKER_SAFE': 15,  # SPEAKER
    'SND_DEVICE_OUT_BT_SCO': 48,  # BT_HEADSET
    'SND_DEVICE_OUT_BT_SCO_WB': 48,
    'SND_DEVICE_OUT_BT_SCO_SWB': 48,
    'SND_DEVICE_OUT_BT_A2DP': 48,
    # Calls and VoIP, far end
    'SND_DEVICE_OUT_VOICE_SPEAKER': 15,  # SPEAKER (call-speaker)
    'SND_DEVICE_OUT_VOICE_SPEAKER_2': 15,
    'SND_DEVICE_OUT_VOICE_SPEAKER_HFP': 15,
    'SND_DEVICE_OUT_VOICE_HAC_HANDSET': 41,  # HANDSET_HAC
    'SND_DEVICE_OUT_VOICE_TTY_HCO_HANDSET': 7,  # HANDSET
    'SND_DEVICE_OUT_VOICE_HANDSET_TMUS': 7,
    'SND_DEVICE_OUT_VOIP_HANDSET': 7,
    'SND_DEVICE_OUT_VOIP_SPEAKER': 15,
    'SND_DEVICE_OUT_VOIP_HEADPHONES': 10,  # HEADSET
    # Built-in microphones: recording (rec-main-mic, rec-stereo-mic)
    'SND_DEVICE_IN_SPEAKER_MIC': 4,  # HANDSET_MIC
    'SND_DEVICE_IN_HANDSET_MIC_AEC': 4,
    'SND_DEVICE_IN_HANDSET_MIC_NS': 4,
    'SND_DEVICE_IN_HANDSET_MIC_AEC_NS': 4,
    'SND_DEVICE_IN_SPEAKER_MIC_AEC': 4,
    'SND_DEVICE_IN_SPEAKER_MIC_NS': 4,
    'SND_DEVICE_IN_SPEAKER_MIC_AEC_NS': 4,
    'SND_DEVICE_IN_HANDSET_DMIC': 56,  # STEREO_MIC
    'SND_DEVICE_IN_SPEAKER_DMIC': 56,
    'SND_DEVICE_IN_HANDSET_DMIC_STEREO': 56,
    'SND_DEVICE_IN_SPEAKER_DMIC_STEREO': 56,
    'SND_DEVICE_IN_SPEAKER_DMIC_BROADSIDE': 56,
    'SND_DEVICE_IN_UNPROCESSED_MIC': 5,  # UNPROCESSED_MIC
    'SND_DEVICE_IN_UNPROCESSED_STEREO_MIC': 56,
    # Built-in microphones: voice recognition (vr-main-mic)
    'SND_DEVICE_IN_VOICE_REC_MIC': 53,  # VR_MAIN_MIC
    'SND_DEVICE_IN_VOICE_REC_MIC_NS': 53,
    'SND_DEVICE_IN_VOICE_REC_MIC_AEC': 53,
    'SND_DEVICE_IN_VOICE_REC_MIC_AEC_NS': 53,
    'SND_DEVICE_IN_VOICE_REC_DMIC_STEREO': 56,
    'SND_DEVICE_IN_VOICE_REC_DMIC_FLUENCE': 56,
    # Built-in microphones: calls (call-speaker-mic, call-dual-speaker-mic)
    'SND_DEVICE_IN_VOICE_SPEAKER_MIC': 35,  # CALL_SPEAKER_MIC
    'SND_DEVICE_IN_VOICE_SPEAKER_MIC_HFP': 35,
    'SND_DEVICE_IN_VOICE_SPEAKER_DMIC': 35,
    'SND_DEVICE_IN_VOICE_SPEAKER_DMIC_BROADSIDE': 35,
    'SND_DEVICE_IN_VOICE_DMIC': 34,  # CALL_HANDSET_MIC
    # Bluetooth SCO microphone
    'SND_DEVICE_IN_BT_SCO_MIC': 49,  # BT_MIC
    'SND_DEVICE_IN_BT_SCO_MIC_NREC': 51,  # BT_MIC_NREC
    'SND_DEVICE_IN_BT_SCO_MIC_WB': 61,  # BT_MIC_WB
    'SND_DEVICE_IN_BT_SCO_MIC_WB_NREC': 68,  # BT_MIC_NREC_WB
    'SND_DEVICE_IN_BT_SCO_MIC_SWB': 61,
    'SND_DEVICE_IN_BT_SCO_MIC_SWB_NREC': 68,
    # USB microphones
    'SND_DEVICE_IN_VOICE_USB_HEADSET_MIC': 84,  # CALL_USB_MIC
    'SND_DEVICE_IN_VOICE_RECOG_USB_HEADSET_MIC': 130,  # VR_USB_HEADSET_MIC
    'SND_DEVICE_IN_UNPROCESSED_USB_HEADSET_MIC': 44,  # USB_MIC
    'SND_DEVICE_IN_USB_HEADSET_MULTI_CHANNEL_MIC': 46,  # USB_STEREO_MIC
    'SND_DEVICE_IN_USB_HEADSET_MULTI_CHANNEL_MIC_AEC': 46,
    'SND_DEVICE_IN_UNPROCESSED_USB_HEADSET_MULTI_CHANNEL_MIC': 46,
    'SND_DEVICE_IN_VOICE_RECOG_USB_HEADSET_MULTI_CHANNEL_MIC': 46,
}
acdb_id_block = ''.join(
    f'        <device name="{name}" acdb_id="{acdb_id}"/>\n' for name, acdb_id in acdb_ids.items()
)

blob_fixups: blob_fixups_user_type = {
    ('vendor/lib/libhypermotion_core.so', 'vendor/lib/libsensorlistener.so', 'vendor/lib/libvdis_core.so'): blob_fixup()
        .add_needed('libshim_sensorndkbridge.so'),
    'vendor/lib/hw/vendor.samsung.hardware.camera.provider@4.0-impl.so': use_stock_camera_impls(
        'android.hardware.camera.provider@2.4-legacy',
        'android.hardware.camera.provider@2.5-legacy',
        *camera_device_impls,
    ),
    'vendor/lib/android.hardware.camera.provider@2.5-legacy-v30.so': use_stock_camera_impls(
        'android.hardware.camera.provider@2.4-legacy',
        *camera_device_impls,
    ),
    (
        'vendor/lib/android.hardware.camera.provider@2.4-legacy-v30.so',
        'vendor/lib/vendor.samsung.hardware.camera.provider@4.0-legacy.so',
    ): use_stock_camera_impls(*camera_device_impls),
    'vendor/lib/vendor.samsung.hardware.camera.device@5.0-impl.so':
        use_stock_camera_impls(*camera_device_impls[1:]),
    'vendor/lib/camera.device@3.3-impl-v30.so': use_stock_camera_impls(*camera_device_impls[1:2]),
    'vendor/lib/camera.device@3.4-impl-v30.so': use_stock_camera_impls(*camera_device_impls[1:3]),
    'vendor/lib/camera.device@3.5-impl-v30.so': use_stock_camera_impls(*camera_device_impls[1:4]),
    # The provider registers ISehCameraProvider itself; drop only the init interface declaration
    'vendor/etc/init/vendor.samsung.hardware.camera.provider@4.0-service.rc': blob_fixup()
        .regex_replace(r'\s*interface vendor\.samsung\.hardware\.camera\.provider@4\.0::ISehCameraProvider legacy/0', ''),
    # Android 17 replaces the legacy A2DP HAL module with the Bluetooth audio AIDL one.
    # The stock policy has no USB module (the stock HAL handled USB audio itself): add the AOSP one.
    'vendor/etc/audio_policy_configuration.xml': blob_fixup()
        .regex_replace('a2dp_audio_policy_configuration.xml', 'bluetooth_audio_policy_configuration_7_0.xml')
        .regex_replace(
            r'( *)(<xi:include href="r_submix_audio_policy_configuration.xml"/>)',
            r'\1<xi:include href="usb_audio_policy_configuration.xml"/>\r\n\1\2',
        ),
    # Later entries win, so the block goes at the end of the stock list.
    'vendor/etc/audio_platform_info.xml': blob_fixup()
        .regex_replace(r'( *)</acdb_ids>', r'\1    <!-- Stock calibration devices for the open-source audio HAL -->\n'
                       + acdb_id_block + r'\1</acdb_ids>'),
    # In the stock calibration the playback stream types 69936, 69937, 69940 and 69941 carry
    # Samsung's DSP effects (SoundAlive in the stream, Sound Booster for the four speakers in the
    # device chain), which only the stock HAL can drive. Use the types with plain chains instead:
    # 69943 for the 16-bit outputs, 69942 for the others.
    'vendor/etc/audio_io_policy.conf': blob_fixup()
        .regex_replace(r'(?m)^(\s*app_type) (69936|69937)$', r'\1 69943')
        .regex_replace(r'(?m)^(\s*app_type) (69940|69941)$', r'\1 69942'),
    'vendor/etc/mixer_paths_tavil.xml': blob_fixup()
        .regex_replace(r'\s*</mixer>', mic_path_block.replace('\\', r'\\')),
    # Samsung's composer picks the HDR calibrations by name; the stock file tags them like the
    # plain Display P3 mode (dcip3, sdr, standard). The source-built composer goes by these tags
    # and takes the last match, so Display P3 content got OEM_HDR_NETFLIX and HDR content had no
    # mode of its own. Tag OEM_HDR as the HDR mode and move the variants for HDR10+, 1000 nit
    # masters and single apps, which the composer cannot tell apart, out of the way.
    'vendor/etc/qdcm_calib_data_ss_dsi_panel_ANA38401_AMSA05RB06_WQXGA.xml': blob_fixup()
        .regex_replace(r'(<Mode [^>]*Name="OEM_HDR" [^>]*DynamicRange=")sdr"', r'\1hdr"')
        .regex_replace(
            r'(<Mode [^>]*Name="OEM_HDR(?:10P|_1000NIT|_AMAZON|_NETFLIX)" [^>]*PictureQuality=")standard"',
            r'\1enhanced"',
        ),
}  # fmt: skip

module = ExtractUtilsModule(
    'gts6l',
    'samsung',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device_with_common(
        module, 'sm8150-common', module.vendor
    )
    utils.run()
