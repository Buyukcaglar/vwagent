#!/usr/bin/env python3
"""Gate 7 (WP6): agent overhead, idle vs active polling, from the agent's own counters (measurement mode on,
so no log writes to the card during the windows).

  python host/hwgates/g7_overhead.py [--window 300]
Three windows of --window seconds: (A) idle: no client traffic at all; (B) state every 1 s; (C) ROI capture
(the lock-screen box) every 1 s. For each: CPU time of the agent's threads (stats.cpu_us deltas), bytes moved,
log writes. Expected: log file_writes do not grow inside a window; the numbers are recorded. For the workload
side of the matrix, run the workload's own benchmark during each window (e.g. nfs3 tools/vita/bench.py) and
compare with the agent dormant (disabled flag + reboot): that comparison is the hardware measurement."""
import sys, time
from gatelib import Gate

g = Gate("g7_overhead")
win = g.opt("--window", 300, int)
a = g.agent()


def snap():
    s = a.stats()
    a.close_conn()          # idle window: no open session either
    c = s["cpu_us"]
    return s, c["awake"] + c["ftp_listener"] + c["cmd_listener"] + c["cmd_sessions_done"] + c["ftp_sessions_done"]


with a.control("hwgate-overhead", ttl=600):
    a.measure(True)
    rows = {}
    for name in ("idle", "state_1hz", "roi_1hz"):
        s0, c0 = snap()
        end = time.monotonic() + win
        while time.monotonic() < end:
            if name == "state_1hz":
                a.state()
            elif name == "roi_1hz":
                pts, (x, y, w, h) = a.lock_signature()
                a.capture(x, y, w, h)
            time.sleep(1 if name != "idle" else 5)
        s1, c1 = snap()
        rows[name] = {"cpu_ms": (c1 - c0) / 1000, "cpu_pct": (c1 - c0) / (win * 1e6) * 100,
                      "cmd_bytes": s1["cmd"]["bytes_out"] - s0["cmd"]["bytes_out"],
                      "log_file_writes": s1["log"]["file_writes"] - s0["log"]["file_writes"]}
        g.note(f"{name}: {rows[name]}")
    a.measure(False)
g.data["rows"] = rows
g.check("no log writes during measurement windows", all(r["log_file_writes"] == 0 for r in rows.values()))
g.check("idle overhead recorded", rows["idle"]["cpu_ms"] >= 0, f"{rows['idle']['cpu_pct']:.3f}% CPU")
sys.exit(g.finish())
