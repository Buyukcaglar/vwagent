"""vwa.py against the mock console: outcomes of lost replies, ownership, captures, completion checks,
streamed and resumable transfers, jobs. Run: python -m unittest discover -s tests/py -v"""
import contextlib, ftplib, hashlib, io, json, os, sys, tempfile, threading, time, unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "host"))
import mock_console as mc  # noqa: E402
import vwa  # noqa: E402

vwa.BOOT_QUIET_S = 0
vwa.BOOT_SETTLE_S = 0   # tests: no post-boot settle wait
vwa.POST_PEEL_QUIET_S = 0
vwa.CMDLOG_DIR = None    # tests: no command log
os.environ["VWA_CMDLOG_DIR"] = "off"   # nor in child processes


def console(version="0.4.0", proto=2, api=7, **kw):
    c = mc.Console(**kw)
    k, u = mc.fake_pair(version, "b1", api, proto)
    c.install_legacy(k, u)
    c.boot()
    return c


def agent(c, timeout=5):
    a = vwa.Agent("127.0.0.1", timeout=timeout, key=False)
    a.cmd_port, a.ftp_port, a.ftp_timeout = c.cmd_port, c.ftp_port, 10
    return a


def count(c, prefix):
    return sum(1 for e in c.events if e[0] == "cmd" and (e[1].split(" ", 1)[-1] if e[1].startswith("@") else e[1]).startswith(prefix))


class Outcomes(unittest.TestCase):
    def tearDown(self):
        self.c.shutdown()

    def test_legacy_probe_and_readonly_retry(self):
        self.c = console("0.3.0", 1, 6)
        a = agent(self.c)
        self.assertEqual(a.probe(), 1)
        self.assertIn("pong 0.3.0", a.ping())
        self.c.fault("drop_reply", {"state": 1})
        self.assertEqual(a.state()["version"], "0.3.0")         # read-only: retried once
        self.assertEqual(count(self.c, "state"), 2)

    def test_legacy_lost_mutation_is_unknown_and_not_resent(self):
        self.c = console("0.3.0", 1, 6)
        a = agent(self.c)
        self.c.fault("drop_reply", {"launch": 1})
        with self.assertRaises(vwa.OutcomeUnknown) as cm:
            a.raw("launch ABCD12345")
        self.assertIsNone(cm.exception.req_id)
        self.assertEqual(count(self.c, "launch"), 1)            # never re-sent
        self.assertEqual(self.c.apps, ["ABCD12345"])

    def test_lost_reply_resolved_by_request_id(self):
        self.c = console()
        a = agent(self.c)
        self.c.fault("drop_reply", {"press": 1})
        self.assertTrue(a.raw("press cross 50").startswith("press"))   # confirmed success via "req"
        self.assertEqual(count(self.c, "press"), 1)
        self.assertTrue(any(e[1].startswith("req ") for e in self.c.events if e[0] == "cmd"))

    def test_fbdiag_is_read_only_and_passes_pids(self):
        self.c = console(api=8)
        a = agent(self.c)
        self.assertTrue(vwa.is_read_only("fbdiag 0x11d83"))
        d = a.fbdiag([0x11D83])
        self.assertEqual([p["pid"] for p in d["procs"]], [0x11D83])
        self.assertEqual({(e["req"], e["index"]) for e in d["fb"]}, {(r, i) for r in (-1, 3, 0x11D83) for i in (0, 1)})
        self.assertEqual(count(self.c, "fbdiag 73091"), 1)

    def test_close_dismisses_the_crash_dialog_of_a_crashed_app(self):
        self.c = console()
        a = agent(self.c)
        a.launch("VWCRASH01")
        self.c.crash_app("VWCRASH01")
        st = a.state()
        self.assertEqual((st["foreground"], st["foreground_state"], st["apps"]), ("VWCRASH01", "crashed", []))
        self.assertEqual(a.crashed(), "VWCRASH01")
        self.assertEqual(a.close("VWCRASH01"), "dismissed the crash dialog of VWCRASH01")
        self.assertIsNone(a.crashed())
        self.assertEqual(count(self.c, "touch 480 437"), 1)
        self.assertEqual(count(self.c, "close"), 0)

    def test_close_ends_an_auto_suspended_app(self):
        self.c = console()
        a = agent(self.c)
        a.launch("VWCRASH01")
        self.c.suspend_app("VWCRASH01")
        st = a.state()
        self.assertEqual((st["foreground"], st["foreground_state"], st["apps"]), ("main", "suspended", []))
        self.assertEqual(a.suspended(), ["VWCRASH01"])
        self.assertIsNone(a.crashed())
        self.assertEqual(a.close("VWCRASH01"), "closed (ended suspended VWCRASH01)")
        self.assertEqual(a.suspended(), [])
        self.assertEqual(a.state()["foreground_state"], "home")
        self.assertEqual(a.close("VWCRASH01"), "nothing to close")

    def test_dialog_signature(self):
        self.c = console()
        panel, ok = (37, 40, 45), (39, 41, 46)
        rows = [[panel, (38, 41, 44), panel]] * 3
        self.assertTrue(vwa.Agent.dialog_match(rows, [ok, ok]))
        home = [[(13, 31, 140), (12, 30, 138), (97, 135, 104)]] * 3   # home screen pixels at the same points
        self.assertFalse(vwa.Agent.dialog_match(home, [ok, ok]))
        self.assertFalse(vwa.Agent.dialog_match(rows, [(211, 254, 255), ok]))

    def test_lost_error_reply_is_confirmed_failure(self):
        self.c = console()
        a = agent(self.c)
        self.c.fault("drop_reply", {"update": 1})
        with self.assertRaises(vwa.AgentError) as cm:
            a.raw("update commit")
        self.assertNotIsInstance(cm.exception, vwa.OutcomeUnknown)
        self.assertIn("E_NO_LOADER", str(cm.exception))
        self.assertEqual(count(self.c, "update"), 1)

    def test_restart_while_outstanding_is_unknown(self):
        self.c = console()
        a = agent(self.c)
        a.probe()
        self.c.fault("drop_reply", {"press": 1})
        self.c.fault("restart_on_drop")
        with self.assertRaises(vwa.OutcomeUnknown) as cm:
            a.raw("press cross 50")
        self.assertEqual(cm.exception.state, "restarted")
        with self.assertRaises(vwa.AgentError):
            a.retry(cm.exception)                                 # refused: the agent forgot the id

    def test_never_seen_then_explicit_retry_runs_once(self):
        self.c = console()
        a = agent(self.c)
        a.raw("log hello")                     # the agent knows this client now
        a.seq += 1
        e = vwa.OutcomeUnknown("x", "press cross 50", f"{a.nonce}.{a.seq}", "never-seen")
        self.assertTrue(a.retry(e)[0])
        self.assertTrue(a.retry(e)[0])          # the duplicate gets the stored reply
        self.assertEqual(count(self.c, "press"), 2)
        self.assertEqual(self.c.ran.count("press"), 1)

    def test_unknown_client_after_restart_gets_a_new_nonce(self):
        self.c = console()
        a = agent(self.c)
        a.raw("log one")
        self.c.st.clients.clear()             # the agent forgot this client (as after a restart)
        self.c.st.rt.clear()
        a.raw("press cross 50")               # refused unrun with E_UNKNOWN_CLIENT, then sent under a new nonce
        self.assertEqual(count(self.c, "press"), 2)
        self.assertEqual(sum(1 for k, v in self.c.st.rt.items() if v[2] and v[2].startswith("OK press")), 1)

    def test_idle_connection_reconnects_before_a_mutation(self):
        self.c = console()
        a = agent(self.c)
        a.state()
        old = vwa.IDLE_RECONNECT_S
        vwa.IDLE_RECONNECT_S = 0
        try:
            time.sleep(0.01)
            a.raw("press cross 50")
        finally:
            vwa.IDLE_RECONNECT_S = old
        self.assertEqual(count(self.c, "hello"), 2)

    def test_reply_lost_on_a_dead_peer_detected_before_send(self):
        self.c = console()
        a = agent(self.c)
        a.state()
        a.sock.shutdown(1)    # half-close: the agent's session ends and the socket turns readable (EOF)
        time.sleep(0.2)
        self.assertTrue(a._stale())
        a.raw("press cross 50")
        self.assertEqual(count(self.c, "press"), 1)


