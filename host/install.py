#!/usr/bin/env python3
"""Install, migrate, update or remove vwagent on the Vita over FTP (README "Install, update, uninstall").

  python install.py status    [--host H]               what is installed: config, loader record, slots, agent
  python install.py install   [--host H] [--port 1337]  first install through VitaShell's FTP: A/B loader + slot a
  python install.py migrate   [--host H]               0.3.0 (fixed files) -> A/B loader; old pair kept as slot a
  python install.py update    [--host H]               new build into the inactive slot, reboot, check, commit
  python install.py commit | rollback [--host H]       finish or undo a pending update by hand
  python install.py recover   [--host H] [--port 1337]  finish or undo an interrupted file replacement
  python install.py restore-legacy BACKUP_DIR [--host H] [--port 1338|1337]   put a backed-up fixed pair back
  python install.py uninstall [--host H] [--port 1337]  remove the config.txt lines (files are left in place)

Options: --out DIR (default ../out: vwagent.skprx, vwagent.suprx, vwagent_ldr.skprx, build-manifest.json),
--no-reboot (stop before rebooting; finish with "update"/"commit" later), --allow-dirty (accept a build of
uncommitted sources), --health-timeout S (default 150).

Design (README "Update design"): ur0:tai/vwagent.skprx is a small boot loader that never changes during
updates. It boots one of two slots, ur0:tai/vwagent/{a,b}/, from a CRC-checked record (rec0/rec1.txt,
written alternately), and copies that slot's plugin to ur0:tai/vwagent.suprx before SceShell loads it. A new
pair goes into the inactive slot and is tried for ONE boot; only after this script has checked the running
agent's version, build id, kernel API, loader slot and start-up health does it commit. Anything else (no
answer, wrong identity, unhealthy, a crash) leads back to the known-good slot: by an explicit rollback when
the agent can be reached, otherwise by the loader itself at the next boot. Every file is staged separately,
verified (SHA-256 on the console, or read back), then renamed over the target, so the previous
file stays valid until the new one is complete. Backups of the replaced pair go to host/backups/<UTC stamp>/.
"""
import contextlib, ftplib, hashlib, io, json, os, re, sys, time, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vwa      # noqa: E402
import vwaldr   # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "out")
BACKUPS = os.path.join(HERE, "backups")
KLINE, ULINE = "ur0:tai/vwagent.skprx", "ur0:tai/vwagent.suprx"
FIX_K, FIX_U = "/ur0:/tai/vwagent.skprx", "/ur0:/tai/vwagent.suprx"
LDR_DIR = "/ur0:/tai/vwagent"
CONFIGS = ("/ux0:/tai/config.txt", "/ur0:/tai/config.txt")   # taiHEN reads the first one that exists
PAIR = ("vwagent.skprx", "vwagent.suprx")


class InstallError(Exception):
    def __init__(self, msg, paths=()):
        super().__init__(msg)
        self.paths = list(paths)     # recovery locations left on the console, if any


def slot_path(slot, name):
    return f"{LDR_DIR}/{slot}/{name}"


REC_PATHS = tuple(f"{LDR_DIR}/rec{i}.txt" for i in (0, 1))
SLOT_PATHS = tuple(slot_path(s, n) for s in "ab" for n in PAIR)
MANAGED = REC_PATHS + SLOT_PATHS + (FIX_K, FIX_U)     # what an install, migration or restore can change


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _host_key(host):
    return re.sub(r"[^A-Za-z0-9._-]", "_", str(host))


# ---------- taiHEN config ----------
def effective_config(read):
    """read(path) -> bytes or None. Returns (path, bytes) of the config taiHEN uses (ux0 first), and a list of
    warnings about the other one."""
    found = [(p, read(p)) for p in CONFIGS]
    present = [(p, b) for p, b in found if b is not None]
    if not present:
        raise InstallError("no taiHEN config.txt in ux0:tai or ur0:tai")
    path, data = present[0]
    warn = []
    for p, b in present[1:]:
        if b is not None and (KLINE.encode() in b or ULINE.encode() in b):
            warn.append(f"{p} also mentions vwagent but taiHEN reads {path}: that copy has no effect")
    return path, data, warn


def config_has(data, section, line):
    sec = None
    for l in data.decode("utf-8", "replace").splitlines():
        s = l.strip()
        if s.startswith("*"):
            sec = s.lower()
        elif s == line and sec == section.lower():
            return True
    return False


def edit_config(data, add):
    """Add (or remove) the two vwagent lines. Everything else stays byte-identical, line endings included; an
    inserted line uses the file's own line ending."""
    lines = data.decode("utf-8", "surrogateescape").splitlines(keepends=True)
    nl = next(("\r\n" if l.endswith("\r\n") else "\n" for l in lines if l.endswith("\n")), "\n")
    lines = [l for l in lines if l.strip() not in (KLINE, ULINE)]
    if add:
        if lines and not lines[-1].endswith("\n"):
            lines[-1] += nl

        def insert_after_header(header, line):
            i = next((k for k, l in enumerate(lines) if l.strip().lower() == header.lower()), None)
            if i is None:
                lines.extend([header + nl, line + nl])
                return
            j = i + 1
            while j < len(lines) and lines[j].strip() and not lines[j].lstrip().startswith(("*", "#")):
                j += 1
            lines.insert(j, line + nl)
        insert_after_header("*KERNEL", KLINE)
        insert_after_header("*main", ULINE)
    return "".join(lines).encode("utf-8", "surrogateescape")


