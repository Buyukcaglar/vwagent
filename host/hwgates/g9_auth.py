#!/usr/bin/env python3
"""Gate 9 (WP9): pairing and scoped access on hardware, then back to legacy mode.

  python host/hwgates/g9_auth.py
Pairs a temporary key "hwgate" (kept in memory only), switches unauthenticated access to "observe",
checks that an unauthenticated session can read but not press or write ur0:, that the key can, that FTP key
login works, then returns to legacy mode (open, as 0.3.0) and revokes the gate's key. Expected: all PASS; the
console ends in legacy mode. If anything goes wrong: L+R+Triangle held while the LiveArea starts resets access."""
import json, sys
from gatelib import Gate, vwa

g = Gate("g9_auth")
op = g.agent(key=False)
j = op.raw("pair hwgate all hwgate")
j = json.loads(j)
key = (j["id"], bytes.fromhex(j["secret"]))
k = g.agent(key=key)
try:
    g.check("key authenticates (mutual proof)", "maint" in (k.hello() and k.scopes or ""), str(k.scopes))
    g.check("authmode observe", k.raw("authmode observe") == "observe")
    anon = g.agent(key=False)
    g.check("unauthenticated read allowed", "version" in anon.state())
    try:
        anon.raw("press cross 50")
        g.check("unauthenticated press refused", False)
    except vwa.AgentError as e:
        g.check("unauthenticated press refused", e.code == "E_SCOPE" or "scope" in str(e), str(e))
    try:
        anon.put(b"x", "/ux0:/data/vwagent_gate.txt")
        g.check("unauthenticated FTP write refused", False)
    except Exception as e:   # noqa: BLE001
        g.check("unauthenticated FTP write refused", "530" in str(e), str(e)[:80])
    g.check("key FTP write allowed", k.put(b"x", "/ux0:/data/vwagent_gate.txt") == 1)
    k.rm("/ux0:/data/vwagent_gate.txt")
    try:
        anon.get("/ux0:/data/vwagent/auth/keys.txt")
        g.check("credential store unreachable over FTP", False)
    except Exception:   # noqa: BLE001
        g.check("credential store unreachable over FTP", True)
finally:
    print("restoring legacy mode:", k.raw("authmode legacy"))
    print("revoking gate key:", k.raw("revoke hwgate"))
sys.exit(g.finish())
