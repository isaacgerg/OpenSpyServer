#!/bin/sh
# Optional check that the decoder also works as WebAssembly: builds oss and test_vectors with Emscripten, without the
# zstd and xz wrappers, and runs the tests under node. Without Emscripten or node it does nothing.
set -eu
for tool in emcmake node; do
    command -v "$tool" >/dev/null 2>&1 || { echo "$tool not found: skipped"; exit 0; }
done
root=$(cd "$(dirname "$0")/../.." && pwd)
build=${1:-$root/build/wasm}
emcmake cmake -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release -DOSS_BUILD_SERVER=OFF -DOSS_WITH_ZSTD=OFF -DOSS_WITH_XZ=OFF
cmake --build "$build" --target test_vectors -j4
node "$build/test_vectors.js"
