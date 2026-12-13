#!/bin/bash
# Build the runtime once. Reuse Node's own linker inputs for this architecture,
# replacing just its normal main() with our embedded entry point.
set -euo pipefail
version=v22.22.1
root="$PWD"
mkdir -p dist
cd build
if [ ! -f node-$version/out/Release/build.ninja ]; then
  curl -fSL "https://nodejs.org/dist/$version/node-$version.tar.xz" -o node.tar.xz
  echo '87104b07e7acee748bcc5391e1bc69cf3571caa0fdfb8b1d6b5fd3f9599b7849  node.tar.xz' | sha256sum -c -
  tar xf node.tar.xz
  (cd node-$version && ./configure --ninja --without-npm --without-corepack --with-intl=small-icu)
fi
(cd "$root"; bash scripts/notices.sh "build/node-$version"; bash scripts/launcher.sh)
cd node-$version/out/Release
ninja -j "${JOBS:-4}" node
python3 "$root/scripts/link.py" "$root/build" "$root/dist/sieffs"
cd "$root"
strip dist/sieffs
dist/sieffs --version
