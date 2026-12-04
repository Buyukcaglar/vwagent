#!/usr/bin/env python3
"""vwagent host client: drive a PS Vita running vwagent (library + CLI). Python 3.8+, stdlib only.

  python vwa.py [--host <vita-ip>] <command> [args]

  ping | state | screenshot [out.png] | launch TITLEID [keep] | close [TITLEID]
  press BUTTONS [ms] | hold BUTTONS ms | release | keepawake [1 | 0 force]
  screen on|off | screen-hold SECONDS   (screen-on lease; leases from all clients only extend)
  touch X Y [ms] | swipe X0 Y0 X1 Y1 [ms] [hold] | unlock     (screen pixels 960x544)
  reboot [--no-wait] | wait-up [seconds] | disable | enable | log-tail [n]
  ls PATH | get REMOTE [LOCAL] | put LOCAL REMOTE | rm PATH | mkdir PATH
  raw "COMMAND LINE"

Buttons: cross circle square triangle up down left right l r start select ps (join with '+').
Remote paths use the VitaShell FTP style: /ux0:/data/file.
"""
import struct
import contextlib, ftplib, io, json, os, socket, struct, sys, threading, time, zlib

def _default_host():
    """The Vita's address: $VWA_HOST, else the first line of host/.vwa_host (not in git)."""
    if os.environ.get("VWA_HOST"):
        return os.environ["VWA_HOST"]
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".vwa_host")) as f:
            return f.readline().strip()
    except OSError:
        return "192.168.1.100"   # placeholder: set VWA_HOST or create host/.vwa_host


DEFAULT_HOST = _default_host()
CMD_PORT, FTP_PORT = 1339, 1338
BOOT_QUIET_S = 75   # seconds to leave the console alone after a reboot


class AgentError(Exception):
    pass


