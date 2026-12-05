# iOS for Nothing Phone 3a — sources (iOS 16.5, SM7635 / volcano)

Experimental XNU (ios-topaz + HakiOS based) port of iOS 16.5 to the Nothing Phone 3a. Dual boot with Android:
a normal reboot always goes to Android, iOS starts from the KernelSU module ("Action") or with `fastboot boot`.

**Release v4.1** (images, module, install guide in Russian): 4PDA thread. Install guide summary:
write the iOS root image with `install_root_*`, install the `ios_switch` KernelSU/SukiSU module,
press "Установить дуалбут" in its WebUI, then "Перезагрузить в iOS". Hold power ~15 s to return to Android.

## Status (v4.1)

Works: boot to SpringBoard, display + brightness, touch, buttons, Wi-Fi (WCN6750), **UI on the GPU** (Adreno 810 via
Mesa/freedreno), **speaker audio** (ADSP + TFA9873: system sounds, ringtones), Glyph LEDs, Sileo/Procursus, tweaks,
.ipa install from Android.
Not yet: microphone, camera, Bluetooth, cellular, NFC, Metal.

## Layout

- `xnu-patches/` — XNU patches: SM7635 platform (UFS, display, touch, keys, Wi-Fi, thermal, GPU, ADSP audio, glyphs).
- `shim/` — EL1 bootloader shim (Android boot -> XNU), UFS/FDT/MMU, dual-boot.
- `tools/` — pinfile/extwrite/ipabox/zskip (static arm64), ADT/payload/HFS root generators,
  `reblob.py` / `repayload.py` (rebuild a payload with a new jailbreak blob / ADT without the kernel file).
- `dualboot/` — boot.img builder, AVB footer fix, blob tools (`blobextra`, `blobswap`, `blobdrop`, `mkpubblob`).
- `kernelsu-module/` — iOS Switch KernelSU module scripts + WebUI (universal: builds the dual image on the phone).
- `gpu/` — Adreno 810 driver WIP, GL/EAGL shims (`sweetgl` injected into backboardd), rgprobe.
- `audio/` — `sweetaudio/` HAL plug-in (writes the mix to `/dev/topaz-audio`), `sweetms/` mediaserverd log capture,
  `vablob.py` (VirtualAudio patches: speaker in the deferred-init whitelist, alternate VADs optional).
- `userland/` — `sweetinit` (PID 1 before launchd: payload/extra unpack, .ipa inbox), `sweethook` (tweak injector),
  `sweetglyph` (Glyph tweak + Control Center module).
- `init/` — test init binaries (asm). `kext-extra/` — Glyph LEDs (AW20036) and i2c7 drivers.

Not included: Apple iOS binaries, Qualcomm firmware, prebuilt images.
