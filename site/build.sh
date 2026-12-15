#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
. ./VERSION
mkdir -p build/pages
sed "s/@VERSION@/$VERSION_NAME/g" site/index.html > build/pages/index.html
cp site/style.css site/mark.svg site/skyline.webp docs/assets/plyx-lockup.svg build/pages/
