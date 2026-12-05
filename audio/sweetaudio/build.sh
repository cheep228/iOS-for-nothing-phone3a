#!/bin/bash
# Build SweetAudio.driver (WSL): the HAL plug-in for /Library/Audio/Plug-Ins/HAL
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
rm -rf out && mkdir -p out/SweetAudio.driver
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -Wl,-adhoc_codesign -O2 -Wall -bundle \
    -framework CoreFoundation -o out/SweetAudio.driver/SweetAudio SweetAudio.c
L=~/theos/toolchain/linux/iphone/bin/ldid; if [ -x $L ]; then $L -S out/SweetAudio.driver/SweetAudio; else echo "no ldid: lld ad-hoc signature only"; fi
cp Info.plist out/SweetAudio.driver/Info.plist
ls -la out/SweetAudio.driver
