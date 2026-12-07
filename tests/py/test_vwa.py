"""vwa.py against the mock console: outcomes of lost replies, ownership, captures, completion checks,
streamed and resumable transfers, jobs. Run: python -m unittest discover -s tests/py -v"""
import hashlib, json, os, sys, tempfile, threading, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "host"))
import mock_console as mc  # noqa: E402
import vwa  # noqa: E402

vwa.BOOT_QUIET_S = 0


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
        st = a.upload(self.blob(), "/ux0:/data/t/f.bin")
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
        st = a.download("/ux0:/data/d.bin", out)
        self.assertEqual(st["attempts"], 2)
        self.assertEqual(open(out, "rb").read(), self.blob())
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


if __name__ == "__main__":
    unittest.main()
