#!/bin/bash
# Build vwagent (run in WSL): out/vwagent.skprx + out/vwagent.suprx
set -e
export VITASDK=${VITASDK:-$HOME/vitasdk}; export PATH=$VITASDK/bin:$PATH
SRC=$(cd "$(dirname "$0")" && pwd)
B=${BUILD_DIR:-$HOME/vw/build/vwagent}
rm -rf "$B"; mkdir -p "$B/kernel" "$B/plugin" "$SRC/out"
(cd "$B/kernel" && cmake "$SRC/kernel" > cmake.log && make 2>&1 | grep -E "error|warning|undefined" || true)
test -f "$B/kernel/vwagent.skprx"
STUB=$(dirname "$(find "$B/kernel" -name 'libvwagent_stub.a' | head -1)")
(cd "$B/plugin" && cmake "$SRC/plugin" -DKERNEL_STUBS="$STUB" > cmake.log && make 2>&1 | grep -E "error|warning|undefined" || true)
test -f "$B/plugin/vwagent.suprx"
cp "$B/kernel/vwagent.skprx" "$B/plugin/vwagent.suprx" "$SRC/out/"
ls -la "$SRC/out"
