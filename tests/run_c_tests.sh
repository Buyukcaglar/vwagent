#!/bin/bash
# Host tests of the pure C logic (plugin protocol/policy modules, gesture state, loader record).
# Run in Linux/WSL:  bash tests/run_c_tests.sh [out_dir]
# Builds every test with ASAN+UBSAN, and the threaded ones again with TSAN. Exit status is nonzero if any
# compile or test fails.
set -u
SRC=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$SRC/out/tests}
mkdir -p "$OUT"
CC=${CC:-gcc}
CFLAGS="-std=gnu11 -DVWA_HOST -Wall -Wextra -Werror -Wno-unused-parameter -g -O1 -pthread"
P=$SRC/plugin
declare -A DEPS=(
  [test_ftp]="-I$SRC/tests/c/ftp $P/proto.c $P/sha256.c $P/auth.c $P/owner.c"
  [test_proto]="$P/proto.c"
  [test_gesture]=""
  [test_touchrec]=""
  [test_lease]="$P/lease.c"
  [test_reqtab]="$P/reqtab.c $P/proto.c"
  [test_owner]="$P/owner.c $P/proto.c"
  [test_auth]="$P/auth.c $P/sha256.c $P/proto.c"
  [test_ldrrec]=""
  [test_netwatch]=""
  [test_dispatch]="$P/dispatch.c $P/reqtab.c $P/owner.c $P/auth.c $P/sha256.c $P/proto.c"
)
TSAN="test_ftp test_gesture test_touchrec test_lease test_owner test_auth"
fail=0
pass=0
run() {   # name variant flags...
  local name=$1 variant=$2; shift 2
  local bin=$OUT/$name.$variant
  if ! $CC $CFLAGS "$@" -o "$bin" "$SRC/tests/c/$name.c" ${DEPS[$name]} 2> "$bin.cc.log"; then
    echo "COMPILE FAIL $name ($variant)"; cat "$bin.cc.log"; fail=$((fail + 1)); return
  fi
  local args=()
  [ "$name" = test_ldrrec ] && args=("$OUT/ldr_vectors.txt")
  if setarch "$(uname -m)" -R "$bin" "${args[@]}" > "$bin.log" 2>&1; then
    echo "PASS $(tail -1 "$bin.log") [$variant]"; pass=$((pass + 1))
  else
    echo "FAIL $name ($variant)"; cat "$bin.log"; fail=$((fail + 1))
  fi
}
echo "compiler: $($CC --version | head -1)"
for t in "${!DEPS[@]}"; do run "$t" asan -fsanitize=address,undefined -fno-sanitize-recover=all; done
for t in $TSAN; do run "$t" tsan -fsanitize=thread; done
echo "c tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
