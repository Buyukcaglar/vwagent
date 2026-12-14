#!/usr/bin/env python3
"""vwagent host client: drive a PS Vita running vwagent (library + CLI). Python 3.8+, stdlib only.

  python vwa.py [--host <vita-ip>] [--key ID:HEX | --key-file F] <command> [args]

  ping | hello | state | stats | caps | screenshot [out.png] | capture X Y W H [step] [out.png] [--layer top|app|shell|auto]
  launch TITLEID [keep] | close [TITLEID] | running | dialog [dismiss]
  press BUTTONS [ms] | hold BUTTONS ms | release | keepawake [1 | 0 force]
  screen on|off | screen-hold SECONDS   (screen-on lease; leases from all clients only extend)
  touch X Y [ms] | swipe X0 Y0 X1 Y1 [ms] [hold] | locked | unlock     (screen pixels 960x544)
  reboot [--no-wait] | wait-up [seconds] | disable | enable | log-tail [n] | measure on|off|status
  own [status|acquire HOLDER [TTL]|release TOKEN|break] | req ID
  pair ID SCOPES [LABEL] [--save FILE] | keys | revoke ID | authmode [legacy|observe|enforce]
  ls PATH | get REMOTE [LOCAL] | put LOCAL REMOTE | rm PATH | mkdir PATH | hash REMOTE
  job run SPEC.json [--journal J.json] [--retry-unknown] | job status J.json
  raw "COMMAND LINE"

Buttons: cross circle square triangle up down left right l r start select ps (join with '+').
Remote paths use the VitaShell FTP style: /ux0:/data/file.

Outcomes (README "Requests, outcomes and retries"): read-only commands are retried once on a new
connection. A mutation is never re-sent: with agent 0.4.0 it carries a request id, and a lost reply is
resolved with "req <id>" (confirmed success, confirmed failure); if that is not possible the call raises
OutcomeUnknown. Agent 0.3.0 has no ids: a lost reply there always raises OutcomeUnknown.
"""
import contextlib, ftplib, hashlib, hmac, io, json, os, posixpath, re, secrets, select, socket, struct, sys, tempfile, threading, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def _default_host():
    """The Vita's address: $VWA_HOST, else the first line of host/.vwa_host (not in git)."""
    if os.environ.get("VWA_HOST"):
        return os.environ["VWA_HOST"]
    try:
        with open(os.path.join(HERE, ".vwa_host")) as f:
            return f.readline().strip()
    except OSError:
        return "192.168.1.100"   # placeholder: set VWA_HOST or create host/.vwa_host


def load_key(spec=None):
    """A pairing key as (id, secret bytes): from spec "ID:HEX", $VWA_KEY, or the file $VWA_KEY_FILE /
    host/.vwa_key (one line "ID:HEX"; not in git). None if there is none."""
    spec = spec or os.environ.get("VWA_KEY")
    if not spec:
        path = os.environ.get("VWA_KEY_FILE") or os.path.join(HERE, ".vwa_key")
        try:
            with open(path) as f:
                spec = f.readline().strip()
        except OSError:
            return None
    kid, _, hx = spec.partition(":")
    sec = bytes.fromhex(hx)
    if not kid or len(sec) != 32:
        raise ValueError("a key is ID:<64 hex digits>")
    return kid, sec


DEFAULT_HOST = _default_host()
CMD_PORT, FTP_PORT = 1339, 1338
BOOT_QUIET_S = 75   # seconds to leave the console alone after a reboot
BOOT_SETTLE_S = 150  # uptime before unlock or app work: unlocks at ~75 s hung the console about 1 in 4 times,
                     # at 150 s 0 of 8 (2026-12-11)
POST_PEEL_QUIET_S = 20  # after a peel SceShell builds the home screen with its 50 MiB pool nearly full; a SceShell
                        # crash dump (2026-12-11) showed it dying of no memory 3 s after a peel while FTP
                        # sessions (64 KiB buffer + stack each) were being opened. Send nothing until then.
IDLE_RECONNECT_S = 600   # the agent drops idle command sessions after 900 s: reconnect before a mutation


def _cmdlog_dir():
    """Where every client appends its command traffic: VWA_CMDLOG_DIR, else <VitaWorks>/out/vwa-cmdlog beside
    this checkout, else the temp folder. VWA_CMDLOG_DIR=off disables it."""
    d = os.environ.get("VWA_CMDLOG_DIR")
    if d:
        return None if d.lower() == "off" else d
    ws = os.path.normpath(os.path.join(HERE, "..", "..", "out"))
    return os.path.join(ws if os.path.isdir(ws) else tempfile.gettempdir(), "vwa-cmdlog")


CMDLOG_DIR = _cmdlog_dir()
_CMDLOG_LOCK = threading.Lock()
# Operation classes the command log may name. Anything else is logged as "other": the log never carries command
# arguments, reply text, paths or exception messages (audit 2026-12-14 A4), only metadata.
_CMD_OPS = frozenset(
    "hello ping help state stats caps diag touchdiag fbdiag req keys screenshot capture quit launch close press hold "
    "release touch swipe screen keepawake reboot disable enable log measure own pair revoke authmode auth update "
    "touchrec".split())
_FTP_OPS = frozenset(
    "USER PASS FEAT TYPE OPTS NOOP MODE STRU PWD CWD PASV REST SIZE MDTM RETR STOR APPE DELE MKD RMD LIST RNFR RNTO "
    "HASH SITE QUIT".split())
_SITE_OPS = frozenset("HASH PUBLISH STAGE COMMIT UNSTAGE OWN".split())
_META_VALUE = re.compile(r"[A-Za-z0-9_.:-]{1,48}")


def _op_class(text, ftp=False):
    """(operation class, request id) of a command line: names from a fixed set only, never arguments."""
    w = text.split(" ", 2)
    rid = None
    if w and w[0].startswith("@"):
        rid = w[0][1:] if re.fullmatch(r"[0-9a-f]{1,32}\.[0-9]{1,10}", w[0][1:]) else "invalid"
        w = w[1:]
    name = w[0] if w else ""
    if ftp:
        name = name.upper()
        if name == "SITE":
            sub = w[1].split(" ", 1)[0].upper() if len(w) > 1 else ""
            return ("SITE-" + sub if sub in _SITE_OPS else "SITE"), rid
        return (name if name in _FTP_OPS else "other"), rid
    return (name if name in _CMD_OPS else "other"), rid


def _reply_class(reply):
    """OK, ERR, or the agent's E_ code: no reply text."""
    if reply == "OK" or reply.startswith("OK "):
        return "OK"
    w = reply.split()
    if len(w) > 1 and w[0] == "ERR" and re.fullmatch(r"E_[A-Z0-9_]{1,32}", w[1]):
        return w[1]
    return "ERR" if w[:1] == ["ERR"] else "other"


_CMDLOG_SKIP = ("127.0.0.1", "localhost", "::1")    # test servers, never a console


def cmdlog(host, kind, text="", **meta):
    """Append one metadata line per command, reply and connection (UTC ms, pid, host, direction, operation class,
    request id, sizes, timing, result class). After a console crash the last lines across all client processes
    show what reached it last. A command line passed as `text` is reduced to its operation class and request id;
    arguments, replies and exception details are never written (A4)."""
    if not CMDLOG_DIR or host in _CMDLOG_SKIP:
        return
    if text:
        op, rid = _op_class(text, ftp=kind.startswith("ftp"))
        meta = dict({"op": op, "rid": rid}, **meta)
    fields = []
    for k, v in meta.items():
        if v is None:
            continue
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            v = str(v)
            if not _META_VALUE.fullmatch(v):
                v = "other"
        elif isinstance(v, float):
            v = f"{v:.1f}"
        fields.append(f"{k}={v}")
    t = time.time()
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t)) + f".{int(t * 1000) % 1000:03d}Z"
    try:
        os.makedirs(CMDLOG_DIR, exist_ok=True)
        with _CMDLOG_LOCK, open(os.path.join(CMDLOG_DIR, time.strftime("%Y%m%d", time.gmtime(t)) + ".log"), "a",
                  encoding="utf-8") as f:
            f.write(f"{stamp} {os.getpid()} {host} {kind} {' '.join(fields)}\n")
    except OSError:
        pass


class AgentError(Exception):
    """The agent answered ERR (the message is the reply line), or something it sent was invalid."""

    @property
    def code(self):
        p = str(self).split()
        return p[1] if len(p) > 1 and p[0] == "ERR" and p[1].startswith("E_") else None


class OutcomeUnknown(AgentError):
    """An operation could not be confirmed. The mutation was NOT re-sent (state "not-sent" means never sent).
    .line is the command, .req_id its request id (None for agent 0.3.0), .state the last "req" state."""

    def __init__(self, msg, line=None, req_id=None, state=None):
        super().__init__(msg)
        self.line, self.req_id, self.state = line, req_id, state


class SessionRefused(ConnectionError):
    """The agent refused the connection itself (ERR too many sessions): nothing was sent on it, so it is a
    plain connection failure (an OSError), safe to retry later. Not a sign of an old agent."""


class CompletionTimeout(AgentError, TimeoutError):
    """The command was accepted but its effect (app running, app gone, new boot...) was not seen in time."""


class StorageFull(AgentError):
    """FTP 452: the memory card is full."""


class CaptureError(AgentError):
    pass


READ_ONLY = {"hello", "ping", "help", "state", "stats", "caps", "diag", "touchdiag", "fbdiag", "req", "keys",
             "screenshot", "capture", "quit"}


def is_read_only(line):
    """True for commands that change nothing on the console (safe to repeat after a lost reply)."""
    w = line.split()
    if not w:
        return True
    c, a = w[0], w[1:]
    if c in READ_ONLY:
        return True
    if c in ("keepawake", "authmode") and not a:
        return True
    if c in ("own", "update", "measure") and (not a or a[0] == "status"):
        return True
    if c == "screen" and a[:1] == ["hold"]:
        return True        # leases only extend: repeating one is harmless
    if c == "touchrec" and a == ["get"]:
        return True
    return False


def mac(secret, tag, ctx, snonce, cnonce, kid):
    return hmac.new(secret, f"{tag}|{ctx}|{snonce}|{cnonce}|{kid}".encode(), hashlib.sha256).hexdigest()