# ---------- build to install ----------
class Build:
    def __init__(self, out_dir, allow_dirty=False):
        self.dir = out_dir
        mp = os.path.join(out_dir, "build-manifest.json")
        try:
            with open(mp) as f:
                self.m = json.load(f)
        except OSError:
            raise InstallError(f"{mp} missing: run build.sh first")
        self.verify()
        if self.m.get("dirty") and not allow_dirty:
            raise InstallError(f"build {self.m['build_id']} is from uncommitted sources (--allow-dirty to accept)")
        self.version, self.build_id, self.api = self.m["version"], self.m["build_id"], self.m["kernel_api"]

    def verify(self):
        """Every file still matches the manifest (checked again before anything is written)."""
        for n, meta in self.m["files"].items():
            p = os.path.join(self.dir, n)
            if not os.path.exists(p) or os.path.getsize(p) != meta["size"] or vwa.file_sha256(p) != meta["sha256"]:
                raise InstallError(f"{p} does not match build-manifest.json (rebuild); nothing written")

    def identity(self):
        return {"version": self.version, "build_id": self.build_id, "kernel_api": self.api,
                "files": {n: self.sha(n) for n in PAIR}}

    def path(self, n):
        return os.path.join(self.dir, n)

    def sha(self, n):
        return self.m["files"][n]["sha256"]

    def sums(self):
        k, u = (open(self.path(n), "rb").read() for n in ("vwagent.skprx", "vwagent.suprx"))
        return vwaldr.Sums.of(k, u)


