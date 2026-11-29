#!/bin/bash
# Build rgprobe (WSL, root): gpu/rgprobe/build.sh
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
mkdir -p out
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -O2 -Wall \
    -framework IOKit -framework CoreFoundation -o out/rgprobe rgprobe.c
~/theos/toolchain/linux/iphone/bin/ldid -S out/rgprobe
ls -la out