@contextlib.contextmanager
def _destination_lock(name):
    """Exclude other host workers/processes without leaving a stale lock on a crash."""
    path = os.path.join(tempfile.gettempdir(), "vwa-" + hashlib.sha256(os.fsencode(name)).hexdigest() + ".lock")
    fd = os.open(path, os.O_CREAT | os.O_RDWR | getattr(os, "O_TEMPORARY", 0), 0o600)
    try:
        try:
            if os.name == "nt":
                import msvcrt
                msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)  # deleted on last close
            else:
                import fcntl
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                # A previous owner may have unlinked this inode just before we locked it.
                if not os.path.samestat(os.fstat(fd), os.stat(path)):
                    raise AgentError(f"transfer already active for {name}")
        except (PermissionError, BlockingIOError, FileNotFoundError) as e:
            raise AgentError(f"transfer already active for {name}") from e
        try:
            yield
        finally:
            if os.name != "nt":
                os.unlink(path)
    finally:
        os.close(fd)


@contextlib.contextmanager
def _verification_timeout(f, size):
    """Budget an extra second per MiB of console hashing. Restore ordinary control deadlines."""
    sock = f.sock
    timeout = sock.gettimeout()
    if not size or timeout is None:
        yield
        return
    sock.settimeout(timeout + size / (1 << 20))
    try:
        yield
    finally:
        if sock.fileno() != -1:
            sock.settimeout(timeout)


# ---------- shared FTP reply policy (audit 2026-12-14 A3) ----------
# DELE completion: RFC 959 says 250, ftplib also takes 200, VitaShell's ftpvita answers 226
# (VitaShell/ftpvita/ftpvita.c cmd_DELE_func). ftplib.FTP.delete raises error_reply on 226 *after* the server
# deleted the file, so every client here deletes through ftp_delete().
DELE_DONE = ("200", "226", "250")
# Replies that say a path does not exist: vwagent ("550 No such file", "550 Cannot open file (0x80010002)"),
# VitaShell ("550 File not found.", "550 File does not exist."). Any other refusal is not proof of absence.
_MISSING = re.compile(r"no such file|file not found|file does not exist|0x80010002", re.I)
# A reply that may never have arrived: the server may or may not have acted.
LOST_REPLY = (OSError, EOFError, ftplib.error_reply, ftplib.error_proto)


class RecoveryNeeded(AgentError):
    """A replacement stopped with recoverable copies left on the console; .paths names them."""

    def __init__(self, msg, paths=()):
        super().__init__(msg)
        self.paths = list(paths)


def ftp_failure(exc):
    """Classify an FTP failure: 'missing' (the server said the path does not exist), 'denied' (any other
    permanent refusal), 'busy' (a temporary refusal) or 'ambiguous' (no usable reply)."""
    if isinstance(exc, ftplib.error_perm):
        return "missing" if str(exc).startswith("550") and _MISSING.search(str(exc)) else "denied"
    if isinstance(exc, ftplib.error_temp):
        return "busy"
    return "ambiguous"


def ftp_delete(f, remote):
    """DELE under the shared reply policy. Raises error_perm/error_temp for a refusal, error_reply for an
    unexpected completion, OSError/EOFError when the reply was lost (see Agent.rm for reconciliation)."""
    reply = f.sendcmd(f"DELE {remote}")
    if reply[:3] not in DELE_DONE:
        raise ftplib.error_reply(reply)
    return reply


def size_if_present(f, remote):
    """SIZE on an existing FTP connection, returning None only for a path the server says is missing. A denied,
    busy or unanswered SIZE raises: it is not evidence of absence."""
    try:
        return f.size(remote)
    except ftplib.error_perm as e:
        if ftp_failure(e) != "missing":
            raise
        return None


def readback_sha256(f, remote, io_counter=None):
    """SHA-256 of a remote file streamed through RETR (servers without HASH)."""
    digest = hashlib.sha256()

    def update(b):
        digest.update(b)
        if io_counter is not None:
            io_counter["ftp_in"] += len(b)
    f.retrbinary(f"RETR {remote}", update, blocksize=65536)
    return digest.hexdigest()


def _read_metadata(read):
    """A writer can return 450 while the final two renames are in progress."""
    for delay in (0.05, 0.1, None):
        try:
            return read()
        except ftplib.error_temp as exc:
            if delay is None or not str(exc).startswith("450"):
                raise
            time.sleep(delay)


class _TransferTimes:
    """Accumulate disjoint client-side intervals, including failed attempts."""
    def __init__(self):
        self.started = time.monotonic_ns()
        self.ns = dict.fromkeys(("payload", "verify", "publish", "confirm"), 0)

    @contextlib.contextmanager
    def phase(self, name):
        start = time.monotonic_ns()
        try:
            yield
        finally:
            self.ns[name] += time.monotonic_ns() - start

    def seconds(self):
        total = time.monotonic_ns() - self.started
        # Includes connection setup, retry backoff and other unclassified work.
        ns = dict(self.ns, other=total - sum(self.ns.values()), total=total)
        return {key: value / 1e9 for key, value in ns.items()}


def _repeated_bytes(ranges):
    """Count overlapping payload only. Each attempt records its [first byte, end) on this host."""
    high, repeated = 0, 0
    for start, end in sorted(ranges):
        repeated += max(0, min(high, end) - start)
        high = max(high, end)
    return repeated


def _ftp_path(remote):
    """Mirror resolve(), sidecars() and ftp_normalize() in the agent. Only ASCII is case folded."""
    path = posixpath.normpath("/" + remote.lstrip("/")).lstrip("/")
    sep = path.rfind("/") if "/" in path else path.find(":")
    directory = "/" + path[:sep + 1]
    key = re.sub(b"/+", b"/", path.encode().lower().replace(b"\\", b"/")).strip(b"/").replace(b":/", b":")
    return directory, key


def staged_backup_path(remote):
    """Rollback path for a negotiated publication, also discoverable after reboot via VitaShell."""
    directory, key = _ftp_path(remote)
    token = hashlib.sha256(key + b"\0").hexdigest()[:24]
    return directory + f".vwa-{token}.old"


def _stage(f, remote, sha):
    directory, _ = _ftp_path(remote)
    if len(directory.encode()) > 477:
        raise AgentError("destination directory too long for a staging file")
    reply = f.sendcmd(f"SITE STAGE {sha[:24]} {remote}")
    code, _, part = reply.partition(" ")
    if (code != "250" or not part.startswith(directory)
            or not re.fullmatch(r"\.vwa-[0-9a-f]{24}\.part", part[len(directory):])):
        raise AgentError(f"unexpected SITE STAGE reply: {reply}")
    return part


# VitaShell and vwagent separate the name from time/year with exactly one space.
# Preserve the rest of the line verbatim, including leading spaces in the name.
_LIST_ROW = re.compile(r"([d-])(?:[r-][w-][x-]){3}\s+[0-9]+\s+\S+\s+\S+\s+([0-9]{1,20})\s+"
                       r"(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec)\s+(?:[0-2]?[0-9]|3[01])\s+"
                       r"(?:(?:[01][0-9]|2[0-3]):[0-5][0-9]|[0-9]{4}) (.+)")


