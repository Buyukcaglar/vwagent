"""A simulated PS Vita running vwagent, for host tests of vwa.py and install.py (no hardware).

It models what the host code depends on, not the console itself:
  - a file system shared by the agent's FTP server (1338 protocol) and a VitaShell-like FTP server (1337),
    with a byte quota (ENOSPC -> 452) and fault hooks on every FTP event;
  - boots: the effective taiHEN config, the A/B loader (the real decision code, via host/vwaldr.py, which the
    C vectors pin to common/ldrrec.h), the plugin found at ur0:tai/vwagent.suprx and the kernel module it needs;
  - the agent's command protocol for 0.3.0 (protocol 1) and 0.4.0 (protocol 2: hello, request ids + "req",
    ownership, update stage/commit/rollback, capture with ROI + END trailer, auth) with fault hooks (drop a
    reply, delay, close mid-payload).
"Binaries" are small text files: VWAFAKE <kind> key=value ... (see fake_pair()).
"""
import contextlib, hashlib, hmac, io, json, os, secrets, socket, sys, threading, time, zlib

os.environ["VWA_CMDLOG_DIR"] = "off"   # tests never write the real command log
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "host"))
import vwaldr  # noqa: E402

LDR_DIR = "/ur0:/tai/vwagent"
FIX_K, FIX_U = "/ur0:/tai/vwagent.skprx", "/ur0:/tai/vwagent.suprx"


def fake_bin(kind, **kv):
    head = f"VWAFAKE {kind} " + " ".join(f"{k}={v}" for k, v in sorted(kv.items())) + "\n"
    return head.encode() + hashlib.sha256(head.encode()).digest() * 64     # ~2 KiB


def parse_bin(b):
    if not b or not b.startswith(b"VWAFAKE "):
        return None
    head = b.split(b"\n", 1)[0].decode().split()
    d = {"kind": head[1]}
    for p in head[2:]:
        k, _, v = p.partition("=")
        d[k] = v
    if b != fake_bin(d["kind"], **{k: v for k, v in d.items() if k != "kind"}):
        return None     # damaged
    return d


def fake_pair(version, build, api, proto, **extra):
    k = fake_bin("kernel", api=api, build=build, **{k: v for k, v in extra.items() if k.startswith("k_")})
    u = fake_bin("plugin", version=version, build=build, api=api, proto=proto,
                 **{k: v for k, v in extra.items() if not k.startswith("k_")})
    return k, u


LOADER = fake_bin("loader", v=1)


def write_out_dir(d, version="0.4.0", build="testbuild", api=7, dirty=False, **extra):
    """An out/ directory like build.sh writes, with fake binaries."""
    os.makedirs(d, exist_ok=True)
    k, u = fake_pair(version, build, api, 2, **extra)
    files = {}
    for n, b in (("vwagent.skprx", k), ("vwagent.suprx", u), ("vwagent_ldr.skprx", LOADER)):
        with open(os.path.join(d, n), "wb") as f:
            f.write(b)
        files[n] = {"size": len(b), "sha256": hashlib.sha256(b).hexdigest(), "crc32": "%08x" % (zlib.crc32(b) & 0xFFFFFFFF)}
    m = {"agent": "vwagent", "version": version, "kernel_api": api, "build_id": build, "source_commit": "test",
         "dirty": dirty, "files": files}
    with open(os.path.join(d, "build-manifest.json"), "w") as f:
        json.dump(m, f)
    return m


class PowerLoss(Exception):
    pass


class FS:
    def __init__(self, quota=64 << 20):
        self.files, self.dirs, self.quota = {}, {"/ux0:", "/ur0:"}, quota
        self.lock = threading.RLock()

    @staticmethod
    def norm(p):
        parts = []
        for x in p.split("/"):
            if x in ("", "."):
                continue
            if x == "..":
                if parts:
                    parts.pop()
                continue
            parts.append(x)
        return "/" + "/".join(parts)

    def used(self):
        return sum(len(v) for v in self.files.values())

    def parent_ok(self, p):
        return os.path.dirname(p) in self.dirs

    def mkdirs(self, p):
        p = self.norm(p)
        while p not in ("/", ""):
            self.dirs.add(p)
            p = os.path.dirname(p)


class Agent04State:
    def __init__(self):
        self.boot_id = secrets.token_hex(8)
        self.rt = {}        # (nonce, seq) -> [hash, state, reply]
        self.clients = {}   # nonce -> high seq
        self.owner = None   # [token, holder, until]
        self.anon = 7
        self.keys = {}      # id -> (scopes, secret)


