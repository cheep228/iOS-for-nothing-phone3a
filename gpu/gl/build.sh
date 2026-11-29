#!/bin/bash
# GL stack for backboardd (WSL root): libredwood-gl.dylib (ios-topaz eagl.c + gl_osmesa.c over Mesa 26
# libOSMesa, port/gpu/mesa/port26.sh) and sweetgl.dylib (loader, a sweethook tweak for backboardd).
set -e
cd "$(dirname "$0")"
SDK=~/theos/sdks/iPhoneOS16.5.sdk
LDID=~/theos/toolchain/linux/iphone/bin/ldid
M=~/mesa26/out
CC="clang -target arm64-apple-ios15.0 -isysroot $SDK -fuse-ld=lld -O2 -Wall -Wno-unused-function"
mkdir -p out
llvm-nm -gU $M/libGLESv2.2.dylib | awk '$3 ~ /^_gl/ { print substr($3, 2) }' > out/exported-gl.txt
cp ~/mesa26/mesa-26.3.1/src/mesa/glapi/glapi/registry/gl.xml out/gl.xml
echo "$(wc -l < out/exported-gl.txt) gl* functions"
python3 -I mkeagl.py eagl_slots.txt out/gl.xml out/exported-gl.txt eagl.c > out/eagl_gen.h
cp $M/libOSMesa.8.dylib $M/libGLESv2.2.dylib out/
# the payload writer makes no directories: everything in /usr/lib
llvm-install-name-tool -id /usr/lib/libOSMesa.8.dylib out/libOSMesa.8.dylib
llvm-install-name-tool -id /usr/lib/libGLESv2.2.dylib -change /redwood/lib/libOSMesa.8.dylib /usr/lib/libOSMesa.8.dylib out/libGLESv2.2.dylib
$CC -dynamiclib -install_name /usr/lib/libredwood-gl.dylib -Iout -I. -framework CoreFoundation \
	-framework IOKit -framework IOSurface -lobjc out/libOSMesa.8.dylib out/libGLESv2.2.dylib -o out/libredwood-gl.dylib eagl.c gl_osmesa.c
$CC -dynamiclib -install_name /usr/lib/sweetgl.dylib -framework CoreFoundation -framework IOKit \
	-o out/sweetgl.dylib sweetgl.c
for f in out/libOSMesa.8.dylib out/libGLESv2.2.dylib out/libredwood-gl.dylib out/sweetgl.dylib; do $LDID -S $f; done
ls -la out/*.dylib
$CC -framework CoreFoundation -framework IOKit out/libOSMesa.8.dylib out/libGLESv2.2.dylib -o out/gl_test gl_test.c
$LDID -S out/gl_test
