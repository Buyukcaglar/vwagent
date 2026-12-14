"""install.py against the mock console: config handling, migration from 0.3.0, A/B updates, rollback, and a
power loss / crash at every step boundary and inside the file replacement. After each fault the simulated
console must still boot a working agent (or be recoverable through VitaShell's FTP), and re-running the
documented command must converge. Run: python -m unittest discover -s tests/py -v"""
import contextlib, ftplib, glob, hashlib, io, json, os, runpy, shutil, sys, tempfile, time, unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "host"))
import mock_console as mc  # noqa: E402
import vwa  # noqa: E402
import vwaldr  # noqa: E402
import install  # noqa: E402

vwa.BOOT_QUIET_S = 0
vwa.BOOT_SETTLE_S = 0   # tests: no post-boot settle wait
OLD_K, OLD_U = mc.fake_pair("0.3.0", "old", 6, 1)


class Crash(Exception):
    pass


def legacy_console(nl="\n", config_at="/ur0:/tai/config.txt", **kw):
    c = mc.Console(**kw)
    c.install_legacy(OLD_K, OLD_U, config_at=config_at, nl=nl)
    c.boot()
    return c


def agent(c, port=None):
    a = vwa.Agent("127.0.0.1", timeout=5, key=False)
    a.cmd_port, a.ftp_port, a.ftp_timeout = c.cmd_port, port or c.ftp_port, 10
    if port == c.vs_port:
        a.proto = 1
    a.ftp_attempts, a.transfer_attempts = 2, 3     # a powered-off console fails fast in tests
    return a


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.logs = []
        self.c = None

    def tearDown(self):
        if self.c:
            self.c.shutdown()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def build(self, version="0.4.0", build="new1", **extra):
        d = os.path.join(self.tmp, f"out-{version}-{build}")
        mc.write_out_dir(d, version=version, build=build, **extra)
        return install.Build(d)

    def inst(self, b, hook=None, port=None, health=8, backups=None):
        return install.Installer(agent(self.c, port), b, log=lambda *a: self.logs.append(" ".join(map(str, a))),
                                 hook=hook, health_timeout=health, backups=backups or os.path.join(self.tmp, "backups"))

    def running(self):
        """(version, proto) of the agent that answers, or None."""
        a = agent(self.c)
        try:
            a.probe()
            return (a.info["version"] if a.info else a.state()["version"]), a.proto
        except (OSError, vwa.AgentError):
            return None
        finally:
            a.close_conn()


class Config(unittest.TestCase):
    def test_edit_preserves_line_endings_and_other_lines(self):
        src = b"# c\r\n*KERNEL\r\nur0:tai/other.skprx\r\n\r\n*main\r\nur0:tai/x.suprx\r\n*NPXS10015\r\nux0:y.suprx"
        new = install.edit_config(src, True)
        self.assertIn(b"*KERNEL\r\nur0:tai/other.skprx\r\nur0:tai/vwagent.skprx\r\n", new)
        self.assertIn(b"*main\r\nur0:tai/x.suprx\r\nur0:tai/vwagent.suprx\r\n", new)
        self.assertNotIn(b"\n\n", new.replace(b"\r\n", b"R"))       # no bare LF introduced
        self.assertEqual(install.edit_config(new, True), new)        # idempotent
        self.assertEqual(install.edit_config(new, False), src + b"\r\n")
        lf = b"*KERNEL\nur0:tai/a.skprx\n"
        self.assertEqual(install.edit_config(lf, True), b"*KERNEL\nur0:tai/a.skprx\nur0:tai/vwagent.skprx\n*main\nur0:tai/vwagent.suprx\n")

    def test_effective_config_prefers_ux0(self):
        files = {"/ux0:/tai/config.txt": b"*KERNEL\n", "/ur0:/tai/config.txt": b"*KERNEL\nur0:tai/vwagent.skprx\n"}
        p, data, warn = install.effective_config(files.get)
        self.assertEqual(p, "/ux0:/tai/config.txt")
        self.assertEqual(len(warn), 1)
        p, data, warn = install.effective_config({"/ur0:/tai/config.txt": b"x"}.get)
        self.assertEqual((p, warn), ("/ur0:/tai/config.txt", []))
        with self.assertRaises(install.InstallError):
            install.effective_config({}.get)


