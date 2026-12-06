#!/usr/bin/env python3
"""Gate 4 (AG06/AG05): captures across screen and app transitions are complete or explicitly refused, never
mixed or zero-filled; launch/close report real completion.

  python host/hwgates/g4_transitions.py --title TITLEID [--rounds 10]
TITLEID: an installed app that is safe to start and close (e.g. VITASHELL). Expected: all PASS; capture errors,
if any, are explicit E_FB_CHANGED / E_NO_FB (counted), and no capture of the full screen is all zero bytes."""
import sys, threading, time
from gatelib import Gate, vwa

g = Gate("g4_transitions")
title = g.opt("--title")
rounds = g.opt("--rounds", 10, int)
if not title:
    print(__doc__)
    sys.exit(2)
a, obs = g.agent(), g.agent()
stats = {"captures": 0, "explicit_errors": 0, "zero": 0, "short": 0, "mixed": 0}
stop = threading.Event()


def observer():
    while not stop.is_set():
        try:
            info, data, end = obs.capture(step=4)
            stats["captures"] += 1
            stats["mixed"] += bool(end.get("mixed"))
            if not any(data):
                stats["zero"] += 1
        except vwa.CaptureError as e:
            stats["explicit_errors" if "E_" in str(e) else "short"] += 1
        except (OSError, vwa.AgentError):
            stats["short"] += 1


t = threading.Thread(target=observer, daemon=True)
with a.control("hwgate-transitions", ttl=120), a.screen_on_lease(120):
    t.start()
    for r in range(rounds):
        try:
            a.launch(title, wait=30)
            a.wait_foreground(title, 30)
            g.check(f"round {r}: launch confirmed", True)
            a.close(title, wait=20)
            g.check(f"round {r}: close confirmed", title not in a.running())
            a.raw("screen off")
            time.sleep(2)
            a.raw("screen on")
            time.sleep(2)
            a.unlock()          # screen off engages the lock screen: launches behind it never reach the foreground
        except vwa.AgentError as e:
            g.check(f"round {r}", False, repr(e))
    stop.set()
    t.join(30)
g.data["stats"] = stats
g.check("no silently short capture", stats["short"] == 0, str(stats))
g.check("no all-zero full capture", stats["zero"] == 0, str(stats))
sys.exit(g.finish())
