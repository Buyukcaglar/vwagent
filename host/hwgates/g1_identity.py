#!/usr/bin/env python3
"""Gate 1 (read-only, after the update): the running agent is exactly the build in out/, healthy, on the validated SceTouch build,
booted from the committed loader slot, and its capabilities match.

  python host/hwgates/g1_identity.py [--out DIR]
Expected: every line PASS. version/build/kernel API from out/build-manifest.json; loader.pending '-';
health.healthy true; fw_validated true; touch enabled."""
import sys
from gatelib import Gate, manifest

g = Gate("g1_identity")
m = manifest(g.opt("--out"))
a = g.agent()
h = a.hello()
g.data["hello"] = h
if not g.check("protocol 2 agent", bool(h), "0.3.0 still running?" if not h else ""):
    sys.exit(g.finish())
g.check("version", h["version"] == m["version"], f"{h['version']} vs {m['version']}")
g.check("build id", h["build"] == m["build_id"], f"{h['build']} vs {m['build_id']}")
k = h["kernel"]
g.check("kernel module API and build", k["ok"] and k["api"] == m["kernel_api"] and k["build"] == m["build_id"], str(k))
g.check("touch validated (SceTouch NID)", k["fw_validated"], f'SceTouch {k.get("scetouch_nid")}, fw reported {k["fw"]}')
ldr = h.get("loader") or {}
g.check("loader committed", ldr.get("pending") == "-" and ldr.get("booted") == ldr.get("active"), str(ldr))
g.check("healthy (both listeners, 60 s)", h["health"]["healthy"], str(h["health"]))
caps = h["caps"]
g.check("capture ROI capability", caps["capture"]["enabled"] and caps["capture"]["roi"])
g.check("touch enabled on validated firmware", caps["touch"]["enabled"] and caps["touch"]["validated"])
st = a.stats()
g.data["stats"] = st
g.check("stats", "cpu_us" in st)
sys.exit(g.finish())
