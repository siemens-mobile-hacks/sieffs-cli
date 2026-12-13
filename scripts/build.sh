#!/bin/bash
set -eu
bash scripts/native.sh
c++ -shared build/binding.o build/sieffs.a -o build/sieffs.node
bash scripts/notices.sh
bash scripts/js.sh
node_modules/.bin/esbuild vendor/node-sie-ffs/tests/helpers/synthetic.ts --bundle --platform=node --outfile=build/synthetic.cjs