class Control(unittest.TestCase):
    def setUp(self):
        self.c = console()

    def tearDown(self):
        self.c.shutdown()

    def test_ownership_excludes_other_controllers_not_observers(self):
        a, b = agent(self.c), agent(self.c)
        with a.control("runner-a", ttl=30):
            a.raw("press cross 50")
            with self.assertRaises(vwa.AgentError) as cm:
                b.raw("press cross 50")
            self.assertEqual(cm.exception.code, "E_OWNED")
            self.assertIn("version", b.state())                   # observers are not blocked
            a.close_conn()
            a.raw("press circle 50")                              # token re-presented after a reconnect
        b.raw("press cross 50")

    def test_refused_session_is_not_taken_for_an_old_agent(self):
        a = agent(self.c)
        self.c.fault("refuse_sessions", 1)
        with self.assertRaises(OSError):                            # SessionRefused, or a reset if the
            a.raw("press cross 50")                                 # close overtakes the line: never proto 1
        self.assertNotEqual(a.proto, 1)
        self.assertEqual(count(self.c, "press"), 0)
        self.assertTrue(a.raw("press cross 50").startswith("press"))   # next connection: protocol 2
        self.assertEqual(a.proto, 2)

    def test_ownership_survives_a_refused_renew_connection(self):
        a = agent(self.c)
        with a.control("runner-a", ttl=3, renew=0.5):
            time.sleep(0.7)
            self.c.fault("refuse_sessions", 1)                     # one renew connection refused
            time.sleep(1.5)                                        # later renews get through
            a.raw("press cross 50")

    def test_launch_and_close_verify_completion(self):
        a = agent(self.c)
        a.launch("ABCD12345", wait=2)
        self.assertIn("ABCD12345", a.running())
        self.c.fault("close_noop")
        with self.assertRaises(vwa.CompletionTimeout):
            a.close("ABCD12345", wait=1)
        self.c.faults.pop("close_noop")
        self.c.fault("launch_noop")
        with self.assertRaises(vwa.CompletionTimeout):
            a.launch("EFGH12345", wait=1)

    def test_reboot_is_confirmed_by_a_new_boot_id(self):
        a = agent(self.c)
        a.probe()
        bid = a.boot_id
        a.reboot(timeout=10)
        self.assertNotEqual(a.boot_id, bid)
        self.c.fault("reboot_noop")
        with self.assertRaises(vwa.CompletionTimeout):
            a.reboot(timeout=5)

    def test_reboot_legacy_uses_uptime(self):
        self.c.shutdown()
        self.c = console("0.3.0", 1, 6)
        a = agent(self.c)
        time.sleep(1.2)
        a.reboot(timeout=10)
        self.c.fault("reboot_noop")
        with self.assertRaises(vwa.CompletionTimeout):
            a.reboot(timeout=5)


    def test_lost_reboot_reply_still_requires_a_new_boot(self):
        a = agent(self.c)
        self.c.fault("drop_reply", {"reboot": 1})
        a.reboot(timeout=10)
        self.assertEqual(count(self.c, "reboot"), 1)
        self.c.fault("reboot_noop")
        self.c.fault("drop_reply", {"reboot": 1})
        with self.assertRaises(vwa.CompletionTimeout):
            a.reboot(timeout=5)
        self.assertEqual(count(self.c, "reboot"), 2)


class Observations(unittest.TestCase):
    def setUp(self):
        self.a = vwa.Agent("127.0.0.1", key=False)

    def test_missing_initial_mark_does_not_dispatch(self):
        a = self.a
        a.proto = 2
        with mock.patch.object(a, "probe"), mock.patch.object(a, "_mutate") as send:
            for a.boot_id in (None, "", "  "):
                with self.assertRaises(vwa.OutcomeUnknown) as cm:
                    a.reboot()
                self.assertEqual(cm.exception.state, "not-sent")
            send.assert_not_called()
        with mock.patch.object(a, "probe", side_effect=OSError("offline")), mock.patch.object(a, "_mutate") as send:
            with self.assertRaises(vwa.OutcomeUnknown):
                a.reboot()
            send.assert_not_called()

    def test_reachable_without_comparable_mark_is_unknown(self):
        a = self.a
        for after in (None, ("uptime", 500, 100.0)):
            with mock.patch.object(a, "_boot_mark", side_effect=[("id", "old"), after]), \
                    mock.patch.object(a, "_mutate", side_effect=vwa.OutcomeUnknown("lost")) as send, \
                    mock.patch.object(a, "wait_up", return_value=0.1):
                with self.assertRaises(vwa.OutcomeUnknown):
                    a.reboot()
                send.assert_called_once()

    def test_no_reconnect_and_pre_dispatch_failure(self):
        a = self.a
        with mock.patch.object(a, "_boot_mark", return_value=("id", "old")), \
                mock.patch.object(a, "_mutate", return_value=(True, "rebooting")), \
                mock.patch.object(a, "wait_up", side_effect=vwa.CompletionTimeout("still down")):
            with self.assertRaises(vwa.OutcomeUnknown):
                a.reboot()
        with mock.patch.object(a, "_boot_mark", return_value=("id", "old")), \
                mock.patch.object(a, "_mutate", side_effect=ConnectionError("before send")), \
                mock.patch.object(a, "wait_up") as ping:
            with self.assertRaises(ConnectionError):
                a.reboot()
            ping.assert_not_called()

    def test_wait_for_exit_distinguishes_suspended_crashed_and_slow_exit(self):
        a, title = self.a, "VWCRASH01"
        suspended = {"apps": [], "suspended": [{"titleid": title}]}
        foreground = {"apps": [], "foreground": title}
        crashed = dict(foreground, foreground_state="crashed")
        with mock.patch.object(a, "state", return_value=suspended):
            self.assertEqual(a.running(), [])
            with self.assertRaisesRegex(vwa.CompletionTimeout, "suspended"):
                a.wait_app_exit(title, timeout=0)
        with mock.patch.object(a, "state", return_value=crashed):
            with self.assertRaisesRegex(vwa.AgentError, "crashed"):
                a.wait_app_exit(title, timeout=0)
        with mock.patch.object(a, "state", side_effect=[suspended, foreground, {"apps": []}]) as read:
            a.wait_app_exit(title, timeout=1, poll=0)
            self.assertEqual(read.call_count, 3)
        with mock.patch.object(a, "state", return_value={"apps": [], "apps_ret": -1}):
            with self.assertRaisesRegex(vwa.AgentError, "AppMgr"):
                a.wait_app_exit(title, timeout=0)

    def test_close_does_not_ignore_a_retained_process(self):
        a = self.a
        with mock.patch.object(a, "state", return_value={"apps": [{"titleid": "VWCRASH01"}]}), \
                mock.patch.object(a, "raw", return_value="closed (pid 1 still exiting)"):
            with self.assertRaisesRegex(vwa.CompletionTimeout, "still exiting"):
                a.close()

    def test_dialog_needs_a_valid_negative_sample_and_only_one_touch(self):
        a = self.a
        with mock.patch.object(a, "raw"), mock.patch.object(a, "touch") as touch, \
                mock.patch.object(vwa.time, "sleep"), \
                mock.patch.object(a, "system_dialog", side_effect=[True, vwa.CaptureError("lost trailer"), True, False]):
            self.assertTrue(a.dismiss_dialog())
            touch.assert_called_once()
        for observation, failure in ((vwa.CaptureError("lost trailer"), vwa.CaptureError),
                                     (True, vwa.CompletionTimeout)):
            with mock.patch.object(a, "raw"), mock.patch.object(a, "touch") as touch, \
                    mock.patch.object(vwa.time, "sleep"), \
                    mock.patch.object(a, "system_dialog", side_effect=[True, observation]):
                with self.assertRaises(failure):
                    a.dismiss_dialog(wait=0)
                touch.assert_called_once()

    def test_dialog_display_transition_is_unreadable(self):
        a = self.a
        samples = [({"pid": pid}, bytes([0, 0, 0, 255]), {"ok": True}) for pid in (1, 2)]
        with mock.patch.object(a, "capture", side_effect=samples):
            with self.assertRaises(vwa.CaptureError):
                a.system_dialog()
        with mock.patch.object(a, "capture", return_value=samples[0]):
            self.assertFalse(a.system_dialog())
        with mock.patch.object(a, "capture", return_value=({"pid": 1}, bytes(4), {})):
            with self.assertRaises(vwa.CaptureError):
                a.system_dialog()


