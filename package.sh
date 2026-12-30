#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
./install.sh --build-only
app="build/Image Compressor.app"
codesign --verify --strict --deep "$app"
mkdir -p dist
if [[ ! -x build/dmg-env/bin/dmgbuild ]]; then
  python3 -m venv build/dmg-env
fi
build/dmg-env/bin/python -m pip install -r dmg-requirements.txt
dmg=dist/Image-Compressor.dmg
build/dmg-env/bin/dmgbuild -s dmg-settings.py "Image Compressor" "$dmg"
hdiutil verify "$dmg"
cp "$dmg" docs/Image-Compressor.dmg
shasum -a 256 "$dmg"
./package-site.sh