class Console:
    def __init__(self, quota=64 << 20, ftp_stage=False):
        self.fs = FS(quota)
        self.ftp_stage, self.ftp_writers = ftp_stage, set()
        self.lock = threading.RLock()
        self.up = False
        self.agent = None           # dict: version, build, proto, api, kernel_ok, healthy_at
        self.loader = None          # loader info dict (0.4.0 hello format) or None
        self.boot_log = []
        self.faults = {}            # see fault()
        self.events = []
        self.ran = []               # commands actually executed (after deduplication)
        self.st = None
        self.lock_screen = False
        self.fg = "main"
        self.crashed = None   # title of a crashed app whose crash dialog is up (crash_app())
        self.suspended = []   # titles the system auto-suspended (suspend_app())
        self.apps = []
        self.health_delay = 0.0
        self.boot_count = 0
        self.servers = []
        self.cmd_port = self._serve(self._cmd_session)
        self.ftp_port = self._serve(lambda c: FtpSession(self, c, agent=True).run())
        self.vs_port = self._serve(lambda c: FtpSession(self, c, agent=False).run())   # VitaShell 1337

    # ---- setup helpers ----
    def put(self, path, data):
        with self.fs.lock:
            self.fs.mkdirs(os.path.dirname(path))
            self.fs.files[FS.norm(path)] = bytearray(data)

    def get(self, path):
        b = self.fs.files.get(FS.norm(path))
        return None if b is None else bytes(b)

    def install_legacy(self, k, u, config_at="/ur0:/tai/config.txt", nl="\n", extra_lines=()):
        cfg = nl.join(["# taiHEN config", "*KERNEL", "ur0:tai/vwagent.skprx", *extra_lines, "*main",
                       "ur0:tai/vwagent.suprx", "*NPXS10015", "ur0:tai/henkaku.suprx", ""])
        self.put(config_at, cfg.encode())
        self.put(FIX_K, k)
        self.put(FIX_U, u)

    def fault(self, name, value=True):
        """Faults: drop_reply={cmd: n}, close_mid_payload=int, ftp=callable(event, **kw) returning None or
        'drop_data' / 'drop_ctrl' / 'power_loss', plugin_crash=bool."""
        self.faults[name] = value

    # ---- power ----
    def power_cycle(self, delay=0.0):
        with self.lock:
            self.up = False
            self.agent = None
        time.sleep(delay)
        self.boot()

    def boot(self):
        with self.lock, self.fs.lock:
            self.boot_count += 1
            self.boot_time = time.monotonic()
            self.loader, self.agent = None, None
            cfg_path = "/ux0:/tai/config.txt" if self.get("/ux0:/tai/config.txt") is not None else "/ur0:/tai/config.txt"
            cfg = (self.get(cfg_path) or b"").decode()
            sec, kern, main = None, [], []
            for l in cfg.splitlines():
                s = l.strip()
                if s.startswith("*"):
                    sec = s.lower()
                elif s and not s.startswith("#"):
                    (kern if sec == "*kernel" else main if sec == "*main" else []).append(s)
            kmod = None
            if "ur0:tai/vwagent.skprx" in kern:
                k = parse_bin(self.get(FIX_K))
                if k and k["kind"] == "loader":
                    kmod = self._loader_boot()
                elif k and k["kind"] == "kernel":
                    kmod = k
            self.up = True
            self.boot_log.append({"loader": self.loader, "kernel": kmod})
            if "ur0:tai/vwagent.suprx" not in main:
                return
            u = parse_bin(self.get(FIX_U))
            if not u or u["kind"] != "plugin" or u.get("crash") or self.faults.get("plugin_crash"):
                return
            proto = int(u["proto"])
            kernel_ok = bool(kmod) and kmod.get("api") == u["api"]
            if proto == 1 and not kmod:
                return              # 0.3.0 imports the kernel library non-weakly: the plugin does not load
            self.agent = dict(version=u["version"], build=u["build"], proto=proto, api=int(u["api"]),
                              kernel_ok=kernel_ok, kernel_build=kmod.get("build") if kmod else None,
                              healthy_at=time.monotonic() + self.health_delay)
            self.st = Agent04State()

    def _loader_boot(self):
        fs = self.fs
        recs = [vwaldr.parse(self.get(f"{LDR_DIR}/rec{i}.txt") or b"") for i in (0, 1)]
        k = vwaldr.pick(recs)
        rec = recs[k] if k >= 0 else None

        def files(s):
            return self.get(f"{LDR_DIR}/{s}/vwagent.skprx"), self.get(f"{LDR_DIR}/{s}/vwagent.suprx")
        ok = []
        for i, s in enumerate("ab"):
            kb, ub = files(s)
            if rec is None:
                ok.append(kb is not None and ub is not None)
            else:
                sm = rec.slot[i]
                ok.append(sm.set and kb is not None and ub is not None and vwaldr.Sums.of(kb, ub) == vwaldr.Sums(
                    sm.ksize, sm.kcrc, sm.usize, sm.ucrc, True))
        slot, write, reason, new = vwaldr.decide(rec, ok)
        info = dict(version=1, booted=slot or "-", active=new.active if new else "-", pending=new.pending if new else "-",
                    failed=new.failed if new else "-", tries=new.tries if new else 0, reason=reason, load="0x00000000",
                    sync=0, write=0, record=rec is not None)
        if write:
            new.seq += 1
            self.put(f"{LDR_DIR}/{vwaldr.rec_name(new.seq)}", vwaldr.fmt(new))
            info["seq"] = new.seq
        kmod = None
        if slot:
            kb, ub = files(slot)
            self.put(FIX_U, ub)
            km = parse_bin(kb)
            if (not km or km.get("k_loadfail")) and new and slot == new.pending:
                vwaldr_fail = new.copy()
                vwaldr_fail.failed, vwaldr_fail.pending, vwaldr_fail.tries = vwaldr_fail.pending, "-", 0
                vwaldr_fail.seq += 1
                self.put(f"{LDR_DIR}/{vwaldr.rec_name(vwaldr_fail.seq)}", vwaldr.fmt(vwaldr_fail))
                new, slot = vwaldr_fail, vwaldr_fail.active if ok[vwaldr.idx(vwaldr_fail.active)] else ""
                info.update(reason="rollback-bad-slot", booted=slot or "-", active=new.active, pending="-", failed=new.failed)
                if slot:
                    kb, ub = files(slot)
                    self.put(FIX_U, ub)
                    km = parse_bin(kb)
            kmod = km if km and not km.get("k_loadfail") else None
        self.ldr_rec = new
        self.loader = info
        return kmod

    def ldr_info(self):
        return dict(self.loader) if self.loader else None

    # ---- servers ----
    def _serve(self, handler):
        ls = socket.socket()
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ls.bind(("127.0.0.1", 0))
        ls.listen(16)
        self.servers.append(ls)

        def loop():
            while True:
                try:
                    c, _ = ls.accept()
                except OSError:
                    return
                threading.Thread(target=self._guard, args=(handler, c), daemon=True).start()
        threading.Thread(target=loop, daemon=True).start()
        return ls.getsockname()[1]

    def _guard(self, handler, c):
        try:
            handler(c)
        except (OSError, PowerLoss, ConnectionError):
            pass
        finally:
            with contextlib.suppress(OSError):
                c.close()

    def shutdown(self):
        for s in self.servers:
            with contextlib.suppress(OSError):
                s.close()

    def agent_up(self):
        return self.up and self.agent is not None

    # ---- command protocol ----
    def _cmd_session(self, c):
        if not self.agent_up():
            return
        boot = self.boot_count
        rf = c.makefile("rb")
        sess = {"scopes": self.st.anon if self.agent["proto"] >= 2 else 7, "nonce": None, "own": None}
        n = self.faults.get("refuse_sessions")
        if n:                       # the agent's MAX_SESSIONS refusal: one line, then close
            self.faults["refuse_sessions"] = n - 1
            if n == 1:
                self.faults.pop("refuse_sessions")
            c.sendall(b"ERR too many sessions" + bytes([10]))
            return
        while True:
            line = rf.readline(4096)
            if not line or boot != self.boot_count or not self.agent_up():
                return
            line = line.decode(errors="replace").rstrip("\r\n")
            rep = self._dispatch(c, sess, line)
            if rep is None:
                continue    # binary/handled
            if rep == "__drop__":
                return
            if rep == "OK rebooting":
                # Stop accepting work from the previous boot before the client can
                # observe the reply. Tests set the normal boot quiet period to zero.
                self.up = False
                threading.Thread(target=self.power_cycle, args=(0.2,), daemon=True).start()
                c.sendall(rep.encode() + b"\n")
                return
            c.sendall(rep.encode() + b"\n")

    def _dispatch(self, c, sess, line):
        a = self.agent
        self.events.append(("cmd", line))
        name = line.split(" ", 1)[0]
        if a["proto"] < 2:
            return self._run(c, sess, line, name, None)
        rid = None
        if line.startswith("@"):
            rid, _, line = line[1:].partition(" ")
            nonce, _, seq = rid.partition(".")
            if not nonce or not seq.isdigit() or int(seq) < 1:
                return "ERR E_BAD_ID request id must be @<nonce>.<seq>"
            name = line.split(" ", 1)[0]
        mut = name not in ("hello", "ping", "state", "stats", "caps", "req", "screenshot", "capture", "keys", "help", "fbdiag")
        if rid and mut and name != "pair":
            nonce, seq = rid.split(".")
            key, h = (nonce, int(seq)), hashlib.sha256(line.encode()).hexdigest()
            e = self.st.rt.get(key)
            if e:
                if e[0] != h:
                    return f"ERR E_ID_REUSE request {rid} was used for a different command"
                if e[1] == "running":
                    return f"ERR E_IN_PROGRESS request {rid} is still running"
                return e[2]
            hi = self.st.clients.get(nonce)
            if hi is None and int(seq) != 1:
                return f"ERR E_UNKNOWN_CLIENT {nonce} is not known (agent restarted?): outcome of earlier attempts unknown"
            if hi is not None and int(seq) <= hi:
                return f"ERR E_EVICTED request {rid} is no longer known: outcome unknown"
            self.st.clients[nonce] = max(hi or 0, int(seq))
            self.st.rt[key] = [h, "running", None]
            rep = self._run(c, sess, line, name, rid)
            if rep != "__drop__":       # a dropped reply was stored by _run
                self.st.rt[key] = [h, "done", rep if rep is not None else "OK"]
            return rep
        return self._run(c, sess, line, name, rid)

    def _maybe_drop(self, name):
        d = self.faults.get("drop_reply") or {}
        if d.get(name):
            d[name] -= 1
            return True
        return False

    def _run(self, c, sess, line, name, rid):
        a, st = self.agent, self.st
        arg = line[len(name):].strip()
        delay = (self.faults.get("delay") or {}).get(name)
        if delay:
            time.sleep(delay)
        rep = self._exec(c, sess, line, name, arg)
        if rep is not None and self._maybe_drop(name):
            if self.faults.pop("restart_on_drop", None):
                threading.Thread(target=self.power_cycle, args=(0.0,), daemon=True).start()
                time.sleep(0.2)
            if rid:
                nonce, seq = rid.split(".")
                st.rt[(nonce, int(seq))] = [hashlib.sha256(line.encode()).hexdigest(), "done", rep]
            if rep == "OK rebooting":
                self.up = False
                threading.Thread(target=self.power_cycle, args=(0.2,), daemon=True).start()
            return "__drop__"
        return rep

    def _hello(self):
        a = self.agent
        return {"agent": "vwagent", "version": a["version"], "proto": 2, "build": a["build"], "boot_id": self.st.boot_id,
                "nonce": secrets.token_hex(16), "uptime_ms": 1000,
                "auth": {"anon": "all", "session": "all", "authed": False, "store": "legacy"},
                "kernel": {"api": a["api"] if a["kernel_ok"] else 0, "ok": a["kernel_ok"], "build": a["kernel_build"] or "",
                           "fw": "0x03740011", "fw_validated": True, "scetouch_nid": "0xcac035de"},
                "loader": self.ldr_info(),
                "health": {"healthy": time.monotonic() >= a["healthy_at"], "ftp": True, "cmd": True},
                "caps": {"capture": {"v": 2, "enabled": a["kernel_ok"], "roi": True}, "ownership": True}}

    def _exec(self, c, sess, line, name, arg):
        a, st = self.agent, self.st
        self.ran.append(name)
        p2 = a["proto"] >= 2
        if name == "hello" and p2:
            h = self._hello()
            sess["snonce"] = h["nonce"]
            return "OK " + json.dumps(h)
        if name == "ping":
            return f"OK pong {a['version']} kernel={int(a['kernel_ok'])}"
        if name == "state":
            fg = self.crashed or self.fg
            fs = "crashed" if self.crashed else ("suspended" if self.suspended else "home") if fg == "main" else "app"
            st = {"version": a["version"], "uptime_ms": int((time.monotonic() - self.boot_time) * 1000), "foreground": fg,
                  "foreground_state": fs, "apps": [{"titleid": t, "pid": 1, "appid": 1} for t in self.apps],
                  "suspended": [{"titleid": t, "pid": 5, "status": "0x00000000"} for t in self.suspended]}
            if self.faults.get("apps_ret") is not None:      # AppMgr enumeration failed: no positive evidence
                st["apps_ret"], st["apps"] = self.faults["apps_ret"], []
            return "OK " + json.dumps(st)
        if name == "reboot":
            if p2 and not self._owner_ok(sess):
                return self._owned()
            if self.faults.get("reboot_noop"):
                return "OK rebooting (but nothing happens)"
            if self.faults.get("restart_on_drop"):
                pass
            return "OK rebooting"
        if name == "launch":
            if p2 and not self._owner_ok(sess):
                return self._owned()
            tid = arg.split()[0]
            if not self.faults.get("launch_noop") and tid not in self.apps:
                self.apps.append(tid)
            return f"OK launched {tid}"
        if name == "close":
            if p2 and not self._owner_ok(sess):
                return self._owned()
            if not self.faults.get("close_noop"):
                self.apps = [t for t in self.apps if arg and t != arg]
                ended = [t for t in self.suspended if not arg or t == arg]
                self.suspended = [t for t in self.suspended if t not in ended]
                if ended:
                    return f"OK closed (ended suspended {ended[0]})"
            return "OK closed"
        if name in ("press", "touch", "swipe", "hold", "release"):
            if p2 and not self._owner_ok(sess):
                return self._owned()
            if name == "touch" and arg.split()[:2] == ["480", "437"]:
                self.crashed = None   # OK of the crash dialog
            return f"OK {name}"
        if name == "screen":
            return "OK 60" if arg.startswith("hold") else "OK 0x00000000"
        if name == "keepawake":
            return "OK 1"
        if name == "log":
            return "OK"
        if name == "screenshot":
            return self._send_capture(c, 0, 0, 960, 544, 1, legacy=True)
        if not p2:
            return f"ERR unknown command '{name}'"
        if name == "req":
            nonce, _, seq = arg.partition(".")
            e = st.rt.get((nonce, int(seq or 0)))
            if e:
                d = {"id": arg, "state": e[1], "boot_id": st.boot_id}
                if e[1] == "done":
                    d["reply"] = e[2]
                return "OK " + json.dumps(d)
            hi = st.clients.get(nonce)
            state = "unknown-client" if hi is None else "never-seen" if int(seq) > hi else "evicted"
            return "OK " + json.dumps({"id": arg, "state": state, "boot_id": st.boot_id})
        if name == "own":
            w = arg.split()
            now = time.monotonic()
            if st.owner and st.owner[2] < now:
                st.owner = None
            if not w or w[0] == "status":
                return "OK " + json.dumps({"held": bool(st.owner), "holder": st.owner[1] if st.owner else None})
            if w[0] == "acquire":
                if st.owner:
                    return "ERR E_OWNED " + json.dumps({"held": True, "holder": st.owner[1]})
                tok = secrets.token_hex(16)
                st.owner = [tok, w[1], now + (int(w[2]) if len(w) > 2 else 60)]
                sess["own"] = tok
                return "OK " + json.dumps({"token": tok, "holder": w[1], "ttl_s": int(w[2]) if len(w) > 2 else 60})
            if w[0] == "use":
                sess["own"] = w[1]
                return "OK bound"
            if w[0] == "renew":
                if not st.owner or st.owner[0] != w[1]:
                    return "ERR E_NOT_OWNER {}"
                st.owner[2] = now + (int(w[2]) if len(w) > 2 else 60)
                return "OK renewed"
            if w[0] == "release":
                if not st.owner or st.owner[0] != w[1]:
                    return "ERR E_NOT_OWNER {}"
                st.owner = None
                return "OK released"
            if w[0] == "break":
                st.owner = None
                return "OK broken"
        if name == "update":
            w = arg.split()
            if not w or w[0] == "status":
                return "OK " + json.dumps({"version": a["version"], "loader": self.ldr_info()})
            if not self.loader:
                return "ERR E_NO_LOADER this install has no A/B loader (install.py migrate)"
            if not self._owner_ok(sess):
                return self._owned()
            rec = self.ldr_rec.copy()
            booted = self.loader["booted"]
            if w[0] == "stage":
                ks, kc = w[2].split(":")
                us, uc = w[3].split(":")
                sums = vwaldr.Sums(int(ks), int(kc, 16), int(us), int(uc, 16), True)
                kb, ub = self.get(f"{LDR_DIR}/{w[1]}/vwagent.skprx"), self.get(f"{LDR_DIR}/{w[1]}/vwagent.suprx")
                if kb is None or ub is None or vwaldr.Sums.of(kb, ub) != sums:
                    return f"ERR E_VERIFY slot {w[1]} files do not match the given sizes/CRCs"
                r = vwaldr.stage(rec, w[1], booted, sums)
            elif w[0] == "commit":
                r = vwaldr.commit(rec, booted)
            elif w[0] == "rollback":
                r = vwaldr.rollback(rec)
            else:
                return "ERR usage"
            if r < 0:
                return f"ERR E_LOADER {w[0]} refused ({r})"
            if r == 1:
                rec.seq += 1
                self.put(f"{LDR_DIR}/{vwaldr.rec_name(rec.seq)}", vwaldr.fmt(rec))
                self.ldr_rec = rec
                self.loader.update(active=rec.active, pending=rec.pending, failed=rec.failed, tries=rec.tries)
            return "OK " + json.dumps({"done": r == 1, "active": rec.active, "pending": rec.pending, "booted": booted})
        if name == "pair":
            w = arg.split()
            return "OK " + json.dumps({"id": w[0] if w else "k", "scopes": w[1] if len(w) > 1 else "observe",
                                       "secret": self.faults.get("pair_secret") or secrets.token_hex(32)})
        if name == "capture":
            w = [int(x) for x in arg.split() if x.isdigit()]
            step = 1
            if "step" in arg.split():
                step = w.pop()
            x, y, ww, hh = w if w else (0, 0, 960, 544)
            return self._send_capture(c, x, y, ww, hh, step)
        if name == "stats":
            return "OK {}"
        if name == "fbdiag":
            pids = [int(p, 0) for p in arg.split()] or [1] * bool(self.apps)
            ent = lambda req, i: {"req": req, "index": i, "ret": "0x00000000", "pid": 2 if self.apps else 3,
                                  "owner": self.fg, "base": "0x0", "w": 960, "h": 544, "pitch": 960, "format": 0, "vblank": 1}
            return "OK " + json.dumps({"head": 0, "shell_pid": 3, "self_pid": 3, "apps_ret": 0, "apps": [1] * len(self.apps),
                                       "procs": [{"pid": p, "titleid": "pid:0x%x" % p, "ret": "0x00000000", "ppid": 3} for p in pids],
                                       "fb": [ent(r, i) for r in [-1, 3] + pids for i in (0, 1)]})
        return f"ERR unknown command '{name}'"

    def suspend_app(self, titleid):
        """The system auto-suspended the app: AppMgr drops it, SceShell (black) is on screen, the process stays."""
        self.apps = [t for t in self.apps if t != titleid]
        self.fg = "main"
        self.suspended.append(titleid)

    def crash_app(self, titleid):
        """The app crashed: AppMgr drops it, its last frame stays on screen under the crash dialog."""
        self.apps = [t for t in self.apps if t != titleid]
        self.crashed = titleid

    def _owner_ok(self, sess):
        o = self.st.owner
        if o and o[2] < time.monotonic():
            self.st.owner = o = None
        return not o or sess.get("own") == o[0]

    def _owned(self):
        return "ERR E_OWNED " + json.dumps({"held": True, "holder": self.st.owner[1]})

    def framebuffer(self):
        """960x544 RGBA: grey, with the lock screen signature drawn when lock_screen is set."""
        fb = bytearray(b"\x40\x40\x40\x00" * (960 * 544))
        if self.lock_screen:
            with open(os.path.join(os.path.dirname(vwaldr.__file__), "lockscreen_sig.json")) as f:
                for x, y, r, g, b in json.load(f)["points"]:
                    o = (y * 960 + x) * 4
                    fb[o:o + 3] = bytes((r, g, b))
        return fb

    def _send_capture(self, c, x, y, w, h, step, legacy=False):
        fb = self.framebuffer()
        if x + w > 960 or y + h > 544 or not w or not h:
            return f"ERR E_REGION region {x},{y} {w}x{h} is outside the 960x544 framebuffer"
        rows = []
        for yy in range(y, y + h, step):
            row = fb[(yy * 960 + x) * 4:(yy * 960 + x + w) * 4]
            rows.append(row if step == 1 else b"".join(row[i * 4:i * 4 + 4] for i in range(0, w, step)))
        data = b"".join(rows)
        ow, oh = (w + step - 1) // step, (h + step - 1) // step
        hdr = ({"w": 960, "h": 544, "format": 0, "foreground": self.fg, "vblank": 1} if legacy else
               {"w": 960, "h": 544, "x": x, "y": y, "rw": w, "rh": h, "step": step, "ow": ow, "oh": oh, "format": 0,
                "pid": 1, "pitch": 960, "foreground": self.fg, "vblank": 1, "base": "0x0"})
        c.sendall(f"OK {len(data)} {json.dumps(hdr)}\n".encode())
        cut = self.faults.pop("close_mid_payload", None)
        if cut is not None:
            c.sendall(data[:cut])
            return "__drop__"
        if self.faults.pop("capture_changed", None) and not legacy:
            c.sendall(data)
            c.sendall(b'END ERR E_FB_CHANGED 0x80f70003 {"strips_ok":1,"vblank_first":1}\n')
            return None
        c.sendall(data)
        if not legacy:
            c.sendall(b'END {"ok":true,"strips":1,"vblank_first":1,"vblank_last":1,"flips":0,"mixed":false}\n')
        return None


