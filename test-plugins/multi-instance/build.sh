#!/bin/sh
# Builds the harness against a Plugin Circuit build dir that used this bridge (FETCHCONTENT_SOURCE_DIR_WCLAP-BRIDGE):
#   ./build.sh <plugin build dir> <out binary> [rtsan]
# With "rtsan": Homebrew clang, -fsanitize=realtime (process() and start_processing() checked at run time).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
bridge="$here/../.."
build=$1 out=$2
cxx=clang++ extra=""
if [ "${3:-}" = rtsan ]; then
	cxx=/opt/homebrew/opt/llvm/bin/clang++
	extra="-isysroot $(xcrun --show-sdk-path) -fsanitize=realtime"
fi
$cxx -std=c++20 -O2 -g $extra -I"$bridge/include" -I"$bridge/modules/clap/include" "$here/multi_instance_test.cpp" \
	"$build/wclap-bridge-build/libwclap-bridge.a" "$build/wclap-bridge-build/modules/webview-gui/libwebview-gui.a" \
	"$build/wclap-bridge-build/libwasmtime-combined.a" -framework WebKit -framework Foundation -framework AppKit -lobjc -o "$out"
