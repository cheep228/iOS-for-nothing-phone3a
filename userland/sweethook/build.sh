#!/bin/bash
# Build sweethook.dylib (WSL): sileo/sweethook/build.sh
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
mkdir -p out
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -O2 -Wall -dynamiclib \
    -install_name /usr/lib/sweethook.dylib -framework CoreFoundation \
    -o out/sweethook.dylib sweethook.c
~/theos/toolchain/linux/iphone/bin/ldid -S out/sweethook.dylib
ls -la out
