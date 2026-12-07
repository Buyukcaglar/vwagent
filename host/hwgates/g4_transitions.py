#!/usr/bin/env python3
"""Gate 4 (AG06/AG05): captures across screen and app transitions are complete or explicitly refused, never
mixed or zero-filled; launch/close report real completion.

  python host/hwgates/g4_transitions.py --title TITLEID [--rounds 10]
TITLEID: an installed app that is safe to start and close (e.g. VITASHELL). Expected: all PASS; capture errors,
if any, are explicit (E_FB_CHANGED / E_NO_FB / out of memory, counted), and no full-screen capture taken while the
display is on is all zero bytes, with two recorded exceptions: zero frames while the display is off (from
"screen off" until 1 s after "screen on"), and the launch hand-over: during a launch, SceShell ("main") stops
presenting and its framebuffer is black for ~2 s (console 2026-12-06: 25-44 frames per launch, every round, vblank
frozen at one or two values). Accepted narrowly: phase is a launch, the framebuffer is SceShell's, and its vblank
is within 4 of the first zero frame of that launch. Any other zero frame fails.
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
stats = {"captures": 0, "explicit_errors": 0, "oom": 0, "zero": 0, "zero_display_off": 0, "zero_launch_handover": 0,
         "short": 0, "mixed": 0,
         "unlock_retries": 0}
stop = threading.Event()
display_off = threading.Event()     # set from "screen off" until 1 s after "screen on"
marks = {"t0": time.monotonic(), "screen_on": None, "phase": "start"}
zero_frames = []                    # first all-zero frame of each phase: when, whose framebuffer, vblank
zero_by_phase = {}                  # phase -> [zero frames, distinct vblank counts]
errors = []                         # first 20 capture errors: phase, kind, text
handover_vblank = {}                # launch phase -> vblank of its first SceShell zero frame


def observer():
    while not stop.is_set():
        off = display_off.is_set()
        try:
            info, data, end = obs.capture(step=4)
            stats["captures"] += 1
            stats["mixed"] += bool(end.get("mixed"))
            if not any(data):
                key = "zero_display_off" if off or display_off.is_set() else "zero"
                ph, vb = marks["phase"], info.get("vblank")
                if key == "zero" and ph.endswith("launch") and info.get("foreground") == "main" and vb is not None:
                    first = handover_vblank.setdefault(ph, vb)
                    if 0 <= vb - first <= 4:
                        key = "zero_launch_handover"
                stats[key] += 1
                zp = zero_by_phase.setdefault(marks["phase"], [0, set()])
                zp[0] += 1
                zp[1].add(info.get("vblank"))
                if zp[0] == 1:
                    son = marks["screen_on"]
                    zero_frames.append({"kind": key, "t": round(time.monotonic() - marks["t0"], 2), "phase": marks["phase"],
                                        "since_screen_on": round(time.monotonic() - son, 2) if son else None,
                                        "fg": info.get("foreground"), "pid": info.get("pid"), "w": info.get("w"),
                                        "base": info.get("base"), "vblank": info.get("vblank"), "mixed": end.get("mixed")})
        except vwa.CaptureError as e:
            k = "oom" if "out of memory" in str(e) else "explicit_errors" if "E_" in str(e) else "short"
            stats[k] += 1
            if len(errors) < 20:
                errors.append({"phase": marks["phase"], "kind": k, "error": f"CaptureError: {e}"})
        except (OSError, vwa.AgentError) as e:
            # an "ERR ..." line before the header is an explicit refusal, not a silently short capture
            k = "oom" if "out of memory" in str(e) else "explicit_errors" if isinstance(e, vwa.AgentError) else "short"
            stats[k] += 1
            if len(errors) < 20:
                errors.append({"phase": marks["phase"], "kind": k, "error": f"{type(e).__name__}: {e}"})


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
            marks["phase"] = f"r{r} launch"
            a.launch(title, wait=30)
            a.wait_foreground(title, 30)
            g.check(f"round {r}: launch confirmed", True)
            marks["phase"] = f"r{r} close"
            a.close(title, wait=20)
            g.check(f"round {r}: close confirmed", title not in a.running())
            display_off.set()
            marks["phase"] = f"r{r} screen off"
            a.raw("screen off")
            time.sleep(2)
            a.raw("screen on")
            marks["screen_on"], marks["phase"] = time.monotonic(), f"r{r} screen on"
            time.sleep(1)
            display_off.clear()
            time.sleep(1)
            marks["phase"] = f"r{r} unlock"
            unlock_retrying()   # screen off engages the lock screen: launches behind it never reach the foreground
        except vwa.AgentError as e:
            g.check(f"round {r}", False, repr(e))
    stop.set()
    t.join(30)
g.data["stats"] = stats
g.data["zero_frames"] = zero_frames
g.data["errors"] = errors
for e in errors:
    g.note(f"capture error: {e}")
g.data["zero_by_phase"] = {k: {"frames": v[0], "vblanks": sorted(x for x in v[1] if x is not None)[:10]}
                           for k, v in zero_by_phase.items()}
for k, v in g.data["zero_by_phase"].items():
    g.note(f"zero frames in {k}: {v['frames']} (vblank values {v['vblanks']})")
for z in zero_frames[:12]:
    g.note(f"first zero frame: {z}")
g.check("no silently short capture", stats["short"] == 0, str(stats))
g.check("no capture refused for memory", stats["oom"] == 0, str(stats))
g.check("no all-zero full capture while the display is on", stats["zero"] == 0, str(stats))
sys.exit(g.finish())