class FtpSession:
    """FTP server session over the console FS. agent=True: vwagent 0.4.0 (HASH, SITE, strict REST) when the
    running agent speaks protocol 2, 0.3.0 behaviour otherwise; agent=False: VitaShell (always up)."""

    def __init__(self, con, c, agent):
        self.con, self.c, self.is_agent = con, c, agent
        self.rf = c.makefile("rb")
        self.pasv = None
        self.rest = None
        self.rnfr = None
        self.cwd = "/"
        self.stage = None

    @property
    def v4(self):
        return self.is_agent and self.con.agent and self.con.agent["proto"] >= 2

    def reply(self, s):
        self.c.sendall(s.encode() + b"\r\n")

    def vs(self, agent_reply, vitashell_reply):
        """VitaShell's ftpvita answers DELE/MKD/RMD/RNTO with 226 and words missing files differently
        (VitaShell/ftpvita/ftpvita.c); the agent's FTP server answers like the agent."""
        return agent_reply if self.is_agent else vitashell_reply

    def refused(self, event, p):
        """Fault hook for a read or delete: 'deny' -> 550 Access denied, 'busy' -> 450."""
        r = self.ev(event, path=p)
        if r == "deny":
            self.reply("550 Access denied")
            return True
        if r == "busy":
            self.reply("450 Replacement in progress")
            return True
        return False

    def ev(self, event, **kw):
        self.con.events.append(("ftp", event, kw))
        f = self.con.faults.get("ftp")
        r = f(event, **kw) if f else None
        if r == "power_loss":
            self.con.up = False
            self.con.agent = None
            raise PowerLoss(event)
        if r == "drop_ctrl":
            raise ConnectionError("drop_ctrl")
        return r

    def path(self, a):
        return FS.norm(a if a.startswith("/") else self.cwd + "/" + a)

    def run(self):
        try:
            self._run()
        finally:
            self.unstage()
            self.rf.close()
            if self.pasv:
                self.pasv.close()

    def unstage(self):
        if self.stage:
            with self.con.fs.lock:
                self.con.ftp_writers.remove(self.stage[1].casefold())
                self.stage = None

    def _run(self):
        if self.is_agent and not self.con.agent_up():
            return
        boot = self.con.boot_count
        self.reply("220 vwagent FTP ready" if self.is_agent else "220 VitaShell")
        while True:
            line = self.rf.readline(4096)
            if not line or (self.is_agent and (boot != self.con.boot_count or not self.con.agent_up())):
                return
            line = line.decode(errors="replace").rstrip("\r\n")
            cmd, _, arg = line.partition(" ")
            cmd = cmd.upper()
            self.ev("cmd", cmd=cmd, arg=arg)
            fs = self.con.fs
            if cmd == "USER":
                self.reply("331 vwa1 " + secrets.token_hex(16) if self.v4 and arg not in ("anonymous",) else "331 Any password")
            elif cmd == "PASS":
                self.reply("230 Logged in")
            elif cmd == "FEAT" and not self.is_agent:
                self.reply("211-extensions\r\n REST STREAM\r\n UTF8\r\n211 end")
            elif cmd == "FEAT":
                extra = "\r\n HASH SHA-256*\r\n SITE PUBLISH\r\n SITE HASH\r\n SITE OWN" if self.v4 else ""
                if self.v4 and self.con.ftp_stage:
                    extra += "\r\n SITE STAGE\r\n SITE COMMIT"
                self.reply("211-Features:\r\n SIZE\r\n REST STREAM" + extra + "\r\n211 End")
            elif cmd in ("TYPE", "OPTS", "NOOP", "MODE", "STRU"):
                self.reply("200 OK")
            elif cmd == "PWD":
                self.reply(f'257 "{self.cwd}"')
            elif cmd == "CWD":
                p = self.path(arg)
                if p in fs.dirs or p == "/":
                    self.cwd = p
                    self.reply("250 OK")
                else:
                    self.reply("550 No such directory")
            elif cmd == "PASV":
                if self.pasv:
                    self.pasv.close()
                self.pasv = socket.socket()
                self.pasv.bind(("127.0.0.1", 0))
                self.pasv.listen(1)
                self.pasv.settimeout(10)
                port = self.pasv.getsockname()[1]
                self.reply(f"227 Entering Passive Mode (127,0,0,1,{port >> 8},{port & 255})")
            elif cmd == "REST":
                if not arg.isdigit():
                    self.reply("501 REST needs a decimal offset")
                else:
                    self.rest = int(arg)
                    self.reply(f"350 Restarting at {arg}")
            elif cmd == "SIZE":
                if self.refused("size", self.path(arg)):
                    continue
                b = fs.files.get(self.path(arg))
                self.reply(self.vs("550 No such file", "550 File does not exist.") if b is None else f"213 {len(b)}")
            elif cmd == "RETR":
                self.retr(self.path(arg))
            elif cmd in ("STOR", "APPE"):
                self.stor(self.path(arg), cmd == "APPE")
            elif cmd == "DELE":
                p = self.path(arg)
                if self.refused("dele", p):
                    continue
                if fs.files.pop(p, None) is None:
                    self.reply(self.vs("550 Cannot delete (0x80010002)", "550 Could not delete file."))
                else:
                    self.ev("deleted", path=p)       # 'drop_ctrl' here: deleted, reply lost
                    self.reply(self.vs("250 Deleted", "226 File deleted."))
            elif cmd == "MKD":
                p = self.path(arg)
                if p in fs.dirs:
                    self.reply(self.vs("550 Cannot create directory (0x80010011)", "550 Could not create directory."))
                else:
                    fs.mkdirs(p)
                    self.reply(self.vs(f'257 "{p}" created', "226 Directory created."))
            elif cmd == "RMD":
                p = self.path(arg)
                if p not in fs.dirs or any(k.startswith(p + "/") for k in fs.dirs | fs.files.keys()):
                    self.reply("550 Directory missing or nonempty")
                else:
                    fs.dirs.remove(p)
                    self.reply(self.vs("250 Removed", "226 Directory deleted."))
            elif cmd == "LIST":
                p = self.path(arg or ".")
                if p not in fs.dirs and p != "/":
                    self.reply("550 Missing directory")
                    continue
                self.reply("150 Listing")
                with self.data() as data:
                    for k in sorted(fs.dirs | fs.files.keys()):
                        parent, _, name = k.rpartition("/")
                        if (parent or "/") == p:
                            mode = "drwxrwxrwx" if k in fs.dirs else "-rw-rw-rw-"
                            size = len(fs.files.get(k, b""))
                            data.sendall(f"{mode} 1 vita vita {size} Jan 01 12:34 {name}\r\n".encode())
                self.reply("226 Listed")
            elif cmd == "RNFR":
                p = self.path(arg)
                if p in fs.files:
                    self.rnfr = p
                    self.reply("350 Ready for RNTO")
                else:
                    self.reply(self.vs("550 No such file", "550 File does not exist."))
            elif cmd == "RNTO":
                p = self.path(arg)
                if not self.rnfr or p in fs.files:      # Vita: rename does not replace
                    self.reply("550 Cannot rename (0x80010011)")
                else:
                    if self.ev("rename", src=self.rnfr, dst=p) == "fail":
                        self.reply("550 Cannot rename")
                    else:
                        fs.files[p] = fs.files.pop(self.rnfr)
                        self.ev("renamed", src=self.rnfr, dst=p)
                        self.reply(self.vs("250 Renamed", "226 Rename completed."))
                self.rnfr = None
            elif cmd == "HASH" and self.v4:
                self.hash(self.path(arg), 0, 0)
            elif cmd == "SITE" and self.v4:
                sub, _, rest = arg.partition(" ")
                sub = sub.upper()
                if sub == "HASH":
                    o, l, p = rest.split(" ", 2)
                    self.hash(self.path(p), int(o), int(l))
                elif sub == "PUBLISH":
                    self.publish(*rest.split())
                elif sub == "STAGE" and self.con.ftp_stage:
                    token, _, dest = rest.partition(" ")
                    dest = self.path(dest)
                    with fs.lock:
                        if self.stage or dest.casefold() in self.con.ftp_writers:
                            self.reply("450 Busy")
                            continue
                        directory = dest.rsplit("/", 1)[0]
                        key = dest[1:].encode().lower().replace(b":/", b":") + b"\0"
                        self.backup = directory + "/.vwa-" + hashlib.sha256(key).hexdigest()[:24] + ".old"
                        if self.backup in fs.files:
                            self.reply("550 Recover existing backup first")
                            continue
                        self.con.ftp_writers.add(dest.casefold())
                        h = hashlib.sha256(key + token.encode()).hexdigest()[:24]
                        part = directory + f"/.vwa-{h}.part"
                        self.stage = (part, dest)
                    self.reply("250 " + part)
                elif sub == "COMMIT" and self.stage:
                    self.publish(*self.stage, rest)
                elif sub == "UNSTAGE" and self.con.ftp_stage:
                    self.unstage()
                    self.reply("250 Released")
                elif sub == "OWN":
                    self.reply("200 Ownership token set")
                else:
                    self.reply("504 SITE HASH | PUBLISH | OWN")
            elif cmd == "QUIT":
                self.reply("221 Bye")
                return
            else:
                self.reply("502 Command not implemented")

    def data(self):
        if not self.pasv:
            return None
        try:
            d, _ = self.pasv.accept()
        finally:
            self.pasv.close()
            self.pasv = None
        return d

    def retr(self, p):
        rest, self.rest = self.rest or 0, None
        if self.refused("retr", p):
            return
        b = self.con.fs.files.get(p)
        if b is None:
            self.reply(self.vs("550 Cannot open file (0x80010002)", "550 File not found."))
            return
        if rest > len(b):
            self.reply(f"554 REST offset {rest} is beyond the end of the file")
            return
        self.reply("150 Opening data connection")
        d = self.data()
        data = bytes(b[rest:])
        sent = 0
        try:
            while sent < len(data):
                if self.ev("data_out", path=p, at=rest + sent) == "drop_data":
                    d.close()
                    self.reply("426 Transfer aborted (data connection)")
                    return
                n = d.send(data[sent:sent + 8192])
                sent += n
        finally:
            d.close()
        self.reply("226 Transfer complete")

    def stor(self, p, append):
        fs = self.con.fs
        rest, self.rest = self.rest, None
        if not fs.parent_ok(p):
            self.reply("550 Cannot create file (0x80010002)")
            return
        cur = fs.files.get(p, bytearray())
        if self.v4 and rest is not None and not append and rest != len(cur):
            self.reply(f"554 REST {rest} does not match the file size {len(cur)}")
            return
        if append:
            buf = bytearray(cur)
        elif rest:
            buf = bytearray(cur[:rest])
        else:
            buf = bytearray()
        fs.files[p] = buf
        self.reply("150 Opening data connection")
        d = self.data()
        try:
            while True:
                act = self.ev("data_in", path=p, at=len(buf))
                if act == "drop_data":
                    d.close()
                    self.reply("426 Transfer aborted (data connection)")
                    return
                chunk = d.recv(8192)
                if not chunk:
                    break
                room = fs.quota - fs.used()
                if len(chunk) > room:
                    buf += chunk[:max(room, 0)]
                    d.close()
                    self.reply(f"452 Insufficient storage space ({len(buf)} bytes written)")
                    return
                buf += chunk
        finally:
            d.close()
        self.reply("226 Transfer complete")

    def hash(self, p, off, ln):
        b = self.con.fs.files.get(p)
        if b is None:
            self.reply("550 Cannot read file")
            return
        if off > len(b) or (ln and ln > len(b) - off):
            self.reply("554 Range outside the file")
            return
        end = off + (ln or len(b) - off)
        self.reply(f"213 SHA-256 {off}-{end} {hashlib.sha256(bytes(b[off:end])).hexdigest()} {p}")

    def publish(self, a, b, sha=None):
        fs = self.con.fs
        pa, pb = self.path(a), self.path(b)
        if pa not in fs.files:
            self.reply(f"550 No such file {pa}")
            return
        if sha and hashlib.sha256(bytes(fs.files[pa])).hexdigest() != sha:
            self.reply("554 SHA-256 mismatch")
            return
        old = self.backup if self.stage else pb + ".vwaold"
        had = pb in fs.files
        if had:
            fs.files.pop(old, None)
            self.ev("rename", src=pb, dst=old)
            fs.files[old] = fs.files.pop(pb)
        self.ev("publish_mid", dst=pb)
        if self.ev("rename", src=pa, dst=pb) == "fail":
            if had:
                fs.files[pb] = fs.files.pop(old)
            self.reply("550 Rename failed; old file kept")
            return
        fs.files[pb] = fs.files.pop(pa)
        if had:
            fs.files.pop(old, None)
        staged = bool(self.stage)
        self.unstage()
        self.ev("published", dst=pb)
        self.reply(f"250 {sha}" if staged else f"250 Published {pb}")
