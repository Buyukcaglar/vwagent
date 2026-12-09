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
import contextlib, ftplib, hashlib, io, json, os, sys, time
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


class InstallError(Exception):
    pass


def slot_path(slot, name):
    return f"{LDR_DIR}/{slot}/{name}"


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
        for n, meta in self.m["files"].items():
            p = os.path.join(out_dir, n)
            if not os.path.exists(p) or os.path.getsize(p) != meta["size"] or vwa.file_sha256(p) != meta["sha256"]:
                raise InstallError(f"{p} does not match build-manifest.json (rebuild)")
        if self.m.get("dirty") and not allow_dirty:
            raise InstallError(f"build {self.m['build_id']} is from uncommitted sources (--allow-dirty to accept)")
        self.version, self.build_id, self.api = self.m["version"], self.m["build_id"], self.m["kernel_api"]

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

    # -- FTP helpers (through vwa.Agent: streaming, .part, verify, rename) --
    def read(self, remote):
        try:
            with self.a.ftp() as f:
                buf = io.BytesIO()
                f.retrbinary(f"RETR {remote}", buf.write)
                return buf.getvalue()
        except ftplib.error_perm:
            return None

    def exists(self, remote):
        return self.a.exists(remote)

    def remote_sha(self, remote):
        """SHA-256 of a remote file: computed by the agent (0.4.0) or by streaming it here."""
        with self.a.ftp() as f:
            h = self.a.remote_hash(f, remote)
            if h:
                return h
            s = hashlib.sha256()
            f.retrbinary(f"RETR {remote}", s.update, blocksize=65536)
            return s.hexdigest()

    def put_verified(self, src, remote, sha=None):
        st = self.a.upload(src, remote)
        sha = sha or (vwa.file_sha256(src) if isinstance(src, str) else hashlib.sha256(src).hexdigest())
        if st["verified"] != "sha256" and self.remote_sha(remote) != sha:
            raise InstallError(f"{remote}: content differs after the upload")
        self.log(f"  {remote}: {st['bytes']} bytes, sha256 {sha[:16]}, verified ({st['verified']})")
        return st

    def mkdirs(self, *paths):
        for p in paths:
            with contextlib.suppress(ftplib.error_perm):
                self.a.mkdir(p)

    # -- state --
    def read_record(self):
        recs = [vwaldr.parse(self.read(f"{LDR_DIR}/rec{i}.txt") or b"") for i in (0, 1)]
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
        rec, recs = self.read_record()
        st["record"] = None if rec is None else vwaldr.fmt(rec).decode().strip()
        st["records_valid"] = [r is not None for r in recs]
        return st

    # -- backups --
    def backup_pair(self, kremote, uremote, label):
        d = os.path.join(self.backups, time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + label)
        os.makedirs(d, exist_ok=True)
        meta = {}
        for remote, name in ((kremote, "vwagent.skprx"), (uremote, "vwagent.suprx")):
            st = self.a.download(remote, os.path.join(d, name))
            meta[name] = {"from": remote, "size": st["bytes"], "sha256": st["sha256"]}
        with open(os.path.join(d, "backup.json"), "w") as f:
            json.dump({"label": label, "utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "files": meta}, f, indent=1)
        self.log(f"  backup of {kremote} + {uremote} -> {d}")
        return d

    # -- post-reboot confirmation --
    def confirm(self, slot):
        """Waits for the agent of the new boot and checks identity, API, loader slot and health. Returns the
        hello dict; raises InstallError with the reason otherwise."""
        deadline = time.monotonic() + self.health_timeout
        last = "no answer"
        while time.monotonic() < deadline:
            try:
                self.a.close_conn()
                self.a.probe()
                h = self.a.info
                if not h:
                    raise InstallError(f"the console runs a protocol-1 agent (0.3.0?) instead of {self.b.version}")
                bad = []
                if h.get("version") != self.b.version:
                    bad.append(f"version {h.get('version')} != {self.b.version}")
                if h.get("build") != self.b.build_id:
                    bad.append(f"build {h.get('build')} != {self.b.build_id}")
                k = h.get("kernel") or {}
                if not k.get("ok") or k.get("api") != self.b.api or k.get("build") != self.b.build_id:
                    bad.append(f"kernel {k} (want api {self.b.api}, build {self.b.build_id})")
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
        self.log("  rebooting ...")
        try:
            self.a.reboot(wait=False)
        except (OSError, vwa.AgentError):
            pass
        self.a.close_conn()
        time.sleep(vwa.BOOT_QUIET_S)

    def after_reboot(self, slot):
        try:
            h = self.confirm(slot)
        except InstallError as e:
            self.log(f"  NOT confirmed: {e}")
            self.rollback_after_failure(slot, str(e))
            raise
        self.hook("confirmed")
        r = self.a.raw("update commit")
        self.hook("committed")
        self.log(f"  confirmed {h['version']} build {h['build']} in slot {slot}, health ok; commit: {r}")
        return h

    def rollback_after_failure(self, slot, why):
        """The new slot did not prove itself. If an agent answers from it, roll back and reboot; if nothing
        answers, the loader rolls back at the next boot by itself (it was tried once and is not committed)."""
        try:
            self.a.close_conn()
            self.a.probe()
            if self.a.info and (self.a.info.get("loader") or {}).get("booted") == slot:
                self.log("  rolling back through the agent and rebooting")
                self.a.raw("update rollback")
                self.reboot()
                self.a.wait_up(self.health_timeout)
                self.log("  back on the known-good slot" + (" (agent 0.3.0)" if self.a.probe() < 2 else ""))
                return
            self.log("  the agent that answers is not the new one: the loader already rolled back")
        except (OSError, vwa.AgentError) as e:
            self.log(f"  no agent answers ({e}). Reboot the console (hold PS > Restart, or power off/on): the loader "
                     f"rolls back to the known-good slot because slot {slot} was tried once and never committed.")

    # -- operations --
    def install(self):
        """First install through VitaShell's FTP (no agent yet): loader, slot a, record, plugin copy, config."""
        self.hook("preflight")
        path, data, warn = effective_config(self.read)
        for w in warn:
            self.log("  warning:", w)
        self.mkdirs("/ur0:/tai", LDR_DIR, f"{LDR_DIR}/a", f"{LDR_DIR}/b")
        for n in ("vwagent.skprx", "vwagent.suprx"):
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
        (pending, one try). The record is written before the loader is put in place."""
        self.hook("preflight")
        if self.read_record()[0] is not None:
            if self.exists(FIX_K) and self.remote_sha(FIX_K) == self.b.sha("vwagent_ldr.skprx"):
                raise InstallError("the loader is installed already: use 'update', 'commit' or 'rollback'")
            self.log("  an interrupted migration left a record behind (the loader is not in place): starting over")
            for i in (0, 1):
                with contextlib.suppress(ftplib.error_perm), self.a.ftp() as f:
                    f.delete(f"{LDR_DIR}/rec{i}.txt")
        path, data, warn = effective_config(self.read)
        for w in warn:
            self.log("  warning:", w)
        if not (config_has(data, "*KERNEL", KLINE) and config_has(data, "*main", ULINE)):
            raise InstallError(f"{path} does not load {KLINE} under *KERNEL and {ULINE} under *main: use 'install'")
        bdir = self.backup_pair(FIX_K, FIX_U, "pre-migrate")
        self.hook("backup")
        self.mkdirs(LDR_DIR, f"{LDR_DIR}/a", f"{LDR_DIR}/b")
        old = {}
        for n in ("vwagent.skprx", "vwagent.suprx"):
            p = os.path.join(bdir, n)
            old[n] = open(p, "rb").read()
            self.put_verified(p, slot_path("a", n))
            self.hook(f"slot-a-{n}")
        for n in ("vwagent.skprx", "vwagent.suprx"):
            self.put_verified(self.b.path(n), slot_path("b", n), self.b.sha(n))
            self.hook(f"slot-b-{n}")
        rec = vwaldr.Rec(active="a", pending="b", slot=[vwaldr.Sums.of(old["vwagent.skprx"], old["vwagent.suprx"]),
                                                        self.b.sums()])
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
        return self.after_reboot("b")

    def update(self, reboot=True):
        self.hook("preflight")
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
        target = "b" if ldr["active"] == "a" else "a"
        self.backup_pair(slot_path(ldr["active"], "vwagent.skprx"), slot_path(ldr["active"], "vwagent.suprx"),
                         f"slot-{ldr['active']}")
        self.hook("backup")
        for n in ("vwagent.skprx", "vwagent.suprx"):
            self.put_verified(self.b.path(n), slot_path(target, n), self.b.sha(n))
            self.hook(f"slot-{target}-{n}")
        r = self.a.raw(f"update stage {target} {self.b.sums().arg()}")
        self.hook("staged")
        self.log(f"  staged slot {target}: {r}")
        if not reboot:
            self.log("stopped before the reboot (--no-reboot). Reboot, then run: install.py commit")
            return
        self.reboot()
        self.hook("rebooted")
        return self.after_reboot(target)

    def _update_hostside(self, reboot):
        """Loader present but the running agent cannot stage (0.3.0 in the active slot after a rollback): the
        host writes the record itself."""
        rec, _ = self.read_record()
        if rec.pending != "-":
            raise InstallError(f"slot {rec.pending} is pending: run 'rollback' first")
        target = "b" if rec.active == "a" else "a"
        for n in ("vwagent.skprx", "vwagent.suprx"):
            self.put_verified(self.b.path(n), slot_path(target, n), self.b.sha(n))
            self.hook(f"slot-{target}-{n}")
        new = rec.copy()
        if vwaldr.stage(new, target, rec.active, self.b.sums()) != 1:
            raise InstallError("cannot stage")
        self.write_record(new)
        self.hook("staged")
        if not reboot:
            return
        self.reboot()
        self.hook("rebooted")
        return self.after_reboot(target)

    def commit(self):
        h = self.a.hello()
        if not h or not h.get("loader"):
            raise InstallError("the running agent cannot commit (no 0.4.0 agent with a loader answers)")
        slot = h["loader"]["booted"]
        if h["loader"]["pending"] == "-":
            if slot and slot != "-" and slot != h["loader"]["active"]:
                # the loader fell back to the other slot (active damaged): adopt the running slot if it is healthy
                if not (h.get("health") or {}).get("healthy"):
                    raise InstallError(f"slot {slot} runs instead of the active {h['loader']['active']} but is not "
                                       f"healthy yet: {h.get('health')}; try again later")
                self.log(f"slot {slot} runs because the active slot {h['loader']['active']} is damaged: making it the active slot")
                self.log(self.a.raw("update commit"))
                return
            self.log(f"nothing pending (active {h['loader']['active']})")
            return
        self.confirm(slot)
        self.log(self.a.raw("update commit"))

    def rollback(self):
        try:
            h = self.a.hello()
        except (OSError, vwa.AgentError):
            h = None
        if h and h.get("loader"):
            self.log(self.a.raw("update rollback"))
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

    def recover(self):
        """Recover either publication format through the agent or VitaShell, including after reboot."""
        done = []
        paths = (FIX_K, FIX_U) + tuple(slot_path(s, n) for s in "ab" for n in ("vwagent.skprx", "vwagent.suprx")) + \
            tuple(f"{LDR_DIR}/rec{i}.txt" for i in (0, 1)) + CONFIGS
        with self.a.ftp() as f:
            pending = []
            for dest in paths:
                candidates = (dest + ".vwaold", vwa.staged_backup_path(dest))
                found = [p for p in candidates if vwa.size_if_present(f, p) is not None]
                if len(found) > 1:
                    raise InstallError(f"{dest}: both {found[0]} and {found[1]} exist; no files changed")
                if found:
                    pending.append((dest, found[0]))
            for dest, old in pending:
                if vwa.size_if_present(f, dest) is not None:
                    f.delete(old)
                    done.append(f"{dest}: complete, removed {old}")
                else:
                    f.rename(old, dest)
                    done.append(f"{dest}: put the previous file back from {old}")
        for d in done:
            self.log("  " + d)
        if not done:
            self.log("  nothing to recover")
        return done

    def restore_legacy(self, bdir):
        with open(os.path.join(bdir, "backup.json")) as f:
            meta = json.load(f)["files"]
        for n, dest in (("vwagent.suprx", FIX_U), ("vwagent.skprx", FIX_K)):
            p = os.path.join(bdir, n)
            if vwa.file_sha256(p) != meta[n]["sha256"]:
                raise InstallError(f"{p} does not match its backup.json")
            self.put_verified(p, dest, meta[n]["sha256"])
            self.hook(f"restore-{n}")
        for i in (0, 1):     # without records a later migrate starts clean; the slots stay for reference
            with contextlib.suppress(ftplib.error_perm), self.a.ftp() as f:
                f.delete(f"{LDR_DIR}/rec{i}.txt")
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
    b = Build(opt("--out", OUT), "--allow-dirty" in args) if needs_build or mode == "status" and os.path.exists(
        os.path.join(opt("--out", OUT), "build-manifest.json")) else None
    if b and needs_build:
        print(f"build {b.version} {b.build_id} (kernel API {b.api})")
    ins = Installer(a, b, health_timeout=int(opt("--health-timeout", 150)))
    reboot = "--no-reboot" not in args
    try:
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
