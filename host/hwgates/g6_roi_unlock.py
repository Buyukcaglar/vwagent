#!/usr/bin/env python3
"""Gate 6 (WP7.2): lock-screen recognition by ROI capture vs full screenshot (bytes, latency) and unlock latency.

  python host/hwgates/g6_roi_unlock.py [--n 20]
Turns the screen off and on to bring up the lock screen, then times lock_screen_showing() both ways and one
unlock(). Expected: both methods agree; ROI moves < 2% of the full screenshot's bytes; numbers are recorded in
the result file (the latency figures are the measurement this gate exists for)."""
import statistics, sys, time
from gatelib import Gate

g = Gate("g6_roi_unlock")
n = g.opt("--n", 20, int)
a, legacy = g.agent(), g.agent()
legacy.lock_signature()
with a.control("hwgate-roi", ttl=120):
    a.raw("screen off")
    time.sleep(3)
    a.raw("screen on")
    time.sleep(2)
    res = {"roi": [], "full": []}
    for i in range(n):
        for method in ("roi", "full"):
            st = {}
            t = time.perf_counter()
            if method == "roi":
                v = a.lock_screen_showing(st)
            else:
                info, data = a.screenshot()
                pts, _ = a.lock_signature()
                v = sum(max(abs(data[(y * 960 + x) * 4 + c] - p) for c, p in enumerate((r, gg, b)))
                        for x, y, r, gg, b in pts) / len(pts) < 20
                st = {"bytes": len(data)}
            res[method].append({"ms": (time.perf_counter() - t) * 1000, "bytes": st.get("bytes"), "locked": v})
    agree = all(r["locked"] == f["locked"] for r, f in zip(res["roi"], res["full"]))
    t = time.perf_counter()
    unlocked = a.unlock()
    unlock_ms = (time.perf_counter() - t) * 1000
for m in res:
    ms = [r["ms"] for r in res[m]]
    g.data[m] = {"median_ms": statistics.median(ms), "max_ms": max(ms), "bytes": res[m][0]["bytes"]}
    g.note(f"{m}: median {statistics.median(ms):.0f} ms, max {max(ms):.0f} ms, {res[m][0]['bytes']} bytes")
g.data["unlock_ms"] = unlock_ms
g.check("lock screen was showing", res["roi"][0]["locked"])
g.check("ROI and full screenshot agree", agree)
g.check("ROI moves < 2% of the bytes", g.data["roi"]["bytes"] < 0.02 * g.data["full"]["bytes"])
g.check("unlock", unlocked, f"{unlock_ms:.0f} ms")
sys.exit(g.finish())
