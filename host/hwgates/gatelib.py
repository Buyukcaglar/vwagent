"""Shared helpers for the hardware gates (host/hwgates/g*.py). Each gate talks to the console named by $VWA_HOST
(or host/.vwa_host), prints one line per check and writes a JSON record to host/hwgates/results/ (ignored by
git). Exit code 0 = every check passed, 1 = a check failed, 2 = the gate could not run."""
import json, os, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import vwa  # noqa: E402,F401

RESULTS = os.path.join(HERE, "results")


class Gate:
    def __init__(self, name, argv=None):
        self.name, self.checks, self.data = name, [], {}
        self.t0 = time.time()
        self.argv = argv if argv is not None else sys.argv[1:]

    def opt(self, flag, default=None, cast=str):
        return cast(self.argv[self.argv.index(flag) + 1]) if flag in self.argv else default

    def agent(self, **kw):
        a = vwa.Agent(self.opt("--host", vwa.DEFAULT_HOST), **kw)
        return a

    def check(self, what, ok, detail=""):
        self.checks.append({"check": what, "ok": bool(ok), "detail": detail})
        print(f"{'PASS' if ok else 'FAIL'}  {what}" + (f"  ({detail})" if detail else ""), flush=True)
        return ok

    def note(self, msg):
        print(f"      {msg}", flush=True)

    def finish(self):
        os.makedirs(RESULTS, exist_ok=True)
        stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime(self.t0))
        rec = {"gate": self.name, "started_utc": stamp, "seconds": round(time.time() - self.t0, 1),
               "passed": all(c["ok"] for c in self.checks) and bool(self.checks), "checks": self.checks, "data": self.data}
        path = os.path.join(RESULTS, f"{self.name}-{stamp}.json")
        with open(path, "w") as f:
            json.dump(rec, f, indent=1)
        print(f"{'GATE PASSED' if rec['passed'] else 'GATE FAILED'}: {self.name}  -> {path}")
        return 0 if rec["passed"] else 1


def manifest(out_dir=None):
    p = os.path.join(out_dir or os.path.join(HERE, "..", "..", "out"), "build-manifest.json")
    with open(p) as f:
        return json.load(f)
