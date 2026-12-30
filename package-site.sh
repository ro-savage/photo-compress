#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/docs"
mkdir -p ../dist
zip -q -X -FS ../dist/compressor-site.zip index.html style.css icon.svg peaks.svg Image-Compressor.dmg
unzip -tq ../dist/compressor-site.zip
