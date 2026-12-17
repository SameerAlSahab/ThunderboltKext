#!/bin/bash
# Run on macOS with Xcode or the Command Line Tools: ./build.sh
set -euo pipefail
cd "$(dirname "$0")"
[ -d MacKernelSDK ] || git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
SDK=MacKernelSDK
K=build/TBForce.kext/Contents
rm -rf build && mkdir -p build/obj "$K/MacOS"
FLAGS=(-target x86_64-apple-macos10.12 -mkernel -nostdinc -I$SDK/Headers
       -DKERNEL -DKERNEL_PRIVATE -DAPPLE -DNeXT -O2 -Wall -fno-builtin)
xcrun clang++ "${FLAGS[@]}" -std=c++14 -fapple-kext -fno-exceptions -fno-rtti -c src/TBForce.cpp -o build/obj/TBForce.o
xcrun clang "${FLAGS[@]}" -c src/kmod_info.c -o build/obj/kmod_info.o
xcrun clang++ -target x86_64-apple-macos10.12 -nostdlib -Xlinker -kext \
    build/obj/TBForce.o $SDK/Library/universal/libkmodc++.a build/obj/kmod_info.o \
    $SDK/Library/x86_64/libkmod.a -o "$K/MacOS/TBForce"
cp Info.plist "$K/Info.plist"
(cd build && zip -qry TBForce.kext.zip TBForce.kext)
echo "OK: build/TBForce.kext.zip"