class Agent:
    def __init__(self, host=DEFAULT_HOST, timeout=15, key=None, legacy_ok=True):
        self.host, self.timeout = host, timeout
        self.cmd_port, self.ftp_port, self.ftp_timeout = CMD_PORT, FTP_PORT, 60
        self.ftp_attempts, self.transfer_attempts = 6, 5   # FTP connect retries; transfer retries (resume)
        self.key = load_key() if key is None else (key or None)    # key=False: never authenticate
        self.sock = self.rfile = None
        self.info = None            # hello reply (agent >= 0.4.0), None for 0.3.0
        self.proto = None           # 2 = 0.4.0 protocol, 1 = 0.3.0, None = not probed yet
        self.boot_id = None
        self.boot_changes = 0
        self.rebooted_boot = None   # boot ID this client rebooted into (its reboot leaves an expected message box)
        self.nonce = secrets.token_hex(6)
        self.seq = 0
        self.own_token = None
        self.scopes = None
        self._last_io = 0.0
        self.io = {"cmd_out": 0, "cmd_in": 0, "ftp_out": 0, "ftp_in": 0}   # bytes moved (host-side record)
        self.legacy_ok = legacy_ok
        self._lock = threading.RLock()
        self._ftp_worker = threading.local()

    # ---------- command channel ----------
    def connect(self):
        with self._lock:
            self.close_conn()
            cmdlog(self.host, "connect", port=self.cmd_port)
            self.sock = socket.create_connection((self.host, self.cmd_port), timeout=self.timeout)
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.rfile = self.sock.makefile("rb")
            self._last_io = time.monotonic()
            self._handshake()

    def _send_line(self, line, timeout=None):
        self.sock.settimeout(timeout or self.timeout)
        b = line.encode() + b"\n"
        self._last_op = _op_class(line) + (time.monotonic(),)
        cmdlog(self.host, ">", op=self._last_op[0], rid=self._last_op[1], bytes=len(b))
        self.sock.sendall(b)
        self.io["cmd_out"] += len(b)
        self._last_io = time.monotonic()

    def _read_line(self):
        op, rid, sent = getattr(self, "_last_op", ("other", None, time.monotonic()))
        ms = int((time.monotonic() - sent) * 1000)
        try:
            r = self.rfile.readline(65536)
        except OSError as exc:
            cmdlog(self.host, "<!", op=op, rid=rid, ms=ms, error=type(exc).__name__)
            raise
        cmdlog(self.host, "<", op=op, rid=rid, ms=int((time.monotonic() - sent) * 1000), bytes=len(r),
               result=_reply_class(r.decode(errors="replace").rstrip("\r\n")) if r.endswith(b"\n") else
               "closed" if not r else "truncated")
        if not r:
            raise ConnectionError("connection closed by the agent")
        if not r.endswith(b"\n"):
            raise ConnectionError("truncated reply")
        self.io["cmd_in"] += len(r)
        self._last_io = time.monotonic()
        return r.decode(errors="replace").rstrip("\r\n")

    def _plain(self, line, timeout=None):
        """One request/reply on the current connection, no id, no retry (handshake use)."""
        self._send_line(line, timeout)
        return self._read_line()

    def _handshake(self):
        rep = self._plain("hello")
        if rep.startswith("OK "):
            self.info = json.loads(rep[3:])
            self.proto = int(self.info.get("proto", 2))
            bid = self.info.get("boot_id")
            if bid != self.boot_id:
                if self.boot_id:
                    self.boot_changes += 1
                self._new_nonce()       # the agent keeps request ids per run: start afresh with a new one
            self.boot_id = bid
            self.scopes = self.info.get("auth", {}).get("session")
            if self.key:
                self._auth(self.info["nonce"])
            if self.own_token:
                self._plain(f"own use {self.own_token}")
        elif rep.startswith("ERR unknown command"):
            # 0.3.0 answers exactly this: that is how protocol 1 is recognised, and nothing else is
            if not self.legacy_ok:
                raise AgentError(f"agent does not speak protocol 2: {rep}")
            self.proto, self.info = 1, None
        else:
            # e.g. "ERR too many sessions" (sent before the agent closes the socket): a refused connection,
            # not an old agent. Mistaking it for 0.3.0 would send mutations without request ids.
            self.close_conn()
            raise SessionRefused(f"agent refused the session: {rep}")

    def _new_nonce(self):
        self.nonce, self.seq = secrets.token_hex(6), 0

    def _auth(self, snonce):
        kid, sec = self.key
        cn = secrets.token_hex(16)
        rep = self._plain(f"auth {kid} {cn} {mac(sec, 'vwa1', 'cmd', snonce, cn, kid)}")
        if not rep.startswith("OK "):
            raise AgentError(rep)
        j = json.loads(rep[3:])
        if not hmac.compare_digest(j.get("proof", ""), mac(sec, "vwa1-proof", "cmd", snonce, cn, kid)):
            raise AgentError("the agent did not prove it knows the key (wrong console?)")
        self.scopes = j.get("scopes")

    def clone(self):
        """A new Agent for the same console (own connection), e.g. for a background thread."""
        b = Agent(self.host, self.timeout, key=self.key or False, legacy_ok=self.legacy_ok)
        b.cmd_port, b.ftp_port, b.ftp_timeout = self.cmd_port, self.ftp_port, self.ftp_timeout
        b.ftp_attempts, b.transfer_attempts = self.ftp_attempts, self.transfer_attempts
        return b

    def close_conn(self):
        for x in (self.rfile, self.sock):
            try:
                x and x.close()
            except OSError:
                pass
        self.sock = self.rfile = None

    def _stale(self):
        """True if the connection should not carry a mutation: idle long enough for the agent to drop it, or
        already closed (or out of step) on the agent's side."""
        if not self.sock:
            return True
        if time.monotonic() - self._last_io > IDLE_RECONNECT_S:
            return True
        try:
            r, _, _ = select.select([self.sock], [], [], 0)
        except (OSError, ValueError):
            return True
        return bool(r)      # readable while idle: EOF, or bytes nobody asked for

    def probe(self):
        """Connect if needed; returns the protocol version (2 for 0.4.0+, 1 for 0.3.0)."""
        with self._lock:
            if not self.sock:
                self.connect()
            return self.proto

    def call(self, line, timeout=None):
        """Send one command. Returns (ok, text): text is the reply after "OK " / the whole "ERR ..." line.
        Read-only commands are retried once on a new connection. Mutations are never re-sent (see module doc)."""
        with self._lock:
            if is_read_only(line):
                for attempt in (0, 1):
                    try:
                        if not self.sock:
                            self.connect()
                        self._send_line(line, timeout)
                        rep = self._read_line()
                        break
                    except (OSError, ConnectionError):
                        self.close_conn()
                        if attempt:
                            raise
                return self._split(rep)
            return self._mutate(line, timeout)

    @staticmethod
    def _split(rep):
        if rep == "OK" or rep.startswith("OK "):
            return True, rep[3:]
        return False, rep

    def _mutate(self, line, timeout, resolve=True):
        if self._stale():
            self.connect()          # before anything is sent: a failure here is a plain error, nothing ran
        rid = None
        wire = line
        if self.proto and self.proto >= 2:
            self.seq += 1
            rid = f"{self.nonce}.{self.seq}"
            wire = f"@{rid} {line}"
        try:
            self._send_line(wire, timeout)
            rep = self._read_line()
            if rid and rep.startswith("ERR E_UNKNOWN_CLIENT"):
                # refused without running: the agent no longer knows this nonce. A new request under a new nonce
                # is not a re-send of anything that ran.
                self._new_nonce()
                self.seq += 1
                rid = f"{self.nonce}.{self.seq}"
                self._send_line(f"@{rid} {line}", timeout)
                rep = self._read_line()
        except (OSError, ConnectionError) as e:
            self.close_conn()
            if not rid or not resolve:
                raise OutcomeUnknown(f"reply to '{line}' lost ({e}); " + ("agent 0.3.0 has no request ids: " if not rid else "") + "it may or "
                                     f"may not have run; not re-sent", line, rid) from e
            return self._resolve(rid, line, e, timeout)
        return self._split(rep)

    def _resolve(self, rid, line, err, timeout):
        """The reply to request rid was lost: ask the agent what happened (read-only), never re-send."""
        boot = self.boot_id
        deadline = time.monotonic() + max(30.0, (timeout or self.timeout) * 2)
        state = None
        while time.monotonic() < deadline:
            try:
                self.connect()
                if self.boot_id != boot:
                    raise OutcomeUnknown(f"agent restarted while '{line}' was outstanding (boot {boot} -> "
                                         f"{self.boot_id}): outcome unknown, not re-sent", line, rid, "restarted")
                ok, txt = self.call(f"req {rid}")
                if not ok:
                    raise AgentError(txt)
                st = json.loads(txt)
                state = st.get("state")
                if state == "done":
                    return self._split(st.get("reply", ""))
                if state == "running":
                    time.sleep(0.5)
                    continue
                if state == "never-seen":
                    # the line can still be in flight: look again shortly, then report it
                    time.sleep(1.0)
                    ok, txt = self.call(f"req {rid}")
                    st = json.loads(txt) if ok else {}
                    if st.get("state") == "done":
                        return self._split(st.get("reply", ""))
                    if st.get("state") == "running":
                        continue
                raise OutcomeUnknown(f"reply to '{line}' lost ({err}); agent says request {rid} is "
                                     f"'{st.get('state', state)}': not re-sent (Agent.retry() re-sends it with the "
                                     f"same id, which the agent runs at most once while it remembers the id)",
                                     line, rid, st.get("state", state))
            except (OSError, ConnectionError):
                self.close_conn()
                time.sleep(1.0)
        raise OutcomeUnknown(f"reply to '{line}' lost ({err}) and the agent could not be asked within the "
                             f"deadline: outcome unknown, not re-sent", line, rid, state)

    def retry(self, exc, timeout=None):
        """Explicitly re-send the request of an OutcomeUnknown with its original id: the agent runs it only if it
        never ran (a duplicate gets the stored reply). Refused when the agent restarted or forgot the id."""
        if not exc.req_id or exc.state in ("restarted", "evicted", "unknown-client"):
            raise AgentError(f"cannot retry safely (state {exc.state})")
        with self._lock:
            if self._stale():
                self.connect()
            try:
                self._send_line(f"@{exc.req_id} {exc.line}", timeout)
                return self._split(self._read_line())
            except (OSError, ConnectionError) as e:
                self.close_conn()
                return self._resolve(exc.req_id, exc.line, e, timeout)

    def raw(self, line, timeout=None):
        """Send one command; return the reply text after OK. Raises AgentError on ERR, OutcomeUnknown if a
        mutation's reply was lost."""
        ok, txt = self.call(line, timeout)
        if ok:
            return txt
        raise AgentError(txt)

    # ---------- info ----------
    def hello(self):
        self.probe()
        return self.info

    def ping(self):
        return self.raw("ping")

    def state(self):
        return json.loads(self.raw("state"))

    def stats(self):
        return json.loads(self.raw("stats"))

    def fbdiag(self, pids=()):
        """Every view of what is on screen (kernel API 8): SceDisplay's configured framebuffer (req -1) and each
        process's own, for SceShell, the apps AppMgr lists and the ones it listed recently (or `pids`), and
        whether those processes still exist. Use it when the foreground/capture disagrees with the screen."""
        return json.loads(self.raw(" ".join(["fbdiag"] + [str(p) for p in pids])))

    def caps(self):
        return self.hello()["caps"] if self.probe() >= 2 else {}

    def req(self, rid):
        return json.loads(self.raw(f"req {rid}"))

    # ---------- run/control ownership ----------
    def own_status(self):
        return json.loads(self.raw("own status"))

    def own_acquire(self, holder=None, ttl=60):
        holder = holder or f"{socket.gethostname()[:20]}-{os.getpid()}"
        j = json.loads(self.raw(f"own acquire {holder} {int(ttl)}"))
        self.own_token = j["token"]
        return j

    def own_release(self):
        if self.own_token:
            tok, self.own_token = self.own_token, None
            return self.raw(f"own release {tok}")

    @contextlib.contextmanager
    def control(self, holder=None, ttl=60, renew=None):
        """Exclusive control of the console while the block runs: other clients' input/launch/close/reboot/
        update commands are refused (E_OWNED); read-only commands stay open. A thread renews it on its own
        connection; if this process dies it lapses after `ttl` s."""
        if self.probe() < 2:
            raise AgentError("ownership needs agent 0.4.0")
        self.own_acquire(holder, ttl)
        tok, stop = self.own_token, threading.Event()
        lost = []

        def renewer():
            b = self.clone()
            while not stop.wait(renew or max(2, ttl / 3)):
                try:
                    b.raw(f"own renew {tok} {int(ttl)}")
                except AgentError as e:
                    lost.append(str(e))
                    break
                except OSError:
                    pass
                finally:
                    b.close_conn()

        t = threading.Thread(target=renewer, name="vwa-own", daemon=True)
        t.start()
        try:
            yield self
        finally:
            stop.set()
            t.join(timeout=self.timeout + 1)
            try:
                self.own_release()
            except (AgentError, OSError):
                pass
        if lost:
            raise AgentError(f"ownership was lost during the block: {lost[0]}")

    # ---------- apps ----------
    def running(self):
        """Active AppMgr entries only. Use app_status() when waiting for process termination."""
        return [a["titleid"] for a in self.state()["apps"]]

    def app_status(self, titleid, st=None):
        """Process evidence for a title from one snapshot, including apps absent from AppMgr."""
        if st is None:
            st = self.state()
        if self.crashed(st) == titleid:
            return "crashed"
        if titleid in self.suspended(st):
            return "suspended"
        if st.get("apps_ret", 0) < 0:
            raise AgentError(f"cannot confirm app state: AppMgr returned {st['apps_ret']}")
        if any(app["titleid"] == titleid for app in st["apps"]):
            return "running"
        if st.get("foreground") == titleid:
            return "foreground"
        return "exited"

    def launch(self, titleid, keep_others=False, wait=20, accepted=None):
        """Launch; with wait > 0, returns once titleid is in the running list (CompletionTimeout otherwise).
        accepted(reply) is called as soon as the agent has acknowledged the command, before the wait."""
        r = self.raw(f"launch {titleid}" + (" keep" if keep_others else ""))
        if accepted:
            accepted(r)
        if wait:
            deadline = time.monotonic() + wait
            while titleid not in self.running():
                if time.monotonic() > deadline:
                    raise CompletionTimeout(f"{titleid} was launched ({r}) but is not running after {wait} s")
                time.sleep(0.3)
        return r

    CRASH_OK_XY = (480, 437)   # OK button of SceShell's "An error has occurred" (C2-12828-1) dialog

    def crashed(self, st=None):
        """Title of a crashed app still on screen (AppMgr dropped it; its crash dialog is up), else None."""
        st = st or self.state()
        return st.get("foreground") if st.get("foreground_state") == "crashed" else None

    # SceShell's standard message box (960x544): the crash dialog ("An error has occurred ...") and the boot-time
    # "did not power off correctly" message share it: a dark panel at (101..858, 53..490) with OK at (480, 438).
    # Sampled on the console 2026-12-07; the home screen and the lock screen match none of the points.
    DIALOG_PANEL = (37, 40, 45)
    DIALOG_SAMPLES = ((110, 62), (480, 62), (850, 62), (140, 300), (820, 300), (110, 480), (480, 480), (850, 480))
    DIALOG_OK = (((330, 438), (630, 438)), (39, 41, 46))   # points of the OK button, its colour

    @staticmethod
    def dialog_match(rows, ok_row):
        """True if the sampled pixels (lists of (r, g, b)) are SceShell's message box."""
        near = lambda p, q: all(abs(a - b) <= 6 for a, b in zip(p, q))
        return (all(near(p, Agent.DIALOG_PANEL) for r in rows for p in r)
                and all(near(p, Agent.DIALOG_OK[1]) for p in ok_row))

    def system_dialog(self):
        """True if SceShell's standard message box is on screen (a crash dialog, or a system message such as
        "did not power off correctly" over the home screen), which `state` cannot tell. Needs captures that show
        SceShell's layer (kernel API 11 for dialogs over an app; any version over the home screen). The display
        must be on to see a current picture. Unreadable samples raise CaptureError."""
        owners = set()

        def at(x, y):
            try:
                hdr, px, end = self.capture(x, y, 1, 1)
            except (ValueError, KeyError, TypeError) as exc:
                raise CaptureError(f"invalid dialog capture: {exc}") from exc
            if not isinstance(hdr, dict) or not isinstance(end, dict) or end.get("ok") is not True:
                raise CaptureError("incomplete dialog capture")
            owners.add((hdr.get("pid"), hdr.get("foreground")))
            if len(px) != 4 or len(owners) > 1 or end.get("mixed"):
                raise CaptureError("invalid dialog sample or display changed while sampling")
            return tuple(px[:3])
        panel = [at(x, y) for x, y in self.DIALOG_SAMPLES[:2]]
        if not self.dialog_match([panel], []):
            return False
        panel.extend(at(x, y) for x, y in self.DIALOG_SAMPLES[2:])
        return self.dialog_match([panel], [at(x, y) for x, y in self.DIALOG_OK[0]])

    def _observe_dialog(self, deadline):
        while True:
            try:
                return self.system_dialog()
            except (CaptureError, OSError) as exc:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise CaptureError(f"system dialog could not be observed: {exc}") from exc
                time.sleep(min(0.2, left))

    def dismiss_dialog(self, wait=5):
        """Press OK on SceShell's message box (screen on first: a touch on a dark screen only wakes it).
        Returns True if a dialog was dismissed, False if none was showing."""
        self.raw("screen on")
        time.sleep(1.0)
        if not self._observe_dialog(time.monotonic() + wait):
            return False
        self.touch(*self.CRASH_OK_XY)
        deadline = time.monotonic() + wait
        while self._observe_dialog(deadline):
            left = deadline - time.monotonic()
            if left <= 0:
                raise CompletionTimeout(f"system dialog still showing {wait} s after touching OK")
            time.sleep(min(0.5, left))
        return True

    def suspended(self, st=None):
        """Titles of apps the system auto-suspended (no input for ~2 min): their process is frozen, AppMgr no
        longer lists them and the screen shows SceShell's black frame. `close` ends them (kernel API 9)."""
        st = st or self.state()
        return [x["titleid"] for x in st.get("suspended", [])]

    def dismiss_crash(self, wait=10):
        """Dismiss the crash dialog of a crashed app (a touch on its OK: injected buttons do not reach it) and wait
        until the dead process has released the screen. Returns the title, or None if nothing had crashed."""
        t = self.crashed()
        if not t:
            return None
        self.touch(*self.CRASH_OK_XY)
        deadline = time.monotonic() + wait
        while self.crashed():
            if time.monotonic() > deadline:
                raise CompletionTimeout(f"crash dialog of {t}: still up {wait} s after touching OK")
            time.sleep(0.3)
        return t

    def close(self, titleid="", wait=10, accepted=None):
        """Close one app (or all); waits until it is gone from the running list and the screen. Agents with
        kernel API 8 also wait (up to 10 s) for the app's process to exit before replying, so its files are free;
        "OK closed (pid ... still exiting ...)" means it had not exited by then. Kernel API 9 agents also end
        auto-suspended apps (see suspended()). No input (crash-dialog touch) is sent unless the app enumeration
        succeeded. accepted(reply) is called once the close command is acknowledged."""
        st = self.state()
        if st.get("apps_ret", 0) < 0:      # A5: no positive app evidence, so no input either
            raise AgentError(f"cannot close apps: AppMgr returned {st['apps_ret']}")
        dead = self.crashed(st)
        dismissed = None
        if dead and (not titleid or titleid == dead):
            self.dismiss_crash(wait or 10)
            dismissed = f"dismissed the crash dialog of {dead}"
            st = self.state()
        if st.get("apps_ret", 0) < 0:
            raise AgentError(f"cannot close apps: AppMgr returned {st['apps_ret']}")
        running = [x["titleid"] for x in st["apps"]] + self.suspended(st)
        foreground = st.get("foreground")
        tracked = list(running)
        if foreground and foreground != "main" and foreground not in tracked:
            tracked.append(foreground)
        if (titleid and titleid not in running) or (not titleid and not running):
            if wait and (titleid or tracked or dismissed):
                self._wait_gone([titleid] if titleid else tracked + ([dead] if dismissed else []), wait, 0.3)
            return dismissed or "nothing to close"
        before = [titleid] if titleid else tracked
        r = self.raw(f"close {titleid}".strip())
        if accepted:
            accepted(r)
        if wait:
            if "still exiting" in r:
                raise CompletionTimeout(f"close {titleid or '(all)'}: {r}")
            self._wait_gone(before, wait, 0.3)
        return r

    def wait_foreground(self, titleid, timeout=30, present=True):
        """Wait until titleid is (present=True) or is not (False) the app on screen."""
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            fg = self.state().get("foreground")
            if (fg == titleid) == present:
                return time.monotonic() - t0
            time.sleep(0.5)
        raise CompletionTimeout(f"foreground did not {'become' if present else 'leave'} {titleid}")

    def wait_app_exit(self, titleid, timeout=600, poll=1.0):
        """Wait for active, suspended and foreground references to disappear. A retained crash fails."""
        return self._wait_gone([titleid], timeout, poll)

    def _wait_gone(self, titles, timeout, poll):
        t0 = time.monotonic()
        while True:
            st = self.state()
            pending = []
            for title in titles:
                status = self.app_status(title, st)
                if status == "crashed":
                    raise AgentError(f"{title} crashed and its dialog is still present")
                if status != "exited":
                    pending.append(f"{title} {status}")
            if not pending:
                return time.monotonic() - t0
            left = t0 + timeout - time.monotonic()
            if left <= 0:
                raise CompletionTimeout(f"app exit timed out after {timeout} s: {', '.join(pending)}")
            time.sleep(min(left, poll))

    # ---------- input ----------
    def press(self, buttons, ms=120):
        return self.raw(f"press {buttons} {ms}", timeout=ms / 1000 + 10)

    def hold(self, buttons, ms):
        return self.raw(f"hold {buttons} {ms}")

    def release(self):
        return self.raw("release")

    def touch(self, x, y, ms=100, back=False):
        """Tap at screen pixel (x, y) (0..959, 0..543)."""
        return self.raw(f"touch {x} {y} {ms}" + (" back" if back else ""), timeout=ms / 1000 + 10)

    def swipe(self, x0, y0, x1, y1, ms=300, hold=50, back=False, pre=150):
        """Drag from (x0, y0) to (x1, y1) over ms, after resting pre ms on the start point."""
        return self.raw(f"swipe {x0} {y0} {x1} {y1} {ms} {hold} {pre}" + (" back" if back else ""),
                        timeout=(pre + ms + hold) / 1000 + 10)

    # ---------- screen ----------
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
            b = self.clone()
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

    def measure(self, on=None):
        """Measurement mode (agent log lines kept in RAM, not written to the card): on=True/False, or None to read."""
        if on is None:
            return json.loads(self.raw("measure status"))
        return self.raw("measure " + ("on" if on else "off"))

    # ---------- binary replies ----------
    def _binary(self, line, timeout=60):
        """Read-only binary command: (header dict, payload). Retried once on a new connection if the transfer
        breaks; a short payload is an error, never returned."""
        for attempt in (0, 1):
            with self._lock:
                try:
                    if not self.sock:
                        self.connect()
                    self._send_line(line, timeout)
                    head = self._read_line()
                    if not head.startswith("OK "):
                        raise AgentError(head)
                    n, info = head[3:].split(" ", 1)
                    n = int(n)
                    if n < 0 or n > 64 << 20:
                        raise AgentError(f"bad payload length {n}")
                    data = self.rfile.read(n)
                    self.io["cmd_in"] += len(data)
                    if len(data) != n:
                        raise ConnectionError(f"short payload {len(data)}/{n} (the agent aborts a capture whose "
                                              f"framebuffer changed owner or size)")
                    return json.loads(info), data
                except (OSError, ConnectionError, ValueError) as e:
                    self.close_conn()
                    if attempt:
                        raise CaptureError(f"{line}: {e}") from e

    def screenshot(self):
        """Return (info dict, RGBA bytes) of the whole screen."""
        info, data = self._binary("screenshot")
        if len(data) != info["w"] * info["h"] * 4:
            raise CaptureError(f"screenshot payload {len(data)} != {info['w']}x{info['h']}x4")
        return info, data

    def capture(self, x=None, y=None, w=None, h=None, step=1, layer=None):
        """Region capture (agent 0.4.0): returns (header, RGBA bytes of ow x oh pixels, end trailer). The header
        is checked against the payload length; the trailer says whether all strips came from one owner and
        geometry (otherwise CaptureError) and whether buffer flips happened in between ("mixed").
        layer (kernel API 10): "app" or "shell" for that display layer alone, "top" for SceShell's layer (its
        dialogs, notifications, menus) blended over the app's; None/"auto" is the agent's default."""
        if self.probe() < 2:
            raise CaptureError("capture needs agent 0.4.0")
        if layer not in (None, "auto", "app", "shell", "top"):
            raise ValueError(f"layer {layer!r}: auto, app, shell or top")
        line = "capture" + (f" {x} {y} {w} {h}" if x is not None else "") + (f" step {step}" if step != 1 else "")             + (f" layer {layer}" if layer else "")
        with self._lock:
            return self._capture(line)

    def _capture(self, line):
        for attempt in (0, 1):
            info, data = self._binary(line)
            try:
                end = self._read_line()
            except (OSError, ConnectionError) as e:
                self.close_conn()
                if attempt:
                    raise CaptureError(f"capture trailer lost: {e}") from e
                continue
            if not end.startswith("END "):
                self.close_conn()
                raise CaptureError(f"capture: bad trailer {end!r}")
            if end.startswith("END ERR"):
                raise CaptureError(end[4:])
            if len(data) != info["ow"] * info["oh"] * 4:
                raise CaptureError(f"capture payload {len(data)} != {info['ow']}x{info['oh']}x4")
            return info, data, json.loads(end[4:])

    def touchrec(self, action):
        """'start' / 'stop' -> entry count; 'get' -> list of decoded entries (see VWA_TOUCHREC_ENTRY)."""
        if action != "get":
            return int(self.raw(f"touchrec {action}"))
        info, data = self._binary("touchrec get")
        size = info["entry"]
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

    # ---------- lock screen ----------
    _sig = None

    @classmethod
    def lock_signature(cls):
        if cls._sig is None:
            with open(os.path.join(HERE, "lockscreen_sig.json")) as f:
                pts = json.load(f)["points"]
            xs, ys = [p[0] for p in pts], [p[1] for p in pts]
            cls._sig = (pts, (min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1))
        return cls._sig

    def lock_screen_showing(self, stats=None):
        """True if the lock screen is on screen: its peel corner matches lockscreen_sig.json. With agent 0.4.0
        only the signature's bounding box is captured (validated header, owner and payload length); 0.3.0 needs
        a full screenshot. `stats` (a dict) receives the bytes moved and the method used."""
        pts, (bx, by, bw, bh) = self.lock_signature()
        before = self.io["cmd_in"] + self.io["cmd_out"]
        if self.probe() >= 2 and self.caps().get("capture", {}).get("roi"):
            info, data, end = self.capture(bx, by, bw, bh)
            ok_owner = info.get("foreground") == "main" and info["w"] == 960 and info["format"] == 0
            px = lambda x, y: ((y - by) * bw + (x - bx)) * 4
            method = "roi"
        else:
            if self.state().get("foreground") != "main":
                if stats is not None:
                    stats.update(method="state", bytes=self.io["cmd_in"] + self.io["cmd_out"] - before)
                return False
            info, data = self.screenshot()
            ok_owner = info["w"] == 960
            px = lambda x, y: (y * 960 + x) * 4
            method = "full"
        result = False
        if ok_owner:
            diff = 0
            for x, y, r, g, b in pts:
                o = px(x, y)
                diff += max(abs(data[o] - r), abs(data[o + 1] - g), abs(data[o + 2] - b))
            result = diff / len(pts) < 20
        if stats is not None:
            stats.update(method=method, bytes=self.io["cmd_in"] + self.io["cmd_out"] - before)
        return result

    def unlock(self):
        """Peel the lock screen, but only if it is showing (a blind swipe on the home screen can
        open an app). Returns True if it unlocked, False if it was not locked.
        The display is woken first: the lock screen turns it off within seconds, the framebuffer then
        keeps its last picture (so the check below still sees the lock screen) and touches only wake it."""
        boot = self.settle()
        self.raw("screen on")
        time.sleep(1.5)
        if not self.lock_screen_showing():
            return False
        self.swipe(915, 130, 700, 475, 300, 50)   # path of a recorded real peel
        for _ in range(10):
            time.sleep(0.5)
            if not self.lock_screen_showing():
                # twice, a second apart: the peel animation can pass through dark frames
                if self.probe() >= 2 and self.system_dialog() and (time.sleep(1.0) or self.system_dialog()):
                    # A6 (audit 2026-12-14): the box is identified as the reboot message only for this
                    # client's own reboot, once, and only with nothing but the home screen behind it (a crash
                    # dialog has the same pixels). Anything else is reported, never dismissed.
                    own, self.rebooted_boot = bool(boot) and boot == self.rebooted_boot, None
                    if own and self._home_screen_only():
                        # The agent's reboot (scePowerRequestColdReset in SceShell) always leaves "did not power
                        # off correctly" behind the lock screen; a power-menu power-off does not. Keep a picture.
                        shot = os.path.join(tempfile.gettempdir(), f"vwa-postreboot-dialog-{boot[:8]}.png")
                        with contextlib.suppress(Exception):
                            self.screenshot_png(shot)
                        self.dismiss_dialog()
                        print(f"vwa: note: dismissed the message box left by this client's reboot ({shot})",
                              file=sys.stderr)
                    else:
                        print("vwa: note: a SceShell message box is showing (vwa.py dialog / Agent.dismiss_dialog())",
                              file=sys.stderr)
                self.close_conn()
                time.sleep(POST_PEEL_QUIET_S)
                return True
        raise AgentError("lock screen still showing after the swipe")

    def _home_screen_only(self):
        """True only when the state positively shows no app running, suspended or crashed."""
        try:
            st = self.state()
        except (OSError, AgentError):
            return False
        apps = st.get("apps")
        return (isinstance(apps, list) and not apps and st.get("apps_ret", 0) >= 0
                and st.get("foreground_state") not in ("crashed", "suspended") and not self.suspended(st))

    # ---------- boot ----------
    def _boot_mark(self):
        try:
            self.close_conn()
            self.probe()
            if self.proto >= 2:
                if isinstance(self.boot_id, str) and self.boot_id.strip():
                    return ("id", self.boot_id)
            elif self.proto == 1:
                up = self.state()["uptime_ms"]
                if self.proto == 1 and type(up) is int and up >= 0:
                    return ("uptime", up, time.monotonic())
        except (OSError, AgentError, KeyError, ValueError, TypeError):
            return None
        return None

    def _rebooted_since(self, mark):
        # Bound elapsed time by the *end* of the first query and *start* of
        # the second. Slow probes must not turn an unchanged uptime into proof.
        earliest = time.monotonic()
        after = self._boot_mark()
        if not mark or not after or mark[0] != after[0]:
            raise OutcomeUnknown("reboot: no comparable boot observations", line="reboot")
        if mark[0] == "id":
            return after[1] != mark[1]
        return after[1] < mark[1] or after[1] + 1 < (earliest - mark[2]) * 1000

    def reboot(self, wait=True, timeout=180):
        """With wait, require comparable boot IDs or legacy uptimes. Missing evidence raises OutcomeUnknown,
        an unchanged boot raises CompletionTimeout. A lost command reply alone is expected during reboot."""
        with self._lock:
            mark = self._boot_mark() if wait else None
            if wait and not mark:
                raise OutcomeUnknown("reboot not sent: initial boot observation unavailable",
                                     line="reboot", state="not-sent")
            try:
                ok, txt = self._mutate("reboot", None, resolve=False)   # never poll a console that is going down
                if not ok:
                    raise AgentError(txt)
            except OutcomeUnknown:
                pass
            self.close_conn()
        if wait:
            # Do not talk to the console during its first minute: both crashes seen so far (agent
            # 0.2.1) happened when commands arrived 20-30 s after boot, while SceShell starts up.
            time.sleep(BOOT_QUIET_S)
            try:
                t = self.wait_up(timeout)
            except (OSError, AgentError, KeyError, ValueError, TypeError) as exc:
                raise OutcomeUnknown(f"reboot: post-boot observation unavailable: {exc}", line="reboot") from exc
            if not self._rebooted_since(mark):
                raise CompletionTimeout("the agent answers but from the same boot: the reboot did not happen")
            self.rebooted_boot = self.settle()
            return t

    def settle(self):
        """Wait, without further commands, until the console has been up BOOT_SETTLE_S. Returns the boot ID."""
        st = self.state()
        up = st.get("uptime_ms")
        if isinstance(up, int) and 0 <= up < BOOT_SETTLE_S * 1000:
            self.close_conn()
            time.sleep(BOOT_SETTLE_S - up / 1000)
        return st.get("boot_id")

    def wait_up(self, timeout=180):
        """Wait until the agent answers ping; returns seconds waited."""
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            try:
                self.close_conn()
                self.ping()
                return time.monotonic() - t0
            except (OSError, ConnectionError, AgentError):
                time.sleep(3)
        raise CompletionTimeout(f"vwagent did not come back within {timeout} s")

    # ---------- files (FTP on 1338) ----------
    def ftp(self, attempts=None):
        """Logged-in FTP session (paired key if there is one). Retries: SceShell can briefly refuse the session
        buffer (seen while an app is starting), which closes the connection right after the greeting."""
        attempts = attempts or self.ftp_attempts
        for i in range(attempts):
            f = ftplib.FTP()
            f.encoding = "utf-8"    # also on Python 3.8
            put = f.putcmd
            f.putcmd = lambda line, _put=put, _h=self.host: (cmdlog(_h, "ftp>", op=_op_class(line, ftp=True)[0]),
                                                             _put(line))[1]
            try:
                cmdlog(self.host, "ftp-connect", port=self.ftp_port)
                f.connect(self.host, self.ftp_port, timeout=self.ftp_timeout)
                if self.key:
                    kid, sec = self.key
                    r = f.sendcmd(f"USER {kid}")
                    if not r.startswith("331 vwa1 "):
                        if self.proto != 1:
                            raise AgentError(f"FTP server does not offer key login: {r}")
                        f.sendcmd("PASS vwa")       # agent 0.3.0: no access control there
                        return f
                    sn, cn = r.split()[2], secrets.token_hex(16)
                    r = f.sendcmd(f"PASS vwa1:{cn}:{mac(sec, 'vwa1', 'ftp', sn, cn, kid)}")
                    if not hmac.compare_digest(r.split()[-1], mac(sec, "vwa1-proof", "ftp", sn, cn, kid)):
                        raise AgentError("FTP server did not prove it knows the key")
                else:
                    f.login()
                if self.own_token:
                    try:
                        f.sendcmd(f"SITE OWN {self.own_token}")
                    except ftplib.error_perm:
                        pass
                return f
            except (EOFError, ftplib.error_temp, ConnectionError, socket.timeout):
                try:
                    f.close()
                except OSError:
                    pass
                if i == attempts - 1:
                    raise
                time.sleep(1 + i)
            except Exception:
                f.close()
                raise

    @contextlib.contextmanager
    def ftp_batch(self, max_files=64):
        """Reuse a logged-in transfer connection in this thread, rotating after max_files operations.
        Use 'with a.ftp_batch(): ...' around calls to upload/put/download/get. Raw ftp() stays independent."""
        if not isinstance(max_files, int) or max_files < 1:
            raise ValueError("max_files must be a positive integer")
        worker = self._ftp_worker
        if hasattr(worker, "limit"):
            raise AgentError("nested FTP batch")
        worker.limit, worker.session = max_files, None
        try:
            yield self
        finally:
            if worker.session:
                worker.session.close()
            worker.__dict__.clear()

    @contextlib.contextmanager
    def _transfer_ftp(self):
        worker = self._ftp_worker
        if not hasattr(worker, "limit"):
            with contextlib.closing(self.ftp()) as f:
                yield f
            return
        if getattr(worker, "busy", False):
            raise AgentError("FTP batch already transferring a file")
        identity = (self.host, self.ftp_port, self.key, self.own_token, self.ftp_timeout)
        if worker.session and worker.identity != identity:
            worker.session.close()
            worker.session = None
        if not worker.session:
            worker.session, worker.identity, worker.left = self.ftp(), identity, worker.limit
        worker.left -= 1
        worker.busy = True
        try:
            yield worker.session
        except BaseException:
            worker.left = 0  # a failed transfer may leave an unread reply or a server reservation
            raise
        finally:
            worker.busy = False
            if not worker.left:
                worker.session.close()
                worker.session = None

    def ftp_features(self, f):
        if getattr(f, "_vwa_features_sock", None) is f.sock and f.sock is not None:
            return f._vwa_features
        try:
            features = f.sendcmd("FEAT")
        except ftplib.error_perm as e:
            if not str(e).startswith(("500", "502", "504")):
                raise
            features = ""
        f._vwa_features_sock, f._vwa_features = f.sock, features
        return features

    def remote_hash(self, f, remote, offset=None, length=0, *, size=None):
        """SHA-256 hex of a remote file (or a range) computed on the console; None if the agent has no HASH."""
        if not length and size is None:
            with contextlib.suppress(ftplib.error_perm):
                size = f.size(remote)
        try:
            with _verification_timeout(f, length or size):
                r = f.sendcmd(f"HASH {remote}") if offset is None else f.sendcmd(f"SITE HASH {offset} {length} {remote}")
        except ftplib.error_perm as e:
            if str(e).startswith(("500", "502", "504")):
                return None
            raise
        fields = r.split()
        if len(fields) < 4 or fields[:2] != ["213", "SHA-256"] or not re.fullmatch("[0-9a-fA-F]{64}", fields[3]):
            raise AgentError(f"unexpected HASH reply: {r}")
        start = offset or 0
        end = start + length if offset is not None and length else size
        bounds = re.fullmatch(r"([0-9]{1,20})-([0-9]{1,20})", fields[2])
        if (not bounds or int(bounds[1]) != start or int(bounds[2]) < start
                or (end is not None and int(bounds[2]) != end)):
            raise AgentError(f"unexpected HASH range: {r}")
        return fields[3].lower()

    def get(self, remote, local=None):
        """Download a file and return its bytes; with `local`, it is streamed to disk (see download) and the
        bytes are read back from there."""
        if local:
            with _destination_lock(os.path.normcase(os.path.realpath(local))):
                self._download(remote, local, True, None, None, _TransferTimes())
                with open(local, "rb") as f:
                    return f.read()
        for attempt in (0, 1):
            buf = io.BytesIO()
            try:
                with self._transfer_ftp() as f:
                    f.retrbinary(f"RETR {remote}", buf.write, blocksize=65536)
                self.io["ftp_in"] += buf.tell()
                return buf.getvalue()
            except (OSError, EOFError, ftplib.error_temp) as exc:
                if attempt:
                    raise
                if isinstance(exc, ftplib.error_temp) and str(exc).startswith("450"):
                    time.sleep(0.05)

    def download(self, remote, local, resume=True, attempts=None, progress=None):
        """Stream to a resumable sibling file, then atomically replace local after SHA-256 or legacy size
        verification. Concurrent writers to the same local destination are rejected. timings_s includes
        verification of the prefix and local file, remote confirmation and local publication."""
        times = _TransferTimes()
        with _destination_lock(os.path.normcase(os.path.realpath(local))):
            result = self._download(remote, local, resume, attempts, progress, times)
        result["timings_s"] = times.seconds()
        return result

    def _download(self, remote, local, resume, attempts, progress, times):
        source = f"{self.host}:{self.ftp_port}/{remote}"
        token = hashlib.sha256(source.encode() + b"\0" + os.fsencode(os.path.basename(local))).hexdigest()[:24]
        part = os.path.join(os.path.dirname(local), f".vwa-{token}.part")
        attempts = attempts or self.transfer_attempts
        moved, last = 0, None
        ranges = []
        for attempt in range(attempts):
            try:
                with self._transfer_ftp() as f:
                    has_hash = "HASH" in self.ftp_features(f)
                    size = f.size(remote)
                    off = os.path.getsize(part) if resume and os.path.exists(part) else 0
                    if off > size:
                        off = 0
                    if off and has_hash:
                        with times.phase("verify"):
                            if self.remote_hash(f, remote, 0, off) != file_sha256(part, off):
                                off = 0          # the prefix we have is not the file's: start again
                    if off and not has_hash:
                        off = 0          # 0.3.0: cannot check a prefix
                    with times.phase("payload"), open(part, "r+b" if off else "wb") as o:
                        o.seek(off)
                        o.truncate()
                        ranges.append([off, off])

                        def w(b):
                            nonlocal moved
                            o.write(b)
                            moved += len(b)
                            ranges[-1][1] += len(b)
                            self.io["ftp_in"] += len(b)
                            if progress:
                                progress(min(ranges[-1][1], size), size)
                        f.retrbinary(f"RETR {remote}", w, blocksize=65536, rest=off or None)
                    with times.phase("verify"):
                        got = os.path.getsize(part)
                        if got != size:
                            raise ConnectionError(f"download ended at {got}/{size}")
                        sha = file_sha256(part)
                    if has_hash:
                        with times.phase("confirm"):
                            if self.remote_hash(f, remote, size=size) != sha:
                                os.remove(part)
                                raise ConnectionError("SHA-256 differs from the console's: the file changed or was damaged")
                with times.phase("publish"):
                    os.replace(part, local)
                return {"bytes": size, "moved": moved, "repeated_bytes": _repeated_bytes(ranges), "sha256": sha,
                        "attempts": attempt + 1, "verified": "sha256" if has_hash else "size"}
            except (OSError, EOFError, ftplib.error_temp) as e:
                last = e
                if attempt + 1 < attempts:
                    time.sleep(min(1 + attempt, 5))
        raise AgentError(f"download {remote}: failed after {attempts} attempts: {last}")

    def _published_matches(self, f, remote, size, sha, has_hash):
        """Reconcile a lost publication reply. Equal length alone is never sufficient."""
        if size_if_present(f, remote) != size:
            return False
        if has_hash:
            return self.remote_hash(f, remote, size=size) == sha
        return readback_sha256(f, remote, self.io) == sha

    def _remote_sha(self, f, remote, size, has_hash):
        """Digest of a remote file: the server's HASH, or the bytes streamed back (never SIZE alone)."""
        if has_hash:
            return self.remote_hash(f, remote, size=size)
        return readback_sha256(f, remote, self.io)

    def upload(self, src, remote, resume=True, attempts=None, progress=None, expect_sha=None):
        """Stream a path or bytes, verifying a saved prefix before resume. New agents reserve the destination
        and publish the persisted bytes under a digest check. Older agents use .part and SITE PUBLISH or rename.
        Progress reports the current position, while moved includes bytes resent on retries. timings_s
        includes all attempts. The publish round trip includes the server's hash during COMMIT.
        expect_sha: the intended SHA-256 (e.g. from a build manifest); a source with other bytes is refused before
        anything is sent. Staged and final bytes are verified by the server's HASH or a streamed readback."""
        times = _TransferTimes()
        if not remote or any(c in remote for c in "\r\n\0") or len(("/" + remote.lstrip("/")).encode()) > 511:
            raise AgentError(f"invalid or overlong FTP destination: {remote!r}")
        # Also coordinate host workers talking to older servers that lack a reservation protocol.
        _, target = _ftp_path(remote)
        with _destination_lock(f"{self.host.lower()}:{self.ftp_port}/{target.decode()}"):
            result = self._upload(src, remote, resume, attempts or self.transfer_attempts, progress, times, expect_sha)
        result["timings_s"] = times.seconds()
        return result

    def _upload(self, src, remote, resume, attempts, progress, times, expect_sha=None):
        with times.phase("verify"):
            if isinstance(src, (bytes, bytearray, memoryview)):
                data = bytes(src)
                size, sha = len(data), hashlib.sha256(data).hexdigest()
                opener = lambda: io.BytesIO(data)
            else:
                # a source that changes after hashing is caught by the staged and final digest checks
                size, sha = os.path.getsize(src), file_sha256(src)
                opener = lambda: open(src, "rb")
        if expect_sha and sha != expect_sha.lower():
            raise AgentError(f"{remote}: source SHA-256 {sha[:16]} differs from the intended {expect_sha[:16]}; "
                             f"nothing sent")
        moved, off, last = 0, 0, None
        ranges = []
        uncertain = False
        for attempt in range(attempts + 1):
            # Allow one last read-only confirmation even when there is no retransmission budget left.
            if attempt == attempts and not uncertain:
                break
            try:
                with self._transfer_ftp() as f:
                    feat = self.ftp_features(f)
                    has_hash, has_pub = "HASH" in feat, "SITE PUBLISH" in feat
                    staged = "SITE STAGE" in feat and "SITE COMMIT" in feat
                    part = remote + ".part"
                    publish = f"SITE PUBLISH {part} {remote} {sha}"
                    if staged:
                        part = _stage(f, remote, sha)
                        publish = f"SITE COMMIT {sha}"
                    elif has_pub:
                        if " " in remote or len(publish.encode()) > 575:
                            raise AgentError("destination contains spaces or exceeds the legacy SITE PUBLISH limit")
                    elif len(("/" + remote.lstrip("/") + ".vwaold").encode()) > 511:
                        raise AgentError("destination too long for legacy publication")

                    if uncertain:
                        with times.phase("confirm"):
                            matched = self._published_matches(f, remote, size, sha, has_hash)
                        if matched or attempt == attempts:
                            if staged:
                                f.sendcmd("SITE UNSTAGE")
                            if not matched:
                                if not staged and size_if_present(f, remote + ".vwaold") is not None:
                                    raise RecoveryNeeded(f"{remote}: check the interrupted replacement and recover "
                                                         f"{remote}.vwaold", [remote, remote + ".vwaold"])
                                break
                            return {"bytes": size, "moved": moved, "resumed_from": off, "sha256": sha,
                                    "repeated_bytes": _repeated_bytes(ranges), "attempts": attempt + 1,
                                    "verified": "sha256" if staged or has_hash else "sha256-readback",
                                    "reconciled": True}
                        uncertain = False

                    if not staged and size_if_present(f, remote + ".vwaold") is not None:
                        raise RecoveryNeeded(f"{remote}: recover existing {remote}.vwaold before uploading",
                                             [remote, remote + ".vwaold"])
                    off = 0
                    if resume and has_hash:
                        with times.phase("verify"):
                            have = size_if_present(f, part)
                            if have and have <= size:
                                expected = sha if have == size else bytes_sha256(opener, have)
                                if self.remote_hash(f, part, 0, have) == expected:
                                    off = have
                    with opener() as fp:
                        fp.seek(off)
                        ranges.append([off, off])

                        def cb(b):
                            nonlocal moved
                            moved += len(b)
                            ranges[-1][1] += len(b)
                            self.io["ftp_out"] += len(b)
                            if progress:
                                progress(min(ranges[-1][1], size), size)
                        if size and off == size:
                            if progress:
                                progress(size, size)
                        else:
                            try:
                                with times.phase("payload"):
                                    f.storbinary(f"STOR {part}", fp, blocksize=65536, callback=cb, rest=off or None)
                            except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
                                # A full card can reset the data socket before ftplib reads the control
                                # channel's 452. Check for that reply before discarding the connection.
                                with contextlib.suppress(OSError, EOFError):
                                    f.sock.settimeout(min(1, self.ftp_timeout or 1))
                                    f.getresp()
                                raise
                    with times.phase("verify"):
                        if f.size(part) != size:
                            raise ConnectionError(f"{part}: size differs after the transfer")
                        # the staged copy must be the intended bytes before anything is moved aside; a server
                        # without HASH is read back (SITE COMMIT servers check the digest themselves)
                        if not staged and self._remote_sha(f, part, size, has_hash) != sha:
                            ftp_delete(f, part)
                            raise ConnectionError(f"{part}: SHA-256 differs after the transfer")

                    uncertain = True
                    if staged or has_pub:
                        try:
                            with times.phase("publish"), _verification_timeout(f, size):
                                reply = f.sendcmd(publish)
                        except ftplib.error_perm as e:
                            if not staged or not str(e).startswith("554 SHA-256 mismatch"):
                                raise
                            uncertain = False
                            ftp_delete(f, part)
                            raise ConnectionError(f"{part}: SHA-256 differs after the transfer") from e
                        if staged and reply != f"250 {sha}":
                            raise AgentError(f"unexpected SITE COMMIT confirmation: {reply}")
                    else:
                        with times.phase("publish"):
                            saved_old = legacy_publish(f, part, remote, self.ftp)
                    old = remote + ".vwaold" if not staged and not has_pub and saved_old else None
                    with times.phase("confirm"):
                        # final bytes against the intended digest: HASH where offered, else a streamed readback.
                        # SIZE alone never releases the previous version.
                        # (SITE COMMIT: the server hashed the closed file, echoed the digest checked above and
                        # renamed it in one step, so its digest is the final one)
                        if f.size(remote) != size or (not staged and self._remote_sha(f, remote, size, has_hash) != sha):
                            uncertain = False
                            raise RecoveryNeeded(f"{remote}: published file does not match the intended SHA-256"
                                                 + (f"; previous version kept at {old}" if old else ""),
                                                 [remote] + ([old] if old else []))
                    left = None
                    if old:
                        with times.phase("publish"):
                            left = self._discard_rollback(f, old)
                result = {"bytes": size, "moved": moved, "resumed_from": off, "sha256": sha,
                          "repeated_bytes": _repeated_bytes(ranges), "attempts": attempt + 1,
                          "verified": "sha256" if staged or has_hash else "sha256-readback"}
                if left:
                    result["rollback_left"] = left
                return result
            except ftplib.error_temp as e:
                if str(e).startswith("452"):
                    raise StorageFull(f"{remote}: {e}") from e
                last = e
            except (OSError, EOFError) as e:
                last = e
            if attempt + 1 < attempts:
                time.sleep(min(1 + attempt, 5))
        raise AgentError(f"upload {remote}: failed after {attempts} attempts: {last}")

    def _discard_rollback(self, f, old):
        """Remove a rollback copy after the new file was verified. A refusal or lost reply leaves it in place
        (returned, so the caller can report it); a lost reply is reconciled on a new connection, not re-sent."""
        try:
            ftp_delete(f, old)
            return None
        except (ftplib.error_perm, ftplib.error_temp):
            return old
        except LOST_REPLY:
            try:
                with contextlib.closing(self.ftp()) as clean:
                    return None if size_if_present(clean, old) is None else old
            except ftplib.all_errors:
                return old

    def put(self, local_or_bytes, remote):
        """Upload a file (path) or bytes; returns the size. Streams and verifies (see upload)."""
        return self.upload(local_or_bytes, remote)["bytes"]

    def file_hash(self, remote):
        with self.ftp() as f:
            return _read_metadata(lambda: self.remote_hash(f, remote))

    def exists(self, remote):
        with self.ftp() as f:
            return _read_metadata(lambda: size_if_present(f, remote)) is not None

    def rm(self, remote):
        """Delete one file. A refusal raises (error_perm: missing or denied, see ftp_failure). A lost reply is
        reconciled on a new connection and never re-sent: confirmed absent -> success, else OutcomeUnknown."""
        try:
            with self.ftp() as f:
                return ftp_delete(f, remote)
        except (ftplib.error_perm, ftplib.error_temp):
            raise
        except LOST_REPLY as e:
            try:
                with self.ftp() as f:
                    gone = size_if_present(f, remote) is None
            except ftplib.all_errors as e2:
                raise OutcomeUnknown(f"DELE {remote}: reply lost and the file could not be checked ({type(e2).__name__})",
                                     line="DELE", state="unconfirmed") from e
            if not gone:
                raise OutcomeUnknown(f"DELE {remote}: reply lost and the file is still there; not re-sent",
                                     line="DELE", state="present") from e
            return "reconciled: deleted"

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
            status = f.retrlines(f"LIST {remote}", lines.append)
            if not re.match(r"(?:226|250)(?: |$)", status):
                raise ftplib.error_reply(f"Unexpected LIST completion for {remote}: {status}")
        out, seen = [], set()
        for line in lines:
            row = _LIST_ROW.fullmatch(line)
            if not row:
                raise ftplib.error_proto(f"Invalid LIST entry for {remote}: {line!r}")
            kind, size, name = row.groups()
            if int(size) >= 1 << 64:
                raise ftplib.error_proto(f"Invalid LIST size for {remote}: {size}")
            if name in seen or "/" in name or "\\" in name or "\0" in name:
                raise ftplib.error_proto(f"Invalid or duplicate LIST name for {remote}: {name!r}")
            seen.add(name)
            out.append(dict(name=name, dir=kind == "d", size=int(size)))
        return out

    def wait_file(self, remote, timeout=600, poll=2.0):
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            if self.exists(remote):
                return time.monotonic() - t0
            time.sleep(poll)
        raise CompletionTimeout(f"{remote} did not appear within {timeout} s")


