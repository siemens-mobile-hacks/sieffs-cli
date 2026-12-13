#!/bin/bash
set -eu
out=${1:-build}
inc=${NODE_INCLUDE:-$(node -p 'require("path").resolve(process.execPath,"../../include/node")')}
node_modules/.bin/esbuild src/main.ts --loader:.txt=text --bundle --define:SIEFFS_EMBEDDED=true --external:*.node --platform=node --target=node22 --outfile=build/cli.js
(echo 'R"sieffs('; cat build/cli.js; echo ')sieffs"') >build/bundle.inc
"${CROSS_COMPILE:-}g++" -std=c++20 -I"$inc" -Ibuild -Wno-deprecated-declarations -c native/main.cc -o "$out/main.o"
