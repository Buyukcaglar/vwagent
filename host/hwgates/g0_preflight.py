#!/usr/bin/env python3
"""Gate 0 (read-only, before the update): the new vwa.py reaches the installed agent (0.3.0, protocol 1) for status.

  python host/hwgates/g0_preflight.py
Expected: PASS for protocol detection, ping, state; prints the installed version (0.3.0 today)."""
import sys
from gatelib import Gate

g = Gate("g0_preflight")
a = g.agent(key=False)
try:
    proto = a.probe()
    g.check("agent answers on 1339", True, f"protocol {proto}")
    g.check("ping", "pong" in a.ping())
    st = a.state()
    g.data["state"] = st
    g.check("state", "version" in st, f"version {st.get('version')}, uptime {st.get('uptime_ms')} ms")
    g.check("FTP 1338 lists ur0:tai", any(e["name"] == "vwagent.suprx" for e in a.ls("/ur0:/tai")))
except Exception as e:      # noqa: BLE001
    g.check("agent reachable", False, repr(e))
sys.exit(g.finish())
