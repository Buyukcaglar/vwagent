#!/usr/bin/env python3
"""Gate 8 (WP9, operator-assisted): touch injection while a PS4 Remote Play session runs. Unsupported until this
gate passes; the result decides whether README keeps "unsupported".

  python host/hwgates/g8_remote_play.py
Start Remote Play on the console and connect to the PS4 first, then run this. It records touchdiag before and
after one tap on the front panel and asks you what you saw. Expected (to call it supported): the tap reaches the
PS4 touch pad exactly once, the driver callback counters move, and the console is stable for 5 minutes after."""
import sys, time
from gatelib import Gate

g = Gate("g8_remote_play")
a = g.agent()
st = a.state()
g.note(f"foreground: {st['foreground']}")
d0 = a.raw("touchdiag")
with a.control("hwgate-rp", ttl=120):
    a.touch(480, 272, 100)
time.sleep(1)
d1 = a.raw("touchdiag")
g.data.update(state=st, touchdiag_before=d0, touchdiag_after=d1)
seen = input("Did the PS4 receive exactly one tap? [y/n] ").strip().lower() == "y"
g.check("tap reached the remote side once", seen)
time.sleep(300)
g.check("agent still answers after 5 min", "pong" in a.ping())
sys.exit(g.finish())
