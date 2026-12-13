node_modules/.bin/esbuild src/main.ts --external:*.node --loader:.txt=text --bundle --platform=node --target=node22 --outfile=build/sieffs.cjs