class Agent:
    def __init__(self, host=DEFAULT_HOST, timeout=15):
        self.host, self.timeout = host, timeout
        self.sock = None
        self.rfile = None

    # ---------- command channel ----------
    def connect(self):
        self.close_conn()
        self.sock = socket.create_connection((self.host, CMD_PORT), timeout=self.timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rfile = self.sock.makefile("rb")

    def close_conn(self):
        for x in (self.rfile, self.sock):
            try:
                x and x.close()
            except OSError:
                pass
        self.sock = self.rfile = None

    def raw(self, line, timeout=None):
        """Send one command; return the reply text after OK. Raises AgentError on ERR."""
        for attempt in (0, 1):
            try:
                if not self.sock:
                    self.connect()
                self.sock.settimeout(timeout or self.timeout)
                self.sock.sendall(line.encode() + b"\n")
                reply = self.rfile.readline()
                if not reply:
                    raise ConnectionError("closed")
                break
            except (OSError, ConnectionError):
                self.close_conn()
                if attempt:
                    raise
        reply = reply.decode(errors="replace").rstrip("\r\n")
        if reply.startswith("OK"):
            return reply[3:]
        raise AgentError(reply)

    def ping(self):
        return self.raw("ping")

    def state(self):
        return json.loads(self.raw("state"))

    def launch(self, titleid, keep_others=False):
        return self.raw(f"launch {titleid}" + (" keep" if keep_others else ""))

    def close(self, titleid="", wait=10):
        """Close one app (or all); waits until it is gone from the running list and the screen."""
        running = self.running()
        if (titleid and titleid not in running) or (not titleid and not running):
            return "nothing to close"
        before = [] if not wait else ([titleid] if titleid else running)
        r = self.raw(f"close {titleid}".strip())
        t0 = time.time()
        while before and time.time() - t0 < wait:
            s = self.state()
            if not any(t in [x["titleid"] for x in s["apps"]] or s.get("foreground") == t for t in before):
                break
            time.sleep(0.3)
        return r

    def press(self, buttons, ms=120):
        return self.raw(f"press {buttons} {ms}", timeout=ms / 1000 + 10)

    def hold(self, buttons, ms):
        return self.raw(f"hold {buttons} {ms}")

    def touch(self, x, y, ms=100, back=False):
        """Tap at screen pixel (x, y) (0..959, 0..543)."""
        return self.raw(f"touch {x} {y} {ms}" + (" back" if back else ""), timeout=ms / 1000 + 10)

    def swipe(self, x0, y0, x1, y1, ms=300, hold=50, back=False, pre=150):
        """Drag from (x0, y0) to (x1, y1) over ms, after resting pre ms on the start point."""
        return self.raw(f"swipe {x0} {y0} {x1} {y1} {ms} {hold} {pre}" + (" back" if back else ""),
                        timeout=(pre + ms + hold) / 1000 + 10)

    def lock_screen_showing(self):
        """True if the lock screen is on screen: its peel corner matches lockscreen_sig.json."""
        if self.state().get("foreground") != "main":
            return False
        info, data = self.screenshot()
        if info["w"] != 960:
            return False
        pts = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "lockscreen_sig.json")))["points"]
        diff = 0
        for x, y, r, g, b in pts:
            o = (y * 960 + x) * 4
            diff += max(abs(data[o] - r), abs(data[o + 1] - g), abs(data[o + 2] - b))
        return diff / len(pts) < 20

    def unlock(self):
        """Peel the lock screen, but only if it is showing (a blind swipe on the home screen can
        open an app). Returns True if it unlocked, False if it was not locked.
        The display is woken first: the lock screen turns it off within seconds, the framebuffer then
        keeps its last picture (so the check below still sees the lock screen) and touches only wake it."""
        self.raw("screen on")
        time.sleep(1.5)
        if not self.lock_screen_showing():
            return False
        self.swipe(915, 130, 700, 475, 300, 50)   # path of a recorded real peel
        for _ in range(10):
            time.sleep(0.5)
            if not self.lock_screen_showing():
                return True
        raise AgentError("lock screen still showing after the swipe")

    def release(self):
        return self.raw("release")

    def keepawake(self, mode=None):
        """Read (or set) the base power mode: 1 = no auto-suspend (default, every boot), 0 = normal power
        management (needs mode "0 force"; the console then suspends and leaves the network).
        Do not save and restore it around a test: to keep the screen on, use screen_on_lease()."""
        return int(self.raw("keepawake" + ("" if mode is None else f" {mode}")))

    def screen_hold(self, seconds):
        """Keep the screen on for at least `seconds` (max 3600) and turn it on now. Leases from all clients
        only ever extend; nobody cancels another's. Returns the seconds left on the lease."""
        r = self.raw(f"screen hold {int(seconds)}")
        try:
            return int(r)
        except ValueError:      # agent before 0.3.0: took it as "screen on" (OK 0x<ret>); no lease there
            return 0

    @contextlib.contextmanager
    def screen_on_lease(self, seconds=90, renew=30):
        """Keep the screen on while the block runs (SceShell does not launch apps with the screen off).
        A background thread renews a short lease on its own connection, so the screen turns off again
        within `seconds` after the block ends, or after this process dies."""
        self.screen_hold(seconds)
        stop = threading.Event()

        def renewer():
            b = Agent(self.host, self.timeout)
            while not stop.wait(renew):
                try:
                    b.screen_hold(seconds)
                except (OSError, AgentError):
                    pass
                b.close_conn()          # do not hold one of the agent's few session slots

        t = threading.Thread(target=renewer, name="vwa-screen-lease", daemon=True)
        t.start()
        try:
            yield self
        finally:
            stop.set()
            t.join(timeout=self.timeout + 1)

    def log(self, text):
        return self.raw(f"log {text}")

    def screenshot(self):
        """Return (info dict, RGBA bytes)."""
        if not self.sock:
            self.connect()
        self.sock.settimeout(60)
        self.sock.sendall(b"screenshot\n")
        head = self.rfile.readline().decode().rstrip("\r\n")
        if not head.startswith("OK "):
            raise AgentError(head)
        n, info = head[3:].split(" ", 1)
        data = self.rfile.read(int(n))
        if len(data) != int(n):
            self.close_conn()
            raise AgentError(f"short screenshot {len(data)}/{n}")
        return json.loads(info), data

    def touchrec(self, action):
        """'start' / 'stop' -> entry count; 'get' -> list of decoded entries (see VWA_TOUCHREC_ENTRY)."""
        if action != "get":
            return int(self.raw(f"touchrec {action}"))
        if not self.sock:
            self.connect()
        self.sock.sendall(b"touchrec get\n")
        head = self.rfile.readline().decode().rstrip("\r\n")
        if not head.startswith("OK "):
            raise AgentError(head)
        n, info = head[3:].split(" ", 1)
        data = self.rfile.read(int(n))
        size = json.loads(info)["entry"]
        out = []
        for k in range(len(data) // size):
            e = data[k * size:(k + 1) * size]
            now, cnt, inj, _ = struct.unpack_from("<4I", e, 0)
            ts = list(struct.unpack_from("<16I", e, 16))[:cnt]
            samples = []
            for raw in (e[80:224], e[224:368]):
                tstamp, status, num = struct.unpack_from("<QII", raw, 0)
                reps = []
                for r in range(min(num, 8)):
                    rid, force, x, y = struct.unpack_from("<BBhh", raw, 16 + 16 * r)
                    info_ = struct.unpack_from("<H", raw, 16 + 16 * r + 14)[0]
                    reserved = raw[16 + 16 * r + 6:16 + 16 * r + 14].hex()
                    reps.append(dict(id=rid, force=force, x=x, y=y, info=info_, reserved=reserved))
                samples.append(dict(ts=tstamp, status=status, num=num, reports=reps, raw=raw.hex()))
            out.append(dict(now=now, n=cnt, injecting=inj, ts=ts, first=samples[0], newest=samples[1]))
        return out

    def screenshot_png(self, path):
        info, data = self.screenshot()
        w, h = info["w"], info["h"]
        if info["format"] != 0:
            print(f"warning: pixel format {info['format']:#x}, saved as if A8B8G8R8", file=sys.stderr)
        write_png(path, w, h, data)
        return info

    def reboot(self, wait=True, timeout=180):
        try:
            self.raw("reboot")
        except (OSError, ConnectionError):
            pass
        self.close_conn()
        if wait:
            # Do not talk to the console during its first minute: both crashes seen so far (agent
            # 0.2.1) happened when commands arrived 20-30 s after boot, while SceShell starts up.
            time.sleep(BOOT_QUIET_S)
            return self.wait_up(timeout)

    def wait_up(self, timeout=180):
        """Wait until the agent answers ping; returns seconds waited."""
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                self.close_conn()
                self.ping()
                return time.time() - t0
            except (OSError, ConnectionError, AgentError):
                time.sleep(3)
        raise TimeoutError(f"vwagent did not come back within {timeout} s")

    def wait_foreground(self, titleid, timeout=30, present=True):
        """Wait until titleid is (present=True) or is not (False) the app on screen."""
        t0 = time.time()
        while time.time() - t0 < timeout:
            fg = self.state().get("foreground")
            if (fg == titleid) == present:
                return time.time() - t0
            time.sleep(0.5)
        raise TimeoutError(f"foreground did not {'become' if present else 'leave'} {titleid}")

    def running(self):
        return [a["titleid"] for a in self.state()["apps"]]

    def wait_app_exit(self, titleid, timeout=600, poll=1.0):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if titleid not in self.running():
                return time.time() - t0
            time.sleep(poll)
        raise TimeoutError(f"{titleid} still running after {timeout} s")

    # ---------- files (FTP on 1338) ----------
    def ftp(self, attempts=6):
        """Logged-in FTP session. Retries: SceShell can briefly refuse the session buffer
        (seen while an app is starting), which closes the connection right after the greeting."""
        for i in range(attempts):
            f = ftplib.FTP()
            try:
                f.connect(self.host, FTP_PORT, timeout=60)
                f.login()
                return f
            except (EOFError, ftplib.error_temp, ConnectionError, socket.timeout):
                try:
                    f.close()
                except OSError:
                    pass
                if i == attempts - 1:
                    raise
                time.sleep(1 + i)

    def get(self, remote, local=None):
        buf = io.BytesIO()
        with self.ftp() as f:
            f.retrbinary(f"RETR {remote}", buf.write, blocksize=65536)
        if local:
            with open(local, "wb") as o:
                o.write(buf.getvalue())
        return buf.getvalue()

    def put(self, local_or_bytes, remote):
        data = local_or_bytes if isinstance(local_or_bytes, (bytes, bytearray)) else open(local_or_bytes, "rb").read()
        with self.ftp() as f:
            f.storbinary(f"STOR {remote}", io.BytesIO(data), blocksize=65536)
        return len(data)

    def exists(self, remote):
        with self.ftp() as f:
            try:
                f.size(remote)
                return True
            except ftplib.error_perm:
                return False

    def rm(self, remote):
        with self.ftp() as f:
            f.delete(remote)

    def mkdir(self, remote):
        with self.ftp() as f:
            try:
                f.mkd(remote)
            except ftplib.error_perm as e:
                if "0x80010011" not in str(e):  # already exists
                    raise

    def ls(self, remote):
        lines = []
        with self.ftp() as f:
            f.retrlines(f"LIST {remote}", lines.append)
        out = []
        for l in lines:
            p = l.split(maxsplit=8)
            if len(p) == 9:
                out.append(dict(name=p[8], dir=p[0].startswith("d"), size=int(p[4])))
        return out

    def wait_file(self, remote, timeout=600, poll=2.0):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.exists(remote):
                return time.time() - t0
            time.sleep(poll)
        raise TimeoutError(f"{remote} did not appear within {timeout} s")


def write_png(path, w, h, rgba):
    rows = bytearray()
    stride = w * 4
    for y in range(h):
        row = bytearray(rgba[y * stride:(y + 1) * stride])
        row[3::4] = b"\xff" * w  # framebuffers often leave alpha at 0
        rows += b"\x00" + row
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def main(argv):
    host = DEFAULT_HOST
    if len(argv) > 1 and argv[0] == "--host":
        host, argv = argv[1], argv[2:]
    if not argv:
        print(__doc__)
        return 2
    a = Agent(host)
    cmd, args = argv[0], argv[1:]
    if cmd == "ping":
        print(a.ping())
    elif cmd == "state":
        print(json.dumps(a.state(), indent=1))
    elif cmd == "screenshot":
        out = args[0] if args else time.strftime("vita_%Y%m%d_%H%M%S.png")
        info = a.screenshot_png(out)
        print(out, info)
    elif cmd == "launch":
        print(a.launch(args[0], len(args) > 1 and args[1] == "keep"))
    elif cmd == "close":
        print(a.close(args[0] if args else ""))
    elif cmd == "press":
        print(a.press(args[0], int(args[1]) if len(args) > 1 else 120))
    elif cmd == "hold":
        print(a.hold(args[0], int(args[1])))
    elif cmd == "touch":
        print(a.touch(*map(int, args[:3])))
    elif cmd == "swipe":
        print(a.swipe(*map(int, args[:6])))
    elif cmd == "locked":
        print(a.lock_screen_showing())
    elif cmd == "unlock":
        print(a.unlock())
    elif cmd == "release":
        print(a.release())
    elif cmd == "keepawake":
        print(a.keepawake(" ".join(args) if args else None))
    elif cmd == "screen":
        print(a.raw("screen " + " ".join(args)))
    elif cmd == "screen-hold":
        print(a.screen_hold(int(args[0]) if args else 0))
    elif cmd == "reboot":
        r = a.reboot(wait="--no-wait" not in args)
        print("rebooting" if r is None else f"back after {r + BOOT_QUIET_S:.0f} s")
    elif cmd == "wait-up":
        print(f"up after {a.wait_up(int(args[0]) if args else 180):.0f} s")
    elif cmd in ("disable", "enable"):
        print(a.raw(cmd))
    elif cmd == "log-tail":
        txt = a.get("/ux0:/data/vwagent/log.txt").decode(errors="replace").splitlines()
        print("\n".join(txt[-int(args[0] if args else 30):]))
    elif cmd == "ls":
        for e in a.ls(args[0] if args else "/"):
            print(("d " if e["dir"] else "  ") + f"{e['size']:>12} {e['name']}")
    elif cmd == "get":
        data = a.get(args[0], args[1] if len(args) > 1 else os.path.basename(args[0]))
        print(f"{len(data)} bytes")
    elif cmd == "put":
        print(f"{a.put(args[0], args[1])} bytes")
    elif cmd == "rm":
        a.rm(args[0])
    elif cmd == "mkdir":
        a.mkdir(args[0])
    elif cmd == "raw":
        print(a.raw(" ".join(args)))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (AgentError, TimeoutError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