class Build(Base):
    def test_build_identity_is_checked(self):
        b = self.build()
        with open(b.path("vwagent.suprx"), "ab") as f:
            f.write(b"x")
        with self.assertRaises(install.InstallError):
            install.Build(b.dir)
        d = os.path.join(self.tmp, "dirty")
        mc.write_out_dir(d, dirty=True)
        with self.assertRaises(install.InstallError):
            install.Build(d)
        install.Build(d, allow_dirty=True)


class Recovery(Base):
    def test_staged_backup_layout_matches_agent(self):
        old = "/ur0:/tai/.vwa-c036294c587af44e10cd768d.old"
        self.assertEqual(vwa.staged_backup_path(mc.FIX_K), old)
        self.assertEqual(vwa.staged_backup_path("/ur0://tai/./VWAGENT.skprx"), old)
        self.assertEqual(vwa.staged_backup_path("ur0:tai/vwagent.skprx"), old.replace(":/", ":"))

    def test_interrupted_commit_restores_staged_backup_via_vitashell(self):
        self.c = mc.Console(ftp_stage=True)
        self.c.install_legacy(*mc.fake_pair("0.4.0", "new", 7, 2))
        self.c.boot()
        original = self.c.get(mc.FIX_U)
        self.c.fault("ftp", lambda ev, **kw: "drop_ctrl" if ev == "publish_mid" else None)
        with self.assertRaisesRegex(ftplib.error_perm, "Recover existing backup"):
            agent(self.c).upload(b"new", mc.FIX_U, attempts=1)
        self.assertIsNone(self.c.get(mc.FIX_U))
        self.assertEqual(self.c.get(vwa.staged_backup_path(mc.FIX_U)), original)
        self.assertEqual(len(self.inst(None, port=self.c.vs_port).recover()), 1)
        self.assertEqual(self.c.get(mc.FIX_U), original)
        self.assertIsNone(self.c.get(vwa.staged_backup_path(mc.FIX_U)))

    def test_ambiguous_backup_formats_stop_before_any_changes(self):
        self.c = legacy_console()
        self.c.put(mc.FIX_K + ".vwaold", b"first")
        self.c.put(mc.FIX_U + ".vwaold", b"second")
        self.c.put(vwa.staged_backup_path(mc.FIX_U), b"third")
        before = {p: bytes(b) for p, b in self.c.fs.files.items()}
        with self.assertRaisesRegex(install.InstallError, "both"):
            self.inst(None, port=self.c.vs_port).recover()
        self.assertEqual(self.c.fs.files, before)