# ---------- the installer ----------
class Installer:
    def __init__(self, agent, build=None, log=print, hook=None, health_timeout=150, backups=BACKUPS):
        self.a, self.b, self.log, self.health_timeout, self.backups = agent, build, log, health_timeout, backups
        self.hook = hook or (lambda step: None)
        self._reboot_mark = None

    # -- FTP helpers (through vwa.Agent: streaming, .part, verify, rename) --
    @staticmethod
    def _read_f(f, remote):
        """Bytes of a remote file, None only when the server says it does not exist (vwa.ftp_failure). A denied,
        busy or unanswered read raises InstallError: it is never taken for absence (A3)."""
        buf = io.BytesIO()
        try:
            f.retrbinary(f"RETR {remote}", buf.write)
        except ftplib.all_errors as e:
            kind = vwa.ftp_failure(e)
            if kind == "missing":
                return None
            raise InstallError(f"{remote}: cannot be read ({kind}, {type(e).__name__}); not treated as absent") from e
        return buf.getvalue()

    @contextlib.contextmanager
    def _session(self, what):
        try:
            with self.a.ftp() as f:
                yield f
        except (InstallError, vwa.AgentError):
            raise
        except ftplib.all_errors as e:
            raise InstallError(f"{what}: FTP failed ({vwa.ftp_failure(e)}, {type(e).__name__})") from e

    def read(self, remote):
        with self._session(remote) as f:
            return self._read_f(f, remote)

    def _present(self, f, remote):
        try:
            return vwa.size_if_present(f, remote) is not None
        except ftplib.all_errors as e:
            raise InstallError(f"{remote}: cannot be checked ({vwa.ftp_failure(e)}); nothing changed") from e

    def exists(self, remote):
        with self._session(remote) as f:
            return self._present(f, remote)

    def _remote_sha_f(self, f, remote):
        h = self.a.remote_hash(f, remote)
        return h if h else vwa.readback_sha256(f, remote, self.a.io)

    def remote_sha(self, remote):
        """SHA-256 of a remote file: computed by the agent (0.4.0) or by streaming it here."""
        with self._session(remote) as f:
            return self._remote_sha_f(f, remote)

    def put_verified(self, src, remote, sha=None):
        """Upload and verify against the intended digest (the build manifest, a backup manifest, or the bytes)."""
        sha = sha or (vwa.file_sha256(src) if isinstance(src, str) else hashlib.sha256(src).hexdigest())
        try:
            st = self.a.upload(src, remote, expect_sha=sha)
        except vwa.RecoveryNeeded as e:
            raise InstallError(str(e), e.paths) from e
        if st["sha256"] != sha:
            raise InstallError(f"{remote}: uploaded digest {st['sha256'][:16]} is not the intended {sha[:16]}")
        if st["verified"] not in ("sha256", "sha256-readback") and self.remote_sha(remote) != sha:
            raise InstallError(f"{remote}: content differs after the upload")
        self.log(f"  {remote}: {st['bytes']} bytes, sha256 {sha[:16]}, verified ({st['verified']})")
        return st

    def mkdirs(self, *paths):
        for p in paths:
            with contextlib.suppress(ftplib.error_perm):
                self.a.mkdir(p)

    def _delete(self, remote):
        """Delete under the shared reply policy; an absent file is fine, anything else unconfirmed raises."""
        try:
            self.a.rm(remote)
        except ftplib.error_perm as e:
            if vwa.ftp_failure(e) != "missing":
                raise InstallError(f"{remote}: delete refused ({vwa.ftp_failure(e)})", [remote]) from e
        except (vwa.OutcomeUnknown, *ftplib.all_errors) as e:
            raise InstallError(f"{remote}: delete not confirmed ({type(e).__name__})", [remote]) from e

    # -- state --
    def read_record(self):
        recs = [vwaldr.parse(self.read(p) or b"") for p in REC_PATHS]
        k = vwaldr.pick(recs)
        return (recs[k] if k >= 0 else None), recs

    def write_record(self, rec):
        """Host-side record write (when no running agent can do it): seq+1 into the file not holding the newest."""
        cur, _ = self.read_record()
        rec = rec.copy()
        rec.seq = (cur.seq if cur else 0) + 1
        self.put_verified(vwaldr.fmt(rec), f"{LDR_DIR}/{vwaldr.rec_name(rec.seq)}")
        back, _ = self.read_record()
        if back is None or back.seq != rec.seq:
            raise InstallError("record did not read back")
        return back

    def loader_installed(self):
        if self.b and self.exists(FIX_K):
            ldr = self.b.path("vwagent_ldr.skprx")
            try:
                return self.remote_sha(FIX_K) == vwa.file_sha256(ldr) or self.read_record()[0] is not None
            except ftplib.all_errors:
                pass
        return self.read_record()[0] is not None

    def survey(self):
        """Read every managed file and both configs ({path: bytes or None for confirmed absence}) and list the
        rollback copies left by an interrupted replacement. Anything unreadable raises InstallError (A1/A3)."""
        with self._session("survey") as f:
            files = {p: self._read_f(f, p) for p in MANAGED + CONFIGS}
            side = [s for p in MANAGED + CONFIGS for s in (p + ".vwaold", vwa.staged_backup_path(p))
                    if self._present(f, s)]
        return files, side

    @staticmethod
    def classify(files, side):
        """-> (state, newest valid record). States: empty, legacy (fixed pair only), legacy-with-slots, ab (valid
        record and a kernel module at the fixed path that is not one of the slot kernels: a loader, of any
        version), loader-missing (valid record but the fixed path holds a slot kernel: a migration stopped before
        the loader swap), interrupted-replacement (rollback copies present) and indeterminate."""
        if side:
            return "interrupted-replacement", None
        present = {p for p in MANAGED if files.get(p) is not None}
        if not present:
            return "empty", None
        recs = [vwaldr.parse(files.get(p) or b"") for p in REC_PATHS]
        k = vwaldr.pick(recs)
        rec = recs[k] if k >= 0 else None
        if rec is None:
            if present & set(REC_PATHS):
                return "indeterminate", None           # records exist but none is valid
            if {FIX_K, FIX_U} <= present:
                return ("legacy" if present == {FIX_K, FIX_U} else "legacy-with-slots"), None
            return "indeterminate", None
        fk = files.get(FIX_K)
        if fk is None or files.get(FIX_U) is None:
            return "indeterminate", rec
        kcrc = zlib.crc32(fk) & 0xFFFFFFFF
        if any(sm.set and sm.ksize == len(fk) and sm.kcrc == kcrc for sm in rec.slot):
            return "loader-missing", rec
        return "ab", rec

    def _journal_path(self):
        return os.path.join(self.backups, f"journal-{_host_key(self.a.host)}.json")

    @staticmethod
    def _write_json(path, obj):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(obj, f, indent=1)
        os.replace(tmp, path)

    @staticmethod
    def _load_json(path):
        try:
            with open(path) as f:
                return json.load(f)
        except FileNotFoundError:
            return None
        except (OSError, ValueError) as e:
            raise InstallError(f"{path}: unreadable ({type(e).__name__}); nothing written") from e

    def _matching_journal(self, op, files):
        """The journal of an interrupted `op` from this host, if the fixed pair on the console is still the one it
        recorded and its verified backup is intact. Positive evidence for a resume; None otherwise."""
        j = self._load_json(self._journal_path())
        if not j or j.get("op") != op or j.get("host") != self.a.host:
            return None
        fix = j.get("fix") or {}
        if any(files.get(p) is None or _sha(files[p]) != fix.get(p) for p in (FIX_K, FIX_U)):
            return None
        state = self._load_json(os.path.join(j["backup"], "state.json")) if j.get("backup") else None
        for p in (FIX_K, FIX_U):
            m = ((state or {}).get("files") or {}).get(p) or {}
            try:
                with open(os.path.join(j["backup"], m["file"]), "rb") as f:
                    if _sha(f.read()) != fix[p]:
                        return None
            except (OSError, KeyError, TypeError):
                return None
        return j

    def backup_state(self, label, files):
        """Copy every present managed file and both configs to <backups>/<stamp>-<label>/ and verify each copy
        against a second, independent read on the console (HASH or streamed). state.json lists presence, size
        and SHA-256 of everything; backup.json describes the fixed pair (restore-legacy input)."""
        base = os.path.join(self.backups, time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + label)
        d, n = base, 1
        while os.path.exists(d):
            n += 1
            d = f"{base}~{n}"
        os.makedirs(d)
        meta = {}
        with self._session("backup") as f:
            for remote, data in files.items():
                if data is None:
                    meta[remote] = {"present": False}
                    continue
                name = re.sub(r"[^A-Za-z0-9._-]", "_", remote.strip("/").replace(":/", "_"))
                with open(os.path.join(d, name), "wb") as o:
                    o.write(data)
                sha = _sha(data)
                if self._remote_sha_f(f, remote) != sha:
                    raise InstallError(f"{remote} changed while it was backed up; nothing written")
                meta[remote] = {"present": True, "size": len(data), "sha256": sha, "file": name}
        eff = next((p for p in CONFIGS if files.get(p) is not None), None)
        utc = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        if files.get(FIX_K) is not None and files.get(FIX_U) is not None:
            pair = {}
            for remote, name in ((FIX_K, "vwagent.skprx"), (FIX_U, "vwagent.suprx")):
                with open(os.path.join(d, name), "wb") as o:
                    o.write(files[remote])
                pair[name] = {"from": remote, "size": meta[remote]["size"], "sha256": meta[remote]["sha256"]}
            self._write_json(os.path.join(d, "backup.json"), {"label": label, "utc": utc, "files": pair})
        self._write_json(os.path.join(d, "state.json"), {
            "label": label, "utc": utc, "host": self.a.host, "files": meta,
            "config": {"path": eff, "sha256": meta[eff]["sha256"] if eff else None}})
        self.log(f"  backup of the loader records, both slots, the fixed pair and the configs -> {d}")
        return d

    def status(self):
        st = {}
        try:
            self.a.probe()
            st["agent"] = self.a.info or {"proto": 1, "state": self.a.state()}
        except (OSError, vwa.AgentError) as e:
            st["agent"] = f"unreachable: {e}"
        try:
            path, data, warn = effective_config(self.read)
            st["config"] = {"effective": path, "kernel_line": config_has(data, "*KERNEL", KLINE),
                            "main_line": config_has(data, "*main", ULINE), "warnings": warn}
        except (InstallError, OSError, *ftplib.all_errors) as e:
            st["config"] = str(e)
        try:
            rec, recs = self.read_record()
            st["record"] = None if rec is None else vwaldr.fmt(rec).decode().strip()
            st["records_valid"] = [r is not None for r in recs]
        except InstallError as e:
            st["record"] = str(e)
        st["staged"] = self.load_staged()
        return st

    # -- staged manifest (A2): what the pending slot must run, kept across CLI invocations --
    def _staged_path(self):
        return os.path.join(self.backups, f"staged-{_host_key(self.a.host)}.json")

    def save_staged(self, slot, good, boot_id):
        m = dict(self.b.identity(), host=self.a.host, slot=slot, known_good=good, sums=self.b.sums().arg(),
                 staged_boot=boot_id, utc=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
        self._write_json(self._staged_path(), m)
        return m

    def load_staged(self):
        return self._load_json(self._staged_path())

    def clear_staged(self):
        with contextlib.suppress(FileNotFoundError):
            os.remove(self._staged_path())

    # -- post-reboot confirmation --
    def confirm(self, slot, want=None):
        """Waits for the agent of the new boot and checks identity, API, loader slot and health against `want`
        (the staged manifest; default: this build). Returns the hello dict; raises InstallError otherwise."""
        want = want or self.b.identity()
        version, build, api = want.get("version"), want.get("build_id"), want.get("kernel_api")
        deadline = time.monotonic() + self.health_timeout
        last = "no answer"
        while time.monotonic() < deadline:
            try:
                self.a.close_conn()
                self.a.probe()
                h = self.a.info
                if not h:
                    raise InstallError(f"the console runs a protocol-1 agent (0.3.0?) instead of {version}")
                bad = []
                if h.get("version") != version:
                    bad.append(f"version {h.get('version')} != {version}")
                if h.get("build") != build:
                    bad.append(f"build {h.get('build')} != {build}")
                k = h.get("kernel") or {}
                if not k.get("ok") or k.get("api") != api or k.get("build") != build:
                    bad.append(f"kernel {k} (want api {api}, build {build})")
                ldr = h.get("loader") or {}
                if ldr.get("booted") != slot:
                    bad.append(f"loader booted slot {ldr.get('booted')} != {slot} (reason {ldr.get('reason')})")
                if bad:
                    raise InstallError("; ".join(bad))
                if (h.get("health") or {}).get("healthy"):
                    return h
                last = f"not healthy yet: {h.get('health')}"
            except InstallError:
                raise
            except (OSError, vwa.AgentError) as e:
                last = str(e)
            time.sleep(3)
        raise InstallError(f"new agent not confirmed within {self.health_timeout} s: {last}")

    def reboot(self):
        """Send reboot and wait out the quiet period. A refused reboot raises (never swallowed); only the lost
        reply of a console going down is tolerated. Records the pre-reboot boot evidence for new_boot()."""
        self.log("  rebooting ...")
        try:
            self.a.close_conn()
            self.a.probe()
            pre = (self.a.proto, self.a.boot_id)
            t0 = time.monotonic()
            self.a.reboot(wait=False)
        except OSError as e:
            raise InstallError(f"reboot not sent: no agent answers ({type(e).__name__})") from e
        self._reboot_mark = (pre, t0)
        self.a.close_conn()
        time.sleep(vwa.BOOT_QUIET_S)

    def new_boot(self):
        """True only with comparable evidence of a boot after reboot(): a different boot ID, or (agent 0.3.0) an
        uptime shorter than the time since the reboot was sent."""
        if not self._reboot_mark:
            return False
        (pre_proto, pre_boot), t0 = self._reboot_mark
        self.a.close_conn()
        self.a.probe()
        if self.a.proto and self.a.proto >= 2:
            b = self.a.boot_id
            return isinstance(b, str) and bool(b) and b != pre_boot
        up = self.a.state().get("uptime_ms")
        return type(up) is int and 0 <= up < (time.monotonic() - t0) * 1000

    def known_good(self, good):
        """(ok, detail): slot `good` booted and active, nothing pending, healthy. For agent 0.3.0 (no loader
        report): the record says so and the plugin at the fixed path is the one the loader copied from `good`."""
        self.a.close_conn()
        self.a.probe()
        h = self.a.info
        if h and h.get("loader"):
            l = h["loader"]
            if (l.get("booted"), l.get("active"), l.get("pending")) != (good, good, "-"):
                return False, f"loader booted {l.get('booted')} active {l.get('active')} pending {l.get('pending')}"
            if not (h.get("health") or {}).get("healthy"):
                return False, f"slot {good} not healthy yet: {h.get('health')}"
            return True, f"slot {good} booted and active, nothing pending, healthy"
        if h:
            return False, "the agent reports no loader"
        rec, _ = self.read_record()
        if rec is None or rec.active != good or rec.pending != "-":
            return False, f"record {None if rec is None else vwaldr.fmt(rec).decode().strip()}"
        fu, su = self.read(FIX_U), self.read(slot_path(good, "vwagent.suprx"))
        if fu is None or fu != su:
            return False, f"the plugin at {FIX_U} is not slot {good}'s"
        self.a.ping()
        return True, f"record active={good}, nothing pending, plugin copied from slot {good}, agent 0.3.0 answers"

    def _commit_readback(self, slot):
        self.a.close_conn()
        h = self.a.hello() or {}
        l = h.get("loader") or {}
        if (l.get("active"), l.get("pending")) != (slot, "-"):
            raise InstallError(f"commit did not read back: loader active {l.get('active')} pending {l.get('pending')}")
        rec, _ = self.read_record()
        if rec is None or (rec.active, rec.pending) != (slot, "-"):
            raise InstallError(f"commit did not read back from the record: {rec}")
        return h

    def after_reboot(self, slot, good):
        try:
            h = self.confirm(slot)
        except InstallError as e:
            self.log(f"  NOT confirmed: {e}")
            try:
                self.rollback_after_failure(slot, str(e), good)
            except (InstallError, OSError, vwa.AgentError) as e2:
                self.log(f"  rollback not proven: {e2}")
                raise InstallError(f"{e}; rollback not proven: {e2}") from e2
            raise
        self.hook("confirmed")
        r = self.a.raw("update commit")
        self.hook("committed")
        self._commit_readback(slot)
        self.clear_staged()
        with contextlib.suppress(FileNotFoundError):
            os.remove(self._journal_path())
        self.log(f"  confirmed {h['version']} build {h['build']} in slot {slot}, health ok; commit: {r} (read back)")
        return h

    def prove_rollback(self, good):
        deadline = time.monotonic() + self.health_timeout
        last = "no answer"
        while time.monotonic() < deadline:
            try:
                if not self.new_boot():
                    last = "the console did not reboot (same boot)"
                else:
                    ok, detail = self.known_good(good)
                    if ok:
                        self.log(f"  back on the known-good slot {good}: new boot, {detail}")
                        return
                    last = detail
            except (OSError, vwa.AgentError) as e:
                last = type(e).__name__
            time.sleep(3)
        raise InstallError(f"rollback not proven within {self.health_timeout} s: {last}")

    def rollback_after_failure(self, slot, why, good):
        """The new slot did not prove itself. If an agent answers from it, roll back, reboot and prove the
        known-good slot runs; if nothing answers, the loader rolls back at the next boot by itself (it was tried
        once and is not committed). An agent that answers from elsewhere is checked, never assumed rolled back."""
        try:
            self.a.close_conn()
            self.a.probe()
        except (OSError, vwa.AgentError) as e:
            self.log(f"  no agent answers ({e}). Reboot the console (hold PS > Restart, or power off/on): the loader "
                     f"rolls back to the known-good slot because slot {slot} was tried once and never committed.")
            return
        ldr = (self.a.info or {}).get("loader")
        if ldr and ldr.get("booted") == slot:
            self.log("  rolling back through the agent and rebooting")
            self.a.raw("update rollback")
            self.reboot()
            self.prove_rollback(good)
            self.clear_staged()
            return
        rec, _ = self.read_record()
        if rec is not None and rec.pending == slot:
            # the trial boot did not happen (no reboot): drop the pending slot so it never boots unconfirmed
            if ldr:
                self.a.raw("update rollback")
            else:
                new = rec.copy()
                vwaldr.rollback(new)
                self.write_record(new)
            self.log(f"  slot {slot} never booted: dropped its pending record")
        ok, detail = self.known_good(good)
        if not ok:
            raise InstallError(f"the known-good slot {good} is not established: {detail}")
        self.log(f"  slot {good} runs: {detail}")
        self.clear_staged()

    # -- operations --
    def _own_partial_install(self, files):
        """True if every managed file present is exactly what install() writes for this build (a re-run)."""
        want = {slot_path("a", n): self.b.sha(n) for n in PAIR}
        want.update({FIX_U: self.b.sha("vwagent.suprx"), FIX_K: self.b.sha("vwagent_ldr.skprx")})
        for p in MANAGED:
            d = files.get(p)
            if d is None:
                continue
            if p in REC_PATHS:
                r = vwaldr.parse(d)
                if not r or (r.active, r.pending) != ("a", "-") or r.slot[0] != self.b.sums() or r.slot[1].set:
                    return False
            elif want.get(p) != _sha(d):
                return False
        return True

    def install(self):
        """First install through VitaShell's FTP (no agent yet): loader, slot a, record, plugin copy, config.
        Only on an empty console (or to finish an interrupted install of this same build)."""
        self.hook("preflight")
        self.b.verify()
        files, side = self.survey()
        state, _ = self.classify(files, side)
        if state != "empty" and (side or not self._own_partial_install(files)):
            raise InstallError(f"console state is '{state}': install only writes to a console without vwagent "
                               f"(use migrate, update or recover); nothing written")
        path, data, warn = effective_config(lambda p: files.get(p))
        for w in warn:
            self.log("  warning:", w)
        self.backup_state("pre-install", files)
        self.hook("backup")
        self.mkdirs("/ur0:/tai", LDR_DIR, f"{LDR_DIR}/a", f"{LDR_DIR}/b")
        for n in PAIR:
            self.put_verified(self.b.path(n), slot_path("a", n), self.b.sha(n))
            self.hook(f"slot-a-{n}")
        rec = vwaldr.Rec(active="a", slot=[self.b.sums(), vwaldr.Sums()])
        self.write_record(rec)
        self.hook("record")
        self.put_verified(self.b.path("vwagent.suprx"), FIX_U, self.b.sha("vwagent.suprx"))
        self.hook("plugin")
        self.put_verified(self.b.path("vwagent_ldr.skprx"), FIX_K, self.b.sha("vwagent_ldr.skprx"))
        self.hook("loader")
        stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
        os.makedirs(self.backups, exist_ok=True)
        with open(os.path.join(self.backups, f"config_{stamp}.txt"), "wb") as o:
            o.write(data)
        new = edit_config(data, add=True)
        if new != data:
            self.put_verified(new, path)
        self.hook("config")
        self.log(f"  {path}: {'updated' if new != data else 'already correct'} (backup backups/config_{stamp}.txt)")
        self.log("installed: reboot the console (VitaShell cannot), then run: install.py status")

    def migrate(self, reboot=True):
        """Fixed 0.3.0 pair -> A/B loader. The current pair becomes slot a (known good), the build slot b
        (pending, one try). The record is written before the loader is put in place. Nothing is written unless
        the console is positively a 0.3.0 install, or this host's journal matches an interrupted migration."""
        self.hook("preflight")
        self.b.verify()
        files, side = self.survey()
        state, _ = self.classify(files, side)
        if state == "ab":
            raise InstallError("an A/B loader is installed already (valid record, and the kernel module at the fixed "
                               "path is no slot kernel; its version does not decide this): use 'update', 'commit' or "
                               "'rollback'; nothing written")
        if state in ("loader-missing", "legacy-with-slots"):
            if not self._matching_journal("migrate", files):
                raise InstallError(f"console state is '{state}' (an interrupted migration?) but no migration journal "
                                   f"from this host matches the fixed pair: indeterminate; nothing written. Inspect "
                                   f"it, or put a verified pair back with restore-legacy")
            self.log(f"  resuming an interrupted migration ({state}, journal {self._journal_path()})")
        elif state != "legacy":
            raise InstallError(f"console state is '{state}': migrate needs an installed 0.3.0 pair; nothing written")
        path, data, warn = effective_config(lambda p: files.get(p))
        for w in warn:
            self.log("  warning:", w)
        if not (config_has(data, "*KERNEL", KLINE) and config_has(data, "*main", ULINE)):
            raise InstallError(f"{path} does not load {KLINE} under *KERNEL and {ULINE} under *main: use 'install'")
        bdir = self.backup_state("pre-migrate", files)
        self._write_json(self._journal_path(), {
            "op": "migrate", "host": self.a.host, "backup": bdir, "build": self.b.build_id,
            "fix": {p: _sha(files[p]) for p in (FIX_K, FIX_U)},
            "utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())})
        self.hook("backup")
        self.mkdirs(LDR_DIR, f"{LDR_DIR}/a", f"{LDR_DIR}/b")
        old = {"vwagent.skprx": files[FIX_K], "vwagent.suprx": files[FIX_U]}
        for n in PAIR:
            self.put_verified(old[n], slot_path("a", n), _sha(old[n]))
            self.hook(f"slot-a-{n}")
        for n in PAIR:
            self.put_verified(self.b.path(n), slot_path("b", n), self.b.sha(n))
            self.hook(f"slot-b-{n}")
        rec = vwaldr.Rec(active="a", pending="b", slot=[vwaldr.Sums.of(old["vwagent.skprx"], old["vwagent.suprx"]),
                                                        self.b.sums()])
        self.save_staged("b", "a", None)
        self.write_record(rec)
        self.hook("record")
        # the only change at a fixed path: the kernel plugin becomes the loader (renamed over it when verified)
        self.put_verified(self.b.path("vwagent_ldr.skprx"), FIX_K, self.b.sha("vwagent_ldr.skprx"))
        self.hook("loader")
        self.log(f"  loader in place; slot a = previous pair (backup {bdir}), slot b = {self.b.version} {self.b.build_id}")
        if not reboot:
            self.log("stopped before the reboot (--no-reboot). Reboot, then run: install.py commit")
            return
        self.reboot()
        self.hook("rebooted")
        return self.after_reboot("b", "a")

    def update(self, reboot=True):
        self.hook("preflight")
        self.b.verify()
        self.a.probe()
        h = self.a.info
        ldr = (h or {}).get("loader")
        if not ldr:
            if self.read_record()[0] is None:
                raise InstallError("no A/B loader on the console: run 'migrate' (from 0.3.0) or 'install'")
            return self._update_hostside(reboot)
        if ldr["pending"] != "-":
            raise InstallError(f"slot {ldr['pending']} is pending: run 'commit' or 'rollback' first")
        if ldr["booted"] != ldr["active"]:
            raise InstallError(f"booted slot {ldr['booted']} is not the active one ({ldr['active']}, reason "
                               f"{ldr.get('reason')}): if the active slot is damaged, run 'commit' to make the running "
                               f"slot the active one; otherwise reboot first")
        files, side = self.survey()
        state, _ = self.classify(files, side)
        if state != "ab":
            raise InstallError(f"console state is '{state}', not a valid A/B install; nothing written")
        good = ldr["active"]
        target = "b" if good == "a" else "a"
        self.backup_state(f"pre-update-slot-{target}", files)
        self.hook("backup")
        for n in PAIR:
            self.put_verified(self.b.path(n), slot_path(target, n), self.b.sha(n))
            self.hook(f"slot-{target}-{n}")
        self.save_staged(target, good, h.get("boot_id"))
        r = self.a.raw(f"update stage {target} {self.b.sums().arg()}")
        self.hook("staged")
        self.log(f"  staged slot {target}: {r}")
        if not reboot:
            self.log("stopped before the reboot (--no-reboot). Reboot, then run: install.py commit")
            return
        self.reboot()
        self.hook("rebooted")
        return self.after_reboot(target, good)

    def _update_hostside(self, reboot):
        """Loader present but the running agent cannot stage (0.3.0 in the active slot after a rollback): the
        host writes the record itself."""
        files, side = self.survey()
        state, rec = self.classify(files, side)
        if state != "ab":
            raise InstallError(f"console state is '{state}', not a valid A/B install; nothing written")
        if rec.pending != "-":
            raise InstallError(f"slot {rec.pending} is pending: run 'rollback' first")
        target = "b" if rec.active == "a" else "a"
        self.backup_state(f"pre-update-slot-{target}", files)
        for n in PAIR:
            self.put_verified(self.b.path(n), slot_path(target, n), self.b.sha(n))
            self.hook(f"slot-{target}-{n}")
        new = rec.copy()
        if vwaldr.stage(new, target, rec.active, self.b.sums()) != 1:
            raise InstallError("cannot stage")
        self.save_staged(target, rec.active, None)
        self.write_record(new)
        self.hook("staged")
        if not reboot:
            return
        self.reboot()
        self.hook("rebooted")
        return self.after_reboot(target, rec.active)

    def commit(self):
        """Commit the pending slot, in this or a later invocation: the staged manifest saved by update/migrate says
        what it must run. Requires pending == booted, the expected version/build/kernel API, health and a
        committed readback. The fallback adoption (active slot damaged, nothing pending) is separate."""
        h = self.a.hello()
        if not h or not h.get("loader"):
            raise InstallError("the running agent cannot commit (no 0.4.0 agent with a loader answers)")
        ldr = h["loader"]
        slot = ldr["booted"]
        if ldr["pending"] == "-":
            if slot and slot != "-" and slot != ldr["active"]:
                # the loader fell back to the other slot (active damaged): adopt the running slot if it is healthy
                if not (h.get("health") or {}).get("healthy"):
                    raise InstallError(f"slot {slot} runs instead of the active {ldr['active']} but is not "
                                       f"healthy yet: {h.get('health')}; try again later")
                self.log(f"slot {slot} runs because the active slot {ldr['active']} is damaged: making it the active slot")
                self.log(self.a.raw("update commit"))
                self._commit_readback(slot)
                return
            self.log(f"nothing pending (active {ldr['active']})")
            return
        m = self.load_staged()
        if m is None:
            raise InstallError(f"slot {ldr['pending']} is pending but this host has no staged manifest for "
                               f"{self.a.host} ({self._staged_path()}): what it should run is unknown; nothing "
                               f"committed (run 'rollback', or 'update' again)")
        if m.get("slot") != ldr["pending"] or m.get("host") != self.a.host:
            raise InstallError(f"the staged manifest is for slot {m.get('slot')} on {m.get('host')}, but slot "
                               f"{ldr['pending']} is pending here; nothing committed")
        if slot != ldr["pending"]:
            raise InstallError(f"slot {ldr['pending']} is pending but slot {slot} booted (reboot first); nothing committed")
        if m.get("staged_boot") and h.get("boot_id") == m["staged_boot"]:
            raise InstallError("the console has not rebooted since the slot was staged; nothing committed")
        self.confirm(slot, m)
        self.log(self.a.raw("update commit"))
        self._commit_readback(slot)
        self.clear_staged()
        self.log(f"committed slot {slot} ({m.get('version')} {m.get('build_id')}), read back")

    def rollback(self):
        try:
            h = self.a.hello()
        except (OSError, vwa.AgentError):
            h = None
        if h and h.get("loader"):
            self.log(self.a.raw("update rollback"))
            self.a.close_conn()
            l = (self.a.hello() or {}).get("loader") or {}
            if l.get("pending") != "-":
                raise InstallError(f"rollback did not read back: pending {l.get('pending')}")
        else:
            rec, _ = self.read_record()
            if rec is None:
                raise InstallError("no loader record")
            new = rec.copy()
            if vwaldr.rollback(new) == 0:
                self.log("nothing pending")
                return
            self.write_record(new)
            self.log(f"rolled back: slot {rec.pending} dropped; reboot to run slot {new.active}")
        self.clear_staged()

    def _expected(self):
        """Intended digests per destination, from the build manifest, the staged manifest and the journal."""
        exp = {}

        def add(p, sha):
            if sha:
                exp.setdefault(p, set()).add(sha)
        if self.b:
            for s in "ab":
                for n in PAIR:
                    add(slot_path(s, n), self.b.sha(n))
            add(FIX_U, self.b.sha("vwagent.suprx"))
            add(FIX_K, self.b.sha("vwagent_ldr.skprx"))
        m = self.load_staged() or {}
        for n in PAIR:
            add(slot_path(m.get("slot", "-"), n), (m.get("files") or {}).get(n))
        add(FIX_U, (m.get("files") or {}).get("vwagent.suprx"))
        j = self._load_json(self._journal_path()) or {}
        fix = j.get("fix") or {}
        add(slot_path("a", "vwagent.skprx"), fix.get(FIX_K))
        add(slot_path("a", "vwagent.suprx"), fix.get(FIX_U))
        return exp

    def _dest_verified(self, f, dest, expected):
        if self._remote_sha_f(f, dest) in expected.get(dest, ()):
            return True, "matches an intended SHA-256"
        if dest in REC_PATHS and vwaldr.parse(self._read_f(f, dest) or b""):
            return True, "valid record CRC"
        return False, "no intended digest matches it"

    def recover(self):
        """Recover either publication format through the agent or VitaShell, including after reboot. A rollback
        copy is removed only when the destination matches an intended digest; otherwise both are kept and
        reported. Lost rename/delete replies are reconciled, never re-sent."""
        done, kept = [], []
        paths = (FIX_K, FIX_U) + SLOT_PATHS + REC_PATHS + CONFIGS
        expected = self._expected()
        with self._session("recover") as f:
            pending = []
            for dest in paths:
                candidates = (dest + ".vwaold", vwa.staged_backup_path(dest))
                found = [p for p in candidates if self._present(f, p)]
                if len(found) > 1:
                    raise InstallError(f"{dest}: both {found[0]} and {found[1]} exist; no files changed", [dest] + found)
                if found:
                    pending.append((dest, found[0]))
        for dest, old in pending:
            with self._session(dest) as f:
                if self._present(f, dest):
                    ok, why = self._dest_verified(f, dest, expected)
                    if not ok:
                        kept.append((dest, old, why))
                        continue
                    try:
                        vwa.ftp_delete(f, old)
                    except vwa.LOST_REPLY:
                        with self._session(old) as g:
                            if self._present(g, old):
                                kept.append((dest, old, "delete reply lost and the copy is still there"))
                                continue
                    done.append(f"{dest}: verified ({why}), removed {old}")
                    continue
                try:
                    f.rename(old, dest)
                except vwa.LOST_REPLY:
                    with self._session(dest) as g:
                        if not (self._present(g, dest) and not self._present(g, old)):
                            kept.append((dest, old, "rename reply lost and the result is not confirmed"))
                            continue
                done.append(f"{dest}: put the previous file back from {old}")
        for d in done:
            self.log("  " + d)
        if kept:
            raise InstallError("kept for inspection (nothing removed): " + "; ".join(
                f"{d} and {o} ({why})" for d, o, why in kept), [p for d, o, _ in kept for p in (d, o)])
        if not done:
            self.log("  nothing to recover")
        return done

    def restore_legacy(self, bdir):
        """Put a backed-up fixed pair back (no loader). Every input is validated before the first write, and the
        console's records, slots, fixed pair and configs are backed up and verified first."""
        try:
            with open(os.path.join(bdir, "backup.json")) as f:
                meta = json.load(f)["files"]
            entries = {n: meta[n] for n in PAIR}
        except (OSError, ValueError, KeyError, TypeError) as e:
            raise InstallError(f"{bdir}: backup.json is missing or incomplete ({type(e).__name__}); nothing written") from e
        blobs = {}
        for n in PAIR:
            p = os.path.join(bdir, n)
            try:
                with open(p, "rb") as f:
                    data = f.read()
            except OSError as e:
                raise InstallError(f"{p}: unreadable ({type(e).__name__}); nothing written") from e
            m = entries[n]
            if not isinstance(m, dict) or len(data) != m.get("size") or _sha(data) != m.get("sha256"):
                raise InstallError(f"{p} does not match its backup.json; nothing written")
            blobs[n] = data
        files, side = self.survey()
        if side:
            raise InstallError(f"interrupted replacements left {', '.join(side)}: run 'recover' first; nothing written",
                               side)
        self.backup_state("pre-restore-legacy", files)
        for n, dest in (("vwagent.suprx", FIX_U), ("vwagent.skprx", FIX_K)):
            self.put_verified(blobs[n], dest, _sha(blobs[n]))
            self.hook(f"restore-{n}")
        for p in REC_PATHS:     # without records a later migrate starts clean; the slots stay for reference
            if files.get(p) is not None:
                self._delete(p)
        self.log("restored the fixed pair (no loader). Reboot the console to run it.")

    def uninstall(self):
        path, data, warn = effective_config(self.read)
        stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
        os.makedirs(self.backups, exist_ok=True)
        with open(os.path.join(self.backups, f"config_{stamp}.txt"), "wb") as o:
            o.write(data)
        new = edit_config(data, add=False)
        if new != data:
            self.put_verified(new, path)
        self.log(f"  {path}: {'updated' if new != data else 'had no vwagent lines'}; reboot to unload")


def main(argv):
    ops = ("status", "install", "migrate", "update", "commit", "rollback", "recover", "restore-legacy", "uninstall")
    if not argv or argv[0] not in ops:
        print(__doc__)
        return 2
    mode, args = argv[0], argv[1:]

    def opt(name, default=None):
        return args[args.index(name) + 1] if name in args else default
    host = opt("--host", vwa.DEFAULT_HOST)
    port = int(opt("--port", 1337 if mode in ("install", "uninstall") else 1338))
    a = vwa.Agent(host)
    a.ftp_port = port
    if port != vwa.FTP_PORT:       # VitaShell: no keys, no agent protocol
        a.key, a.proto = None, 1
    needs_build = mode in ("install", "migrate", "update")
    reboot = "--no-reboot" not in args
    try:
        b = None
        if needs_build:
            b = Build(opt("--out", OUT), "--allow-dirty" in args)
            print(f"build {b.version} {b.build_id} (kernel API {b.api})")
        elif mode in ("status", "recover") and os.path.exists(os.path.join(opt("--out", OUT), "build-manifest.json")):
            try:        # optional here: recover uses its digests to recognise a complete destination
                b = Build(opt("--out", OUT), True)
            except InstallError as e:
                print(f"warning: {e}", file=sys.stderr)
        ins = Installer(a, b, health_timeout=int(opt("--health-timeout", 150)))
        if mode == "status":
            print(json.dumps(ins.status(), indent=1))
        elif mode == "install":
            ins.install()
        elif mode == "migrate":
            ins.migrate(reboot)
        elif mode == "update":
            ins.update(reboot)
        elif mode == "commit":
            ins.commit()
        elif mode == "rollback":
            ins.rollback()
        elif mode == "recover":
            ins.recover()
        elif mode == "restore-legacy":
            ins.restore_legacy(args[0])
        elif mode == "uninstall":
            ins.uninstall()
    except (InstallError, vwa.AgentError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
