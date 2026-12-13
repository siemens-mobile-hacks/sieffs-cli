#!/bin/bash
set -eu
out=${1:-build}
prefix=${CROSS_COMPILE:-}
inc=${NODE_INCLUDE:-$(node -p 'require("path").resolve(process.execPath,"../../include/node")')}
mkdir -p "$out"
objects=()
for f in vendor/sieffs/src/*.c; do
  obj="$out/$(basename "$f" .c).o"
  "${prefix}gcc" -O2 -fPIC -std=c17 -Ivendor/sieffs/include -c "$f" -o "$obj"
  objects+=("$obj")
done
"${prefix}ar" rcs "$out/sieffs.a" "${objects[@]}"
"${prefix}g++" -std=c++17 -O2 -fPIC -I"$inc" -Inode_modules/node-addon-api -Ivendor/sieffs/include -c native/binding.cc -o "$out/binding.o"
