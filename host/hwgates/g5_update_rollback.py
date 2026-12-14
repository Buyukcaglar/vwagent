#!/usr/bin/env python3
"""Gate 5 (AG03/WP5): the loader's automatic rollback and the explicit rollback, on hardware.
Run after install.py migrate has committed the new build (gate 1 passed).

  python host/hwgates/g5_update_rollback.py [--out DIR]
Steps: (1) stage the same build into the inactive slot (install.py update --no-reboot); reboot WITHOUT
committing; check the agent runs from the staged slot (trying-pending); reboot again WITHOUT committing; check
the loader rolled back by itself (reason rollback-unconfirmed, booted = the committed slot). (2) stage again,
then roll back explicitly before rebooting; check the committed slot still boots. Each reboot waits 75 s
before the first contact. Expected: all PASS; the console ends on the committed slot, nothing pending.
Every check is a prerequisite of the next step: the gate stops at the first failure (exit 1), and when a
reboot cannot be confirmed either way (exit 3), before any further reboot or install step."""
import os, subprocess, sys, time
from gatelib import Gate, HERE, vwa

g = Gate("g5_update_rollback")
a = g.agent()
inst = [sys.executable, os.path.join(HERE, "..", "install.py")]
host = ["--host", g.opt("--host")] if g.opt("--host") else []
out = ["--out", g.opt("--out")] if g.opt("--out") else []


def hello():
    a.close_conn()
    try:
        h = a.hello()
    except (OSError, vwa.AgentError) as e:
        g.check("agent answers", False, type(e).__name__)
        g.stop("no hello from the agent", code=3)
    g.require("agent reports its loader", bool(h and h.get("loader")), str((h or {}).get("loader")))
    return h


def reboot(what):
    try:
        a.reboot()      # requires comparable boot IDs before and after
    except vwa.CompletionTimeout as e:
        g.check(what, False, type(e).__name__)
        g.stop(f"{what}: the console did not reboot")
    except (OSError, vwa.AgentError) as e:
        g.check(what, False, type(e).__name__)
        g.stop(f"{what}: reboot not confirmed", code=3)
    g.check(what, True)


h0 = hello()
committed = h0["loader"]["active"]
other = "b" if committed == "a" else "a"
g.require("starts committed", h0["loader"]["pending"] == "-" and h0["loader"]["booted"] == committed, str(h0["loader"]))
r = subprocess.run(inst + ["update", "--no-reboot"] + host + out)
g.require("stage into the inactive slot", r.returncode == 0, f"exit {r.returncode}")
reboot("reboot into the staged slot")
h1 = hello()
g.require("boots the staged slot once", h1["loader"]["booted"] == other and h1["loader"]["reason"] == "trying-pending",
          str(h1["loader"]))
reboot("reboot without committing")
h2 = hello()
g.require("uncommitted slot rolled back by the loader", h2["loader"]["booted"] == committed and
          h2["loader"]["reason"] == "rollback-unconfirmed" and h2["loader"]["pending"] == "-", str(h2["loader"]))
r = subprocess.run(inst + ["update", "--no-reboot"] + host + out)
g.require("stage again", r.returncode == 0, f"exit {r.returncode}")
r = subprocess.run(inst + ["rollback"] + host)
g.require("explicit rollback", r.returncode == 0, f"exit {r.returncode}")
reboot("reboot after the explicit rollback")
h3 = hello()
g.require("committed slot boots, nothing pending", h3["loader"]["booted"] == committed and h3["loader"]["pending"] == "-",
          str(h3["loader"]))
g.check("healthy", h3["health"]["healthy"] or (time.sleep(65) or hello()["health"]["healthy"]))
sys.exit(g.finish())