class Migrate(Base):
    def test_happy_path(self):
        self.c = legacy_console(nl="\r\n", config_at="/ux0:/tai/config.txt")
        cfg = self.c.get("/ux0:/tai/config.txt")
        b = self.build()
        h = self.inst(b).migrate()
        self.assertEqual((h["version"], h["build"], h["loader"]["booted"]), ("0.4.0", "new1", "b"))
        rec, _ = self.inst(b).read_record()
        self.assertEqual((rec.active, rec.pending), ("b", "-"))
        self.assertEqual(self.c.get("/ux0:/tai/config.txt"), cfg)       # the config is not touched by a migration
        self.assertEqual(self.c.get(mc.slot_path if False else "/ur0:/tai/vwagent/a/vwagent.suprx"), OLD_U)
        bk = [d for d in os.listdir(os.path.join(self.tmp, "backups")) if d.endswith("pre-migrate")][0]
        meta = json.load(open(os.path.join(self.tmp, "backups", bk, "backup.json")))
        self.assertEqual(meta["files"]["vwagent.suprx"]["sha256"], vwa.hashlib.sha256(OLD_U).hexdigest())

    def test_new_plugin_crashes_loader_rolls_back_on_next_boot(self):
        self.c = legacy_console()
        b = self.build(crash=1)
        with self.assertRaises(install.InstallError):
            self.inst(b).migrate()
        self.assertTrue(any("loader rolls back" in l for l in self.logs))
        self.c.power_cycle()                         # the operator reboots, as the message says
        self.assertEqual(self.running(), ("0.3.0", 1))
        self.assertEqual(self.c.get(mc.FIX_U), OLD_U)
        rec, _ = self.inst(b).read_record()
        self.assertEqual((rec.active, rec.pending, rec.failed), ("a", "-", "b"))

    def test_wrong_identity_is_rolled_back_through_the_agent(self):
        self.c = legacy_console()
        b = self.build()
        mpath = os.path.join(b.dir, "build-manifest.json")
        m = json.load(open(mpath))
        m["build_id"] = "other"
        json.dump(m, open(mpath, "w"))
        with self.assertRaises(install.InstallError) as cm:
            self.inst(install.Build(b.dir)).migrate()
        self.assertIn("build new1 != other", str(cm.exception))
        self.assertEqual(self.running(), ("0.3.0", 1))

    def test_unhealthy_new_agent_is_rolled_back(self):
        self.c = legacy_console()
        self.c.health_delay = 3600
        with self.assertRaises(install.InstallError):
            self.inst(self.build(), health=3).migrate()
        self.assertEqual(self.running(), ("0.3.0", 1))

    def test_kernel_load_failure_rolls_back_in_the_same_boot(self):
        self.c = legacy_console()
        with self.assertRaises(install.InstallError):
            self.inst(self.build(k_loadfail=1)).migrate()
        self.assertEqual(self.running(), ("0.3.0", 1))
        self.assertEqual(self.c.boot_log[-1]["loader"]["reason"], "rollback-bad-slot")

    def test_enospc_leaves_the_install_untouched(self):
        self.c = legacy_console(quota=len(OLD_K) * 6)
        with self.assertRaises(vwa.StorageFull):
            self.inst(self.build()).migrate()
        self.assertEqual((self.c.get(mc.FIX_K), self.c.get(mc.FIX_U)), (OLD_K, OLD_U))
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.3.0", 1))

    def test_data_disconnects_are_retried(self):
        self.c = legacy_console()
        drops = {"n": 2}

        def f(ev, **kw):
            if ev == "data_in" and kw["at"] > 0 and drops["n"]:
                drops["n"] -= 1
                return "drop_data"
        self.c.fault("ftp", f)
        h = self.inst(self.build()).migrate()
        self.assertEqual(h["version"], "0.4.0")
        self.assertEqual(drops["n"], 0)

    def test_persistent_corruption_fails_verification(self):
        self.c = legacy_console()

        def f(ev, **kw):     # every upload of slot b's plugin arrives damaged
            if ev == "rename" and kw["src"].endswith("b/vwagent.suprx.part"):
                buf = self.c.fs.files[kw["src"]]
                buf[100] ^= 1
        self.c.fault("ftp", f)
        with self.assertRaises(install.InstallError):
            self.inst(self.build()).migrate()
        self.assertEqual((self.c.get(mc.FIX_K), self.c.get(mc.FIX_U)), (OLD_K, OLD_U))

    def converge(self, b):
        """What the operator does after a crash: (reboot happened) status -> recover / migrate / commit."""
        st = self.running()
        ins = self.inst(b)
        self.paths.append(st)
        if st is None:                      # nothing answers: recover through VitaShell, reboot
            self.inst(b, port=self.c.vs_port).recover()
            self.c.power_cycle()
            st = self.running()
            self.assertIsNotNone(st, "not recoverable through VitaShell")
            ins = self.inst(b)
        if st == ("0.3.0", 1):
            rec, _ = ins.read_record()
            if rec is not None and rec.failed == "b":
                return "rolled-back"
            return ins.migrate()
        ins.commit()
        return "committed"

    def test_power_loss_at_every_step_and_inside_the_loader_swap(self):
        steps = ["preflight", "backup", "slot-a-vwagent.skprx", "slot-a-vwagent.suprx", "slot-b-vwagent.skprx",
                 "slot-b-vwagent.suprx", "record", "loader", "rebooted", "confirmed", "committed"]
        ftp_points = [("data_in", lambda kw: kw["path"].endswith("vwagent.skprx.part") and "ur0:/tai/vwagent.skprx" in kw["path"]),
                      ("rename", lambda kw: kw["dst"].endswith("tai/vwagent.skprx.vwaold")),
                      ("rename", lambda kw: kw["src"].endswith("tai/vwagent.skprx.part")),
                      ("rename", lambda kw: kw["dst"].endswith("rec1.txt"))]
        cases = [("step", s) for s in steps] + [("ftp", p) for p in ftp_points]
        self.paths = []
        for kind, where in cases:
            with self.subTest(kind=kind, where=where if kind == "step" else where[0]):
                if self.c:
                    self.c.shutdown()
                self.c = legacy_console()
                b = self.build()

                def hook(step):
                    if kind == "step" and step == where:
                        raise Crash(step)
                if kind == "ftp":
                    ev, pred = where

                    def f(e, **kw):
                        if e == ev and pred(kw):
                            self.c.faults.pop("ftp", None)
                            return "power_loss"
                    self.c.fault("ftp", f)
                try:
                    self.inst(b, hook=hook).migrate()
                except (Crash, OSError, EOFError, vwa.AgentError, install.InstallError, Exception):
                    pass
                time.sleep(0.5)             # let a reboot the agent already started finish first
                self.c.faults.clear()
                self.c.power_cycle()
                res = self.converge(b)
                v = self.running()
                if res == "rolled-back":
                    self.assertEqual(v, ("0.3.0", 1))
                else:
                    self.assertEqual(v, ("0.4.0", 2), f"{kind} {where}: {self.logs[-5:]}")
                    rec, _ = self.inst(b).read_record()
                    self.assertEqual((rec.active, rec.pending), ("b", "-"))
        # the crash points cover all three situations after the reboot: old agent, new agent on trial, nothing
        self.assertIn(("0.3.0", 1), self.paths)
        self.assertIn(("0.4.0", 2), self.paths)
        self.assertIn(None, self.paths)