def legacy_publish(f, part, remote, reconnect):
    """Move the previous version aside until the caller has confirmed the new file.
    Never delete a pre-existing rollback or retry a rename whose reply was lost."""
    old = remote + ".vwaold"
    had = size_if_present(f, remote) is not None
    if had:
        f.rename(remote, old)
    try:
        f.rename(part, remote)
    except (ftplib.error_perm, ftplib.error_temp):
        if had:
            # Old VitaShell builds may queue a spurious second reply after a failed RNTO.
            try:
                with contextlib.closing(reconnect()) as clean:
                    if size_if_present(clean, remote) is not None:
                        raise RecoveryNeeded(f"{remote}: both versions present, check {old}", [remote, old])
                    clean.rename(old, remote)
            except ftplib.all_errors as exc:
                raise RecoveryNeeded(f"{remote}: rollback unconfirmed ({type(exc).__name__}), check {old}",
                                     [remote, old]) from exc
        raise
    return had


def file_sha256(path, limit=None):
    h = hashlib.sha256()
    left = limit
    with open(path, "rb") as f:
        while True:
            n = 1 << 20 if left is None else min(1 << 20, left)
            if n == 0:
                break
            b = f.read(n)
            if not b:
                break
            h.update(b)
            if left is not None:
                left -= len(b)
    return h.hexdigest()