class Capture(unittest.TestCase):
    def tearDown(self):
        self.c.shutdown()

    def test_roi_lock_screen_check_moves_few_bytes(self):
        self.c = console()
        a = agent(self.c)
        self.c.lock_screen = True
        st = {}
        self.assertTrue(a.lock_screen_showing(st))
        self.assertEqual(st["method"], "roi")
        self.assertLess(st["bytes"], 60000)
        self.c.lock_screen = False
        self.assertFalse(a.lock_screen_showing())
        self.c.fg = "ABCD12345"
        self.c.lock_screen = True
        self.assertFalse(a.lock_screen_showing())                # wrong owner: not the lock screen

    def test_legacy_lock_screen_uses_full_screenshot(self):
        self.c = console("0.3.0", 1, 6)
        a = agent(self.c)
        self.c.lock_screen = True
        st = {}
        self.assertTrue(a.lock_screen_showing(st))
        self.assertEqual(st["method"], "full")
        self.assertGreater(st["bytes"], 960 * 544 * 4)

    def test_capture_validates_lengths_and_trailer(self):
        self.c = console()
        a = agent(self.c)
        info, data, end = a.capture(10, 20, 30, 40, step=3)
        self.assertEqual((info["ow"], info["oh"]), (10, 14))
        self.assertEqual(len(data), 10 * 14 * 4)
        self.assertFalse(end["mixed"])
        self.c.fault("capture_changed")
        with self.assertRaises(vwa.CaptureError):
            a.capture(0, 0, 960, 10)
        with self.assertRaises(vwa.AgentError):
            a.capture(950, 0, 20, 10)

    def test_truncated_screenshot_is_retried_never_returned_short(self):
        self.c = console()
        a = agent(self.c)
        self.c.fault("close_mid_payload", 1000)
        info, data = a.screenshot()
        self.assertEqual(len(data), 960 * 544 * 4)
        self.assertEqual(count(self.c, "screenshot"), 2)