class Update(Base):
    def migrated(self):
        self.c = legacy_console()
        b = self.build()
        self.inst(b).migrate()
        return b

    def test_update_into_the_other_slot_and_commit(self):
        self.migrated()
        b2 = self.build("0.4.1", "new2")
        h = self.inst(b2).update()
        self.assertEqual((h["version"], h["loader"]["booted"]), ("0.4.1", "a"))
        rec, _ = self.inst(b2).read_record()
        self.assertEqual((rec.active, rec.pending), ("a", "-"))

    def test_failed_update_keeps_the_committed_slot(self):
        self.migrated()
        with self.assertRaises(install.InstallError):
            self.inst(self.build("0.4.1", "bad", crash=1)).update()
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.4.0", 2))
        h = agent(self.c).hello()
        self.assertEqual((h["loader"]["active"], h["loader"]["failed"]), ("b", "a"))

    def test_update_refuses_while_pending(self):
        self.migrated()
        b2 = self.build("0.4.1", "new2")
        self.inst(b2).update(reboot=False)
        with self.assertRaises(install.InstallError):
            self.inst(b2).update()
        self.inst(b2).rollback()
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.4.0", 2))

    def test_damaged_active_slot_is_adopted_by_commit_then_updatable(self):
        # review finding 8: active slot damaged -> loader boots the other one; before, commit and stage were
        # both refused and only a host-side record write could repair it
        self.migrated()
        b2 = self.build("0.4.1", "new2")
        self.inst(b2).update()                                     # active a (0.4.1), b keeps 0.4.0
        self.c.put(f"{mc.LDR_DIR}/a/vwagent.suprx", b"torn")
        self.c.power_cycle()
        h = agent(self.c).hello()
        self.assertEqual((h["version"], h["loader"]["booted"], h["loader"]["active"]), ("0.4.0", "b", "a"))
        with self.assertRaises(install.InstallError):              # update says what to do instead
            self.inst(b2).update()
        self.inst(b2).commit()
        rec, _ = self.inst(b2).read_record()
        self.assertEqual((rec.active, rec.pending), ("b", "-"))
        h = self.inst(b2).update()                                 # slot a can be rewritten again
        self.assertEqual((h["version"], h["loader"]["booted"]), ("0.4.1", "a"))

    def test_restore_legacy_from_backup(self):
        b = self.migrated()
        bk = [d for d in os.listdir(os.path.join(self.tmp, "backups")) if d.endswith("pre-migrate")][0]
        self.inst(b).restore_legacy(os.path.join(self.tmp, "backups", bk))
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.3.0", 1))
        self.assertEqual((self.c.get(mc.FIX_K), self.c.get(mc.FIX_U)), (OLD_K, OLD_U))


