"""Python port of common/ldrrec.h: the vwagent A/B update record and the loader's boot decision.

Used by install.py (to write the first record during a migration and to read the state over FTP) and by the
mock console in tests/py (to simulate the loader at each simulated boot). tests/py/test_vwaldr.py checks this
port against vectors written by the C tests (out/tests/ldr_vectors.txt), so both sides agree byte for byte.
"""
import zlib
from dataclasses import dataclass, field, replace
from typing import List, Optional

MAX_TRIES = 1
REASONS = {1: "no-record", 2: "active", 3: "trying-pending", 4: "rollback-unconfirmed", 5: "rollback-bad-slot",
           6: "active-damaged-using-other", 7: "nothing-valid", 8: "try-not-recorded-using-active"}


@dataclass
class Sums:
    ksize: int = 0
    kcrc: int = 0
    usize: int = 0
    ucrc: int = 0
    set: bool = False

    @staticmethod
    def of(kdata: bytes, udata: bytes) -> "Sums":
        return Sums(len(kdata), zlib.crc32(kdata) & 0xFFFFFFFF, len(udata), zlib.crc32(udata) & 0xFFFFFFFF, True)

    def arg(self) -> str:   # "update stage" argument form
        return f"{self.ksize}:{self.kcrc:08x} {self.usize}:{self.ucrc:08x}"


@dataclass
class Rec:
    seq: int = 0
    active: str = "a"
    pending: str = "-"
    tries: int = 0
    failed: str = "-"
    slot: List[Sums] = field(default_factory=lambda: [Sums(), Sums()])

    def copy(self) -> "Rec":
        return replace(self, slot=[replace(self.slot[0]), replace(self.slot[1])])


def fmt(r: Rec) -> bytes:
    def sums(s):
        return "-" if not s.set else f"{s.ksize}:{s.kcrc:08x},{s.usize}:{s.ucrc:08x}"
    body = (f"vwaldr1 seq={r.seq} active={r.active} pending={r.pending} tries={r.tries} failed={r.failed} "
            f"a={sums(r.slot[0])} b={sums(r.slot[1])}").encode()
    return body + b" crc=%08x\n" % (zlib.crc32(body) & 0xFFFFFFFF)


def parse(buf: bytes) -> Optional[Rec]:
    t = buf.rstrip(b"\r\n\x00")
    if len(t) < 14 or t[-13:-8] != b" crc=":
        return None
    body, crc = t[:-13], t[-8:]
    if not all(c in b"0123456789abcdef" for c in crc) or int(crc, 16) != zlib.crc32(body) & 0xFFFFFFFF:
        return None
    try:
        parts = body.decode("ascii").split(" ")
    except UnicodeDecodeError:
        return None
    keys = ["vwaldr1", "seq", "active", "pending", "tries", "failed", "a", "b"]
    if len(parts) != 8 or parts[0] != "vwaldr1":
        return None
    kv = {}
    for k, p in zip(keys[1:], parts[1:]):
        if not p.startswith(k + "="):
            return None
        kv[k] = p[len(k) + 1:]

    def num(s, hexa=False):
        ok = "0123456789abcdef" if hexa else "0123456789"
        if not s or any(c not in ok for c in s) or (hexa and len(s) != 8) or (not hexa and len(s) > 11):
            raise ValueError(s)
        v = int(s, 16 if hexa else 10)
        if v > 0xFFFFFFFF:
            raise ValueError(s)
        return v
    try:
        r = Rec(seq=num(kv["seq"]), active=kv["active"], pending=kv["pending"], tries=num(kv["tries"]), failed=kv["failed"])
        if r.active not in ("a", "b") or r.pending not in ("a", "b", "-") or r.failed not in ("a", "b", "-"):
            return None
        for i, k in enumerate("ab"):
            v = kv[k]
            if v == "-":
                continue
            ks, us = v.split(",")
            a1, a2 = ks.split(":")
            b1, b2 = us.split(":")
            r.slot[i] = Sums(num(a1), num(a2, True), num(b1), num(b2, True), True)
    except ValueError:
        return None
    if r.pending == r.active:
        return None
    return r


def pick(recs: List[Optional[Rec]]) -> int:
    v0, v1 = recs[0] is not None, recs[1] is not None
    if v0 and v1:
        return 1 if recs[1].seq > recs[0].seq else 0
    return 0 if v0 else 1 if v1 else -1


def idx(c: str) -> int:
    return {"a": 0, "b": 1}.get(c, -1)


def decide(r: Optional[Rec], ok: List[bool]):
    """-> (slot or '', write, reason string, updated record). r is modified in a copy."""
    if r is None:
        return ("a" if ok[0] else "b" if ok[1] else ""), False, "no-record", None
    r = r.copy()
    act, pen = idx(r.active), idx(r.pending)
    write = False
    if pen >= 0:
        if r.tries >= MAX_TRIES or not ok[pen] or not r.slot[pen].set:
            reason = "rollback-unconfirmed" if r.tries >= MAX_TRIES else "rollback-bad-slot"
            r.failed, r.pending, r.tries, write = r.pending, "-", 0, True
        else:
            r.tries += 1
            return r.pending, True, "trying-pending", r
    else:
        reason = "active"
    if ok[act]:
        return r.active, write, reason, r
    other = 1 - act
    if ok[other] and r.slot[other].set and r.failed != "ab"[other]:
        return "ab"[other], write, "active-damaged-using-other", r
    return "", write, "nothing-valid", r


def commit(r: Rec, booted: str) -> int:
    if r.pending == "-":
        if booted == r.active:
            return 0
        # the active slot was damaged and the loader booted the other one: commit adopts it (ldrrec.h)
        b = idx(booted)
        if b < 0 or not r.slot[b].set or r.failed == booted:
            return -1
        r.active, r.tries = booted, 0
        return 1
    if booted != r.pending:
        return -1
    r.active, r.pending, r.tries, r.failed = r.pending, "-", 0, "-"
    return 1


def rollback(r: Rec) -> int:
    if r.pending == "-":
        return 0
    r.failed, r.pending, r.tries = r.pending, "-", 0
    return 1


def stage(r: Rec, slot: str, booted: str, sums: Sums) -> int:
    i = idx(slot)
    if i < 0 or slot == r.active or slot == booted:
        return -1
    r.slot[i] = replace(sums, set=True)
    r.pending, r.tries, r.failed = slot, 0, "-"
    return 1


def rec_name(seq: int) -> str:
    """The file a record with this seq is written to (the newest valid one is never overwritten)."""
    return f"rec{seq & 1}.txt"
