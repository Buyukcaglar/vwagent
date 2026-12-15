#!/bin/bash
# Build vwagent (run in WSL): out/vwagent.skprx, out/vwagent.suprx, out/vwagent_ldr.skprx and
# out/build-manifest.json (source commit, dirty state, toolchain, output sizes and hashes). The set is
# published as a whole by publish_build.py: out/bundles/<id>/ keeps every build, out/ holds the newest, and
# after a failed newest build out/ has no manifest, so install.py refuses it.
set -euo pipefail
export VITASDK=${VITASDK:-$HOME/vitasdk}; export PATH=$VITASDK/bin:$PATH
SRC=$(cd "$(dirname "$0")" && pwd)
# BUILD_DIR is a shared parent. Only a fresh child belongs to this invocation.
parent=${BUILD_DIR:-$HOME/vw/build/vwagent}
OUT=${OUTPUT_DIR:-$SRC/out}
mkdir -p -- "$parent" "$OUT"
parent=$(cd -- "$parent" && pwd -P)
OUT=$(cd -- "$OUT" && pwd -P)
B=$(mktemp -d -- "$parent/.vwagent.XXXXXXXX")
printf 'work directory: %s\n' "$B" >&2
SEQ=$(python3 "$SRC/publish_build.py" number "$OUT")
STAGE=""; DONE=0
on_exit() {
  local rc=$?
  [ "$DONE" = 1 ] && return 0
  [ "$rc" -ne 0 ] || rc=1
  set +e
  [ -z "$STAGE" ] || rm -rf -- "$STAGE"   # this build's own stage only
  python3 "$SRC/publish_build.py" fail "$OUT" "$SEQ"
  echo "BUILD FAILED (exit $rc); logs in $B; $OUT holds no current build unless a newer one set it" >&2
  exit "$rc"
}
trap on_exit EXIT
trap 'exit 143' INT TERM
COMMIT=$(git -C "$SRC" rev-parse --short=12 HEAD 2>/dev/null || echo none)
DIRTY=0
# dirty = tracked content differs from the commit (line-ending-only differences of a Windows checkout do not count)
git -C "$SRC" diff HEAD --ignore-cr-at-eol --quiet 2>/dev/null || DIRTY=1
SUFFIX=""; if [ $DIRTY = 1 ]; then SUFFIX=-dirty; fi
BUILD_ID=${VWA_BUILD_ID:-$COMMIT$SUFFIX}
BUILD_ID=${BUILD_ID:0:31}
build() {   # source component, work subdirectory, extra cmake args...
  local d=$1 bd="$B/$2"; shift 2
  mkdir "$bd"
  (cd "$bd" && cmake "$SRC/$d" -DVWA_BUILD_ID="$BUILD_ID" "$@" > cmake.log && make > make.log 2>&1) || {
    grep -E "error|warning|undefined" "$bd/make.log" || tail -30 "$bd/make.log"; exit 1; }
}
build kernel kernel
build loader loader
build loader loader-dryrun -DVWA_LDR_DRYRUN=ON   # log-only loader for the hardware pre-test (loader/main.c)
KSTUB=$(dirname "$(find "$B/kernel" -name 'libvwagent_stub_weak.a' | head -1)")
LSTUB=$(dirname "$(find "$B/loader" -name 'libvwagent_ldr_stub_weak.a' | head -1)")
build plugin plugin -DKERNEL_STUBS="$KSTUB" -DLOADER_STUBS="$LSTUB"
STAGE=$(mktemp -d -- "$OUT/.stage.XXXXXXXX")
cp "$B/kernel/vwagent.skprx" "$B/plugin/vwagent.suprx" "$B/loader/vwagent_ldr.skprx" "$STAGE/"
cp "$B/loader-dryrun/vwagent_ldr.skprx" "$STAGE/vwagent_ldr_dryrun.skprx"
GCC=$(arm-vita-eabi-gcc --version | head -1)
python3 - "$STAGE" "$COMMIT" "$DIRTY" "$BUILD_ID" "$GCC" "$VITASDK" "$SRC" <<'PY'
import hashlib, json, os, sys, time, zlib, re
out, commit, dirty, bid, gcc, sdk, src = sys.argv[1:]
hdr = open(os.path.join(src, 'common', 'vwagent.h')).read()
ver = re.search(r'#define VWA_VERSION_STR\s+"([^"]+)"', hdr).group(1)
api = int(re.search(r'#define VWA_KERNEL_API\s+(\d+)', hdr).group(1))
files = {}
for n in ('vwagent.skprx', 'vwagent.suprx', 'vwagent_ldr.skprx', 'vwagent_ldr_dryrun.skprx'):
    b = open(os.path.join(out, n), 'rb').read()
    files[n] = {'size': len(b), 'sha256': hashlib.sha256(b).hexdigest(), 'crc32': '%08x' % (zlib.crc32(b) & 0xffffffff)}
sdkv = ''
try: sdkv = open(os.path.join(sdk, 'version_info.txt')).read().strip()
except OSError: pass
m = {'agent': 'vwagent', 'version': ver, 'kernel_api': api, 'build_id': bid, 'source_commit': commit,
     'dirty': dirty == '1', 'built_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
     'toolchain': {'gcc': gcc, 'vitasdk': sdkv}, 'files': files}
with open(os.path.join(out, 'build-manifest.json'), 'w') as f:
    json.dump(m, f, indent=2)
print(json.dumps(m, indent=2))
PY
python3 "$SRC/publish_build.py" publish "$STAGE" "$OUT" "$SEQ"
STAGE=""; DONE=1