class FreshInstall(Base):
    def test_install_through_vitashell(self):
        self.c = mc.Console()
        self.c.put("/ur0:/tai/config.txt", b"*KERNEL\r\nur0:tai/a.skprx\r\n*main\r\n")
        self.c.boot()
        b = self.build()
        self.inst(b, port=self.c.vs_port).install()
        self.assertIn(b"ur0:tai/vwagent.skprx\r\n", self.c.get("/ur0:/tai/config.txt"))
        self.c.power_cycle()
        h = agent(self.c).hello()
        self.assertEqual((h["version"], h["loader"]["booted"], h["loader"]["pending"]), ("0.4.0", "a", "-"))
        self.inst(b, port=self.c.vs_port).uninstall()
        self.assertNotIn(b"vwagent", self.c.get("/ur0:/tai/config.txt"))


# ---------- audit 2026-12-14 W2 regressions (A1, A2, A3) ----------
WRITES = {"STOR", "APPE", "DELE", "RNFR", "RNTO", "MKD", "RMD"}


def writes_since(c, n):
    """Mutating FTP commands the console received after event index n."""
    out = []
    for e in list(c.events[n:]):
        if e[0] == "ftp" and e[1] == "cmd":
            kw = e[2]
            if kw["cmd"] in WRITES or (kw["cmd"] == "SITE" and kw["arg"].split(" ")[0].upper() in ("PUBLISH", "STAGE", "COMMIT")):
                out.append((kw["cmd"], kw["arg"]))
    return out


def snapshot(c):
    return {p: bytes(b) for p, b in c.fs.files.items()}


def once(pred, action):
    """An FTP fault that fires one time."""
    left = [1]

    def f(ev, **kw):
        if left[0] and pred(ev, kw):
            left[0] = 0
            return action
    return f


REC0, REC1 = f"{mc.LDR_DIR}/rec0.txt", f"{mc.LDR_DIR}/rec1.txt"
SLOT_FILES = [f"{mc.LDR_DIR}/{s}/{n}" for s in "ab" for n in ("vwagent.skprx", "vwagent.suprx")]


