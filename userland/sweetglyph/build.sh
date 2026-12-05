#!/bin/bash
# Build SweetGlyph.dylib (WSL): glyph LEDs on notifications and charging
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
mkdir -p out
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -fobjc-arc -O2 -Wall -dynamiclib \
    -install_name /var/jb/Library/MobileSubstrate/DynamicLibraries/SweetGlyph.dylib \
    -framework Foundation -framework CoreFoundation -o out/SweetGlyph.dylib SweetGlyph.m
~/theos/toolchain/linux/iphone/bin/ldid -S out/SweetGlyph.dylib
echo '{ Filter = { Bundles = ( "com.apple.springboard" ); }; }' > out/SweetGlyph.plist
ls -la out
# Control Center module bundle
mkdir -p out/SweetGlyph.bundle
clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -fobjc-arc -O2 -Wall -bundle \
    -framework Foundation -framework CoreFoundation -o out/SweetGlyph.bundle/SweetGlyphModule cc/Module.m
~/theos/toolchain/linux/iphone/bin/ldid -S out/SweetGlyph.bundle/SweetGlyphModule
cp cc/Info.plist out/SweetGlyph.bundle/Info.plist
ls -la out/SweetGlyph.bundle
