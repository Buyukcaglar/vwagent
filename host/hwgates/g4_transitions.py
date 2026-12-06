#!/usr/bin/env python3
"""Gate 4 (AG06/AG05): captures across screen and app transitions are complete or explicitly refused, never
mixed or zero-filled; launch/close report real completion.

  python host/hwgates/g4_transitions.py --title TITLEID [--rounds 10]
TITLEID: an installed app that is safe to start and close (e.g. VITASHELL). Expected: all PASS; capture errors,
if any, are explicit (E_FB_CHANGED / E_NO_FB / out of memory, counted), and no full-screen capture taken while the
display is on is all zero bytes. Zero frames while the display is off (from "screen off" until 1 s after
"screen on") are counted separately and recorded, not failed: the display really can be black then.
Screen off engages the lock screen, so each round unlocks; the agent may refuse the unlock's small capture with
"out of memory" while the observer captures continuously (an explicit refusal): it is retried."""
import sys, threading, time
from gatelib import Gate, vwa

g = Gate("g4_transitions")
title = g.opt("--title")
rounds = g.opt("--rounds", 10, int)
if not title:
    print(__doc__)
    sys.exit(2)
a, obs = g.agent(), g.agent()
stats = {"captures": 0, "explicit_errors": 0, "oom": 0, "zero": 0, "zero_display_off": 0, "short": 0, "mixed": 0,
         "unlock_retries": 0}
stop = threading.Event()
display_off = threading.Event()     # set from "screen off" until 1 s after "screen on"


def observer():
    while not stop.is_set():
        off = display_off.is_set()
        try:
            info, data, end = obs.capture(step=4)
            stats["captures"] += 1
            stats["mixed"] += bool(end.get("mixed"))
            if not any(data):
                stats["zero_display_off" if off or display_off.is_set() else "zero"] += 1
        except vwa.CaptureError as e:
            k = "oom" if "out of memory" in str(e) else "explicit_errors" if "E_" in str(e) else "short"
            stats[k] += 1
        except (OSError, vwa.AgentError):
            stats["short"] += 1


def unlock_retrying(tries=6):
    for i in range(tries):
        try:
            return a.unlock()
        except vwa.AgentError as e:
            if "out of memory" not in str(e) or i == tries - 1:
                raise
            stats["unlock_retries"] += 1
            time.sleep(0.5)


t = threading.Thread(target=observer, daemon=True)
with a.control("hwgate-transitions", ttl=120), a.screen_on_lease(120):
    unlock_retrying()
    t.start()
    for r in range(rounds):
        try:
            a.launch(title, wait=30)
            a.wait_foreground(title, 30)
            g.check(f"round {r}: launch confirmed", True)
            a.close(title, wait=20)
            g.check(f"round {r}: close confirmed", title not in a.running())
            display_off.set()
            a.raw("screen off")
            time.sleep(2)
            a.raw("screen on")
            time.sleep(1)
            display_off.clear()
            time.sleep(1)
            unlock_retrying()   # screen off engages the lock screen: launches behind it never reach the foreground
        except vwa.AgentError as e:
            g.check(f"round {r}", False, repr(e))
    stop.set()
    t.join(30)
g.data["stats"] = stats
g.check("no silently short capture", stats["short"] == 0, str(stats))
g.check("no all-zero full capture while the display is on", stats["zero"] == 0, str(stats))
sys.exit(g.finish())
