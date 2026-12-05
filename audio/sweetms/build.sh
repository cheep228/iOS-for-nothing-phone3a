#!/bin/bash
# Build sweetms.dylib (WSL): os_log capture for mediaserverd
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
mkdir -p out
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -O2 -Wall -dynamiclib \
    -install_name /usr/lib/sweetms.dylib -framework CoreFoundation -o out/sweetms.dylib sweetms.c
~/theos/toolchain/linux/iphone/bin/ldid -S out/sweetms.dylib
ls -la out
