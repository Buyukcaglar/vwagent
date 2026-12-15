#!/usr/bin/env python3
"""Publish one finished build as a set that a reader can check. Used by build.sh (Linux or WSL).

The same file is in the vwagent and vwmkdir repositories, so that each builds on its own.

  publish_build.py number OUT                  reserve this build's number (call when the build starts)
  publish_build.py publish STAGE OUT NUMBER    STAGE holds the outputs and build-manifest.json
  publish_build.py fail OUT NUMBER             the build failed
  publish_build.py verify DIR                  exit 0 only if DIR holds a complete, matching set

build-manifest.json lists every output with its SHA-256 and size and is always written last, so a
directory without it, or with files that do not match it, is not a build. STAGE is checked, then moved to
OUT/bundles/<id>/, which never changes afterwards. The current files in OUT are copies of it, replaced
under a lock: the manifest goes first and comes back last. Builds are numbered when they start. Only a
build newer than the one that last set OUT may replace it, and a failed newest build withdraws the current
manifest, so an older result never passes for it (that result is still in OUT/bundles/).
VW_BUILD_FAULT=<point> (tests only) kills the process at that point.
"""
import contextlib
import fcntl
import hashlib
import json
import os
import shutil
import signal
import sys
import time

MANIFEST = "build-manifest.json"


def fault(point):
    if os.environ.get("VW_BUILD_FAULT") == point:
        os.kill(os.getpid(), signal.SIGKILL)


def sync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    except OSError:
        pass                    # some mounts refuse this for directories
    finally:
        os.close(fd)


def replace(path, data):
    tmp = f"{path}.tmp.{os.getpid()}"
    try:
        with open(tmp, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise
    sync(os.path.dirname(path) or ".")


def read(path):
    with open(path, "rb") as f:
        return f.read()


def outputs(manifest):
    """{relative name: (sha256, size)} from either manifest layout."""
    listed = manifest.get("files") or manifest.get("outputs") or {}
    out = {n: (v["sha256"], v.get("size", v.get("bytes"))) for n, v in listed.items()}
    if not out:
        raise SystemExit("manifest lists no outputs")
    for n in out:
        if n.startswith("/") or ".." in n.split("/") or "\\" in n or n == MANIFEST:
            raise SystemExit(f"bad output name {n!r}")
    return out


def verify(folder, exact=False):
    try:
        manifest = json.loads(read(os.path.join(folder, MANIFEST)))
    except (OSError, ValueError) as x:
        raise SystemExit(f"{folder}: no complete build ({x})")
    listed = outputs(manifest)
    for name, (digest, size) in listed.items():
        path = os.path.join(folder, name)
        if os.path.islink(path) or not os.path.isfile(path):
            raise SystemExit(f"{folder}: {name} is missing")
        data = read(path)
        if not data or len(data) != size or hashlib.sha256(data).hexdigest() != digest:
            raise SystemExit(f"{folder}: {name} does not match {MANIFEST}")
    if exact:
        found = {os.path.relpath(os.path.join(r, n), folder).replace(os.sep, "/")
                 for r, _, names in os.walk(folder) for n in names}
        if found != set(listed) | {MANIFEST}:
            raise SystemExit(f"{folder}: unlisted files {sorted(found - set(listed) - {MANIFEST})}")
    return manifest


@contextlib.contextmanager
def lock(out):
    with open(os.path.join(out, ".publish.lock"), "ab") as f:
        deadline = time.monotonic() + float(os.environ.get("BP_LOCK_WAIT", "900"))
        while True:
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise SystemExit(f"timed out waiting for {f.name}")
                time.sleep(0.1)
        yield


def counter(out, name, value=None):
    path = os.path.join(out, name)
    if value is not None:
        replace(path, b"%d\n" % value)
        return value
    try:
        return int(read(path))
    except (OSError, ValueError):
        return 0


def withdraw(out):
    with contextlib.suppress(FileNotFoundError):
        os.unlink(os.path.join(out, MANIFEST))
    sync(out)


def number(out):
    with lock(out):
        print(counter(out, ".build.seq", counter(out, ".build.seq") + 1))


def publish(stage, out, seq):
    manifest = verify(stage, exact=True)
    ident = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + f"-{seq}-{os.urandom(3).hex()}"
    manifest["bundle"] = {"id": ident, "build_number": seq}
    replace(os.path.join(stage, MANIFEST), (json.dumps(manifest, indent=2) + "\n").encode())
    for name in outputs(manifest):
        sync(os.path.join(stage, name))
    os.makedirs(os.path.join(out, "bundles"), exist_ok=True)
    bundle = os.path.join(out, "bundles", ident)
    os.rename(stage, bundle)
    fault("bundle")
    verify(bundle, exact=True)
    with lock(out):
        if seq <= counter(out, ".build.state"):
            print(f"note: a newer build already set {out}; this one stays at {bundle}", file=sys.stderr)
            return
        withdraw(out)
        fault("withdrawn")
        for i, name in enumerate(outputs(manifest)):
            os.makedirs(os.path.dirname(os.path.join(out, name)) or ".", exist_ok=True)
            replace(os.path.join(out, name), read(os.path.join(bundle, name)))
            if i == 0:
                fault("first-file")
        fault("files")
        replace(os.path.join(out, MANIFEST), read(os.path.join(bundle, MANIFEST)))
        verify(out)
        with contextlib.suppress(FileNotFoundError):
            os.unlink(os.path.join(out, "build-failed.json"))
        counter(out, ".build.state", seq)
    print(f"bundle: {bundle}", file=sys.stderr)


def fail(out, seq):
    with lock(out):
        if seq <= counter(out, ".build.state"):
            print(f"note: a newer build owns {out}; left unchanged", file=sys.stderr)
            return
        withdraw(out)
        replace(os.path.join(out, "build-failed.json"), (json.dumps(
            {"status": "failed", "build_number": seq,
             "utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}) + "\n").encode())
        counter(out, ".build.state", seq)


def main(argv):
    if len(argv) == 2 and argv[0] == "number":
        number(argv[1])
    elif len(argv) == 4 and argv[0] == "publish":
        publish(argv[1], argv[2], int(argv[3]))
    elif len(argv) == 3 and argv[0] == "fail":
        fail(argv[1], int(argv[2]))
    elif len(argv) == 2 and argv[0] == "verify":
        m = verify(argv[1])
        print(f"verified {argv[1]}: {len(outputs(m))} files, bundle {(m.get('bundle') or {}).get('id', 'none')}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