class MigrationState(Base):
    """A1: classify before writing; a loader hash is never a reason to delete records."""

    def refused(self, fn, *a, exc=install.InstallError, regex=None):
        before, n = snapshot(self.c), len(self.c.events)
        if regex:
            with self.assertRaisesRegex(exc, regex):
                fn(*a)
        else:
            with self.assertRaises(exc):
                fn(*a)
        self.assertEqual(writes_since(self.c, n), [])
        self.assertEqual(snapshot(self.c), before)

    def test_older_loader_with_valid_records_is_not_an_interrupted_migration(self):
        self.c = legacy_console()
        b = self.build()
        self.inst(b).migrate()
        self.c.put(mc.FIX_K, mc.fake_bin("loader", v=0))       # an older, working loader
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.4.0", 2))
        self.refused(self.inst(b).migrate, regex="loader")
        self.assertIsNotNone(self.inst(b).read_record()[0])

    def test_unreadable_record_writes_nothing(self):
        self.c = legacy_console()
        self.c.put(REC0, b"present but unreadable")
        self.c.fault("ftp", lambda ev, **kw: "deny" if ev in ("retr", "size") and kw["path"] == REC0 else None)
        self.refused(self.inst(self.build()).migrate)

    def test_malformed_record_writes_nothing(self):
        self.c = legacy_console()
        self.c.put(REC1, b"vwaldr1 seq=9 torn")
        self.refused(self.inst(self.build()).migrate, regex="indeterminate")

    def test_install_refuses_an_existing_legacy_pair(self):
        self.c = legacy_console()
        self.refused(self.inst(self.build(), port=self.c.ftp_port).install)
        self.assertEqual((self.c.get(mc.FIX_K), self.c.get(mc.FIX_U)), (OLD_K, OLD_U))

    def test_build_changed_after_loading_writes_nothing(self):
        self.c = legacy_console()
        b = self.build()
        with open(b.path("vwagent.suprx"), "ab") as f:      # differs from the manifest it was loaded with
            f.write(b"x")
        self.refused(self.inst(b).migrate)

    def test_full_state_is_backed_up_and_verified_before_the_first_write(self):
        self.c = legacy_console()
        n = len(self.c.events)

        def hook(step):
            if step == "backup":
                raise Crash(step)
        with self.assertRaises(Crash):
            self.inst(self.build(), hook=hook).migrate()
        self.assertEqual(writes_since(self.c, n), [])
        found = glob.glob(os.path.join(self.tmp, "backups", "*", "state.json"))
        self.assertEqual(len(found), 1, found)
        st = json.load(open(found[0]))
        files = st["files"]
        for p in [REC0, REC1, mc.FIX_K, mc.FIX_U] + SLOT_FILES:
            self.assertIn(p, files)
        self.assertEqual(files[mc.FIX_K]["sha256"], hashlib.sha256(OLD_K).hexdigest())
        self.assertEqual(files[mc.FIX_U]["sha256"], hashlib.sha256(OLD_U).hexdigest())
        self.assertFalse(files[REC0]["present"])
        self.assertEqual(st["config"]["path"], "/ur0:/tai/config.txt")
        for p, m in files.items():          # every copy on disk matches what the console read back twice
            if m["present"]:
                with open(os.path.join(os.path.dirname(found[0]), m["file"]), "rb") as f:
                    self.assertEqual(hashlib.sha256(f.read()).hexdigest(), m["sha256"])

    def crash_after_record(self, b, backups=None):
        def hook(step):
            if step == "record":
                raise Crash(step)
        with self.assertRaises(Crash):
            self.inst(b, hook=hook, backups=backups).migrate()
        self.c.power_cycle()
        self.assertEqual(self.running(), ("0.3.0", 1))

    def test_interrupted_migration_resumes_without_deleting_records(self):
        self.c = legacy_console()
        b = self.build()
        self.crash_after_record(b)
        n = len(self.c.events)
        h = self.inst(b).migrate()
        self.assertEqual((h["version"], h["loader"]["booted"]), ("0.4.0", "b"))
        self.assertEqual([w for w in writes_since(self.c, n) if w[0] == "DELE" and "/rec" in w[1]], [])
        self.assertEqual(self.c.get(f"{mc.LDR_DIR}/a/vwagent.suprx"), OLD_U)

    def test_interrupted_migration_without_its_journal_is_refused(self):
        self.c = legacy_console()
        b = self.build()
        self.crash_after_record(b)
        self.refused(self.inst(b, backups=os.path.join(self.tmp, "elsewhere")).migrate)

    def restore_case(self, mutate):
        bk = [d for d in os.listdir(os.path.join(self.tmp, "backups")) if d.endswith("pre-migrate")][0]
        d = os.path.join(self.tmp, "case-" + str(len(os.listdir(self.tmp))))
        shutil.copytree(os.path.join(self.tmp, "backups", bk), d)
        mutate(d)
        return d

    def test_restore_legacy_validates_every_input_before_writing(self):
        self.c = legacy_console()
        b = self.build()
        self.inst(b).migrate()

        def corrupt_second(d):
            with open(os.path.join(d, "vwagent.skprx"), "r+b") as f:
                f.seek(10)
                f.write(b"#")

        def drop_entry(d):
            p = os.path.join(d, "backup.json")
            m = json.load(open(p))
            del m["files"]["vwagent.skprx"]
            json.dump(m, open(p, "w"))

        def remove_file(d):
            os.remove(os.path.join(d, "vwagent.skprx"))

        def bad_json(d):
            open(os.path.join(d, "backup.json"), "w").write("{")
        for mutate in (corrupt_second, drop_entry, remove_file, bad_json):
            with self.subTest(mutate.__name__):
                self.refused(self.inst(b).restore_legacy, self.restore_case(mutate))


