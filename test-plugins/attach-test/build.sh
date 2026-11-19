#!/bin/sh
# Builds the attach test WCLAP twice, into <out>/attach-test-shim and <out>/attach-test-noshim (bundle dirs):
#   WASI_SDK=<wasi-sdk-34 dir> CLAP_INCLUDE=<clap/include> ./build.sh <out>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh <out dir>}
cc="$WASI_SDK/bin/clang --sysroot=$WASI_SDK/share/wasi-sysroot --target=wasm32-wasip1-threads -pthread"
cflags="-O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -I$CLAP_INCLUDE"
ldflags="-mexec-model=reactor -Wl,--import-memory,--export-memory -Wl,--max-memory=268435456
	-Wl,--export-table,--growable-table -Wl,--export=clap_entry,--export=malloc,--export=free -Wl,-z,stack-size=131072 -lm"
mkdir -p "$out/attach-test-shim" "$out/attach-test-noshim"
$cc $cflags -DWITH_SHIM "$here/plugin.c" "$here/attach.s" $ldflags -o "$out/attach-test-shim/module.wasm"
$cc $cflags "$here/plugin.c" $ldflags -o "$out/attach-test-noshim/module.wasm"
ls -l "$out"/attach-test-*/module.wasm
