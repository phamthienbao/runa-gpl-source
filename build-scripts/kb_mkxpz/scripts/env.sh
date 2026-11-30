#!/usr/bin/env bash
# Toolchain environment for iOS arm64 cross-compilation.
# Source this file — do not execute it.

set -euo pipefail

ARCH=arm64
PLATFORM=iphoneos
MIN_IOS=13.0

SDKROOT=$(xcrun --sdk "$PLATFORM" --show-sdk-path)
TOOLCHAIN=$(xcrun --sdk "$PLATFORM" --find clang | xargs dirname)

CC="xcrun --sdk $PLATFORM clang"
CXX="xcrun --sdk $PLATFORM clang++"
AR="xcrun --sdk $PLATFORM ar"
RANLIB="xcrun --sdk $PLATFORM ranlib"
STRIP="xcrun --sdk $PLATFORM strip"
NM="xcrun --sdk $PLATFORM nm"
LD="xcrun --sdk $PLATFORM ld"
AS="xcrun --sdk $PLATFORM as"
LIBTOOL="xcrun --sdk $PLATFORM libtool"

IOS_CFLAGS="-arch $ARCH -miphoneos-version-min=$MIN_IOS -isysroot $SDKROOT -O2"
IOS_LDFLAGS="-arch $ARCH -miphoneos-version-min=$MIN_IOS -isysroot $SDKROOT"

# Build machine triple (the Mac we're building on — Apple Silicon).
RBUILD=aarch64-apple-darwin

# Host triple: use darwin so Ruby's configure script recognises it.
# We override CC/CFLAGS to target the iOS SDK.
RHOST=aarch64-apple-darwin

MKXPZ_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_PREFIX="$MKXPZ_DIR/build-ios-$ARCH"
DOWNLOADS="$MKXPZ_DIR/downloads/ios-$ARCH"
NPROC=$(sysctl -n hw.ncpu)

mkdir -p "$BUILD_PREFIX/lib/pkgconfig" \
         "$BUILD_PREFIX/include" \
         "$BUILD_PREFIX/bin" \
         "$DOWNLOADS"

PKG_CONFIG_LIBDIR="$BUILD_PREFIX/lib/pkgconfig"
PKG_CONFIG_PATH="$PKG_CONFIG_LIBDIR"

export CC CXX AR RANLIB STRIP NM LD AS LIBTOOL \
       IOS_CFLAGS IOS_LDFLAGS SDKROOT \
       PKG_CONFIG_LIBDIR PKG_CONFIG_PATH