def bytes_sha256(opener, limit):
    h = hashlib.sha256()
    with opener() as f:
        left = limit
        while left:
            b = f.read(min(1 << 20, left))
            if not b:
                break
            h.update(b)
            left -= len(b)
    return h.hexdigest()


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


# ---------- jobs: bounded, resumable test runs (no general remote shell) ----------
JOB_OPS = {"upload", "launch", "wait_file", "wait_exit", "wait_foreground", "collect", "close", "screenshot", "press",
           "sleep"}
JOB_MAX_STEPS, JOB_MAX_WAIT = 64, 4 * 3600


class JobError(AgentError):
    pass


def _job_remote_ok(p):
    return isinstance(p, str) and p.startswith("/ux0:/") and "/../" not in p + "/" and not p.lower().startswith(
        ("/ux0:/tai", "/ux0:/data/vwagent"))


def validate_job(spec):
    steps = spec.get("steps")
    if not isinstance(steps, list) or not 0 < len(steps) <= JOB_MAX_STEPS:
        raise JobError(f"a job has 1..{JOB_MAX_STEPS} steps")
    for i, s in enumerate(steps):
        op = s.get("op")
        if op not in JOB_OPS:
            raise JobError(f"step {i}: unknown op {op!r} (allowed: {', '.join(sorted(JOB_OPS))})")
        rk = {"upload": "dst", "wait_file": "path", "collect": "src"}.get(op)
        if rk and not _job_remote_ok(s.get(rk)):
            raise JobError(f"step {i}: remote path {s.get(rk)!r} must be under /ux0:/ (not tai or the agent's data)")
        if not 0 <= float(s.get("timeout", 0)) <= JOB_MAX_WAIT:
            raise JobError(f"step {i}: timeout must be 0..{JOB_MAX_WAIT} s")
    return steps