class TransferPolicy(Base):
    """A3: shared FTP reply policy, digest verification against the intended bytes, no discard on SIZE."""

    def test_read_distinguishes_missing_denied_and_unavailable(self):
        self.c = legacy_console()
        ins = self.inst(None)
        self.assertIsNone(ins.read("/ur0:/tai/nothing.bin"))
        self.assertEqual(ins.read(mc.FIX_U), OLD_U)
        for action in ("deny", "busy"):
            with self.subTest(action):
                self.c.fault("ftp", lambda ev, **kw: action if ev == "retr" and kw["path"] == mc.FIX_U else None)
                with self.assertRaises(install.InstallError):
                    ins.read(mc.FIX_U)

    def test_denied_effective_config_is_not_taken_for_absence(self):
        self.c = legacy_console(config_at="/ux0:/tai/config.txt")
        self.c.put("/ur0:/tai/config.txt", b"*KERNEL\nur0:tai/vwagent.skprx\n")
        self.c.fault("ftp", lambda ev, **kw: "deny" if ev in ("retr", "size") and kw["path"] == "/ux0:/tai/config.txt" else None)
        before, n = snapshot(self.c), len(self.c.events)
        with self.assertRaises(install.InstallError):
            self.inst(None, port=self.c.ftp_port).uninstall()
        self.assertEqual((snapshot(self.c), writes_since(self.c, n)), (before, []))

    def test_recover_keeps_the_rollback_when_the_destination_is_unverified(self):
        self.c = legacy_console()
        damaged = bytearray(OLD_U)
        damaged[100] ^= 1                                    # same size, different bytes
        self.c.put(mc.FIX_U + ".vwaold", OLD_U)
        self.c.put(mc.FIX_U, bytes(damaged))
        with self.assertRaises(install.InstallError) as cm:
            self.inst(None, port=self.c.vs_port).recover()
        self.assertIn(mc.FIX_U + ".vwaold", str(cm.exception))
        self.assertEqual(self.c.get(mc.FIX_U + ".vwaold"), OLD_U)
        self.assertEqual(self.c.get(mc.FIX_U), bytes(damaged))

    def test_recover_completes_through_vitashell_when_the_destination_matches_the_manifest(self):
        self.c = legacy_console()
        b = self.build()
        dest = f"{mc.LDR_DIR}/a/vwagent.suprx"
        with open(b.path("vwagent.suprx"), "rb") as f:
            good = f.read()
        self.c.put(dest, good)
        self.c.put(dest + ".vwaold", OLD_U)
        done = self.inst(b, port=self.c.vs_port).recover()        # VitaShell answers DELE with 226
        self.assertEqual(len(done), 1)
        self.assertIsNone(self.c.get(dest + ".vwaold"))
        self.assertEqual(self.c.get(dest), good)

    def test_recover_reconciles_a_lost_rename_reply(self):
        self.c = legacy_console()
        self.c.put(mc.FIX_U + ".vwaold", OLD_U)
        del self.c.fs.files[mc.FIX_U]
        self.c.fault("ftp", once(lambda ev, kw: ev == "renamed", "drop_ctrl"))
        done = self.inst(None, port=self.c.vs_port).recover()
        self.assertEqual(len(done), 1)
        self.assertEqual(self.c.get(mc.FIX_U), OLD_U)
        self.assertIsNone(self.c.get(mc.FIX_U + ".vwaold"))
        self.assertEqual(sum(1 for e in self.c.events if e[:2] == ("ftp", "cmd") and e[2]["cmd"] == "RNTO"), 1)


