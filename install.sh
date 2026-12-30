#!/bin/bash
# Builds "Image Compressor.app" and installs it into /Applications.
set -euo pipefail
cd "$(dirname "$0")"

APP="build/Image Compressor.app"
DEST="/Applications/Image Compressor.app"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
TARGET=arm64-apple-macos26
mkdir -p build
# mozjpeg is linked statically from vendor/, so the app has no Homebrew dependency.
clang -O2 -target $TARGET -Ivendor/mozjpeg/include \
  -c Sources/mozjpeg_recompress.c -o build/mozjpeg_recompress.o
clang -O2 -target $TARGET -c Sources/png_recompress.c -o build/png_recompress.o
swiftc -module-cache-path build/ModuleCache -O -swift-version 5 -target $TARGET \
  -import-objc-header Sources/bridging.h \
  Sources/main.swift build/mozjpeg_recompress.o build/png_recompress.o \
  vendor/mozjpeg/lib/libjpeg.a -lz \
  -o "$APP/Contents/MacOS/ImageCompressor"
cp Info.plist "$APP/Contents/Info.plist"
[ -f AppIcon.icns ] && cp AppIcon.icns "$APP/Contents/Resources/AppIcon.icns"
cp vendor/mozjpeg/LICENSE.md "$APP/Contents/Resources/mozjpeg-LICENSE.md"
codesign --force --sign - "$APP"

if [ "${1:-}" = "--build-only" ]; then echo "Built $APP"; exit 0; fi

rm -rf "$DEST"
cp -R "$APP" "$DEST"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$DEST"
/System/Library/CoreServices/pbs -update
echo "Installed to $DEST"
echo "Right-click photos in Finder → Quick Actions → Compress (or Open With → Image Compressor)."