def _error_meta(e):
    """What a journal keeps of an error: its class and the agent's E_ code, never message or reply text (A4)."""
    code = e.code if isinstance(e, AgentError) else None
    state = getattr(e, "state", None)
    return " ".join([type(e).__name__] + [x for x in (code, state) if isinstance(x, str) and _META_VALUE.fullmatch(x)])


class Job:
    """Runs a JSON job spec step by step and keeps a journal (JSON, rewritten atomically after each event), so an
    interrupted run can be resumed: finished steps are skipped, uploads resume, and a mutation whose outcome was
    not confirmed is checked against the console's state, never blindly repeated (--retry-unknown to force).
    A launch or close the agent acknowledged is recorded as "accepted" at once; if its completion is not seen
    (timeout, lost observation) it stays "accepted", is never sent again (not even with --retry-unknown) and
    is resolved only by positive app-enumeration evidence. "failed" means a confirmed refusal (nothing ran)."""

    def __init__(self, agent, spec, journal_path, retry_unknown=False, out=print):
        self.a, self.spec, self.jp, self.retry_unknown, self.out = agent, spec, journal_path, retry_unknown, out
        self.steps = validate_job(spec)
        self.j = {"job": spec.get("name", "job"), "steps": [{} for _ in self.steps], "events": []}
        if os.path.exists(journal_path):
            with open(journal_path) as f:
                old = json.load(f)
            if old.get("spec_sha") == self._spec_sha():
                self.j = old
        self.j["spec_sha"] = self._spec_sha()

    def _spec_sha(self):
        return hashlib.sha256(json.dumps(self.spec, sort_keys=True).encode()).hexdigest()[:16]

    def _save(self):
        tmp = self.jp + ".tmp"
        with open(tmp, "w") as f:
            json.dump(self.j, f, indent=1)
        os.replace(tmp, self.jp)

    def _event(self, i, status, **kw):
        ev = dict(t=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), step=i, status=status, **kw)
        self.j["events"].append(ev)
        self.j["events"] = self.j["events"][-500:]
        self.j["steps"][i].update(status=status, **kw)
        self._save()
        self.out(json.dumps(ev))

    def run(self):
        for i, s in enumerate(self.steps):
            st = self.j["steps"][i].get("status")
            if st == "done":
                continue
            if st == "accepted":
                if self._confirmed(s):
                    self._event(i, "done", note="completion confirmed from the console's app enumeration")
                    continue
                self._event(i, "accepted", note="acknowledged by the agent, completion not observed; not sent again")
                raise JobError(f"step {i} ({s['op']}): accepted, completion still not confirmed")
            if st in ("started", "unknown") and s["op"] in ("launch", "close", "press"):
                if self._confirmed(s):
                    self._event(i, "done", note="confirmed from the console's state after an interruption")
                    continue
                if not self.retry_unknown:
                    self._event(i, "unknown", error="the step was interrupted and its effect is not visible; "
                                                    "re-run with --retry-unknown to send it again")
                    raise JobError(f"step {i} ({s['op']}): outcome unknown")
            self._event(i, "started", op=s["op"])
            acked = []

            def accepted(reply, i=i):
                acked.append(True)
                self._event(i, "accepted")
            try:
                res = self._do(s, accepted)
            except OutcomeUnknown as e:
                self._event(i, "unknown", error=_error_meta(e))
                raise JobError(f"step {i} ({s['op']}): {e}") from e
            except (AgentError, OSError, *ftplib.all_errors) as e:
                # after an acknowledgement a timeout or lost observation says nothing about the effect
                self._event(i, "accepted" if acked else "failed", error=_error_meta(e))
                raise JobError(f"step {i} ({s['op']}): {e}") from e
            self._event(i, "done", result="acknowledged" if isinstance(res, str) else res)
        self.j["io"] = dict(self.a.io)
        self._save()
        return self.j

    def _confirmed(self, s):
        """Positive evidence only: a successful app enumeration that shows the expected effect."""
        try:
            if s["op"] == "launch":
                st = self.a.state()
                return st.get("apps_ret", 0) >= 0 and any(x.get("titleid") == s["titleid"] for x in st["apps"])
            if s["op"] == "close":
                st = self.a.state()
                if s.get("titleid"):
                    return self.a.app_status(s["titleid"], st) == "exited"
                return (not st["apps"] and st.get("apps_ret", 0) >= 0 and not self.a.suspended(st)
                        and st.get("foreground") in (None, "", "main"))
        except (AgentError, OSError):
            pass
        return False

    def _do(self, s, accepted=None):
        a, op, to = self.a, s["op"], float(s.get("timeout", 60))
        if op == "upload":
            return a.upload(s["src"], s["dst"])
        if op == "collect":
            return a.download(s["src"], s["dst"])
        if op == "launch":
            return a.launch(s["titleid"], s.get("keep", False), wait=to, accepted=accepted)
        if op == "close":
            return a.close(s.get("titleid", ""), wait=to, accepted=accepted)
        if op == "press":
            return a.press(s["buttons"], int(s.get("ms", 120)))
        if op == "wait_file":
            return round(a.wait_file(s["path"], to, float(s.get("poll", 2))), 1)
        if op == "wait_exit":
            return round(a.wait_app_exit(s["titleid"], to), 1)
        if op == "wait_foreground":
            return round(a.wait_foreground(s["titleid"], to), 1)
        if op == "screenshot":
            return a.screenshot_png(s["dst"])
        if op == "sleep":
            time.sleep(min(to, JOB_MAX_WAIT))
            return to


