#!/bin/bash
set -eu
{
 for f in vendor/{sieffs,node-sie-ffs}/LICENSE node_modules/{node-addon-api,minimatch,shell-quote,brace-expansion,balanced-match,@isaacs/nonrecursive-glob-match}/LICENSE*; do
   echo "=== $(dirname "$f") ==="
   cat "$f"
   echo
 done
 if [[ -n ${1:-} ]]; then
   echo "=== Node.js and bundled dependencies ==="
   cat "$1/LICENSE"
 fi
} >build/licenses.txt