class DeferredCommit(Base):
    """A2: the staged manifest survives between CLI runs; commit and rollback need proof."""

    def cli(self, *argv, health=8):
        env = {k: v for k, v in os.environ.items() if k not in ("VWA_KEY", "VWA_HOST", "VWA_KEY_FILE")}
        env["VWA_KEY_FILE"] = os.path.join(self.tmp, "no-such-key")      # never a real key
        bk = os.path.join(self.tmp, "backups")

        class I(install.Installer):
            def __init__(s, *a, **kw):
                kw["backups"] = bk
                super().__init__(*a, **kw)
        out = io.StringIO()
        with mock.patch.dict(os.environ, env, clear=True), mock.patch.object(vwa, "CMD_PORT", self.c.cmd_port), \
                mock.patch.object(vwa, "FTP_PORT", self.c.ftp_port), mock.patch.object(install, "Installer", I), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = install.main(list(argv) + ["--host", "127.0.0.1", "--port", str(self.c.ftp_port),
                                            "--health-timeout", str(health)])
        return rc, out.getvalue()

    def staged(self):
        b = self.build()
        self.c = legacy_console()
        self.inst(b).migrate()                                   # active b, 0.4.0
        b2 = self.build("0.4.1", "new2")
        rc, txt = self.cli("update", "--no-reboot", "--out", b2.dir)
        self.assertEqual(rc, 0, txt)
        rec, _ = self.inst(b2).read_record()
        self.assertEqual((rec.active, rec.pending), ("b", "a"))
        return b2

    def pending(self):
        rec, _ = self.inst(None).read_record()
        return rec.active, rec.pending

    def test_commit_in_a_later_invocation(self):
        self.staged()
        self.c.power_cycle()
        rc, txt = self.cli("commit")
        self.assertEqual(rc, 0, txt)
        self.assertEqual(self.pending(), ("a", "-"))
        h = agent(self.c).hello()
        self.assertEqual((h["version"], h["loader"]["booted"], h["loader"]["active"]), ("0.4.1", "a", "a"))

    def test_commit_refuses_without_the_staged_manifest(self):
        self.staged()
        for p in glob.glob(os.path.join(self.tmp, "backups", "staged-*.json")):
            os.remove(p)
        self.c.power_cycle()
        rc, txt = self.cli("commit")
        self.assertEqual(rc, 1, txt)
        self.assertEqual(self.pending(), ("b", "a"))

    def test_commit_refuses_a_different_manifest(self):
        self.staged()
        for p in glob.glob(os.path.join(self.tmp, "backups", "staged-*.json")):
            m = json.load(open(p))
            m["build_id"] = "other"
            json.dump(m, open(p, "w"))
        self.c.power_cycle()
        rc, txt = self.cli("commit")
        self.assertEqual(rc, 1, txt)
        self.assertEqual(self.pending(), ("b", "a"))

    def test_commit_refuses_in_the_same_boot(self):
        self.staged()
        rc, txt = self.cli("commit")
        self.assertEqual(rc, 1, txt)
        self.assertEqual(self.pending(), ("b", "a"))

    def test_commit_refuses_an_unhealthy_agent(self):
        self.staged()
        self.c.health_delay = 3600
        self.c.power_cycle()
        rc, txt = self.cli("commit", health=2)
        self.assertEqual(rc, 1, txt)
        self.assertEqual(self.pending(), ("b", "a"))

    def test_trial_reboot_that_never_happened_is_not_called_a_rollback(self):
        self.c = legacy_console()
        self.inst(self.build()).migrate()
        self.c.fault("reboot_noop")                    # the agent answers but does not reboot
        with self.assertRaises(install.InstallError):
            self.inst(self.build("0.4.1", "new2")).update()
        self.assertFalse([l for l in self.logs if "already rolled back" in l or "back on the known-good" in l], self.logs)
        self.assertEqual(self.pending(), ("b", "-"))

    def test_rollback_reboot_needs_a_new_boot(self):
        self.c = legacy_console()
        self.inst(self.build()).migrate()
        b2 = self.build("0.4.1", "new2")
        mpath = os.path.join(b2.dir, "build-manifest.json")
        m = json.load(open(mpath))
        m["build_id"] = "other"                        # wrong identity: rollback through the agent
        json.dump(m, open(mpath, "w"))

        def hook(step):
            if step == "rebooted":
                self.c.fault("reboot_noop")            # the rollback reboot does not happen
        with self.assertRaises(install.InstallError):
            self.inst(install.Build(b2.dir), hook=hook).update()
        self.assertFalse([l for l in self.logs if "back on the known-good" in l], self.logs)
        self.assertTrue([l for l in self.logs if "not proven" in l], self.logs)

    def test_g5_gate_stops_at_the_first_failed_prerequisite(self):
        gdir = os.path.normpath(os.path.join(HERE, "..", "..", "host", "hwgates"))
        fake = mock.Mock()
        fake.hello.return_value = {"loader": {"active": "b", "pending": "-", "booted": "b", "reason": "active"},
                                   "health": {"healthy": True}}
        sys.path.insert(0, gdir)
        try:
            import gatelib
            out = io.StringIO()
            with mock.patch.object(gatelib.Gate, "agent", lambda self, **kw: fake), \
                    mock.patch.object(gatelib, "RESULTS", os.path.join(self.tmp, "results")), \
                    mock.patch.object(sys, "argv", ["g5_update_rollback.py"]), \
                    mock.patch("subprocess.run", return_value=mock.Mock(returncode=1)), contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as cm:
                    runpy.run_path(os.path.join(gdir, "g5_update_rollback.py"), run_name="__main__")
        finally:
            sys.path.remove(gdir)
        self.assertNotEqual(cm.exception.code, 0)
        fake.reboot.assert_not_called()


if __name__ == "__main__":
    unittest.main()
