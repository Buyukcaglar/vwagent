#!/usr/bin/env python3
"""Gate 3 (AG02/WP4, operator-assisted): Wi-Fi interruptions never turn into duplicated or silently lost mutations.

  python host/hwgates/g3_wifi_soak.py [--minutes 20]
During the run, interrupt the network several times (switch the access point off for 10-60 s, or toggle the
console's Wi-Fi in quick settings). Each loop sends one mutation with a request id ("log soak <n>") and a few
reads. Expected: every mutation ends as confirmed success, confirmed failure, or reported unknown (never a
silent retry); afterwards the agent's log contains each "soak <n>" line at most once, and every confirmed one
exactly once."""
import sys, time
from gatelib import Gate, vwa

g = Gate("g3_wifi_soak")
minutes = g.opt("--minutes", 20.0, float)
a = g.agent(timeout=8)
a.probe()
tag = time.strftime("%H%M%S")
res = {"ok": [], "err": [], "unknown": [], "read_fail": 0, "outages": 0}
end, n, down = time.monotonic() + minutes * 60, 0, False
while time.monotonic() < end:
    n += 1
    try:
        a.state()
        if down:
            g.note(f"network back at loop {n}")
            down = False
    except (OSError, vwa.AgentError):
        res["read_fail"] += 1
        if not down:
            res["outages"] += 1
            g.note(f"network down at loop {n}")
        down = True
        time.sleep(2)
        continue
    try:
        ok, txt = a.call(f"log soak-{tag}-{n}")
        res["ok" if ok else "err"].append(n)
    except vwa.OutcomeUnknown as e:
        res["unknown"].append([n, e.state])
    except (OSError, vwa.AgentError):
        res["read_fail"] += 1
    time.sleep(1)
log = a.get("/ux0:/data/vwagent/log.txt").decode(errors="replace")
counts = {k: log.count(f"client: soak-{tag}-{k}\n") for k in range(1, n + 1)}
g.data.update(res=res, loops=n)
g.check("at least one outage happened", res["outages"] >= 1, f"{res['outages']} outages")
g.check("no mutation ran twice", all(v <= 1 for v in counts.values()), str({k: v for k, v in counts.items() if v > 1}))
g.check("every confirmed mutation ran exactly once", all(counts[k] == 1 for k in res["ok"]))
g.note(f"confirmed {len(res['ok'])}, failed {len(res['err'])}, unknown {len(res['unknown'])} "
       f"(of those, ran: {sum(counts[k] for k, _ in res['unknown'])})")
sys.exit(g.finish())
