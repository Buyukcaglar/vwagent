#!/usr/bin/env python3
"""Gate 2 (AG01, ~80 min): an injected gesture never comes back after the kernel's 32-bit microsecond clock wraps
(every 71 min 35 s), with no new injection ("replay") in between.

  python host/hwgates/g2_touch_idle.py [--minutes 76]
Do not use the console during the run (the screen may stay on: a lease is held). Expected: PASS for every
check; the touch recorder shows no entry with "injecting" set after the first tap ended, touchdiag cb_expired/
sweeps grew, and the foreground app did not change."""
import sys, time
from gatelib import Gate

g = Gate("g2_touch_idle")
minutes = g.opt("--minutes", 76.0, float)
a = g.agent()
with a.control("hwgate-touch", ttl=120):
    fg0 = a.state()["foreground"]
    d0 = a.raw("touchdiag")
    a.touch(940, 20, 80)            # top-right corner: harmless on the LiveArea
    time.sleep(1)
    a.touchrec("start")
    end = time.monotonic() + minutes * 60
    with a.screen_on_lease(120):
        while time.monotonic() < end:
            time.sleep(60)
            a.state()
            g.note(f"{(end - time.monotonic()) / 60:.0f} min left")
    entries = a.touchrec("get")
    a.touchrec("stop")
    d1 = a.raw("touchdiag")
g.data.update(touchdiag_before=d0, touchdiag_after=d1, rec_entries=len(entries))
g.check("no injected gesture after it ended (whole wrap window)", not any(e["injecting"] for e in entries),
        f"{sum(1 for e in entries if e['injecting'])} injecting entries of {len(entries)}")
g.check("foreground unchanged", a.state()["foreground"] == fg0)
sys.exit(g.finish())
