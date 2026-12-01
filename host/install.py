#!/usr/bin/env python3
"""Install, update or remove vwagent on the Vita over FTP.

  python install.py install   [--host H] [--port 1337]   copy out/vwagent.* to ur0:tai and add them to config.txt
  python install.py update    [--host H] [--port 1338]   replace the two files only (reboot to load them)
  python install.py uninstall [--host H] [--port 1337]   remove the config.txt lines (files are left in place)

The first install goes through VitaShell's FTP (port 1337). Once the agent runs, its own FTP
(1338) can be used. config.txt is backed up on the Vita (config_pre_vwagent.txt) and next to
this script before every change. Kernel plugins load at boot, so a reboot is needed afterwards.
"""
import ftplib, io, os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vwa  # noqa: E402  (DEFAULT_HOST)

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "out")
CFG = "/ur0:/tai/config.txt"
KLINE, ULINE = "ur0:tai/vwagent.skprx", "ur0:tai/vwagent.suprx"


def connect(host, port):
    f = ftplib.FTP()
    f.connect(host, port, timeout=30)
    f.login()
    return f


def get(f, path):
    b = io.BytesIO()
    f.retrbinary(f"RETR {path}", b.write)
    return b.getvalue()


def put(f, data, path):
    f.storbinary(f"STOR {path}", io.BytesIO(data))
    back = get(f, path)
    if back != data:
        raise SystemExit(f"verify failed for {path}")


def edit_config(text, add):
    nl = "\r\n" if "\r\n" in text else "\n"
    lines = [l for l in text.replace("\r\n", "\n").split("\n") if l.strip() not in (KLINE, ULINE)]
    if add:
        def insert_after_header(header, line):
            # taiHEN section headers are matched case-insensitively here, but a missing one is
            # written in its usual form: *KERNEL, *main
            i = next((k for k, l in enumerate(lines) if l.strip().lower() == header.lower()), None)
            if i is None:
                lines.extend([header, line])
                return
            j = i + 1
            while j < len(lines) and lines[j].strip() and not lines[j].startswith(("*", "#")):
                j += 1
            lines.insert(j, line)
        insert_after_header("*KERNEL", KLINE)
        insert_after_header("*main", ULINE)
    return nl.join(lines)


def main(argv):
    if not argv or argv[0] not in ("install", "update", "uninstall"):
        print(__doc__)
        return 2
    mode = argv[0]
    host = argv[argv.index("--host") + 1] if "--host" in argv else vwa.DEFAULT_HOST
    port = int(argv[argv.index("--port") + 1]) if "--port" in argv else (1338 if mode == "update" else 1337)
    f = connect(host, port)
    print("connected:", f.getwelcome())
    if mode in ("install", "update"):
        for name in ("vwagent.skprx", "vwagent.suprx"):
            data = open(os.path.join(OUT, name), "rb").read()
            put(f, data, f"/ur0:/tai/{name}")
            print(f"  ur0:tai/{name}: {len(data)} bytes, verified")
    if mode in ("install", "uninstall"):
        old = get(f, CFG).decode()
        stamp = time.strftime("%Y%m%d_%H%M%S")
        with open(os.path.join(HERE, f"config_backup_{stamp}.txt"), "w", newline="") as o:
            o.write(old)
        if mode == "install":
            try:
                get(f, "/ur0:/tai/config_pre_vwagent.txt")
            except ftplib.error_perm:
                put(f, old.encode(), "/ur0:/tai/config_pre_vwagent.txt")
        new = edit_config(old, add=mode == "install")
        if new != old:
            put(f, new.encode(), CFG)
        print(f"  config.txt: {'updated' if new != old else 'already correct'} (backup config_backup_{stamp}.txt)")
        for l in new.replace("\r\n", "\n").split("\n"):
            if l.startswith("*") or "vwagent" in l:
                print("   ", l)
    f.quit()
    print("reboot the Vita to load it" if mode != "uninstall" else "reboot to unload it")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
