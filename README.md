# iOS 16.5 on Nothing Phone 3a (SM7635 / volcano) — sources

Experimental XNU (ios-topaz + HakiOS based) port to Nothing Phone 3a.

- `xnu-patches/` — XNU patches: SM7635 platform (UFS, display, touch, keys, Wi-Fi WCN6750, thermal, GPU bring-up).
- `shim/` — EL1 bootloader shim (Android boot -> XNU), UFS/FDT/MMU, dual-boot.
- `tools/` — pinfile/extwrite/ipabox/zskip/gptslot (static arm64), ADT/payload/HFS root generators.
- `dualboot/` — boot.img builder + AVB footer fix.
- `kernelsu-module/` — iOS Switch KernelSU module scripts + WebUI.
- `gpu/` — Adreno 810 driver WIP, GL/EAGL shims, rgprobe.
- `init/` — test init binaries (asm).
- `kext-extra/` — Glyph LEDs (AW20036) and i2c7 drivers.

Not included: Apple iOS binaries, Qualcomm firmware, prebuilt images. Get the release from the 4pda thread.
