#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Every test, on a normal build and on one that stops at any memory error. Needs no radio and no network.
#   tests/run_all.sh [BUILD_DIRECTORY]     OSS_FUZZ_ROUNDS=20000 sends more damaged messages (the default is 300)
src=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$src/build-tests}
failed=0
for kind in OFF ON; do
    dir=$build/sanitize-$kind
    cmake -S "$src" -B "$dir" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DOSS_SANITIZE=$kind > /dev/null && cmake --build "$dir" -j "$(nproc)" > "$dir/build.log" 2>&1 || { tail -30 "$dir/build.log"; exit 1; }
    echo "== sanitizers $kind"
    (cd "$dir" && ctest --output-on-failure --timeout 1800) || failed=1
done
exit $failed