class Files(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        self.c.shutdown()

    def blob(self, n=300000):
        return hashlib.sha256(b"x").digest() * (n // 32)

    def test_upload_resumes_after_data_drop_and_publishes(self):
        self.c = console()
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        self.c.put("/ux0:/data/t/f.bin", b"old")
        drops = {"n": 1}

        def f(ev, **kw):
            if ev == "data_in" and kw["at"] >= 100000 and drops["n"]:
                drops["n"] -= 1
                return "drop_data"
        self.c.fault("ftp", f)
        progress = []
        st = a.upload(self.blob(), "/ux0:/data/t/f.bin", progress=lambda n, total: progress.append((n, total)))
        self.assertTrue(all(0 <= n <= size for n, size in progress))
        self.assertEqual(progress[-1], (len(self.blob()),) * 2)
        self.assertEqual(st["moved"], a.io["ftp_out"])
        self.assertGreater(st["resumed_from"], 0)
        self.assertEqual(st["verified"], "sha256")
        self.assertEqual(self.c.get("/ux0:/data/t/f.bin"), self.blob())
        self.assertIsNone(self.c.get("/ux0:/data/t/f.bin.part"))

    def test_control_connection_drop_is_retried(self):
        self.c = console()
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        drops = {"n": 1}

        def f(ev, **kw):
            if ev == "cmd" and kw["cmd"] == "STOR" and drops["n"]:
                drops["n"] -= 1
                return "drop_ctrl"
        self.c.fault("ftp", f)
        st = a.upload(self.blob(50000), "/ux0:/data/t/g.bin")
        self.assertEqual(st["attempts"], 2)
        self.assertEqual(self.c.get("/ux0:/data/t/g.bin"), self.blob(50000))

    def test_enospc_keeps_the_previous_file(self):
        self.c = console(quota=100000)
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        self.c.put("/ux0:/data/t/f.bin", b"previous")
        with self.assertRaises(vwa.StorageFull):
            a.upload(self.blob(), "/ux0:/data/t/f.bin")
        self.assertEqual(self.c.get("/ux0:/data/t/f.bin"), b"previous")

    def test_failed_publish_keeps_the_previous_file(self):
        self.c = console()
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        self.c.put("/ux0:/data/t/f.bin", b"previous")
        self.c.fault("ftp", lambda ev, **kw: "fail" if ev == "rename" and kw["src"].endswith(".part") else None)
        with self.assertRaises(Exception):
            a.upload(self.blob(1000), "/ux0:/data/t/f.bin", attempts=2)
        self.assertEqual(self.c.get("/ux0:/data/t/f.bin"), b"previous")

    def test_download_resumes_and_verifies(self):
        self.c = console()
        a = agent(self.c)
        self.c.put("/ux0:/data/d.bin", self.blob())
        drops = {"n": 1}

        def f(ev, **kw):
            if ev == "data_out" and kw["at"] >= 120000 and drops["n"]:
                drops["n"] -= 1
                return "drop_data"
        self.c.fault("ftp", f)
        out = os.path.join(self.tmp, "d.bin")
        progress = []
        st = a.download("/ux0:/data/d.bin", out, progress=lambda n, total: progress.append((n, total)))
        self.assertTrue(all(0 <= n <= size for n, size in progress))
        self.assertEqual(progress[-1], (len(self.blob()),) * 2)
        self.assertEqual(st["moved"], a.io["ftp_in"])
        self.assertEqual(st["repeated_bytes"], 0)
        self.assertEqual(st["attempts"], 2)
        self.assertEqual(Path(out).read_bytes(), self.blob())
        self.assertFalse(os.path.exists(out + ".part"))

    def test_legacy_ftp_put_get(self):
        self.c = console("0.3.0", 1, 6)
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        self.c.put("/ux0:/data/t/f.bin", b"old")
        self.assertEqual(a.put(self.blob(70000), "/ux0:/data/t/f.bin"), len(self.blob(70000)))
        self.assertEqual(a.get("/ux0:/data/t/f.bin"), self.blob(70000))
        self.assertTrue(a.exists("/ux0:/data/t/f.bin"))
        self.assertIsNone(self.c.get("/ux0:/data/t/f.bin.vwaold"))

    def test_legacy_backup_is_never_silently_deleted(self):
        self.c = console("0.3.0", 1, 6)
        remote = "/ux0:/data/f"
        self.c.put(remote, b"final")
        self.c.put(remote + ".vwaold", b"previous")
        with self.assertRaisesRegex(vwa.AgentError, "recover existing"):
            agent(self.c).upload(b"new", remote)
        self.assertEqual(self.c.get(remote), b"final")
        self.assertEqual(self.c.get(remote + ".vwaold"), b"previous")
        self.assertIsNone(self.c.get(remote + ".part"))

    def test_legacy_rename_rejection_rolls_back_on_clean_connection(self):
        self.c = console("0.3.0", 1, 6)
        remote = "/ux0:/data/f"
        self.c.put(remote, b"previous")
        self.c.fault("ftp", lambda ev, **kw: "fail" if ev == "rename" and kw["src"] == remote + ".part" else None)
        with self.assertRaisesRegex(ftplib.error_perm, "550"):
            agent(self.c).upload(b"new", remote)
        self.assertEqual(self.c.get(remote), b"previous")
        self.assertIsNone(self.c.get(remote + ".vwaold"))
        logins = [kw for t, ev, kw in self.c.events if t == "ftp" and ev == "cmd" and kw["cmd"] == "USER"]
        self.assertEqual(len(logins), 2)

    def test_legacy_lost_first_rename_preserves_recovery_files(self):
        self.c = console("0.3.0", 1, 6)
        remote = "/ux0:/data/f"
        self.c.put(remote, b"previous")
        self.c.fault("ftp", lambda ev, **kw: "drop_ctrl" if ev == "renamed" and kw["src"] == remote else None)
        with self.assertRaisesRegex(vwa.AgentError, "recover .*vwaold"):
            agent(self.c).upload(b"new", remote, attempts=1)
        self.assertIsNone(self.c.get(remote))
        self.assertEqual(self.c.get(remote + ".vwaold"), b"previous")
        self.assertEqual(self.c.get(remote + ".part"), b"new")

    def test_legacy_lost_second_rename_reconciles_without_replay(self):
        self.c = console("0.3.0", 1, 6)
        remote = "/ux0:/data/f"
        self.c.put(remote, b"previous")
        self.c.fault("ftp", lambda ev, **kw: "drop_ctrl" if ev == "renamed" and kw["dst"] == remote else None)
        st = agent(self.c).upload(b"new", remote, attempts=1)
        self.assertTrue(st["reconciled"])
        self.assertEqual(st["moved"], 3)
        self.assertEqual(self.c.get(remote), b"new")
        self.assertEqual(self.c.get(remote + ".vwaold"), b"previous")
        self.assertEqual(sum(e[:2] == ("ftp", "rename") for e in self.c.events), 2)


class StagedFiles(unittest.TestCase):
    dest = "/ux0:/data/file"

    def setUp(self):
        self.c = console(ftp_stage=True)
        self.addCleanup(self.c.shutdown)
        self.a = agent(self.c)
        self.c.put(self.dest, b"old")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name) / "file"

    def commands(self, verb):
        return [e[2]["arg"] for e in self.c.events if e[:2] == ("ftp", "cmd") and e[2]["cmd"] == verb]

    def check_timings(self, st):
        timings = st["timings_s"]
        phases = ["payload", "verify", "publish", "confirm", "other"]
        self.assertEqual(set(timings), set(phases + ["total"]))
        self.assertTrue(all(timings[name] >= 0 for name in phases))
        self.assertAlmostEqual(sum(timings[name] for name in phases), timings["total"], places=8)
        self.assertGreater(timings["total"], 0)

    def test_timings_are_per_file_and_disjoint_across_retries(self):
        # The fake clock advances only on selected FTP commands and the retry backoff.
        ns = 0

        def advance(seconds):
            nonlocal ns
            ns += seconds * 10**9

        def clock_commands(ev, **kw):
            if ev != "cmd":
                return
            cmd, arg = kw["cmd"], kw["arg"]
            if cmd == "STOR":
                advance(2)
                if len(self.commands("STOR")) == 1:
                    return "drop_ctrl"
            elif cmd == "RETR":
                advance(3)
            elif cmd == "SITE" and arg.startswith("COMMIT "):
                advance(5)
            elif cmd == "SIZE":
                advance(7 if arg == self.dest else 11)
            elif cmd == "HASH":
                advance(13)

        self.c.fault("ftp", clock_commands)
        with mock.patch.object(vwa, "time", wraps=time) as clock, self.a.ftp_batch():
            clock.monotonic_ns.side_effect = lambda: ns
            clock.sleep.side_effect = advance
            up = self.a.upload(b"new", self.dest, attempts=2)
            down = self.a.download(self.dest, self.out)
        self.assertEqual(up["timings_s"], dict(payload=4, verify=33, publish=5, confirm=7, other=1, total=50))
        self.assertEqual(down["timings_s"], dict(payload=3, verify=0, publish=0, confirm=13, other=7, total=23))
        self.assertEqual(self.out.read_bytes(), b"new")

    def test_metadata_retries_only_brief_rename_windows(self):
        f = mock.MagicMock()
        f.__enter__.return_value = f
        busy = ftplib.error_temp("450 File busy")
        with mock.patch.object(self.a, "ftp", return_value=f), mock.patch.object(vwa.time, "sleep") as sleep:
            # A3: only a reply that says the file does not exist is absence (agent and VitaShell wording)
            f.size.side_effect = [busy, 3, ftplib.error_perm("550 No such file"),
                                  ftplib.error_perm("550 File does not exist."), ftplib.error_perm("550 Access denied")]
            self.assertTrue(self.a.exists(self.dest))
            self.assertFalse(self.a.exists(self.dest))
            self.assertFalse(self.a.exists(self.dest))
            with self.assertRaisesRegex(ftplib.error_perm, "Access denied"):
                self.a.exists(self.dest)
            with mock.patch.object(self.a, "remote_hash", side_effect=[busy, busy, "digest"]):
                self.assertEqual(self.a.file_hash(self.dest), "digest")
            self.assertEqual(sleep.call_count, 3)
            f.size.reset_mock()
            f.size.side_effect = busy
            with self.assertRaisesRegex(ftplib.error_temp, "450"):
                self.a.exists(self.dest)
            self.assertEqual(f.size.call_count, 3)
            f.size.side_effect = ftplib.error_temp("451 I/O failure")
            with self.assertRaisesRegex(ftplib.error_temp, "451"):
                self.a.exists(self.dest)
            self.assertEqual(f.size.call_count, 4)
            f.size.side_effect = ftplib.error_perm("501 Malformed path")
            with self.assertRaisesRegex(ftplib.error_perm, "501"):
                self.a.exists(self.dest)

    def test_list_preserves_spaced_names_and_fails_on_incomplete_rows(self):
        valid = ["-rw-rw-rw- 1 vita vita 4294967297 May 01 12:34  a b", "drwxrwxrwx 1 vita vita 0 Jan 2  2025 dir"]

        def listing(rows, status="226 Complete"):
            f = mock.MagicMock()
            f.__enter__.return_value = f
            def send_rows(cmd, cb):
                for row in rows:
                    cb(row)
                return status
            f.retrlines.side_effect = send_rows
            with mock.patch.object(self.a, "ftp", return_value=f):
                return self.a.ls("/ux0:/data")

        self.assertEqual(listing(valid), [dict(name=" a b", dir=False, size=4294967297),
                                          dict(name="dir", dir=True, size=0)])
        for line in ["truncated", valid[0], valid[0].replace("4294967297", "bad"), valid[0] + "/",
                     valid[0].replace("4294967297", str(1 << 64)), valid[0].replace("12:34", "25:99"),
                     valid[0].replace("rw-", "???")]:
            with self.subTest(line=line), self.assertRaises(ftplib.error_proto):
                listing(valid + [line] if line == valid[0] else [line])
        with self.assertRaises(ftplib.error_reply):
            listing(valid, "451 Incomplete")

    def test_batch_reuses_one_login_and_feat_per_worker_until_limit(self):
        with self.a.ftp_batch(max_files=2) as a:
            a.put(b"", self.dest)
            a.download(self.dest, self.out)
            a.put(b"data", self.dest)
            self.assertEqual(a.get(self.dest), b"data")
        self.assertEqual(self.out.read_bytes(), b"")
        self.assertEqual(len(self.commands("USER")), 2)
        self.assertEqual(len(self.commands("FEAT")), 2)
        self.a.get(self.dest)
        self.assertEqual(len(self.commands("USER")), 3)

    def test_batch_discards_session_after_failure_and_rechecks_features(self):
        with self.a.ftp_batch() as a:
            a.put(b"1", self.dest)
            with self.assertRaises(ftplib.error_perm):
                a.get(self.dest + ".missing")
            a.put(b"2", self.dest)
        self.assertEqual(len(self.commands("FEAT")), 2)
        self.assertEqual(len(self.commands("USER")), 2)
        self.assertEqual(self.c.get(self.dest), b"2")

    def test_dropped_feat_never_downgrades_verification(self):
        def drop(ev, **kw):
            if ev == "cmd" and kw["cmd"] == "FEAT" and len(self.commands("FEAT")) == 1:
                return "drop_ctrl"
        self.c.fault("ftp", drop)
        with self.a.ftp_batch():
            st = self.a.upload(b"data", self.dest, attempts=2)
        self.assertEqual(st["verified"], "sha256")
        self.assertEqual(len(self.commands("FEAT")), 2)
        self.assertEqual(len(self.commands("STOR")), 1)
        self.assertTrue(self.commands("SITE")[-1].startswith("COMMIT "))

    def test_staged_resume_after_multiple_drops(self):
        data = bytes(range(256)) * 2048
        positions, cuts = [], [65536, 131072]

        def drop(ev, **kw):
            if ev == "data_in" and cuts and kw["at"] >= cuts[0]:
                cuts.pop(0)
                return "drop_data"
        self.c.fault("ftp", drop)
        with self.a.ftp_batch():
            st = self.a.upload(data, self.dest, attempts=3, progress=lambda pos, size: positions.append(pos))
        self.assertEqual(st["attempts"], 3)
        self.check_timings(st)
        self.assertGreaterEqual(st["timings_s"]["other"], 2.9)
        self.assertGreaterEqual(st["resumed_from"], 131072)
        self.assertEqual(max(positions), len(data))
        self.assertEqual(positions[-1], len(data))
        self.assertEqual(len(set(self.commands("STOR"))), 1)
        self.assertEqual(len(self.commands("FEAT")), 3)
        self.assertEqual(self.c.get(self.dest), data)

    def test_partial_block_retry_excludes_prefix_saved_before_this_call(self):
        data = b"a" * 24576
        digest = hashlib.sha256(data).hexdigest()
        with self.a.ftp() as f:
            part = f.sendcmd(f"SITE STAGE {digest[:24]} {self.dest}")[4:]
            self.c.put(part, data[:8192])
            f.sendcmd("SITE UNSTAGE")

        def drop(ev, **kw):
            if ev == "data_in" and kw["at"] >= 16384 and len(self.commands("STOR")) == 1:
                return "drop_data"
        self.c.fault("ftp", drop)
        st = self.a.upload(data, self.dest, attempts=2)
        self.assertEqual(self.commands("REST"), ["8192", "16384"])
        self.assertEqual(st["moved"], 16384 + 8192)
        self.assertEqual(st["repeated_bytes"], 8192)
        self.assertEqual(self.c.get(self.dest), data)

    def test_staged_names_and_single_verified_publish(self):
        prefix = "/ux0:/data/"
        for dest in [prefix + "é two words", prefix + "x" * (246 - len(prefix))]:
            self.c.put(dest + ".part", b"unrelated")
            self.c.put(dest + ".vwaold", b"unrelated")
            st = self.a.upload(b"new", dest)
            self.assertEqual(st["verified"], "sha256")
            self.assertEqual(self.c.get(dest), b"new")
            self.assertEqual(self.c.get(dest + ".part"), b"unrelated")
            self.assertEqual(self.c.get(dest + ".vwaold"), b"unrelated")
        self.assertEqual(self.commands("HASH"), [])
        self.assertEqual(sum(cmd.startswith("COMMIT ") for cmd in self.commands("SITE")), 2)
        self.assertFalse(any("/.vwa-" in name for name in self.c.fs.files))

    def test_legacy_publish_preflights_encoded_line_before_stor(self):
        self.c.ftp_stage = False
        prefix = "/ux0:/data/é"
        good = prefix + "x" * (245 - len(prefix.encode()))
        self.a.put(b"good", good)
        self.assertEqual(self.c.get(good), b"good")
        for dest in (good + "x", prefix + " a"):
            with self.assertRaisesRegex(vwa.AgentError, "SITE PUBLISH"):
                self.a.put(b"bad", dest)
            self.assertIsNone(self.c.get(dest + ".part"))
        self.assertEqual(len(self.commands("STOR")), 1)

    def test_overlong_names_fail_before_transfer(self):
        for dest in ("/ux0:/" + "é" * 253, "/ux0:/" + "d" * 471 + "/x"):
            with self.assertRaises(vwa.AgentError):
                self.a.put(b"bad", dest)
        self.assertEqual(self.commands("STOR"), [])

    def test_corrupt_stage_keeps_previous_copy(self):
        def corrupt(ev, **kw):
            if ev == "cmd" and kw["arg"].startswith("COMMIT "):
                self.c.put(self.commands("STOR")[-1], b"bad")
        self.c.fault("ftp", corrupt)
        with self.assertRaisesRegex(vwa.AgentError, "SHA-256 differs"):
            self.a.upload(b"new", self.dest, attempts=1)
        self.assertEqual(self.c.get(self.dest), b"old")
        self.assertIsNone(self.c.get(self.commands("STOR")[-1]))

    def test_lost_publish_reply_is_reconciled_even_on_last_attempt(self):
        self.c.fault("ftp", lambda ev, **kw: "drop_ctrl" if ev == "published" else None)
        for staged in (True, False):
            self.c.ftp_stage = staged
            self.c.events.clear()
            st = self.a.upload(b"payload", self.dest, attempts=1)
            self.assertTrue(st["reconciled"])
            self.check_timings(st)
            self.assertGreater(st["timings_s"]["publish"], 0)
            self.assertGreater(st["timings_s"]["confirm"], 0)
            self.assertEqual(st["repeated_bytes"], 0)
            self.assertEqual(st["moved"], len(b"payload"))
            self.assertEqual(len(self.commands("STOR")), 1)
            self.assertEqual(self.commands("HASH")[-1], self.dest)
            self.assertEqual(self.c.get(self.dest), b"payload")

    def test_reconcile_checks_digest_before_retrying_equal_size_data(self):
        def drop(ev, **kw):
            if ev == "published" and len(self.commands("STOR")) == 1:
                self.c.put(self.dest, b"bad")
                return "drop_ctrl"
        self.c.fault("ftp", drop)
        st = self.a.upload(b"new", self.dest, attempts=2)
        self.assertEqual(st["moved"], 6)
        self.assertEqual(self.c.get(self.dest), b"new")

    def test_simultaneous_writers_and_independent_destinations(self):
        entered, release = threading.Event(), threading.Event()

        def block(ev, **kw):
            if ev == "data_in" and not entered.is_set():
                entered.set()
                release.wait(5)
        self.c.fault("ftp", block)
        with ThreadPoolExecutor(1) as pool:
            first = pool.submit(self.a.upload, b"new", self.dest)
            try:
                self.assertTrue(entered.wait(3))
                with self.assertRaisesRegex(vwa.AgentError, "already active"):
                    self.a.clone().put(b"other", "/ux0:/data/./FILE")
                self.assertEqual(self.a.clone().get(self.dest), b"old")
                self.a.clone().put(b"independent", self.dest + "2")
            finally:
                release.set()
            first.result()
        self.assertEqual(self.c.get(self.dest), b"new")
        self.assertEqual(self.c.get(self.dest + "2"), b"independent")

    def test_busy_remote_reservation_stops_before_stor(self):
        with self.a.ftp() as f:
            f.sendcmd(f"SITE STAGE {'a' * 24} {self.dest}")
            with self.assertRaisesRegex(vwa.AgentError, "450"):
                self.a.clone().upload(b"new", self.dest, attempts=1)
            self.assertEqual(self.commands("STOR"), [])
            f.sendcmd("SITE UNSTAGE")
        self.a.put(b"new", self.dest)
        self.assertEqual(self.c.get(self.dest), b"new")

    def test_simultaneous_downloads_cannot_share_a_destination(self):
        other = self.dest + "2"
        self.c.put(other, b"other")
        self.out.write_bytes(b"original")
        self.out.with_suffix(".part").write_bytes(b"unrelated")

        def progress(pos, size):
            with self.assertRaisesRegex(vwa.AgentError, "already active"):
                self.a.clone().download(other, self.out)
            self.assertEqual(self.out.read_bytes(), b"original")
        self.a.download(self.dest, self.out, progress=progress)
        self.assertEqual(self.out.read_bytes(), b"old")
        self.assertEqual(self.out.with_suffix(".part").read_bytes(), b"unrelated")
        self.assertFalse(list(self.out.parent.glob(".vwa-*.part")))

    def test_verification_timeout_scales_and_is_restored_on_error(self):
        with self.a.ftp() as f:
            original = f.sock.gettimeout()

            def check(cmd):
                self.assertGreater(f.sock.gettimeout(), original + 100)
                raise TimeoutError("test timeout")
            with mock.patch.object(f, "sendcmd", side_effect=check), self.assertRaises(TimeoutError):
                self.a.remote_hash(f, self.dest, size=1 << 30)
            self.assertEqual(f.sock.gettimeout(), original)

    def test_hash_requires_requested_range_including_zero_byte_file(self):
        with self.a.ftp() as f:
            self.assertEqual(self.a.remote_hash(f, self.dest, 1, 2), hashlib.sha256(b"ld").hexdigest())
            bad = "213 SHA-256 0-1 " + hashlib.sha256(b"").hexdigest()
            with mock.patch.object(f, "sendcmd", return_value=bad):
                with self.assertRaisesRegex(vwa.AgentError, "HASH range"):
                    self.a.remote_hash(f, self.dest, size=0)
                with self.assertRaisesRegex(vwa.AgentError, "HASH range"):
                    self.a.remote_hash(f, self.dest, 1, 1)

    def test_cancelled_transfer_discards_session_and_keeps_final_copy(self):
        def cancel(pos, size):
            raise RuntimeError("cancel")
        with self.a.ftp_batch():
            with self.assertRaisesRegex(RuntimeError, "cancel"):
                self.a.upload(b"new data", self.dest, progress=cancel)
            self.assertEqual(self.c.get(self.dest), b"old")
            self.assertFalse(any(s.startswith("COMMIT ") for s in self.commands("SITE")))
            self.a.put(b"new data", self.dest)
        self.assertEqual(self.c.get(self.dest), b"new data")
        self.assertGreaterEqual(len(self.commands("FEAT")), 2)


class Jobs(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        self.c.shutdown()

    def spec(self):
        src = os.path.join(self.tmp, "in.bin")
        open(src, "wb").write(b"payload" * 1000)
        return {"name": "t", "steps": [
            {"op": "upload", "src": src, "dst": "/ux0:/data/t/in.bin"},
            {"op": "launch", "titleid": "ABCD12345", "timeout": 2},
            {"op": "wait_file", "path": "/ux0:/data/t/done", "timeout": 5, "poll": 0.2},
            {"op": "collect", "src": "/ux0:/data/t/done", "dst": os.path.join(self.tmp, "done")}]}

    def test_job_runs_and_resumes_after_unknown_launch(self):
        self.c = console("0.3.0", 1, 6)       # no request ids: a lost launch reply is unknown
        a = agent(self.c)
        a.mkdir("/ux0:/data/t")
        jp = os.path.join(self.tmp, "j.json")
        self.c.fault("drop_reply", {"launch": 1})
        with self.assertRaises(vwa.JobError):
            vwa.Job(a, self.spec(), jp, out=lambda s: None).run()
        self.assertEqual(json.load(open(jp))["steps"][1]["status"], "unknown")
        threading.Timer(0.5, lambda: self.c.put("/ux0:/data/t/done", b"ok")).start()
        j = vwa.Job(a, self.spec(), jp, out=lambda s: None).run()
        self.assertEqual([s["status"] for s in j["steps"]], ["done"] * 4)
        self.assertEqual(count(self.c, "launch"), 1)          # confirmed from the running list, not re-sent
        self.assertEqual(open(os.path.join(self.tmp, "done"), "rb").read(), b"ok")

    def test_job_scope_is_bounded(self):
        self.c = console()
        for bad in ({"steps": [{"op": "shell", "cmd": "x"}]},
                    {"steps": [{"op": "upload", "src": "a", "dst": "/ur0:/tai/config.txt"}]},
                    {"steps": [{"op": "upload", "src": "a", "dst": "/ux0:/data/vwagent/auth/keys.txt"}]},
                    {"steps": []}):
            with self.assertRaises(vwa.JobError):
                vwa.validate_job(bad)


class Misc(unittest.TestCase):
    def test_read_only_classification(self):
        for l in ("state", "fbdiag", "screen hold 60", "keepawake", "own status", "update", "capture 0 0 1 1", "req a.1"):
            self.assertTrue(vwa.is_read_only(l), l)
        for l in ("press cross", "launch X", "keepawake 1", "own acquire x", "update commit", "screen on", "reboot"):
            self.assertFalse(vwa.is_read_only(l), l)

    def test_mac_matches_the_agent_format(self):
        # same construction as plugin/auth.c mac_of: HMAC-SHA256(secret, "vwa1|ctx|snonce|cnonce|id")
        import hmac
        sec = bytes(range(32))
        self.assertEqual(vwa.mac(sec, "vwa1", "cmd", "s", "c", "k"),
                         hmac.new(sec, b"vwa1|cmd|s|c|k", hashlib.sha256).hexdigest())


class BootSettle(unittest.TestCase):
    """Post-boot settle (2026-12-11: unlocks at ~75 s uptime hung the console) and the message box the
    agent's own reboot leaves behind the lock screen."""

    def agent(self, uptime_ms, boot="b" * 16):
        a = vwa.Agent(host="127.0.0.1", key=False)
        a.state = mock.Mock(return_value={"uptime_ms": uptime_ms, "boot_id": boot})
        a.close_conn = mock.Mock()
        return a

    def test_settle_sleeps_until_the_settle_uptime(self):
        a = self.agent(70_000)
        with mock.patch.object(vwa, "BOOT_SETTLE_S", 150), mock.patch.object(vwa.time, "sleep") as sleep:
            self.assertEqual(a.settle(), "b" * 16)
        sleep.assert_called_once_with(80.0)

    def test_settle_does_not_wait_once_settled(self):
        a = self.agent(200_000)
        with mock.patch.object(vwa, "BOOT_SETTLE_S", 150), mock.patch.object(vwa.time, "sleep") as sleep:
            a.settle()
        sleep.assert_not_called()

    def unlock(self, rebooted_boot):
        a = self.agent(500_000)
        a.state.return_value = dict(a.state.return_value, apps=[], apps_ret=0)   # A6: home screen positively
        a.rebooted_boot = rebooted_boot
        a.raw = mock.Mock(return_value="OK")
        a.lock_screen_showing = mock.Mock(side_effect=[True, False])
        a.swipe = mock.Mock()
        a.probe = mock.Mock(return_value=2)
        a.system_dialog = mock.Mock(return_value=True)
        a.screenshot_png = mock.Mock()
        a.dismiss_dialog = mock.Mock(return_value=True)
        with mock.patch.object(vwa.time, "sleep"), contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertTrue(a.unlock())
        return a, err.getvalue()

    def test_own_reboot_message_box_is_recorded_and_dismissed(self):
        a, err = self.unlock("b" * 16)
        a.screenshot_png.assert_called_once()
        a.dismiss_dialog.assert_called_once()
        self.assertIn("left by this client's reboot", err)

    def test_a_peel_is_followed_by_a_quiet_period(self):
        a = self.agent(500_000)
        a.rebooted_boot = None
        a.raw = mock.Mock(return_value="OK")
        a.lock_screen_showing = mock.Mock(side_effect=[True, False])
        a.swipe = mock.Mock()
        a.probe = mock.Mock(return_value=2)
        a.system_dialog = mock.Mock(return_value=False)
        with mock.patch.object(vwa, "POST_PEEL_QUIET_S", 20), mock.patch.object(vwa.time, "sleep") as sleep:
            self.assertTrue(a.unlock())
        self.assertEqual(sleep.call_args_list[-1], mock.call(20))
        a.close_conn.assert_called()

    def test_other_message_boxes_are_only_reported(self):
        a, err = self.unlock(None)
        a.dismiss_dialog.assert_not_called()
        self.assertIn("message box is showing", err)

    # A6 (audit 2026-12-14): never dismiss an unidentified box. The reboot box is identified by this client's
    # own reboot, only once per reboot, and only with no app running, suspended or crashed behind it.
    def test_reboot_permission_is_used_once(self):
        a, _ = self.unlock("b" * 16)
        self.assertIsNone(a.rebooted_boot)
        a.lock_screen_showing = mock.Mock(side_effect=[True, False])
        a.dismiss_dialog.reset_mock()
        with mock.patch.object(vwa.time, "sleep"), contextlib.redirect_stderr(io.StringIO()):
            a.unlock()
        a.dismiss_dialog.assert_not_called()

    def test_box_over_an_app_is_not_dismissed_even_after_own_reboot(self):
        for extra in ({"apps": [{"titleid": "VITASHELL"}]}, {"foreground_state": "crashed", "foreground": "X"},
                      {"foreground_state": "suspended", "foreground": "X"}, {"apps_ret": -1}):
            with self.subTest(extra=extra):
                a = self.agent(500_000)
                a.state = mock.Mock(return_value=dict({"uptime_ms": 500_000, "boot_id": "b" * 16, "apps": []}, **extra))
                a.rebooted_boot = "b" * 16
                a.raw = mock.Mock(return_value="OK")
                a.lock_screen_showing = mock.Mock(side_effect=[True, False])
                a.swipe = mock.Mock(); a.probe = mock.Mock(return_value=2)
                a.system_dialog = mock.Mock(return_value=True)
                a.screenshot_png = mock.Mock(); a.dismiss_dialog = mock.Mock(return_value=True)
                with mock.patch.object(vwa.time, "sleep"), contextlib.redirect_stderr(io.StringIO()) as err:
                    a.unlock()
                a.dismiss_dialog.assert_not_called()
                self.assertIn("message box is showing", err.getvalue())


class CommandLog(unittest.TestCase):
    def test_lines_are_appended_as_metadata_only(self):
        # Replaces test_lines_are_appended_and_credentials_redacted, which required the raw command text
        # (" h > state") and first-token redaction; A4 (audit 2026-12-14) removes raw text from the log entirely.
        with tempfile.TemporaryDirectory() as d, mock.patch.object(vwa, "CMDLOG_DIR", d):
            vwa.cmdlog("h", ">", "state")
            vwa.cmdlog("h", ">", "auth k1 deadbeef")
            vwa.cmdlog("h", "ftp>", "PASS vwa1:secret")
            vwa.cmdlog("h", ">", "@0a1b.3 pair k2 all deadbeef")
            vwa.cmdlog("h", "<", op="pair", result="OK {\"secret\": \"deadbeef\"}", bytes=90)
            text = "".join(open(os.path.join(d, n), encoding="utf-8").read() for n in os.listdir(d))
        lines = text.splitlines()
        self.assertEqual(len(lines), 5)
        self.assertTrue(lines[0].endswith(" h > op=state"), lines[0])
        self.assertTrue(lines[1].endswith(" h > op=auth"), lines[1])
        self.assertTrue(lines[2].endswith(" h ftp> op=PASS"), lines[2])
        self.assertTrue(lines[3].endswith(" h > op=pair rid=0a1b.3"), lines[3])
        self.assertTrue(lines[4].endswith(" h < op=pair result=other bytes=90"), lines[4])
        for secret in ("deadbeef", "secret", "k1", "k2", "vwa1"):
            self.assertNotIn(secret, text)

    def test_loopback_test_servers_are_not_logged(self):
        with tempfile.TemporaryDirectory() as d, mock.patch.object(vwa, "CMDLOG_DIR", d):
            vwa.cmdlog("127.0.0.1", ">", "state")
            self.assertEqual(os.listdir(d), [])



# ---------- audit 2026-12-14 W2 regressions (A3, A4, A5) ----------
def once(pred, action):
    left = [1]

    def f(ev, **kw):
        if left[0] and pred(ev, kw):
            left[0] = 0
            return action
    return f


def ftp_cmds(c, name):
    return [e[2]["arg"] for e in c.events if e[:2] == ("ftp", "cmd") and e[2]["cmd"] == name]


class ReplyPolicy(unittest.TestCase):
    """A3: one FTP reply policy for every client; lost replies are reconciled, never re-sent blindly."""

    def setUp(self):
        self.c = console()
        self.addCleanup(self.c.shutdown)

    def test_vitashell_226_delete_is_success(self):
        a = agent(self.c)
        a.ftp_port, a.proto = self.c.vs_port, 1
        self.c.put("/ux0:/data/x.bin", b"1")
        a.rm("/ux0:/data/x.bin")
        self.assertIsNone(self.c.get("/ux0:/data/x.bin"))

    def test_lost_delete_reply_is_reconciled_not_resent(self):
        a = agent(self.c)
        self.c.put("/ux0:/data/x.bin", b"1")
        self.c.fault("ftp", once(lambda ev, kw: ev == "deleted", "drop_ctrl"))
        a.rm("/ux0:/data/x.bin")
        self.assertIsNone(self.c.get("/ux0:/data/x.bin"))
        self.assertEqual(len(ftp_cmds(self.c, "DELE")), 1)

    def test_denied_delete_is_neither_success_nor_missing(self):
        a = agent(self.c)
        self.c.put("/ux0:/data/x.bin", b"1")
        self.c.fault("ftp", lambda ev, **kw: "deny" if ev == "dele" else None)
        with self.assertRaises(ftplib.error_perm):
            a.rm("/ux0:/data/x.bin")
        self.assertEqual(self.c.get("/ux0:/data/x.bin"), b"1")


class LegacyVerification(unittest.TestCase):
    """A3: servers without HASH are verified by streamed readback before the rollback copy goes."""
    remote = "/ux0:/data/f.bin"
    new = b"new content of the same size!!"

    def setUp(self):
        self.c = console("0.3.0", 1, 6)
        self.addCleanup(self.c.shutdown)
        self.c.put(self.remote, b"previous")

    def flip(self, path):
        buf = self.c.fs.files[path]
        buf[3] ^= 1

    def test_equal_size_final_corruption_keeps_the_rollback(self):
        def f(ev, **kw):
            if ev == "renamed" and kw["dst"] == self.remote:
                self.flip(self.remote)
        self.c.fault("ftp", f)
        with self.assertRaises(vwa.AgentError) as cm:
            agent(self.c).upload(self.new, self.remote, attempts=1)
        self.assertIn(self.remote + ".vwaold", str(cm.exception))
        self.assertEqual(self.c.get(self.remote + ".vwaold"), b"previous")

    def test_equal_size_staged_corruption_is_never_published(self):
        part = self.remote + ".part"
        hit = [1]

        def f(ev, **kw):
            if hit[0] and ev == "cmd" and kw["cmd"] == "SIZE" and kw["arg"] == part:
                hit[0] = 0
                self.flip(part)
        self.c.fault("ftp", f)
        st = agent(self.c).upload(self.new, self.remote)
        self.assertEqual(self.c.get(self.remote), self.new)
        self.assertEqual(st["verified"], "sha256-readback")
        self.assertIsNone(self.c.get(self.remote + ".vwaold"))

    def test_clean_legacy_upload_is_verified_by_readback(self):
        st = agent(self.c).upload(self.new, self.remote)
        self.assertEqual((st["verified"], self.c.get(self.remote)), ("sha256-readback", self.new))
        self.assertIsNone(self.c.get(self.remote + ".vwaold"))


MARK = "zqmarkerq"
MARK_HEX = MARK.encode().hex()


class MetadataLog(unittest.TestCase):
    """A4: persisted logs carry metadata only; synthetic markers in both directions never reach them."""

    def logged(self, d):
        return "".join(open(os.path.join(d, n), encoding="utf-8").read() for n in sorted(os.listdir(d)))

    def assert_clean(self, *texts):
        for t in texts:
            for m in (MARK, MARK.upper(), MARK_HEX):
                self.assertNotIn(m, t)

    def test_no_marker_reaches_the_command_log(self):
        c = console()
        self.addCleanup(c.shutdown)
        c.fault("pair_secret", (MARK_HEX * 8)[:64])
        orig = vwa.cmdlog
        printed = io.StringIO()
        with tempfile.TemporaryDirectory() as d, mock.patch.object(vwa, "CMDLOG_DIR", d), \
                mock.patch.object(vwa, "cmdlog", lambda host, *a, **kw: orig("console-under-test", *a, **kw)), \
                contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            a = agent(c)
            a.raw(f"log {MARK} wrapped request")                     # carries @<id>
            ok, txt = a.call(f"{MARK}cmd arg")                        # ERR reply echoes the marker
            self.assertFalse(ok)
            j = json.loads(a.raw(f"pair {MARK}id observe"))          # pairing reply carries a secret
            self.assertIn(MARK_HEX, j["secret"])
            c.fault("drop_reply", {"log": 1})
            a.raw(f"log {MARK} lost reply")                          # resolved through req
            a.mkdir(f"/ux0:/data/{MARK}")
            a.upload(b"payload", f"/ux0:/data/{MARK}/{MARK}.bin")
            with self.assertRaises(ftplib.error_perm):
                a.get(f"/ux0:/data/{MARK}-missing")
            a.close_conn()
            c.fault("close_mid_payload", 10)
            with contextlib.suppress(vwa.AgentError):
                a.screenshot()
            text = self.logged(d)
        self.assert_clean(text, printed.getvalue())
        self.assertRegex(text, r" > op=log rid=\w+\.\d+")           # metadata is still there
        self.assertRegex(text, r" < op=pair .*result=OK")
        self.assertRegex(text, r" ftp> op=STOR")

    def test_job_journal_and_output_keep_no_reply_text(self):
        c = console()
        self.addCleanup(c.shutdown)
        other = agent(c)
        other.own_acquire(f"{MARK}holder", 30)                        # the refusal names this holder
        with tempfile.TemporaryDirectory() as d:
            jp = os.path.join(d, "j.json")
            out = []
            with self.assertRaises(vwa.JobError):
                vwa.Job(agent(c), {"steps": [{"op": "launch", "titleid": "ABCD12345", "timeout": 1}]}, jp,
                        out=out.append).run()
            journal = open(jp).read()
        self.assert_clean(journal, "\n".join(out))
        st = json.loads(journal)["steps"][0]
        self.assertEqual((st["status"], st["error"]), ("failed", "AgentError E_OWNED"))


class JobOutcomes(unittest.TestCase):
    """A5: an accepted launch/close is never recorded as failed nor dispatched again."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.c = console()
        self.addCleanup(self.c.shutdown)
        self.jp = os.path.join(self.tmp, "j.json")
        self.spec = {"steps": [{"op": "launch", "titleid": "ABCD12345", "timeout": 1}]}

    def job(self, **kw):
        return vwa.Job(agent(self.c), self.spec, self.jp, out=lambda s: None, **kw)

    def status(self):
        return json.load(open(self.jp))["steps"][0]["status"]

    def test_accepted_launch_without_completion_is_not_failed_or_resent(self):
        self.c.fault("launch_noop")
        with self.assertRaises(vwa.JobError):
            self.job().run()
        self.assertEqual(self.status(), "accepted")
        with self.assertRaises(vwa.JobError):
            self.job(retry_unknown=True).run()                     # not even when unknown steps may be re-sent
        self.assertEqual(count(self.c, "launch"), 1)
        self.c.apps.append("ABCD12345")                            # positive evidence appears
        j = self.job().run()
        self.assertEqual(j["steps"][0]["status"], "done")
        self.assertEqual(count(self.c, "launch"), 1)

    def test_lost_observation_after_acceptance_is_not_failed(self):
        with mock.patch.object(vwa.Agent, "running", side_effect=ConnectionResetError("observation lost")):
            with self.assertRaises(vwa.JobError):
                self.job().run()
        self.assertEqual(self.status(), "accepted")
        self.assertEqual(count(self.c, "launch"), 1)

    def test_resume_without_enumeration_does_not_resolve(self):
        self.c.fault("launch_noop")
        with self.assertRaises(vwa.JobError):
            self.job().run()
        self.c.apps.append("ABCD12345")
        self.c.fault("apps_ret", -2147352567)                      # AppMgr failed: no positive evidence
        with self.assertRaises(vwa.JobError):
            self.job().run()
        self.assertEqual((self.status(), count(self.c, "launch")), ("accepted", 1))

    def test_rejected_launch_is_failed_and_may_be_sent_again(self):
        other = agent(self.c)
        other.own_acquire("someone", 30)
        with self.assertRaises(vwa.JobError):
            self.job().run()
        self.assertEqual(self.status(), "failed")
        other.own_release()
        self.assertEqual(self.job().run()["steps"][0]["status"], "done")

    def test_close_checks_enumeration_before_any_input(self):
        a = agent(self.c)
        a.launch("ABCD12345", wait=2)
        self.c.crash_app("ABCD12345")
        self.c.fault("apps_ret", -2147352567)
        with self.assertRaises(vwa.AgentError):
            a.close("ABCD12345", wait=1)
        self.assertEqual((count(self.c, "touch"), count(self.c, "close")), (0, 0))


if __name__ == "__main__":
    unittest.main()