def main(argv):
    host, key = DEFAULT_HOST, None
    while argv and argv[0] in ("--host", "--key", "--key-file"):
        if argv[0] == "--host":
            host = argv[1]
        elif argv[0] == "--key":
            key = load_key(argv[1])
        else:
            os.environ["VWA_KEY_FILE"] = argv[1]
        argv = argv[2:]
    if not argv:
        print(__doc__)
        return 2
    a = Agent(host, key=key)
    cmd, args = argv[0], argv[1:]
    if cmd == "ping":
        print(a.ping())
    elif cmd == "hello":
        a.probe()
        print(json.dumps(a.info, indent=1) if a.info else "agent 0.3.0 (protocol 1): no hello")
    elif cmd in ("state", "stats"):
        print(json.dumps(getattr(a, cmd)(), indent=1))
    elif cmd == "caps":
        print(json.dumps(a.caps(), indent=1))
    elif cmd == "fbdiag":
        print(json.dumps(a.fbdiag([int(p, 0) for p in args]), indent=1))
    elif cmd == "screenshot":
        out = args[0] if args else time.strftime("vita_%Y%m%d_%H%M%S.png")
        info = a.screenshot_png(out)
        print(out, info)
        if a.crashed():
            print("note: a crashed app holds the screen under SceShell's crash dialog"
                  + ("" if info.get("overlay_pid") else " (not in this capture: agent kernel API < 10)")
                  + "; `vwa.py close` dismisses it.")
    elif cmd == "dialog":
        if args and args[0] == "dismiss":
            print("dismissed" if a.dismiss_dialog() else "no dialog")
        else:
            print("dialog" if a.system_dialog() else "no dialog")
    elif cmd == "capture":
        layer = None
        if "--layer" in args:
            i = args.index("--layer")
            layer = args[i + 1]
            args = args[:i] + args[i + 2:]
        x, y, w, h = map(int, args[:4])
        step = int(args[4]) if len(args) > 4 and args[4].isdigit() else 1
        info, data, end = a.capture(x, y, w, h, step, layer=layer)
        if args[-1].endswith(".png"):
            write_png(args[-1], info["ow"], info["oh"], data)
        print(json.dumps({"header": info, "end": end, "bytes": len(data)}))
    elif cmd == "launch":
        print(a.launch(args[0], len(args) > 1 and args[1] == "keep"))
    elif cmd == "close":
        print(a.close(args[0] if args else ""))
    elif cmd == "running":
        print(" ".join(a.running()))
    elif cmd == "press":
        print(a.press(args[0], int(args[1]) if len(args) > 1 else 120))
    elif cmd == "hold":
        print(a.hold(args[0], int(args[1])))
    elif cmd == "touch":
        print(a.touch(*map(int, args[:3])))
    elif cmd == "swipe":
        print(a.swipe(*map(int, args[:6])))
    elif cmd == "locked":
        st = {}
        print(a.lock_screen_showing(st), st)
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
        print("rebooting" if r is None else f"back after {r + BOOT_QUIET_S:.0f} s (new boot confirmed)")
    elif cmd == "wait-up":
        print(f"up after {a.wait_up(int(args[0]) if args else 180):.0f} s")
    elif cmd in ("disable", "enable", "keys"):
        print(a.raw(cmd))
    elif cmd == "measure":
        print(a.measure(None if not args or args[0] == "status" else args[0] == "on"))
    elif cmd in ("own", "req", "revoke", "authmode"):
        print(a.raw(" ".join([cmd] + args)))
    elif cmd == "pair":
        save = None
        if "--save" in args:
            k = args.index("--save")
            save, args = args[k + 1], args[:k] + args[k + 2:]
        j = json.loads(a.raw("pair " + " ".join(args)))
        line = f"{j['id']}:{j['secret']}"
        if save:
            fd = os.open(save, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w") as f:
                f.write(line + "\n")
            print(f"paired {j['id']} ({j['scopes']}); key saved to {save}")
        else:
            print(line)
    elif cmd == "log-tail":
        txt = a.get("/ux0:/data/vwagent/log.txt").decode(errors="replace").splitlines()
        print("\n".join(txt[-int(args[0] if args else 30):]))
    elif cmd == "ls":
        for e in a.ls(args[0] if args else "/"):
            print(("d " if e["dir"] else "  ") + f"{e['size']:>12} {e['name']}")
    elif cmd == "get":
        local = args[1] if len(args) > 1 else os.path.basename(args[0])
        print(json.dumps(a.download(args[0], local)))
    elif cmd == "put":
        print(json.dumps(a.upload(args[0], args[1])))
    elif cmd == "hash":
        print(a.file_hash(args[0]))
    elif cmd == "rm":
        a.rm(args[0])
    elif cmd == "mkdir":
        a.mkdir(args[0])
    elif cmd == "job":
        if args[0] == "status":
            with open(args[1]) as f:
                j = json.load(f)
            for i, s in enumerate(j["steps"]):
                print(i, s.get("status", "pending"), s.get("op", ""), s.get("error", ""))
            return 0
        spec_path = args[1]
        with open(spec_path) as f:
            spec = json.load(f)
        jp = args[args.index("--journal") + 1] if "--journal" in args else spec_path + ".journal.json"
        Job(a, spec, jp, retry_unknown="--retry-unknown" in args).run()
    elif cmd == "raw":
        print(a.raw(" ".join(args)))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except OutcomeUnknown as e:
        print(f"outcome unknown: {e}", file=sys.stderr)
        sys.exit(3)
    except (AgentError, TimeoutError, OSError, *ftplib.all_errors) as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
